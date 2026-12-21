#ifndef CAPTURE_FAKE_FAKE_BACKEND_H
#define CAPTURE_FAKE_FAKE_BACKEND_H

#include "capture/backend.h"

/* The synthetic backend (plan 4.6): a deterministic stream shaped like
 * tools/spike/target.c, with no OS involved. Needs no root. Addresses come
 * from fake_modules.h.
 *
 * Simulated clock. The capture is FAKE_DURATION_NS long and starts at
 * FAKE_T0_NS. Time moves only in poll: each call advances the clock by
 * timeout_ms milliseconds (at most 100; FAKE_STEP_NS when 0) and returns what
 * is due by then, BACKEND_OK with *len == 0 when nothing is. pause, resume,
 * set_rate and stop act at the clock's current value: pause drops samples,
 * switches and wake-ups timed after it until resume (lifecycle, module and
 * lost events go on); set_rate changes the spacing of on-CPU samples from
 * then on (a new grid starting half an interval after the call, as resume
 * does too). Each sends EVENT_CAPTURE_STATE stamped with the clock at the call.
 * stop ends the stream with STOP_REQUESTED stamped with the clock; left alone
 * it ends with STOP_TARGET_EXITED at T0 + 200 ms. Before the first poll the
 * clock is T0 and only CAPTURE_STARTED is out. Attach accepts only
 * FAKE_PID_TARGET. A launch or attach that fails leaves the instance as new.
 *
 * The stream (times relative to FAKE_T0_NS, rate R Hz, on-CPU samples on the
 * grid T0 + 0.5/R + k/R, for every thread on CPU at that tick):
 *   0        CAPTURE_STARTED; target exec, main thread, images: executable,
 *            cache region (MODULE_SHARED_CACHE), then the three images in it
 *            (MODULE_AT_START and all threads at 0 when attached; the other
 *            two threads at 1 ms when launched)
 *   10 ms +  36 callback cycles of 5 ms: the callback thread (cpu 0) is on CPU
 *            for the first 4 ms, its n-th on-CPU sample is burn_sqrt when
 *            n % 4 == 3 and burn_sin otherwise (exactly 3:1 at 1 kHz). It
 *            wakes the waiter at 4 ms, the waiter (cpu 1) runs from 4.02 ms to
 *            4.99 ms. The callback sleeps 1 ms; cpu 0 runs FAKE_TID_OTHER
 *            meanwhile and an interrupt wakes the callback thread at 4.98 ms
 *            (WAKEUP_IN_INTERRUPT, waker = the interrupted FAKE_TID_OTHER).
 *            Cycles 3, 13, 23, 33 are preempted by FAKE_TID_OTHER from 1.9 ms
 *            to 2.2 ms (SWITCH_PREEMPTED). Wait samples (CAPTURE_WAIT_STACKS)
 *            are at the on-CPU time; the waiter's first has
 *            SAMPLE_WAIT_UNKNOWN. Switches name the thread really on that CPU.
 *   20-34 ms (CAPTURE_FOLLOW_CHILDREN) child created at 20 ms with two threads
 *            (2001, 2002) and the parent's images; at 21 ms both threads exit
 *            (the calling thread too), the exec follows, then the new tid 2003
 *            is created, named, and the child's own images are loaded (no
 *            unloads for the old ones). 2003 is on CPU 22-32 ms on cpu 2 in
 *            child_work, exits at 33 ms, the process at 34 ms
 *   50 ms    module PLUGIN loaded in the target; 150 ms unloaded
 *   100 ms   one EVENT_LOST (count 7, LOST_COUNT_KNOWN | LOST_IN_KERNEL)
 *   195 ms   target threads exit; 196 ms target process exits
 *   200 ms   CAPTURE_STOPPED
 * Without CAPTURE_FOLLOW_CHILDREN no child event or sample is sent; without
 * CAPTURE_WAIT_STACKS no wait sample.
 *
 * Stacks (frames leaf first, lr separate, plan 5.4.1): burn_sin samples are
 * {burn_sin, callback_thread, _pthread_start, thread_start} with lr =
 * frames[1]. burn_sqrt samples are a frameless leaf: {burn_sqrt,
 * _pthread_start, thread_start}, lr = the call site in callback_thread, which
 * is the real caller missing from frames. */

#define FAKE_T0_NS        1000000000ull
#define FAKE_WALL0_NS     1700000000000000000ull
#define FAKE_DURATION_NS  200000000ull
#define FAKE_STEP_NS      10000000ull /* clock step of a poll with timeout_ms 0 */
#define FAKE_CYCLES       36u
#define FAKE_CYCLE_NS     5000000ull

/* Event counts of a launch with CAPTURE_WAIT_STACKS | CAPTURE_FOLLOW_CHILDREN
 * at 1000 Hz, run to the end. Also: 16 module loads (3 cache regions), 1 unload,
 * 6 threads created and exited, 4 named, 2 exec, 1 process created, 2 exited. */
#define FAKE_N_CALLBACK_SAMPLES 144u /* 108 in burn_sin, 36 in burn_sqrt */
#define FAKE_N_WAITER_SAMPLES   36u
#define FAKE_N_CHILD_SAMPLES    10u
#define FAKE_N_WAIT_SAMPLES     71u  /* waiter 36, callback 35 */
#define FAKE_N_SWITCHES         154u
#define FAKE_N_WAKEUPS          71u
#define FAKE_N_PREEMPTIONS      4u
/* whole stream, 1 kHz and 10 kHz (both flags, launch): records and bytes */
#define FAKE_N_RECORDS          527u
#define FAKE_N_BYTES            34592u
#define FAKE_N_RECORDS_10K      2225u
#define FAKE_N_BYTES_10K        180728u

/* NULL with *status set on failure. */
Backend *backend_create_fake(BackendStatus *status);

#endif
