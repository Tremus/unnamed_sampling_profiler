/* The leaf-caller splice (src/session/leaf_splice.c, docs/research/leaf-unwind.md).
 *
 * 1. A hand-built session and a table resolver: which samples are spliced
 *    (frameless leaf, lr == frame 1 as at libsystem_m's sin/cos kernels, a
 *    framed leaf, lr inside the leaf's own function, lr 0, a one-frame stack,
 *    lr in no module), the call tree the profile fold builds from them, the
 *    module filter seeing lr's module, and wait samples.
 * 2. The recorded traces build/trace_1k.kdraw and trace_10k.kdraw,
 *    replayed through the decoder and ingest, with the real resolver over
 *    build/spike_target and the running shared cache: the share of on-CPU
 *    samples whose leaf caller is missing, by the spike's own measure ("link
 *    register points somewhere else": lr is neither the walk's frame 1 nor in
 *    the leaf's function), before and after the splice; and no stack gains a
 *    duplicate frame. Skipped when the traces are absent or the machine no
 *    longer matches them (another boot, OS or spike_target build). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_file.h"
#include "base/os_thread.h"
#include "session/agg_resolver.h"
#include "session/ingest.h"

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static int failures;

/* ------------------------------------------------------ table resolver */

/* module 1 (exe at 0x10000): main [0x100, 0x200), caller [0x200, 0x300),
 * leaf_fl [0x300, 0x400) frameless, leaf_fr [0x400, 0x500) framed.
 * module 2 (lib at 0x20000): kern [0x100, 0x200), runs in its caller's frame
 * (no frame of its own, like the sin kernels). */
static uint32_t t_frames(void *ctx, const AggFrameRef *f, uint32_t flags, AggFuncKey *out, uint32_t max)
{
    (void)ctx;
    (void)max;
    memset(out, 0, sizeof *out);
    uint64_t q = f->offset - ((flags & AGG_RESOLVE_RETURN) ? 1u : 0u);
    out->module = f->module;
    if ((f->module == 1 && q >= 0x100 && q < 0x500) || (f->module == 2 && q >= 0x100 && q < 0x200)) {
        out->start = q & ~(uint64_t)0xFF;
    } else {
        out->start = f->offset;
        out->reserved = 1;
    }
    return 1;
}

static bool t_leaf_caller(void *ctx, const AggFrameRef *f)
{
    (void)ctx;
    return (f->module == 1 && f->offset >= 0x300 && f->offset < 0x400) ||
           (f->module == 2 && f->offset >= 0x100 && f->offset < 0x200);
}

static uint64_t t_generation(void *ctx) { (void)ctx; return 1; }

static SessionNode *node(Session *s, uint64_t addr, uint32_t parent, uint16_t depth, uint32_t module,
                         uint16_t flags)
{
    SessionNode *n = seg_push(&s->nodes, &s->tables);
    n->addr = addr;
    n->parent = parent;
    n->module = module;
    n->process = 0;
    n->depth = depth;
    n->flags = flags;
    return n;
}

static void module(Session *s, uint64_t base, SymModule sym)
{
    SessionModule *m = seg_push(&s->modules, &s->tables);
    memset(m, 0, sizeof *m);
    m->base = base;
    m->size = 0x1000;
    m->unload_ns = SESSION_TIME_OPEN;
    m->sym = sym;
}

/* Self samples of the top-down path process -> keys[0] -> ... -> keys[n-1]
 * (keys as (module, start)); -1 if the path is absent. */
static int64_t path_self(const AggProfile *p, const uint64_t (*keys)[2], uint32_t n)
{
    const AggTreeNode *root = seg_at(&p->tree, 0);
    uint32_t cur = root->first_child; /* the process level */
    if (cur == SESSION_NONE) return -1;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t c = ((const AggTreeNode *)seg_at(&p->tree, cur))->first_child;
        for (; c != SESSION_NONE; c = ((const AggTreeNode *)seg_at(&p->tree, c))->next_sibling) {
            const AggFunction *f = seg_at(&p->functions, ((const AggTreeNode *)seg_at(&p->tree, c))->func);
            if (f->key.module == keys[i][0] && f->key.start == keys[i][1]) break;
        }
        if (c == SESSION_NONE) return -1;
        cur = c;
    }
    return (int64_t)((const AggTreeNode *)seg_at(&p->tree, cur))->self_samples;
}

static void test_synthetic(void)
{
    Session s;
    memset(&s, 0, sizeof s);
    CHECK(arena_init(&s.tables, (size_t)64 << 20) && arena_init(&s.data, (size_t)64 << 20));
    seg_init(&s.processes, sizeof(SessionProcess), 2);
    seg_init(&s.threads, sizeof(SessionThread), 2);
    seg_init(&s.modules, sizeof(SessionModule), 2);
    seg_init(&s.nodes, sizeof(SessionNode), 4);
    seg_init(&s.cpu_samples, sizeof(SessionCpuSample), 4);
    seg_init(&s.wait_samples, sizeof(SessionWaitSample), 4);
    seg_init(&s.marks, sizeof(SessionMark), 2);
    SessionProcess *pr = seg_push(&s.processes, &s.tables);
    pr->pid = 7;
    seg_init(&pr->map_changes, sizeof(SessionMapChange), 2);
    for (int i = 0; i < 2; i++)
        ((SessionMapChange *)seg_push(&pr->map_changes, &s.tables))->time_ns = 0;
    SessionThread *th = seg_push(&s.threads, &s.tables);
    th->tid = 70;
    seg_init(&th->transitions, sizeof(SessionTransition), 2);
    SessionMark *mk = seg_push(&s.marks, &s.data);
    mk->time_ns = 1;
    mk->kind = SESSION_MARK_STARTED;
    mk->value = 1000;
    module(&s, 0x10000, 1);
    module(&s, 0x20000, 2);

    node(&s, 0, SESSION_NONE, 0, SESSION_NONE, SESSION_NODE_ROOT); /* 0 */
    node(&s, 0x10150, 0, 1, 0, SESSION_NODE_RETURN);                /* 1 main */
    node(&s, 0x10250, 1, 2, 0, SESSION_NODE_RETURN);                /* 2 caller (called by main) */
    node(&s, 0x10310, 1, 2, 0, 0);                                  /* 3 leaf_fl, frame 1 = main */
    node(&s, 0x20110, 2, 3, 1, 0);                                  /* 4 kern, frame 1 = caller */
    node(&s, 0x10410, 2, 3, 0, 0);                                  /* 5 leaf_fr */
    node(&s, 0x10320, 0, 1, 0, 0);                                  /* 6 leaf_fl alone */
    static const struct { uint32_t node; uint64_t lr; } cs[] = {
        { 3, 0x10250 }, /* 0 spliced: main, caller, leaf_fl */
        { 4, 0x10250 }, /* 1 lr == frame 1: no splice, no second "caller" */
        { 5, 0x10250 }, /* 2 framed leaf */
        { 3, 0x10318 }, /* 3 lr inside leaf_fl itself */
        { 3, 0 },       /* 4 no lr */
        { 6, 0x10250 }, /* 5 one frame: caller, leaf_fl */
        { 3, 0x30000 }, /* 6 lr in no module */
        { 3, 0x20150 }, /* 7 lr in the lib */
    };
    for (uint32_t i = 0; i < 8; i++) {
        SessionCpuSample *c = seg_push(&s.cpu_samples, &s.data);
        c->time_ns = 1000 + i;
        c->node = cs[i].node;
        c->lr = cs[i].lr;
    }
    SessionWaitSample *w = seg_push(&s.wait_samples, &s.data);
    memset(w, 0, sizeof *w);
    w->time_ns = 2000;
    w->wait_ns = 500;
    w->node = 3;
    w->lr = 0x10250;
    w->wakeup = SESSION_NONE;
    seg_publish(&s.processes);
    seg_publish(&s.threads);
    seg_publish(&s.modules);
    seg_publish(&s.nodes);
    seg_publish(&s.cpu_samples);
    seg_publish(&s.wait_samples);
    seg_publish(&s.marks);
    seg_publish(&pr->map_changes);
    atomic_store_release_u64(&s.published_ns, 100000);
    SessionSnapshot snap;
    session_snapshot(&s, &snap);

    AggResolver r = { NULL, t_frames, NULL, NULL, t_generation, t_leaf_caller, NULL };
    Arena a;
    CHECK(arena_init(&a, (size_t)1 << 20));
    AggSplice sp;
    CHECK(agg_splice_init(&sp, &a));
    static const bool want[8] = { true, false, false, false, false, true, true, true };
    for (uint32_t i = 0; i < 8; i++) {
        AggFrameRef out;
        bool got = agg_splice(&sp, &s, &snap, &r, cs[i].node, cs[i].lr, 1000 + i, &out);
        CHECK(got == want[i]);
        if (got && i == 0) CHECK(out.module == 1 && out.offset == 0x250 && out.process == 0);
        if (got && i == 6) CHECK(out.module == 0 && out.offset == 0x30000);
        if (got && i == 7) CHECK(out.module == 2 && out.offset == 0x150);
    }
    /* no leaf_caller: never */
    AggResolver bare = r;
    bare.leaf_caller = NULL;
    AggFrameRef o;
    CHECK(!agg_splice(&sp, &s, &snap, &bare, 3, 0x10250, 1000, &o));
    /* a root or an out-of-range leaf */
    CHECK(!agg_splice(&sp, &s, &snap, &r, 0, 0x10250, 1000, &o));
    CHECK(!agg_splice(&sp, &s, &snap, &r, 99, 0x10250, 1000, &o));

    /* a module map too big for the scratch list: no splice (not a raw frame) */
    {
        Session big = s;
        seg_init(&big.modules, sizeof(SessionModule), 10);
        module(&big, 0x10000, 1);
        module(&big, 0x20000, 2);
        for (uint32_t i = 0; i < AGG_SPLICE_MODULES; i++) module(&big, 0x1000000 + (uint64_t)i * 0x100, 3);
        seg_publish(&big.modules);
        SessionSnapshot bs;
        session_snapshot(&big, &bs);
        AggSplice bsp;
        CHECK(agg_splice_init(&bsp, &a));
        CHECK(!agg_splice(&bsp, &big, &bs, &r, 3, 0x10250, 1000, &o));
        CHECK(bsp.overflow && !agg_splice(&bsp, &big, &bs, &r, 3, 0x10250, 1001, &o));
    }
    arena_release(&a);

    SessionQuery q;
    memset(&q, 0, sizeof q);
    q.end_ns = SESSION_TIME_OPEN;
    q.mode = QUERY_ON_CPU;
    AggProfile *p = agg_profile_create(&q, 1);
    CHECK(p && agg_profile_fold(p, &s, &snap, &r, NULL) == AGG_DONE);
    if (p) {
        static const uint64_t k0[][2] = { { 1, 0x100 }, { 1, 0x200 }, { 1, 0x300 } };
        CHECK(path_self(p, k0, 3) == 1);
        static const uint64_t k1[][2] = { { 1, 0x100 }, { 1, 0x200 }, { 2, 0x100 } };
        CHECK(path_self(p, k1, 3) == 1);
        static const uint64_t k1d[][2] = { { 1, 0x100 }, { 1, 0x200 }, { 1, 0x200 } };
        CHECK(path_self(p, k1d, 3) == -1); /* no duplicate caller anywhere */
        static const uint64_t k2[][2] = { { 1, 0x100 }, { 1, 0x200 }, { 1, 0x400 } };
        CHECK(path_self(p, k2, 3) == 1);
        static const uint64_t k3[][2] = { { 1, 0x100 }, { 1, 0x300 } };
        CHECK(path_self(p, k3, 2) == 2); /* samples 3 and 4, as walked */
        static const uint64_t k5[][2] = { { 1, 0x200 }, { 1, 0x300 } };
        CHECK(path_self(p, k5, 2) == 1);
        static const uint64_t k7[][2] = { { 1, 0x100 }, { 2, 0x100 }, { 1, 0x300 } };
        CHECK(path_self(p, k7, 3) == 1);
        CHECK(((const AggTreeNode *)seg_at(&p->tree, 0))->total_samples == 8);
        /* lr in no module: a no-module frame between main and leaf_fl */
        uint32_t found = 0;
        for (uint32_t i = 0; i < p->functions.pending; i++) {
            const AggFunction *f = seg_at(&p->functions, i);
            if ((f->key.flags & AGG_FUNC_NO_MODULE) && f->key.start == 0x30000) found = f->total_samples;
        }
        CHECK(found == 1);
    }
    agg_profile_release(p);

    /* the module filter sees lr's module: kern's sample and sample 7 */
    SymModule lib = 2;
    q.modules = &lib;
    q.module_count = 1;
    p = agg_profile_create(&q, 2);
    CHECK(p && agg_profile_fold(p, &s, &snap, &r, NULL) == AGG_DONE);
    if (p) CHECK(((const AggTreeNode *)seg_at(&p->tree, 0))->total_samples == 2);
    agg_profile_release(p);

    /* wait samples splice too */
    memset(&q, 0, sizeof q);
    q.end_ns = SESSION_TIME_OPEN;
    q.mode = QUERY_WAITING;
    p = agg_profile_create(&q, 3);
    CHECK(p && agg_profile_fold(p, &s, &snap, &r, NULL) == AGG_DONE);
    if (p) {
        static const uint64_t k0[][2] = { { 1, 0x100 }, { 1, 0x200 }, { 1, 0x300 } };
        CHECK(path_self(p, k0, 3) == 1);
    }
    agg_profile_release(p);
    arena_release(&s.tables);
    arena_release(&s.data);
}

/* -------------------------------------------------------- recorded trace */

#if defined(__APPLE__) && defined(__aarch64__) && defined(SPIKE_TARGET_PATH) && defined(KDRAW_DIR)
#include <uuid/uuid.h>

#include "capture/macos/kdraw_replay.h"
#include "symbols/macho.h"

extern const void *_dyld_get_shared_cache_range(size_t *length);
extern bool _dyld_get_shared_cache_uuid(uuid_t uuid);

#define EXE_VMADDR 0x100000000ull

typedef struct {
    Arena     arena;
    uint64_t *pcs;
    uint32_t  n, cap;
} PcScan;

static void scan_pcs(void *user, const RecordHeader *h)
{
    PcScan *x = user;
    if (h->type != EVENT_SAMPLE) return;
    const EventSample *e = (const EventSample *)(const void *)h;
    if (e->kind != SAMPLE_ON_CPU || !e->frame_count || x->n == x->cap) return;
    uint64_t pc = e->frames[0];
    if (pc >= EXE_VMADDR && pc < 0x180000000ull) x->pcs[x->n++] = pc;
}

static int u64_cmp(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

typedef struct {
    Session  *s;
    uint64_t  exe_base, exe_size, cache_base, cache_size;
    uint8_t   exe_uuid[16], cache_uuid[16];
    uint32_t  pid;
    bool      ok;
} Feed;

static void ingest_module(Feed *f, uint64_t t, uint64_t base, uint64_t size, const uint8_t *uuid,
                          uint32_t flags, const char *path)
{
    union { EventModule m; uint8_t b[sizeof(EventModule) + 1024]; } u;
    memset(&u, 0, sizeof u);
    uint32_t pl = (uint32_t)strlen(path);
    u.m.h.size = (uint32_t)RECORD_PAD(sizeof(EventModule) + pl);
    u.m.h.type = EVENT_MODULE_LOADED;
    u.m.time_ns = t;
    u.m.base = base;
    u.m.size = size;
    memcpy(u.m.id, uuid, 16);
    u.m.id_kind = MODULE_ID_MACHO_UUID;
    u.m.id_len = 16;
    u.m.pid = f->pid;
    u.m.flags = MODULE_AT_START | flags;
    u.m.path_len = pl;
    memcpy(u.m.path, path, pl);
    f->ok = session_ingest(f->s, &u.m.h) && f->ok;
}

static void feed(void *user, const RecordHeader *h)
{
    Feed *f = user;
    /* this test supplies the module map itself (the exe and this boot's
     * cache); modules the decoder finds in the trace are left out */
    if (h->type == EVENT_MODULE_LOADED || h->type == EVENT_MODULE_UNLOADED) return;
    f->ok = session_ingest(f->s, h) && f->ok;
    uint64_t t = 0;
    if (h->type == EVENT_CAPTURE_STARTED) {
        const EventCaptureStarted *st = (const EventCaptureStarted *)(const void *)h;
        f->pid = st->pid;
        t = st->time_ns;
    } else if (h->type == EVENT_PROCESS_EXEC && ((const EventProcessExec *)(const void *)h)->pid == f->pid) {
        t = ((const EventProcessExec *)(const void *)h)->time_ns; /* an exec ends the map: map again */
    } else {
        return;
    }
    ingest_module(f, t, f->exe_base, f->exe_size, f->exe_uuid, 0, SPIKE_TARGET_PATH);
    ingest_module(f, t, f->cache_base, f->cache_size, f->cache_uuid, MODULE_SHARED_CACHE, "");
}

/* lr's class by the spike's measure: 0 frame 1, 1 in the leaf's own function, 2 somewhere else. */
typedef struct {
    uint64_t total, before[3], after[3], spliced, duplicates, recursive, kernel_case, pending;
} Measure;

static void measure_one(const Session *s, const SessionSnapshot *snap, const AggResolver *r, AggSplice *sp,
                        uint32_t leaf, uint64_t lr, uint64_t t, Measure *m)
{
    const SessionNode *ln = session_node(s, leaf);
    if (ln->flags & (SESSION_NODE_ROOT | SESSION_NODE_TRUNCATED)) return;
    m->total++;
    const SessionNode *pn = ln->parent != SESSION_NONE ? session_node(s, ln->parent) : NULL;
    bool has_f1 = pn && !(pn->flags & (SESSION_NODE_ROOT | SESSION_NODE_TRUNCATED));
    uint64_t f1 = has_f1 ? pn->addr : 0;
    int cls;
    if (lr && lr == f1) {
        cls = 0;
    } else {
        cls = 2;
        if (lr && ln->module != SESSION_NONE) {
            /* lr in the leaf's module and function (keys compared as lookups) */
            const SessionModule *lm = session_module(s, ln->module);
            if (lr >= lm->base && (!lm->size || lr - lm->base < lm->size)) {
                AggFrameRef a = { ln->addr - lm->base, t, lm->sym, ln->process };
                AggFrameRef b = { lr - lm->base, t, lm->sym, ln->process };
                AggFuncKey ka, kb;
                memset(&ka, 0, sizeof ka);
                memset(&kb, 0, sizeof kb);
                r->frames(r->ctx, &a, 0, &ka, 1);
                r->frames(r->ctx, &b, 0, &kb, 1);
                if (!(ka.flags & (AGG_FUNC_PROVISIONAL | AGG_FUNC_NO_MODULE)) && !ka.reserved &&
                    memcmp(&ka, &kb, sizeof ka) == 0)
                    cls = 1;
            }
        }
    }
    m->before[cls]++;
    AggFrameRef out;
    if (agg_splice(sp, s, snap, r, leaf, lr, t, &out)) {
        m->spliced++;
        m->after[0]++;
        /* A duplicate: the spliced caller is the same frame as frame 1 (same
         * return address). The same function at another address is not one:
         * a recursive function (trace_1k: objc's realizeClassWithoutSwift
         * calling itself) has itself as lr's function and as frame 1's. */
        if (has_f1 && out.module && pn->module != SESSION_NONE) {
            const SessionModule *pm = session_module(s, pn->module);
            AggFrameRef pf = { pn->addr - pm->base, t, pm->sym, ln->process };
            AggFuncKey kl, kp;
            memset(&kl, 0, sizeof kl);
            memset(&kp, 0, sizeof kp);
            r->frames(r->ctx, &out, AGG_RESOLVE_RETURN, &kl, 1);
            r->frames(r->ctx, &pf, AGG_RESOLVE_RETURN, &kp, 1);
            if (memcmp(&kl, &kp, sizeof kl) == 0) {
                if (out.module == pf.module && out.offset == pf.offset) m->duplicates++;
                else m->recursive++;
            }
        }
    } else {
        m->after[cls]++;
        if (lr && lr == f1 && ln->module != SESSION_NONE && r->leaf_caller) {
            const SessionModule *lm = session_module(s, ln->module);
            AggFrameRef a = { ln->addr - lm->base, t, lm->sym, ln->process };
            if (r->leaf_caller(r->ctx, &a)) m->kernel_case++; /* would have been spliced without the frame-1 test */
        }
    }
}

/* The spike's printed count for a report line, or -1. */
static long report_count(const char *path, const char *prefix)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[512];
    long v = -1;
    size_t pl = strlen(prefix);
    while (fgets(line, sizeof line, f))
        if (strncmp(line, prefix, pl) == 0) { v = strtol(line + pl, NULL, 10); break; }
    fclose(f);
    return v;
}

/* The file opens for reading (access(path, R_OK) == 0 on POSIX). */
static bool trace_readable(const char *path)
{
    OsFile f = OS_FILE_INIT;
    if (os_file_open_read(path, 0, &f) != OS_OK) return false;
    os_file_close(&f);
    return true;
}

static void test_trace(const char *name)
{
    char path[1024], rpath[1024];
    snprintf(path, sizeof path, "%s/%s.kdraw", KDRAW_DIR, name);
    snprintf(rpath, sizeof rpath, "%s/%s.txt", KDRAW_DIR, name);
    long spike_else = report_count(rpath, "link register points somewhere else:");
    long spike_total = report_count(rpath, "on-cpu samples:");
    if (!trace_readable(path) || spike_else < 0 || spike_total <= 0) {
        printf("leaf splice %s: trace or report absent: skipped\n", name);
        return;
    }

    /* the exe's base: leaf-unwind.md's rule, the most common pc in the exe's range, page aligned */
    PcScan sc;
    memset(&sc, 0, sizeof sc);
    CHECK(arena_init(&sc.arena, (size_t)64 << 20));
    sc.cap = 1u << 20;
    sc.pcs = arena_push(&sc.arena, (size_t)sc.cap * sizeof *sc.pcs);
    KdrawInfo info;
    if (!sc.pcs || kdraw_replay(path, scan_pcs, &sc, &info) != KDRAW_OK || sc.n == 0) {
        printf("leaf splice %s: unreadable trace: skipped\n", name);
        arena_release(&sc.arena);
        return;
    }
    qsort(sc.pcs, sc.n, sizeof *sc.pcs, u64_cmp);
    uint64_t best = 0, best_n = 0;
    for (uint32_t i = 0, j; i < sc.n; i = j) {
        for (j = i; j < sc.n && sc.pcs[j] == sc.pcs[i]; j++) {}
        if (j - i > best_n) { best_n = j - i; best = sc.pcs[i]; }
    }
    arena_release(&sc.arena);

    Feed f;
    memset(&f, 0, sizeof f);
    f.ok = true;
    f.exe_base = EXE_VMADDR + ((best - EXE_VMADDR) & ~(uint64_t)0x3FFF);
    MachO bin;
    Arena ma;
    CHECK(arena_init(&ma, (size_t)16 << 20));
    if (macho_open(&bin, SPIKE_TARGET_PATH, NULL, &ma) != MACHO_OK) {
        printf("leaf splice %s: %s unreadable: skipped\n", name, SPIKE_TARGET_PATH);
        arena_release(&ma);
        return;
    }
    for (uint32_t i = 0; i < bin.nsegs; i++)
        if (strcmp(bin.segs[i].name, "__PAGEZERO") != 0 && bin.segs[i].vmaddr + bin.segs[i].vmsize > bin.image_base)
            if (bin.segs[i].vmaddr + bin.segs[i].vmsize - bin.image_base > f.exe_size)
                f.exe_size = bin.segs[i].vmaddr + bin.segs[i].vmsize - bin.image_base;
    memcpy(f.exe_uuid, bin.uuid, 16);
    macho_close(&bin);
    arena_release(&ma);
    size_t clen = 0;
    const void *cb = _dyld_get_shared_cache_range(&clen);
    uuid_t cu;
    if (!cb || !_dyld_get_shared_cache_uuid(cu)) {
        printf("leaf splice %s: no shared cache: skipped\n", name);
        return;
    }
    f.cache_base = (uint64_t)(uintptr_t)cb;
    f.cache_size = clen;
    memcpy(f.cache_uuid, cu, 16);

    Symbols *sym = symbols_create(NULL, NULL);
    CHECK(sym != NULL);
    if (!sym) return;
    Session *s = calloc(1, sizeof *s); /* the struct only; its tables are arenas */
    SessionEnv env;
    memset(&env, 0, sizeof env);
    env.symbols = sym;
    env.capture_id = 1;
    CHECK(s && session_init(s, (size_t)1 << 30, &env));
    if (!s) { sym->ops->destroy(sym); return; }
    f.s = s;
    CHECK(kdraw_replay(path, feed, &f, &info) == KDRAW_OK);
    EventCaptureStopped stop;
    memset(&stop, 0, sizeof stop);
    stop.h.size = sizeof stop;
    stop.h.type = EVENT_CAPTURE_STOPPED;
    stop.time_ns = info.last_ns + 1;
    stop.reason = STOP_REQUESTED;
    f.ok = session_ingest(s, &stop.h) && f.ok;
    session_publish(s);
    CHECK(f.ok);
    SessionSnapshot snap;
    session_snapshot(s, &snap);

    AggSymResolver *ar = agg_sym_resolver_create(sym, s);
    CHECK(ar != NULL);
    const AggResolver *r = ar ? agg_sym_resolver(ar) : NULL;
    Arena a;
    CHECK(arena_init(&a, (size_t)16 << 20));
    AggSplice sp;
    CHECK(agg_splice_init(&sp, &a));
    Measure m, mw;
    /* until every module the stacks need is read (the first passes queue them) */
    for (int pass = 0; r && pass < 400; pass++) {
        uint64_t g = sym->ops->generation(sym);
        memset(&m, 0, sizeof m);
        memset(&mw, 0, sizeof mw);
        for (uint32_t i = 0; i < snap.wait_samples; i++) {
            const SessionWaitSample *w = session_wait_sample(s, i);
            if (w->time_ns >= snap.time_ns) break;
            measure_one(s, &snap, r, &sp, w->node, w->lr, w->time_ns, &mw);
        }
        for (uint32_t i = 0; i < snap.cpu_samples; i++) {
            const SessionCpuSample *c = session_cpu_sample(s, i);
            if (c->time_ns >= snap.time_ns) break;
            measure_one(s, &snap, r, &sp, c->node, c->lr, c->time_ns, &m);
            const SessionNode *ln = session_node(s, c->node);
            const SessionNode *pn = ln->parent != SESSION_NONE ? session_node(s, ln->parent) : NULL;
            /* touch frame 1 and lr's modules too, so they are read */
            if (pn && pn->module != SESSION_NONE) {
                const SessionModule *pm = session_module(s, pn->module);
                SymLookup lk;
                if (sym->ops->lookup(sym, pm->sym, pn->addr - pm->base, SYM_LOOKUP_RETURN_ADDRESS, &lk) == SYM_PENDING)
                    m.pending++;
            }
            if (ln->module != SESSION_NONE) {
                const SessionModule *lm = session_module(s, ln->module);
                uint32_t st;
                if (sym->ops->leaf_state(sym, lm->sym, ln->addr - lm->base, &st) == SYM_PENDING) m.pending++;
            }
        }
        if (!m.pending && sym->ops->generation(sym) == g) break;
        os_sleep_ms(20);
    }
    double before = m.total ? 100.0 * (double)m.before[2] / (double)m.total : 0;
    double after = m.total ? 100.0 * (double)m.after[2] / (double)m.total : 0;
    printf("leaf splice %s: on-cpu %llu (spike %ld); caller missing before %llu (%.2f%%, spike %ld), after %llu "
           "(%.2f%%); spliced %llu; lr == frame 1 where the leaf has no frame (not spliced) %llu; duplicates %llu (same function at another address: %llu); "
           "pending %llu\n",
           name, (unsigned long long)m.total, spike_total, (unsigned long long)m.before[2], before, spike_else,
           (unsigned long long)m.after[2], after, (unsigned long long)m.spliced, (unsigned long long)m.kernel_case,
           (unsigned long long)m.duplicates, (unsigned long long)m.recursive, (unsigned long long)m.pending);
    printf("leaf splice %s waits: %llu; caller missing before %llu, after %llu; spliced %llu; duplicates %llu\n",
           name, (unsigned long long)mw.total, (unsigned long long)mw.before[2], (unsigned long long)mw.after[2],
           (unsigned long long)mw.spliced, (unsigned long long)mw.duplicates);
    /* the machine must still match the trace: the walk's measure agrees with the spike's */
    long diff = (long)m.before[2] - spike_else;
    if ((uint64_t)spike_total != m.total || diff < -spike_else / 20 || diff > spike_else / 20 || m.pending) {
        printf("leaf splice %s: this machine no longer matches the trace (boot, OS or spike_target build): "
               "skipped\n", name);
    } else {
        CHECK(m.after[2] * 100 < m.total);    /* under 1% */
        CHECK(m.duplicates == 0);
        CHECK(m.kernel_case > m.total / 10);  /* the sin/cos kernels: lr == frame 1, left alone */
        CHECK(m.spliced > m.total / 10);
        /* wait stacks: leaf-unwind.md found nearly all of them in a syscall stub's prologue */
        CHECK(mw.after[2] * 100 < mw.total && mw.duplicates == 0 && mw.spliced * 10 > mw.total * 9);
        /* and the profile fold over the same samples */
        SessionQuery q;
        memset(&q, 0, sizeof q);
        q.end_ns = SESSION_TIME_OPEN;
        q.mode = QUERY_ON_CPU;
        AggProfile *p = agg_profile_create(&q, 1);
        CHECK(p && agg_profile_fold(p, s, &snap, r, NULL) == AGG_DONE);
        if (p) CHECK(((const AggTreeNode *)seg_at(&p->tree, 0))->total_samples == m.total);
        agg_profile_release(p);
    }
    arena_release(&a);
    agg_sym_resolver_destroy(ar);
    session_release(s);
    free(s);
    sym->ops->destroy(sym);
}
#endif

int test_leaf_splice(void)
{
    failures = 0;
    test_synthetic();
#if defined(__APPLE__) && defined(__aarch64__) && defined(SPIKE_TARGET_PATH) && defined(KDRAW_DIR)
    test_trace("trace_1k");
    test_trace("trace_10k");
#endif
    return failures;
}
