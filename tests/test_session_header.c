/* The session header must compile on its own (only the C library and the
 * project's base and capture headers), and its inline parts must work:
 * SegArray indexing across chunks and arena blocks, the snapshot, the result
 * hand-over slot. */
#include <stdio.h>

#include "session/session.h"

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* Returns the number of failed checks. */
int test_session_header(void)
{
    int failures = 0;

    /* SegArray: chunk 0 holds 4 elements, chunk k twice chunk k-1. A 64 KB
     * arena reserve makes later chunks land in chained blocks. */
    Arena a;
    CHECK(arena_init(&a, (size_t)64 << 10));
    SegArray s;
    seg_init(&s, sizeof(SessionCpuSample), 2);
    enum { N = 20000 };
    uint32_t last = 0;
    for (uint32_t i = 0; i < N; i++) {
        SessionCpuSample *p = seg_push(&s, &a);
        CHECK(p != NULL);
        if (!p) break;
        CHECK(p->time_ns == 0 && p->node == 0);
        p->time_ns = 1000u + i;
        p->node = i;
        if (i == 3 || i == 4 || i == 11 || i == 12 || i == N - 1) {
            CHECK(seg_count(&s) == last); /* nothing new is visible before publish */
            last = i + 1u;
            seg_publish(&s);
            CHECK(seg_count(&s) == i + 1u);
        }
    }
    CHECK(a.blocks > 1);
    CHECK(seg_count(&s) == N);
    int bad = 0;
    for (uint32_t i = 0; i < N; i++) {
        const SessionCpuSample *p = seg_at(&s, i);
        if (p->time_ns != 1000u + i || p->node != i) bad++;
    }
    CHECK(bad == 0);
    /* chunk boundaries: 0, 4, 12, 28 start chunks 0..3 */
    CHECK(seg_at(&s, 4) == s.chunk[1] && seg_at(&s, 12) == s.chunk[2] && seg_at(&s, 28) == s.chunk[3]);
    CHECK((char *)seg_at(&s, 11) == (char *)s.chunk[1] + 7 * sizeof(SessionCpuSample));
    /* the largest index still maps into the 32-chunk directory */
    CHECK(seg__msb((SESSION_INDEX_MAX >> 0) + 1u) < SEG_CHUNKS_MAX);
    arena_release(&a);

    /* snapshot of an empty session */
    Session ses;
    memset(&ses, 0, sizeof ses);
    seg_init(&ses.cpu_samples, sizeof(SessionCpuSample), 12);
    ses.cpu_samples.count = 7;
    ses.published_ns = 42;
    SessionSnapshot snap;
    session_snapshot(&ses, &snap);
    CHECK(snap.time_ns == 42 && snap.cpu_samples == 7 && snap.nodes == 0 && snap.epoch == 0);
    CHECK(snap.wait_blocks == 0 && snap.modules == 0);
    CHECK(session_request_clear(&ses) == 1 && ses.clear_request == 1 && session_epoch(&ses) == 0);
    CHECK(!session_quit_requested(&ses));
    session_request_quit(&ses);
    CHECK(session_quit_requested(&ses));

    /* map version at a sample's time: changes at 100, 200, 200 */
    Arena ta;
    CHECK(arena_init(&ta, (size_t)1 << 20));
    seg_init(&ses.processes, sizeof(SessionProcess), 4);
    SessionProcess *pr = seg_push(&ses.processes, &ta);
    CHECK(pr != NULL);
    if (pr) {
        seg_init(&pr->map_changes, sizeof(SessionMapChange), 2);
        uint64_t times[3] = { 100, 200, 200 };
        for (int i = 0; i < 3; i++) {
            SessionMapChange *mc = seg_push(&pr->map_changes, &ta);
            CHECK(mc != NULL);
            if (mc) mc->time_ns = times[i];
        }
        seg_publish(&pr->map_changes);
        seg_publish(&ses.processes);
        CHECK(session_map_version(&ses, 0, 50) == 0);
        CHECK(session_map_version(&ses, 0, 100) == 1);
        CHECK(session_map_version(&ses, 0, 199) == 1);
        CHECK(session_map_version(&ses, 0, 200) == 3);
        CHECK(session_map_version(&ses, 0, 1000) == 3);
    }
    arena_release(&ta);

    /* hand-over slot and cancel */
    AggSlot slot = { NULL };
    int r1 = 1, r2 = 2;
    CHECK(agg_slot_offer(&slot, &r1) == NULL);
    CHECK(agg_slot_offer(&slot, &r2) == &r1); /* the stale one comes back to the worker */
    CHECK(agg_slot_take(&slot) == &r2 && agg_slot_take(&slot) == NULL);
    uint64_t latest = 5;
    AggCancel c = { &latest, 5 };
    CHECK(!agg_cancelled(&c) && !agg_cancelled(NULL));
    latest = 6;
    CHECK(agg_cancelled(&c));

    /* queries are plain values; module filters are SymModule ids */
    SymModule mods[1] = { 3 };
    SessionQuery q = { 0, SESSION_TIME_OPEN, QUERY_WAITING, QUERY_HIDE_SYSTEM, NULL, NULL, mods, NULL, 0, 0, 1, 0 };
    CHECK(q.end_ns == SESSION_TIME_OPEN && q.thread_count == 0 && q.modules[0] == 3);

    /* function keys compare with memcmp when built from zero */
    AggFuncKey k1, k2;
    memset(&k1, 0, sizeof k1);
    memset(&k2, 0, sizeof k2);
    k1.module = k2.module = 7;
    k1.start = k2.start = 0x40;
    CHECK(memcmp(&k1, &k2, sizeof k1) == 0);

    /* the environment carries the symbols instance and the capture number */
    SessionEnv env = { NULL, 1, 0, NULL, NULL };
    CHECK(env.capture_id == 1);
    CHECK(sizeof(SessionThread) % 8 == 0);
    CHECK(sizeof(((AggHeader *)0)->symbols_generation) == sizeof(uint64_t));
    return failures;
}
