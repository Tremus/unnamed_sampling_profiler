#include "ui/label_cache.h"

#include <stdlib.h>
#include <string.h>

typedef struct LabelSlot {
    AggFuncKey key;
    uint32_t   off;
    uint8_t    used;
} LabelSlot;

static uint64_t lc_mix(uint64_t h, uint64_t v)
{
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h *= 0xff51afd7ed558ccdull;
    return h ^ (h >> 32);
}

static uint64_t khash(const AggFuncKey *k)
{
    uint64_t h = lc_mix(0x1234567ull, k->flags);
    h = lc_mix(h, k->module);
    h = lc_mix(h, k->start);
    h = lc_mix(h, k->inl_line);
    h = lc_mix(h, (uint64_t)(uintptr_t)k->inl_name);
    h = lc_mix(h, (uint64_t)(uintptr_t)k->inl_file);
    return h;
}

void lc_clear(LabelCache *c)
{
    if (c->slots) memset(c->slots, 0, (size_t)c->nslots * sizeof *c->slots);
    c->used = 0;
    c->pool_n = c->pool ? 1 : 0;
    c->epoch++;
}

void lc_free(LabelCache *c)
{
    free(c->slots);
    free(c->pool);
    memset(c, 0, sizeof *c);
}

void lc_frame(LabelCache *c, uint32_t max_keys, size_t max_bytes)
{
    if (c->used > max_keys || c->pool_n > max_bytes) lc_clear(c);
}

const char *lc_text(const LabelCache *c, uint32_t off)
{
    return c->pool && off < c->pool_n ? c->pool + off : "";
}

static LabelSlot *find(LabelSlot *slots, uint32_t n, const AggFuncKey *key)
{
    uint32_t i = (uint32_t)khash(key) & (n - 1);
    for (;; i = (i + 1) & (n - 1))
        if (!slots[i].used || memcmp(&slots[i].key, key, sizeof *key) == 0) return &slots[i];
}

static int grow_table(LabelCache *c)
{
    uint32_t nn = c->nslots ? c->nslots * 2 : 4096;
    LabelSlot *ns = calloc(nn, sizeof *ns);
    if (!ns) return 0;
    for (uint32_t i = 0; i < c->nslots; i++)
        if (c->slots[i].used) *find(ns, nn, &c->slots[i].key) = c->slots[i];
    free(c->slots);
    c->slots = ns;
    c->nslots = nn;
    return 1;
}

uint32_t lc_get(LabelCache *c, const AggFuncKey *key, LabelFormat fmt, void *ctx)
{
    if (!c->pool) {
        c->pool_cap = 64 * 1024;
        c->pool = malloc(c->pool_cap);
        if (!c->pool) { c->pool_cap = 0; return 0; }
        c->pool[0] = 0;
        c->pool_n = 1;
    }
    if ((c->used + 1) * 2 > c->nslots && !grow_table(c)) return 0;
    LabelSlot *sl = find(c->slots, c->nslots, key);
    if (sl->used) return sl->off;
    char buf[LABEL_TEXT_MAX];
    fmt(ctx, key, buf, sizeof buf);
    size_t len = strlen(buf) + 1;
    if (c->pool_n + len > c->pool_cap) {
        size_t nc = c->pool_cap * 2;
        while (nc < c->pool_n + len) nc *= 2;
        char *np = realloc(c->pool, nc);
        if (!np) return 0;
        c->pool = np;
        c->pool_cap = nc;
    }
    sl->key = *key;
    sl->off = (uint32_t)c->pool_n;
    sl->used = 1;
    memcpy(c->pool + c->pool_n, buf, len);
    c->pool_n += len;
    c->used++;
    return sl->off;
}
