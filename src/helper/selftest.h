#ifndef HELPER_SELFTEST_H
#define HELPER_SELFTEST_H

#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "base/os_user.h"
#include "capture/backend.h"

/* `profiler-helper --selftest`: the
 * compatibility check run on each macOS version. It drives a backend through
 * the Backend interface against a workload of known shape (the shape of
 * tools/spike/target.c) and checks what the spike checked, printing
 * PASS, FAIL or SKIP per claim. Platform-neutral: a SelftestEnv supplies the
 * backend, the workload and how to recognise its functions. The native env is
 * helper_selftest (src/helper/<os>/), the synthetic one
 * fake_selftest (src/capture/fake/fake_selftest.c).
 *
 * The workload. Three threads. The main thread burns CPU in burn_sin and
 * burn_sqrt, 3:1 in time. The callback thread works about 1 ms
 * (process_block), signals the waiter's condition variable and sleeps (a
 * timer, so an interrupt wakes it). The waiter blocks on the condition
 * variable and works briefly (handle_block) when woken. (The synthetic
 * backend's stream has the same claims with its own thread layout.)
 *
 * Runs, each with a backend of its own:
 *   ST_RUN_1K     launch, 1 kHz, wait stacks: every launch claim below
 *   ST_RUN_10K    launch, 10 kHz asked, wait stacks: the same claims at the
 *                 rate in effect (EVENT_CAPTURE_STARTED's), and with
 *                 rate_top_hz set a "rate" claim: the rate in effect is
 *                 rate_top_hz and the target's on-CPU samples taken
 *                 (delivered + on-CPU ones given up without a user stack,
 *                 from lost_on_cpu; delivered only without it) are at least
 *                 0.95 of its
 *                 on-CPU time x rate_top_real_hz (Windows: 8192 Hz reported,
 *                 interval 1221 = 8190.0 Hz real)
 *   ST_RUN_LOST   launch at 10 kHz with a small kernel buffer; after
 *                 stall_after_ms of normal reading (so the target's exec and
 *                 threads are decoded: a thread created inside a kernel gap
 *                 is never traced), the selftest
 *                 does not poll for stall_ms, then reads on until the end: a
 *                 lost-events record must arrive and the capture must go on
 *   ST_RUN_ATTACH launch the workload in its "refuse debuggers" form, stop
 *                 that capture, then attach to the process with a new backend
 *                 and trigger it: it execs itself into the workload, so its
 *                 own module can come only from the trace stream
 *
 * Claims of a launch run:
 *   samples       on-CPU samples of the target's threads within 10% of
 *                 on-CPU time (from context switches) x rate;
 *                 with on_cpu_from_start, a thread whose first switch is a
 *                 switch-out, or that has samples and no switch at all, ran
 *                 from the capture's start (an attach finds threads on the
 *                 CPU; Windows only)
 *   profile       burn_sin : burn_sqrt samples in [2.4, 3.9] (by
 *                 construction 3; the spike saw 3.3)
 *   wake-ups      the waiter's wake-ups: at least 20, at least 90% made by
 *                 the callback thread outside an interrupt
 *   interrupts    the callback thread's wake-ups: at least 80% flagged
 *                 WAKEUP_IN_INTERRUPT (its timer)
 *   wait stacks   the two wait stacks with the most total wait time are the
 *                 waiter's condition wait and the callback's sleep, whose
 *                 mean wait is within [sleep_min_ns, sleep_max_ns]
 *   module        a module with the workload's id is loaded in the target
 *                 and at least 80% of its on-CPU samples fall in a workload
 *                 function through it
 *   no loss       no lost-events record (SKIP when the backend
 *                 reports one in every capture, as the synthetic one does)
 *   stopped       the stream ends with EVENT_CAPTURE_STOPPED, reason
 *                 STOP_TARGET_EXITED or STOP_REQUESTED
 * ST_RUN_LOST: on-CPU samples of the target arrive before the first lost
 * record (the stall began after the target ran), a LOST_IN_KERNEL record
 * arrives, on-CPU samples of the target arrive after it, and the capture
 * stops normally.
 * ST_RUN_ATTACH: MESSAGE_NO_INSPECTION for the target (SKIP when the env's
 * target does not refuse), its exec after the attach is seen (SKIP without a
 * trigger), the workload's module is found from the stream (without
 * MODULE_AT_START when the target refuses inspection), samples as above (5.1
 * row 7), wait stacks arrive, and the capture stops normally.
 * Every run, what the workload can produce bounds what arrives:
 *   wait bound    per thread of the target, the known wait time of its wait
 *                 samples is at most the time from its earliest wait's begin
 *                 to the last event (+ 1 ms): its waits cannot overlap; the
 *                 target's wait samples are at most its context switches as
 *                 the OS counted them (reap's answer, + 1/50 + 64) when
 *                 known, since a wait ends in a switch-in; and except in
 *                 ST_RUN_LOST (whose workload blocks as fast as it can) at
 *                 most 4 per sleep_min_ns of the capture + 100 (the callback's
 *                 sleep, the waiter's condition wait and two mutex waits per
 *                 cycle); with waits_at_every_switch_in, only waits whose
 *                 thread's last switch-out was not a preemption are counted
 *                 here (Windows sends a wait sample at every switch-in, a
 *                 preempted thread's too)
 *   switch bound  the switches with the target on a side are at most twice
 *                 its context switches as the OS counted them (+ 1/50 + 64);
 *                 SKIP when reap gives no count */

typedef enum {
    ST_RUN_1K = 0,
    ST_RUN_10K,
    ST_RUN_LOST,
    ST_RUN_ATTACH,
    ST_RUN_COUNT
} StRun;

/* Workload functions, recognised by offset from the workload image's base. */
typedef enum {
    ST_FN_BURN_SIN = 0,
    ST_FN_BURN_SQRT,
    ST_FN_CALLBACK,  /* callback_thread and what it calls in the image */
    ST_FN_WAITER,    /* waiter_thread and what it calls in the image */
    ST_FN_COUNT
} StFunc;

/* Leaf functions of a wait stack, outside the workload image. */
typedef enum {
    ST_LEAF_OTHER = 0,
    ST_LEAF_CONDWAIT, /* the condition-variable wait (macOS: __psynch_cvwait) */
    ST_LEAF_SLEEP     /* the timed sleep (macOS: __semwait_signal) */
} StLeaf;

typedef struct {
    uint64_t offset; /* from the image's load address (its header) */
    uint64_t size;
} StRange;

typedef struct {
    void       *ctx;
    FILE       *out;          /* where the report goes */
    const char *system;       /* one line: OS name, version, build, machine */
    const char *backend_name; /* printed */

    uint8_t     id[MODULE_ID_MAX]; /* the workload image's id (id_len bytes used) */
    uint32_t    id_kind;      /* MODULE_ID_* */
    uint32_t    id_len;
    StRange     funcs[ST_FN_COUNT];
    StLeaf    (*leaf)(void *ctx, uint64_t addr);
    uint64_t    sleep_min_ns, sleep_max_ns; /* the callback's mean wait */
    bool        attach_refused; /* the ST_RUN_ATTACH target refuses inspection */
    bool        loss_every_run; /* the backend reports a loss in every capture */
    uint32_t    stall_after_ms; /* ST_RUN_LOST: read normally this long after the launch, */
    uint32_t    stall_ms;       /* then do not poll for this long */
    uint32_t    deadline_ms;    /* per run: stop the capture after this long */
    uint32_t    rate_top_hz;    /* ST_RUN_10K: the rate the backend runs a RATE_HZ_MAX
                                   request at, checked as the "rate" claim; 0: no
                                   such claim (8192 on Windows) */
    double      rate_top_real_hz; /* the rate the system really samples at for it, the
                                   "rate" claim's prediction; 0: rate_top_hz (
                                   1e7 / 1221 = 8190.0 on Windows) */
    bool        waits_at_every_switch_in; /* the backend sends a wait sample at every
                                   switch-in of a target thread, a preempted one's
                                   too: the cycle bound leaves those out (Windows) */
    bool        on_cpu_from_start; /* a thread first seen switching out, or with
                                   samples and no switch, was on the CPU from the
                                   capture's start (Windows: no gap at its attach) */

    /* A new backend for one run. NULL with *status set on failure. */
    Backend  *(*create)(void *ctx, StRun run, BackendStatus *status);
    /* What to launch for a run (for ST_RUN_ATTACH, the process to attach to).
     * false: the run is skipped, *why says why. Strings stay valid until the
     * next call. */
    bool      (*workload)(void *ctx, StRun run, LaunchSpec *spec, const char **why);
    /* ST_RUN_ATTACH: make the attached workload exec itself; called every 100
     * ms until its exec is seen or 2 s pass. NULL: no trigger. */
    void      (*trigger)(void *ctx, uint32_t pid);
    /* Optional: the run's target pid, right after its launch (ST_RUN_ATTACH:
     * after the launch that starts it, before that capture stops), while the
     * backend still holds the process. An env that reaps by handle (Windows)
     * opens it here. */
    void      (*started)(void *ctx, uint32_t pid);
    /* Optional: after a run, before b is destroyed, how many of the
     * target's on-CPU samples b gave up without a user stack (LOST_STACK
     * counts mix them with wait samples). The "rate" claim counts them as
     * taken; NULL: delivered samples only. */
    uint64_t  (*lost_on_cpu)(void *ctx, const Backend *b);
    /* Optional: why b's launch or attach failed (one line, "" when unknown),
     * printed with the status. Called before b is destroyed. */
    void      (*start_error)(void *ctx, const Backend *b, char *buf, size_t cap);
    /* After a run: the target must be gone and reaped; kill it if it is not.
     * Returns the target's context switches over its whole life as the OS
     * counted them (on macOS wait4's ru_nvcsw + ru_nivcsw; on Windows the
     * workload's exit code, the sum of its threads' ContextSwitches read just
     * before it exits), 0 when unknown.
     * NULL: nothing to reap, no count. */
    uint64_t  (*reap)(void *ctx, uint32_t pid);
    volatile sig_atomic_t *interrupted; /* nonzero: stop at once (SIGINT) */
} SelftestEnv;

typedef struct {
    int passed, failed, skipped;
    bool session_in_use; /* a start was refused with BACKEND_ERR_IN_USE */
} SelftestResult;

/* Run every ST_RUN_* in order and print the report. Returns 0 when no claim
 * failed, 3 when another tool holds the trace session (nothing more runs), 1
 * otherwise. *res (may be NULL) gets the counts. */
int selftest_run(const SelftestEnv *env, SelftestResult *res);

/* The synthetic env over backend_create_fake (src/capture/fake/fake_selftest.c):
 * no root, no OS. Fills *env; out is where the report goes. */
void fake_selftest_env(SelftestEnv *env, FILE *out);

/* `profiler-helper --selftest` (root, or elevated on Windows): selftest_run
 * against the real backend: launches a built-in workload of known shape as
 * user (the invoking user, never root or elevated), captures it and prints
 * PASS, FAIL or SKIP per claim (above) with the OS version; then attaches
 * to a running workload (macOS: one that refuses debuggers). On Windows user
 * is only compared with the launch parent, an unelevated explorer.exe of the
 * same account. Returns 0 when no claim failed, 1 when one
 * did, 2 when not root or not elevated, 3 when another tool holds the trace
 * session. Defined in src/helper/<os>/ (macos/selftest_macos.c,
 * windows/selftest_windows.c). */
int helper_selftest(const OsUser *user);

/* The selftest's workload: `profiler-helper --selftest-workload <mode> <ms>`,
 * argv being mode and ms. Runs as the user (refuses root, and elevation on
 * Windows), never returns on success. Defined beside helper_selftest. */
int helper_selftest_workload(int argc, char **argv);

#endif
