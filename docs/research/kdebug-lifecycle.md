# kdebug process and thread lifecycle events

Source: xnu tag `xnu-12377.121.6` (github.com/apple-oss-distributions/xnu, cloned to /tmp/xnu/src), paths
below are relative to it. Ids checked against the SDK `<sys/kdebug.h>` with `tools/spike/kdebug_ids.c`.
Every `kd_buf` has `arg5` = tid of the logging thread (`kernel_debug`, kdebug.c:900), except the `*_IST1`
calls, which pass arg5 explicitly (kdebug.c:908).

## 1. Answer

The stream carries thread and process lifecycle, but not "fork" as one event. A child is recognised by a
`NEWTHREAD` whose logging thread (arg5) belongs to a tracked pid and whose pid (arg2) is unknown: the
logger is the parent's thread, because the child task is built inside fork/posix_spawn on the caller.
Parent pid = pid of that thread. The kernel supplies exit status (wait-status encoded) and a per-process
unique id. It does not supply a set-id marker, a waker pid, or a pid on scheduler events; those come from a
thread-to-pid table. exec makes a new thread with a new tid and kills the old threads.

## 2. Events (id = full debugid with the low 2 function bits clear)

| Event | id | args (arg1..arg4) | Source |
|---|---|---|---|
| NEWTHREAD | 0x07000004 | new tid, pid of owning process, 1 if exec-copy else 0, process unique id (0 if no proc) | osfmk/kern/thread.c:1535-1556 (`kdbg_trace_data` kdebug.c:1506) |
| STRING_NEWTHREAD | 0x07010004 | process name, 32 bytes in the four args (`proc_best_name`, NUL padded, may lack NUL) | thread.c:1558; kdebug.c:1522 |
| THREAD_TERMINATE | 0x0700000c | arg1 = dying tid. arg5 must NOT be used: `thread_terminate_enqueue` (thread.c:1113) is called from `thread_dispatch` (sched_prim.c:~3748) after the switch, so arg5 is the next thread on that CPU | thread.c:1113 |
| THREAD_TERMINATE_PID | 0x07000010 | pid, unique id; arg5 = dying tid. Not emitted for an exec-copy task or one without a proc | thread.c:528-535 |
| THREADNAME / _PREV | 0x07010010 / 0x07010014 | name text, 4 words per event; arg5 = tid | kdebug.c:1021-1055 |
| EXEC | 0x07000008 | pid, fsid, fileid, 0; arg5 = NEW main thread tid | kern_exec.c:2799 (IST1) |
| STRING_EXEC | 0x07010008 | new process name (32 bytes); arg5 = new tid | kern_exec.c:2804 |
| PROC_EXIT | 0x04010004 | START: pid, exit status; END: same | kern_exit.c:2353-2357, 2771, 2796 |
| STRING_PROC_EXIT | 0x0701000c | process name (32 bytes); logged by the last thread, before proc_exit | thread.c:561-568 |
| BSD_PROC_EXEC | 0x0401000c | pid, task meta flags (translated 0x1, hardened heap 0x2, MTE bits) | kern_exec.c:5552; kcdata.h:726 |
| LOST_EVENTS | 0x07020008 | arg1 = 1 if a per-CPU gap (cpuid = cpu that lost) else 0 (wrap, cpuid 0); timestamp = oldest valid time | kdebug.c:2531-2556; also kdebug.c:1137 (early buffer, arg1 1) |
| PAST_EVENTS / RETROGRADE | 0x07020018 / 0x07020014 | arg1 = latest past timestamp / event id | kdebug.c:2581, 2613 |
| syscall END | 0x040c0000 + code*4, DBG_FUNC_END | errno, rval0, rval1, **pid of the calling process** | bsd/dev/arm/systemcalls.c:223 |

Syscall events: fork code 2 (0x040c0008), execve 59, vfork 66, posix_spawn 244 (0x040c03d0)
(bsd/kern/syscalls.master). Fork has no event of its own; the parent's fork/posix_spawn END has rval0 =
child pid on success. Thread name text: 64-byte limit (`SIMPLE_STR_LEN`, kdebug.c:1017), so at most 2
events; first has DBG_FUNC_START, last DBG_FUNC_END (a short name has both). Names are traced only when a
thread renames itself (kern_sysctl.c:447-455, proc_info.c:1020-1034); renaming another thread, or the
name a thread starts with, is not traced. `_PREV` precedes the new name when one existed; thread death also
logs `_PREV` (thread.c:~513). Exit status (arg2) is the BSD wait status: `exit(n)` = n<<8, death by signal
= signo (| 0x80 core) (`W_EXITCODE`, bsd/sys/wait.h:158; set at kern_exit.c:1753).

## 3. Recognising a child, and exec

- fork/posix_spawn: `fork_create_child` (bsd/kern/kern_fork.c:442-520) sets the child proc on the task
  (line 493) before `main_thread_create_waiting` (513), so NEWTHREAD carries the child pid and runs on the
  parent's thread. Rule: NEWTHREAD, arg3 = 0, arg2 != 0 (`kdbg_trace_data` writes pid 0 when there is no
  proc, kdebug.c:1506; kernel_task threads), pid(arg5) tracked, arg2 not tracked -> candidate child, parent =
  pid(arg5). A tracked thread that makes a thread in a foreign task through a task port also looks like
  this (foreign pid, arg3 = 0). Chosen disambiguation: a real child has a unique id (arg4) never seen
  before and a pid with no live threads; a thread made in an existing foreign task carries that task's
  known unique id (or the pid is in the seeded map). This needs no syscall events. (Alternative, rejected:
  match the parent's fork/posix_spawn END rval0, which needs DBG_BSD_EXCP_SC.) Children are keyed by
  (pid, unique id): pids are reused, unique ids are not (kern_fork.c:982).
- vfork: syscalls.master:120-124 lists vfork only under `CONFIG_VFORK`, and kern_fork.c has no `vfork()`
  body (only comments, 427, 1165). Whether this OS reaches `fork1` through vfork is NOT VERIFIED; treat
  it as fork if it appears (a vfork child shares the parent's address space until exec).
- Plain posix_spawn (no SETEXEC): `fork1` is called once (kern_exec.c:4782), `spawn_no_exec = TRUE` (4820),
  and `exec_mach_imgact` then runs on that same new thread (`imgp->ip_new_thread`, ~2059). There is NO
  second exec-copy NEWTHREAD, and the first thread does run the new image. Stream: one NEWTHREAD (arg3 = 0,
  child pid, logged on the parent's thread), then EXEC (kern_exec.c:2799) with arg5 = that child tid.
  BSD_PROC_EXEC (5550) is emitted only when `!spawn_no_exec`, so it is ABSENT for plain spawn.
- POSIX_SPAWN_SETEXEC spawn: the branch at kern_exec.c:4831 (`cloneproc(CLONEPROC_EXEC)`), behaves like
  execve below (exec-copy NEWTHREAD arg3 = 1, new tid).
- execve (`__mac_execve`): `cloneproc(CLONEPROC_EXEC)` at kern_exec.c:6095 builds a new proc/task/thread,
  swapped in by `proc_exec_switch_task` after image activation. pid and unique id unchanged
  (kern_fork.c:996-999). The new thread's NEWTHREAD has arg3 = 1, is logged on the OLD thread (arg5 = old
  tid), and EXEC arg5 = new tid. BSD_PROC_EXEC is emitted (spawn_no_exec false).
  - Other threads end: `task_terminate_internal(old_task)` (kern_exec.c:6347) terminates the old task.
    Every old thread, including the caller, logs THREAD_TERMINATE and TERMINATE_PID (old task is not an exec
    copy) AFTER EXEC, with the SAME pid. These late events must be swallowed (keyed by old tids), not
    attributed to the new image. Key thread liveness by tid, never by pid.
  - The calling thread does not keep its tid. Decision: option a (sec 6).
  - The old proc becomes a "shadow" (`P_REF_SHADOW` first set at kern_fork.c:1004 on the new proc, moved to the old proc at kern_exec.c:5912-5913; `proc_is_shadow`, kern_exit.c:2714)
    and exits through `proc_exit`: STRING_PROC_EXIT and PROC_EXIT START/END with the SAME pid and a status
    that is meaningless. Not a process exit. Rule: PROC_EXIT counts only when no live (post-exec) thread of
    the pid remains. NOT VERIFIED on a running kernel (see 5).
- Failed exec: `__mac_execve` calls `cloneproc` (6095) BEFORE `exec_activate_image`, so ENOENT/ENOEXEC
  happen after the exec-copy task and thread exist; on failure `task_terminate_internal(new_task)` runs
  (kern_exec.c:6326). That thread logged NEWTHREAD arg3 = 1, never gets THREAD_TERMINATE_PID (thread.c:528
  skips exec-copy tasks) but does get THREAD_TERMINATE (arg1 = tid). Its shadow proc likely also logs
  STRING_PROC_EXIT/PROC_EXIT with the target's pid (source reading only; status meaningless). `execvp` PATH
  misses do this constantly. Rule: hold an arg3 = 1 NEWTHREAD as pending; promote when EXEC arrives with
  arg5 = that tid; drop silently on THREAD_TERMINATE(arg1 = tid) if no EXEC came; end thread liveness on
  THREAD_TERMINATE arg1 (or TERMINATE_PID, whichever comes first), not TERMINATE_PID alone.
- Module map: spawn and fork look alike at creation, so always copy the parent's map at PROCESS_CREATED
  and clear it at EXEC (a forked child shares the parent's address space until exec).
- Set-id: no event. No kdebug call in kern_prot.c; EXEC and BSD_PROC_EXEC carry no credentials (only fsid,
  fileid, meta flags). `setuid` etc. appear only as syscall events and say nothing about exec of a set-id
  file. The backend must read credentials after the fact (proc_pidinfo `PROC_PIDT_SHORTBSDINFO`, uid vs ruid; unchecked
  here) and fail closed: a set-id process is never traced. Expect a race for a child that has already run.
- Pre-existing threads: no events. At enable, `KERN_KDENABLE` calls `_threadmap_init` (kdebug.c:~2955) and
  `KERN_KDREADCURTHRMAP` / `KERN_KDTHRMAP` return `kd_threadmap {u64 thread; int valid /* pid */; char
  command[20]}` (bsd/sys/kdebug_private.h:478-488, `_resolve_threads` kdebug.c:1683). The spike does not use
  it. Use `KERN_KDTHRMAP`: its snapshot is taken inside `KERN_KDENABLE` (kdebug.c:~2954), so it is consistent
  with the start of the stream, but it can be read ONCE only (`kdbg_copyout_thread_map` clears it,
  kdebug.c:2145-2168; EINVAL if the buffer is smaller than kd_mapcount*sizeof(kd_threadmap)): get the size
  first from `KERN_KDGETBUF` (nkdthreads). The seed has no unique ids; `KERN_KDREADCURTHRMAP` re-walks live and races. Kernel threads are entered
  with valid = 1 (kdebug.c:~1669-1679, `_resolve_kernel_task`), which collides with launchd pid 1: map
  command == "kernel_task" to pid 0. The decoder ignores terminate events for unknown tids (do not count
  them). Pre-existing threads have no creation events and no names; at-attach thread names need a
  `proc_pidinfo` thread-info query.

## 4. The four open points

- Exit status: yes, PROC_EXIT arg2 (wait status), for the real exit.
- Thread's process pid: not in scheduler events (`MACH_SCHED`/`STACK_HANDOFF` args are tids and priority).
  Maintain tid -> pid from NEWTHREAD, TERMINATE_PID, the thread map and EXEC (the syscall END pid, arg4, is not used: EXCP_SC is not captured, see 6).
  kperf `PERF_TI_DATA` (thread_samplers.c:121; id from kperf/buffer.h:61) has pid, tid, but only with the thinfo
  sampler, which the spike does not enable.
- Waker pid: not in `MAKE_RUNNABLE` (args: woken tid, sched_pri, wait_result, run bucket;
  osfmk/kern/sched_prim.c:1000). The waker is arg5 (logging thread; in interrupt context it is the
  interrupted thread, so it is not the waker); its pid comes from the table above. Threads of other
  processes created before capture started are in the thread map only if it was read; otherwise unknown
  (the session's "external waker" hook).
- Lost events: id 0x07020008, `DBG_TRACE/DBG_TRACE_INFO` code 2 (kdebug.h:1129). Synthesised at read
  time, so the typefilter does not hide it. Emitted only when wrapping is allowed (default); with
  `KDBG_NOWRAP` (0x0002) events are dropped silently and the record is NOT emitted (kdebug.c:2534, 2552).
  Treat it as "a gap before this timestamp, any thread": discard in-flight stacks for all threads.

## 5. Verified, not verified

This machine runs xnu-13432.1.9 (macOS 27.0.1); source read was xnu-12377.121.6, so every layout is a
source-version claim. Verified on this machine: ids and macros, `/tmp/kdebug_ids` (output matches `bsd/kern/trace_codes` lines
1776-1791, 1386-1390). Source reading only for all layouts; no root, so no live stream.

Not verified, run as root:
1. WARNING: the probe's first `KERN_KDREMOVE` resets any running ktrace session (tailspin, kperf_spike,
   Instruments). Recovery: restart the interrupted tool, or if a session is left running,
   `sudo /tmp/kdebug_lost cleanup` (does only KDREMOVE; `sudo sysctl` has no equivalent). ktrace outlives its owner
   (kern_ktrace.c:37-38), so the probe removes on every exit path and on SIGINT.
   `cc -o /tmp/kdebug_lost tools/spike/kdebug_lost.c && sudo /tmp/kdebug_lost` generates load (tight
   getppid loop, 2 s; getpid() is cached in user space by libsyscall, arm64 __getpid.s:159-170, and logs nothing) -> expect `LOST debugid 0x07020008 ... arg1 0 or 1` and `lost records >= 1`.
   `sudo /tmp/kdebug_lost nowrap` -> expect 0 lost records. 0 lost in wrap mode with the load running
   refutes sec 4; 0 on an idle machine or without load proves nothing (SETBUF 4096 is rounded up to
   at least (kdebug cpus + 16)*4*2048 events, 16 = EXTRA_COPROC_COUNT from KERN_KDSETUP, kdebug.c:468, 2969, 542-548).
2. Exec behaviour: capture the filter in 6, run (a) `posix_spawn` of a threaded program: count NEWTHREADs
   (expect 1, then EXEC with arg5 = its tid, no BSD_PROC_EXEC); (b) a POSIX_SPAWN_SETEXEC spawn (expect an
   arg3 = 1 NEWTHREAD, new tid, BSD_PROC_EXEC); (c) `sh -c 'exec /usr/bin/true'` (new tid at exec,
   old-thread TERMINATEs with the same pid after EXEC, shadow-proc PROC_EXIT); (d) a failed execve
   (`execv("/nonexistent")` in a child): expect arg3 = 1 NEWTHREAD, no EXEC, THREAD_TERMINATE arg1 = that
   tid, no TERMINATE_PID, possibly shadow PROC_EXIT; (e) check that arg5 of THREAD_TERMINATE is not arg1.
3. Kernel version differs from the source tag (see top); vfork reach of fork1 (sec 3) unverified.

## 6. Recommended implementation

Backend-private decoder (src/capture/macos/, about 300 lines): tid -> (pid, unique id) hash in an arena,
seeded from `KERN_KDTHRMAP` (kernel_task -> pid 0). One definite typefilter for the backend, class/subclass pairs:
(DBG_TRACE, DBG_TRACE_DATA), (DBG_TRACE, DBG_TRACE_STRING), (DBG_TRACE, DBG_TRACE_INFO),
(DBG_BSD, DBG_BSD_PROC). DBG_BSD_EXCP_SC is NOT included: it costs two events per syscall for every process.
Sec 4's "syscall END arg4 gives tid -> pid" is therefore dropped; tid -> pid comes from NEWTHREAD, the seeded
map, and EXEC. Children are confirmed by an unseen unique id (sec 3), not by the fork END rval0. (Add the
EXCP_SC subclass only for a diagnostic run.)
Decoder rules: PROCESS_CREATED when NEWTHREAD has arg3 = 0, arg2 != 0, pid(arg5) tracked, arg2 not a
tracked pid, the pid has no live threads, and the unique id (arg4) is unseen (the KDTHRMAP seed has no
unique ids, so a shorter rule misfires on attach); parent = pid(arg5); copy the parent's module map.
arg3 = 1 NEWTHREADs are held pending, dropped on THREAD_TERMINATE arg1 = tid. At EXEC (rename from
STRING_EXEC): if arg5 is a pending arg3 = 1 tid (execve/SETEXEC), emit THREAD_EXITED for every live tid of
the pid including the caller, then THREAD_CREATED for the promoted tid; if arg5 is already a live thread
of the pid (plain posix_spawn), emit PROCESS_EXEC only, no thread changes. Both clear the module map.
THREAD_EXITED from THREAD_TERMINATE arg1 (TERMINATE_PID is a duplicate, ignore); terminates for unknown
tids and late old-image terminates after EXEC are swallowed; THREAD_NAMED by assembling chunks per tid;
PROCESS_EXITED from PROC_EXIT END when no live threads remain; LOST from 0x07020008. Test list: fork,
plain spawn, SETEXEC spawn, execve with threads, FAILED execve (pending dropped, no exit), exit, rename,
loss, task-port thread, kernel thread terminate; recorded kd_buf arrays.

DECISION (made, option a): the calling thread gets a new tid at exec; the backend emits THREAD_EXITED(old)
+ THREAD_CREATED(new), as in the EXEC rule above. It matches the kernel and keeps tid unique per thread
lifetime. An earlier draft of the event stream let the calling thread survive exec; that is superseded.

## Outcome

Built in the backend decoder (`src/capture/macos/decode.c`). The child, failed-exec, rename and exit rules are
tested only with hand-built records: neither recorded trace has a child, a failed exec, a thread rename or a process
exit.

Lost events: a launched target's thread whose creation records fall in a lost-events gap is not recognised for the
rest of the capture, because thread membership is learned from exec and new-thread records (`test_after_lost`).
Re-reading the kernel's thread map after each loss would fix it; not built (v1 limit). The detector itself has fired
on real hardware (a forced loss in the selftest, macOS 27.0.1).

Followed children get lifecycle events but no stacks: kperf's sampling filter is one pid per action
(`kperf_action_filter_set_by_pid`, -1 = all), with no pid-set or task-group filter, and at most 8 timers. Stacks for
children would need a filter of -1 (all processes) with the decoder dropping samples of untraced threads (it already
counts these as `samples_filtered`), at a kernel buffer and overhead cost that was never measured.
