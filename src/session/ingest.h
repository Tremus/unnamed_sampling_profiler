#ifndef SESSION_INGEST_H
#define SESSION_INGEST_H

#include "session/session.h"

/* Ingest (plan 4.7, T2a): turns the event stream into the session store.
 * The public entry points are in session.h (session_init, session_release,
 * session_ingest, session_publish); this header holds the ingest-private
 * state, which session_clear (T2c) must reach, and the helper it calls.
 * Ingest thread only. */

/* Open-addressing map from a nonzero 64-bit key to a uint32_t. Arrays come
 * from the tables arena; growth abandons the old arrays there (at most one
 * extra copy in total, since sizes double). */
typedef struct {
    uint64_t *key;
    uint32_t *val;   /* SESSION_NONE: empty slot */
    uint32_t  cap;   /* power of two */
    uint32_t  n;
} IngestIdMap;

/* Per process, parallel to Session.processes. */
typedef struct {
    uint32_t root;   /* the process's root node */
    uint32_t reserved;
} IngestProcess;

/* Per thread, parallel to Session.threads. */
typedef struct {
    uint32_t state;        /* SessionThreadState now (last transition, data arena) */
    uint32_t cpu;          /* with RUNNING */
    uint32_t last_wakeup;  /* index in Session.wakeups, SESSION_NONE; points into the data arena */
    uint32_t reserved;
} IngestThread;

struct SessionIngest {
    SegArray     procx;      /* IngestProcess */
    SegArray     threadx;    /* IngestThread */
    SegArray     node_next;  /* uint64_t per node: next node in its hash chain */
    IngestIdMap  tid_map;    /* tid -> latest thread index */
    IngestIdMap  pid_map;    /* pid -> latest process index */
    uint32_t    *buckets;    /* node hash heads */
    uint32_t     bucket_cap; /* power of two */
    uint32_t     started;    /* EVENT_CAPTURE_STARTED seen */
    uint32_t     stopped;    /* EVENT_CAPTURE_STOPPED seen */
    uint32_t     reserved;
    uint64_t     last_ns;    /* time of the last event ingested (clamped, never decreasing) */
    uint64_t     stop_ns;
    uint64_t     block_min;  /* min begin time of the unfinished wait block */
    uint64_t     gap_end_ns; /* end of the latest gap (resume, clear): a wait that began
                                before it counts from it, so a gap is never a wait */
};

/* Reset what ingest keeps about the data arena, for session_clear (T2c): every
 * thread's last wake-up, the partial wait block, and every thread's
 * transitions array (seg_init again; the arena is being reset). Each thread's
 * IngestThread.state is kept: clear appends it as the first transition.
 * The caller re-inits the other data tables (wakeups, wait_samples,
 * wait_blocks, cpu_samples, marks, lost). */
void session_ingest_reset_data(Session *s);

#endif
