#ifndef SESSION_AGG_TABLE_H
#define SESSION_AGG_TABLE_H

/* Open-addressing index tables for result builders (aggregate_tree.c,
 * aggregate_time.c, agg_stack.c). Private to src/session. Entries live in the
 * result's arena; growth abandons the old arrays (sizes double, so at most one
 * extra copy in total). */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "session/session.h"


typedef struct {
    uint32_t *idx;   /* SESSION_NONE: empty */
    uint64_t *hash;
    uint32_t  cap;   /* power of two or 0 */
    uint32_t  n;
} Table;

typedef bool (*TableEq)(const void *ctx, uint32_t idx, const void *key);

static inline uint64_t mix64(uint64_t x)
{
    x ^= x >> 33; x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

static inline uint64_t hash_bytes(const void *p, size_t n)
{
    const unsigned char *b = p;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 1099511628211ull;
    return mix64(h);
}

static inline uint32_t table_find(const Table *t, uint64_t h, TableEq eq, const void *ctx, const void *key)
{
    if (!t->cap)
        return SESSION_NONE;
    for (uint32_t pos = (uint32_t)h & (t->cap - 1u); t->idx[pos] != SESSION_NONE;
         pos = (pos + 1u) & (t->cap - 1u))
        if (t->hash[pos] == h && eq(ctx, t->idx[pos], key))
            return t->idx[pos];
    return SESSION_NONE;
}

static inline void table_put(Table *t, uint64_t h, uint32_t v)
{
    uint32_t pos = (uint32_t)h & (t->cap - 1u);
    while (t->idx[pos] != SESSION_NONE)
        pos = (pos + 1u) & (t->cap - 1u);
    t->idx[pos] = v;
    t->hash[pos] = h;
    t->n++;
}

/* The old arrays are abandoned in the arena: sizes double, so at most one
 * extra copy in total. */
static inline bool table_add(Arena *a, Table *t, uint64_t h, uint32_t v)
{
    if ((uint64_t)(t->n + 1u) * 2u > t->cap) {
        uint32_t cap = t->cap ? t->cap * 2u : 1024u;
        uint32_t *idx = arena_push(a, (size_t)cap * sizeof *idx);
        uint64_t *hs = arena_push(a, (size_t)cap * sizeof *hs);
        if (!idx || !hs)
            return false;
        memset(idx, 0xff, (size_t)cap * sizeof *idx);
        memset(hs, 0, (size_t)cap * sizeof *hs);
        Table old = *t;
        t->idx = idx; t->hash = hs; t->cap = cap; t->n = 0;
        for (uint32_t i = 0; i < old.cap; i++)
            if (old.idx[i] != SESSION_NONE)
                table_put(t, old.hash[i], old.idx[i]);
    }
    table_put(t, h, v);
    return true;
}


static inline uint64_t agg_pair_hash(uint32_t a, uint32_t b)
{
    return mix64(((uint64_t)a << 32) | b);
}

static inline bool agg_in_sorted(const uint32_t *v, uint32_t n, uint32_t x)
{
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (v[mid] < x) lo = mid + 1u; else hi = mid;
    }
    return lo < n && v[lo] == x;
}

#endif
