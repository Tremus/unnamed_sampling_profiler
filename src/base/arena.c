#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#include "base/arena.h"

#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#define ARENA_ALIGN      ((size_t)8)
#define ARENA_PAGE       ((size_t)64 << 10) /* covers 4K, 16K and 64K pages */
#define ARENA_HEADER     ((sizeof(ArenaBlock) + ARENA_ALIGN - 1) & ~(ARENA_ALIGN - 1))

/* Lives at the start of its own reservation. */
struct ArenaBlock {
    ArenaBlock *next;
    size_t      reserved;
    size_t      committed;
    size_t      used;      /* includes the header */
};

static void *os_reserve(size_t size)
{
#ifdef _WIN32
    return VirtualAlloc(NULL, size, MEM_RESERVE, PAGE_NOACCESS);
#else
    void *p = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return p == MAP_FAILED ? NULL : p;
#endif
}

static bool os_commit(void *p, size_t size)
{
#ifdef _WIN32
    return VirtualAlloc(p, size, MEM_COMMIT, PAGE_READWRITE) != NULL;
#else
    return mprotect(p, size, PROT_READ | PROT_WRITE) == 0;
#endif
}

static void os_release(void *p, size_t size)
{
#ifdef _WIN32
    (void)size;
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, size);
#endif
}

/* Make sure `end` bytes of the block are committed. */
static bool block_commit(ArenaBlock *b, size_t end)
{
    if (end <= b->committed) return true;
    size_t want = (end + ARENA_COMMIT_STEP - 1) & ~(ARENA_COMMIT_STEP - 1);
    if (want > b->reserved) want = b->reserved;
    if (!os_commit((uint8_t *)b + b->committed, want - b->committed)) return false;
    b->committed = want;
    return true;
}

/* `size` is the minimum usable bytes the block must hold. */
static ArenaBlock *block_new(size_t reserve, size_t size)
{
    if (size > SIZE_MAX - ARENA_HEADER - ARENA_PAGE) return NULL;
    size_t need = ARENA_HEADER + size;
    if (reserve < need) reserve = need;
    if (reserve > SIZE_MAX - ARENA_PAGE) return NULL;
    reserve = (reserve + ARENA_PAGE - 1) & ~(ARENA_PAGE - 1);

    ArenaBlock *b = os_reserve(reserve);
    if (!b) return NULL;
    /* The header page must be committed before it is written. Commit steps
     * are page-aligned because the step and reserve are multiples of 64K. */
    size_t first = ARENA_COMMIT_STEP < reserve ? ARENA_COMMIT_STEP : reserve;
    if (!os_commit(b, first)) {
        os_release(b, reserve);
        return NULL;
    }
    b->next = NULL;
    b->reserved = reserve;
    b->committed = first;
    b->used = ARENA_HEADER;
    return b;
}

bool arena_init(Arena *a, size_t reserve)
{
    memset(a, 0, sizeof *a);
    ArenaBlock *b = block_new(reserve, 0);
    if (!b) return false;
    a->first = a->cur = b;
    a->reserve = reserve;
    a->blocks = 1;
    return true;
}

bool arena_chain(Arena *a)
{
    if (!a->cur) return false;
    if (a->cur->next) return true;
    ArenaBlock *b = block_new(a->reserve, 0);
    if (!b) return false;
    a->cur->next = b;
    a->blocks++;
    return true;
}

void *arena_push(Arena *a, size_t size)
{
    if (!a->cur) return NULL;
    if (size > SIZE_MAX - ARENA_ALIGN) return NULL;
    size = (size + ARENA_ALIGN - 1) & ~(ARENA_ALIGN - 1);

    /* Walk forward: a block already chained but skipped is not revisited, so
     * a later small push never lands behind a large one. */
    for (;;) {
        ArenaBlock *b = a->cur;
        if (size <= b->reserved - b->used) {
            size_t end = b->used + size;
            if (!block_commit(b, end)) return NULL;
            void *p = (uint8_t *)b + b->used;
            b->used = end;
            a->used += size;
            return p;
        }
        /* Use the spare block if it fits; otherwise put a block that does fit
         * between this one and the spare, so the spare stays next in line. */
        if (b->next && size <= b->next->reserved - b->next->used) {
            a->cur = b->next;
            continue;
        }
        ArenaBlock *nb = block_new(a->reserve, size);
        if (!nb) return NULL;
        nb->next = b->next;
        b->next = nb;
        a->blocks++;
        a->cur = nb;
    }
}

bool arena_nearly_full(const Arena *a)
{
    const ArenaBlock *b = a->cur;
    return b && b->used > b->reserved / 4 * 3;
}

size_t arena_committed(const Arena *a)
{
    size_t n = 0;
    for (const ArenaBlock *b = a->first; b; b = b->next) n += b->committed;
    return n;
}

void arena_reset(Arena *a)
{
    if (!a->first) return;
    ArenaBlock *b = a->first->next;
    while (b) {
        ArenaBlock *next = b->next;
        os_release(b, b->reserved);
        b = next;
    }
    a->first->next = NULL;
    a->first->used = ARENA_HEADER;
    a->cur = a->first;
    a->used = 0;
    a->blocks = 1;
}

void arena_release(Arena *a)
{
    ArenaBlock *b = a->first;
    while (b) {
        ArenaBlock *next = b->next;
        os_release(b, b->reserved);
        b = next;
    }
    memset(a, 0, sizeof *a);
}
