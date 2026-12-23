/* Test runner. Tests are plain functions; a failed CHECK makes the run fail. */
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "base/arena.h"

/* Each test returns its number of failed checks. The registration table is at the end of this file. */

/* Portable. */
int test_capture_headers(void); /* test_capture_headers.c */
int test_symbols_header(void);  /* test_symbols_header.c */
int test_module_key(void);      /* test_module_key.c */
int test_os_headers(void);      /* test_os_headers.c */
int test_fake_backend(void);    /* test_fake_backend.c */
int test_dwarf_line(void);      /* test_dwarf_line.c */
int test_session_header(void);  /* test_session_header.c */
int test_modules(void);         /* test_modules.c */
int test_ingest(void);          /* test_ingest.c */
int test_growth(void);          /* test_growth.c */
int test_aggregate_tree(void);  /* test_aggregate_tree.c */
int test_agg_filters(void);     /* test_agg_filters.c */
int test_agg_resolver(void);    /* test_agg_resolver.c */
int test_aggregate_time(void);  /* test_aggregate_time.c */
int test_agg_live(void);        /* test_agg_live.c */
int test_bench(void);           /* test_bench.c */
int test_leaf_splice(void);     /* test_leaf_splice.c */
int test_feed(void);            /* test_feed.c */
int test_rate_label(void);      /* test_rate_label.c */
int test_fmt_ns(void);          /* test_fmt_ns.c */
int test_flame_layout(void);    /* test_flame_layout.c */
int test_view_state(void);      /* test_view_state.c */
int test_t4c(void);             /* test_t4c.c */
int test_launch_args(void);     /* test_launch_args.c */
int test_recents(void);         /* test_recents.c */
int test_waits_rank(void);      /* test_waits_rank.c */
int test_source(void);          /* test_source.c */
int test_filter(void);          /* test_filter.c */
int test_sym_paths(void);       /* test_sym_paths.c */
int test_selftest(void);        /* test_selftest.c */
int test_transport(void);       /* test_transport.c */
int test_etw_decode(void);      /* tests/capture/windows/test_decode.c */

int test_helper(void);          /* test_helper.c */
int test_prof_dump(void);       /* test_prof_dump.c */
#ifndef _WIN32
int test_prof_report(void);     /* test_prof_report.c (replays a kdebug capture: macOS and POSIX only) */
#endif

int test_os(void);              /* test_os.c */
int test_pe(void);              /* test_pe.c */
int test_pdb(void);             /* test_pdb.c */
#ifdef _WIN32
int test_sym_fixture(void);    /* test_sym_fixture.c */
int test_fmt_pe(void);          /* test_fmt_pe.c */
int test_windows_proc(void);    /* tests/capture/windows/test_win_proc.c */
int test_etw_session(void);     /* tests/capture/windows/test_etw_session.c */
int test_windows_backend(void); /* tests/capture/windows/test_windows_backend.c */
#endif

#ifdef __APPLE__
int test_bundle(void);          /* test_bundle.c (bundles are macOS only) */
int test_macho(void);          /* test_macho.c */
int test_dsym(void);            /* test_dsym.c */
int test_shared_cache(void);    /* test_shared_cache.c */
int test_resolver(void);        /* test_resolver.c */
int test_unwind(void);          /* test_unwind.c */
int test_symcheck(void);        /* test_symcheck.c */
int test_macos_capture(void);   /* tests/capture/macos/test_macos_backend.c */
int test_macos_decode(void);    /* tests/capture/macos/test_decode.c */
int test_macos_dyld(void);      /* tests/capture/macos/test_decode_dyld.c */
int test_module_events(void);   /* test_module_events.c */
int test_macos_images(void);    /* tests/capture/macos/test_mac_images.c */
int test_macos_launch(void);    /* tests/capture/macos/test_launch.c */
int test_macos_proc_info(void); /* tests/capture/macos/test_proc_info.c */
#endif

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

typedef struct TestEntry {
    const char *name;
    int (*fn)(void);
} TestEntry;

#define T(fn) { #fn, fn }

/* The registration table: portable entries first, then one block per OS. */
static const TestEntry g_tests[] = {
    T(test_capture_headers),
    T(test_symbols_header),
    T(test_module_key),
    T(test_os_headers),
    T(test_os),
    T(test_transport),
    T(test_helper),
    T(test_pe),
    T(test_pdb),
    T(test_fake_backend),
    T(test_session_header),
    T(test_dwarf_line),
    T(test_modules),
    T(test_ingest),
    T(test_growth),
    T(test_aggregate_tree),
    T(test_agg_filters),
    T(test_agg_resolver),
    T(test_aggregate_time),
    T(test_fmt_ns),
    T(test_rate_label),
    T(test_flame_layout),
    T(test_view_state),
    T(test_t4c),
    T(test_recents),
    T(test_launch_args),
    T(test_waits_rank),
    T(test_source),
    T(test_filter),
    T(test_sym_paths),
    T(test_selftest),
    T(test_etw_decode),
    T(test_agg_live),
    T(test_bench),
    T(test_leaf_splice),
    T(test_feed),
    T(test_prof_dump),
#ifndef _WIN32
    T(test_prof_report),
#endif
#ifdef _WIN32
    T(test_sym_fixture),
    T(test_fmt_pe),
    T(test_windows_proc),
    T(test_etw_session),
    T(test_windows_backend),
#endif
#ifdef __APPLE__
    T(test_bundle),
    T(test_macho),
    T(test_dsym),
    T(test_shared_cache),
    T(test_resolver),
    T(test_unwind),
    T(test_macos_capture),
    T(test_macos_decode),
    T(test_macos_dyld),
    T(test_module_events),
    T(test_macos_images),
    T(test_macos_launch),
    T(test_macos_proc_info),
    T(test_symcheck),
#endif
};

/* prof_tests [name...]: only the named tests of the table (the arena checks
 * always run); no names: all of them. */
static bool wanted(const char *name, int argc, char **argv)
{
    if (argc < 2) return true;
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], name)) return true;
    return false;
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        size_t k = 0;
        while (k < sizeof g_tests / sizeof g_tests[0] && strcmp(g_tests[k].name, argv[i])) k++;
        if (k == sizeof g_tests / sizeof g_tests[0]) {
            fprintf(stderr, "prof_tests: no test named %s\n", argv[i]);
            return 2;
        }
    }

    /* the fake's goldens assume no clamp (PROFILER_FAKE_TOP_RATE is for looking at the GUI) */
#ifdef _WIN32
    _putenv_s("PROFILER_FAKE_TOP_RATE", "");
#else
    unsetenv("PROFILER_FAKE_TOP_RATE");
#endif
    test_sanity();
    test_arena_commit_growth();
    test_arena_chain();
    test_arena_oversize_keeps_spare();
    test_arena_reset();
    test_arena_reserve_failure();
    for (size_t i = 0; i < sizeof g_tests / sizeof g_tests[0]; i++)
        if (wanted(g_tests[i].name, argc, argv)) g_failures += g_tests[i].fn();
    if (g_failures) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("all tests passed\n");
    return 0;
}
