/* Phase 2 benchmark (T2v): ten simulated minutes of one thread sampled at
 * 10 kHz (6 million on-CPU samples) with call stacks 8 to 19 frames deep,
 * ingested in simulated UI frames of 16 ms (160 samples) and folded into a
 * call tree after each. Prints bytes per sample (session arenas) and the
 * fold time. PROF_BENCH_SECONDS shortens it (default 600). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "session/ingest.h"

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

#define BN_PID 100u
#define BN_TID 7u
#define BN_T0  1000000000ull
#define BN_RATE 10000u
#define BN_FRAME_SAMPLES 160u /* 16 ms at 10 kHz */
#define BN_MAXD 19u

static SymModule bn_add_module(Symbols *s, const SymModuleDesc *d)
{ (void)s; (void)d; return 1; }
static const SymbolsOps bn_ops = { .add_module = bn_add_module };

/* Functions are 256-byte slots; the resolver names each address by its slot. */
static uint32_t bn_frames(void *ctx, const AggFrameRef *fr, uint32_t flags, AggFuncKey *out, uint32_t max)
{
    (void)ctx; (void)flags; (void)max;
    memset(out, 0, sizeof *out);
    out->flags = AGG_FUNC_NO_MODULE;
    out->start = fr->offset & ~(uint64_t)0xff;
    return 1;
}
static bool bn_is_system(void *ctx, SymModule m) { (void)ctx; (void)m; return false; }
static const AggResolver bn_resolver = { NULL, bn_frames, bn_is_system, NULL, NULL, NULL, NULL };

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* A stack out of 256 shapes: a binary tree in the outer frames (frame k from
 * the outside depends on bit k of the shape), so stacks share prefixes. Fills
 * f leaf first and returns the depth. */
static uint32_t bn_stack(uint32_t shape, uint64_t *f)
{
    uint32_t depth = 8u + shape % 12u;
    for (uint32_t k = 0; k < depth; k++) {
        uint32_t bit = (shape >> (k < 8u ? k : 7u)) & 1u;
        uint32_t slot = k * 4u + bit * 2u + (k >= 8u ? shape % 2u : 0u);
        f[depth - 1u - k] = 0x100000000ull + (uint64_t)slot * 0x100u + 0x20u;
    }
    return depth;
}

int test_bench(void)
{
    int failures = 0;
    const char *e = getenv("PROF_BENCH_SECONDS");
    uint64_t seconds = e ? strtoull(e, NULL, 10) : 600;
    if (seconds == 0)
        seconds = 600;
    uint64_t total = seconds * BN_RATE;

    Session *s = calloc(1, sizeof *s);
    Symbols syms;
    memset(&syms, 0, sizeof syms);
    syms.ops = &bn_ops;
    SessionEnv env;
    memset(&env, 0, sizeof env);
    env.symbols = &syms;
    env.capture_id = 1;
    CHECK(s && session_init(s, (size_t)4 << 30, &env));
    if (!s || failures)
        return failures + 1;

    EventCaptureStarted st;
    memset(&st, 0, sizeof st);
    st.h.size = sizeof st;
    st.h.type = EVENT_CAPTURE_STARTED;
    st.time_ns = BN_T0;
    st.pid = BN_PID;
    st.rate_hz = BN_RATE;
    st.mode = CAPTURE_LAUNCHED;
    CHECK(session_ingest(s, &st.h));
    session_publish(s);

    SessionQuery q;
    memset(&q, 0, sizeof q);
    q.mode = QUERY_ON_CPU;
    q.end_ns = SESSION_TIME_OPEN;
    AggProfile *p = agg_profile_create(&q, 1);
    CHECK(p != NULL);
    if (!p)
        return failures + 1;

    union { EventSample e; uint64_t raw[64]; } r;
    uint64_t *fr = r.raw + sizeof(EventSample) / 8;
    uint64_t rng = 88172645463325252ull, frames_total = 0, fold_ns = 0, fold_max = 0, ui_frames = 0;
    uint64_t t_all = now_ns();
    for (uint64_t i = 0; i < total; i++) {
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        /* skewed: low shapes are hot */
        uint32_t a = (uint32_t)(rng >> 20) & 255u, b = (uint32_t)(rng >> 40) & 255u;
        uint32_t shape = a < b ? a : b;
        memset(&r, 0, sizeof r.e);
        uint32_t depth = bn_stack(shape, fr);
        r.e.h.size = (uint32_t)(sizeof(EventSample) + 8u * depth);
        r.e.h.type = EVENT_SAMPLE;
        r.e.time_ns = BN_T0 + 1000000000ull / BN_RATE * (i + 1);
        r.e.tid = BN_TID;
        r.e.pid = BN_PID;
        r.e.kind = SAMPLE_ON_CPU;
        r.e.frame_count = depth;
        if (!session_ingest(s, &r.e.h)) {
            CHECK(0);
            break;
        }
        frames_total += depth;
        if ((i + 1) % BN_FRAME_SAMPLES == 0 || i + 1 == total) {
            session_publish(s);
            SessionSnapshot snap;
            session_snapshot(s, &snap);
            uint64_t t = now_ns();
            AggStatus as = agg_profile_fold(p, s, &snap, &bn_resolver, NULL);
            uint64_t d = now_ns() - t;
            CHECK(as == AGG_DONE);
            fold_ns += d;
            if (d > fold_max)
                fold_max = d;
            ui_frames++;
        }
    }
    /* the stop makes the last sample publishable (published_ns = stop + 1) */
    EventCaptureStopped sp;
    memset(&sp, 0, sizeof sp);
    sp.h.size = sizeof sp;
    sp.h.type = EVENT_CAPTURE_STOPPED;
    sp.time_ns = BN_T0 + 1000000000ull / BN_RATE * (total + 1);
    sp.reason = STOP_REQUESTED;
    CHECK(session_ingest(s, &sp.h));
    session_publish(s);
    {
        SessionSnapshot last;
        session_snapshot(s, &last);
        uint64_t t = now_ns();
        CHECK(agg_profile_fold(p, s, &last, &bn_resolver, NULL) == AGG_DONE);
        fold_ns += now_ns() - t;
        ui_frames++;
    }
    double wall = (double)(now_ns() - t_all) / 1e9;

    SessionSnapshot snap;
    session_snapshot(s, &snap);
    CHECK(snap.cpu_samples == total);
    const AggTreeNode *root = seg_at(&p->tree, 0);
    if (root->total_samples != total)
        fprintf(stderr, "root total_samples %u, expected %llu\n", root->total_samples, (unsigned long long)total);
    CHECK(root->total_samples == total);

    double n = (double)total;
    size_t data = s->data.used, tables = s->tables.used;
    printf("bench: %llu s at %u Hz, %llu samples, %.1f frames/sample, nodes %u (session), "
           "tree nodes %u, wall %.1f s\n",
           (unsigned long long)seconds, BN_RATE, (unsigned long long)total, (double)frames_total / n,
           snap.nodes, seg_count(&p->tree), wall);
    printf("bench: bytes/sample: data arena %.2f, tables arena %.2f, total %.2f (without dedup: %.1f bytes of frames)\n",
           (double)data / n, (double)tables / n, (double)(data + tables) / n, 8.0 * (double)frames_total / n);
    printf("bench: fold: %.1f ns/stack-frame, %.1f ns/sample, %.1f us per UI frame (%u samples), max %.1f us, %llu UI frames\n",
           (double)fold_ns / (double)frames_total, (double)fold_ns / n,
           (double)fold_ns / (double)ui_frames / 1e3, BN_FRAME_SAMPLES, (double)fold_max / 1e3,
           (unsigned long long)ui_frames);

    agg_profile_release(p);
    session_release(s);
    free(s);
    return failures;
}
