#ifndef CAPTURE_WINDOWS_ETW_TYPES_H
#define CAPTURE_WINDOWS_ETW_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ETW kernel event ids and payload layouts used by the Windows backend
 * Every value is the one tools/spike/etw_spike.c and
 * etw_report.c were seen to work with on Windows 11 (build 26300),
 * or comes from the documented MOF classes on learn.microsoft.com (named at
 * each layout). Kernel layouts change with the event version: the decoder
 * checks the version and the payload length of every record it reads and
 * counts the ones it cannot (EtwDecodeStats.bad_layout); the selfcheck fails
 * when any are seen. Nothing outside src/capture/windows/ may include this
 * file. Plain C, no system headers, so the decoder and the raw replay format
 * build and run in tests without windows.h. */

/* ------------------------------------------------------------- the record */

/* One event as the decoder sees it: the parts of EVENT_RECORD (evntcons.h)
 * it reads. The live layer (etw_sys_win32.c) fills it from the EVENT_RECORD
 * ProcessTrace hands over; the replay reader (tests/capture/windows/etw_raw.h) from a file frame.
 * user points into the caller's memory and is valid during the call only. */
typedef struct EtwRecord {
    uint64_t       ts;           /* EVENT_HEADER.TimeStamp: raw QPC ticks
                                    (PROCESS_TRACE_MODE_RAW_TIMESTAMP, ClientContext 1) */
    uint32_t       pid;          /* EVENT_HEADER.ProcessId; 0xFFFFFFFF when none */
    uint32_t       tid;          /* EVENT_HEADER.ThreadId; 0xFFFFFFFF on every
                                    ReadyThread, so never trusted for it */
    uint16_t       provider;     /* EtwProvider, from EVENT_HEADER.ProviderId */
    uint8_t        opcode;       /* EVENT_HEADER.EventDescriptor.Opcode */
    uint8_t        version;      /* EVENT_HEADER.EventDescriptor.Version */
    uint16_t       header_flags; /* EVENT_HEADER.Flags (ETW_HDR_FLAG_*) */
    uint16_t       cpu;          /* ETW_BUFFER_CONTEXT.ProcessorIndex with
                                    ETW_HDR_FLAG_PROCESSOR_INDEX, else ProcessorNumber */
    uint32_t       user_len;     /* EVENT_RECORD.UserDataLength */
    uint32_t       reserved;
    const uint8_t *user;         /* the payload, user_len bytes, unaligned */
} EtwRecord;

#define ETW_ID_NONE 0xFFFFFFFFu  /* pid or tid field of a header that has none */

/* evntcons.h EVENT_HEADER_FLAG_* the backend reads. Kernel events arrive with
 * CLASSIC_HEADER | 64_BIT_HEADER | PROCESSOR_INDEX (0x340), most also with
 * NO_CPUTIME (0x350) (scan of build/etw_1k.raw). */
#define ETW_HDR_FLAG_EXTENDED_INFO   0x0001u
#define ETW_HDR_FLAG_NO_CPUTIME      0x0010u
#define ETW_HDR_FLAG_64_BIT_HEADER   0x0040u
#define ETW_HDR_FLAG_CLASSIC_HEADER  0x0100u
#define ETW_HDR_FLAG_PROCESSOR_INDEX 0x0200u

/* ---------------------------------------------------------- providers */

/* The classic kernel providers, by their MOF class GUIDs. Values are this
 * backend's own (the raw file keeps the GUID). */
typedef enum {
    ETW_PROV_OTHER      = 0,
    ETW_PROV_PROCESS    = 1, /* 3d6fa8d0-fe05-11d0-9dda-00c04fd7ba7c, "Process" */
    ETW_PROV_THREAD     = 2, /* 3d6fa8d1-fe05-11d0-9dda-00c04fd7ba7c, "Thread" */
    ETW_PROV_IMAGE      = 3, /* 2cb15d1d-5fc1-11d2-abe1-00a0c911f518, "Image" */
    ETW_PROV_PERFINFO   = 4, /* ce1dbfb4-137e-4da6-87b0-3f59aa102cbc, "PerfInfo" */
    ETW_PROV_STACKWALK  = 5, /* def2fe46-7bd6-4b80-bd94-f57fe20d0ce3, "StackWalk" */
    ETW_PROV_EVENTTRACE = 6, /* 68fdd900-4a3e-11d1-84f4-0000f80464e3, "EventTrace" */
    ETW_PROV_RT_LOST    = 7, /* 6a399ae0-4bc6-4de9-870b-3657f8947e7e, "RT_LostEvent" */
    ETW_PROV_COUNT      = 8
} EtwProvider;

/* The GUID of a provider in its in-memory byte order (GUID struct, Data1..3
 * little-endian), 16 bytes; NULL for ETW_PROV_OTHER or out of range. */
static inline const uint8_t *etw_provider_guid(uint32_t prov)
{
    static const uint8_t g[ETW_PROV_COUNT][16] = {
        { 0 },
        { 0xd0, 0xa8, 0x6f, 0x3d, 0x05, 0xfe, 0xd0, 0x11, 0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c },
        { 0xd1, 0xa8, 0x6f, 0x3d, 0x05, 0xfe, 0xd0, 0x11, 0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c },
        { 0x1d, 0x5d, 0xb1, 0x2c, 0xc1, 0x5f, 0xd2, 0x11, 0xab, 0xe1, 0x00, 0xa0, 0xc9, 0x11, 0xf5, 0x18 },
        { 0xb4, 0xbf, 0x1d, 0xce, 0x7e, 0x13, 0xa6, 0x4d, 0x87, 0xb0, 0x3f, 0x59, 0xaa, 0x10, 0x2c, 0xbc },
        { 0x46, 0xfe, 0xf2, 0xde, 0xd6, 0x7b, 0x80, 0x4b, 0xbd, 0x94, 0xf5, 0x7f, 0xe2, 0x0d, 0x0c, 0xe3 },
        { 0x00, 0xd9, 0xfd, 0x68, 0x3e, 0x4a, 0xd1, 0x11, 0x84, 0xf4, 0x00, 0x00, 0xf8, 0x04, 0x64, 0xe3 },
        { 0xe0, 0x9a, 0x39, 0x6a, 0xc6, 0x4b, 0xe9, 0x4d, 0x87, 0x0b, 0x36, 0x57, 0xf8, 0x94, 0x7e, 0x7e },
    };
    return prov > 0 && prov < ETW_PROV_COUNT ? g[prov] : NULL;
}

/* ETW_PROV_* of a 16-byte GUID as above; ETW_PROV_OTHER when unknown. */
static inline uint16_t etw_provider_of(const uint8_t guid[16])
{
    for (uint32_t p = 1; p < ETW_PROV_COUNT; p++)
        if (memcmp(etw_provider_guid(p), guid, 16) == 0) return (uint16_t)p;
    return ETW_PROV_OTHER;
}

/* ------------------------------------------------------------ opcodes */

/* Process, Thread and Image share the type-group opcodes. DCStart is the
 * rundown at session start (one block per process: Process, its Threads,
 * its Images; scanned: 125 ms on a 248-process desktop, interleaved with
 * live events, ended by EventTrace RDComplete); DCEnd the rundown at stop. */
#define ETW_OP_START          1
#define ETW_OP_END            2
#define ETW_OP_DC_START       3
#define ETW_OP_DC_END         4
#define ETW_OP_PROCESS_DEFUNCT 39
#define ETW_OP_IMAGE_UNLOAD   2   /* Image/UnLoad */
#define ETW_OP_IMAGE_LOAD     10  /* Image/Load */
#define ETW_OP_THREAD_CSWITCH 36
#define ETW_OP_THREAD_READY   50  /* Thread/ReadyThread */
#define ETW_OP_THREAD_SETNAME 72
#define ETW_OP_SAMPLED_PROFILE 46 /* PerfInfo */
#define ETW_OP_STACKWALK      32  /* StackWalk/Stack */
#define ETW_OP_RD_COMPLETE    8   /* EventTrace/RDComplete: start rundown done */
#define ETW_OP_RT_LOST_EVENT  32  /* RT_LostEvent/Event, /Buffer 33, /Metadata 34 */
#define ETW_OP_RT_LOST_BUFFER 33
#define ETW_OP_RT_LOST_META   34

/* --------------------------------------------------- payload layouts
 *
 * Offsets into EtwRecord.user, x64 (pointers 8 bytes). VER is the event
 * version seen in the spike; MIN the shortest payload the decoder accepts, which
 * covers every field it always reads. A field past MIN (an _MIN_* of its own,
 * a string) is optional: read it only after checking the length for it. */

/* PerfInfo_SampledProfile (MOF "PerfInfo_SampledProfile"), v2, 16 bytes. */
#define ETW_SP_VER            2
#define ETW_SP_IP             0   /* u64 InstructionPointer */
#define ETW_SP_TID            8   /* u32 ThreadId */
#define ETW_SP_COUNT          12  /* u16 */
#define ETW_SP_MIN            14

/* StackWalk_Event (MOF "StackWalk_Event"), v2: frames to the end. Paired with
 * its event by EventTimeStamp == the event's EtwRecord.ts and StackThread ==
 * its thread. An event that interrupted kernel mode gets two: the kernel part
 * (every frame >= ETW_KERNEL_ADDR) first, the user part later, logged when
 * the thread returns to user mode. */
#define ETW_SW_VER            2
#define ETW_SW_EVENT_TS       0   /* u64 EventTimeStamp, raw QPC */
#define ETW_SW_PID            8   /* u32 StackProcess */
#define ETW_SW_TID            12  /* u32 StackThread */
#define ETW_SW_FRAMES         16  /* u64 each, leaf first */
#define ETW_SW_MIN            16
#define ETW_KERNEL_ADDR       0x8000000000000000ull /* top bit set: a kernel frame */

/* CSwitch (MOF "CSwitch"), v5 seen (28 bytes; v2 documented, 24): the first
 * 24 bytes are the same. The CPU is the record's. */
#define ETW_CS_VER_MIN        2
#define ETW_CS_NEW_TID        0   /* u32 NewThreadId */
#define ETW_CS_OLD_TID        4   /* u32 OldThreadId */
#define ETW_CS_OLD_WAIT_REASON 12 /* u8 */
#define ETW_CS_OLD_STATE      14  /* u8 OldThreadState (KTHREAD_STATE) */
#define ETW_CS_NEW_WAIT_TIME  16  /* u32 NewThreadWaitTime, ticks */
#define ETW_CS_MIN            24
#define ETW_THREAD_STATE_READY   1 /* preempted */
#define ETW_THREAD_STATE_WAITING 5 /* voluntary */

/* ReadyThread (MOF "ReadyThread"), v2, 8 bytes. The waker is the thread
 * running on the record's CPU (from CSwitch); bit 0 of Flag set: readied from
 * an interrupt or DPC, no thread is blamed. */
#define ETW_RT_VER            2
#define ETW_RT_TID            0   /* u32 TThreadId, the readied thread */
#define ETW_RT_FLAG           6   /* u8 Flag */
#define ETW_RT_FLAG_INTERRUPT 0x01u
#define ETW_RT_MIN            7

/* Thread_TypeGroup1 (MOF "Thread_V3_TypeGroup1", plus ThreadName at 72 in the
 * newer version the spike saw as v3 with 74+ bytes): Start, End, DCStart, DCEnd. */
#define ETW_TH_VER_MIN        3
#define ETW_TH_PID            0   /* u32 ProcessId */
#define ETW_TH_TID            4   /* u32 TThreadId */
#define ETW_TH_START_ADDR     48  /* u64 Win32StartAddr */
#define ETW_TH_NAME           72  /* UTF-16 ThreadName, NUL-terminated; empty in ~3/4 */
#define ETW_TH_MIN            8   /* pid and tid: enough for the record to count */
#define ETW_TH_MIN_START      56  /* Win32StartAddr present */
#define ETW_TH_MIN_NAME       74  /* ThreadName present (at least its NUL) */

/* Thread/SetName, v2: ProcessId, ThreadId, UTF-16 name. */
#define ETW_SN_VER            2
#define ETW_SN_PID            0
#define ETW_SN_TID            4
#define ETW_SN_NAME           8
#define ETW_SN_MIN            8

/* Process_TypeGroup1 (MOF "Process_V3_TypeGroup1"; v4 seen, same first
 * fields, adds Flags at 32): Start, End, DCStart, DCEnd, Defunct.
 * ExitStatus checked on the ETW recordings: 0 for spike_target's
 * normal exits (build/etw_10k.raw and 4 others), 0xC000013A
 * (STATUS_CONTROL_C_EXIT) in build/etw_ctrlc.raw; 259 (STILL_ACTIVE) at Start.
 * Flags bit 0x2 is WoW64 (scan of build/etw_1k.raw and etw_sys10k.raw:
 * every process that loaded System32\wow64.dll had it, the 3 others with it
 * have 32-bit names such as atieah32.exe; TraceEvent's ProcessFlags agree). */
#define ETW_PR_VER_MIN        3
#define ETW_PR_PID            8   /* u32 ProcessId */
#define ETW_PR_PARENT         12  /* u32 ParentId */
#define ETW_PR_SESSION        16  /* u32 SessionId */
#define ETW_PR_EXIT_STATUS    20  /* s32 ExitStatus (End, DCEnd, Defunct) */
#define ETW_PR_MIN            24
#define ETW_PR_FLAGS          32  /* u32 Flags (v4) */
#define ETW_PR_MIN_FLAGS      36  /* Flags present */
#define ETW_PR_FLAG_WOW64     0x2u

/* Image_Load (MOF "Image_Load"), v3: Load, UnLoad, DCStart, DCEnd. The
 * module id MODULE_ID_PE is TimeDateStamp then ImageSize as LE u32
 * (base/module_id.h). FileName is an NT path (\Device\HarddiskVolumeN\...). */
#define ETW_IM_VER            3
#define ETW_IM_BASE           0   /* u64 ImageBase */
#define ETW_IM_SIZE           8   /* u64 ImageSize */
#define ETW_IM_PID            16  /* u32 ProcessId */
#define ETW_IM_CHECKSUM       20  /* u32 ImageChecksum */
#define ETW_IM_TIMESTAMP      24  /* u32 TimeDateStamp */
#define ETW_IM_DEFAULT_BASE   32  /* u64 DefaultBase */
#define ETW_IM_NAME           56  /* UTF-16 FileName, NUL-terminated */
#define ETW_IM_MIN            58

/* ------------------------------------------------------------- helpers */

static inline uint16_t etw_rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t etw_rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t etw_rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

/* QPC ticks to ns without overflow for any freq below 2^34 (QPC is 10 MHz
 * on every machine seen). */
static inline uint64_t etw_qpc_to_ns(uint64_t qpc, uint64_t freq)
{
    return (qpc / freq) * 1000000000ull + (qpc % freq) * 1000000000ull / freq;
}

/* ETW_* flags of the session (EVENT_TRACE_PROPERTIES.EnableFlags), the same
 * values as evntrace.h EVENT_TRACE_FLAG_* (etw_sys_win32.c asserts it). */
#define ETW_FLAG_PROCESS    0x00000001u
#define ETW_FLAG_THREAD     0x00000002u
#define ETW_FLAG_IMAGE_LOAD 0x00000004u
#define ETW_FLAG_CSWITCH    0x00000010u
#define ETW_FLAG_DISPATCHER 0x00000800u
#define ETW_FLAG_PROFILE    0x01000000u
/* No DPC or INTERRUPT, CSwitch in every mode. */
#define ETW_FLAGS_CAPTURE   (ETW_FLAG_PROCESS | ETW_FLAG_THREAD | ETW_FLAG_IMAGE_LOAD | \
                             ETW_FLAG_CSWITCH | ETW_FLAG_DISPATCHER | ETW_FLAG_PROFILE)

/* Profile interval (TraceSampledProfileIntervalInfo) in 100 ns units. Above
 * 8192 Hz the request is set as interval 1221 and reported as 8192 Hz
 * */
#define ETW_RATE_MAX_HZ       8192u
#define ETW_INTERVAL_AT_MAX   1221u

#endif
