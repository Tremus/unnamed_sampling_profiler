#include <stdio.h>

#include "ui/waits_rank.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "test_waits_rank: %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int test_waits_rank(void)
{
    fails = 0;
    WaitRank r[5] = {
        { 10, 10, 1, 0 }, { 50, 50, 2, 1 }, { 50, 50, 2, 2 }, { 50, 90, 1, 3 }, { 7, 7, 9, 4 },
    };
    waits_rank_sort(r, 5, true);
    /* key desc; equal keys: bigger total first, then idx */
    CHECK(r[0].idx == 3 && r[1].idx == 1 && r[2].idx == 2 && r[3].idx == 0 && r[4].idx == 4);
    waits_rank_sort(r, 5, false);
    CHECK(r[0].idx == 4 && r[1].idx == 0 && r[2].idx == 3 && r[3].idx == 1 && r[4].idx == 2);
    waits_rank_sort(r, 0, true);
    waits_rank_sort(r, 1, true);

    CHECK(waits_share_x10(0, 0) == 0);
    CHECK(waits_share_x10(5, 0) == 0);
    CHECK(waits_share_x10(1, 3) == 333);
    CHECK(waits_share_x10(1, 2) == 500);
    CHECK(waits_share_x10(7, 7) == 1000);
    CHECK(waits_share_x10(9, 7) == 1000);
    CHECK(waits_share_x10(UINT64_MAX / 2, UINT64_MAX) >= 499 && waits_share_x10(UINT64_MAX / 2, UINT64_MAX) <= 500);
    CHECK(waits_share_x10(UINT64_MAX - 1, UINT64_MAX) >= 999);
    return fails;
}
