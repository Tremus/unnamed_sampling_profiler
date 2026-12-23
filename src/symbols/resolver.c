/* The real symbols.h implementation: ties the image formats
 * (image_format.h: Mach-O with its dSYM and the shared cache in fmt_macho.c, PE with its PDB in fmt_pe.c)
 * together behind a lookup that never waits for a file.
 *
 * Shape.
 *   - Module records live in fixed pages (Res.pages), found by id without a
 *     lock. Registration (add_module) is serialised by reg_lock.
 *   - Each module's tables (Tables) are built whole on the one worker thread,
 *     then published with a release store of Mod.tables. They never change
 *     after that, so a lookup that loads the pointer with acquire reads them
 *     without a lock. A re-read publishes new tables and retires the old ones,
 *     which trim (no lookup running then, by contract) or destroy frees.
 *   - Every string handed out is interned (Res.strs, str_lock) and lives until
 *     destroy. The worker interns names while it builds tables, including the
 *     debug information's (through ImgCtx), so lookups never res_intern.
 *   - The worker reads modules from a queue in order of demand (head = most
 *     recently asked). Only the worker touches files and the formats' private
 *     state (open shared caches), so that is serialised by construction.
 *   - A region's tables (the shared cache) list its images, each registered
 *     here as a module of its own (container = the region); an image's tables
 *     are read out of the region when it is first asked for.
 *
 * Locks: reg_lock, q_lock and gen_lock may each take str_lock; reg_lock may be
 * held while taking q_lock or gen_lock; q_lock may be held while taking
 * gen_lock. Nothing takes reg_lock while holding q_lock. */
#include "symbols/symbols.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/arena.h"
#include "base/atomic.h"
#include "base/os_file.h"
#include "base/os_path.h"
#include "base/os_thread.h"
#include "symbols/image_format.h"
#include "symbols/resolver_test.h"

#define MOD_PAGE_SHIFT  10u
#define MOD_PAGE        (1u << MOD_PAGE_SHIFT)
#define MOD_PAGES       16384u              /* 16M module ids */
#define MAX_PATHS       256u
#define MAX_INDEX       (1u << 20)          /* debug files indexed from search paths */
#define IMPORT_DEPTH    8u
#define IMPORT_REQUESTS 16u                 /* images queued by one resolve_import */
#define TABLES_RESERVE  ((size_t)4 << 20)   /* first block; arenas chain beyond */
#define RES_PATH_CAP        4096

/* ---------------------------------------------------------------- strings */

typedef struct IStr IStr;
struct IStr {
    IStr    *next;
    uint32_t len, hash;
    char     s[];
};

static uint32_t istr_len(const char *p)
{
    return ((const IStr *)(const void *)(p - offsetof(IStr, s)))->len;
}

/* ----------------------------------------------------------------- tables */

/* A module's tables are ImgTables (image_format.h), filled by its format. */
typedef ImgTables      Tables;
typedef ImgFunc        Func;
typedef ImgRegionImage RegionImg;

/* ---------------------------------------------------------------- modules */

enum { KEY_NONE = 0, KEY_ID = 1, KEY_PATH = 2 };

typedef struct {
    /* fixed at registration */
    uint32_t    key;                /* KEY_* */
    uint32_t    desc_flags;         /* SYM_DESC_* */
    ImgId       id;                 /* KEY_ID only: kind, length and bytes (base/module_id.h) */
    uint64_t    size;
    uint32_t    epoch;
    const char *key_path;           /* interned, KEY_PATH only */
    /* any thread, atomic */
    const char *path, *name;        /* interned; path "" when unknown */
    uint32_t    container, cache_index; /* cache_index stored before container */
    uint32_t    state, requested;
    Tables     *tables;
    const ImgFormat *fmt;           /* the format of the last published tables; NULL
                                       before. Never cleared (trim leaves it), so
                                       it is read without touching tables. */
    uint32_t    source, mflags, function_count;
    const char *debug_path, *error, *install_name;
    /* q_lock */
    SymModule   qprev, qnext;
    bool        inq, trim_mark, reread, read_without_path;
    const char *debug_sp;
    /* worker only */
    bool        pinned;
    ImgId       pinned_id;          /* the file's identity, for a module known by path only */
    ImgId       debug_key;          /* of the last read: what its debug info matches */
    const char *debug_name;         /* of the last read (ImgTables.debug_name) */
} Mod;

typedef struct {
    ImgId       key;
    const char *path;               /* the debug file */
    const char *sp;                 /* search path it was found under */
} IdxEnt;

typedef struct {
    Symbols         base;
    SymNotifyFn     notify;
    void           *user;

    OsMutex         reg_lock, str_lock, q_lock, gen_lock;
    OsCond          q_cond;
    OsThread        worker;

    Arena           arena;          /* pages and registry hash (reg_lock) */
    Mod           **pages;
    uint32_t        count;          /* atomic */
    SymModule      *reg;            /* open addressing, ids */
    uint32_t        reg_cap, reg_used;

    Arena           strs;           /* str_lock */
    IStr          **sb;
    uint32_t        scap, sused;
    const char     *s_empty, *s_unknown, *s_oom;

    uint64_t        generation;     /* atomic; written under gen_lock */

    /* q_lock */
    SymModule       qhead, qtail;   /* qhead also read atomically */
    bool            stop, paths_dirty;
    Tables         *retired;
    const char     *paths[MAX_PATHS];
    uint32_t        npaths;

    /* worker only */
    Arena           scratch;        /* ImgCtx.scratch: the format's tables of the file being read */
    Arena           idx_arena;
    IdxEnt         *idx;
    uint32_t        nidx;
    uint32_t       *idx_hash;       /* 2 * MAX_INDEX slots, hcap in use */
    uint32_t        hcap;
    const char     *wpaths[MAX_PATHS]; /* the search paths in effect (ImgCtx.paths) */
    uint32_t        nwpaths;
    /* per format (img_format_at), from create; the worker's between start and join */
    void           *fmt_st[IMG_FORMAT_MAX];

    Tables          empty;          /* tables of a module that can never be read */
    Tables          oom;            /* a read ran out of memory: no tables; trim makes it unread again */

    /* tests only (resolver_test.h): called on the worker after each read, before publishing */
    void          (*read_hook)(void *user, SymModule id);
    void           *read_hook_user;
} Res;

static const SymbolsOps g_ops;

static Mod *mod_get(Res *r, SymModule id)
{
    if (id == 0 || id > atomic_load_acquire_u32(&r->count)) return NULL;
    return &r->pages[id >> MOD_PAGE_SHIFT][id & (MOD_PAGE - 1)];
}

static Tables *tables_of(Mod *m) { return atomic_load_acquire_ptr((void *const *)&m->tables); }
static const char *load_str(const char *const *p) { return atomic_load_acquire_ptr((void *const *)p); }
static void store_str(const char **p, const char *v) { atomic_store_release_ptr((void **)p, (void *)v); }

static void bump_generation(Res *r)
{
    os_mutex_lock(&r->gen_lock);
    atomic_store_release_u64(&r->generation, r->generation + 1);
    os_mutex_unlock(&r->gen_lock);
}

/* ---------------------------------------------------------------- interning */

static uint32_t hash_bytes(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 16777619u; }
    return h;
}

static const char *intern_locked(Res *r, const char *s, size_t len)
{
    if (len > (1u << 24)) len = 1u << 24; /* no real name is this long */
    uint32_t h = hash_bytes(s, len);
    for (IStr *e = r->sb[h & (r->scap - 1)]; e; e = e->next)
        if (e->hash == h && e->len == len && memcmp(e->s, s, len) == 0) return e->s;
    if (r->sused >= r->scap) {
        uint32_t ncap = r->scap * 2;
        IStr **nb = arena_push(&r->strs, (size_t)ncap * sizeof *nb);
        if (!nb) return NULL;
        memset(nb, 0, (size_t)ncap * sizeof *nb);
        for (uint32_t i = 0; i < r->scap; i++) {
            for (IStr *e = r->sb[i], *nx; e; e = nx) {
                nx = e->next;
                e->next = nb[e->hash & (ncap - 1)];
                nb[e->hash & (ncap - 1)] = e;
            }
        }
        r->sb = nb; /* the old array stays in the arena: at most as much again */
        r->scap = ncap;
    }
    IStr *e = arena_push(&r->strs, offsetof(IStr, s) + len + 1);
    if (!e) return NULL;
    memcpy(e->s, s, len);
    e->s[len] = 0;
    e->len = (uint32_t)len;
    e->hash = h;
    e->next = r->sb[h & (r->scap - 1)];
    r->sb[h & (r->scap - 1)] = e;
    r->sused++;
    return e->s;
}

static const char *res_intern(Res *r, const char *s, size_t len)
{
    os_mutex_lock(&r->str_lock);
    const char *p = intern_locked(r, s, len);
    os_mutex_unlock(&r->str_lock);
    return p;
}

/* a followed by b */
static const char *res_intern_cat(Res *r, const char *a, size_t al, const char *b, size_t bl)
{
    char buf[1024];
    char *p = al + bl <= sizeof buf ? buf : malloc(al + bl + 1);
    if (!p) return NULL;
    memcpy(p, a, al);
    memcpy(p + al, b, bl);
    const char *s = res_intern(r, p, al + bl);
    if (p != buf) free(p);
    return s;
}

static const char *intern_synthetic(Res *r, const char *mname, uint64_t start)
{
    char suf[24];
    int n = snprintf(suf, sizeof suf, "+0x%llx", (unsigned long long)start);
    return res_intern_cat(r, mname, strlen(mname), suf, (size_t)n);
}

/* "<name>+0x<off>", the name cut to fit (symbols.h SymLookup.fallback). */
static void write_fallback(char *buf, const char *name, uint64_t off)
{
    char suf[24];
    int sl = snprintf(suf, sizeof suf, "+0x%llx", (unsigned long long)off);
    size_t room = SYM_TEXT_MAX - 1 - (size_t)sl;
    size_t nl = strlen(name);
    if (nl > room) nl = room;
    memcpy(buf, name, nl);
    memcpy(buf + nl, suf, (size_t)sl + 1);
}

/* ---------------------------------------------------------------- registry */

static uint32_t mod_hash(const Mod *m)
{
    if (m->key == KEY_ID) return hash_bytes(m->id.b, m->id.len) ^ (m->id.kind * 0x9E3779B9u);
    uintptr_t p = (uintptr_t)m->key_path;
    return hash_bytes(&p, sizeof p) ^ (m->epoch * 0x9E3779B9u);
}

static bool reg_insert(Res *r, SymModule id)
{
    if ((r->reg_used + 1) * 2 > r->reg_cap) {
        uint32_t ncap = r->reg_cap * 2;
        SymModule *nr = arena_push(&r->arena, (size_t)ncap * sizeof *nr);
        if (!nr) return false;
        memset(nr, 0, (size_t)ncap * sizeof *nr);
        for (uint32_t i = 0; i < r->reg_cap; i++) {
            if (!r->reg[i]) continue;
            uint32_t h = mod_hash(mod_get(r, r->reg[i])) & (ncap - 1);
            while (nr[h]) h = (h + 1) & (ncap - 1);
            nr[h] = r->reg[i];
        }
        r->reg = nr;
        r->reg_cap = ncap;
    }
    Mod *m = mod_get(r, id);
    uint32_t h = mod_hash(m) & (r->reg_cap - 1);
    while (r->reg[h]) h = (h + 1) & (r->reg_cap - 1);
    r->reg[h] = id;
    r->reg_used++;
    return true;
}

static SymModule reg_find(Res *r, const Mod *probe)
{
    uint32_t h = mod_hash(probe) & (r->reg_cap - 1);
    for (; r->reg[h]; h = (h + 1) & (r->reg_cap - 1)) {
        const Mod *m = mod_get(r, r->reg[h]);
        if (m->key != probe->key) continue;
        if (probe->key == KEY_ID ? img_id_equal(&m->id, &probe->id)
                                   : m->key_path == probe->key_path && m->epoch == probe->epoch)
            return r->reg[h];
    }
    return 0;
}

static const char *display_name(Res *r, const char *path, const ImgId *id)
{
    if (*path) {
        const char *b = os_path_basename(path);
        return res_intern(r, b, strlen(b));
    }
    if (id && id->len >= 4) {
        char hex[9];
        snprintf(hex, sizeof hex, "%02X%02X%02X%02X", id->b[0], id->b[1], id->b[2], id->b[3]);
        return res_intern(r, hex, 8);
    }
    return r->s_unknown;
}

/* Under reg_lock. 0 when out of ids or memory. */
static SymModule mod_new(Res *r, const Mod *proto)
{
    uint32_t id = r->count + 1;
    if (id >= MOD_PAGES * MOD_PAGE) return 0;
    uint32_t pg = id >> MOD_PAGE_SHIFT;
    if (!r->pages[pg]) {
        Mod *p = arena_push(&r->arena, (size_t)MOD_PAGE * sizeof(Mod));
        if (!p) return 0;
        memset(p, 0, (size_t)MOD_PAGE * sizeof(Mod));
        r->pages[pg] = p;
    }
    Mod *m = &r->pages[pg][id & (MOD_PAGE - 1)];
    *m = *proto;
    if (m->key == KEY_NONE) {
        m->tables = &r->empty;
        m->state = SYM_STATE_DONE;
        m->error = res_intern(r, "neither path nor id known", 25);
        if (!m->error) return 0;
    }
    atomic_store_release_u32(&r->count, id);
    if (m->key != KEY_NONE && !reg_insert(r, id)) return id; /* still usable, just not found again */
    return id;
}

static void q_push(Res *r, SymModule id, bool head);

/* Record a path learned later (reg_lock held). */
static void learn_path(Res *r, Mod *m, SymModule id, const char *path)
{
    if (*load_str((const char *const *)&m->path) || !*path) return;
    const char *name = display_name(r, path, NULL);
    if (!name) return;
    store_str(&m->path, path);
    store_str(&m->name, name);
    os_mutex_lock(&r->q_lock);
    /* read before the path was known: read again with it */
    if (m->read_without_path && !m->inq && atomic_load_acquire_u32(&m->state) == SYM_STATE_DONE) {
        m->reread = true;
        atomic_store_release_u32(&m->state, SYM_STATE_QUEUED);
        q_push(r, id, false);
        os_cond_signal(&r->q_cond);
    }
    os_mutex_unlock(&r->q_lock);
    bump_generation(r);
}

static SymModule r_add_module(Symbols *s, const SymModuleDesc *d)
{
    Res *r = (Res *)s;
    if (!d) return 0;
    os_mutex_lock(&r->reg_lock);
    bool has_id = module_id_valid(d->id_kind, d->id_len) && d->id_len <= MODULE_ID_MAX;
    bool has_path = d->path && d->path_len;
    const char *path = has_path ? res_intern(r, d->path, d->path_len) : r->s_empty;
    SymModule id = 0;
    if (!path) goto out;
    Mod probe;
    memset(&probe, 0, sizeof probe);
    probe.desc_flags = d->flags & SYM_DESC_SHARED_CACHE;
    probe.size = d->size;
    if (has_id) {
        probe.key = KEY_ID;
        probe.id.kind = d->id_kind;
        probe.id.len = d->id_len;
        memcpy(probe.id.b, d->id, d->id_len);
    } else if (has_path) {
        probe.key = KEY_PATH;
        probe.key_path = path;
        probe.epoch = d->epoch;
    }
    if (probe.key != KEY_NONE && (id = reg_find(r, &probe)) != 0) {
        if (has_path) learn_path(r, mod_get(r, id), id, path);
        goto out;
    }
    probe.path = path;
    probe.name = display_name(r, path, has_id ? &probe.id : NULL);
    probe.source = SYM_SOURCE_NONE;
    probe.debug_path = probe.error = probe.install_name = r->s_empty;
    if (probe.name) id = mod_new(r, &probe);
out:
    os_mutex_unlock(&r->reg_lock);
    return id;
}

/* An image found in a region (worker; ImgCtx.add_region_image). It is keyed
 * by (kind, id) like any module; an image without a valid id is
 * registered by its path alone. */
static SymModule add_cache_image(void *user, SymModule region, uint32_t index, const char *ipath,
                                 size_t ipath_len, const ImgId *iid, uint64_t isize)
{
    Res *r = user;
    os_mutex_lock(&r->reg_lock);
    SymModule id = 0;
    const char *path = res_intern(r, ipath, ipath_len);
    if (!path) goto out;
    Mod probe;
    memset(&probe, 0, sizeof probe);
    if (iid && module_id_valid(iid->kind, iid->len)) {
        probe.key = KEY_ID;
        probe.id = *iid;
        if ((id = reg_find(r, &probe)) != 0) {
            Mod *m = mod_get(r, id);
            if (!atomic_load_acquire_u32(&m->container) && atomic_load_acquire_u32(&m->state) != SYM_STATE_DONE) {
                atomic_store_release_u32(&m->cache_index, index);
                atomic_store_release_u32(&m->container, region);
            }
            learn_path(r, m, id, path);
            goto out;
        }
    }
    probe.size = isize;
    probe.path = path;
    probe.name = display_name(r, path, NULL);
    probe.container = region;
    probe.cache_index = index;
    probe.source = SYM_SOURCE_NONE;
    probe.debug_path = probe.error = probe.install_name = r->s_empty;
    if (probe.name) id = mod_new(r, &probe);
out:
    os_mutex_unlock(&r->reg_lock);
    return id;
}

/* ------------------------------------------------------------------ queue */

static void q_unlink(Res *r, SymModule id)
{
    Mod *m = mod_get(r, id);
    if (!m->inq) return;
    if (m->qprev) mod_get(r, m->qprev)->qnext = m->qnext; else atomic_store_release_u32(&r->qhead, m->qnext);
    if (m->qnext) mod_get(r, m->qnext)->qprev = m->qprev; else r->qtail = m->qprev;
    m->qprev = m->qnext = 0;
    m->inq = false;
}

static void q_push(Res *r, SymModule id, bool head)
{
    Mod *m = mod_get(r, id);
    q_unlink(r, id);
    if (head) {
        m->qnext = r->qhead;
        if (r->qhead) mod_get(r, r->qhead)->qprev = id; else r->qtail = id;
        atomic_store_release_u32(&r->qhead, id);
    } else {
        m->qprev = r->qtail;
        if (r->qtail) mod_get(r, r->qtail)->qnext = id; else atomic_store_release_u32(&r->qhead, id);
        r->qtail = id;
    }
    m->inq = true;
}

/* A lookup found no tables: queue the module, or move it to the front. */
static void request(Res *r, SymModule id, Mod *m)
{
    if (atomic_load_acquire_u32(&m->requested) && atomic_load_acquire_u32(&r->qhead) == id) return;
    os_mutex_lock(&r->q_lock);
    uint32_t st = atomic_load_acquire_u32(&m->state);
    if (!tables_of(m) && (st == SYM_STATE_UNREAD || st == SYM_STATE_QUEUED)) {
        atomic_store_release_u32(&m->requested, 1);
        atomic_store_release_u32(&m->state, SYM_STATE_QUEUED);
        q_push(r, id, true);
        os_cond_signal(&r->q_cond);
    }
    os_mutex_unlock(&r->q_lock);
}

/* ---------------------------------------------------------------- tables */

static Tables *tables_new(void)
{
    Arena a;
    if (!arena_init(&a, TABLES_RESERVE)) return NULL;
    Tables *t = arena_push(&a, sizeof *t);
    if (!t) { arena_release(&a); return NULL; }
    memset(t, 0, sizeof *t);
    t->arena = a;
    return t;
}

static void tables_free(Res *r, Tables *t)
{
    if (!t || t == &r->empty || t == &r->oom) return;
    if (t->debug_ops) t->debug_ops->close(t->debug);
    Arena a = t->arena;
    arena_release(&a);
}

/* Index of the last function starting at or below q, or -1. */
static int64_t func_floor(const Tables *t, uint64_t q)
{
    uint32_t lo = 0, hi = t->nfuncs;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (t->funcs[mid].start <= q) lo = mid + 1; else hi = mid;
    }
    return (int64_t)lo - 1;
}

static const Func *func_containing(const Tables *t, uint64_t q)
{
    int64_t i = func_floor(t, q);
    if (i < 0) return NULL;
    const Func *f = &t->funcs[i];
    if (f->size && q - f->start >= f->size) return NULL;
    return f;
}

static const Func *func_exact(const Tables *t, uint64_t start)
{
    int64_t i = func_floor(t, start);
    return i >= 0 && t->funcs[i].start == start ? &t->funcs[i] : NULL;
}

/* ------------------------------------------------------------- formats */

/* The format a module's id kind names; any thread. Module keys hold a Mach-O
 * id kind (a path-only module has none: the native format). */
static const ImgFormat *kind_format(const Mod *m)
{
    const ImgFormat *f = m->key == KEY_ID ? img_format_for_kind(m->id.kind) : NULL;
    return f ? f : img_format_native();
}

/* The format of a module for the any-thread questions (is_system_path, the
 * symbol prefix, library names): the one that read it, else by its kind.
 * Reads no tables: module_info may run while trim frees them (symbols.h). */
static const ImgFormat *mod_format(Mod *m)
{
    const ImgFormat *f = atomic_load_acquire_ptr((void *const *)&m->fmt);
    return f ? f : kind_format(m);
}

static void *fmt_state(Res *r, const ImgFormat *f)
{
    for (uint32_t i = 0; i < img_format_count(); i++) if (img_format_at(i) == f) return r->fmt_st[i];
    return NULL;
}

/* --------------------------------------------------------- debug index */

static uint32_t id_hash(const ImgId *k)
{
    return hash_bytes(k->b, k->len) ^ (k->kind * 0x9E3779B9u);
}

/* Open addressing over idx (entry + 1, 0 = empty); hcap a power of two of
 * at least twice nidx. Only the first entry of a key, in search-path order,
 * is inserted, so that is the one found. */
static const IdxEnt *idx_find(const Res *r, const ImgId *key)
{
    if (!r->nidx) return NULL;
    for (uint32_t h = id_hash(key) & (r->hcap - 1); r->idx_hash[h]; h = (h + 1) & (r->hcap - 1))
        if (img_id_equal(&r->idx[r->idx_hash[h] - 1].key, key)) return &r->idx[r->idx_hash[h] - 1];
    return NULL;
}

static void idx_hash_build(Res *r)
{
    uint32_t cap = 16;
    while (cap < r->nidx * 2) cap <<= 1;
    r->hcap = cap;
    memset(r->idx_hash, 0, (size_t)cap * sizeof *r->idx_hash);
    for (uint32_t i = 0; i < r->nidx; i++) {
        uint32_t h = id_hash(&r->idx[i].key) & (cap - 1);
        bool dup = false;
        for (; r->idx_hash[h]; h = (h + 1) & (cap - 1))
            if (img_id_equal(&r->idx[r->idx_hash[h] - 1].key, &r->idx[i].key)) { dup = true; break; }
        if (!dup) r->idx_hash[h] = i + 1;
    }
}

/* ImgCtx.index_add: false when the index is full. A path that cannot be
 * interned is left out. */
static bool ctx_index_add(void *user, const ImgId *key, const char *path, const char *sp)
{
    Res *r = user;
    if (r->nidx >= MAX_INDEX) return false;
    const char *ip = res_intern(r, path, strlen(path));
    if (!ip) return true;
    IdxEnt *e = &r->idx[r->nidx++];
    e->key = *key;
    e->path = ip;
    e->sp = sp;
    return true;
}

static const char *ctx_index_find(void *user, const ImgId *key, const char **sp)
{
    const IdxEnt *e = idx_find(user, key);
    if (!e) return NULL;
    *sp = e->sp;
    return e->path;
}

static const char *ctx_intern(void *user, const char *s, size_t len) { return res_intern(user, s, len); }

static const char *ctx_intern_synthetic(void *user, const char *mname, uint64_t start)
{
    return intern_synthetic(user, mname, start);
}

/* What a format is lent for a read (worker). */
static void ctx_init(Res *r, ImgCtx *c)
{
    c->user = r;
    c->scratch = &r->scratch;
    c->empty = r->s_empty;
    c->paths = r->wpaths;
    c->npaths = r->nwpaths;
    c->intern = ctx_intern;
    c->intern_synthetic = ctx_intern_synthetic;
    c->index_add = ctx_index_add;
    c->index_find = ctx_index_find;
    c->add_region_image = add_cache_image;
}

/* Index every debug file under the search paths (worker). */
static void idx_rebuild(Res *r, const char *const *paths, uint32_t npaths)
{
    memcpy(r->wpaths, paths, npaths * sizeof *paths);
    r->nwpaths = npaths;
    r->nidx = 0;
    ImgCtx c;
    ctx_init(r, &c);
    for (uint32_t i = 0; i < npaths; i++)
        for (uint32_t k = 0; k < img_format_count(); k++)
            img_format_at(k)->index_search_path(r->fmt_st[k], &c, paths[i]);
    idx_hash_build(r);
}

/* ------------------------------------------------------ reading a module */

static int rimg_cmp(const void *x, const void *y)
{
    uint64_t a = ((const RegionImg *)x)->start, b = ((const RegionImg *)y)->start;
    return a < b ? -1 : a > b;
}

/* A region's images by start, for region_find. */
static bool region_sort(Tables *t)
{
    uint32_t n = t->nrimgs;
    t->rsorted = n ? arena_push(&t->arena, (size_t)n * sizeof *t->rsorted) : NULL;
    if (n && !t->rsorted) return false;
    if (n) memcpy(t->rsorted, t->rimgs, (size_t)n * sizeof *t->rsorted);
    if (n) qsort(t->rsorted, n, sizeof *t->rsorted, rimg_cmp);
    return true;
}

static Tables *read_module(Res *r, Mod *m, SymModule id)
{
    Tables *t = tables_new();
    if (!t) return NULL;
    t->debug_path = r->s_empty;
    t->install_name = r->s_empty;
    t->error = r->s_empty;
    ImgCtx c;
    ctx_init(r, &c);
    const char *path = load_str((const char *const *)&m->path);
    const char *mname = load_str((const char *const *)&m->name);
    arena_reset(&r->scratch);
    bool ok;
    if (m->desc_flags & SYM_DESC_SHARED_CACHE) {
        const ImgFormat *f = kind_format(m);
        ImgRegionIn in = { id, path, mname, m->key == KEY_ID ? &m->id : NULL, 0 };
        t->fmt = f;
        if (f->read_region) ok = f->read_region(fmt_state(r, f), &c, &in, t) && region_sort(t);
        else { t->source = SYM_SOURCE_NONE; ok = true; }
    } else if (atomic_load_acquire_u32(&m->container)) {
        Mod *reg = mod_get(r, atomic_load_acquire_u32(&m->container));
        uint32_t index = atomic_load_acquire_u32(&m->cache_index);
        const ImgFormat *f = kind_format(reg);
        ImgRegionIn in = { atomic_load_acquire_u32(&m->container), load_str((const char *const *)&reg->path), mname,
                           reg->key == KEY_ID ? &reg->id : NULL, index };
        t->fmt = f;
        if (f->read_region_image) ok = f->read_region_image(fmt_state(r, f), &c, &in, t);
        else { t->source = SYM_SOURCE_NONE; ok = true; }
    } else {
        /* by the id's kind; a module known by path only by the file's head */
        const ImgFormat *f = m->key == KEY_ID ? kind_format(m) : img_format_probe_file(path);
        if (!f) f = img_format_native();
        const ImgId *expect = NULL;
        if (m->key == KEY_ID) expect = &m->id;
        else if (m->pinned) expect = &m->pinned_id;
        ImgFileIn in = { path, mname, expect };
        t->fmt = f;
        t->read_without_path = !*path;
        ok = f->read_file(fmt_state(r, f), &c, &in, t);
        if (m->key != KEY_ID && !m->pinned && t->found_id.kind != IMG_ID_NONE) {
            m->pinned_id = t->found_id;
            m->pinned = true;
        }
        if (ok) {
            m->debug_key = t->debug_key;
            m->debug_name = t->debug_name;
        }
    }
    arena_reset(&r->scratch);
    if (!ok) { tables_free(r, t); return NULL; }
    return t;
}

/* ------------------------------------------------------------ the worker */

static bool path_listed(const char *const *paths, uint32_t n, const char *p)
{
    for (uint32_t i = 0; i < n; i++) if (paths[i] == p) return true;
    return false;
}

/* After a search-path change: re-index, then queue the modules whose debug
 * information may change. Never the shared cache.
 * find_debug (with binary_path NULL: only the search paths) may touch files,
 * for PE the symbol-store layout, so it runs here without q_lock. This is the
 * worker, the only thread that writes a module's debug_key and debug_name and
 * publishes its tables. Trim may free the tables meanwhile, so only their
 * address is compared here, never read: the format and the answers so far come
 * from the module, and the state is checked again under q_lock. */
static void handle_paths(Res *r, const char *const *paths, uint32_t npaths)
{
    idx_rebuild(r, paths, npaths);
    ImgCtx c;
    ctx_init(r, &c);
    uint32_t n = atomic_load_acquire_u32(&r->count);
    for (SymModule id = 1; id <= n; id++) {
        Mod *m = mod_get(r, id);
        if ((m->desc_flags & SYM_DESC_SHARED_CACHE) || atomic_load_acquire_u32(&m->container)) continue;
        const Tables *t = tables_of(m);
        const ImgFormat *f = atomic_load_acquire_ptr((void *const *)&m->fmt);
        if (!t || t == &r->empty || t == &r->oom || !f || m->debug_key.kind == IMG_ID_NONE) continue;
        bool want;
        if (*load_str((const char *const *)&m->debug_path)) {
            const char *sp = load_str((const char *const *)&m->debug_sp);
            want = sp && !path_listed(paths, npaths, sp);
        } else {
            char found[RES_PATH_CAP];
            const char *fsp = NULL;
            want = f->find_debug(fmt_state(r, f), &c, NULL, &m->debug_key, m->debug_name, found, sizeof found, &fsp);
        }
        if (!want) continue;
        os_mutex_lock(&r->q_lock);
        if (tables_of(m) == t && !m->inq && atomic_load_acquire_u32(&m->state) == SYM_STATE_DONE) {
            m->reread = true;
            atomic_store_release_u32(&m->state, SYM_STATE_QUEUED);
            q_push(r, id, false);
        }
        os_mutex_unlock(&r->q_lock);
    }
}

/* q_lock held. */
static void publish(Res *r, SymModule id, Mod *m, Tables *t)
{
    atomic_store_release_u32(&m->source, t->source);
    atomic_store_release_u32(&m->mflags, t->mflags);
    atomic_store_release_u32(&m->function_count, t->function_count);
    store_str(&m->debug_path, t->debug_path);
    store_str(&m->error, t->error);
    store_str(&m->install_name, t->install_name);
    store_str(&m->debug_sp, t->debug_sp);
    if (t->fmt) atomic_store_release_ptr((void **)&m->fmt, (void *)t->fmt);
    m->read_without_path = t->read_without_path;
    Tables *old = tables_of(m);
    atomic_store_release_ptr((void **)&m->tables, t);
    atomic_store_release_u32(&m->state, SYM_STATE_DONE);
    if (old && old != &r->empty && old != &r->oom) { old->next = r->retired; r->retired = old; }
    /* the path arrived while this was read without one: read it again */
    if (t->read_without_path && *load_str((const char *const *)&m->path)) {
        m->reread = true;
        atomic_store_release_u32(&m->state, SYM_STATE_QUEUED);
        q_push(r, id, false);
    }
}

static void *worker_main(void *arg)
{
    Res *r = arg;
    os_mutex_lock(&r->q_lock);
    while (!r->stop) {
        if (r->paths_dirty) {
            const char *snap[MAX_PATHS];
            uint32_t n = r->npaths;
            memcpy(snap, r->paths, n * sizeof *snap);
            r->paths_dirty = false;
            os_mutex_unlock(&r->q_lock);
            handle_paths(r, snap, n);
            os_mutex_lock(&r->q_lock);
            continue;
        }
        SymModule id = r->qhead;
        if (!id) { os_cond_wait(&r->q_cond, &r->q_lock); continue; }
        Mod *m = mod_get(r, id);
        q_unlink(r, id);
        m->trim_mark = false;
        m->reread = false;
        atomic_store_release_u32(&m->state, SYM_STATE_READING);
        os_mutex_unlock(&r->q_lock);

        Tables *t = read_module(r, m, id);
        if (r->read_hook) r->read_hook(r->read_hook_user, id);
        if (t && t->learned_path) {
            os_mutex_lock(&r->reg_lock);
            learn_path(r, m, id, t->learned_path);
            os_mutex_unlock(&r->reg_lock);
        }

        os_mutex_lock(&r->q_lock);
        bool published = false;
        if (m->trim_mark || r->stop || !t) {
            /* trimmed while read (or out of memory): nothing of it appears */
            tables_free(r, t);
            if (!t && !m->trim_mark && !r->stop && !tables_of(m)) {
                /* out of memory: no tables until a trim makes it unread again,
                 * rather than retry forever */
                atomic_store_release_ptr((void **)&m->tables, &r->oom);
                store_str(&m->error, r->s_oom);
                atomic_store_release_u32(&m->state, SYM_STATE_DONE);
                published = true;
            } else {
                atomic_store_release_u32(&m->state, tables_of(m) ? SYM_STATE_DONE : SYM_STATE_UNREAD);
                if (!tables_of(m)) atomic_store_release_u32(&m->requested, 0);
            }
            m->trim_mark = false;
        } else {
            publish(r, id, m, t);
            published = true;
        }
        if (published) bump_generation(r);
        os_mutex_unlock(&r->q_lock);
        if (published && r->notify) r->notify(r->user);
        os_mutex_lock(&r->q_lock);
    }
    os_mutex_unlock(&r->q_lock);
    return NULL;
}

/* ---------------------------------------------------------------- lookup */

static void frame_str(const char *s, const char **p, uint32_t *len)
{
    *p = s;
    *len = s ? istr_len(s) : 0;
}

/* q is the offset to look up (already return-address adjusted). */
static SymStatus lookup_tables(Res *r, Mod *m, const Tables *t, uint64_t q, SymLookup *out)
{
    if (t->debug_ops) {
        ImgFrame f[IMG_MAX_FRAMES];
        bool trunc = false;
        int n = t->debug_ops->lookup(t->debug, q, f, SYM_INLINE_MAX < IMG_MAX_FRAMES ? SYM_INLINE_MAX : IMG_MAX_FRAMES, &trunc);
        if (n > 0) {
            uint64_t fs = f[n - 1].func_start;
            const Func *fe = func_exact(t, fs);
            /* Names (symbols.h): the symbol table (the debug file's first, read
             * into funcs), then the debug information's name, then
             * module+0x<start> */
            const char *real;
            bool synthetic = false;
            if (fe && !(fe->flags & SYM_FRAME_SYNTHETIC)) real = fe->name;
            else if (f[n - 1].name) real = f[n - 1].name;
            else if (fe) { real = fe->name; synthetic = true; }
            else { /* no name and no table entry: rare, so the string lock is fine here */
                real = intern_synthetic(r, load_str((const char *const *)&m->name), fs);
                if (!real) real = r->s_unknown;
                synthetic = true;
            }
            for (int i = 0; i < n; i++) {
                SymFrame *o = &out->frames[i];
                memset(o, 0, sizeof *o);
                bool last = i == n - 1;
                frame_str(last ? real : f[i].name ? f[i].name : r->s_unknown, &o->name, &o->name_len);
                frame_str(f[i].file, &o->file, &o->file_len);
                frame_str(f[i].decl_file, &o->decl_file, &o->decl_file_len);
                o->line = f[i].line;
                o->column = f[i].column;
                o->decl_line = f[i].decl_line;
                if (!last && f[i].inlined) o->flags |= SYM_FRAME_INLINED;
                if (last && synthetic) o->flags |= SYM_FRAME_SYNTHETIC;
                if (o->file && o->line) o->flags |= SYM_FRAME_HAS_LINE;
                o->func_start = fs;
                o->func_size = fe ? fe->size : 0;
            }
            out->count = (uint32_t)n;
            out->truncated = trunc;
            return SYM_RESOLVED;
        }
    }
    const Func *fe = func_containing(t, q);
    if (!fe) return SYM_NO_FUNC;
    SymFrame *o = &out->frames[0];
    memset(o, 0, sizeof *o);
    frame_str(fe->name, &o->name, &o->name_len);
    o->flags = fe->flags;
    o->func_start = fe->start;
    o->func_size = fe->size;
    if (fe->flags & SYM_FRAME_STUB) {
        frame_str(fe->stub_target, &o->stub_target, &o->stub_target_len);
        frame_str(fe->stub_library, &o->stub_library, &o->stub_library_len);
        o->stub_library_kind = fe->stub_kind;
    }
    out->count = 1;
    return SYM_RESOLVED;
}

static const RegionImg *region_find(const Tables *t, uint64_t q)
{
    uint32_t lo = 0, hi = t->nrimgs;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (t->rsorted[mid].start <= q) lo = mid + 1; else hi = mid;
    }
    if (lo == 0) return NULL;
    const RegionImg *ri = &t->rsorted[lo - 1];
    return q - ri->start < ri->size ? ri : NULL;
}

static SymStatus do_lookup(Res *r, SymModule id, uint64_t offset, uint32_t flags, SymLookup *out)
{
    memset(out, 0, offsetof(SymLookup, frames));
    out->asked = out->module = id;
    out->offset = out->image_offset = offset;
    Mod *m = mod_get(r, id);
    if (!m) {
        out->module_name = r->s_unknown;
        write_fallback(out->fallback, r->s_unknown, offset);
        return SYM_INVALID;
    }
    out->module_name = load_str((const char *const *)&m->name);
    write_fallback(out->fallback, out->module_name, offset);
    bool ra = (flags & SYM_LOOKUP_RETURN_ADDRESS) != 0;
    if (ra && offset == 0) return SYM_NO_FUNC;
    uint64_t q = ra ? offset - 1 : offset;
    Tables *t = tables_of(m);
    if (!t) { request(r, id, m); return SYM_PENDING; }
    if (m->desc_flags & SYM_DESC_SHARED_CACHE) {
        const RegionImg *ri = region_find(t, q);
        if (!ri) return SYM_NO_FUNC; /* a stub island or a gap: "<cache>+0x..." */
        Mod *im = mod_get(r, ri->id);
        out->module = ri->id;
        out->image_offset = offset - ri->start;
        out->module_name = load_str((const char *const *)&im->name);
        write_fallback(out->fallback, out->module_name, out->image_offset);
        q -= ri->start;
        m = im;
        t = tables_of(im);
        if (!t) { request(r, ri->id, im); return SYM_PENDING; }
    }
    return lookup_tables(r, m, t, q, out);
}

static SymStatus r_lookup(Symbols *s, SymModule m, uint64_t offset, uint32_t flags, SymLookup *out)
{
    return do_lookup((Res *)s, m, offset, flags, out);
}

static SymStatus r_function_range(Symbols *s, SymModule m, uint64_t offset, uint32_t flags, SymRange *out)
{
    SymLookup lk;
    SymStatus st = do_lookup((Res *)s, m, offset, flags, &lk);
    if (st != SYM_RESOLVED) return st;
    const SymFrame *f = &lk.frames[lk.count - 1];
    out->module = lk.module;
    out->reserved = 0;
    out->start = f->func_start;
    out->size = f->func_size;
    return SYM_RESOLVED;
}

static SymStatus r_leaf_state(Symbols *s, SymModule id, uint64_t offset, uint32_t *state)
{
    Res *r = (Res *)s;
    *state = SYM_LEAF_UNKNOWN;
    Mod *m = mod_get(r, id);
    if (!m) return SYM_INVALID;
    Tables *t = tables_of(m);
    if (!t) { request(r, id, m); return SYM_PENDING; }
    if (m->desc_flags & SYM_DESC_SHARED_CACHE) {
        const RegionImg *ri = region_find(t, offset);
        if (!ri) return SYM_NO_FUNC;
        Mod *im = mod_get(r, ri->id);
        t = tables_of(im);
        if (!t) { request(r, ri->id, im); return SYM_PENDING; }
        offset -= ri->start;
    }
    /* the empty and out-of-memory tables have no format: unknown */
    if (t->fmt && t->fmt->leaf_state) *state = t->fmt->leaf_state(t, offset);
    return SYM_RESOLVED;
}

/* ------------------------------------------------------------- imports */

typedef struct {
    Res             *r;
    const SymModule *images;
    uint32_t         n;
    uint32_t         requests;
} Ictx;

/* Ask for an image an answer depends on. */
static void need(Ictx *c, SymModule id, Mod *m)
{
    if (c->requests < IMPORT_REQUESTS) { c->requests++; request(c->r, id, m); }
}

static bool str_eq(const char *a, const char *b, size_t bl)
{
    return istr_len(a) == bl && memcmp(a, b, bl) == 0;
}

/* Whether a library name (len bytes) read by format f names this install
 * name: the format's rule, else byte-exact. */
static bool lib_match(const ImgFormat *f, const char *name, size_t len, const char *install_name)
{
    if (f && f->library_match) return f->library_match(name, len, install_name);
    return str_eq(install_name, name, len);
}

/* The first listed image with this install name (as format f wrote it). 0
 * none, -1 pending. */
static int64_t find_install(Ictx *c, const ImgFormat *f, const char *name, size_t len)
{
    for (uint32_t i = 0; i < c->n; i++) {
        Mod *m = mod_get(c->r, c->images[i]);
        Tables *t = tables_of(m);
        if (!t) { need(c, c->images[i], m); return -1; }
        if (m->desc_flags & SYM_DESC_SHARED_CACHE) {
            for (uint32_t k = 0; k < t->nrimgs; k++)
                if (lib_match(f, name, len, t->rimgs[k].install_name)) return t->rimgs[k].id;
            continue;
        }
        if (lib_match(f, name, len, t->install_name)) return c->images[i];
    }
    return 0;
}

/* raw: the name as the export table has it (with the format's symbol prefix). */
static SymStatus export_in(Ictx *c, SymModule img, const char *raw, size_t len, uint32_t depth, SymRange *out)
{
    if (depth > IMPORT_DEPTH) return SYM_NO_FUNC;
    Mod *m = mod_get(c->r, img);
    Tables *t = tables_of(m);
    if (!t) { need(c, img, m); return SYM_PENDING; }
    ImgExport e;
    /* the empty and out-of-memory tables have no format: no exports */
    if (t->fmt && t->fmt->export_find && t->fmt->export_find(t, raw, len, &e)) {
        if (e.kind != IMG_EXPORT_REEXPORT) {
            if (e.kind == IMG_EXPORT_ABSOLUTE) return SYM_NO_FUNC;
            SymLookup lk;
            SymStatus st = lookup_tables(c->r, m, t, e.offset, &lk);
            out->module = img;
            out->reserved = 0;
            if (st == SYM_RESOLVED) {
                out->start = lk.frames[lk.count - 1].func_start;
                out->size = lk.frames[lk.count - 1].func_size;
            } else {
                out->start = e.offset;
                out->size = 0;
            }
            return SYM_RESOLVED;
        }
        int64_t target = find_install(c, t->fmt, e.reexport_library, e.reexport_library_len);
        if (target < 0) return SYM_PENDING;
        if (target == 0) return SYM_NO_FUNC;
        if (e.reexport_name) return export_in(c, (SymModule)target, e.reexport_name, e.reexport_name_len, depth + 1, out);
        return export_in(c, (SymModule)target, raw, len, depth + 1, out);
    }
    bool pend = false;
    for (uint32_t i = 0; i < t->nlibs; i++) {
        if (!t->libs[i].reexport) continue;
        int64_t target = find_install(c, t->fmt, t->libs[i].name, istr_len(t->libs[i].name));
        if (target < 0) { pend = true; continue; }
        if (target == 0) continue;
        SymStatus st = export_in(c, (SymModule)target, raw, len, depth + 1, out);
        if (st == SYM_RESOLVED) return st;
        if (st == SYM_PENDING) pend = true;
    }
    return pend ? SYM_PENDING : SYM_NO_FUNC;
}

static SymStatus import_raw(Ictx *c, SymModule from, uint32_t kind, const char *library, const char *raw,
                            size_t len, SymRange *out)
{
    switch (kind) {
    case SYM_LIB_SELF:
        return export_in(c, from, raw, len, 0, out);
    case SYM_LIB_NAMED: {
        /* the library as the importing image's format writes it */
        int64_t t = find_install(c, mod_format(mod_get(c->r, from)), library, strlen(library));
        if (t < 0) return SYM_PENDING;
        return t ? export_in(c, (SymModule)t, raw, len, 0, out) : SYM_NO_FUNC;
    }
    case SYM_LIB_MAIN:
        for (uint32_t i = 0; i < c->n; i++) {
            Mod *m = mod_get(c->r, c->images[i]);
            if (m->desc_flags & SYM_DESC_SHARED_CACHE) continue; /* cache images are dylibs */
            Tables *t = tables_of(m);
            if (!t) { need(c, c->images[i], m); return SYM_PENDING; }
            if (t->flags & IMG_TABLES_EXECUTABLE) return export_in(c, c->images[i], raw, len, 0, out);
        }
        return SYM_NO_FUNC;
    default: { /* SYM_LIB_FLAT */
        bool pend = false;
        for (uint32_t i = 0; i < c->n; i++) {
            Mod *m = mod_get(c->r, c->images[i]);
            Tables *t = tables_of(m);
            if (!t) { need(c, c->images[i], m); pend = true; continue; }
            if (m->desc_flags & SYM_DESC_SHARED_CACHE) {
                for (uint32_t k = 0; k < t->nrimgs; k++) {
                    SymStatus st = export_in(c, t->rimgs[k].id, raw, len, 0, out);
                    if (st == SYM_RESOLVED) return pend ? SYM_PENDING : st;
                    if (st == SYM_PENDING) pend = true;
                    if (pend && c->requests >= IMPORT_REQUESTS) return SYM_PENDING;
                }
                continue;
            }
            SymStatus st = export_in(c, c->images[i], raw, len, 0, out);
            if (st == SYM_RESOLVED) return pend ? SYM_PENDING : st;
            if (st == SYM_PENDING) pend = true;
        }
        return pend ? SYM_PENDING : SYM_NO_FUNC;
    }
    }
}

static SymStatus r_resolve_import(Symbols *s, const SymModule *images, uint32_t image_count, SymModule from,
                                  uint32_t kind, const char *library, const char *symbol, SymRange *out)
{
    Res *r = (Res *)s;
    if (!symbol || !library || kind > SYM_LIB_FLAT || (kind == SYM_LIB_NAMED && !*library) ||
        !mod_get(r, from) || (image_count && !images))
        return SYM_INVALID;
    for (uint32_t i = 0; i < image_count; i++) if (!mod_get(r, images[i])) return SYM_INVALID;
    Ictx c = { r, images, image_count, 0 };
    /* the export table has the raw name: try with the importing image's
     * format's prefix put back ("_" Mach-O), then as given */
    const char *pre = mod_format(mod_get(r, from))->symbol_prefix;
    size_t pl = pre ? strlen(pre) : 0;
    size_t sl = strlen(symbol);
    if (!pl) return import_raw(&c, from, kind, library, symbol, sl, out);
    char buf[1024];
    char *raw = sl + pl + 1 <= sizeof buf ? buf : malloc(sl + pl + 1);
    if (!raw) return SYM_NO_FUNC;
    memcpy(raw, pre, pl);
    memcpy(raw + pl, symbol, sl + 1);
    SymStatus st = import_raw(&c, from, kind, library, raw, sl + pl, out);
    if (st == SYM_NO_FUNC) st = import_raw(&c, from, kind, library, symbol, sl, out);
    if (raw != buf) free(raw);
    return st;
}

/* ---------------------------------------------------------------- status */

static uint64_t r_generation(const Symbols *s)
{
    return atomic_load_acquire_u64(&((const Res *)s)->generation);
}

static uint32_t r_module_count(const Symbols *s)
{
    return atomic_load_acquire_u32(&((const Res *)s)->count);
}

static int r_module_info(const Symbols *s, SymModule id, SymModuleInfo *out)
{
    Res *r = (Res *)s;
    Mod *m = mod_get(r, id);
    if (!m) return 0;
    memset(out, 0, sizeof *out);
    frame_str(load_str((const char *const *)&m->name), &out->name, &out->name_len);
    frame_str(load_str((const char *const *)&m->path), &out->path, &out->path_len);
    frame_str(load_str((const char *const *)&m->debug_path), &out->debug_path, &out->debug_path_len);
    frame_str(load_str((const char *const *)&m->error), &out->error, &out->error_len);
    frame_str(load_str((const char *const *)&m->install_name), &out->install_name, &out->install_name_len);
    if (m->key == KEY_ID) {
        memcpy(out->id, m->id.b, m->id.len);
        out->id_kind = m->id.kind;
        out->id_len = m->id.len;
    }
    out->size = m->size;
    out->container = atomic_load_acquire_u32(&m->container);
    out->state = atomic_load_acquire_u32(&m->state);
    out->source = atomic_load_acquire_u32(&m->source);
    out->function_count = atomic_load_acquire_u32(&m->function_count);
    uint32_t f = atomic_load_acquire_u32(&m->mflags);
    if (out->id_kind != MODULE_ID_NONE) f |= SYM_MODULE_ID_KNOWN;
    if (m->desc_flags & SYM_DESC_SHARED_CACHE) f |= SYM_MODULE_CACHE_REGION | SYM_MODULE_SYSTEM;
    if (out->container) f |= SYM_MODULE_SHARED_CACHE | SYM_MODULE_SYSTEM;
    if (mod_format(m)->is_system_path(out->path)) f |= SYM_MODULE_SYSTEM;
    out->flags = f;
    return 1;
}

/* ---------------------------------------------------------- search paths */

static int r_add_search_path(Symbols *s, const char *path)
{
    Res *r = (Res *)s;
    if (!path || !*path) return 0;
    const char *p = res_intern(r, path, strlen(path));
    if (!p) return 0;
    os_mutex_lock(&r->q_lock);
    int ok = r->npaths < MAX_PATHS && !path_listed(r->paths, r->npaths, p);
    if (ok) {
        r->paths[r->npaths++] = p;
        r->paths_dirty = true;
        os_cond_signal(&r->q_cond);
    }
    os_mutex_unlock(&r->q_lock);
    if (ok) bump_generation(r);
    return ok;
}

static int r_remove_search_path(Symbols *s, const char *path)
{
    Res *r = (Res *)s;
    if (!path) return 0;
    const char *p = res_intern(r, path, strlen(path));
    if (!p) return 0;
    os_mutex_lock(&r->q_lock);
    int ok = 0;
    for (uint32_t i = 0; i < r->npaths; i++) {
        if (r->paths[i] != p) continue;
        memmove(&r->paths[i], &r->paths[i + 1], (r->npaths - i - 1) * sizeof *r->paths);
        r->npaths--;
        r->paths_dirty = true;
        os_cond_signal(&r->q_cond);
        ok = 1;
        break;
    }
    os_mutex_unlock(&r->q_lock);
    if (ok) bump_generation(r);
    return ok;
}

/* ---------------------------------------------------------------- trim */

static void r_trim(Symbols *s, const SymModule *keep, uint32_t keep_count)
{
    Res *r = (Res *)s;
    uint32_t n = atomic_load_acquire_u32(&r->count);
    uint8_t *mark = calloc((size_t)n + 1, 1); /* transient, not session data */
    if (!mark) return;
    for (uint32_t i = 0; i < keep_count; i++) if (keep && keep[i] && keep[i] <= n) mark[keep[i]] = 1;
    os_mutex_lock(&r->q_lock);
    for (SymModule id = 1; id <= n; id++) {
        Mod *m = mod_get(r, id);
        uint32_t ct = atomic_load_acquire_u32(&m->container);
        if (mark[id] || (ct && ct <= n && mark[ct])) continue;
        Tables *t = tables_of(m);
        if (t == &r->empty) continue;
        uint32_t st = atomic_load_acquire_u32(&m->state);
        q_unlink(r, id);
        if (st == SYM_STATE_READING) m->trim_mark = true;
        if (t) {
            atomic_store_release_ptr((void **)&m->tables, NULL);
            tables_free(r, t);
        }
        m->reread = false;
        if (st != SYM_STATE_READING) {
            atomic_store_release_u32(&m->state, SYM_STATE_UNREAD);
            atomic_store_release_u32(&m->requested, 0);
        }
    }
    while (r->retired) {
        Tables *t = r->retired;
        r->retired = t->next;
        tables_free(r, t);
    }
    os_mutex_unlock(&r->q_lock);
    free(mark);
    bump_generation(r);
}

/* ------------------------------------------------------------- lifetime */

static void r_destroy(Symbols *s)
{
    Res *r = (Res *)s;
    os_mutex_lock(&r->q_lock);
    r->stop = true;
    os_cond_broadcast(&r->q_cond);
    os_mutex_unlock(&r->q_lock);
    os_thread_join(&r->worker);
    uint32_t n = r->count;
    for (SymModule id = 1; id <= n; id++) tables_free(r, mod_get(r, id)->tables);
    while (r->retired) {
        Tables *t = r->retired;
        r->retired = t->next;
        tables_free(r, t);
    }
    for (uint32_t i = 0; i < img_format_count(); i++) img_format_at(i)->destroy(r->fmt_st[i]);
    arena_release(&r->arena);
    arena_release(&r->strs);
    arena_release(&r->scratch);
    arena_release(&r->idx_arena);
    os_mutex_destroy(&r->reg_lock);
    os_mutex_destroy(&r->str_lock);
    os_mutex_destroy(&r->q_lock);
    os_mutex_destroy(&r->gen_lock);
    os_cond_destroy(&r->q_cond);
    free(r);
}

static const SymbolsOps g_ops = {
    r_add_module, r_lookup, r_function_range, r_resolve_import, r_generation, r_module_count,
    r_module_info, r_add_search_path, r_remove_search_path, r_trim, r_destroy, r_leaf_state,
};

Symbols *symbols_create(SymNotifyFn notify, void *user)
{
    Res *r = calloc(1, sizeof *r); /* the instance header; every table is in arenas */
    if (!r) return NULL;
    r->base.ops = &g_ops;
    r->notify = notify;
    r->user = user;
    bool ok = arena_init(&r->arena, (size_t)256 << 20) && arena_init(&r->strs, (size_t)1 << 30) &&
              arena_init(&r->scratch, (size_t)1 << 32) &&
              arena_init(&r->idx_arena, (size_t)MAX_INDEX * (sizeof(IdxEnt) + 2 * sizeof(uint32_t)) + 4096);
    if (ok) {
        r->pages = arena_push(&r->arena, (size_t)MOD_PAGES * sizeof *r->pages);
        r->reg_cap = 1024;
        r->reg = arena_push(&r->arena, (size_t)r->reg_cap * sizeof *r->reg);
        r->scap = 4096;
        r->sb = arena_push(&r->strs, (size_t)r->scap * sizeof *r->sb);
        r->idx = arena_push(&r->idx_arena, (size_t)MAX_INDEX * sizeof(IdxEnt));
        r->idx_hash = arena_push(&r->idx_arena, (size_t)MAX_INDEX * 2 * sizeof(uint32_t));
        ok = r->pages && r->reg && r->sb && r->idx && r->idx_hash;
    }
    if (ok) {
        memset(r->pages, 0, (size_t)MOD_PAGES * sizeof *r->pages);
        memset(r->reg, 0, (size_t)r->reg_cap * sizeof *r->reg);
        memset(r->sb, 0, (size_t)r->scap * sizeof *r->sb);
        r->s_empty = intern_locked(r, "", 0);
        r->s_unknown = intern_locked(r, "?", 1);
        r->s_oom = intern_locked(r, "out of memory", 13);
        ok = r->s_empty && r->s_unknown && r->s_oom;
        r->empty.debug_path = r->empty.error = r->empty.install_name = r->s_empty;
        r->oom.debug_path = r->oom.install_name = r->s_empty;
        r->oom.error = r->s_oom;
    }
    /* the formats' private state, before the worker starts */
    for (uint32_t i = 0; ok && i < img_format_count(); i++) ok = (r->fmt_st[i] = img_format_at(i)->create()) != NULL;
    if (ok) {
        /* init in order; on a failure destroy what was made */
        bool m0 = os_mutex_init(&r->reg_lock);
        bool m1 = m0 && os_mutex_init(&r->str_lock);
        bool m2 = m1 && os_mutex_init(&r->q_lock);
        bool m3 = m2 && os_mutex_init(&r->gen_lock);
        bool c0 = m3 && os_cond_init(&r->q_cond);
        if (c0 && os_thread_start(&r->worker, worker_main, r)) return &r->base;
        if (c0) os_cond_destroy(&r->q_cond);
        if (m3) os_mutex_destroy(&r->gen_lock);
        if (m2) os_mutex_destroy(&r->q_lock);
        if (m1) os_mutex_destroy(&r->str_lock);
        if (m0) os_mutex_destroy(&r->reg_lock);
    }
    for (uint32_t i = 0; i < img_format_count(); i++) if (r->fmt_st[i]) img_format_at(i)->destroy(r->fmt_st[i]);
    if (r->arena.first) arena_release(&r->arena);
    if (r->strs.first) arena_release(&r->strs);
    if (r->scratch.first) arena_release(&r->scratch);
    if (r->idx_arena.first) arena_release(&r->idx_arena);
    free(r);
    return NULL;
}

void resolver_set_read_hook(Symbols *s, void (*fn)(void *user, SymModule id), void *user)
{
    Res *r = (Res *)s;
    os_mutex_lock(&r->q_lock); /* the worker reads the hook after taking a module under this lock */
    r->read_hook = fn;
    r->read_hook_user = user;
    os_mutex_unlock(&r->q_lock);
}
