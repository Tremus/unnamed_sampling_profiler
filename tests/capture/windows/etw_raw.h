#ifndef CAPTURE_WINDOWS_ETW_RAW_H
#define CAPTURE_WINDOWS_ETW_RAW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "capture/windows/etw_types.h"

/* The replay format: the "ETWRAWS1" files tools/spike/etw_spike.c -o writes
 * read as they are, so the ETW recordings (build/etw_*.raw) replay through
 * the decoder in tests. Every record the consumer received, unfiltered, in
 * delivery order. Plain C, no system headers (etw_raw.c).
 *
 * File (all integers little-endian):
 *   offset size field
 *        0    8 magic         "ETWRAWS1"
 *        8    4 version       1
 *       12    4 header_size   64; frames start here
 *       16    8 qpc_freq      event TimeStamps are raw QPC ticks
 *       24    4 target_pid    launched program's pid, 0 when none
 *       28    4 requested_hz
 *       32    4 interval_old  profile interval before the run, 100 ns units
 *       36    4 interval_set  read back after setting it
 *       40    4 enable_flags  ETW_FLAG_*
 *       44    4 options       ETW_RAW_OPT_*
 *       48    8 start_qpc     QPC just before StartTrace
 *       56    4 cpu_count
 *       60    4 reserved      0
 * A file whose target_pid and interval_set are 0 after a launch was cut short.
 *
 * Frame (every part 8-aligned; frame_size a multiple of 8, at least 96):
 *        0    4 frame_size    the whole frame, this field included
 *        4    2 ext_count     extended data items after the fixed part
 *        6    2 user_len      EVENT_RECORD.UserDataLength
 *        8   80 EVENT_HEADER  evntcons.h layout (ETW_RAW_EH_* below)
 *       88    4 ETW_BUFFER_CONTEXT  ProcessorNumber u8 @0 or ProcessorIndex
 *                                   u16 @0, LoggerId u16 @2
 *       92    4 reserved      0
 *       96    . ext_count items: u16 ExtType, u16 DataSize, u32 0, DataSize
 *               bytes, padded to 8 (none in any W1 recording: no stack caching)
 *        .    . user data, user_len bytes, padded to 8 */

#define ETW_RAW_MAGIC        "ETWRAWS1"
#define ETW_RAW_VERSION      1u
#define ETW_RAW_HEADER_SIZE  64u
#define ETW_RAW_FRAME_FIXED  96u
#define ETW_RAW_OPT_CSWITCH_STACKS 0x1u /* stack walks on CSwitch were on */
#define ETW_RAW_OPT_ONE_BUFFER     0x2u /* EVENT_TRACE_NO_PER_PROCESSOR_BUFFERING */

/* EVENT_HEADER (evntcons.h) field offsets inside the 80 bytes. */
#define ETW_RAW_EH_SIZE      0   /* u16 */
#define ETW_RAW_EH_FLAGS     4   /* u16 */
#define ETW_RAW_EH_TID       8   /* u32 */
#define ETW_RAW_EH_PID       12  /* u32 */
#define ETW_RAW_EH_TIMESTAMP 16  /* i64 */
#define ETW_RAW_EH_PROVIDER  24  /* GUID, 16 bytes */
#define ETW_RAW_EH_VERSION   42  /* EventDescriptor.Version, u8 */
#define ETW_RAW_EH_OPCODE    45  /* EventDescriptor.Opcode, u8 */
#define ETW_RAW_EH_BYTES     80

typedef struct EtwRawHeader {
    uint64_t qpc_freq;
    uint64_t start_qpc;
    uint32_t target_pid;
    uint32_t requested_hz;
    uint32_t interval_old;
    uint32_t interval_set;
    uint32_t enable_flags;
    uint32_t options;      /* ETW_RAW_OPT_* */
    uint32_t cpu_count;
    uint32_t reserved;
} EtwRawHeader;

/* Parses the file header from the first len bytes. False when it is not an
 * ETWRAWS1 version 1 header, header_size is not 64 or qpc_freq is 0. */
bool   etw_raw_header_read(const uint8_t *buf, size_t len, EtwRawHeader *out);
/* Writes the 64-byte header. */
void   etw_raw_header_write(uint8_t out[ETW_RAW_HEADER_SIZE], const EtwRawHeader *h);

/* Reads the frame at buf (len bytes left in the file) into *rec, whose user
 * points into buf; provider from the GUID (ETW_PROV_OTHER when unknown),
 * extended items skipped. Returns the frame's size, or 0 when the frame is
 * short, broken (size under 96, not a multiple of 8, past len, its parts
 * larger than the frame) or len is 0: the end of the replay. */
size_t etw_raw_frame_read(const uint8_t *buf, size_t len, EtwRecord *rec);

/* Size of the frame etw_raw_frame_write makes for rec (no extended items). */
size_t etw_raw_frame_size(const EtwRecord *rec);
/* Writes rec as a frame: the GUID of rec->provider (all zero for
 * ETW_PROV_OTHER), CLASSIC_HEADER | 64_BIT_HEADER | PROCESSOR_INDEX added to
 * its header flags, the CPU as ProcessorIndex. Returns the size written, 0
 * when cap is too small or user_len is above 65535. For tests that build
 * records by hand and for a recording of the live stream. */
size_t etw_raw_frame_write(uint8_t *out, size_t cap, const EtwRecord *rec);

#endif
