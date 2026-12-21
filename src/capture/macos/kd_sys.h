#ifndef CAPTURE_MACOS_KD_SYS_H
#define CAPTURE_MACOS_KD_SYS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "capture/events.h"
#include "capture/macos/kd_types.h"

/* The system layer under the macOS backend: every kdebug sysctl, every kperf
 * call, the clock and the few process facts it needs. The real one
 * (kd_sys_macos.c) wraps sysctl(3) and kperf.framework; tests inject a fake
 * that records calls and fails on demand, so the session logic, the state
 * machine and the setup order are tested without root.
 *
 * Every int-returning call returns 0 on success, otherwise an errno value
 * (EBUSY: ktrace is owned by another live process; EPERM: not root). */

/* What the set-id check reads about a live process (T1f). */
#define KD_PROC_SUGID    0x1u    /* set-id tainted (PROC_FLAG_PSUGID) */
#define KD_PROC_PATH_MAX 4096u
typedef struct KdProcInfo {
    uint32_t ruid, euid, svuid;
    uint32_t flags;              /* KD_PROC_* */
    uint64_t uniqueid;           /* 0 when unknown */
    uint32_t path_len;           /* 0..KD_PROC_PATH_MAX, no NUL */
    char     path[KD_PROC_PATH_MAX];
} KdProcInfo;

typedef struct KdSys {
    void *ctx;

    /* dlopen kperf.framework and resolve its functions. On failure err holds
     * the reason (the missing symbol). */
    int (*load)(void *ctx, char *err, size_t errlen);

    /* KERN_KDGETBUF: read-only, allowed while another tool owns ktrace. */
    int (*kd_getbuf)(void *ctx, KdBufInfo *info);
    int (*kd_remove)(void *ctx);                 /* KERN_KDREMOVE */
    int (*kd_setbuf)(void *ctx, int nevents);    /* KERN_KDSETBUF */
    int (*kd_setup)(void *ctx);                  /* KERN_KDSETUP */
    int (*kd_set_typefilter)(void *ctx, const uint8_t *bits); /* KD_TYPEFILTER_BYTES */
    int (*kd_enable)(void *ctx, int on);         /* KERN_KDENABLE */
    /* KERN_KDREADTR: up to cap records, *n read (cap may be returned in full
     * when more are waiting). */
    int (*kd_read)(void *ctx, KdBuf *buf, size_t cap, size_t *n);

    int (*kperf_reset)(void *ctx);
    int (*kperf_action_count_set)(void *ctx, uint32_t count);
    int (*kperf_action_samplers_set)(void *ctx, uint32_t action, uint32_t samplers);
    int (*kperf_action_filter_set_by_pid)(void *ctx, uint32_t action, int32_t pid);
    int (*kperf_timer_count_set)(void *ctx, uint32_t count);
    int (*kperf_timer_period_set)(void *ctx, uint32_t timer, uint64_t ticks);
    int (*kperf_timer_action_set)(void *ctx, uint32_t timer, uint32_t action);
    int (*kperf_lazy_wait_time_threshold_set)(void *ctx, uint64_t ticks);
    int (*kperf_lazy_wait_action_set)(void *ctx, uint32_t action);
    int (*kperf_sample_set)(void *ctx, uint32_t on);
    uint64_t (*kperf_ns_to_ticks)(void *ctx, uint64_t ns);

    /* Clock and machine. now_ticks is mach_absolute_time, the trace's own
     * timestamp; ns = ticks * numer / denom. wall_ns: since 1970 UTC. */
    uint64_t (*now_ticks)(void *ctx);
    void     (*timebase)(void *ctx, uint32_t *numer, uint32_t *denom);
    uint64_t (*wall_ns)(void *ctx);
    uint32_t (*ncpu)(void *ctx);
    int32_t  (*self_pid)(void *ctx);
    void     (*sleep_ms)(void *ctx, uint32_t ms);

    /* While armed, the process restores the trace state if it exits or dies
     * from a fatal signal (atexit and signal handlers). Armed before the first
     * configuring call, disarmed after teardown. */
    void (*guard)(void *ctx, bool armed);

    /* T1f. KERN_KDTHRMAP after KERN_KDENABLE: the threads that existed then.
     * The kernel hands it out once. *n entries are written (at most cap);
     * ENODATA when there is none. May be NULL (tests): no seed. */
    int (*kd_threadmap)(void *ctx, KdThreadMap *buf, size_t cap, size_t *n);
    /* T1f. A live process's credentials, unique id and executable path
     * (proc_pidinfo, proc_pidpath). 0 or an errno. May be NULL: then every
     * check fails, and a check that fails excludes the process. */
    int (*proc_info)(void *ctx, int32_t pid, KdProcInfo *out);
    /* T1h. The helper's own shared cache, UUID and length (mac_images.h
     * mac_own_shared_cache), for DecodeConfig.cache_uuid/cache_size. 0 or an
     * errno. May be NULL: the length stays unknown. */
    int (*shared_cache)(void *ctx, uint8_t uuid[16], uint64_t *size);
    /* T1h. At attach: the images of a live process from its dyld image list
     * (mac_images.h mac_task_images), each an EVENT_MODULE_LOADED record with
     * MODULE_AT_START at time_ns, in load order, given to fn (the backend
     * decode_insert()s them). 0, or EPERM when the task port is refused. May
     * be NULL: no modules at attach. */
    int (*images)(void *ctx, int32_t pid, uint64_t time_ns, void (*fn)(void *arg, const RecordHeader *rec), void *arg);
} KdSys;

/* The real layer and the OS version gate (kd_sys_macos.c, macOS only). */
const KdSys *kd_sys_macos(void);
int  kd_sys_macos_version(int *major, int *minor, int *patch); /* kern.osproductversion; -1 on failure */
bool kd_sys_macos_supported(int major);                        /* versions the layouts were checked on */

#endif
