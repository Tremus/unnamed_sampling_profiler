/* The real symbols.h implementation (plan 3.5, 4.8): ties the Mach-O reader
 * (macho.c), the dSYM reader (dsym.c) and the shared cache reader
 * (shared_cache.c) together behind a lookup that never waits for a file.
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
 *     dSYM's (dsym_map_strings), so lookups never intern.
 *   - The worker reads modules from a queue in order of demand (head = most
 *     recently asked). Only the worker touches files and SharedCache objects,
 *     so cache access is serialised by construction.
 *   - A shared cache region's tables list its images, each registered here as
 *     a module of its own (container = the region); an image's tables are
 *     copied out of the SharedCache when it is first asked for.
 *
 * Locks: reg_lock, q_lock and gen_lock may each take str_lock; reg_lock may be
 * held while taking q_lock or gen_lock; q_lock may be held while taking
 * gen_lock. Nothing takes reg_lock while holding q_lock. */
#include "symbols/symbols.h"

#include <dirent.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "base/arena.h"
#include "base/atomic.h"
#include "symbols/dsym.h"
#include "symbols/macho.h"
#include "symbols/resolver_test.h"
#include "symbols/shared_cache.h"
#include "symbols/unwind.h"

#define MOD_PAGE_SHIFT  10u
#define MOD_PAGE        (1u << MOD_PAGE_SHIFT)
#define MOD_PAGES       16384u              /* 16M module ids */
#define MAX_PATHS       256u
#define MAX_CACHES      16u
#define MAX_INDEX       (1u << 20)          /* dSYM files indexed from search paths */
#define IMPORT_DEPTH    8u
#define IMPORT_REQUESTS 16u                 /* images queued by one resolve_import */
#define TABLES_RESERVE  ((size_t)4 << 20)   /* first block; arenas chain beyond */
#define PATH_CAP        4096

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

typedef struct {
    uint64_t    start, size;        /* size 0 = unknown */
    const char *name;               /* interned, never NULL */
    const char *stub_target;        /* stubs only */
    const char *stub_library;       /* stubs only */
    uint32_t    flags;              /* SYM_FRAME_SYNTHETIC, SYM_FRAME_STUB */
    uint32_t    stub_kind;          /* SymLibraryKind */
} Func;

typedef struct {
    const char *name;               /* interned install name as written */
    uint32_t    reexport;
} Lib;

typedef struct {
    uint64_t    start, size;        /* from the cache base; size 0 = unknown */
    SymModule   id;
    uint32_t    pad;
    const char *install_name;       /* the cache's path of the image (interned) */
} RegionImg;

typedef struct Tables Tables;
struct Tables {
    Tables        *next;            /* retired list */
    Arena          arena;
    bool           has_dsym;
    Dsym           dsym;
    Func          *funcs;    uint32_t nfuncs;
    Lib           *libs;     uint32_t nlibs;
    const uint8_t *exports;  size_t   exports_size;
    uint32_t       filetype;
    const char    *install_name;    /* "" for none */
    RegionImg     *rimgs;    uint32_t nrimgs;   /* cache order */
    RegionImg     *rsorted;                     /* the same, sorted by start */
    UnwindTable    leaf;                        /* leaf_state (plan 5.4.1); empty when unknown */
    /* summary, copied into the Mod at publish */
    uint32_t       source, mflags, function_count;
    const char    *debug_path, *error;
    const char    *dsym_sp;         /* search path the dSYM came from, or NULL */
    const char    *learned_path;    /* a cache region's file, when it had no path */
    bool           read_without_path;
};

/* ---------------------------------------------------------------- modules */

enum { KEY_NONE = 0, KEY_UUID = 1, KEY_PATH = 2 };

typedef struct {
    /* fixed at registration */
    uint32_t    key;                /* KEY_* */
    uint32_t    desc_flags;         /* SYM_DESC_* */
    uint8_t     uuid[16];
    uint64_t    size;
    uint32_t    epoch;
    const char *key_path;           /* interned, KEY_PATH only */
    /* any thread, atomic */
    const char *path, *name;        /* interned; path "" when unknown */
    uint32_t    container, cache_index; /* cache_index stored before container */
    uint32_t    state, requested;
    Tables     *tables;
    uint32_t    source, mflags, function_count;
    const char *debug_path, *error, *install_name;
    /* q_lock */
    SymModule   qprev, qnext;
    bool        inq, trim_mark, reread, read_without_path;
    const char *dsym_sp;
    /* worker only */
    bool        pinned;
    uint8_t     pinned_uuid[16];
} Mod;

typedef struct {
    uint8_t     uuid[16];
    const char *path;               /* the DWARF file */
    const char *sp;                 /* search path it was found under */
} IdxEnt;

typedef struct {
    uint8_t      uuid[16];
    SharedCache *c;
} CacheEnt;

typedef struct {
    Symbols         base;
    SymNotifyFn     notify;
    void           *user;

    pthread_mutex_t reg_lock, str_lock, q_lock, gen_lock;
    pthread_cond_t  q_cond;
    pthread_t       worker;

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
    Arena           scratch;        /* MachO tables of the file being read */
    Arena           idx_arena;
    IdxEnt         *idx;
    uint32_t        nidx;
    uint32_t       *idx_hash;       /* 2 * MAX_INDEX slots, hcap in use */
    uint32_t        hcap;
    CacheEnt        caches[MAX_CACHES];
    uint32_t        ncaches;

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
    pthread_mutex_lock(&r->gen_lock);
    atomic_store_release_u64(&r->generation, r->generation + 1);
    pthread_mutex_unlock(&r->gen_lock);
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

static const char *intern(Res *r, const char *s, size_t len)
{
    pthread_mutex_lock(&r->str_lock);
    const char *p = intern_locked(r, s, len);
    pthread_mutex_unlock(&r->str_lock);
    return p;
}

static const char *intern_cb(void *user, const char *s) { return intern(user, s, strlen(s)); }

/* a followed by b */
static const char *intern_cat(Res *r, const char *a, size_t al, const char *b, size_t bl)
{
    char buf[1024];
    char *p = al + bl <= sizeof buf ? buf : malloc(al + bl + 1);
    if (!p) return NULL;
    memcpy(p, a, al);
    memcpy(p + al, b, bl);
    const char *s = intern(r, p, al + bl);
    if (p != buf) free(p);
    return s;
}

/* The linker's name without the Mach-O underscore (plan 4.8 Names). */
static const char *strip_us(const char *s, uint32_t *len)
{
    if (*len && s[0] == '_') { (*len)--; return s + 1; }
    return s;
}

static const char *intern_synthetic(Res *r, const char *mname, uint64_t start)
{
    char suf[24];
    int n = snprintf(suf, sizeof suf, "+0x%llx", (unsigned long long)start);
    return intern_cat(r, mname, strlen(mname), suf, (size_t)n);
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
    if (m->key == KEY_UUID) return hash_bytes(m->uuid, 16);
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
        if (probe->key == KEY_UUID ? memcmp(m->uuid, probe->uuid, 16) == 0
                                   : m->key_path == probe->key_path && m->epoch == probe->epoch)
            return r->reg[h];
    }
    return 0;
}

static const char *display_name(Res *r, const char *path, const uint8_t *uuid)
{
    if (*path) {
        const char *b = strrchr(path, '/');
        b = b ? b + 1 : path;
        return intern(r, b, strlen(b));
    }
    if (uuid) {
        char hex[9];
        snprintf(hex, sizeof hex, "%02X%02X%02X%02X", uuid[0], uuid[1], uuid[2], uuid[3]);
        return intern(r, hex, 8);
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
        m->error = intern(r, "neither path nor UUID known", 27);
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
    pthread_mutex_lock(&r->q_lock);
    /* read before the path was known: read again with it */
    if (m->read_without_path && !m->inq && atomic_load_acquire_u32(&m->state) == SYM_STATE_DONE) {
        m->reread = true;
        atomic_store_release_u32(&m->state, SYM_STATE_QUEUED);
        q_push(r, id, false);
        pthread_cond_signal(&r->q_cond);
    }
    pthread_mutex_unlock(&r->q_lock);
    bump_generation(r);
}

static SymModule r_add_module(Symbols *s, const SymModuleDesc *d)
{
    Res *r = (Res *)s;
    if (!d) return 0;
    pthread_mutex_lock(&r->reg_lock);
    bool has_uuid = (d->flags & SYM_DESC_UUID_KNOWN) != 0;
    bool has_path = d->path && d->path_len;
    const char *path = has_path ? intern(r, d->path, d->path_len) : r->s_empty;
    SymModule id = 0;
    if (!path) goto out;
    Mod probe;
    memset(&probe, 0, sizeof probe);
    probe.desc_flags = d->flags & (SYM_DESC_UUID_KNOWN | SYM_DESC_SHARED_CACHE);
    probe.size = d->size;
    if (has_uuid) {
        probe.key = KEY_UUID;
        memcpy(probe.uuid, d->uuid, 16);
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
    probe.name = display_name(r, path, has_uuid ? d->uuid : NULL);
    probe.source = SYM_SOURCE_NONE;
    probe.debug_path = probe.error = probe.install_name = r->s_empty;
    if (probe.name) id = mod_new(r, &probe);
out:
    pthread_mutex_unlock(&r->reg_lock);
    return id;
}

/* An image found in a cache region (worker). */
static SymModule add_cache_image(Res *r, SymModule region, uint32_t index, const SharedCacheImage *img)
{
    pthread_mutex_lock(&r->reg_lock);
    SymModule id = 0;
    const char *path = intern(r, img->path, img->path_len);
    if (!path) goto out;
    Mod probe;
    memset(&probe, 0, sizeof probe);
    if (img->has_uuid) {
        probe.key = KEY_UUID;
        probe.desc_flags = SYM_DESC_UUID_KNOWN;
        memcpy(probe.uuid, img->uuid, 16);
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
    probe.size = img->text_size;
    probe.path = path;
    probe.name = display_name(r, path, NULL);
    probe.container = region;
    probe.cache_index = index;
    probe.source = SYM_SOURCE_NONE;
    probe.debug_path = probe.error = probe.install_name = r->s_empty;
    if (probe.name) id = mod_new(r, &probe);
out:
    pthread_mutex_unlock(&r->reg_lock);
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
    pthread_mutex_lock(&r->q_lock);
    uint32_t st = atomic_load_acquire_u32(&m->state);
    if (!tables_of(m) && (st == SYM_STATE_UNREAD || st == SYM_STATE_QUEUED)) {
        atomic_store_release_u32(&m->requested, 1);
        atomic_store_release_u32(&m->state, SYM_STATE_QUEUED);
        q_push(r, id, true);
        pthread_cond_signal(&r->q_cond);
    }
    pthread_mutex_unlock(&r->q_lock);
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
    if (t->has_dsym) dsym_close(&t->dsym);
    Arena a = t->arena;
    arena_release(&a);
}

static int func_cmp(const void *x, const void *y)
{
    const Func *a = x, *b = y;
    if (a->start != b->start) return a->start < b->start ? -1 : 1;
    /* a stub wins over a plain start at the same offset */
    return (int)(b->flags & SYM_FRAME_STUB) - (int)(a->flags & SYM_FRAME_STUB);
}

static int u64_cmp(const void *x, const void *y)
{
    uint64_t a = *(const uint64_t *)x, b = *(const uint64_t *)y;
    return a < b ? -1 : a > b;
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

static const char *set_error(Res *r, const char *a, const char *b)
{
    char buf[512];
    if (a && b) snprintf(buf, sizeof buf, "%s; %s", a, b);
    else snprintf(buf, sizeof buf, "%s", a ? a : b ? b : "");
    return intern(r, buf, strlen(buf));
}

/* --------------------------------------------------------- dSYM index */

/* Open addressing over idx (entry + 1, 0 = empty); hcap a power of two of
 * at least twice nidx. Only the first entry of a UUID, in search-path order,
 * is inserted, so that is the one found. */
static const IdxEnt *idx_find(const Res *r, const uint8_t uuid[16])
{
    if (!r->nidx) return NULL;
    for (uint32_t h = hash_bytes(uuid, 16) & (r->hcap - 1); r->idx_hash[h]; h = (h + 1) & (r->hcap - 1))
        if (memcmp(r->idx[r->idx_hash[h] - 1].uuid, uuid, 16) == 0) return &r->idx[r->idx_hash[h] - 1];
    return NULL;
}

static void idx_hash_build(Res *r)
{
    uint32_t cap = 16;
    while (cap < r->nidx * 2) cap <<= 1;
    r->hcap = cap;
    memset(r->idx_hash, 0, (size_t)cap * sizeof *r->idx_hash);
    for (uint32_t i = 0; i < r->nidx; i++) {
        uint32_t h = hash_bytes(r->idx[i].uuid, 16) & (cap - 1);
        bool dup = false;
        for (; r->idx_hash[h]; h = (h + 1) & (cap - 1))
            if (memcmp(r->idx[r->idx_hash[h] - 1].uuid, r->idx[i].uuid, 16) == 0) { dup = true; break; }
        if (!dup) r->idx_hash[h] = i + 1;
    }
}

static bool has_suffix(const char *s, const char *suf)
{
    size_t n = strlen(s), m = strlen(suf);
    return n >= m && strcmp(s + n - m, suf) == 0;
}

static void idx_bundle(Res *r, const char *bundle, const char *sp)
{
    char dir[PATH_CAP], path[PATH_CAP];
    if (snprintf(dir, sizeof dir, "%s/Contents/Resources/DWARF", bundle) >= (int)sizeof dir) return;
    DIR *dp = opendir(dir);
    if (!dp) return;
    struct dirent *de;
    int seen = 0;
    while (seen < 64 && r->nidx < MAX_INDEX && (de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (snprintf(path, sizeof path, "%s/%s", dir, de->d_name) >= (int)sizeof path) continue;
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        seen++;
        uint8_t u[32][16];
        int n = dsym_file_uuids(path, u, 32);
        const char *ip = n ? intern(r, path, strlen(path)) : NULL;
        for (int i = 0; i < n && ip && r->nidx < MAX_INDEX; i++) {
            IdxEnt *e = &r->idx[r->nidx++];
            memcpy(e->uuid, u[i], 16);
            e->path = ip;
            e->sp = sp;
        }
    }
    closedir(dp);
}

/* Index every dSYM under the search paths (worker). */
static void idx_rebuild(Res *r, const char *const *paths, uint32_t npaths)
{
    r->nidx = 0;
    for (uint32_t i = 0; i < npaths; i++) {
        char p[PATH_CAP];
        size_t n = strlen(paths[i]);
        while (n > 1 && paths[i][n - 1] == '/') n--;
        if (n >= sizeof p) continue;
        memcpy(p, paths[i], n);
        p[n] = 0;
        if (has_suffix(p, ".dSYM")) { idx_bundle(r, p, paths[i]); continue; }
        DIR *dp = opendir(p);
        if (!dp) continue;
        struct dirent *de;
        int entries = 0;
        while (entries < 65536 && (de = readdir(dp)) != NULL) {
            entries++;
            char b[PATH_CAP];
            if (!has_suffix(de->d_name, ".dSYM")) continue;
            if (snprintf(b, sizeof b, "%s/%s", p, de->d_name) >= (int)sizeof b) continue;
            idx_bundle(r, b, paths[i]);
        }
        closedir(dp);
    }
    idx_hash_build(r);
}

/* ------------------------------------------------------ reading a file */

typedef struct { uint64_t offset; const char *name; uint32_t len; uint32_t ext; } NameCand;

/* Name at an exact offset from a sorted list: N_EXT first, then table order. */
static const NameCand *pick_name(const NameCand *c, uint32_t n, uint32_t *cur, uint64_t off)
{
    while (*cur < n && c[*cur].offset < off) (*cur)++;
    const NameCand *best = NULL;
    for (uint32_t i = *cur; i < n && c[i].offset == off; i++)
        if (!best || (c[i].ext && !best->ext)) best = &c[i];
    return best;
}

/* The leaf unwind table (unwind.h) of a file image: its __TEXT from the slice
 * (header at offset 0) and LC_FUNCTION_STARTS only, so an image without
 * function starts answers SYM_LEAF_UNKNOWN everywhere (R4). */
static bool build_leaf_file(Tables *t, const MachO *bin)
{
    for (uint32_t i = 0; i < bin->nsegs; i++) {
        const MachOSegment *sg = &bin->segs[i];
        if (strcmp(sg->name, "__TEXT") != 0) continue;
        if (sg->fileoff != 0 || !bin->size) return true;
        UnwindImage im;
        uint64_t size = sg->filesize < bin->size ? sg->filesize : bin->size;
        if (!unwind_image_from_header(&im, bin->data, size)) return true;
        im.starts = bin->func_starts;
        im.nstarts = bin->nfunc_starts;
        return unwind_build(&im, &t->arena, &t->leaf);
    }
    return true;
}

static bool read_binary_tables(Res *r, Tables *t, const MachO *bin, bool bin_ok, const char *mname)
{
    const Dsym *d = t->has_dsym ? &t->dsym : NULL;
    Arena *sa = &r->scratch;
    /* candidate starts: function starts, code symbols, the dSYM's code symbols */
    size_t ncand = (bin_ok ? (size_t)bin->nfunc_starts + bin->nsyms : 0) + (d ? d->nsyms : 0);
    uint64_t *starts = ncand ? arena_push(sa, ncand * sizeof *starts) : NULL;
    NameCand *bn = bin_ok && bin->nsyms ? arena_push(sa, (size_t)bin->nsyms * sizeof *bn) : NULL;
    if ((ncand && !starts) || (bin_ok && bin->nsyms && !bn)) return false;
    size_t ns = 0;
    uint32_t nbn = 0;
    if (bin_ok) {
        for (uint32_t i = 0; i < bin->nfunc_starts; i++) starts[ns++] = bin->func_starts[i];
        for (uint32_t i = 0; i < bin->nsyms; i++) {
            const MachOSymbol *s = &bin->syms[i];
            if (!s->is_code) continue;
            starts[ns++] = s->offset;
            bn[nbn].offset = s->offset; bn[nbn].name = s->name; bn[nbn].len = s->name_len;
            bn[nbn].ext = (s->type & 0x01u) != 0;
            nbn++;
        }
    }
    if (d) for (uint32_t i = 0; i < d->nsyms; i++) starts[ns++] = d->syms[i].offset;
    if (ns) qsort(starts, ns, sizeof *starts, u64_cmp);
    size_t nu = 0;
    for (size_t i = 0; i < ns; i++) if (nu == 0 || starts[nu - 1] != starts[i]) starts[nu++] = starts[i];

    uint32_t nstubs = bin_ok ? bin->nstubs : 0;
    size_t nf = nu + nstubs;
    if (nf > UINT32_MAX) return false;
    t->funcs = nf ? arena_push(&t->arena, nf * sizeof *t->funcs) : NULL;
    if (nf && !t->funcs) return false;
    uint32_t w = 0, cb = 0, cd = 0, named = 0;
    for (size_t i = 0; i < nu; i++) {
        Func *f = &t->funcs[w];
        memset(f, 0, sizeof *f);
        f->start = starts[i];
        /* plan 4.8 Names: the dSYM's symbol table, then the binary's */
        const char *nm = NULL;
        uint32_t nl = 0;
        if (d) {
            while (cd < d->nsyms && d->syms[cd].offset < f->start) cd++;
            const DsymSymbol *best = NULL;
            for (uint32_t k = cd; k < d->nsyms && d->syms[k].offset == f->start; k++)
                if (!best || (d->syms[k].ext && !best->ext)) best = &d->syms[k];
            if (best) { nm = best->name; nl = best->name_len; }
        }
        const NameCand *bc = pick_name(bn, nbn, &cb, f->start);
        if (!nm && bc) { nm = bc->name; nl = bc->len; }
        if (nm) {
            nm = strip_us(nm, &nl);
            f->name = intern(r, nm, nl);
            named++;
        } else {
            f->name = intern_synthetic(r, mname, f->start);
            f->flags = SYM_FRAME_SYNTHETIC;
        }
        if (!f->name) return false;
        w++;
    }
    for (uint32_t i = 0; i < nstubs; i++) {
        const MachOStub *st = &bin->stubs[i];
        Func *f = &t->funcs[w];
        memset(f, 0, sizeof *f);
        f->start = st->offset;
        f->size = st->size;
        f->flags = SYM_FRAME_STUB;
        uint32_t tl = st->symbol_len;
        const char *tg = strip_us(st->symbol, &tl);
        f->stub_target = intern(r, tg, tl);
        f->name = intern_cat(r, "DYLD-STUB$$", 11, tg, tl);
        int32_t ord = st->ordinal;
        /* a weak lookup shows only in the chained-fixups imports (macho.h) */
        for (uint32_t k = 0; k < bin->nimports; k++)
            if (bin->imports[k].ordinal == MACHO_ORDINAL_WEAK && bin->imports[k].name_len == st->symbol_len &&
                memcmp(bin->imports[k].name, st->symbol, st->symbol_len) == 0) { ord = MACHO_ORDINAL_WEAK; break; }
        f->stub_library = r->s_empty;
        if (ord > 0 && (uint32_t)ord <= bin->nlibs) {
            f->stub_kind = SYM_LIB_NAMED;
            f->stub_library = intern(r, bin->libs[ord - 1].name, bin->libs[ord - 1].name_len);
        } else if (ord == MACHO_ORDINAL_SELF) {
            f->stub_kind = SYM_LIB_SELF;
        } else if (ord == MACHO_ORDINAL_MAIN) {
            f->stub_kind = SYM_LIB_MAIN;
        } else {
            f->stub_kind = SYM_LIB_FLAT;
        }
        if (!f->stub_target || !f->name || !f->stub_library) return false;
        w++;
    }
    qsort(t->funcs, w, sizeof *t->funcs, func_cmp);
    /* drop a plain start that a stub (sorted first) already covers; sizes */
    uint32_t k = 0;
    for (uint32_t i = 0; i < w; i++) {
        if (k && t->funcs[k - 1].start == t->funcs[i].start) continue;
        if (k && (t->funcs[k - 1].flags & SYM_FRAME_STUB) && t->funcs[i].start < t->funcs[k - 1].start + t->funcs[k - 1].size)
            continue;
        t->funcs[k++] = t->funcs[i];
    }
    for (uint32_t i = 0; i < k; i++) {
        Func *f = &t->funcs[i];
        if (f->flags & SYM_FRAME_STUB) continue;
        uint64_t end = i + 1 < k ? t->funcs[i + 1].start : 0;
        if (bin_ok) {
            const MachOSection *s = macho_section_for_addr(bin, bin->image_base + f->start);
            if (s) {
                uint64_t se = s->addr - bin->image_base + s->size;
                if (!end || se < end) end = se;
            }
        }
        f->size = end > f->start ? end - f->start : 0;
    }
    t->nfuncs = k;
    t->function_count = k;

    if (bin_ok) {
        t->filetype = bin->filetype;
        t->install_name = bin->install_name ? intern(r, bin->install_name, bin->install_name_len) : r->s_empty;
        if (!t->install_name) return false;
        t->libs = bin->nlibs ? arena_push(&t->arena, (size_t)bin->nlibs * sizeof *t->libs) : NULL;
        if (bin->nlibs && !t->libs) return false;
        for (uint32_t i = 0; i < bin->nlibs; i++) {
            t->libs[i].name = intern(r, bin->libs[i].name, bin->libs[i].name_len);
            t->libs[i].reexport = bin->libs[i].reexport;
            if (!t->libs[i].name) return false;
        }
        t->nlibs = bin->nlibs;
        if (bin->exports_size) {
            uint8_t *e = arena_push(&t->arena, bin->exports_size);
            if (!e) return false;
            memcpy(e, bin->exports, bin->exports_size);
            t->exports = e;
            t->exports_size = bin->exports_size;
        }
    }
    if (bin_ok && !build_leaf_file(t, bin)) return false;
    t->source = d ? SYM_SOURCE_DSYM : named ? SYM_SOURCE_SYMBOL_TABLE : k ? SYM_SOURCE_FUNCTION_STARTS : SYM_SOURCE_NONE;
    return true;
}

/* An image outside the shared cache: binary, then dSYM (worker). */
static bool read_file_module(Res *r, Mod *m, Tables *t)
{
    const char *path = load_str((const char *const *)&m->path);
    const char *mname = load_str((const char *const *)&m->name);
    bool have_uuid = m->key == KEY_UUID;
    uint8_t uuid[16];
    if (have_uuid) memcpy(uuid, m->uuid, 16);
    else if (m->pinned) { memcpy(uuid, m->pinned_uuid, 16); have_uuid = true; }

    const char *bin_err = NULL, *dsym_err = NULL;
    MachO bin;
    bool bin_ok = false;
    uint32_t cputype = 0;
    arena_reset(&r->scratch);
    t->read_without_path = !*path;
    if (*path) {
        MachOWant w = { MACHO_CPU_HOST, false, 0, have_uuid ? uuid : NULL };
        MachOError e = macho_open(&bin, path, &w, &r->scratch);
        /* Rosetta: an x86_64-only file, or a universal file whose host slice
         * is not the image the process loaded (its UUID differs) */
        bool host_mismatch = e == MACHO_OK && have_uuid && (!bin.has_uuid || memcmp(bin.uuid, uuid, 16) != 0);
        if ((e == MACHO_ERR_ARCH || host_mismatch) && MACHO_CPU_HOST == MACHO_CPU_ARM64) {
            MachO alt;
            w.cputype = MACHO_CPU_X86_64;
            MachOError e2 = macho_open(&alt, path, &w, &r->scratch);
            if (e2 == MACHO_OK && (!host_mismatch || (alt.has_uuid && memcmp(alt.uuid, uuid, 16) == 0))) {
                if (e == MACHO_OK) macho_close(&bin);
                bin = alt;
                e = MACHO_OK;
            } else if (e2 == MACHO_OK) {
                macho_close(&alt);
            } else if (e == MACHO_ERR_ARCH) {
                e = e2;
            }
        }
        if (e == MACHO_OK) {
            if (have_uuid && (!bin.has_uuid || memcmp(bin.uuid, uuid, 16) != 0)) {
                t->mflags |= SYM_MODULE_FILE_CHANGED;
                bin_err = "the file is from a different build (UUID mismatch)";
                macho_close(&bin);
            } else {
                bin_ok = true;
                cputype = bin.cputype;
                if (!have_uuid && bin.has_uuid) {
                    memcpy(m->pinned_uuid, bin.uuid, 16);
                    m->pinned = true;
                    memcpy(uuid, bin.uuid, 16);
                    have_uuid = true;
                }
            }
        } else {
            bin_err = macho_error_string(e);
        }
    } else {
        bin_err = "path unknown";
    }

    if (have_uuid) {
        char found[PATH_CAP];
        DsymError fe = dsym_find(path, uuid, NULL, 0, found, sizeof found);
        if (fe != DSYM_OK) {
            const IdxEnt *ie = idx_find(r, uuid);
            if (ie && snprintf(found, sizeof found, "%s", ie->path) < (int)sizeof found) {
                fe = DSYM_OK;
                t->dsym_sp = ie->sp;
            }
        }
        if (fe == DSYM_OK) {
            MachOWant dw = { cputype ? cputype : MACHO_CPU_HOST, false, 0, uuid };
            DsymError oe = dsym_open(&t->dsym, found, &dw);
            if (oe == DSYM_ERR_MISMATCH && !cputype && MACHO_CPU_HOST == MACHO_CPU_ARM64) {
                dw.cputype = MACHO_CPU_X86_64;
                oe = dsym_open(&t->dsym, found, &dw);
            }
            if (oe == DSYM_OK) {
                if (dsym_map_strings(&t->dsym, intern_cb, r)) {
                    t->has_dsym = true;
                    t->debug_path = intern(r, found, strlen(found));
                } else {
                    dsym_close(&t->dsym);
                    oe = DSYM_ERR_MEMORY;
                }
            }
            if (oe != DSYM_OK) { dsym_err = dsym_error_string(oe); t->dsym_sp = NULL; }
        } else {
            dsym_err = dsym_error_string(fe);
        }
    }
    bool ok = read_binary_tables(r, t, bin_ok ? &bin : NULL, bin_ok, mname);
    if (bin_ok) macho_close(&bin);
    arena_reset(&r->scratch);
    if (!ok) return false;
    if (t->has_dsym) {
        if (t->dsym.line_rows) t->mflags |= SYM_MODULE_HAS_LINES;
        if (t->dsym.inlined) t->mflags |= SYM_MODULE_HAS_INLINE;
    }
    t->error = t->has_dsym ? r->s_empty : set_error(r, bin_err, dsym_err);
    return t->error != NULL;
}

/* ----------------------------------------------------- the shared cache */

static SharedCache *cache_get(Res *r, const uint8_t uuid[16], const char *path, const char **learned)
{
    for (uint32_t i = 0; i < r->ncaches; i++)
        if (memcmp(r->caches[i].uuid, uuid, 16) == 0) return r->caches[i].c;
    if (r->ncaches == MAX_CACHES) return NULL;
    SharedCache *c = NULL;
    if (path && *path) shared_cache_open(&c, path, uuid);
    if (!c) {
        char p[PATH_CAP];
        if (shared_cache_find(NULL, uuid, p, sizeof p) && shared_cache_open(&c, p, uuid) == SHARED_CACHE_OK &&
            learned)
            *learned = intern(r, p, strlen(p));
    }
    if (!c) return NULL;
    memcpy(r->caches[r->ncaches].uuid, uuid, 16);
    r->caches[r->ncaches++].c = c;
    return c;
}

static int rimg_cmp(const void *x, const void *y)
{
    uint64_t a = ((const RegionImg *)x)->start, b = ((const RegionImg *)y)->start;
    return a < b ? -1 : a > b;
}

static bool read_region(Res *r, Mod *m, SymModule id, Tables *t)
{
    const char *path = load_str((const char *const *)&m->path);
    t->source = SYM_SOURCE_SHARED_CACHE;
    t->error = r->s_empty;
    t->install_name = r->s_empty;
    if (m->key != KEY_UUID) { t->source = SYM_SOURCE_NONE; t->error = intern(r, "shared cache without a UUID", 27); return t->error != NULL; }
    const char *learned = NULL;
    SharedCache *c = cache_get(r, m->uuid, path, &learned);
    if (!c) {
        t->source = SYM_SOURCE_NONE;
        t->error = intern(r, "no shared cache file with this UUID", 35);
        return t->error != NULL;
    }
    if (!*path) t->learned_path = learned;
    uint32_t n = shared_cache_image_count(c);
    t->rimgs = n ? arena_push(&t->arena, (size_t)n * sizeof *t->rimgs) : NULL;
    t->rsorted = n ? arena_push(&t->arena, (size_t)n * sizeof *t->rsorted) : NULL;
    if (n && (!t->rimgs || !t->rsorted)) return false;
    uint32_t w = 0;
    for (uint32_t i = 0; i < n; i++) {
        SharedCacheImage img;
        if (!shared_cache_image(c, i, &img)) continue;
        SymModule im = add_cache_image(r, id, i, &img);
        const char *in = intern(r, img.path, img.path_len);
        if (!im || !in) return false;
        RegionImg *ri = &t->rimgs[w];
        ri->start = img.offset;
        ri->size = img.text_size;
        ri->id = im;
        ri->install_name = in;
        t->rsorted[w] = *ri;
        w++;
    }
    t->nrimgs = w;
    qsort(t->rsorted, w, sizeof *t->rsorted, rimg_cmp);
    t->function_count = 0;
    return true;
}

typedef struct { Res *r; Tables *t; const char *mname; uint32_t cap; bool oom; } CacheFuncCtx;

static bool cache_func_cb(void *user, uint64_t start, uint64_t size, const char *name, uint32_t len)
{
    CacheFuncCtx *x = user;
    if (x->t->nfuncs == x->cap) return false;
    Func *f = &x->t->funcs[x->t->nfuncs];
    memset(f, 0, sizeof *f);
    f->start = start;
    f->size = size;
    if (name) {
        name = strip_us(name, &len);
        f->name = intern(x->r, name, len);
    } else {
        /* plan 5.4.6: module+0x<start>, never the preceding symbol */
        f->name = intern_synthetic(x->r, x->mname, start);
        f->flags = SYM_FRAME_SYNTHETIC;
    }
    if (!f->name) { x->oom = true; return false; }
    x->t->nfuncs++;
    return true;
}

static bool read_cache_image(Res *r, Mod *m, Tables *t)
{
    t->source = SYM_SOURCE_NONE;
    t->install_name = r->s_empty;
    Mod *reg = mod_get(r, atomic_load_acquire_u32(&m->container));
    uint32_t index = atomic_load_acquire_u32(&m->cache_index);
    const char *rpath = load_str((const char *const *)&reg->path);
    SharedCache *c = reg->key == KEY_UUID ? cache_get(r, reg->uuid, rpath, NULL) : NULL;
    SharedCacheImageInfo info;
    if (!c || !shared_cache_image_info(c, index, &info)) {
        t->error = intern(r, c ? "image in the shared cache is unreadable" : "shared cache not found", c ? 39 : 22);
        return t->error != NULL;
    }
    t->filetype = info.filetype;
    t->install_name = info.install_name ? intern(r, info.install_name, info.install_name_len) : r->s_empty;
    t->funcs = info.function_count ? arena_push(&t->arena, (size_t)info.function_count * sizeof *t->funcs) : NULL;
    if (!t->install_name || (info.function_count && !t->funcs)) return false;
    CacheFuncCtx x = { r, t, load_str((const char *const *)&m->name), info.function_count, false };
    shared_cache_image_functions(c, index, cache_func_cb, &x);
    if (x.oom) return false;
    t->function_count = t->nfuncs;
    t->libs = info.lib_count ? arena_push(&t->arena, (size_t)info.lib_count * sizeof *t->libs) : NULL;
    if (info.lib_count && !t->libs) return false;
    for (uint32_t i = 0; i < info.lib_count; i++) {
        const char *ln;
        uint32_t ll;
        bool re;
        if (!shared_cache_image_lib(c, index, i, &ln, &ll, &re)) break;
        if (!(t->libs[i].name = intern(r, ln, ll))) return false;
        t->libs[i].reexport = re;
        t->nlibs = i + 1;
    }
    const uint8_t *trie;
    size_t tsz;
    if (shared_cache_image_exports(c, index, &trie, &tsz) && tsz) {
        uint8_t *e = arena_push(&t->arena, tsz);
        if (!e) return false;
        memcpy(e, trie, tsz);
        t->exports = e;
        t->exports_size = tsz;
    }
    const uint8_t *tx;
    uint64_t txsz;
    const uint64_t *st;
    uint32_t nst;
    UnwindImage ui;
    if (shared_cache_image_text(c, index, &tx, &txsz, &st, &nst) && unwind_image_from_header(&ui, tx, txsz)) {
        ui.starts = st;
        ui.nstarts = nst;
        if (!unwind_build(&ui, &t->arena, &t->leaf)) return false;
    }
    t->source = SYM_SOURCE_SHARED_CACHE;
    t->error = r->s_empty;
    return true;
}

static Tables *read_module(Res *r, Mod *m, SymModule id)
{
    Tables *t = tables_new();
    if (!t) return NULL;
    t->debug_path = r->s_empty;
    t->install_name = r->s_empty;
    t->error = r->s_empty;
    bool ok;
    if (m->desc_flags & SYM_DESC_SHARED_CACHE) ok = read_region(r, m, id, t);
    else if (atomic_load_acquire_u32(&m->container)) ok = read_cache_image(r, m, t);
    else ok = read_file_module(r, m, t);
    if (!ok) { tables_free(r, t); return NULL; }
    return t;
}

/* ------------------------------------------------------------ the worker */

static bool path_listed(const char *const *paths, uint32_t n, const char *p)
{
    for (uint32_t i = 0; i < n; i++) if (paths[i] == p) return true;
    return false;
}

/* After a search-path change: re-index, then queue the modules whose dSYM
 * may change (plan 4.8 Late loading). Never the shared cache. */
static void handle_paths(Res *r, const char *const *paths, uint32_t npaths)
{
    idx_rebuild(r, paths, npaths);
    pthread_mutex_lock(&r->q_lock);
    uint32_t n = atomic_load_acquire_u32(&r->count);
    for (SymModule id = 1; id <= n; id++) {
        Mod *m = mod_get(r, id);
        if ((m->desc_flags & SYM_DESC_SHARED_CACHE) || atomic_load_acquire_u32(&m->container)) continue;
        Tables *t = tables_of(m);
        if (!t || t == &r->empty || t == &r->oom || m->inq || atomic_load_acquire_u32(&m->state) != SYM_STATE_DONE)
            continue;
        const uint8_t *u = m->key == KEY_UUID ? m->uuid : m->pinned ? m->pinned_uuid : NULL;
        if (!u) continue;
        bool want;
        if (atomic_load_acquire_u32(&m->source) == SYM_SOURCE_DSYM)
        {
            const char *sp = load_str((const char *const *)&m->dsym_sp);
            want = sp && !path_listed(paths, npaths, sp);
        }
        else
            want = idx_find(r, u) != NULL;
        if (!want) continue;
        m->reread = true;
        atomic_store_release_u32(&m->state, SYM_STATE_QUEUED);
        q_push(r, id, false);
    }
    pthread_mutex_unlock(&r->q_lock);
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
    store_str(&m->dsym_sp, t->dsym_sp);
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
    pthread_mutex_lock(&r->q_lock);
    while (!r->stop) {
        if (r->paths_dirty) {
            const char *snap[MAX_PATHS];
            uint32_t n = r->npaths;
            memcpy(snap, r->paths, n * sizeof *snap);
            r->paths_dirty = false;
            pthread_mutex_unlock(&r->q_lock);
            handle_paths(r, snap, n);
            pthread_mutex_lock(&r->q_lock);
            continue;
        }
        SymModule id = r->qhead;
        if (!id) { pthread_cond_wait(&r->q_cond, &r->q_lock); continue; }
        Mod *m = mod_get(r, id);
        q_unlink(r, id);
        m->trim_mark = false;
        m->reread = false;
        atomic_store_release_u32(&m->state, SYM_STATE_READING);
        pthread_mutex_unlock(&r->q_lock);

        Tables *t = read_module(r, m, id);
        if (r->read_hook) r->read_hook(r->read_hook_user, id);
        if (t && t->learned_path) {
            pthread_mutex_lock(&r->reg_lock);
            learn_path(r, m, id, t->learned_path);
            pthread_mutex_unlock(&r->reg_lock);
        }

        pthread_mutex_lock(&r->q_lock);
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
        pthread_mutex_unlock(&r->q_lock);
        if (published && r->notify) r->notify(r->user);
        pthread_mutex_lock(&r->q_lock);
    }
    pthread_mutex_unlock(&r->q_lock);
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
    if (t->has_dsym) {
        DsymFrame f[DSYM_MAX_FRAMES];
        bool trunc = false;
        int n = dsym_lookup_ex(&t->dsym, q, f, SYM_INLINE_MAX < DSYM_MAX_FRAMES ? SYM_INLINE_MAX : DSYM_MAX_FRAMES, &trunc);
        if (n > 0) {
            uint64_t fs = f[n - 1].func_start;
            const Func *fe = func_exact(t, fs);
            /* plan 4.8 Names: the symbol table (the dSYM's first, read into
             * funcs), then DWARF's name, then module+0x<start> */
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
    switch (unwind_state(&t->leaf, offset)) {
    case UNWIND_FRAME: *state = SYM_LEAF_FRAME; break;
    case UNWIND_LINK:  *state = SYM_LEAF_LINK; break;
    default: break;
    }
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

/* The first listed image with this install name. 0 none, -1 pending. */
static int64_t find_install(Ictx *c, const char *name, size_t len)
{
    for (uint32_t i = 0; i < c->n; i++) {
        Mod *m = mod_get(c->r, c->images[i]);
        Tables *t = tables_of(m);
        if (!t) { need(c, c->images[i], m); return -1; }
        if (m->desc_flags & SYM_DESC_SHARED_CACHE) {
            for (uint32_t k = 0; k < t->nrimgs; k++)
                if (str_eq(t->rimgs[k].install_name, name, len)) return t->rimgs[k].id;
            continue;
        }
        if (str_eq(t->install_name, name, len)) return c->images[i];
    }
    return 0;
}

static bool export_find(const Tables *t, const char *sym, size_t len, MachOExport *e)
{
    if (!t->exports) return false;
    MachO shim;
    memset(&shim, 0, sizeof shim);
    shim.exports = t->exports;
    shim.exports_size = t->exports_size;
    return macho_export_find(&shim, sym, len, e);
}

/* raw: the name as the export trie has it (with the underscore). */
static SymStatus export_in(Ictx *c, SymModule img, const char *raw, size_t len, uint32_t depth, SymRange *out)
{
    if (depth > IMPORT_DEPTH) return SYM_NO_FUNC;
    Mod *m = mod_get(c->r, img);
    Tables *t = tables_of(m);
    if (!t) { need(c, img, m); return SYM_PENDING; }
    MachOExport e;
    if (export_find(t, raw, len, &e)) {
        if (!e.reexport) {
            if (e.kind == MACHO_EXPORT_ABSOLUTE) return SYM_NO_FUNC;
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
        if (e.reexport_ordinal == 0 || e.reexport_ordinal > t->nlibs) return SYM_NO_FUNC;
        const char *ln = t->libs[e.reexport_ordinal - 1].name;
        int64_t target = find_install(c, ln, istr_len(ln));
        if (target < 0) return SYM_PENDING;
        if (target == 0) return SYM_NO_FUNC;
        if (e.reexport_name_len) return export_in(c, (SymModule)target, e.reexport_name, e.reexport_name_len, depth + 1, out);
        return export_in(c, (SymModule)target, raw, len, depth + 1, out);
    }
    bool pend = false;
    for (uint32_t i = 0; i < t->nlibs; i++) {
        if (!t->libs[i].reexport) continue;
        int64_t target = find_install(c, t->libs[i].name, istr_len(t->libs[i].name));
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
        int64_t t = find_install(c, library, strlen(library));
        if (t < 0) return SYM_PENDING;
        return t ? export_in(c, (SymModule)t, raw, len, 0, out) : SYM_NO_FUNC;
    }
    case SYM_LIB_MAIN:
        for (uint32_t i = 0; i < c->n; i++) {
            Mod *m = mod_get(c->r, c->images[i]);
            if (m->desc_flags & SYM_DESC_SHARED_CACHE) continue; /* cache images are dylibs */
            Tables *t = tables_of(m);
            if (!t) { need(c, c->images[i], m); return SYM_PENDING; }
            if (t->filetype == MACHO_FILE_EXECUTE) return export_in(c, c->images[i], raw, len, 0, out);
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
    /* the trie has the raw name: try with the underscore put back, then as given */
    size_t sl = strlen(symbol);
    char buf[1024];
    char *raw = sl + 2 <= sizeof buf ? buf : malloc(sl + 2);
    if (!raw) return SYM_NO_FUNC;
    raw[0] = '_';
    memcpy(raw + 1, symbol, sl + 1);
    SymStatus st = import_raw(&c, from, kind, library, raw, sl + 1, out);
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

static bool is_system_path(const char *p)
{
    return strncmp(p, "/System/", 8) == 0 || strncmp(p, "/usr/lib/", 9) == 0;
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
    memcpy(out->uuid, m->uuid, 16);
    out->size = m->size;
    out->container = atomic_load_acquire_u32(&m->container);
    out->state = atomic_load_acquire_u32(&m->state);
    out->source = atomic_load_acquire_u32(&m->source);
    out->function_count = atomic_load_acquire_u32(&m->function_count);
    uint32_t f = atomic_load_acquire_u32(&m->mflags);
    if (m->key == KEY_UUID) f |= SYM_MODULE_UUID_KNOWN;
    if (m->desc_flags & SYM_DESC_SHARED_CACHE) f |= SYM_MODULE_CACHE_REGION | SYM_MODULE_SYSTEM;
    if (out->container) f |= SYM_MODULE_SHARED_CACHE | SYM_MODULE_SYSTEM;
    if (is_system_path(out->path)) f |= SYM_MODULE_SYSTEM;
    out->flags = f;
    return 1;
}

/* ---------------------------------------------------------- search paths */

static int r_add_search_path(Symbols *s, const char *path)
{
    Res *r = (Res *)s;
    if (!path || !*path) return 0;
    const char *p = intern(r, path, strlen(path));
    if (!p) return 0;
    pthread_mutex_lock(&r->q_lock);
    int ok = r->npaths < MAX_PATHS && !path_listed(r->paths, r->npaths, p);
    if (ok) {
        r->paths[r->npaths++] = p;
        r->paths_dirty = true;
        pthread_cond_signal(&r->q_cond);
    }
    pthread_mutex_unlock(&r->q_lock);
    if (ok) bump_generation(r);
    return ok;
}

static int r_remove_search_path(Symbols *s, const char *path)
{
    Res *r = (Res *)s;
    if (!path) return 0;
    const char *p = intern(r, path, strlen(path));
    if (!p) return 0;
    pthread_mutex_lock(&r->q_lock);
    int ok = 0;
    for (uint32_t i = 0; i < r->npaths; i++) {
        if (r->paths[i] != p) continue;
        memmove(&r->paths[i], &r->paths[i + 1], (r->npaths - i - 1) * sizeof *r->paths);
        r->npaths--;
        r->paths_dirty = true;
        pthread_cond_signal(&r->q_cond);
        ok = 1;
        break;
    }
    pthread_mutex_unlock(&r->q_lock);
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
    pthread_mutex_lock(&r->q_lock);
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
    pthread_mutex_unlock(&r->q_lock);
    free(mark);
    bump_generation(r);
}

/* ------------------------------------------------------------- lifetime */

static void r_destroy(Symbols *s)
{
    Res *r = (Res *)s;
    pthread_mutex_lock(&r->q_lock);
    r->stop = true;
    pthread_cond_broadcast(&r->q_cond);
    pthread_mutex_unlock(&r->q_lock);
    pthread_join(r->worker, NULL);
    uint32_t n = r->count;
    for (SymModule id = 1; id <= n; id++) tables_free(r, mod_get(r, id)->tables);
    while (r->retired) {
        Tables *t = r->retired;
        r->retired = t->next;
        tables_free(r, t);
    }
    for (uint32_t i = 0; i < r->ncaches; i++) shared_cache_close(r->caches[i].c);
    arena_release(&r->arena);
    arena_release(&r->strs);
    arena_release(&r->scratch);
    arena_release(&r->idx_arena);
    pthread_mutex_destroy(&r->reg_lock);
    pthread_mutex_destroy(&r->str_lock);
    pthread_mutex_destroy(&r->q_lock);
    pthread_mutex_destroy(&r->gen_lock);
    pthread_cond_destroy(&r->q_cond);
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
    if (ok) {
        pthread_mutex_init(&r->reg_lock, NULL);
        pthread_mutex_init(&r->str_lock, NULL);
        pthread_mutex_init(&r->q_lock, NULL);
        pthread_mutex_init(&r->gen_lock, NULL);
        pthread_cond_init(&r->q_cond, NULL);
        if (pthread_create(&r->worker, NULL, worker_main, r) == 0) return &r->base;
        pthread_mutex_destroy(&r->reg_lock);
        pthread_mutex_destroy(&r->str_lock);
        pthread_mutex_destroy(&r->q_lock);
        pthread_mutex_destroy(&r->gen_lock);
        pthread_cond_destroy(&r->q_cond);
    }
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
    pthread_mutex_lock(&r->q_lock); /* the worker reads the hook after taking a module under this lock */
    r->read_hook = fn;
    r->read_hook_user = user;
    pthread_mutex_unlock(&r->q_lock);
}
