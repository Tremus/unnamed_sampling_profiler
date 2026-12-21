# R7: stack samples for followed children

Status: source analysis, recording analysis and the `limits` root probe done; the cost numbers are still missing: the first
root run failed every measured probe (section 3). Nothing here was run by the agent as root. Date 2026-12-21, macOS 27.0.1 (26A434).

## 1. Answer so far

kperf has no pid-set or task-group filter. `kperf_action_filter_set_by_task` exists in kperf.framework but only turns a
task port into one pid. The workable options are (a) one pid filter of -1 (all processes) with the existing decoder
dropping untraced threads, (b) one timer and action per tracked process (hard limit 8 timers), and (c) moving the one
filter between pids while sampling. (a) is the only one with no cap, no helper bookkeeping per child and no sampling
bias. Provisional recommendation: **(a), behind a setting, and only if the root run shows the kernel buffer and
spinner slowdown acceptable at 10 kHz; otherwise stay lifecycle-only.** The decoder already drops untraced samples
(`decode.c` `stack_finish`: `samples_filtered`), so the decoder change is small. What (a) exposes is in section 2.4.

## 2. Facts (source: xnu osfmk/kperf at github.com/apple-oss-distributions/xnu `main`, fetched 2026-12-21)

### 2.1 The filter
- `action.c` `kperf_sample`: `pid_filter = actionv[actionid-1].pid_filter; if (pid_filter != -1 && pid_filter !=
  context->cur_pid) return SAMPLE_CONTINUE;`. One `int` per action; -1 means any pid. Default -1 (`kperf_action_set_count`).
- `kperfbsd.c` `sysctl_action_filter`: `pid = is_task_t ? kperf_port_to_pid(new_filter) : new_filter` then
  `kperf_action_set_filter`. So filter-by-task is the same single pid, resolved once at set time (and needs a task
  port; `task_for_pid` fails for hardened targets, a plain pid does not). No pid set, no task tree, no "and children".
- The filter check runs after the timer already fired on every CPU (`kptimer.c` `kptimer_expire` -> `kptimer_sample_curcpu`
  -> `kperf_sample`). The spike's interrupt cost therefore already includes the all-CPU timer; filtering saves only the
  stack walk and its records.
- `kperf_action_set_filter` has no "sampling is on" check, so the filter can change while sampling (probe `rotate`,
  `limits` run 1: verified). `kptimer_set_period/action/count` return EBUSY while sampling (`g_started`), so timers cannot
  be added late. `kperf_action_set_count` has no such check in source but grows a reallocated array that the timer path
  reads without a lock: do not change it while sampling.
- Limits: `ACTION_MAX` 32 (`action.c`), `KPTIMER_MAX` 8 (`kptimer.c`). One timer has one action.
- The lazy wait trigger has ONE action (`kperf_lazy_wait_action`, `lazy.c` `kperf_lazy_wait_sample`). Its
  `PERF_LZ_MKRUNNABLE` and `PERF_LZ_WAITSAMPLE` records are written for every thread on the system before the filter
  (same file), so they are already in the spike's volume (recordings: lazy 17.7k records in 2 s at 1 kHz, 37.6k at 10 kHz,
  of which only 583 / 692 were the target's wait samples).
- PET (`pet.c`) walks all tasks and calls `kperf_sample` per thread with that task's pid, so the same filter applies.
  Not used by the product.
- kdebug has its own `KDBG_PIDCHECK` (`kdebug.c`), a filter on events logged by a pid. It cannot select kperf samples
  (they are logged from the interrupted CPU's current thread) and would drop the scheduler events the product needs. Not an option.

### 2.2 Cost model from the T1c recordings (`build/trace_1k.kdraw`, `trace_10k.kdraw`, 2.0 s each, 8 CPUs, one target thread burning)
| | 1 kHz | 10 kHz |
|---|---|---|
| records read | 455,328 (227k/s) | 1,189,853 (595k/s) |
| MACH_SCHED (class 1 sub 0x40) | 359,530 | 761,310 |
| perf records (class 37) | 30,810 (15k/s) | 158,665 (79k/s) |
| target samples (spike report) | 2,030 + 583 wait | 23,533 + 692 wait |
| reads of up to 65,536 | 149, largest 25,707 | 150, largest 33,005 |
Counted from the files with a throwaway script (record = 64 bytes, debugid at offset 48). Per user-stack sample the
10 kHz file holds: PERF_GENERIC start and end (2), PERF_CS_UHDR (1), PERF_CS_UDATA (2 at average depth 3.7) = 5
records, 320 bytes; about one more UDATA per 4 more frames (a 40-frame stack is about 13 records). The kernel buffer
is 1,048,576 events (`kernel_buffer_events` in the spike), so the spike at 10 kHz uses 0.57 of it per second of
unread data; the reader empties it about every 13 ms.

Projection for "all" (filter -1) on 8 CPUs, counting that every CPU runs a user thread (worst case) or sits idle:
- Busy, depth 4: 1 kHz adds 8,000 x 5 = 40k records/s (+18%); 10 kHz adds 400k/s (+67%, about 1.0M/s, 1 s of buffer).
- Busy, depth 30 (real apps): about 11 records per sample, 1 kHz +88k/s, 10 kHz +880k/s (about 1.5M/s: a 1M buffer lasts
  0.7 s, a stalled reader loses data within 0.7 s).
- Idle CPUs: `kperf_sample_internal` only skips idle threads for the thread-info sampler, which the product does not
  use, so an idle CPU probably still logs PERF_GENERIC start/end: 2 records x 8 CPUs x hz (16k/s at 1 kHz, 160k/s at
  10 kHz). Hypothesis; probe `all` shows it. This floor exists with filter -1 even when no child exists.
- These are records, not CPU: the timer, the AST and the stack walk already run for every CPU at the spike's
  rates; the new cost is the walk of non-target threads (copyin of another task's stack, faults possible) and the
  helper's read and decode time. Spinner slowdown and `system_busy_cores` from the probe are the real measure.

### 2.3 Options
1. **Change the filter as children appear** (`kperf_action_filter_set_by_pid` while sampling). Works only for one pid at a
   time: target and children would share the sampling time. Moving the filter every ~10 ms (probe `rotate`) gives each of N
   processes 1/N of the sample rate and puts threads in a process out of phase with their work (bias for periodic
   threads such as audio callbacks). Cost: one sysctl (a few microseconds) per move; no extra buffer. Reject: wrong
   data. A fixed switch to the newest child is not a profile of the target.
2. **One action and timer per process.** Works on paper (`multi`): action i filter pid i, timer i -> action i, same
   period. Hard cap 8 timers including none for anything else, so the target plus 7 children; all must be set up before
   sampling starts (EBUSY after), so children seen later cannot be added, and the filter set cannot be changed except
   by moving filters between timers. The wait action stays single (-1 or one pid). Each timer fires on every CPU at
   the sampling rate (probably; deadlines are merged only if the actions are system-wide samplers,
   `kptimer.c` "first timer to fire"), so interrupt and timer cost grows N times. Reject: caps, cost, cannot follow late forks.
3. **Pid-set or task-level filter.** Does not exist (2.1). `kperf_action_filter_set_by_task` = pid. Rejected by source.
4. **Sample all processes, filter in the decoder** (`all`). Works on any macOS with the same calls; the filter value is
   the only change. No cap, children appear in samples with no helper action. Cost: 2.2. `kperf_action_filter_set_by_pid(a, -1)`
   is a wrapper over `kperf.action.filter_by_pid` with -1; accepted on macOS 27 (run 1, `limits`).

### 2.4 What each exposes about other users' processes
- Filter -1 makes the kernel write a user stack (addresses of return pointers, as PC values) and tid for threads of every
  process, other users and root included, into the trace buffer. Only the root helper reads it; scheduler events and
  tids of every process are already in the buffer today (the spike's typefilter takes MACH_SCHED and lazy events for all).
  No stack contents beyond return addresses (no registers, no memory, no paths). The helper must drop non-traced
  threads before anything is queued (as `decode.c` already does) and must never write or log them. A raw trace dump
  (the spike's `-o`) would hold them; the helper must not have one.
- Per-pid filters (options 1, 2) put only the named pids' stacks in the buffer.
- The helper must not report counts per other pid. Lost-event handling is unchanged.

### 2.5 What the helper and decoder must change for (a)
- `kd_session.c` `kds_start`: `pid` -> `-1` for both `kperf_action_filter_set_by_pid` calls when children are followed
  (`CAPTURE_FOLLOW_CHILDREN`) and stacks for children are on; target-only stays as now. Target runs of 1 kHz without
  child following keep the current filter (no extra cost).
- Buffer: `kds_buffer_events` (1 << 20 floor, 65,536 per CPU) is enough only if the reader runs every <= 50 ms; raise
  it for -1 or measure `lost_records` in the probe. `kd_sys_macos.c` already reads in chunks of up to 65,536.
- Decoder: the sample path needs no change (a thread of a traced, non-excluded process passes `is_target`). Needs
  check: the PERF_GENERIC start/end and UDATA records of dropped samples must not confuse the per-thread stack
  state (`thread_kill` handles it today); `samples_filtered` becomes a large number and must not be reported as an
  error. A child's first samples before its EXEC or set-id check are dropped (existing rule, T1f).
- Wait stacks: the single lazy wait action filter becomes -1 as well (otherwise children get no wait stacks); wait
  records of other pids go through the same drop path. This is the larger volume (`PERF_LZ_WAITSAMPLE` fires per
  blocked thread, 18.8k/s at 10 kHz in the recording).
- Aggregation and UI: children's samples already group under their process (T2/T3 grouped by pid); no change expected.

## 3. Verified and not verified
Root run 1 (person, `limits` section, verbatim results): `action_count_set(32)` 0, `(33)` -1 EINVAL; `timer_count_set(8)` 0,
`(9)` -1 EINVAL; `filter_by_pid(-1)` 0 (accepted on macOS 27); `filter_by_pid(action 0)` -1; `filter_by_task(bad port)` 0
(resolves to pid -1, i.e. "any": a bad task port silently means ALL processes); while sampling, `filter_by_pid` 0 (both
`12345` and `-1`), `timer_count_set(3)`, `timer_period_set`, `timer_action_set` all -1 EBUSY (errno 16). This confirms
2.1: no pid set, 32 actions, 8 timers, filter changes allowed while sampling, timers fixed once sampling starts.

**Defect found by that run: `kperf_action_count_set` can only grow.** xnu `kperf_action_set_count`: `count == actionc`
no-op, `count < actionc` returns EINVAL ("TODO: allow shrinking"); `kperf_reset` -> `kperf_action_reset` resets samplers and
filters but not `actionc`. The `limits` probe raised the count to 32, so every later `kperf_action_count_set(2)` failed
with EINVAL (`FAILED ... errno 22`). The count stays until reboot. Consequence for the product: `kds_start`
(`kperf_action_count_set(2)`) fails with a system error on any machine where a count above 2 was set earlier (by another tool,
or by multi-action use) and no reboot happened; on this machine now. Fix for the product: call with `max(2, current)`;
`kperf.action.count` is a hidden sysctl, so try counts upward from 2 to 32 until one returns 0 (what the probe does now),
and use only actions 1 and 2 (the others have samplers 0 after reset, so they do nothing). Timer count has no such limit
(`kptimer_set_count` may shrink). This affects the selftest too (T5c).

Run 2 (person, 4 s per probe, 4 spinner processes unless noted, 8-core machine, load average about 2.5, one run each; spinner throughput
varies about 1-2% from run to run, so only differences above that mean anything). All probes: `lost_records` 0.
| mode | spinner units/s | records/s | 1M buffer per s | notes |
|---|---|---|---|---|
| off (kdebug only) | 7378 | 122k | | baseline |
| single 1 kHz | 7164 (-2.9%) | 219k | | the spike's set-up |
| single 10 kHz | 7244 (-1.8%) | 376k | 0.36 | |
| task 1 kHz | 7373 | | | same as single (pid from task port) |
| all (-1) 1 kHz | 7373 (-0.1%) | 172k | | |
| all (-1) 10 kHz | 7311 (-0.9%) | 470k | 0.45 | 43.9k stack samples/s |
| multi 1 kHz / 10 kHz | 7342 / 7262 | 509k at 10 kHz | | 5 actions; works |
| rotate 1 kHz | 7362 | | | 297 filter changes, 2.3 us each; each spinner gets 975-1008 of 3987 samples |
| 8 spinners single 10 kHz | 12008 | 327k | | |
| 8 spinners all 10 kHz | 11966 (-0.3%) | 757k | 0.72 | 81k stack samples/s, 0 lost |
Perf records per sample about 6.0 (section 2.2 estimated 5). `all` at 1 kHz shows fewer records than `single` (172k against
219k) because the runs differ in background load: record rate is dominated by scheduler events of the machine, so compare
only the perf share. Wait stacks work with -1: `all 1000` action 2 = 11,536 samples, `nowait` = 9.
Exposure measured, 4 spinners, all 10 kHz: spinners 159,460 samples; other processes of the same user 9,365 (67 pids), root
1,484 (25 pids), other users 5,607 (30 pids); unmapped tids 0. The kernel does return other owners' stacks in the buffer,
so the decoder must drop them (it does today: `samples_filtered`).
Limits of the data: 4 s runs, 4 or 8 spinners on 8 cores, loaded machine, one run each, no deep stacks (spinner depth about 10),
no real application or many-threaded child. Not measured: reader CPU, a 60 s capture, a stalled reader.

## 4. Recommendation and size
Recommend **filter -1 on both actions** (on-CPU and wait), the decoder dropping every thread not in the tracked set, switched on
when "follow children" is on (stacks for children are then the default; with it off the filter stays the target's pid and nothing
changes). Measured cost: at most 0.9% spinner throughput at 10 kHz, records/s up from 376k to 470k (4 spinners) and 327k to
757k (8 saturated CPUs, 0.72 of the 1M buffer per second), no lost records. That is acceptable but the buffer headroom at 10 kHz
on busy machines is about 1.4 s, so the reader must keep its present 10-13 ms cadence; raise the buffer for the -1 case.
Rejected: option 1 (rotate, 25% of samples each, biased), option 2 (multi: cap 8 timers, no late additions, wait action single).
Changes:
- Helper `kd_session.c` `kds_start`: pid argument -1 for both `kperf_action_filter_set_by_pid` calls when children are followed;
  action count by the T5g rule (try counts upward from 2 to 32 until accepted, use only actions 1 and 2, never lower the count);
  buffer events raised for -1 (for example 2 x the present floor). A bad task port also means -1, so never use
  `filter_set_by_task`.
- Decoder: none for samples (untraced threads already counted in `samples_filtered`, stack state killed with `thread_kill`); tests
  with hand-built other-pid samples; do not report `samples_filtered` as a fault; a child's samples before its exec or set-id check
  stay dropped (T1f).
- Exposure: other owners' samples (root, other users) reach the helper's memory only; the helper drops them before the queue and
  must not log pids or counts of them; the spike's `-o` raw dump must never be in the product.
- Size: about 40 lines in `kd_session.{c,h}` and `macos_backend.c`, a flag from the launch settings, decoder tests about 60 lines,
  plus spec text. A follow-up task, not part of v1: the v1 decision (children get no stacks, 2026-12-20) stands; the plan carries
  a pointer to this report in 3.1 and 5.2. If a longer run on a busy machine shows lost records at 10 kHz, ship lifecycle-only.
