# Wait stacks on code that does not block

## Answer

The spike showed one or two wait stacks per run landing on code that does not block. The two guesses were page
faults and a sample-kind attribution flaw; it is neither. The strays are real kernel records with the right action id (2), so sample-kind
attribution is correct, and they are not page faults. They are **duplicate wait samples the kernel takes when a
thread is re-selected onto itself**: xnu's `thread_invoke(self, self)` branch calls `kperf_on_cpu`, which calls
`kperf_lazy_wait_sample`, which reads `last_made_runnable_time - last_run_time` again. Neither field changed, so the
event repeats the thread's previous wait (same `wait` value) and pends a user stack at the next return to user,
where the thread is running ordinary code (`cos`, `process_block`). Fix: the decoder drops a `PERF_LZ_WAITSAMPLE`
of a thread that has not switched out since its previous one. One residual real wait in compute code (below) is left
unclassified. Settled without root, from the recordings plus xnu source.

## Facts

Source: xnu `osfmk/kperf/lazy.c` (`kperf_lazy_wait_sample`, `kperf_lazy_off_cpu`), `osfmk/kperf/kperf.c`
(`kperf_on_cpu_internal`), `osfmk/kern/sched_prim.c` (`thread_invoke`: the `thread == self` branch "same thread but with
continuation" calls `kperf_on_cpu(thread, continuation, NULL)` and only then logs MACH_SCHED; `last_run_time` is set
only for the outgoing thread on a real switch, line ~2995/3141; `last_made_runnable_time` is set at wake-up and in
`thread_dispatch` for a still-runnable outgoing thread), `osfmk/kern/thread.c` (`thread_get_last_wait_duration` =
`last_made_runnable_time - last_run_time`). `kperf_lazy_wait_sample` only skips when `last_made_runnable_time` is
`THREAD_NOT_RUNNABLE` or `< last_run_time`; a thread that woke and kept running satisfies neither, so every self
re-selection (quantum or preempt AST that finds no better thread) emits a new LZ_WAITSAMPLE with the old wait, and
sets `SAMPLE_FLAG_PEND_USER`. The `-w` threshold does not help: the stale wait (about 5 ms) exceeds any small threshold.

Event sequence of the 1k stray (thread 5263315, `callback_thread`, usleep(5 ms) loop), times relative to the stack:

    -265.7us MAKE_RUNNABLE woken=5263315            (end of the 5 ms sleep)
    -263.5us HANDOFF in=5263315
    -262.8us LZ_WAITSAMPLE wait=4999.2us runnable=7328.0us running=7250.0us
    -261.1us GENERIC.start action=2, UHDR, UDATA x2     stack 1: usleep return (real wait, 5.0 ms)
       (thread runs user code ~261 us)
     -0.5us  LZ_WAITSAMPLE wait=4999.2us runnable=7328.0us running=7510.9us   same wait, no switch-out between
     -0.4us  SCHED in=5263315 (logged by 5263315 itself: out == in)
     +0.0us  GENERIC.start action=2, UHDR, UDATA x2     stack 2: DYLD-STUB$$cos, 5.0 ms attached to it

All 10k strays look the same: `LZ ... wait=W`, user code, `LZ ... wait=W` (same W to the tick), self `SCHED`, stack
in `cos`/`process_block`/`handle_block`/libsystem_m. `running` grows 80-140 us per repeat; some repeats come in runs
of 8 (a thread re-selected on every tick while it burns). The "5.0 / 15.0 / 10.0 ms waited" lines of the spike report
are these (each repeat adds the stale 5 ms).

Counts (`tools/spike/r5_stray/rule.py`, rule "LZ of a thread with no switch-out logged by it, with another thread
incoming, since its previous LZ"): 1k: 588 target LZ, 1 flagged (582 wait stacks after, was 583); 10k: 700 LZ, 19
flagged (18 delivered a stack, one did not), wait stacks 692 -> 674. Each flagged one has a self `SCHED` within 3
records. In 10k the callback thread's waited time was inflated by 18 x 5 ms (about 5%). Do not use "equal wait value"
as the test: 10 non-spurious pairs in 10k also have the same wait to the tick (5 ms timer quantisation).

The other rare wait stacks are not strays: first waits of new threads (`thread_start`, `0x19c47cce4`; their duration is
meaningless, about the machine's uptime, and the decoder already discards it), the exec'd main thread's first wait (anonymous dyld region `0x102ab0bf0`, 272 ms), `read`
(246 ms, stdin), and several short real waits (2.8-560 us) of the main thread during dyld/libsystem start-up (stacks in
libsystem_kernel and dyld, each preceded by MAKE_RUNNABLE and a real switch-out).

**Residual (not explained)**: 10k, thread 5264886 (main, in `burn_sqrt+0x44`): switch-out to the idle thread, 727 us
later MAKE_RUNNABLE by tid 5264884 (a thread of the profiler side, not the target), `LZ wait=726.9us`. A fresh, real
wait in compute code; a page fault or VM-map-lock wait caused by the spike reading the target's memory is plausible
but not shown. One per run at most; this is what remains of the "one or two per run".

## Verified here

- Probes (python, throwaway, no root): `tools/spike/r5_stray/list.py` (wait stacks grouped), `seq.py` (records of
  the thread before each rare stack; `python3 -I seq.py build/trace_10k.kdraw 3000`), `classify.py` (duplicate +
  self-switch), `rule.py` (the proposed rule). Input only: `build/trace_{1k,10k}.kdraw`, read-only.
- Source read from github.com/apple-oss-distributions/xnu (main). Not checked against the exact kernel build of this
  machine; the recordings agree with it record for record.
- Not verified: the residual 727 us wait. To settle it (one run, 3 s, root): add DBG_MACH_VM page faults
  (class 1, subclass 0x30, code 0x8 in kdebug) to the type filter of `tools/spike/kperf_spike.c` and run
  `sudo perl -e 'alarm 30; exec @ARGV' build/kperf_spike -s 3 -r 10000 -o /tmp/r5_c.kdraw -- build/spike_target`;
  confirmed if a fault record of the main thread spans the wait, refuted if none. Low value; skip unless a label is wanted.

## Recommended implementation

1. `decode.c`: in `DThread` add `bool out_since_lz`. Set it on every SCHED / STACK_HANDOFF logged by the thread with
   a different incoming thread (the existing switch handling already sees these for known target threads); in
   `on_lz_wait`, if `lz_valid && !out_since_lz && same lost-record epoch`, ignore the record (no slot, no
   `lz_time/lz_wait` update, count in a new `stats.lz_spurious`); else accept and clear the flag. A thread with no prior
   LZ is accepted. About 20 lines plus a `tests/capture/macos/test_decode.c` check: counts 582 and 674, spurious 1 and 19 on the two traces.
2. Keep the stale-wait samples out of everything downstream (waits view, `waited ms`): nothing else to change.
3. UI: no label needed; the waits view must not special-case compute-code waits. The residual real wait (page fault
   or lock) is a genuine wait and shows as one.

Built as described: `on_lz_wait` in `decode.c`, counted in `DecodeStats.lz_spurious`, pinned by `test_lz_duplicate`
in `tests/capture/macos/test_decode.c`.
