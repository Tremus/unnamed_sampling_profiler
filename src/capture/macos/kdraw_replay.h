#ifndef CAPTURE_MACOS_KDRAW_REPLAY_H
#define CAPTURE_MACOS_KDRAW_REPLAY_H

#include <stdint.h>

#include "capture/events.h"

/* Replay of a raw trace written by `kperf_spike -o` (file format in
 * tools/spike/kperf_spike.c) through the decoder, as plan 4.6 events. For
 * tests that need a recorded capture without root (T3e's leaf splice check).
 * No kdebug type appears here, so code outside src/capture/macos/ may use it.
 *
 * Order of what fn receives: EVENT_CAPTURE_STARTED (time = the first
 * kd_buf's, pid and rate from the file's header, CAPTURE_WAIT_STACKS), then
 * every decoded record. No EVENT_CAPTURE_STOPPED: the caller adds one if it
 * wants (info->last_ns is the latest time decoded). */

typedef struct {
    uint32_t pid;
    uint32_t sample_hz;
    uint64_t first_ns, last_ns;
    uint64_t kd_events;
} KdrawInfo;

typedef void (*KdrawFn)(void *user, const RecordHeader *rec);

typedef enum {
    KDRAW_OK = 0,
    KDRAW_ABSENT,   /* cannot be opened */
    KDRAW_FORMAT,   /* not a KDRAWSP1 file of this version */
    KDRAW_MEMORY
} KdrawStatus;

KdrawStatus kdraw_replay(const char *path, KdrawFn fn, void *user, KdrawInfo *info);

#endif
