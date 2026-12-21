#ifndef CAPTURE_MACOS_DECODE_DYLD_H
#define CAPTURE_MACOS_DECODE_DYLD_H

#include <stdbool.h>
#include <stdint.h>

#include "base/arena.h"
#include "capture/events.h"
#include "capture/macos/kd_types.h"

/* dyld's image events to EVENT_MODULE_LOADED / _UNLOADED (T1h, plan 4.6
 * "Module load order", 5.2 "Modules"). Part of the decoder: no syscalls.
 * decode.c owns the record order; this file owns what the module records
 * say. Layouts from docs/research/kdebug-interrupts-dyld.md (R2), which reads
 * them from dyld/dyld/Tracing.cpp (kdebug_trace_dyld_region,
 * kdebug_trace_dyld_cache) and bsd/kern/kdebug.c
 * (kernel_debug_string_internal); seen as described in the T1c recordings.
 *
 * One image is, all on one thread:
 *   TRACE_STRING_GLOBAL START (+END if <= 16 bytes): arg1 the dyld debugid,
 *     arg2 string id, arg3-4 the first 16 bytes; then records of 32 bytes
 *     (arg1-4), END on the last. arg3 == 0 on a START|END is the string's
 *     invalidation (an empty string is never traced).
 *   code A: arg1, arg2 the UUID bytes (memcpy order), arg3 load address,
 *     arg4 fsid.
 *   code B: arg1 inode, arg2 the string id ((uint64_t)-1 or 0: no path),
 *     arg3 cputype << 32 | cpusubtype (sign-extended: use the low 32 bits
 *     only; not used here).
 * Every field is untrusted: any process can log these records. They are
 * attributed to the process of the thread that logged them (kd_buf arg5,
 * set by the kernel), never to a pid in the record, and nothing here opens
 * or looks up a path. */

/* bsd/sys/kdebug.h DBG_DYLD_UUID_* codes, debugid = 0x1F050000 | code << 2 */
#define KD_EV_DYLD_MAP_A      KDBG_EVENTID(DBG_DYLD, DBG_DYLD_UUID, 0)  /* 0x1F050000 */
#define KD_EV_DYLD_MAP_B      KDBG_EVENTID(DBG_DYLD, DBG_DYLD_UUID, 1)  /* 0x1F050004 */
#define KD_EV_DYLD_UNMAP_A    KDBG_EVENTID(DBG_DYLD, DBG_DYLD_UUID, 5)  /* 0x1F050014 */
#define KD_EV_DYLD_UNMAP_B    KDBG_EVENTID(DBG_DYLD, DBG_DYLD_UUID, 6)  /* 0x1F050018 */
#define KD_EV_DYLD_CACHE_A    KDBG_EVENTID(DBG_DYLD, DBG_DYLD_UUID, 10) /* 0x1F050028 */
#define KD_EV_DYLD_CACHE_B    KDBG_EVENTID(DBG_DYLD, DBG_DYLD_UUID, 11) /* 0x1F05002C */
/* bsd/sys/kdebug.h TRACE_STRING_GLOBAL (kdebug_trace_string) */
#define KD_EV_STRING_GLOBAL   KDBG_EVENTID(DBG_TRACE, DBG_TRACE_STRING, 0) /* 0x07010000 */
#define KD_DYLD_STRING_MAX    1040u /* kdebug_trace_string's limit */

/* True for the records dyld_event wants (decode.c routes them). */
static inline bool dyld_wants(uint32_t debugid)
{
    uint32_t id = debugid & KDBG_EVENTID_MASK;
    return (id >> 16) == ((DBG_DYLD << 8) | DBG_DYLD_UUID) || id == KD_EV_STRING_GLOBAL;
}

/* How module records reach the stream (decode.c's ring). */
typedef struct {
    /* the record goes into the stream now, behind anything held */
    void (*put)(void *ctx, const RecordHeader *rec);
    /* reserve a place here, at time_ns, holding back every later record until
     * it is filled or DECODE_HOLD_NS of trace time pass; 0 = none */
    uint64_t (*hold)(void *ctx, uint64_t time_ns, uint32_t bytes);
    /* fill a held place (rec NULL: give it up). False when it expired. */
    bool (*fill)(void *ctx, uint64_t hold, const RecordHeader *rec);
    void *ctx;
} DyldOut;

typedef struct {
    /* The helper's own shared cache (plan 5.2 "Modules"): its length is used
     * for a process whose SHARED_CACHE record has the same UUID. size 0 =
     * unknown, then a MAP is taken as a cache image when it has no fsid and
     * no inode and lies at or above the cache base. */
    uint8_t  cache_uuid[16];
    uint64_t cache_size;
} DyldConfig;

typedef struct {
    uint64_t loads, unloads;    /* EVENT_MODULE_LOADED / _UNLOADED sent, regions included */
    uint64_t cache_regions;     /* MODULE_SHARED_CACHE sent */
    uint64_t cache_images;      /* MAPs inside the cache range dropped */
    uint64_t unmaps_dropped;    /* UNMAPs of a base not sent as loaded */
    uint64_t holds, holds_expired; /* exec holds started, and those that timed out */
    uint64_t dyld_backdated;    /* on-disk dyld loads sent at the exec time */
    uint64_t broken;            /* B without its A, or a string cut by a lost record */
} DyldStats;

typedef struct DyldState DyldState;

/* Tables in `arena` (the decoder's). NULL when out of space. */
DyldState *dyld_create(Arena *arena, const DyldConfig *cfg);

/* A record dyld_wants() accepted, logged by a thread of process `pid`
 * (0 = unknown) that `traced` says is forwarded. time_ns is the record's. */
void dyld_event(DyldState *s, const KdBuf *ev, uint32_t pid, bool traced, uint64_t time_ns, const DyldOut *out);

/* A traced process exec'd at time_ns: its modules end (the GUI ends them at
 * the exec event, plan 4.6), and the stream is held here until its first
 * UNMAP_A or MAP_A pair, so that the on-disk dyld's load can be sent at the
 * exec time (plan 5.4.5). Call it after the exec's own lifecycle records. */
void dyld_exec(DyldState *s, uint32_t pid, uint64_t time_ns, const DyldOut *out);

/* A traced process forked: the child's inherited images (every module the
 * parent has loaded, in its order, the cache region at its place) are sent
 * as EVENT_MODULE_LOADED at time_ns. Call it right after
 * EVENT_PROCESS_CREATED. */
void dyld_fork(DyldState *s, uint32_t parent, uint32_t child, uint64_t time_ns, const DyldOut *out);

/* A module record the backend inserted (the at-attach list): remembered so
 * that unloads, forks and the once-per-process cache region agree with it. */
void dyld_note(DyldState *s, const EventModule *ev);

/* A lost-events record: open strings and unpaired A records are dropped. */
void dyld_lost(DyldState *s);

/* The held place of an exec expired (decode.c calls it from the ring). */
void dyld_hold_expired(DyldState *s, uint64_t hold);

void dyld_stats(const DyldState *s, DyldStats *out);

#endif
