#ifndef UI_LABEL_CACHE_H
#define UI_LABEL_CACHE_H

#include <stddef.h>
#include <stdint.h>

#include "session/session.h"

/* Display text per distinct function key, formatted once (the flame view's
 * names). Offsets stay valid until the cache is cleared; the table grows, so a
 * frame never finds it full. lc_frame is the only place the cache clears, and
 * its limits must exceed what one frame can add, so that a frame never makes
 * the next one start over. */
typedef void (*LabelFormat)(void *ctx, const AggFuncKey *key, char *buf, size_t cap);

typedef struct LabelCache {
    struct LabelSlot *slots;
    uint32_t nslots, used;
    char    *pool;
    size_t   pool_n, pool_cap;
    uint32_t epoch;      /* +1 on every clear: offsets from before are void */
} LabelCache;

#define LABEL_TEXT_MAX 200

/* Clears when used keys or pool bytes pass the limits. */
void lc_frame(LabelCache *c, uint32_t max_keys, size_t max_bytes);
void lc_clear(LabelCache *c);
void lc_free(LabelCache *c);
/* Offset of the key's text, formatting it on first use; 0 (the empty string)
 * when memory runs out. */
uint32_t lc_get(LabelCache *c, const AggFuncKey *key, LabelFormat fmt, void *ctx);
/* The text of an offset; "" for 0 or a cache with no pool. */
const char *lc_text(const LabelCache *c, uint32_t off);

#endif
