#ifndef BASE_ARENA_H
#define BASE_ARENA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A reserve/commit arena. One block is a single address-space reservation,
 * committed in steps as it fills. When a block cannot hold a push, a further
 * block is reserved and chained, so nothing ever moves and every pointer
 * returned stays valid until arena_reset or arena_release.
 *
 * Memory from one push is contiguous. Memory across pushes is contiguous only
 * inside one block, so do not index a chained arena as one flat array.
 *
 * Single-threaded: arena_push, arena_nearly_full and arena_chain must run on
 * the thread that pushes. Other threads may only read memory that pushes have
 * already returned. */

#define ARENA_COMMIT_STEP ((size_t)16 << 20)

typedef struct ArenaBlock ArenaBlock;

typedef struct {
    ArenaBlock *first;
    ArenaBlock *cur;       /* block that pushes go to */
    size_t      reserve;   /* size asked for each block */
    size_t      used;      /* bytes pushed across all blocks, padding included */
    size_t      blocks;    /* number of blocks in the chain */
} Arena;

/* Reserve the first block. False when the address space cannot be reserved. */
bool arena_init(Arena *a, size_t reserve);

/* 8-byte aligned, uninitialised after a reset (zero before). Chains a new
 * block when the current one is full. NULL only when address space cannot be
 * reserved or committed; the caller ends the capture. */
void *arena_push(Arena *a, size_t size);

/* True when the current block is past 75% of its reserve. The caller runs this
 * now and then (off the hot path) and calls arena_chain when it fires, so the
 * hot path never has to reserve. */
bool arena_nearly_full(const Arena *a);

/* Reserve and chain a spare block now, so a later push that does not fit the
 * current block finds it ready. Pushes stay in the current block until it is
 * full, and arena_nearly_full stays true after this. Does nothing if the
 * current block already has a successor. False on failure. */
bool arena_chain(Arena *a);

/* Bytes committed across all blocks (headers included). */
size_t arena_committed(const Arena *a);

/* Forget all data and keep the first block (its committed pages stay).
 * Chained blocks are released. Memory is not zeroed. All earlier pointers become invalid. */
void arena_reset(Arena *a);

/* Release every block. The arena is unusable until arena_init again. */
void arena_release(Arena *a);

#endif
