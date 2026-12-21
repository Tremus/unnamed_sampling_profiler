#include "ui/waits_rank.h"

#include <stdlib.h>

static int cmp3(uint64_t a, uint64_t b) { return a < b ? -1 : a > b ? 1 : 0; }

static int rank_cmp(const void *pa, const void *pb, bool desc)
{
    const WaitRank *a = pa, *b = pb;
    int c = cmp3(a->key, b->key);
    if (desc) c = -c;
    if (c) return c;
    c = cmp3(b->total_ns, a->total_ns);
    if (c) return c;
    c = cmp3(b->count, a->count);
    if (c) return c;
    return cmp3(a->idx, b->idx);
}

static int cmp_desc(const void *a, const void *b) { return rank_cmp(a, b, true); }
static int cmp_asc(const void *a, const void *b) { return rank_cmp(a, b, false); }

void waits_rank_sort(WaitRank *r, uint32_t n, bool descending)
{
    if (n > 1) qsort(r, n, sizeof *r, descending ? cmp_desc : cmp_asc);
}

uint32_t waits_share_x10(uint64_t part, uint64_t whole)
{
    if (!whole) return 0;
    if (part >= whole) return 1000;
    /* part < whole: part * 1000 / whole without overflowing 64 bits */
    if (part <= UINT64_MAX / 1000) return (uint32_t)(part * 1000 / whole);
    return (uint32_t)((double)part * 1000.0 / (double)whole);
}
