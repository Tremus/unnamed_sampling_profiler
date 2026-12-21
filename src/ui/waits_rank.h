#ifndef UI_WAITS_RANK_H
#define UI_WAITS_RANK_H

#include <stdbool.h>
#include <stdint.h>

/* Pure ordering and percentage helpers of the Waits view (no CUI, no session
 * types, so tests can use them). */

/* One wait stack or one waker to be ranked. key is the value of the chosen sort
 * column; ties go to the larger total, then the larger count, then the smaller
 * idx (creation order), so the order never depends on the sort algorithm. */
typedef struct WaitRank {
    uint64_t key;
    uint64_t total_ns;
    uint32_t count;
    uint32_t idx;
} WaitRank;

void waits_rank_sort(WaitRank *r, uint32_t n, bool descending);

/* Share of part in whole in tenths of a percent, 0 for an empty whole, at most
 * 1000 (a part larger than the whole, which a stale result can show, reads 100%). */
uint32_t waits_share_x10(uint64_t part, uint64_t whole);

#endif
