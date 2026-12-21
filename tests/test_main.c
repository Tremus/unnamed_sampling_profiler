/* Test runner. Tests are plain functions; a failed CHECK makes the run fail. */
#include <stdio.h>
#include <string.h>

#include "base/arena.h"

int test_capture_headers(void); /* test_capture_headers.c, returns failed checks */
int test_symbols_header(void);  /* test_symbols_header.c, returns failed checks */
int test_fake_backend(void);   /* test_fake_backend.c, returns failed checks */
int test_dwarf_line(void);     /* test_dwarf_line.c, returns failed checks */
int test_session_header(void);  /* test_session_header.c, returns failed checks */
int test_modules(void);         /* test_modules.c, returns failed checks */
int test_macho(void);           /* test_macho.c, returns failed checks */
int test_dsym(void);            /* test_dsym.c, returns failed checks */
int test_shared_cache(void);   /* test_shared_cache.c, returns failed checks */
int test_resolver(void);       /* test_resolver.c, returns failed checks */
int test_ingest(void);          /* test_ingest.c, returns failed checks */
int test_growth(void);          /* test_growth.c, returns failed checks */
int test_aggregate_tree(void);  /* test_aggregate_tree.c, returns failed checks */
int test_agg_filters(void);     /* test_agg_filters.c, returns failed checks */
int test_agg_resolver(void);    /* test_agg_resolver.c, returns failed checks */
int test_aggregate_time(void);  /* test_aggregate_time.c, returns failed checks */
int test_agg_live(void);        /* test_agg_live.c, returns failed checks (T2g) */
int test_unwind(void); int test_leaf_splice(void); /* test_unwind.c, test_leaf_splice.c (T3e) */
int test_helper(void);          /* test_helper.c, returns failed checks */
int test_symcheck(void);        /* test_symcheck.c */
int test_prof_report(void);     /* test_prof_report.c, returns failed checks */
int test_prof_dump(void);       /* test_prof_dump.c, returns failed checks */
int test_macos_capture(void);   /* src/capture/macos/macos_test.c, returns failed checks */
int test_macos_decode(void);    /* src/capture/macos/decode_test.c, returns failed checks */
int test_macos_dyld(void); int test_module_events(void); /* decode_dyld_test.c, test_module_events.c (T1h) */

static int g_failures;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); g_failures++; } } while (0)

static void test_sanity(void) {
    CHECK(sizeof(void *) == 8);
    CHECK(1 + 1 == 2);
}

static void test_arena_commit_growth(void) {
    Arena a;
    CHECK(arena_init(&a, (size_t)256 << 20));
    size_t c0 = arena_committed(&a);
    CHECK(c0 > 0 && c0 <= ARENA_COMMIT_STEP);
    uint8_t *p = arena_push(&a, 100);
    CHECK(p != NULL && ((uintptr_t)p & 7) == 0);
    memset(p, 0xAB, 100);
    CHECK(arena_committed(&a) == c0);
    /* Cross the first commit step: committed grows by whole steps. */
    uint8_t *q = arena_push(&a, ARENA_COMMIT_STEP);
    CHECK(q != NULL);
    memset(q, 0xCD, ARENA_COMMIT_STEP);
    CHECK(arena_committed(&a) == 2 * ARENA_COMMIT_STEP);
    CHECK(p[99] == 0xAB && a.blocks == 1);
    arena_release(&a);
}

static void test_arena_chain(void) {
    Arena a;
    CHECK(arena_init(&a, (size_t)1 << 20));
    CHECK(!arena_nearly_full(&a));
    uint64_t *ptrs[64];
    int n = 0;
    /* 64 KB pushes: the nearly-full check fires, then pushes chain over. */
    while (a.blocks < 3 && n < 64) {
        uint64_t *p = arena_push(&a, 64 << 10);
        CHECK(p != NULL);
        if (!p) break;
        p[0] = 0x1000 + (uint64_t)n;
        p[(64 << 10) / 8 - 1] = 0x2000 + (uint64_t)n;
        ptrs[n++] = p;
        if (a.blocks == 1 && arena_nearly_full(&a)) { CHECK(arena_chain(&a)); CHECK(a.blocks == 2); }
    }
    CHECK(a.blocks == 3);
    /* Pointer stability: every earlier push still holds its data. */
    for (int i = 0; i < n; i++) {
        CHECK(ptrs[i][0] == 0x1000 + (uint64_t)i);
        CHECK(ptrs[i][(64 << 10) / 8 - 1] == 0x2000 + (uint64_t)i);
    }
    CHECK(a.used >= (size_t)n * (64 << 10));
    /* Chaining twice in a row does not add a second spare block. */
    size_t b = a.blocks;
    CHECK(arena_chain(&a));
    CHECK(a.blocks == b + 1);
    CHECK(arena_chain(&a) && a.blocks == b + 1);
    /* A push larger than the reserve gets its own block. */
    uint8_t *big = arena_push(&a, (size_t)3 << 20);
    CHECK(big != NULL);
    if (big) { big[0] = 1; big[((size_t)3 << 20) - 1] = 2; }
    CHECK(ptrs[0][0] == 0x1000);
    arena_release(&a);
}

static void test_arena_oversize_keeps_spare(void) {
    Arena a;
    CHECK(arena_init(&a, (size_t)1 << 20));
    CHECK(arena_chain(&a));
    CHECK(a.blocks == 2);
    CHECK(arena_push(&a, (size_t)3 << 20) != NULL);
    CHECK(a.blocks == 3);
    /* Does not fit the rest of the big block; must land in the spare. */
    CHECK(arena_push(&a, 100 << 10) != NULL);
    CHECK(a.blocks == 3);
    arena_release(&a);
}

static void test_arena_reset(void) {
    Arena a;
    CHECK(arena_init(&a, (size_t)64 << 20));
    uint8_t *first = arena_push(&a, 1000);
    CHECK(first != NULL);
    first[0] = 1;
    /* Crosses the first commit step: the first block now has 32 MB committed.
     * Nothing beyond the first bytes is touched. */
    CHECK(arena_push(&a, ARENA_COMMIT_STEP) != NULL);
    CHECK(arena_committed(&a) == 2 * ARENA_COMMIT_STEP);
    CHECK(arena_chain(&a));
    CHECK(a.blocks == 2);
    arena_reset(&a);
    CHECK(a.blocks == 1 && a.used == 0 && !arena_nearly_full(&a));
    CHECK(arena_committed(&a) == 2 * ARENA_COMMIT_STEP);
    uint8_t *again = arena_push(&a, 1000);
    CHECK(again == first);
    CHECK(a.used == 1000);
    arena_release(&a);
}

static void test_arena_reserve_failure(void) {
    Arena a;
    CHECK(!arena_init(&a, SIZE_MAX / 2));
    CHECK(arena_push(&a, 8) == NULL);
    CHECK(!arena_chain(&a));
    CHECK(arena_init(&a, (size_t)1 << 20));
    CHECK(arena_push(&a, SIZE_MAX / 2) == NULL);
    CHECK(arena_push(&a, SIZE_MAX) == NULL);
    CHECK(arena_push(&a, 8) != NULL); /* still usable after a failed push */
    arena_release(&a);
}

int main(void) {
    test_sanity();
    test_arena_commit_growth();
    test_arena_chain();
    test_arena_oversize_keeps_spare();
    test_arena_reset();
    test_arena_reserve_failure();
    g_failures += test_capture_headers();
    g_failures += test_symbols_header();
    g_failures += test_fake_backend();
    g_failures += test_session_header();
    g_failures += test_dwarf_line();
    g_failures += test_modules();
    g_failures += test_macho();
    g_failures += test_dsym();
    g_failures += test_shared_cache();
    g_failures += test_resolver();
    g_failures += test_ingest();
    g_failures += test_growth();
    g_failures += test_helper();
    g_failures += test_prof_dump();
    g_failures += test_prof_report();
    g_failures += test_macos_capture();
    g_failures += test_macos_decode();
    g_failures += test_macos_dyld(); g_failures += test_module_events();
#ifdef PROF_TEST_MAC_IMAGES
    { int test_macos_images(void); g_failures += test_macos_images(); } /* src/capture/macos/mac_images_test.c (T1h) */
    { int test_macos_launch(void); g_failures += test_macos_launch(); } /* src/capture/macos/launch_test.c (T1g; APPLE builds) */
    { int test_macos_proc_info(void); g_failures += test_macos_proc_info(); } /* src/capture/macos/proc_info_test.c (T1f) */
#endif
    g_failures += test_aggregate_tree();
    g_failures += test_agg_filters();
    g_failures += test_agg_resolver();
    g_failures += test_aggregate_time();
    { int test_feed(void); g_failures += test_feed(); } /* test_feed.c (T4a) */
    { int test_fmt_ns(void); g_failures += test_fmt_ns(); } /* test_fmt_ns.c (T4e) */
    { int test_flame_layout(void); g_failures += test_flame_layout(); } /* test_flame_layout.c (T4g) */
    { int test_view_state(void); g_failures += test_view_state(); } /* test_view_state.c (T4a) */
    { int test_t4c(void); g_failures += test_t4c(); } /* test_t4c.c (T4c) */
    { int test_recents(void); g_failures += test_recents(); } /* test_recents.c (T4b) */
    { int test_bundle(void); g_failures += test_bundle(); } /* test_bundle.c (T4n) */
    { int test_waits_rank(void); g_failures += test_waits_rank(); } /* test_waits_rank.c (T4h) */
    { int test_source(void); g_failures += test_source(); } /* test_source.c (T4i) */
    { int test_filter(void); g_failures += test_filter(); } /* test_filter.c (T4j) */
    { int test_sym_paths(void); g_failures += test_sym_paths(); } /* test_sym_paths.c (T4k) */
    { int test_selftest(void); g_failures += test_selftest(); } /* test_selftest.c (T5c) */
    g_failures += test_agg_live(); { int test_bench(void); g_failures += test_bench(); } /* test_bench.c (T2v) */
    g_failures += test_unwind(); g_failures += test_leaf_splice();
#ifdef PROF_TEST_MAC_IMAGES
    g_failures += test_symcheck(); /* tests/test_symcheck.c (T3v; APPLE builds) */
#endif
    if (g_failures) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("all tests passed\n");
    return 0;
}
