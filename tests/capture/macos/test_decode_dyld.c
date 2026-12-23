/* Tests of the module events: hand-built dyld kd_buf sequences through
 * the decoder, and decode_dyld.c's fork and at-attach paths. The recorded
 * traces are checked in tests/test_module_events.c. Kept in
 * tests/capture/macos/ because it builds kd_bufs. */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "capture/macos/decode.h"

static int failures;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* ------------------------------------------------------------- collecting */

#define MAX_REC 256

typedef struct {
    uint16_t type;
    uint64_t time, base, size;
    uint32_t pid, flags, id_kind;
    uint8_t  uuid[16];
    char     path[1100];
} Rec;

typedef struct {
    size_t   n;
    Rec      r[MAX_REC];
    uint64_t last;
    bool     order_ok;
} Seen;

static Seen g;

static void on_rec(void *ctx, const RecordHeader *h)
{
    Seen *s = ctx;
    uint64_t t;
    memcpy(&t, (const uint8_t *)h + sizeof *h, 8);
    if (t < s->last) s->order_ok = false;
    s->last = t;
    if (s->n >= MAX_REC) return;
    Rec *r = &s->r[s->n++];
    memset(r, 0, sizeof *r);
    r->type = h->type;
    r->time = t;
    if (h->type == EVENT_MODULE_LOADED || h->type == EVENT_MODULE_UNLOADED) {
        const EventModule *e = (const EventModule *)(const void *)h;
        r->base = e->base;
        r->size = e->size;
        r->pid = e->pid;
        r->flags = e->flags;
        r->id_kind = e->id_len == 16 ? e->id_kind : MODULE_ID_NONE;
        memcpy(r->uuid, e->id, 16);
        if (e->path_len < sizeof r->path) memcpy(r->path, e->path, e->path_len);
        if (h->size != RECORD_PAD(sizeof *e + e->path_len)) s->order_ok = false;
    } else if (h->type == EVENT_CONTEXT_SWITCH) {
        const EventContextSwitch *e = (const EventContextSwitch *)(const void *)h;
        r->base = e->out_tid;
    }
}

static DecodeSink g_sink = { on_rec, &g };

static void reset(void)
{
    memset(&g, 0, sizeof g);
    g.order_ok = true;
}

/* ------------------------------------------------------------- kd_bufs */

static KdBuf    evs[512];
static size_t   nev;
static uint64_t str_seq = 0x70ac000000004000ull;

static void ev(uint64_t ts, uint32_t id, uint64_t tid, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
    KdBuf *e = &evs[nev++];
    memset(e, 0, sizeof *e);
    e->timestamp = ts;
    e->debugid = id;
    e->arg1 = a1;
    e->arg2 = a2;
    e->arg3 = a3;
    e->arg4 = a4;
    e->arg5 = tid;
}

/* kdebug_trace_string as bsd/kern/kdebug.c logs it: 16 bytes on START, then
 * 32 per record, END on the last. Returns the string id. */
static uint64_t str(uint64_t ts, uint64_t tid, uint32_t dyld_id, const char *s)
{
    uint64_t id = ++str_seq;
    size_t len = strlen(s);
    uint8_t buf[1100];
    memset(buf, 0, sizeof buf);
    memcpy(buf, s, len);
    uint64_t w[4];
    memcpy(w, buf, 16);
    uint32_t flags = DBG_FUNC_START | (len <= 16 ? DBG_FUNC_END : 0);
    ev(ts, KD_EV_STRING_GLOBAL | flags, tid, dyld_id, id, w[0], w[1]);
    for (size_t off = 16; off < len; off += 32) {
        memcpy(w, buf + off, 32);
        ev(ts, KD_EV_STRING_GLOBAL | (off + 32 >= len ? DBG_FUNC_END : 0), tid, w[0], w[1], w[2], w[3]);
    }
    return id;
}

/* One dyld image as dyld/dyld/Tracing.cpp logs it: string, A, B, invalidation.
 * path NULL: no string, B.arg2 = (uint64_t)-1. */
static void image(uint64_t ts, uint64_t tid, uint32_t code_a, uint64_t base, uint8_t uuid_byte, uint64_t fsid,
                  uint64_t inode, const char *path)
{
    uint64_t id = path ? str(ts, tid, code_a, path) : UINT64_MAX;
    uint64_t u[2];
    memset(u, uuid_byte, sizeof u);
    ev(ts + 1, code_a, tid, u[0], u[1], base, fsid);
    ev(ts + 2, code_a + 4, tid, inode, id, 0xFFFFFFFF80000002ull, 0); /* arm64e subtype sign-extends */
    if (path) ev(ts + 3, KD_EV_STRING_GLOBAL | DBG_FUNC_START | DBG_FUNC_END, tid, code_a, id, 0, 0);
}

static void sched(uint64_t ts, uint64_t tid)
{
    ev(ts, KD_EV_SCHED, tid, 0, tid + 1, 0, 0);
}

#define PID      700u
#define TID      0x9000u
#define CACHE    0x180000000ull
#define CACHE_SZ 0x40000000ull
#define DISK_DYLD 0x100800000ull
#define MAIN     0x100000000ull
#define CACHE_PATH "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e"

static uint32_t g_hold_bytes, g_flags; /* for the next make() */

static Decoder *make(uint64_t cache_size)
{
    DecodeConfig c;
    memset(&c, 0, sizeof c);
    c.hold_bytes = g_hold_bytes;
    c.flags = g_flags;
    c.tb_numer = c.tb_denom = 1;
    c.pid = PID;
    c.action_timer = KD_ACTION_TIMER;
    c.action_wait = KD_ACTION_WAIT;
    memset(c.cache_uuid, 0xCC, 16);
    c.cache_size = cache_size;
    c.offline = true; /* no live process behind the exec */
    c.mode = CAPTURE_LAUNCHED;
    nev = 0;
    reset();
    return decode_create(&c);
}

static void run(Decoder *d)
{
    decode_batch(d, evs, nev, &g_sink);
    nev = 0;
}

static const Rec *nth_module(size_t k)
{
    for (size_t i = 0; i < g.n; i++)
        if ((g.r[i].type == EVENT_MODULE_LOADED || g.r[i].type == EVENT_MODULE_UNLOADED) && k-- == 0) return &g.r[i];
    return NULL;
}

static size_t count_type(uint16_t type)
{
    size_t n = 0;
    for (size_t i = 0; i < g.n; i++) n += g.r[i].type == type;
    return n;
}

/* ------------------------------------------------------------------ tests */

/* A launch as dyld does it with the restart in the cache (as in the recorded
 * traces): the on-disk dyld's load at the exec time, held ahead of what
 * came between; its unload at the UNMAP; the in-cache dyld; the batch with
 * the region at the first cache image; dlopen and dlclose. */
static void test_launch(void)
{
    Decoder *d = make(CACHE_SZ);
    CHECK(d != NULL);
    if (!d) return;
    ev(1000, KD_EV_EXEC, TID, PID, 0, 0, 0);
    sched(1500, TID); /* before the UNMAP: must come after the dyld load */
    image(2000, TID, KD_EV_DYLD_CACHE_A, CACHE, 0xCC, 0x100000f, 0x6c5a7, CACHE_PATH);
    image(2100, TID, KD_EV_DYLD_CACHE_A, CACHE, 0xCC, 0x100000f, 0x6c5a7, CACHE_PATH); /* repeats */
    run(d);
    CHECK(count_type(EVENT_CONTEXT_SWITCH) == 0); /* held */
    image(3000, TID, KD_EV_DYLD_UNMAP_A, DISK_DYLD, 0xD1, 0x1a01000011, 0x0fffffff000b21c0ull, "/usr/lib/dyld");
    image(3100, TID, KD_EV_DYLD_MAP_A, CACHE + 0x1000, 0xD1, 0, 0, "/usr/lib/dyld");
    image(4000, TID, KD_EV_DYLD_MAP_A, MAIN, 0x11, 0x1000011, 0x3bdb6f8,
          "/Users/someone/Code/sampling_profiler/build/spike_target");
    image(4100, TID, KD_EV_DYLD_MAP_A, CACHE + 0x2000, 0x22, 0, 0, "/usr/lib/libSystem.B.dylib");
    image(4200, TID, KD_EV_DYLD_MAP_A, CACHE + 0x3000, 0x23, 0, 0, "/usr/lib/system/libcache.dylib");
    image(5000, TID, KD_EV_DYLD_MAP_A, 0x101000000ull, 0x33, 0x1000011, 0x77, "/tmp/plugin.dylib"); /* dlopen */
    image(6000, TID, KD_EV_DYLD_UNMAP_A, 0x101000000ull, 0x33, 0x1000011, 0x77, "/tmp/plugin.dylib");
    image(6100, TID, KD_EV_DYLD_UNMAP_A, CACHE + 0x3000, 0x23, 0x1000011, 0x55, "/usr/lib/system/libcache.dylib");
    image(6200, TID, KD_EV_DYLD_UNMAP_A, 0x102000000ull, 0x44, 0, 0, "/never/loaded.dylib");
    /* another process's thread forging records about a module */
    ev(6300, KD_EV_NEWTHREAD, 0x7777, 0x7778, 999, 0, 0);
    image(6400, 0x7778, KD_EV_DYLD_MAP_A, 0x105000000ull, 0x55, 1, 1, "/tmp/forged.dylib");
    /* SHARED_CACHE again after the region was sent, elsewhere: ignored, so a
     * MAP in the old range is still a cache image (no second region, not sent) */
    image(6500, TID, KD_EV_DYLD_CACHE_A, 0x190000000ull, 0xEE, 1, 2, CACHE_PATH);
    image(6600, TID, KD_EV_DYLD_MAP_A, CACHE + 0x4000, 0x26, 0, 0, "/usr/lib/system/libxpc.dylib");
    /* UNMAPs of the in-cache dyld and of the region's base: never unloads */
    image(6700, TID, KD_EV_DYLD_UNMAP_A, CACHE + 0x1000, 0xD1, 0, 0, "/usr/lib/dyld");
    image(6800, TID, KD_EV_DYLD_UNMAP_A, CACHE, 0xCC, 0, 0, NULL);
    run(d);
    decode_flush(d, &g_sink);
    CHECK(g.order_ok);

    const Rec *m;
    size_t i_mod = g.n, i_sw = g.n, i_exec = g.n;
    for (size_t i = g.n; i-- > 0;) {
        if (g.r[i].type == EVENT_MODULE_LOADED) i_mod = i;
        if (g.r[i].type == EVENT_CONTEXT_SWITCH) i_sw = i;
        if (g.r[i].type == EVENT_PROCESS_EXEC) i_exec = i;
    }
    CHECK(i_exec < i_mod && i_mod < i_sw && i_sw < g.n); /* after the exec, before the held switch */
    CHECK(i_sw < g.n && g.r[i_sw].time == 1500);
    m = nth_module(0);
    CHECK(m && m->type == EVENT_MODULE_LOADED && m->time == 1000 && m->base == DISK_DYLD && m->pid == PID &&
          strcmp(m->path, "/usr/lib/dyld") == 0 && (m->id_kind == MODULE_ID_MACHO_UUID) && m->uuid[0] == 0xD1 &&
          !(m->flags & MODULE_SHARED_CACHE));
    m = nth_module(1);
    CHECK(m && m->type == EVENT_MODULE_UNLOADED && m->time == 3002 && m->base == DISK_DYLD);
    m = nth_module(2);
    CHECK(m && m->type == EVENT_MODULE_LOADED && m->base == CACHE + 0x1000 && strcmp(m->path, "/usr/lib/dyld") == 0 &&
          !(m->flags & MODULE_SHARED_CACHE));
    m = nth_module(3);
    CHECK(m && m->type == EVENT_MODULE_LOADED && m->base == MAIN && m->time == 4002 &&
          strcmp(m->path, "/Users/someone/Code/sampling_profiler/build/spike_target") == 0 && m->uuid[15] == 0x11);
    m = nth_module(4);
    CHECK(m && m->type == EVENT_MODULE_LOADED && (m->flags & MODULE_SHARED_CACHE) && m->base == CACHE &&
          m->size == CACHE_SZ && m->time == 4102 && strcmp(m->path, CACHE_PATH) == 0 && m->uuid[3] == 0xCC);
    m = nth_module(5);
    CHECK(m && m->type == EVENT_MODULE_LOADED && m->base == 0x101000000ull && strcmp(m->path, "/tmp/plugin.dylib") == 0);
    m = nth_module(6);
    CHECK(m && m->type == EVENT_MODULE_UNLOADED && m->base == 0x101000000ull && m->time == 6002);
    CHECK(nth_module(7) == NULL); /* cache image and unknown UNMAPs dropped, forged records ignored */

    DyldStats st;
    decode_dyld_stats(d, &st);
    CHECK(st.loads == 5 && st.unloads == 2 && st.cache_regions == 1 && st.cache_images == 3);
    CHECK(st.unmaps_dropped == 4 && st.holds == 1 && st.holds_expired == 0 && st.dyld_backdated == 1);
    decode_destroy(d);
}

/* No UNMAP or MAP within DECODE_HOLD_NS: the stream goes on, and a late
 * UNMAP sends nothing (its load was never sent). */
static void test_hold_timeout(void)
{
    Decoder *d = make(CACHE_SZ);
    if (!d) return;
    ev(1000, KD_EV_EXEC, TID, PID, 0, 0, 0);
    sched(2000, TID);
    run(d);
    CHECK(count_type(EVENT_CONTEXT_SWITCH) == 0);
    sched(1000 + DECODE_HOLD_NS + 10, TID);
    run(d);
    CHECK(count_type(EVENT_CONTEXT_SWITCH) == 2);
    image(1000 + DECODE_HOLD_NS + 20, TID, KD_EV_DYLD_UNMAP_A, DISK_DYLD, 0xD1, 1, 2, "/usr/lib/dyld");
    image(1000 + DECODE_HOLD_NS + 30, TID, KD_EV_DYLD_MAP_A, MAIN, 0x11, 1, 3, "/bin/main");
    run(d);
    decode_flush(d, &g_sink);
    CHECK(g.order_ok);
    const Rec *m = nth_module(0);
    CHECK(m && m->type == EVENT_MODULE_LOADED && m->base == MAIN);
    CHECK(nth_module(1) == NULL);
    DyldStats st;
    decode_dyld_stats(d, &st);
    CHECK(st.holds == 1 && st.holds_expired == 1 && st.dyld_backdated == 0);

    /* flush with a hold open: nothing is stuck, the hold is given up */
    Decoder *d2 = make(CACHE_SZ);
    if (!d2) { decode_destroy(d); return; }
    ev(1000, KD_EV_EXEC, TID, PID, 0, 0, 0);
    sched(2000, TID);
    run(d2);
    decode_flush(d2, &g_sink);
    CHECK(count_type(EVENT_CONTEXT_SWITCH) == 1 && nth_module(0) == NULL);
    decode_destroy(d2);
    decode_destroy(d);
}

/* dyld not restarted in the cache: its own MAP comes first (dyldMain.cpp
 * ~838) and is sent at the exec time; the next MAP is not back-dated. Cache
 * length unknown: a MAP without fsid and inode above the base is a cache
 * image. */
static void test_dyld_on_disk_and_no_cache_size(void)
{
    Decoder *d = make(0);
    if (!d) return;
    ev(1000, KD_EV_EXEC, TID, PID, 0, 0, 0);
    image(2000, TID, KD_EV_DYLD_CACHE_A, CACHE, 0xAB, 1, 2, NULL); /* no path; another cache UUID */
    image(3000, TID, KD_EV_DYLD_MAP_A, DISK_DYLD, 0xD1, 1, 2, "/usr/lib/dyld");
    image(4000, TID, KD_EV_DYLD_MAP_A, MAIN, 0x11, 1, 3, "/bin/main");
    image(4100, TID, KD_EV_DYLD_MAP_A, CACHE + 0x5000, 0x22, 0, 0, "/usr/lib/libSystem.B.dylib");
    image(4200, TID, KD_EV_DYLD_MAP_A, CACHE + 0x9000, 0x24, 7, 8, "/opt/odd.dylib"); /* has fsid: not cache */
    image(4300, TID, KD_EV_DYLD_MAP_A, 0x101000000ull, 0x25, 0, 0, NULL);           /* below the cache, no path */
    image(4400, TID, KD_EV_DYLD_UNMAP_A, CACHE, 0xAB, 0, 0, NULL); /* the region's base: no unload */
    run(d);
    decode_flush(d, &g_sink);
    const Rec *m = nth_module(0);
    CHECK(m && m->time == 1000 && m->base == DISK_DYLD && m->type == EVENT_MODULE_LOADED);
    m = nth_module(1);
    CHECK(m && m->time == 4002 && m->base == MAIN);
    m = nth_module(2);
    CHECK(m && (m->flags & MODULE_SHARED_CACHE) && m->size == 0 && m->path[0] == 0 && m->base == CACHE &&
          m->uuid[0] == 0xAB);
    m = nth_module(3);
    CHECK(m && m->base == CACHE + 0x9000 && !(m->flags & MODULE_SHARED_CACHE));
    m = nth_module(4);
    CHECK(m && m->base == 0x101000000ull && m->path[0] == 0 && (m->id_kind == MODULE_ID_MACHO_UUID));
    CHECK(nth_module(5) == NULL);
    decode_destroy(d);
}

/* Strings: exactly 16 bytes (START|END), 48 bytes with no NUL (END on the
 * last full record), a long one; a lost record between A and B. */
static void test_strings(void)
{
    Decoder *d = make(CACHE_SZ);
    if (!d) return;
    ev(100, KD_EV_NEWTHREAD, TID, TID, PID, 0, 0);
    const char *p16 = "/opt/a/b/c/d.dyl";                                 /* 16 */
    const char *p48 = "/opt/aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.dyl"; /* 48 */
    char plong[1000];
    memset(plong, 'x', sizeof plong);
    plong[0] = '/';
    plong[sizeof plong - 1] = 0;
    CHECK(strlen(p16) == 16 && strlen(p48) == 48);
    image(1000, TID, KD_EV_DYLD_MAP_A, 0x110000000ull, 1, 1, 1, p16);
    image(2000, TID, KD_EV_DYLD_MAP_A, 0x120000000ull, 2, 1, 1, p48);
    image(3000, TID, KD_EV_DYLD_MAP_A, 0x130000000ull, 3, 1, 1, plong);
    /* the B names another string id: no path */
    uint64_t sid = str(4000, TID, KD_EV_DYLD_MAP_A, "/opt/wrong.dylib");
    ev(4001, KD_EV_DYLD_MAP_A, TID, 0x0404040404040404ull, 0x0404040404040404ull, 0x140000000ull, 1);
    ev(4002, KD_EV_DYLD_MAP_B, TID, 1, sid + 100, 0, 0);
    /* lost record between A and B: nothing sent */
    ev(5000, KD_EV_DYLD_MAP_A, TID, 5, 5, 0x150000000ull, 1);
    ev(5001, KD_EV_LOST_EVENTS, 0, 0, 0, 0, 0);
    ev(5002, KD_EV_DYLD_MAP_B, TID, 1, UINT64_MAX, 0, 0);
    /* B with no A */
    ev(6000, KD_EV_DYLD_MAP_B, TID, 1, UINT64_MAX, 0, 0);
    run(d);
    decode_flush(d, &g_sink);
    const Rec *m = nth_module(0);
    CHECK(m && strcmp(m->path, p16) == 0);
    m = nth_module(1);
    CHECK(m && strcmp(m->path, p48) == 0);
    m = nth_module(2);
    CHECK(m && strcmp(m->path, plong) == 0);
    m = nth_module(3);
    CHECK(m && m->base == 0x140000000ull && m->path[0] == 0);
    CHECK(nth_module(4) == NULL);
    DyldStats st;
    decode_dyld_stats(d, &st);
    CHECK(st.broken == 2);
    decode_destroy(d);
}

/* decode_dyld.c alone: at-attach modules noted, then a fork. */
static void put_direct(void *ctx, const RecordHeader *rec)
{
    (void)ctx;
    on_rec(&g, rec);
}
static uint64_t hold_none(void *ctx, uint64_t t, uint32_t b)
{
    (void)ctx; (void)t; (void)b;
    return 0;
}
static bool fill_none(void *ctx, uint64_t h, const RecordHeader *r)
{
    (void)ctx; (void)h; (void)r;
    return false;
}

static void note(DyldState *s, uint64_t base, uint64_t size, uint32_t flags, const char *path)
{
    uint64_t buf[64];
    EventModule *e = (EventModule *)(void *)buf;
    memset(buf, 0, sizeof buf);
    size_t len = strlen(path);
    e->h.type = EVENT_MODULE_LOADED;
    e->h.size = (uint32_t)RECORD_PAD(sizeof *e + len);
    e->time_ns = 10;
    e->base = base;
    e->size = size;
    e->pid = PID;
    e->flags = flags | MODULE_AT_START;
    e->id_kind = MODULE_ID_MACHO_UUID;
    e->id_len = 16;
    e->id[0] = 0x5A;
    e->path_len = (uint32_t)len;
    memcpy(e->path, path, len);
    dyld_note(s, e);
}

static void test_fork(void)
{
    Arena a;
    CHECK(arena_init(&a, (size_t)16 << 20));
    DyldConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    DyldState *s = dyld_create(&a, &cfg);
    CHECK(s != NULL);
    if (!s) { arena_release(&a); return; }
    reset();
    DyldOut o = { put_direct, hold_none, fill_none, NULL };
    note(s, CACHE + 0x1000, 0, 0, "/usr/lib/dyld");
    note(s, MAIN, 0, 0, "/bin/main");
    note(s, CACHE, CACHE_SZ, MODULE_SHARED_CACHE, CACHE_PATH);
    note(s, 0x101000000ull, 0, 0, "/tmp/a.dylib");
    note(s, 0x102000000ull, 0, 0, "/tmp/b.dylib");
    /* dlclose of a.dylib in the parent before the fork */
    KdBuf e[2];
    memset(e, 0, sizeof e);
    e[0].debugid = KD_EV_DYLD_UNMAP_A;
    e[0].arg3 = 0x101000000ull;
    e[0].arg5 = TID;
    e[1].debugid = KD_EV_DYLD_UNMAP_B;
    e[1].arg2 = UINT64_MAX;
    e[1].arg5 = TID;
    dyld_event(s, &e[0], PID, true, 20, &o);
    dyld_event(s, &e[1], PID, true, 21, &o);
    CHECK(g.n == 1 && g.r[0].type == EVENT_MODULE_UNLOADED && g.r[0].base == 0x101000000ull);
    reset();
    dyld_fork(s, PID, PID + 1, 30, &o);
    CHECK(g.n == 4);
    static const uint64_t want[4] = { CACHE + 0x1000, MAIN, CACHE, 0x102000000ull };
    for (size_t i = 0; i < 4 && i < g.n; i++) {
        CHECK(g.r[i].type == EVENT_MODULE_LOADED && g.r[i].base == want[i] && g.r[i].pid == PID + 1);
        CHECK(g.r[i].time == 30 && !(g.r[i].flags & MODULE_AT_START) && g.r[i].id_kind == MODULE_ID_MACHO_UUID);
    }
    CHECK(g.n > 2 && (g.r[2].flags & MODULE_SHARED_CACHE) && g.r[2].size == CACHE_SZ && strcmp(g.r[2].path, CACHE_PATH) == 0);
    /* the child's cache image MAP sends no second region; its dlclose works */
    reset();
    e[0].debugid = KD_EV_DYLD_MAP_A;
    e[0].arg3 = CACHE + 0x7000;
    e[1].debugid = KD_EV_DYLD_MAP_B;
    dyld_event(s, &e[0], PID + 1, true, 40, &o);
    dyld_event(s, &e[1], PID + 1, true, 41, &o);
    e[0].debugid = KD_EV_DYLD_UNMAP_A;
    e[0].arg3 = 0x102000000ull;
    e[1].debugid = KD_EV_DYLD_UNMAP_B;
    dyld_event(s, &e[0], PID + 1, true, 50, &o);
    dyld_event(s, &e[1], PID + 1, true, 51, &o);
    CHECK(g.n == 1 && g.r[0].type == EVENT_MODULE_UNLOADED && g.r[0].pid == PID + 1 && g.r[0].base == 0x102000000ull);
    /* untraced: ignored */
    reset();
    e[0].debugid = KD_EV_DYLD_MAP_A;
    e[0].arg3 = 0x103000000ull;
    e[1].debugid = KD_EV_DYLD_MAP_B;
    dyld_event(s, &e[0], PID + 2, false, 60, &o);
    dyld_event(s, &e[1], PID + 2, false, 61, &o);
    CHECK(g.n == 0);
    arena_release(&a);
}

/* A small ring that overflows during a hold: the held place is released
 * (expired), the stream goes on, nothing is back-dated, the next MAP is sent at
 * its own time. A child's later hold lands at the same ring offset: the
 * target's late UNMAP must not fill it (the held slot's id). */
#define CHILD 701u
#define CTID  0x9100u
static void test_hold_overflow(void)
{
    g_hold_bytes = 12288;
    g_flags = CAPTURE_FOLLOW_CHILDREN;
    Decoder *d = make(CACHE_SZ);
    g_hold_bytes = g_flags = 0;
    if (!d) return;
    ev(1000, KD_EV_EXEC, TID, PID, 0, 0, 0);
    for (uint32_t i = 0; i < 150; i++) sched(1100 + i, TID); /* about 11 KB of slots */
    run(d);
    CHECK(count_type(EVENT_CONTEXT_SWITCH) == 150); /* the ring overflowed: released */
    ev(5000, KD_EV_NEWTHREAD, TID, CTID, CHILD, 0, 0x88);   /* a child */
    ev(5100, KD_EV_EXEC, CTID, CHILD, 0, 0, 0);             /* its hold, again at offset 0 */
    image(6000, TID, KD_EV_DYLD_UNMAP_A, DISK_DYLD, 0xD1, 1, 2, "/usr/lib/dyld");   /* target, too late */
    image(6100, CTID, KD_EV_DYLD_UNMAP_A, DISK_DYLD + 0x100000, 0xD2, 1, 2, "/usr/lib/dyld");
    image(7000, TID, KD_EV_DYLD_MAP_A, MAIN, 0x11, 1, 3, "/bin/main");
    run(d);
    decode_flush(d, &g_sink);
    CHECK(g.order_ok);
    const Rec *m = nth_module(0);
    CHECK(m && m->type == EVENT_MODULE_LOADED && m->pid == CHILD && m->time == 5100 && m->base == DISK_DYLD + 0x100000);
    m = nth_module(1);
    CHECK(m && m->type == EVENT_MODULE_UNLOADED && m->pid == CHILD && m->time == 6102);
    m = nth_module(2);
    CHECK(m && m->type == EVENT_MODULE_LOADED && m->pid == PID && m->base == MAIN && m->time == 7002);
    CHECK(nth_module(3) == NULL);
    for (size_t i = 0; i < g.n; i++)
        CHECK(!(g.r[i].type == EVENT_MODULE_LOADED && g.r[i].pid == PID && g.r[i].base == DISK_DYLD));
    DyldStats st;
    decode_dyld_stats(d, &st);
    CHECK(st.holds == 2 && st.holds_expired == 1 && st.dyld_backdated == 1);
    decode_destroy(d);
}

/* Attach (dyld_note): mac_task_images sends dyld before the region, so the
 * in-cache dyld is recorded before the cache is known; an UNMAP of its base
 * is still no unload, with the cache length known or not. */
static void test_attach_dyld_unmap(void)
{
    for (int known = 0; known < 2; known++) {
        Arena a;
        CHECK(arena_init(&a, (size_t)16 << 20));
        DyldConfig cfg;
        memset(&cfg, 0, sizeof cfg);
        DyldState *s = dyld_create(&a, &cfg);
        CHECK(s != NULL);
        if (!s) { arena_release(&a); return; }
        reset();
        DyldOut o = { put_direct, hold_none, fill_none, NULL };
        note(s, CACHE + 0x1000, 0, 0, "/usr/lib/dyld");
        note(s, MAIN, 0, 0, "/bin/main");
        note(s, CACHE, known ? CACHE_SZ : 0, MODULE_SHARED_CACHE, CACHE_PATH);
        KdBuf e[2];
        memset(e, 0, sizeof e);
        e[0].debugid = KD_EV_DYLD_UNMAP_A;
        e[0].arg3 = CACHE + 0x1000;
        e[0].arg5 = TID;
        e[1].debugid = KD_EV_DYLD_UNMAP_B;
        e[1].arg2 = UINT64_MAX;
        e[1].arg5 = TID;
        dyld_event(s, &e[0], PID, true, 20, &o);
        dyld_event(s, &e[1], PID, true, 21, &o);
        CHECK(g.n == 0);
        e[0].arg3 = MAIN; /* main is still unloadable */
        dyld_event(s, &e[0], PID, true, 30, &o);
        dyld_event(s, &e[1], PID, true, 31, &o);
        CHECK(g.n == 1 && g.r[0].type == EVENT_MODULE_UNLOADED && g.r[0].base == MAIN);
        arena_release(&a);
    }
}

int test_macos_dyld(void)
{
    failures = 0;
    test_launch();
    test_hold_timeout();
    test_dyld_on_disk_and_no_cache_size();
    test_strings();
    test_fork();
    test_hold_overflow();
    test_attach_dyld_unmap();
    return failures;
}
