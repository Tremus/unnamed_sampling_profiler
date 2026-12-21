# Phase 1 runbook: person runs on macOS

Source of the steps: the PERSON RUN lines of T1b, T1c, T1d, T1f, T1g and R1 in `docs/SPEC_TASKS.md`, and the G1
comparisons against `docs/SPEC.md` 5.1. Written for T1v (2026-12-20). The agent ran no root step. The expected
outputs come from the source, from the notes in `docs/SPEC_TASKS.md`, and from the saved reports in `build/`,
not from running these exact commands. Run everything from the repo root:

    cd path/to/sampling_profiler

## 0. Rules for every command

- Every command below is wrapped in `perl -e 'alarm 30; exec @ARGV'`, so it is killed after 30 s. Each one
  finishes in well under 30 s unless a step says otherwise.
- The helper is started with `--once`: it serves one client and then exits. Start a new helper for each
  prof-dump run.
- The target `build/spike_target` loops forever. The helper sends it SIGTERM when the client disconnects.
  The optional `/bin/sh -c 'build/spike_target & wait'` run is the exception: SIGTERM stops the shell, not
  the background `spike_target`, so you must kill that one by hand (step 6.2).
- After every section, run the leftover check in section 9. Nothing may be left running.
- The tests (`ctest`) read `trace_1k.kdraw`, `trace_10k.kdraw` and their `.txt` reports from the directory
  that holds the test binaries. If you build in a fresh directory, copy those four files from `build/` into
  it, or the recorded-trace tests skip with a message.

## 1. Already done on 2026-12-20 (do not repeat unless you want to)

| Step | Where in SPEC_TASKS | Done on 2026-12-20 | What it showed |
|---|---|---|---|
| `sudo build/profiler-helper --selfcheck` (T1d, run 1) | T1d PERSON RUN (1) | The notes record a user-reported complete pass, with no date. | Pass. |
| Selfcheck with another tool holding the session (T1d, run 2) | T1d PERSON RUN (2) | Yes. | `SESSION IN USE`, ktrace owner pid 35976, `Nothing was changed.` Exit code not pasted. fs_usage was not reported disturbed. |
| `prof-dump -s 3 -r 10000 -- build/spike_target` as root helper (T1g) | T1g Notes | Yes. | Target uid/ruid/svuid 501. Stop reason 1. `/usr/lib/dyld` listed, twice (exec-hold copy `[unloaded]` plus the real one). 34625 samples against 34711 predicted. No stray `spike_target` afterwards. |
| Recordings `trace_1k.kdraw` and `trace_10k.kdraw` (T1c) | T1c Result | Yes, but the files have since been re-recorded. | The T1c note gives 243,339 and 385,726 records. The current files hold 455,328 (1 kHz, 29,141,040 bytes) and 1,189,853 (10 kHz, 76,150,640 bytes). Their `.txt` reports match them. |

Not recorded as done: T1b (section 7), T1f runs (section 6), R1 probes (section 8), G1 (section 5).

## 2. Selfcheck (T1d)

Command, from the repo root:

    sudo perl -e 'alarm 30; exec @ARGV' build/profiler-helper --selfcheck; echo "exit=$?"

Takes about 2 s.

What to check:
- Every step line starts with `ok`. None says `FAILED`.
- `KERN_KDGETBUF names this process (pid N) as the ktrace owner` is `ok`, where N is the helper's pid.
- `timer stacks for own pid: N (expect about 500)`, `scheduler events present`, `interrupt brackets present (R2)`
  and `no lost-event records` are all `ok`.
- In the pause step, `timer stacks while paused: N (expect 0)` is `ok`.
- In the resume step at 100 Hz, `timer stacks: N (expect about 50)` is `ok`.
- After `teardown`, `trace buffer released` and `ktrace ownership released` are `ok`, and the line
  `after teardown: buffer 0 events` appears.
- The backend section reads `stream: 1 started, 3 state, 1 stopped (reason 1), ...`, and its `stop` and
  buffer-release checks are `ok`.
- The last line is `RESULT: PASS`, and `exit=0`.

What a failure means:
- `exit=1` with `FAILED  not root`: you ran it without sudo.
- `exit=1` with `load kperf.framework: ...`: kperf could not be loaded (SIP, a macOS version the layouts were not
  checked on, or a missing framework). Report the text.
- `exit=1` with `setup stopped at ...`: setup failed and was torn down. Report the step and errno.
- `exit=4` with `SESSION TAKEN`: another tool took the session during the check. Not a code fault, but rerun
  with nothing else tracing.
- Any `FAILED` line in the sampling, pause or resume checks, or a `RESULT: FAIL`: a logic failure. Stop and report
  it. Do not change code.

## 3. Session in use (T1d, run 2; repeat for G1)

Terminal A, start a session holder. It exits by itself after 30 s:

    sudo perl -e 'alarm 30; exec @ARGV' fs_usage

Terminal B, within 30 s, while fs_usage is still running:

    sudo perl -e 'alarm 30; exec @ARGV' build/profiler-helper --selfcheck; echo "exit=$?"

What to check:
- The output has a line `SESSION IN USE: another tool (pid <fs_usage pid>) holds the system trace session (...
  returned EBUSY). Nothing was changed.`, followed by `Stop that tool ... and run again.`
- `exit=3`. Nothing else in the selfcheck ran, and there is no `RESULT:` line.
- fs_usage kept printing its output, so it was not disturbed.

After this, stop fs_usage with Ctrl-C in terminal A if it is still running, then run section 9.

What a failure means: `exit=0` or `exit=1` here means the session was not seen as held (fs_usage did not take
it, or the helper did not detect EBUSY). That is the session-in-use message missing from G1. Report it.

## 4. Launch as the user and attach: prof-dump run (T1g)

This is the T1g PERSON RUN. It repeats the run recorded on 2026-12-20 (section 1).

Terminal A, the helper. Sudo asks for your password (the helper is started with the target's launch identity from
`SUDO_UID`, so run it through sudo from your own user):

    sudo perl -e 'alarm 30; exec @ARGV' build/profiler-helper --once

Terminal B, within a second or two. If it says `cannot connect`, the helper is not yet listening. Start A again:

    perl -e 'alarm 30; exec @ARGV' build/prof-dump -s 3 -r 10000 -- build/spike_target; echo "exit=$?"

Terminal C, during the 3 s capture. The loop runs six times over 3 s and then stops:

    for i in 1 2 3 4 5 6; do ps -axo pid,ppid,uid,ruid,svuid,comm | grep -E 'spike_target|profiler-helper|prof-dump'; sleep 0.5; done

What to check:
- In C: the `spike_target` line shows uid 501, ruid 501 and svuid 501 (your uid). That is, the target did not
  run as root. The helper line shows uid 0. Use `id -u` to confirm your uid if it is not 501.
- In B, `== capture ==`: `target pid N, rate 10000 Hz, 3.00 s requested, ... stop reason 1`. Stop reason 1 means
  `requested`, the normal end at -s.
- `== modules seen ==`: a `build/spike_target` line, and `/usr/lib/dyld` listed (the exec-hold copy shows
  `[unloaded]`).
- The `on-cpu samples` count in `== user stacks ==` and the `got` figure in the `total on-cpu time ... predicts
  about N samples, got M` line are the same number. The 2026-12-20 run gave 34625 against 34711 predicted.
  Your figures should be close to that.
- `lost-event records: 0` and `truncated: 0`.
- `exit=0`.
- After B ends, there is no `spike_target` line in a fresh `ps` (section 9).

What a failure means:
- `exit=1` with `cannot connect`: the helper is not running, or not on the default socket
  (`/var/run/profiler/helper.501.sock`).
- `helper refused the start: status N`: the backend refused the launch. Report N.
- `the helper did not stop the capture`: the helper stalled. Check `ps`, then section 9.
- Target uid other than 501 or a `spike_target` run as root: this is a launch-identity fault. Stop and report.
- A large gap between `got` and `predicted`: a logic question for G1. Report the numbers.

## 5. G1: real capture against the spike (1 kHz and 10 kHz)

G1 is the person gate in `docs/SPEC_TASKS.md`. It compares a real capture with the figures in `docs/SPEC.md` 5.1.
Those figures are the reference:

- 1 kHz: 5,827 received against 5,816 predicted (ratio 1.002).
- 10 kHz: 58,470 received against 57,645 predicted (ratio 1.014).
- The `sin` path to `burn_sqrt` ratio is 3.3, against 3 by construction.
- The waiter thread was woken 838 times, 836 of them by the callback thread.
- The two expected wait stacks rank first: `__psynch_cvwait` under `waiter_thread`, and `__semwait_signal` under
  `usleep` under `callback_thread`, at about 5 ms per wait.
- Session in use: section 3.

Run each rate as its own pair of commands: section 4's helper and prof-dump, with the rate changed. Each run
starts a new helper.

1 kHz, terminal A then terminal B (the same as section 4, with -s 2 -r 1000):

    sudo perl -e 'alarm 30; exec @ARGV' build/profiler-helper --once
    perl -e 'alarm 30; exec @ARGV' build/prof-dump -s 2 -r 1000 -- build/spike_target > /tmp/g1_1k.txt 2>&1; echo "exit=$?"; cat /tmp/g1_1k.txt

10 kHz, terminal A then terminal B:

    sudo perl -e 'alarm 30; exec @ARGV' build/profiler-helper --once
    perl -e 'alarm 30; exec @ARGV' build/prof-dump -s 2 -r 10000 -- build/spike_target > /tmp/g1_10k.txt 2>&1; echo "exit=$?"; cat /tmp/g1_10k.txt

Run the terminal C ps loop from section 4 during each capture.

What to compare, per run:
- Received against predicted: the `total on-cpu time ... predicts about N samples, got M` line. Compare M with N
  and with the section 5.1 ratio above. The plan sets no tolerance. Report the two numbers and the ratio per run.
- The 3.3 ratio: `prof-dump` prints raw addresses and no per-function counts, so it cannot show this ratio.
  Report it as not checked by prof-dump. Read it from the spike's own report instead, or decide it is a gap.
- The wake-ups: in `== threads ==`, the waiter row has about 838 in `wakeups`, and its `woken most by` entry names
  the callback thread with about 836. The callback thread's tid is the `e.g. thread N` printed with the
  `usleep` / `__semwait_signal` stack in `== where threads waited ==`. Report the numbers for the waiter row.
- The two wait stacks: in `== where threads waited ==`, prof-dump prints raw addresses. Resolve the
  `spike_target` frames with the symbolizer, using the load address of `spike_target` from the
  `== modules seen ==` line for the target pid (the first column of the address range):

      build/prof-symcheck -l <spike_target base> build/spike_target <address> [<address> ...]

  `prof-symcheck` resolves `spike_target` frames (checked on this build: `waiter_thread (target.c:81)`,
  `burn_sqrt (target.c:39)`). Expect `__psynch_cvwait` under `waiter_thread`, and `__semwait_signal` under
  `usleep` under `callback_thread`. System-library frames may show only as `module+offset`. In that case
  compare them against the spike's named report `build/trace_1k.txt`, section `== where threads waited ==`.
- Known reference from the saved spike reports (not the new backend): the 1 kHz recording shows 2030 samples
  against 1729 predicted, from a main thread with 1733 samples over 1418.8 ms. The 10 kHz recording shows 23533
  against 23556 predicted. The 1 kHz figure is out of line with the 10 kHz one. Report what your 1 kHz run shows
  against this.
- The first row of `== where threads waited ==` in both saved reports is a 712,525,818 ms wait over 2 waits,
  with only `thread_start` in its stack. A wait cannot be longer than the capture (T1e). If a row like that shows
  up in your run, report it.
- The threads table also lists about 250 threads of other processes with on-CPU time and 0 samples (T1g note).
  Decide whether that is intended. This is an open item, not a failure.

What a failure means: any figure well off the section 5.1 reference, a missing wait stack, a wake-up count far from
838, or any of the above anomalies. Stop and report the numbers. The gate decision (continue, or fix first) is
yours, and the `G1` line in `docs/SPEC_TASKS.md` takes the numbers.

## 6. T1f optional runs (prof-dump, each with its own helper)

Each run needs its own `sudo perl -e 'alarm 30; exec @ARGV' build/profiler-helper --once` in terminal A, and the
prof-dump command in terminal B, with `-s` as shown. They are optional because T1f's done-when is met by the
decoder tests. Record what you see in `docs/SPEC_TASKS.md` T1f Notes.

6.1 (optional) The held child and exec, using the target itself:

    perl -e 'alarm 30; exec @ARGV' build/prof-dump -s 2 -- build/spike_target; echo "exit=$?"

Check: the held child's thread is created and exited at the exec, the exec shows the full path, three threads,
samples as in the T1c run.

6.2 (optional) A shell that starts the target as a background child:

    perl -e 'alarm 30; exec @ARGV' build/prof-dump -s 2 -- /bin/sh -c 'build/spike_target & wait'; echo "exit=$?"

Check: the child's `process created`, its threads and switches appear, and there are no child samples.
The helper SIGTERMs the shell, not the background `spike_target`, so the child keeps running. Kill it right after:

    pkill -x spike_target; sleep 1; ps -axo pid,ppid,uid,ruid,svuid,comm | grep spike_target

The grep must print nothing. If it still prints a line, kill that pid with `kill <pid>` (it is your process) and
report that the helper left it running.

6.3 (optional) A child that is set-id:

    perl -e 'alarm 30; exec @ARGV' build/prof-dump -s 2 -- /bin/sh -c 'sudo -n true; sleep 1'; echo "exit=$?"

Check: prof-dump prints `helper message (severity N, code 5)` on stderr, where code 5 is
`MESSAGE_SETID_EXCLUDED` for the sudo child's pid. The shell's capture goes on, and the run ends normally.
`sudo -n true` fails with no password prompt; that is expected. If sudo is set up without a password, the
message is still expected, since sudo is set-uid.

6.4 (optional) A program that exits at once:

    perl -e 'alarm 30; exec @ARGV' build/prof-dump -s 1 -- /usr/bin/true; echo "exit=$?"

Check: the run ends with `stop reason 2` (target exited), and no `MESSAGE_SETID_EXCLUDED` line appears.

## 7. T1b (optional, root-only paths of the fake helper)

Run these only if you want to confirm the helper's root checks. Each fake run uses no kernel tracing.

7.1 Refused as plain root (no SUDO_UID). Expect exit 2:

    sudo env -u SUDO_UID perl -e 'alarm 30; exec @ARGV' build/profiler-helper --fake --socket /var/run/profiler/x.sock --once; echo "exit=$?"

Check: `profiler-helper: running as root without --uid or a valid SUDO_UID` and `exit=2`.

7.2 Works under sudo from your user. The socket's parent directory must exist and be root-owned, and `--socket`
does not create it (the default path does). Create it once if it is missing, then check it is root:

    sudo mkdir -p /var/run/profiler && ls -ld /var/run/profiler

Terminal A:

    sudo perl -e 'alarm 30; exec @ARGV' build/profiler-helper --fake --socket /var/run/profiler/x.sock --once

Terminal B:

    perl -e 'alarm 30; exec @ARGV' build/prof-dump -S /var/run/profiler/x.sock -s 2 -- build/spike_target; echo "exit=$?"

Check: prof-dump prints the report with `stop reason 2` and `exit=0`. The fake target is not a process, so there
is nothing to kill. Run section 9 anyway.

## 8. R1 (optional): forced lost-events record

This probe resets any running kdebug session. Stop anything else that traces first: tailspin, `kperf_spike`,
Instruments, `fs_usage`. On this machine the system `tailspind` (root, not ours) was running when the agent checked,
and the agent did not touch it. Decide yourself whether to stop it.

Build and run, wrap mode (expect at least one lost record):

    cc -o /tmp/kdebug_lost tools/spike/kdebug_lost.c && sudo perl -e 'alarm 30; exec @ARGV' /tmp/kdebug_lost; echo "exit=$?"

Expected: a `LOST debugid 0x07020008 ...` line per lost record, and a last line `N events read, M lost records (mode: wrap)`
with M at least 1.

No-wrap mode (expect 0 lost records):

    sudo perl -e 'alarm 30; exec @ARGV' /tmp/kdebug_lost nowrap; echo "exit=$?"

Expected last line `... lost records (mode: nowrap)` with 0.

Clean up the session the probe leaves, in any case:

    sudo perl -e 'alarm 30; exec @ARGV' /tmp/kdebug_lost cleanup; echo "exit=$?"

What a failure means: no lost record in wrap mode, or any in nowrap mode, means the lost-events id or the buffer
size differs from what R1 expects. Report it; do not change the probe. If a probe is killed by the alarm,
run the cleanup step.

R2 is skipped in this runbook.

## 9. Leftover check (after every section)

Run this after each section and after any failure:

    ps -axo pid,ppid,uid,ruid,svuid,comm | grep -E 'spike_target|profiler-helper|prof-dump|prof_tests|resolver_tsan|dsymutil|atos|fs_usage|kdebug_lost|prof-symcheck'

The expected result is no lines. The grep itself shows as `grep` and is not a leftover. Any other line is a
leftover. Kill it with `kill <pid>` if it is yours (use `sudo kill <pid>` for a root process such as the helper
or fs_usage). Report anything you could not kill. Do not kill `tailspind` (system, root).
