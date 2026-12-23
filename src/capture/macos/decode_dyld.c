/* dyld image events to module records. See decode_dyld.h for the
 * record layouts and decode_dyld.h for the rules.
 *
 * Per process: the modules sent and still loaded, in load order (for unloads
 * and for a fork's inherited images), the shared cache (from the process's
 * own SHARED_CACHE record: dyld/dyld/DyldDelegates.cpp getDyldCache and
 * dyldMain.cpp), and the exec hold. Per thread: the path string being
 * assembled and the A record waiting for its B. */
#include "capture/macos/decode_dyld.h"

#include <string.h>

#define TID_BUCKETS  1024u
#define PID_BUCKETS  1024u
#define MOD_CLASSES  7u       /* free lists of 128 << i bytes */
#define DYLD_PATH    "/usr/lib/dyld"
#define MODULE_REC_MAX RECORD_PAD(sizeof(EventModule) + PATH_LEN_MAX)

typedef struct DMod DMod;
struct DMod {
    DMod    *next;
    uint32_t cls;
    uint32_t unloadable;  /* an image outside the cache: an UNMAP of its base ends it */
    /* the EventModule as sent, h.size bytes */
};

typedef struct DyldProc DyldProc;
struct DyldProc {
    DyldProc *next;
    uint32_t pid;
    bool     holding;      /* an exec hold not yet filled */
    bool     expect_dyld;  /* the in-cache dyld's MAP comes next */
    bool     cache_known, cache_sent;
    uint64_t hold;
    uint64_t exec_ns;
    uint64_t cache_base, cache_size;
    uint8_t  cache_uuid[16];
    uint32_t cache_path_len;
    char     cache_path[KD_DYLD_STRING_MAX];
    DMod    *mods;
    DMod   **mods_tail;
};

typedef struct DTid DTid;
struct DTid {
    DTid    *next;
    uint64_t tid;
    uint32_t epoch;        /* lost-record epoch of what is kept */
    bool     str_open, str_done, a_valid;
    uint64_t str_id;
    uint32_t str_got;      /* bytes collected */
    uint32_t a_id;
    uint64_t a1, a2, a3, a4;
    char     str[KD_DYLD_STRING_MAX + 32];
};

struct DyldState {
    Arena     *arena;
    DyldConfig cfg;
    DyldStats  stats;
    uint32_t   epoch;
    DTid     **tids;
    DyldProc **procs;
    DMod      *free_mods[MOD_CLASSES];
};

/* ---------------------------------------------------------------- tables */

static uint32_t hash64(uint64_t v, uint32_t buckets)
{
    return (uint32_t)((v * 0x9e3779b97f4a7c15ull) >> 40) & (buckets - 1);
}

static DTid *tid_get(DyldState *s, uint64_t tid)
{
    DTid **b = &s->tids[hash64(tid, TID_BUCKETS)];
    for (DTid *t = *b; t; t = t->next)
        if (t->tid == tid) return t;
    DTid *t = arena_push(s->arena, sizeof *t);
    if (!t) return NULL;
    memset(t, 0, sizeof *t);
    t->tid = tid;
    t->epoch = s->epoch;
    t->next = *b;
    *b = t;
    return t;
}

static DyldProc *dyld_proc_get(DyldState *s, uint32_t pid, bool create)
{
    DyldProc **b = &s->procs[hash64(pid, PID_BUCKETS)];
    for (DyldProc *p = *b; p; p = p->next)
        if (p->pid == pid) return p;
    if (!create) return NULL;
    DyldProc *p = arena_push(s->arena, sizeof *p);
    if (!p) return NULL;
    memset(p, 0, sizeof *p);
    p->pid = pid;
    p->mods_tail = &p->mods;
    p->next = *b;
    *b = p;
    return p;
}

static void mods_clear(DyldState *s, DyldProc *p)
{
    while (p->mods) {
        DMod *m = p->mods;
        p->mods = m->next;
        m->next = s->free_mods[m->cls];
        s->free_mods[m->cls] = m;
    }
    p->mods_tail = &p->mods;
}

/* Forget everything about the process (exec, or a fork reusing the pid). */
static void proc_reset(DyldState *s, DyldProc *p, const DyldOut *out)
{
    if (p->holding) out->fill(out->ctx, p->hold, NULL);
    mods_clear(s, p);
    DyldProc *next = p->next;
    uint32_t pid = p->pid;
    memset(p, 0, sizeof *p);
    p->next = next;
    p->pid = pid;
    p->mods_tail = &p->mods;
}

static EventModule *mod_rec(DMod *m)
{
    return (EventModule *)(void *)(m + 1);
}

static void mods_add(DyldState *s, DyldProc *p, const EventModule *e, bool unloadable)
{
    size_t need = sizeof(DMod) + e->h.size;
    uint32_t cls = 0;
    while (cls < MOD_CLASSES && ((size_t)128 << cls) < need) cls++;
    if (cls == MOD_CLASSES) return; /* larger than any module record */
    DMod *m = s->free_mods[cls];
    if (m) s->free_mods[cls] = m->next;
    else m = arena_push(s->arena, (size_t)128 << cls);
    if (!m) return; /* out of space: forks and unloads miss it */
    m->next = NULL;
    m->cls = cls;
    m->unloadable = unloadable;
    memcpy(mod_rec(m), e, e->h.size);
    *p->mods_tail = m;
    p->mods_tail = &m->next;
}

/* Remove the loaded, unloadable image at base; false when there is none. */
static bool mods_remove(DyldState *s, DyldProc *p, uint64_t base)
{
    for (DMod **pp = &p->mods; *pp; pp = &(*pp)->next) {
        DMod *m = *pp;
        if (!m->unloadable || mod_rec(m)->base != base) continue;
        *pp = m->next;
        if (p->mods_tail == &m->next) p->mods_tail = pp;
        m->next = s->free_mods[m->cls];
        s->free_mods[m->cls] = m;
        return true;
    }
    return false;
}

/* --------------------------------------------------------------- records */

typedef struct {
    uint64_t base, fsid, inode;
    uint8_t  uuid[16];
    const char *path;
    uint32_t path_len;
} Image;

static bool uuid_zero(const uint8_t u[16])
{
    for (int i = 0; i < 16; i++)
        if (u[i]) return false;
    return true;
}

/* Build an EventModule in buf (MODULE_REC_MAX bytes, 8-aligned). */
static EventModule *make_module(uint64_t *buf, uint16_t type, uint64_t time_ns, uint32_t pid, uint64_t base,
                                uint64_t size, const uint8_t uuid[16], uint32_t flags, const char *path,
                                uint32_t path_len)
{
    if (path_len > PATH_LEN_MAX) path_len = PATH_LEN_MAX;
    size_t total = RECORD_PAD(sizeof(EventModule) + path_len);
    memset(buf, 0, total);
    EventModule *e = (EventModule *)(void *)buf;
    e->h.size = (uint32_t)total;
    e->h.type = type;
    e->time_ns = time_ns;
    e->base = base;
    e->size = size;
    e->pid = pid;
    if (uuid && !uuid_zero(uuid)) {
        memcpy(e->id, uuid, 16);
        e->id_kind = MODULE_ID_MACHO_UUID;
        e->id_len = 16;
    }
    e->flags = flags;
    e->path_len = path_len;
    if (path_len) memcpy(e->path, path, path_len);
    return e;
}

static void dyld_send(DyldState *s, const DyldOut *out, const EventModule *e)
{
    if (e->h.type == EVENT_MODULE_LOADED) s->stats.loads++;
    else s->stats.unloads++;
    out->put(out->ctx, &e->h);
}

static void send_cache_region(DyldState *s, DyldProc *p, uint64_t time_ns, const DyldOut *out)
{
    uint64_t buf[MODULE_REC_MAX / 8];
    EventModule *e = make_module(buf, EVENT_MODULE_LOADED, time_ns, p->pid, p->cache_base, p->cache_size,
                                 p->cache_uuid, MODULE_SHARED_CACHE, p->cache_path, p->cache_path_len);
    dyld_send(s, out, e);
    s->stats.cache_regions++;
    p->cache_sent = true;
    mods_add(s, p, e, false);
}

/* Inside the process's shared cache. With the length known it is the range;
 * without it, a MAP with no fsid and no inode at or above the base (dyld
 * leaves both 0 for cache images on MAP; not on UNMAP). */
static bool in_cache(const DyldProc *p, uint64_t base, bool use_ids, uint64_t fsid, uint64_t inode)
{
    if (!p->cache_known || base < p->cache_base) return false;
    if (p->cache_size) return base - p->cache_base < p->cache_size;
    return use_ids && fsid == 0 && inode == 0;
}

static void on_cache(DyldState *s, DyldProc *p, const Image *im)
{
    /* SHARED_CACHE may come twice (getDyldCache, then dyldMain.cpp after the
     * restart in the cache): the region is sent once per exec, so only
     * an unsent one is updated. */
    if (p->cache_sent) return;
    p->cache_known = true;
    p->cache_base = im->base;
    memcpy(p->cache_uuid, im->uuid, 16);
    p->cache_size = s->cfg.cache_size && memcmp(im->uuid, s->cfg.cache_uuid, 16) == 0 ? s->cfg.cache_size : 0;
    p->cache_path_len = im->path_len < sizeof p->cache_path ? im->path_len : 0;
    if (p->cache_path_len) memcpy(p->cache_path, im->path, p->cache_path_len);
}

static bool is_dyld_path(const Image *im)
{
    return im->path_len == sizeof DYLD_PATH - 1 && memcmp(im->path, DYLD_PATH, sizeof DYLD_PATH - 1) == 0;
}

static void on_map(DyldState *s, DyldProc *p, const Image *im, uint64_t time_ns, const DyldOut *out)
{
    uint64_t buf[MODULE_REC_MAX / 8];
    bool cache = in_cache(p, im->base, true, im->fsid, im->inode);
    if (p->holding) {
        /* The first MAP after the exec. dyld outside the cache (no restart in
         * it, dyldMain.cpp ~838) is sent at the exec time, like the UNMAP case;
         * anything else ends the hold and is sent at its own time (the launch
         * batch is never back-dated). */
        p->holding = false;
        if (!cache && is_dyld_path(im)) {
            EventModule *e = make_module(buf, EVENT_MODULE_LOADED, p->exec_ns, p->pid, im->base, 0, im->uuid, 0,
                                         im->path, im->path_len);
            if (out->fill(out->ctx, p->hold, &e->h)) {
                s->stats.loads++;
                s->stats.dyld_backdated++;
                mods_add(s, p, e, true);
                return;
            }
        } else {
            out->fill(out->ctx, p->hold, NULL);
        }
    }
    if (cache) {
        if (p->expect_dyld) {
            /* the in-cache dyld after the restart: a single cache image */
            p->expect_dyld = false;
            EventModule *e = make_module(buf, EVENT_MODULE_LOADED, time_ns, p->pid, im->base, 0, im->uuid, 0,
                                         im->path, im->path_len);
            dyld_send(s, out, e);
            mods_add(s, p, e, false);
            return;
        }
        if (!p->cache_sent) send_cache_region(s, p, time_ns, out);
        s->stats.cache_images++;
        return;
    }
    p->expect_dyld = false;
    EventModule *e = make_module(buf, EVENT_MODULE_LOADED, time_ns, p->pid, im->base, 0, im->uuid, 0, im->path,
                                 im->path_len);
    dyld_send(s, out, e);
    mods_add(s, p, e, true);
}

static void on_unmap(DyldState *s, DyldProc *p, const Image *im, uint64_t time_ns, const DyldOut *out)
{
    uint64_t buf[MODULE_REC_MAX / 8];
    if (p->holding) {
        /* dyld restarted in the cache: the on-disk dyld gets this UNMAP and
         * never a MAP (dyldMain.cpp ~1110). It ran from the exec on, so
         * its load goes in the held place at the exec time. */
        p->holding = false;
        p->expect_dyld = true;
        EventModule *e = make_module(buf, EVENT_MODULE_LOADED, p->exec_ns, p->pid, im->base, 0, im->uuid, 0,
                                     im->path, im->path_len);
        if (!out->fill(out->ctx, p->hold, &e->h)) return; /* expired: its load was never sent */
        s->stats.loads++;
        s->stats.dyld_backdated++;
        e->h.type = EVENT_MODULE_UNLOADED;
        e->time_ns = time_ns;
        dyld_send(s, out, e);
        return;
    }
    /* inside the cache range: never an unload, whatever was recorded (rule 4) */
    if (in_cache(p, im->base, false, 0, 0) || !mods_remove(s, p, im->base)) {
        s->stats.unmaps_dropped++; /* a cache image, or never sent */
        return;
    }
    dyld_send(s, out, make_module(buf, EVENT_MODULE_UNLOADED, time_ns, p->pid, im->base, 0, im->uuid, 0, im->path,
                             im->path_len));
}

/* ------------------------------------------------------------------- API */

DyldState *dyld_create(Arena *arena, const DyldConfig *cfg)
{
    DyldState *s = arena_push(arena, sizeof *s);
    DTid **tids = arena_push(arena, TID_BUCKETS * sizeof *tids);
    DyldProc **procs = arena_push(arena, PID_BUCKETS * sizeof *procs);
    if (!s || !tids || !procs) return NULL;
    memset(s, 0, sizeof *s);
    memset(tids, 0, TID_BUCKETS * sizeof *tids);
    memset(procs, 0, PID_BUCKETS * sizeof *procs);
    s->arena = arena;
    if (cfg) s->cfg = *cfg;
    s->tids = tids;
    s->procs = procs;
    return s;
}

static void string_record(DTid *t, const KdBuf *ev)
{
    bool start = (ev->debugid & DBG_FUNC_START) != 0, end = (ev->debugid & DBG_FUNC_END) != 0;
    if (start) {
        if (end && ev->arg3 == 0) { /* invalidation of string arg2 */
            if (t->str_id == ev->arg2) t->str_open = t->str_done = false;
            return;
        }
        t->str_open = t->str_done = false;
        if ((uint32_t)ev->arg1 >> 16 != ((DBG_DYLD << 8) | DBG_DYLD_UUID)) return; /* not dyld's */
        t->str_open = true;
        t->str_id = ev->arg2;
        memcpy(t->str, &ev->arg3, 8);
        memcpy(t->str + 8, &ev->arg4, 8);
        t->str_got = 16;
    } else {
        if (!t->str_open) return;
        if (t->str_got + 32 > KD_DYLD_STRING_MAX + 32) { /* longer than the kernel allows */
            t->str_open = false;
            return;
        }
        uint64_t v[4] = { ev->arg1, ev->arg2, ev->arg3, ev->arg4 };
        memcpy(t->str + t->str_got, v, 32);
        t->str_got += 32;
    }
    if (end) {
        t->str_open = false;
        t->str_done = true;
    }
}

void dyld_event(DyldState *s, const KdBuf *ev, uint32_t pid, bool traced, uint64_t time_ns, const DyldOut *out)
{
    if (!traced || pid == 0) return;
    DTid *t = tid_get(s, ev->arg5);
    if (!t) return;
    if (t->epoch != s->epoch) { /* a lost record since: nothing kept is whole */
        t->str_open = t->str_done = t->a_valid = false;
        t->epoch = s->epoch;
    }
    uint32_t id = ev->debugid & KDBG_EVENTID_MASK;
    switch (id) {
    case KD_EV_STRING_GLOBAL: string_record(t, ev); return;
    case KD_EV_DYLD_MAP_A:
    case KD_EV_DYLD_UNMAP_A:
    case KD_EV_DYLD_CACHE_A:
        t->a_valid = true;
        t->a_id = id;
        t->a1 = ev->arg1;
        t->a2 = ev->arg2;
        t->a3 = ev->arg3;
        t->a4 = ev->arg4;
        return;
    case KD_EV_DYLD_MAP_B:
    case KD_EV_DYLD_UNMAP_B:
    case KD_EV_DYLD_CACHE_B: break;
    default: return; /* Rosetta, 32-bit and other codes: not in v1 */
    }
    if (!t->a_valid || t->a_id + 4 != id) {
        s->stats.broken++;
        t->a_valid = false;
        return;
    }
    t->a_valid = false;
    Image im;
    memset(&im, 0, sizeof im);
    memcpy(im.uuid, &t->a1, 8);
    memcpy(im.uuid + 8, &t->a2, 8);
    im.base = t->a3;
    im.fsid = t->a4;
    im.inode = ev->arg1;
    /* B.arg2 is the path's string id; (uint64_t)-1 when dyld traced no string,
     * 0 from the kernel's own path (task_register_dyld_image_infos) */
    if (t->str_done && ev->arg2 == t->str_id && ev->arg2 != 0 && ev->arg2 != UINT64_MAX) {
        uint32_t n = 0;
        while (n < t->str_got && t->str[n]) n++;
        im.path = t->str;
        im.path_len = n;
    }
    DyldProc *p = dyld_proc_get(s, pid, true);
    if (!p) return;
    switch (id) {
    case KD_EV_DYLD_CACHE_B: on_cache(s, p, &im); break;
    case KD_EV_DYLD_MAP_B: on_map(s, p, &im, time_ns, out); break;
    case KD_EV_DYLD_UNMAP_B: on_unmap(s, p, &im, time_ns, out); break;
    default: break;
    }
}

void dyld_exec(DyldState *s, uint32_t pid, uint64_t time_ns, const DyldOut *out)
{
    DyldProc *p = dyld_proc_get(s, pid, true);
    if (!p) return;
    proc_reset(s, p, out);
    p->exec_ns = time_ns;
    p->hold = out->hold(out->ctx, time_ns, (uint32_t)MODULE_REC_MAX);
    p->holding = p->hold != 0;
    if (p->holding) s->stats.holds++;
}

void dyld_fork(DyldState *s, uint32_t parent, uint32_t child, uint64_t time_ns, const DyldOut *out)
{
    DyldProc *c = dyld_proc_get(s, child, true);
    if (!c) return;
    proc_reset(s, c, out);
    DyldProc *p = dyld_proc_get(s, parent, false);
    if (!p || p == c) return;
    c->cache_known = p->cache_known;
    c->cache_sent = p->cache_sent;
    c->cache_base = p->cache_base;
    c->cache_size = p->cache_size;
    memcpy(c->cache_uuid, p->cache_uuid, 16);
    c->cache_path_len = p->cache_path_len;
    memcpy(c->cache_path, p->cache_path, p->cache_path_len);
    uint64_t buf[MODULE_REC_MAX / 8];
    for (DMod *m = p->mods; m; m = m->next) {
        EventModule *e = (EventModule *)(void *)buf;
        memcpy(e, mod_rec(m), mod_rec(m)->h.size);
        e->time_ns = time_ns;
        e->pid = child;
        e->flags &= ~(uint32_t)MODULE_AT_START;
        dyld_send(s, out, e);
        if (e->flags & MODULE_SHARED_CACHE) s->stats.cache_regions++;
        mods_add(s, c, e, m->unloadable != 0);
    }
}

void dyld_note(DyldState *s, const EventModule *ev)
{
    if (ev->h.size < sizeof *ev || ev->h.size > MODULE_REC_MAX || ev->path_len > ev->h.size - sizeof *ev) return;
    DyldProc *p = dyld_proc_get(s, ev->pid, true);
    if (!p) return;
    if (ev->flags & MODULE_SHARED_CACHE) {
        if (p->cache_sent) return;
        p->cache_known = p->cache_sent = true;
        p->cache_base = ev->base;
        p->cache_size = ev->size;
        memset(p->cache_uuid, 0, 16);
        if (ev->id_kind == MODULE_ID_MACHO_UUID && ev->id_len == 16) memcpy(p->cache_uuid, ev->id, 16);
        p->cache_path_len = ev->path_len < sizeof p->cache_path ? ev->path_len : 0;
        memcpy(p->cache_path, ev->path, p->cache_path_len);
        /* mac_task_images sends dyld before the region: an earlier image inside
         * the cache (the in-cache dyld) is not unloadable. Without the length,
         * only an image at or above the base named /usr/lib/dyld counts. */
        for (DMod *m = p->mods; m; m = m->next) {
            const EventModule *r = mod_rec(m);
            bool dyld = r->path_len == sizeof DYLD_PATH - 1 && memcmp(r->path, DYLD_PATH, sizeof DYLD_PATH - 1) == 0;
            if (in_cache(p, r->base, false, 0, 0) || (!p->cache_size && dyld && r->base >= p->cache_base))
                m->unloadable = 0;
        }
        mods_add(s, p, ev, false);
        return;
    }
    mods_add(s, p, ev, !in_cache(p, ev->base, false, 0, 0));
}

void dyld_lost(DyldState *s)
{
    s->epoch++;
}

void dyld_hold_expired(DyldState *s, uint64_t hold)
{
    (void)hold; /* the process sees fill() fail at its first MAP or UNMAP */
    s->stats.holds_expired++;
}

void dyld_stats(const DyldState *s, DyldStats *out)
{
    *out = s->stats;
}
