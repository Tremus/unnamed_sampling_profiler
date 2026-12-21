# Sampling profiler v1: task checklist

Plan: [SPEC.md](SPEC.md). If this checklist and the plan disagree, the plan wins; fix the checklist.

## How to read this list

- Each task is done by one agent with fresh context. The agent knows only its task entry, the plan
  sections it cites, and the Notes of the tasks it Needs.
- **Needs**: task ids that must be ticked first.
- **PARALLEL**: may run at the same time as the tasks named. "shares `file`" means two parallel tasks
  edit that file: run them in separate worktrees or one after the other.
- **Agent**: a type in `.claude/agents/`: `implementer` (Sonnet), `systems` (Opus), `ui` (Sonnet),
  `researcher` (Sonnet, writes a report), `build-fixer` (Haiku), `reviewer` (Opus, read-only).
- **PERSON RUN**: the check needs root, which agents do not have. The agent prepares the command; the
  person runs it and pastes the output.
- **GATE**: stop. The person decides whether and how to continue.
- **Notes**: empty until the task is done. The orchestrator fills it from the agent's report (new
  names, moved anchors, decisions). Later tasks rely on it.

Build and test commands, once T0a has landed (every code task builds all targets and runs the tests):

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug && cmake --build build -j8
ctest --test-dir build --output-on-failure
```

Paths under `src/` below are the intended layout. T0a creates it; where a task's Notes give a different
name, the Notes win.

## Decisions on the plan's open questions (§8)

Confirmed by the person on 2026-12-19 and recorded in plan §8:

1. Disassembly view and frames-from-a-function stay on the roadmap. No tasks here.
2. User stacks only.
3. A very long session stops cleanly with a message when address space runs out, as §4.3 says.
4. During development the person starts the helper by hand with `sudo`. Installing it properly (§8 item 1)
   is phase 5, behind gate G2.

---

## Phase 0: foundations

Behaviour: none yet. Ends with an empty window, a helper that does nothing, and the interfaces every
later phase builds against written into the plan.

- [x] **T0a. Build system, source layout and CLAUDE.md.**
  Goal: a top-level CMake build with targets `profiler` (GUI, opens an empty CUI window),
  `profiler-helper` (prints usage), `prof_tests` (one passing test, run by ctest), `kperf_spike` and
  `spike_target`. Create `src/{base,capture,helper,ipc,session,symbols,ui}`, `tests/`. Write a short
  root `CLAUDE.md`: the build commands, the layout, and the project rules from §2 (C99, arenas, no
  platform types above the backend, never edit `modules/CUI`). Fix the stale path in the spike's
  header comment (`spike/kperf_spike.c`).
  Context: plan §2, §4.1; `modules/CUI/docs/integration.md`; `modules/CUI/examples/hello.c`;
  `tools/spike/kperf_spike.c` "Build:" comment.
  Done when: both commands above succeed from a clean `build/`; `build/profiler` opens a window and
  exits cleanly; `git status` shows `modules/CUI` unmodified.
  Needs: none.
  Agent: implementer.
  Notes: Reviewed, passed. Files: `CMakeLists.txt`, `CLAUDE.md`, `src/ui/main.c` (empty CUI window),
  `src/helper/main.c` (usage, exit 2), `tests/test_main.c` (`CHECK` macro, one test). Empty dirs under
  `src/` hold `.gitkeep`. All executables land in `build/` (so `build/kperf_spike` etc. work as written).
  CUI is added with `add_subdirectory(modules/CUI)`, examples and tests off. Spike targets are macOS only;
  `spike_target` is `-O1 -fno-inline`; flags are `-Wall -Wextra`, no `-Werror`. `kperf_spike` is built
  with the Debug flags, not the `-O2` in its header comment. `tools/spike/target.c` header comment was
  also fixed. OPEN: the window closing cleanly was not checked by anyone; the person should close
  `build/profiler` by hand once.

- [x] **T0b. Arena module (§4.3).**
  Goal: `src/base/arena.{h,c}`: reserve/commit arena lifted from the spike, plus chaining a further
  reservation when a "nearly full" check fires, and reset (for "clear"). Pointers stay valid after a
  chain. Push returns NULL only when address space cannot be reserved.
  Context: plan §4.3 "Growth"; `tools/spike/kperf_spike.c` `arena_init`, `arena_push`,
  `arena_nearly_full`, `ARENA_COMMIT_STEP`.
  Done when: tests in `prof_tests` cover commit growth, chaining with a small reserve, pointer
  stability across a chain, reset, and reserve failure; build and ctest pass.
  Needs: T0a. **PARALLEL** with T0c.
  Agent: implementer.
  Notes: Reviewed, passed (after two fix rounds). `src/base/arena.{h,c}`, include as `"base/arena.h"`.
  `Arena` (fields `first`, `cur`, `reserve`, `used`, `blocks`); `bool arena_init(Arena*, size_t reserve)`;
  `void *arena_push(Arena*, size_t)` (8-byte aligned); `bool arena_nearly_full(const Arena*)` (current
  block past 75%); `bool arena_chain(Arena*)` (reserve the next block now, no-op if one is chained);
  `size_t arena_committed(const Arena*)`; `void arena_reset(Arena*)` (frees chained blocks, keeps first
  block's pages, does not zero); `void arena_release(Arena*)`; `ARENA_COMMIT_STEP` = 16 MB.
  Rules for users: single-threaded (push, nearly_full, chain on the pushing thread; other threads only
  read memory already returned). Chained blocks are NOT one flat array: separate pushes are contiguous
  only inside one block, so code that indexes `arena.base` like the spike did must keep per-block
  storage or stay in one block (matters for T0d and T2a). A push bigger than the reserve gets its own
  block, linked ahead of any spare. `arena_push` also returns NULL when committing pages fails. Leftover
  space in a full block is skipped and not counted in `used`. The Windows `VirtualAlloc` path is
  untested. `prof_tests` compiles `src/base/arena.c` directly (line in `CMakeLists.txt`).

- [x] **T0c. Interface: event stream, backend and helper protocol (new plan §4.6).**
  Goal: write `src/capture/events.h` (the platform-neutral events of §4.2, fixed-layout structs with
  a framing header, times in nanoseconds) and `src/capture/backend.h` (start launch/attach, pause,
  resume, set rate, stop, poll events). A sample carries the raw frame addresses and the link
  register (§5.4.1); a wake-up carries an "in interrupt" flag (§5.4.7); module events carry a time
  (§5.4.5). Define the GUI-to-helper commands and the socket framing. Add all of it to the plan as
  §4.6. Headers only, no implementation.
  Context: plan §4.1, §4.2, §5.2, §5.4 items 1, 5, 7; spike `Sample` struct and `handle_event` for
  what the kernel actually supplies.
  Done when: the headers compile in a test that includes them from a file with no platform includes;
  `grep -riE 'kperf|kdebug|kd_buf' src/capture/*.h` finds nothing; plan §4.6 exists and lists every
  event of §4.2.
  Needs: T0a. **PARALLEL** with T0b.
  Agent: systems.
  Notes: Reviewed, passed (after one fix round). Plan §4.6 written. Files: `src/capture/events.h`,
  `src/capture/backend.h`, and (not in the original brief) `src/ipc/protocol.h` for commands and socket
  framing, since CLAUDE.md puts helper-GUI commands in `src/ipc/`. Test: `tests/test_capture_headers.c`
  (`test_capture_headers()` returns its failure count; called from `tests/test_main.c`).
  Framing: 8-byte `RecordHeader` {u32 size (multiple of 8, zero pad, max `RECORD_SIZE_MAX` 256 KiB),
  u16 type, u16 reserved=0}; machine byte order; explicit padding, compile-time size checks. Type
  ranges: events 0x0001-0x00ff, replies 0x0100-0x01ff, commands 0x0200-0x02ff. `PROTOCOL_VERSION` 1.
  Events (`EventType`): SAMPLE, CONTEXT_SWITCH, WAKEUP, PROCESS_CREATED/EXEC/EXITED,
  THREAD_CREATED/NAMED/EXITED, MODULE_LOADED/UNLOADED (struct `EventModule`), LOST, CAPTURE_STARTED/STATE/
  STOPPED, MESSAGE. Structs `EventSample` etc. Limits: 256 frames, path 4096, thread name 64, message
  1024, launch args/env 4096 each, rate 10 Hz-10 kHz (1 kHz default; the 10 Hz floor is new, recorded in
  §4.6). `CaptureFlags`: `CAPTURE_WAIT_STACKS` 1, `CAPTURE_FOLLOW_CHILDREN` 2, `CAPTURE_FLAGS_ALL`;
  other bits get `BACKEND_ERR_INVALID`. `CaptureMode` (backend-set): LAUNCHED 1, ATTACHED 2.
  Backend: `Backend` with `const BackendOps *ops` {name, launch, attach, pause, resume, set_rate, stop,
  poll, destroy}; `Backend *backend_create_native(BackendStatus *)`; one capture per instance, one
  driving thread; `poll` needs a buffer of at least `RECORD_SIZE_MAX`. Commands: HELLO, LAUNCH, ATTACH,
  PAUSE, RESUME, SET_RATE, STOP, each gets one `PROTO_REPLY` {seq, status, pid} before the events it
  causes; no clear command (GUI-side). Socket: `/var/run/profiler/helper.<uid>.sock` (`SOCKET_DIR`),
  directory made by the helper as root 0755 (refuse symlink, wrong owner, others-writable), socket owned
  by the user 0600. Launch uid/gid come from peer credentials, never the command. Attach and follow
  require real, effective and saved uid = user and not set-id tainted; a set-id exec by target or child
  is excluded with `MESSAGE_SETID_EXCLUDED`, and for the target the capture stops (`STOP_SETID`).
  Framing error closes the connection; bad values in a well-framed command get an error reply.
  Semantics: times are monotonic ns; `time_ns` never decreases across the whole stream (helper `EVENT_LOST`
  gets the time of the last forwarded event; STATE/STOPPED get the call time, never less than the last
  event; at-attach threads/modules carry the capture start time right after `EVENT_CAPTURE_STARTED`
  with `MODULE_AT_START`). A wait sample's `time_ns` is when the thread came back on CPU, so the wait
  began at `time_ns - wait_ns`; a thread's first wait is sent with `SAMPLE_WAIT_UNKNOWN`, `wait_ns` 0.
  Frames leaf first, pointer-auth stripped, `lr` separate. `waker_pid`/`waker_tid` sent when known, 0 =
  unknown only; wakers outside the target get no name events (the GUI looks up the name itself).
  Preemption = `SWITCH_PREEMPTED`. Process name = exec path; exec is a process event; on execve/SETEXEC the
  backend first sends THREAD_EXITED for every thread of the process INCLUDING the caller, then THREAD_CREATED
  for the new tid (R1 decision; plain posix_spawn sends PROCESS_EXEC only); its modules end at the exec time with no
  unload events. Back-pressure drops only samples, switches and wake-ups, then `EVENT_LOST` with
  `LOST_IN_HELPER`. Session in use = `EVENT_MESSAGE` `MESSAGE_SESSION_IN_USE` (`STOP_TAKEN` mid-capture).
  Module events: 16-byte UUID with `MODULE_UUID_KNOWN`, base, size, path may be empty. Names are
  PascalCase types; message codes are `MESSAGE_*` (not `MSG_*`, which clashes with socket headers).
  Unverified: macOS may not supply exit status, waker pid or the interrupt marker (R1, R2 decide).
  For T1d/T1e: the capture-state and stopped events must wait until all buffered kernel events timed
  before the call are queued; a decoder must hold newer records back until the oldest unfinished stack
  completes. For T1f/T1g: the set-id check must fail closed (if the new process's credentials cannot be
  read, exclude it); needs a root process-info query. R1 found: exec ends all other threads and the caller
  gets a new tid; the stream shows no set-id event.
  Added later (T0d review): flag `MODULE_SHARED_CACHE` 0x0004 in `events.h` for the whole cache region
  (once per process); backend rule in §4.6: one process's module events are sent in dyld load order,
  dyld state.loaded order (main not guaranteed first), the cache region at its first image's position, at-attach modules in load
  order too. T1h implements and tests this.

- [x] **T0d. Interface: session store and queries (new plan §4.7).**
  Goal: write `src/session/session.h`: the sample store layout (samples, deduplicated call-tree
  nodes, thread and process tables, per-thread run/wait/preempted intervals, wake-ups, time-aware
  module map), the query struct (time range; thread, process and module filters; on-CPU or waiting),
  and the aggregate results the views read (call tree, function table with callers and callees,
  flame chart spans, wait table, timeline lanes, CPU usage series). State the threading model: which
  thread appends, how the UI reads while capture runs, how a worker rebuild is swapped in. Add it to
  the plan as §4.7. Header only.
  Context: plan §3.3, §3.4, §4.3, §4.4, §4.6 (from T0c); `src/base/arena.h`.
  Done when: header compiles; plan §4.7 exists and every view in the §3.3 table names the result it
  reads.
  Needs: T0b, T0c. **PARALLEL** with T0e (shares `docs/SPEC.md`).
  Agent: systems.
  Notes: Reviewed, passed (after four fix rounds). `src/session/session.h`, `src/base/atomic.h`
  (`atomic_{load_acquire,store_release}_{u32,u64,ptr}`, `atomic_exchange_ptr`; GCC/Clang builtins; MSVC
  paths never compiled), plan §4.7, test `tests/test_session_header.c`. Names: `Session`, `SessionEnv`
  (hooks: process-name lookup for external wakers, `capture_id` for `SymModuleDesc.epoch`),
  `SessionSnapshot`, `SegArray` (`seg_init/at/count/push/publish`; chunked, since chained arena blocks are
  not flat), records `SessionProcess/Thread/Transition/Module/Node/CpuSample/WaitSample/Wakeup/Mark/Lost/
  Message/WaitBlock/MapChange`, `SessionQuery` (+ `QUERY_*`, `QueryMode`; filters by `SymModule` id),
  results `AggProfile` (call tree, functions, caller/callee, aggregated flame), `AggWaits`, `AggChart`,
  `AggTimeline` (+ CPU series), `AggSource`; support `AggFuncKey` (40 bytes, memcmp-comparable, uses
  `SymLookup.module`/`SymRange.module`/`resolve_import` answers), `AggResolver` (`frames` takes an
  `AggFrameRef`, `is_system`, 64-bit `generation`), `AggCancel`, `AggSlot`. Builders
  `agg_{profile,waits,chart,source}_{create,fold,release}`, `agg_timeline_build/release` (result struct is
  the first push of its own arena; release copies the `Arena` out). Declared, not implemented:
  `session_init(const SessionEnv*)`, `_release`, `_ingest`, `_publish`, `_clear`, `session_module_loaded/
  _unloaded/_ended (session_modules_end)/_find`. Threading: one ingest thread writes everything and lives
  until `session_release`; it wakes at least every `SESSION_WAKE_MS` (50 ms) and publishes (running a
  pending clear); `quit_request` + join + release is the shutdown order; readers take no locks and
  ignore elements with `time_ns >= snap.time_ns`; published records are immutable except atomic fields,
  which are release-stored after what they point to (readers may see an index at or above the snapshot
  count). `session_clear`: UI cancels workers, calls symbols `trim`, requests clear, rebuilds after the
  epoch advances; modules and tables survive clear, the data arena is reset. Fold stops at the first
  sample at or after `published_ns` and records that index in `h.folded`; closed past ranges keep
  folding while capture runs. Stub folding: key = (process, `session_map_version(process, frame time)`,
  stub image, `func_start`); ingest appends a `SessionMapChange` per process after each module load,
  unload and `session_modules_end`. Module events must arrive in dyld load order (a backend rule added to
  §4.6 and `events.h`). New flag `MODULE_SHARED_CACHE` 0x0004 in `events.h` (whole cache region, once per
  process): register it with `SYM_DESC_SHARED_CACHE` and set `SESSION_MODULE_CACHE_REGION`. DECISION
  CONFIRMED BY THE PERSON (2026-12-20, "go with the default"): a wait counts when it overlaps the query range, weighted by the
  overlap, once per wait; in-progress waits stay out (recorded in §4.7; T2e builds on it). Name search
  keeps whole samples whose stack matches (T2f may refine and must then update §4.7). Functions with no
  self time expand callers through caller edges. For T2a/T2b: initialise each process's `map_changes`
  before publishing the process; T2c resets ingest-private per-thread state on clear; an unload that
  matches no module should add no map change. T2g: after each clear every open session regroups.

- [x] **T0e. Interface: symbols (new plan §4.8).**
  Goal: write `src/symbols/symbols.h`: register a module (path, UUID, address range), ask for the
  name, module, source line and inlined frames of an address without blocking (returns "pending" and
  a `module+0x1234` text), a generation counter that changes when new names arrive, add a dSYM search
  path and re-resolve, and "function start for address" for stripped binaries. Add it to the plan
  as §4.8. Header only.
  Context: plan §3.5, §5.4 items 6 and 8, §4.6 (from T0c).
  Done when: header compiles; plan §4.8 exists and covers each bullet of §3.5.
  Needs: T0c. **PARALLEL** with T0d (shares `docs/SPEC.md`).
  Agent: systems.
  Notes: Reviewed, passed (after four fix rounds). `src/symbols/symbols.h`, plan §4.8, test
  `tests/test_symbols_header.c` (`test_symbols_header()`, uses a fake `SymbolsOps`). Pluggable like
  `Backend`: callers use `s->ops->fn(s, ...)`; constructor `Symbols *symbols_create(SymNotifyFn, void*)`.
  Types: `Symbols`, `SymbolsOps`, `SymModule` (u32, from 1, 0 = none), `SymModuleDesc`, `SymLookup`,
  `SymFrame`, `SymModuleInfo`, `SymRange`, `SymStatus` (RESOLVED, PENDING, NO_FUNC, INVALID),
  `SymSource` (NONE, FUNCTION_STARTS, SYMBOL_TABLE, SHARED_CACHE, DSYM), `SymLibraryKind` (NAMED, SELF,
  MAIN, FLAT). Ops: add_module, lookup, function_range, resolve_import, generation (u64), module_count,
  module_info, add_search_path, remove_search_path, trim, destroy (positional initialisers must follow
  header order). Symbols key on image + offset (`offset = address - base`), not address range; the
  range and time stay in the session module map, which must store the `SymModule` id and keep each
  process's images in dyld state.loaded order, main not guaranteed first. Registration dedups by UUID, or by (path,
  `SymModuleDesc.epoch`) when there is none; the epoch must be a capture number never reused for the
  GUI's lifetime (not the session clear counter). A module with neither gets a new id, is never read,
  source NONE. A path-only module's first-read UUID is pinned and re-checked (`SYM_MODULE_FILE_CHANGED`).
  Callers pass `SYM_LOOKUP_RETURN_ADDRESS` (looks up offset - 1) for every non-leaf frame and the link
  register; `function_range` takes the same flags; offset 0 + return address gives NO_FUNC. Inline
  chain is innermost first; inlined identity (module, name, decl_file, decl_line); all names in
  linker form (inlined frames use `DW_AT_linkage_name`). Shared cache: register as one region with
  `SYM_DESC_SHARED_CACHE`; lookups answer with the image's own `SymLookup.module` plus `image_offset`
  (use that id in function keys, not the cache id); pending answers use the cache id and
  `<cache>+0x…`. Stubs: only ever the leaf; `SymFrame` has `stub_target`, `stub_library`,
  `stub_library_kind`; T2f keys a leaf stub by what `resolve_import(images_of_that_process_at_sample_time,
  from, kind, library, symbol, &out)` returns, otherwise by the stub's own identity and
  `DYLD-STUB$$` name; never merge by name; cache answers per (process, module-map version, stub image
  and start) and drop on generation change. Strings valid until `destroy`. `trim` (UI thread; no
  lookup, function_range or resolve_import from any open session meanwhile; add_module is safe)
  drops tables of unused modules and advances the generation, so every open session regroups after a
  clear (T2g). `SymNotifyFn` must never wait on the thread that calls `destroy`. No getter for search
  paths (T4k keeps its own list). Memory bound: ids, module records, interned strings kept until
  destroy. For T3a: expose bind info (raw library ordinal), `LC_ID_DYLIB`, `LC_REEXPORT_DYLIB`, export
  trie, Mach-O file type. For T3f: requested-flag check before the queue lock; match dSYMs by UUID
  without re-parsing the cache; read `LC_ID_DYLIB`/file type early; honour the trim mark before
  publishing. Open for T0d: generation width u32 vs u64, `AggFuncKey` image id, epoch meaning (sent to T0d).

- [x] **T0v. Verify phase 0.**
  Goal: clean build and tests after T0a to T0e have all landed together.
  Context: the build commands above.
  Done when: clean configure, build with no warnings in `src/`, ctest passes.
  Needs: T0a, T0b, T0c, T0d, T0e.
  Agent: build-fixer.
  Notes: Passed. Clean configure and build with zero warnings anywhere (src, tests, tools/spike,
  modules/CUI); ctest 1/1; `modules/CUI` unmodified; grep of `src/capture/*.h` empty. Nothing fixed.

---

## Phase 1: capture pipeline, headless

Behaviour: `profiler-helper` captures a target and streams events; `prof-dump` prints a report like the
spike's. No GUI yet. Everything except the final runs is testable without root, through a synthetic
backend and a recorded raw trace.

- [x] **T1a. Synthetic backend.**
  Goal: `src/capture/fake/`: a backend that implements `backend.h` and emits a deterministic stream
  shaped like `tools/spike/target.c`: two processes (one a child), a callback thread burning CPU in
  two functions at a 3:1 ratio, a waiter thread woken by it, preemptions, a module load and unload,
  one lost-events record. Addresses come from a small table of fake modules and functions that tests
  and the fake symbol provider share.
  Context: plan §4.6; `tools/spike/target.c` `callback_thread`, `waiter_thread`, `burn_sin`,
  `burn_sqrt`.
  Done when: a test runs the backend for a fixed simulated time and checks event counts, ordering by
  time, and the 3:1 ratio; build and ctest pass.
  Needs: T0v. **PARALLEL** with T1c, R1, R2.
  Agent: implementer.
  Notes: `src/capture/fake/{fake_modules,fake_backend}.{h,c}`, `tests/test_fake_backend.c`.
  Simulated clock: time advances only in `poll` (by `timeout_ms`, capped at 100 ms, 10 ms when 0); pause,
  resume, set_rate and stop act at the clock's value; a poll with nothing due returns OK, len 0. First poll
  sends CAPTURE_STARTED then every T0 entry (target exec, threads, at-start modules) before queued state
  events. Control queue holds 16 state events, then the last is overwritten. Pause drops samples, switches,
  wakeups only. Undisturbed stream, launch with both flags, run to the end: 1 kHz 527 records / 34,592
  bytes; 10 kHz 2,225 / 180,728 (`FAKE_N_RECORDS*`, `FAKE_N_BYTES*` in `fake_backend.h`); 190 on-CPU
  samples (callback 144 in a 108:36 sin:sqrt ratio, waiter 36, child 10), 71 wait samples, 154 switches
  (4 preemptions), 71 wakeups (35 from interrupts), 16 module loads (3 cache-region events) and 1 unload,
  6 threads, 2 exec, 1 process created. Attach, no flags: 6 module loads, 5 `MODULE_AT_START`.
  Fake modules (`fake_modules.h`): `FAKE_MOD_CACHE` region (sent once per process after the executable),
  libsystem, `FAKE_MOD_PTHREAD` (libpthread: start functions moved here), libm; `fake_module_by_path`,
  `fake_module_by_uuid`, import stubs `fake_stubs[]`/`fake_stub_find` for `sin` and `sqrt`. Child forked
  at 20 ms with threads 2001/2002 (`FAKE_TID_CHILD0/2`) and the parent's images (sent by the backend as
  MODULE_LOADED after PROCESS_CREATED); at 21 ms both exit, EXEC, new tid 2003 (`FAKE_TID_CHILD`). Failed
  start resets both arenas (untested: no allocation-failure injection). Totals after a pause or rate change
  no longer equal the `FAKE_N_*` sample constants. Exec rule (R1 decision) now in events.h and SPEC 4.6.
  Callback's first switch-in and the child's first carry no wait sample. Passed ASan/UBSan and a 3000-run
  random-call fuzz by the reviewer. Ticked after the third round without a further review (fixes were tested
  by the worker).

- [x] **T1b. Helper process and IPC.**
  Goal: `src/ipc/` (Unix-domain socket transport with the §4.6 framing, used by both sides) and
  `src/helper/` (the helper's main loop: accept one GUI connection, validate and run commands, drive
  a backend, forward events with back-pressure accounting). `profiler-helper --fake` uses the
  synthetic backend and needs no root. The helper treats the GUI as untrusted: length checks on
  every message, and it only accepts a peer with the invoking user's uid.
  Context: plan §4.1, §4.6; `src/capture/backend.h`; T1a Notes.
  Done when: a test starts `profiler-helper --fake`, connects, runs start, pause, resume, stop, and
  receives the expected stream; malformed and oversized messages are rejected in a test; build and
  ctest pass.
  Needs: T1a.
  Agent: implementer.
  Notes: Files: `src/ipc/transport.{h,c}` (`IpcConn`, `ipc_listen(path, uid, &lock_fd)`,
  `ipc_prepare_dir`, `ipc_connect`, `ipc_peer_uid`, `ipc_conn_*`), `src/helper/helper.{h,c}`
  (`HelperConfig{create, belongs, kill_target, once, stop_flag}`, `helper_serve`), `src/helper/main.c`
  (`--fake --socket --uid --gid --once --queue-bytes`), `tests/test_helper.c`, `tests/test_helper_unit.c`
  (target `helper_unit_test`, includes helper.c, socketpair-driven). Fake capture lasts ~200 ms real time
  (poll loop waits up to 10 ms on the socket). Queue 4 MiB (min RECORD_SIZE_MAX+1024); samples/switches/wakeups
  dropped above 3/4 full until under 1/2; 512-byte reply reserve; EVENT_LOST before the next record, never
  after STOPPED; poll error = LOST?, MESSAGE, STOPPED(STOP_ERROR). Launch/attach refused (BACKEND_ERR_STATE)
  while a capture or pending stop exists. Identity from --uid, else SUDO_UID as root, never uid/gid 0;
  GUI never supplies it. Lock file `<path>.lock` (flock, O_NOFOLLOW, O_CLOEXEC) guards the socket. Reserved
  fields in commands must be 0. The real (non --fake) helper needs `backend_create_native` (T1d) and a real
  `belongs` for set-id/ownership (T1f/T1g). For T1g: recheck ownership AFTER attach (pid reuse); a launched
  target held before exec shares the helper's flock via fork, so the child must exit on EOF of its release
  pipe; as root only the socket's immediate parent dir is checked (default /var/run/profiler is fine, a
  user-writable ancestor is not). PERSON RUN (optional, root-only paths): `sudo build/profiler-helper --fake
  --socket /var/run/profiler/x.sock` must refuse as plain root (exit 2) and work under `sudo` from your user.
  Unprivileged tests all pass under ASan/UBSan after three review rounds.

- [x] **T1c. Spike records a raw trace. PERSON RUN.**
  Goal: add `-o <file>` to the spike: write every `kd_buf` read from the trace buffer, unfiltered,
  with a small header (tick-to-ns ratio, target pid, sample rate, action ids). This file is the test
  input for T1e to T1h.
  Context: `tools/spike/kperf_spike.c` `main` read loop (`KERN_KDREADTR`), `kd_read`.
  Done when: builds. PERSON RUN: `sudo build/kperf_spike -s 2 -o build/trace_1k.kdraw -- build/spike_target`
  and the same with `-r 10000` to `build/trace_10k.kdraw`; the spike's printed report is saved next
  to each as `.txt`. The agent states the expected file sizes.
  Needs: T0v. **PARALLEL** with T1a, R1, R2.
  Agent: implementer.
  Result (PERSON RUN done 2026-12-20): `build/trace_1k.kdraw` 243,339 records (15,573,744 bytes), `build/trace_10k.kdraw` 385,726 records (24,686,512 bytes); both = 48 + 64*N exactly; the matching `.txt` files in `build/` give N events. Includes interrupt, dyld, BSD proc and trace string/info classes.
  Notes: Code reviewed, passed (after one fix round); box stays unticked until the person has made
  the two recordings. File format (documented at the top of `tools/spike/kperf_spike.c`), little-endian:
  48-byte header: magic `"KDRAWSP1"` (8), version 1, header_size 48, record_size 64, tb_numer, tb_denom
  (ns = ticks * numer / denom), pid, sample_hz (the requested `-r` rate, timer period is rounded),
  action_timer 1, action_wait 2 (always 2, even with `-W` or when wait stacks are refused), reserved;
  then n 64-byte `kd_buf` records (u64 timestamp, u64 arg1-4, u64 arg5 = thread id, u32 debugid,
  u32 cpuid, u64 unused) in read order, unfiltered. n = (size - 48) / 64 and equals the report's
  "N events". Stderr prints "<file>: N records written" (or "record file is incomplete" and exit 1).
  Output is chowned to SUDO_UID/SUDO_GID. Expected size 48 + 64 N, roughly 1-5 MB at 1 kHz and 10-50 MB
  at 10 kHz for 2 s (unmeasured). PERSON RUN commands:
  `sudo build/kperf_spike -s 2 -o build/trace_1k.kdraw -- build/spike_target > build/trace_1k.txt 2>&1`
  `sudo build/kperf_spike -s 2 -r 10000 -o build/trace_10k.kdraw -- build/spike_target > build/trace_10k.txt 2>&1`

- [x] **R1. Research: kdebug lifecycle and lost-event records.**
  Goal: report `docs/research/kdebug-lifecycle.md`: the event ids and argument layouts for thread
  creation, thread exit, thread name, process fork, exec and exit, and the lost-events record, with
  the xnu source for each. Say how a child of the target is recognised from the stream alone.
  Context: plan §3.1 "Child processes", §5.5; spike `EV_NEWTHREAD`, `EV_LOST_EVENTS`, `hist_add`
  (the `-v` histogram shows which ids appear).
  Done when: the report exists with a source for every layout, and a root command the person can run
  to confirm the lost-events id (a capture with a deliberately tiny buffer).
  Needs: T0v. **PARALLEL** with T1a, T1c, R2.
  Agent: researcher.
  Notes: Report `docs/research/kdebug-lifecycle.md`; probes `tools/spike/kdebug_ids.c`, `kdebug_lost.c`.
  Layouts are from xnu-12377.121.6 source only (this machine runs 13432.1.9); the probes are not yet run.
  For T1d/T1e/T1f: typefilter is (DBG_TRACE,DATA/STRING/INFO) + (DBG_BSD,DBG_BSD_PROC); no EXCP_SC.
  Lost-events id `0x07020008`. THREAD_TERMINATE: use arg1 only (arg5 is the next thread). Seed the
  tid->pid map with KERN_KDTHRMAP (read once; size from KDGETBUF), kernel_task -> pid 0, ignore terminates
  for unknown tids. Child = NEWTHREAD arg3=0, arg2!=0, pid(arg5) tracked, arg2 untracked, no live threads,
  unseen unique id (arg4). A NEWTHREAD arg3=1 is held pending: promoted by EXEC with arg5 = its tid,
  dropped on THREAD_TERMINATE(arg1) if no EXEC (failed execve; phantom PROC_EXIT of shadow procs has
  meaningless status). DECISION (exec): on execve/SETEXEC emit THREAD_EXITED for every live tid of the pid
  incl. the caller, then THREAD_CREATED for the new tid; on plain posix_spawn (EXEC arg5 already a live
  thread) emit PROCESS_EXEC only. Late old-image terminates are swallowed. Copy the parent's module map at
  PROCESS_CREATED, clear at EXEC. No set-id event exists; vfork unverified. At-attach thread names need
  proc_pidinfo. T1c/T1d buffer minimum is (cpus+16)*4*2048 events. PERSON RUN (stop tailspin/kperf_spike
  first; the probe resets any running session; `sudo /tmp/kdebug_lost cleanup` recovers):
  `cc -o /tmp/kdebug_lost tools/spike/kdebug_lost.c && sudo /tmp/kdebug_lost`, then
  `sudo /tmp/kdebug_lost nowrap`. Expect >=1 lost record in wrap mode, 0 in nowrap.

- [x] **R2. Research: interrupt markers and dyld image events in kdebug.**
  Goal: report `docs/research/kdebug-interrupts-dyld.md`: (1) which events bracket interrupt handling
  per CPU, so a wake-up made inside an interrupt can be flagged; (2) which events dyld emits when an
  image is mapped or unmapped, their layout (UUID, load address, path or fsid/inode), and whether
  they arrive for a process that refuses debuggers.
  Context: plan §5.4 items 4, 5, 7; spike `EV_MAKE_RUNNABLE`, `typefilter_allow`.
  Done when: the report exists with sources, and names the type-filter classes the backend must add.
  Needs: T0v. **PARALLEL** with T1a, T1c, R1.
  Agent: researcher.
  Notes: Report `docs/research/kdebug-interrupts-dyld.md`; probes `tools/spike/r2_kdebug_probe.c`,
  `r2_cache_probe.c`; source-read only, no live events yet. Typefilter adds (DBG_MACH,0x05 EXCP_INTR) and
  (DBG_DYLD=31,5 UUID): two records per interrupt per CPU, bypass the pid filter, size buffers for it
  (T1c's spike already has the bits: recordings must be redone). T1e: interrupt bracket per CPU, keep
  KDREADTR order or sort stably by (time, read index), clear on context switch and lost-events, a second
  START means an END was lost; callout wake-ups show a kernel_task (pid 0) waker; hand-built test for
  the flag. T1h: module order = dyld `state.loaded` order, main NOT first (inserted libraries before it).
  In-cache dyld restart: the on-disk dyld gets an UNMAP and no MAP. Hold EVERY later record until the
  first DBG_DYLD_UUID_UNMAP_A 0x1F050014 or MAP_A 0x1F050000 (not SHARED_CACHE_A) or a timeout; then emit
  the on-disk dyld load at exec time (path, fsid, inode from the UNMAP) and its unload at the UNMAP; do not
  back-date the launch batch. SHARED_CACHE_A may repeat: emit MODULE_SHARED_CACHE once per exec. Register
  the in-cache dyld as a single cache image; the region goes at the first cache image of the batch. Cache
  base always from the process's own SHARED_CACHE_A arg3. Module size: GUI reads the image file as the
  user; the root helper never opens trace-supplied paths (dyld fields are untrusted, any process can forge
  DBG_DYLD and EXCP_INTR records). String chain: arg3==0 means invalidation; B.arg3 low 32 bits only
  (arm64e subtype sign-extends). Unverified until run: in-cache transition UUIDs, order under
  DYLD_INSERT_LIBRARIES. PERSON RUN (harmless command; runs it as root):
  `mkdir -p /tmp/r2p && cc -O1 -Wall -o /tmp/r2p/kdprobe tools/spike/r2_kdebug_probe.c && sudo /tmp/r2p/kdprobe /usr/bin/true`;
  paste the output.

- [x] **T1d. macOS backend: session setup and teardown (§5.2, §5.3).**
  Goal: `src/capture/macos/`: load kperf, configure the timer action and the lazy-wait action,
  set the kdebug type filter and buffer, enable, read by polling, and tear down, behind `backend.h`.
  Detect that another tool holds the kdebug session before taking it, report it as an event the GUI
  can show, and restore what can be restored on stop, on a signal, and when the GUI disconnects.
  Pause, resume and rate change without ending the session. The read loop hands raw `kd_buf` batches
  to a decode function that T1e fills in (a stub here).
  Context: plan §5.2, §5.3; spike `kperf_load`, `kd_ctl`, `kd_set_typefilter`, `kd_read`, the `STEP(`
  sequence in `main`, `on_signal`; R2 Notes for extra filter classes.
  Done when: builds; no kperf or kdebug name outside `src/capture/macos/` (grep). PERSON RUN:
  `sudo build/profiler-helper --selfcheck` prints each setup step and tears down; run once while
  `sudo fs_usage` is active and see the "session in use" message.
  Needs: T0v, R2. **PARALLEL** with T1b, T1e.
  Agent: systems.
  Notes: TICKED after PERSON RUN (1) passed (user reported a complete pass of `sudo build/profiler-helper --selfcheck`); PERSON RUN (2) passed 2026-12-20: with another tool holding the session (ktrace owner pid 35976) the selfcheck stopped at KERN_KDREMOVE (EBUSY) and printed `SESSION IN USE ... Nothing was changed.` (exit code not pasted; fs_usage not reported disturbed). Files in `src/capture/macos/`:
  `kd_types.h` (KdBuf 64 bytes, ids, `kd_ticks_to_ns`), `kd_sys.h` (injectable `KdSys`), `kd_sys_macos.c`
  (real layer, restore guard, `backend_create_native`; refuses when not root, macOS not 26/27, kperf load
  fails), `kd_session.{h,c}` (`KdSession`, `kds_start/sampling/set_rate/read/check/teardown/abandon`),
  `decode.{h,c}` (STUB for T1e: `Decoder`, `DecodeSink`, `DecodeConfig`, `decode_create/batch/insert/flush/
  destroy/stats`; the rules T1e must follow are in `decode.h`), `macos_backend.{h,c}` (`mac_backend_create(sys)`,
  `mac_backend_start(b,cfg,pid,mode)` for T1g's launch; launch returns BACKEND_ERR_UNSUPPORTED until T1g),
  `selfcheck.c` (`backend_native_selfcheck()` in backend.h), `macos_test.c` (`test_macos_capture`, kept in
  src/capture/macos so kperf names stay inside). `profiler-helper --selfcheck` (src/helper/main.c, 3-line
  ifdef; usage text not updated). Decisions are in SPEC 4.6 "Selfcheck", 5.2 "Implementation (T1d)" and
  "Session ownership, what is known", 5.3: refused start (EBUSY) = BACKEND_ERR_IN_USE, nothing changed, the
  reply status is the only signal; takeover of a background/leftover session sends MESSAGE_SESSION_IN_USE
  after STARTED; taken mid-capture = MESSAGE_SESSION_TAKEN + STOP_TAKEN (best effort); restore on stop,
  destroy, exit and fatal signals (MESSAGE_RESTORE_FAILED on failure; SIGKILL leaves the session, next
  start takes it over). Typefilter: spike classes + (TRACE,STRING/INFO), (BSD,PROC), (MACH,0x05),
  (DYLD,5); no EXCP_SC. Buffer = max(1M events, (cpus+16)*4*2048, 64K/CPU). Pause/resume switch kperf
  sampling only; drop samples/switches/wakeups while paused. Output queue 16 MiB malloc'd, 64 KiB reserve
  for closing records, read only while under 1/4 full, drop above 3/4 with EVENT_LOST LOST_IN_HELPER. A
  failed rate change leaves the backend PAUSED at the new rate with a warning. Attach, seeding threads and
  modules, exit detection and the helper serving the native backend without --fake are T1g. Selfcheck exits:
  0 pass, 1 not root/failed, 3 session in use, 4 session taken. Reviewer-verified against xnu: bufid is the
  owner pid (dead = -1); live 27.x confirmation is the person run.
  PERSON RUN (each under a minute; selfcheck takes about 2 s): (1) `sudo build/profiler-helper --selfcheck`
  expect every step `ok`, 'ktrace owner' = the helper's pid, about 500 timer stacks while sampling, 0 while
  paused, about 50 at 100 Hz, scheduler and interrupt events present, 0 lost records, after teardown
  'buffer 0 events', backend section: 1 started, 3 state, 1 stopped (reason 1), `RESULT: PASS`. (2) In
  another terminal `sudo fs_usage`, then run the selfcheck again: expect `SESSION IN USE: another tool
  (pid <fs_usage pid>) holds the system trace session ... Nothing was changed.`, exit 3, fs_usage undisturbed.
  Stop fs_usage afterwards (Ctrl-C). Paste both outputs.

- [x] **T1e. macOS backend: decode samples and scheduler events.**
  Goal: `src/capture/macos/decode.c`: a function from `kd_buf` batches to §4.6 events, with no
  syscalls, so it runs on a recorded trace. Assemble stacks from header and data events, tell timer
  samples from wait samples by action id, keep the link register, emit context switches with a
  preemption reason, wake-ups, and lost-event records. Discard a thread's first wait duration
  (§5.4.2). Flag wake-ups made inside an interrupt (§5.4.7, R2).
  Context: plan §5.2, §5.4 items 2 and 7; spike `handle_event`, `finish_stack`, `Thread` struct,
  the `EV_*` defines; R1 and R2 reports; `build/trace_*.kdraw` from T1c.
  Done when: a test (skipped with a message when the trace files are absent) decodes both recorded
  traces and matches the spike's saved report: sample counts, wait-stack counts, the waiter's wake
  count and top waker; no wait longer than the capture; build and ctest pass.
  Needs: T1c, R1, R2. **PARALLEL** with T1d.
  Agent: systems.
  Notes:

- [x] **T1f. macOS backend: target filter, process tree and thread lifecycle.**
  Goal: in the decoder, track which threads belong to the target and its descendants from the stream
  (R1), drop everything else before forwarding (§5.3 "Event volume"), and emit process and thread
  created, named, exec and exited events. Keep wake-ups whose waker is outside the target (§3.2).
  Context: plan §3.1, §3.2, §5.3, §5.5 "Child processes"; R1 report; T1e Notes; spike `thread_find`,
  `refresh_threads`.
  Done when: decoding the recorded traces forwards every target sample; non-sample records under 1% of
  input at both rates (0.72% at 1 kHz, 0.45% at 10 kHz); under 5% in total at 1 kHz (the 10 kHz total
  is 6.71%, all target samples); a test with a hand-built fork+exec sequence follows the child; build
  and ctest pass.
  Needs: T1e.
  Agent: systems.
  Notes: Rules and limits in SPEC 5.2 "Target filter and lifecycle (T1f)". Files: `decode.{h,c}`
  (process table `DProc`, thread flags `TF_*`, handlers `on_new_thread/on_exec/on_terminate/
  on_proc_exit/on_thread_name/on_idle`, the deferred set-id check `check_hold/check_place/check_resolve/
  check_expire/check_trigger`, `proc_restart`, ring state `SLOT_CHECK`), new API `decode_seed_thread`,
  `decode_seed_done`, `decode_set_uid`, `decode_set_target_uniq`, `decode_ended`, `DecodeConfig.mode/uid/
  offline/proc_info/proc_ctx`, `DecodeStats` T1f counters; `kd_types.h` `KD_EV_THREADNAME/PROC_EXIT/
  MACH_IDLE/STRING_EXEC`, `KdThreadMap`; `kd_sys.h` `KdProcInfo`, `KD_PROC_SUGID`, `KdSys.kd_threadmap`
  and `.proc_info` (real ones in `kd_sys_macos.c`; proc_pidinfo with arg 1 so an unreaped zombie is
  read); `macos_backend.c` `seed_thread_map`, `set_target_uniq`, `decode_ended` check in `feed`, task-port
  threads seed the decoder too; tests `decode_test.c` (`test_child_fork_exec`, `test_child_rule`,
  `test_setid`, `test_reuse_and_rechecks`, `test_filter`, lifecycle and volume on both recordings),
  `macos_test.c` (`test_backend_thread_map`, `test_backend_attach_threads`), `lost_recheck` in decode.c, new `proc_info_test.c` (`test_macos_proc_info`; `kd_sys_macos.c` is now
  in prof_tests on APPLE). Decisions: a thread's pid comes only from DBG_TRACE records and the seed; the
  kperf-stack pid guess only for an attach with neither thread map nor task-port list; idle = the
  thread that logs MACH_IDLE with no user pid, sent as tid 0; THREAD_EXITED at THREAD_TERMINATE, after
  the thread's last switch-out; PROC_EXIT believed only from a current kernel-identified thread of the
  pid; pid reuse starts an untraced entry. Set-id check fails closed and runs at the first record logged
  by the exec's new thread (xnu logs EXEC before the proc switch, so a read at EXEC could see the old
  credentials), else excluded after 50 ms of trace time or at the end; an unknown unique id excludes.
  LIMITATION: kperf is filtered to the target's pid, so followed children get lifecycle, switch and
  wake-up events but no stacks (lifting the filter costs kernel buffer; not decided). A followed child
  reaped before its exec is checked, or an exec'd image silent for 50 ms, is excluded; records of the
  process between its EXEC and the check are not sent as its own (its threads appear as tid 0, pid 0 on a
  traced thread's switch or wake-up). At every lost-events record each traced live child (not the target)
  is read again (a posix_spawn's EXEC may be in the gap). proc_info re-reads the unique id after the path
  (ESRCH if it changed). Round-2 review: the earlier tests/test_aggregate_time.c:508 failure was a
  concurrent T2e edit, not a T1f regression (5 clean runs). Every mutation named in both reviews fails a
  test (standalone driver for decode.c, temporary edits of macos_backend.c for the seeding). The xnu
  exec ordering is read from source: plausible, unverified live. Unverified live: KERN_KDTHRMAP
  on 27.x, the unique id read against NEWTHREAD's, the exec ordering. PERSON RUN (once T1g's helper
  serves the real backend): `sudo build/profiler-helper --once` in one terminal; in another (1)
  `build/prof-dump -s 2 -- build/spike_target`: expect the held child's thread created and exited at the
  exec, the exec with the full path, three threads, samples as in T1c; (2) `build/prof-dump -s 2 --
  /bin/sh -c 'build/spike_target & wait'`: the child's process-created, threads and switches, no child
  samples; (3) `build/prof-dump -s 2 -- /bin/sh -c 'sudo -n true; sleep 1'`: MESSAGE_SETID_EXCLUDED for
  the sudo child's pid, the shell's capture goes on; (4) `build/prof-dump -s 1 -- /usr/bin/true`: ends
  with target exited, not set-id.

- [x] **T1g. macOS backend: launch as the user, and attach.**
  Goal: launch the target as the invoking user (never root) with arguments, working directory and
  environment from the start command, held until tracing is enabled so sampling starts before its
  first instruction; attach to a pid. Report target exit. Seed the thread table from the task port
  when it is available and carry on without it when refused.
  Context: plan §3.1, §5.1 last two rows; spike `launch` (the `release_fd` pipe, `SUDO_UID`),
  `task_for_pid` call in `main`, `refresh_threads`; T1d Notes.
  Done when: an unprivileged test checks the uid-drop and hold/release logic with the fake backend
  (launch as self). PERSON RUN: `sudo build/profiler-helper` launch of `build/spike_target` shows
  the target's uid is the user's and the first sample precedes `main`.
  Needs: T1b, T1d. **PARALLEL** with T1f, T1h.
  Agent: systems.
  Notes: PERSON RUN done 2026-12-20: `prof-dump -s 3 -r 10000 -- build/spike_target` as root helper: target ran as the user (uid/ruid/svuid 501), stop reason 1, `/usr/lib/dyld` listed (exec-hold copy [unloaded] plus the real one), spike_target and shared cache modules, 34625 samples vs 34711 predicted, no stray spike_target after. Open: prof-dump's thread table lists ~250 threads of other processes with on-cpu ms but 0 samples (scheduler events are not pid-filtered in the table) - check at T1v/G1 whether that is intended. T1f's four prof-dump runs still unreported. 
  Files: `src/capture/macos/mac_proc.{h,c}` (`MacProc` ops: spawn_held, release, discard, belongs, owner,
  watch, exited, unwatch, reap, exec_path, threads; `mac_proc_real()`; `MacHeld`, `MacLaunchStage`),
  `launch_test.c` (`test_macos_launch`, APPLE builds, called inside test_main.c's PROF_TEST_MAC_IMAGES block);
  `macos_backend.{h,c}` (`mac_backend_set_proc`, `mac_launch`, `mac_attach`, `start_trace`/`start_undo`/
  `start_events`, exit watch and set-id backstop in `pump`, `feed`); `backend.h` `backend_native_belongs`;
  helper: second `belongs` check after attach (helper.c), real backend without `--fake` (main.c, root only,
  exit 2 otherwise); `kd_sys_macos.c` sets the real proc layer. Decisions are in SPEC 4.6 "Helper loop" and
  "Backend interface", 5.2 "Launch and attach (T1g)". Verified unprivileged: hold (child still the test's
  image, nothing run, 100 ms), release (uid, gid, cwd, env as asked), EOF on the release pipe -> exit 125 with
  nothing run, refusals (other uid, uid 0, gid 0, bad cwd, failed exec reaped), zombie still readable by
  `belongs` until reaped, backend launch/attach/exit/backstop over a fake KdSys; also under ASan/UBSan.
  Review round 1 fixes: (1) a launched target is SIGTERMed on disconnect even after its capture ended: the
  backend never reaps it; helper.c `Client.owned_pid` keeps it past `end_capture`, `release_owned` (from
  `finish_client`) SIGTERMs then reaps it (0.5 s wait, else the pending list); a new launch hands the old
  one to the pending list unsignalled; `helper_unit_test` covers launch, stop, read to the end, disconnect.
  (2) Tests: a pipe opened without CLOEXEC reaches EOF while the child is held (no inherited descriptors), and
  SIGUSR1 ignored in the parent still kills `/bin/sh -c 'kill -USR1 $$'` (signals reset); both fail when the
  close loop or the reset is removed (checked by mutation). (3) mac_proc.h comment: descriptors are closed at
  once. The pending list moved from mac_proc.c to helper.c (`MacProc.reap` removed). NOT tested
  unprivileged: the root half of the id drop (setgroups/setgid/setuid and `setuid(0)` failing) runs only as
  root; without root only "own identity or EPERM" is tested. The target inherits the helper's umask,
  resource limits, process group, controlling terminal and fds 0-2: harmless under sudo from the user's
  terminal, revisit if the helper runs under launchd (T5d). Pending list capped at 64 (PENDING_MAX): beyond
  that a pid is dropped and stays a zombie for the helper's lifetime. `seed_thread_map` (T1f's) announces
  threads with the sink for launches, and for attaches only when the task port was refused
  (`threads_listed` false, set by `seed_attach`, which runs first); with the task port, `seed_attach`
  announces them (named) and the map only seeds pids. MAIN PERSON RUN RISK: P_SUGID clearing on exec of an
  ordinary image is from xnu source (kern_exec.c `exec_handle_sugid`), not seen live as root; if every launch
  ends with STOP_SETID (or the decoder's MESSAGE_SETID_EXCLUDED for the target), that is the cause. T1f is
  changing `KdSys.proc_info` to pass 1 to `proc_pidinfo` (finds zombies; the launched target stays one until
  the disconnect reaps it).
  Review round 2 fixes: (1) a connection owns EVERY target it launched (`Client.owned[OWNED_MAX=16]`,
  `nowned`), not just the last: each stays unreaped while it may be signalled; `prune_owned` reaps and drops
  the ones that exited by themselves at each launch; a launch while 16 still run gets BACKEND_ERR_STATE;
  `release_owned` SIGTERMs all, reaps within 0.5 s, hands survivors to the pending list (never signalled
  again). Pending reaping moved into `backend_step` (every serve tick) and stays in the accept loop
  (between clients; that call is not covered by the unit test). (2) `helper_unit_test`: three launches on one
  connection (c1 exits by itself and is reaped at launch 2; c2 runs and is SIGTERMed and reaped at the
  disconnect; c3 ignores SIGTERM, lands on g_pending, is reaped by a tick once SIGKILLed), the full pending
  list dropping a pid, and the OWNED_MAX refusal; it kills every child it made at the end. Mutation-checked:
  signalling only the last owned target, removing `prune_owned`, removing the tick's `reap_pending`, and
  dropping the PENDING_MAX bound each fail it. Known and accepted: no SIGKILL escalation (a target that
  ignores SIGTERM keeps running, also after a `--once` helper exits); if the helper crashes or is SIGKILLed a
  target that already exec'd is orphaned and keeps running (only a held child exits on EOF, status 125); when
  the helper exits the pending list is neither reaped nor signalled; an inherited ignored SIGCHLD does not
  auto-reap on this macOS, so the zombie protection against pid reuse holds (probe: SIG_IGN set, then exec,
  then fork: the exited child stays a zombie; the helper never sets SIGCHLD itself).
  PERSON RUN (each under a minute; stop the helper with Ctrl-C afterwards): terminal A
  `sudo build/profiler-helper --once`; terminal B `build/prof-dump -s 3 -r 10000 -- build/spike_target`, and
  during those 3 s in terminal C `ps -o pid,uid,ruid,svuid,user,comm -p $(pgrep -n spike_target)`. Expect: A
  prints `target pid N`; C shows uid, ruid and svuid = your uid (`id -u`) and your user name, not root; B's
  report: stop reason 1 (requested), on-CPU samples close to the count it predicts, modules seen
  include `/usr/lib/dyld` for pid N (the on-disk dyld, loaded at the exec and unloaded, which only a capture
  running before dyld started can see, so before `main`), and after B ends spike_target is gone (SIGTERM on
  disconnect; `pgrep spike_target` prints nothing). Paste A, B and C.

- [x] **T1h. macOS backend: module load events.**
  Goal: emit module loaded/unloaded events with path, UUID, address range and time: from dyld's
  trace events (R2) for all processes, and from the task's dyld image list at attach when the task
  port is available. Include the shared-cache base and UUID once per process. The on-disk dyld at
  launch must appear and then be unloaded (§5.4.5).
  Context: plan §5.4 items 4 and 5; R2 report; T1e Notes.
  Done when: decoding a recorded trace yields a module event for `spike_target` whose range contains
  the sampled `burn_sin` addresses; build and ctest pass. PERSON RUN for the no-task-port case is
  deferred to T5c.
  Needs: T1e, R2. **PARALLEL** with T1f (shares `decode.c`), T1g.
  Agent: systems.
  Notes: Files `src/capture/macos/decode_dyld.{h,c}` (rules, called from `decode.c`: `on_dyld`,
  `on_dyld_exec`, `SLOT_HELD` ring slot, `dyld_fork` called by T1f), `mac_images.{h,c}` (`KdSys.shared_cache`,
  `KdSys.images`, used by `macos_backend.c` `start_trace` and `seed_attach`); tests `decode_dyld_test.c`
  (`test_macos_dyld`), `mac_images_test.c` (`test_macos_images`), `tests/test_module_events.c`. Rules in plan 5.2
  "Modules (T1h)". After review: a repeated SHARED_CACHE after the region, UNMAPs of the in-cache dyld and the
  region base, ring overflow during a hold and the held slot's id check are tested; an at-attach in-cache dyld
  (noted before the region) is never unloadable (region note clears it, and `on_unmap` drops anything inside a
  known cache range). Known limits: `kdraw_replay` leaves `cache_size` 0, so the Done-when test exercises only the
  fsid 0 / inode 0 cache fallback (the known-length branch is in hand-built tests only); `dyld_hold` refuses to
  hold when RECORD_PAD(sizeof(Slot) + 4160) > ring cap / 2, so a very small `hold_bytes` never sends the on-disk
  dyld load; the hold blocks the whole output stream, all processes, until that process's first UNMAP/MAP or 50
  ms of trace time, and if those records come from a thread not yet mapped to a pid the hold always times out and
  no on-disk dyld load is sent; `mac_task_images` reads target memory without suspending the target and is
  bounded (about 65536 x 17 Mach calls, up to 64 KB scratch per image) but could be slow on a hostile image list.

- [x] **T1i. `prof-dump`: a command-line client.**
  Goal: `tools/prof_dump.c`: connect to the helper, start a launch or attach, and after N seconds
  print a report in the spike's shape: samples received against predicted from on-CPU time, wait
  stacks, per-thread on-CPU time and preemptions, top wakers per thread, modules seen, lost events.
  Addresses stay raw.
  Context: plan §5.1 table; spike `report`; `src/ipc/`; T1b Notes.
  Done when: `prof-dump` against `profiler-helper --fake` prints the synthetic backend's known
  numbers, checked by a test; build and ctest pass.
  Needs: T1b. **PARALLEL** with T1d to T1h.
  Agent: implementer.
  Notes: `tools/prof_dump.c` (target `prof-dump`), `tests/test_prof_dump.c`. Usage `prof-dump [-S sock] [-s secs]
  [-r hz] [-W] [-C] -- prog args | -p pid`; -s must be finite and <= 86400. Program is resolved to an absolute path
  against prof-dump's own PATH/cwd before sending; the cwd and whole environment are sent (an env entry without '='
  makes the helper refuse the launch, INVALID). Default socket uses getuid(), so it is wrong under sudo (pass -S).
  Prediction counts on-CPU time only for threads with a non-zero pid (seen in a sample, wake-up or lifecycle event)
  and uses the final rate_hz for the whole capture. Exit codes: 0 capture ended (any reason), 1 failure or no
  CAPTURE_STOPPED within deadline + 10 s, 2 usage. Interrupt wake-ups are counted, never credited to a waker.
  Table overflows (threads, wait sites, wakers per thread) are counted and printed. A waker is "other process" when
  its pid is not the target's or a seen process's. Test removes its socket and .lock; test_helper.c stop_helper
  ignores pid <= 0.

- [x] **T1v. Verify phase 1.**
  Goal: clean build and tests with all of phase 1 landed; write `docs/research/phase1-runbook.md`
  listing every PERSON RUN of this phase as copy-paste commands with the expected output.
  Context: PERSON RUN lines of T1d, T1g and R1; plan §5.1.
  Done when: clean build, no warnings in `src/`, ctest passes, runbook exists.
  Needs: T1d, T1e, T1f, T1g, T1h, T1i.
  Agent: build-fixer.
  Notes:
  Clean build in a temp dir: 205 objects, zero warnings (-Wall -Wextra), ctest 4/4 (~55 s; trace tests need `trace_*.kdraw`
  beside the binary, copied in). Runbook: `docs/research/phase1-runbook.md` (selfcheck, T1g prof-dump + ps check, G1 runs at
  1 kHz and 10 kHz, optional T1f/T1b/R1, R2 skipped, cleanup; every command under perl alarm 30). Findings for G1:
  (a) the 3.3 ratio cannot be read from prof-dump (no per-function counts): use the spike report or accept the gap;
  (b) trace_1k.txt shows 2030 samples vs 1729 predicted (main thread alone 1733), trace_10k 23533 vs 23556; the §5.1
  figures come from another run; (c) re-recorded traces have 455,328 and 1,189,853 kd_bufs records (T1c Notes numbers are old);
  (d) both spike reports show a 712,525,818 ms wait over 2 waits with only thread_start: an artifact, report it if live
  runs show it; (e) `sh -c 'spike_target & wait'` leaves the background spike_target running after the helper signals the
  shell (runbook has a kill step); (f) `--socket` does not create its parent dir; (g) T1g "first sample precedes main" is not
  visible in prof-dump; (h) the 250-thread zero-sample table rows (T1g Notes) still open. Unrelated root process
  tailspind (pid 10924) holds the trace session at times.

- [x] **G1. GATE: real capture matches the spike.**
  The person runs the runbook as root at 1 kHz and 10 kHz against `build/spike_target` and compares
  with plan §5.1: received against predicted samples, the 3.3 ratio, 836 of 838 wake-ups by the
  callback thread, the two expected wait stacks, the forced lost-events run (R1), the session-in-use
  message. Decide: continue, or fix first. Record the numbers here.
  Needs: T1v.
  Notes:
  Numbers (person ran, 2026-12-20, `prof-dump -s 2` against spike_target, stop reason 1, no lost events, nothing left running):
  1 kHz: 2363 samples vs 2357 predicted (1.003); 10 kHz: 23539 vs 23576 (0.998). Waiter thread: 336 wake-ups in 2 s, 334
  by the callback thread (reference 838/836 over ~5 s, same rate). Top two wait stacks resolve (prof-symcheck) to
  waiter_thread (target.c:81) ~1950 ms over ~330 waits, and callback_thread (target.c:58/60) via process_block ~1650 ms
  over ~333 waits, at ~5 ms each. Modules: dyld, spike_target, shared cache. Thread table lists only the target's 4
  threads this time (the 250-thread table of the T1g run did not recur). Not checked: 3.3 sin/burn_sqrt ratio (prof-dump
  has no per-function counts), no 712,525,818 ms wait row this time. Session-in-use message: seen (T1d run 2).
  Decision (person, 2026-12-20): continue.


---

## Phase 2: session store and aggregation

Behaviour: none visible. Everything here runs on the synthetic backend and is tested without root, so
this phase may run alongside phase 1 once T1a is ticked.

- [x] **T2a. Ingest: events into the sample store.**
  Goal: `src/session/ingest.c`: consume the event stream and append to the store of §4.7: samples
  with stacks deduplicated into the shared call tree, thread and process tables, per-thread
  running/waiting/preempted intervals from context switches, wake-ups. Follow the §4.7 threading
  model exactly.
  Context: plan §4.3, §4.7; `src/session/session.h`; `src/capture/events.h`; T1a Notes.
  Done when: tests ingest the synthetic stream and check sample count, that identical stacks share
  one node, interval totals per thread, and waker attribution; a test reads from a second thread
  during ingest under ThreadSanitizer with no report; build and ctest pass.
  Needs: T0v, T1a, T2b (ingest calls `session_module_loaded`, `_unloaded`, `_modules_end` and
  `_find` from `modules.c`; found at the T0d review).
  Agent: implementer.
  Notes: `src/session/ingest.{h,c}`, `tests/test_ingest.c`; implements `session_init`, `session_release`,
  `session_ingest`, `session_publish`; `ingest.h` has `SessionIngest` and `session_ingest_reset_data(Session*)`
  for T2c. Fake stream (launch, both flags, 1 kHz): 190 on-CPU, 71 wait samples, 71 wakeups, 7 threads
  (incl. the outside one), 3 processes, 16 modules, 1 lost, 2 marks, <40 stack nodes (3 roots). Callback's
  144 samples sit on exactly 2 leaf nodes (108 sin, 36 sqrt). Callback: running 143.16 ms, preempted 1.2 ms,
  waiting 40.64 ms; waiter running 34.92 ms, unknown 4.02 ms. Waker: callback thread for 36 waiter wakeups;
  35 interrupt wakeups blamed on the outside thread ("other"). Rules: SWITCH_PREEMPTED/VOLUNTARY/UNKNOWN set
  state; pause or EVENT_LOST gives every live thread an unknown gap, resume appends nothing; unseen ids are
  created on first sight; process exit closes threads and ends modules; module events below the last time are
  dropped, others clamped; outer frames resolve modules at addr-1; `published_ns` stays 0 until
  CAPTURE_STARTED and is stop+1 after stop; everything after STOPPED is dropped; second PROCESS_EXITED
  ignored; unknown CaptureState ignored; wait_ns stored as t-begin. A sample with frame_count 0 gets the
  process root node as leaf (T2d/T2e must handle that). A thread's first wait is usually unattributed.
  Switches never create threads. `EventMessage` gained `pid` + `reserved` (text at offset 32);
  MESSAGE_SETID_EXCLUDED sets SESSION_PROC_EXCLUDED. `session_publish` does not run a pending clear yet:
  T2c must add it (and `session_clear`). Fixed after review (corrupted-stream fuzz); ticked without a
  final review round. Remaining note: an exec for a pid with no live entry reuses the latest entry.

- [x] **T2b. Time-aware module map.**
  Goal: `src/session/modules.c`: per process, the modules mapped at a given time; lookup of
  (process, address, time) to module and offset; shared-cache modules stored once.
  Context: plan §5.4 item 5, §4.7; `src/session/session.h`.
  Done when: tests cover load, unload, a second module reusing the range later, and lookup at each
  time; build and ctest pass.
  Needs: T0v. Must land before T2a (T2a Needs T2b).
  Agent: implementer.
  Notes: Reviewed, passed (after one fix round). `src/session/modules.c`, test `tests/test_modules.c`
  (`test_modules()`, hand-built Session fixture with a fake `Symbols`; no `session_init` written).
  Implements `session_module_loaded/_unloaded/_modules_end/_find` and the reader helper
  `session_modules_at(s, snap, process, time_ns, out, max)` (in `session.h`; reader-safe, load order,
  returns the full count even if `max` is smaller). Rules: mapped at t when `load_ns <= t < unload_ns`;
  unload matches the newest open module of that process with the same base; an unload that matches
  nothing, or an end with nothing mapped, adds no `SessionMapChange`; each load/unload/end that does
  change the map appends one change after the module is in `Session.modules` (slot pushed first, rolled
  back if `add_module` or the module push fails). A repeated `MODULE_SHARED_CACHE` load while the
  region is open returns the existing index, adds nothing, and is NOT a fresh load. Event flag mapping:
  `MODULE_AT_START` 0x0002 -> `SESSION_MODULE_AT_START` 0x0001, UUID/cache flags -> `SYM_DESC_*`,
  `epoch` = `env.capture_id`. `find` is ingest-thread only (reads unpublished modules, writes a
  16-slot private cache `Session.modindex`, allocated from the tables arena, NULL at init, never freed
  by T2a); lookup: sized modules cover `[base, base+size)`, newest wins, size-0 modules cover base up to
  the next mapped base and only when no sized module covers; results do not depend on lookup history.
  For T2a: call `seg_init` on each process's `map_changes` before publishing the process; pass a process
  index below `processes.pending`; module event times must not be below `published_ns` (clamp or
  order them). For T2f/T2g: call `session_map_version` before `session_modules_at` when building the
  stub-folding cache key.

- [x] **T2c. Arena growth, clean stop and clear.**
  Goal: the periodic check that chains reservations for every session arena; when a reservation
  fails, capture stops and the session carries a message for the UI; "clear" resets the store while
  the target keeps running; pause and resume leave a visible gap rather than a fake wait.
  Context: plan §3.2 last bullet, §4.3 "Growth"; `src/base/arena.h`; T2a Notes.
  Done when: tests with a tiny reserve show chaining during ingest, a forced reservation failure
  ending in the stopped state with data intact, and clear followed by more ingest; build and ctest
  pass.
  Needs: T2a.
  Agent: implementer.
  Notes: `session_grow(Session*)` (periodic: chains the next block per arena past 75% of its block; false
  if a reservation fails), `session_stop_no_space(Session*)` (STOP_NO_SPACE, best-effort MESSAGE_GENERIC
  message, stopped mark, published_ns = stop+1, later records dropped; the backend's owner must also send the
  backend a stop), `session_clear`, `session_publish` (grow, publish counts, run pending clear) in
  `src/session/ingest.c`, declared in `session.h`; `SessionIngest.gap_end_ns`; tests `tests/test_growth.c`.
  Clear: resets the data arena FIRST (safe only because the §4.7 quiescence rule leaves no reader; the API
  does not enforce it), appends CLEARED (+PAUSED/STOPPED) marks and each thread's kept state as its first
  transition, stamped at last event time - 1 ns so readers see them at once; epoch release-store last.
  Tables, hash tables and ids survive a clear. After a no-space stop `Session.state` stays RUNNING: the UI
  must check `stop_reason != 0`. A record that fails may be half-applied; readers follow published indices.
  `session_ingest` also returns false at SESSION_INDEX_MAX. Pause gap: waits that began before `gap_end_ns`
  count from it. T2d/T2e must handle samples with frame_count 0. Fixes after review (spec wording, caller
  path test, mark stamping) were not re-reviewed.

- [x] **T2d. Aggregates: call tree, functions, caller/callee.**
  Goal: `src/session/aggregate_tree.c`: for a query, build the top-down call tree (total, self,
  count per node, module), the flat function table with callers, and caller/callee for one function,
  for on-CPU time and for waiting time. Full build only; incremental comes in T2g. Results live in
  arenas.
  Context: plan §3.3 rows Call tree, Functions, Caller/callee, Flame graph; §4.7; T2a Notes.
  Done when: tests on the synthetic stream check the 3:1 self-time ratio, totals equal to the sample
  count in range, a time-range query, a thread filter, and recursion counted once in totals; build
  and ctest pass.
  Needs: T2a, T2b. **PARALLEL** with T2e.
  Agent: implementer.
  Notes: `src/session/aggregate_tree.c`, `tests/test_aggregate_tree.c`; `agg_profile_create/fold/release`
  per `session.h`. Fake stream: root 190 samples/190 ms, self 108:36 sin:sqrt, waiting mode 71 waits (36
  psynch_cvwait, 35 nanosleep); recursion A->B->A->A counts A total 4 self 3, edge A->A 3. Process nodes
  are `AGG_FUNC_PROCESS` rows in `functions` (views skip them in Functions); each inlined key is its own
  tree level, self to the innermost; function totals and edges count once per distinct stack. On-CPU weight
  = 1e9/rate_hz from the latest mark at or before the sample (falls back to session rate_hz if none);
  waits weighted by overlap with the range, unknown-duration waits weight 0. Thread/process filters, module
  filter and name search drop whole samples; `QUERY_FOLD_STUBS` folds the leaf only, uncached;
  `QUERY_HIDE_SYSTEM`/`COLLAPSE_SYSTEM` are NOT done (T2f starts from this code). Same address in
  different modules = different functions; frames with no module key on raw address (merge across
  processes). `AggFunction.reserved`/`AggEdge.reserved` hold build marks: views must not read them (counter
  wraps after 2^32 pushes: T2g). After AGG_CANCELLED/AGG_NO_SPACE totals are inconsistent until another
  fold: drop or refold (T2g). Reviewer cross-checked against brute force (64 threads, 3000-deep stacks,
  40k samples, 9k waits) in both modes. ctest could not run at review time (dsym.c mid-write): rerun. The
  test_helper 'Address already in use' line is expected stderr from `second_must_fail`, not flakiness.

- [x] **T2e. Aggregates: waits, timeline lanes, CPU graph, flame chart.**
  Goal: `src/session/aggregate_time.c`: the wait table (stacks ranked by total wait, count, top
  wakers, interrupt wake-ups not blamed on a thread), timeline lanes per thread grouped by process
  for a visible time window at a given pixel resolution, the CPU usage series, and time-ordered
  flame chart spans per thread.
  Context: plan §3.3 rows Timeline, Waits, Flame graph; §4.7; T2a Notes.
  Done when: tests on the synthetic stream check the waiter's top stack and waker, lane spans
  summing to the window, lane count bounded by pixel width when zoomed out, and chart span ordering;
  build and ctest pass.
  Needs: T2a. **PARALLEL** with T2d.
  Agent: implementer.
  Notes: `src/session/aggregate_time.c` (`agg_waits_*`, `agg_chart_*`, `agg_timeline_build/release`),
  `src/session/agg_stack.{h,c}` (stack mapper shared by waits and chart: splice via `agg_splice`, stubs,
  inlined, hide/collapse, module filter, search, copied from aggregate_tree.c; `agg_wait_scan` = the wait
  overlap loop with block skipping; `agg_wait_clip`; `agg_rate_period`), `src/session/agg_table.h` (the hash
  Table moved out of aggregate_tree.c, which now includes it), `tests/test_aggregate_time.c`. Rules are in
  plan 4.7 "Waits, chart and timeline builders". Facts: the fake waiter's first wait has no wake-up and no
  known length (`no_wakeup` 1, `unknown_duration` 1), its other 35 waits name the callback thread; the 35
  callback sleeps are all `interrupt_wakeups`. `AggWaits.tree` has the root, a process level, then frames,
  like `AggProfile.tree`; `AggChart` keeps its tree privately and spans carry the key. aggregate_tree.c still
  has its own copy of the stack mapping (could adopt agg_stack.c later). The CPU series divides running time by
  each column's own length. Review round: `AggWaits.rows` are not sorted (the Waits view sorts by
  `total_ns`); a wake-up with unknown tid but known pid gives waker (`SESSION_NONE`, process); a known
  zero-length wait is in no query (as in aggregate_tree and the spec); a sample with no shown frames closes
  the thread's open chart spans and draws nothing. Tests added for block skipping (4200 waits, four full
  blocks), the snapshot cut-off (samples at and after `published_ns`, then a later fold), touching waits,
  a rate change before a previous sample's end, merging of partial and whole columns, columns of a window
  the width does not divide, a lane starting at a transition before `created_ns`, and an unknown wait at the
  range start; nine mutations of the corresponding conditions each fail a check. Not reviewed again.

- [x] **T2f. Filters: system libraries, import stubs, name search.**
  Goal: apply to the aggregates: hide or collapse system-library frames so user code appears to call
  the system directly, fold `DYLD-STUB$$name` frames into their target, and filter by function name.
  Names come through `symbols.h`; tests use a fake provider over the synthetic module table.
  Context: plan §3.4; §4.7, §4.8; T2d Notes.
  Done when: tests show each filter's effect on the call tree and that totals are preserved; build
  and ctest pass.
  Needs: T2d, T0e.
  Agent: implementer.
  Notes: Done in `src/session/aggregate_tree.c` (T2d's module filter, name search and leaf stub folding
  kept) plus `tests/test_agg_filters.c` (`test_agg_filters()`, hand-built session, table resolver).
  Hide/collapse change only the top-down tree level a session node maps to (`NodeInfo.sys` carries the
  run state), so the per-node cache stays valid; functions, edges and the inverted tree follow the tree.
  Name search now sees only shown frames (spec 4.7 updated); module filter stays on the real stack.
  Function table follows the shown tree: no rows for hidden functions (a hidden function's time is in its
  shown caller's self). Hide/collapse have no effect when `AggResolver.is_system` is NULL; a NULL
  `name_matches` makes every sample match a search (as the header says). Symbols adapter:
  `src/session/agg_resolver.{h,c}` (`agg_sym_resolver_create(Symbols*, const Session*)`,
  `agg_sym_resolver()` gives the `AggResolver`, `_destroy`, `_import_calls`); one per building thread
  (private cache, no locks); stub answers cached per (process, `session_map_version`, stub image,
  func_start), dropped when the generation changes or the cache half fills; an unresolved or pending stub
  keeps its own key (PROVISIONAL when pending); `is_system` = SYSTEM or CACHE_REGION flag from
  `module_info`; `name_matches` looks the key up by (module, start) and tests the real function's name
  (inlined: `inl_name`; unresolved: the fallback text). Tests: `tests/test_agg_resolver.c` (fake
  `SymbolsOps`, stub before and after a dlclose and a dlopen of a second build, inlined keys, pending),
  `tests/test_agg_filters.c` (both sample orders for collapse state, hide+collapse, waiting mode, second
  fold). Details: AGG_FUNC_PROVISIONAL is also set on a pending stub's own key (answer cached per
  generation); `is_system` is true for any SYM_MODULE_CACHE_REGION key; a leaf stub in waiting mode folds
  with the module map at the wake time (the wait sample's time); `name_matches` is never called for
  process, truncated or no-module keys; a SYM_NO_FUNC key is (`SymLookup.module`, `image_offset`), so the
  image inside a read cache is keyed on its own offset (module filter works), and it carries
  `AggFuncKey.reserved = 1` so `name_matches` tests the fallback text instead of looking the address up
  again without the return-address flag. Not reviewed.

- [x] **T2g. Incremental folding and worker rebuilds (§4.4).**
  Goal: fold only new samples into the current aggregates each frame; on a query change, rebuild on
  a worker thread while readers keep the previous result, then swap; cancel a rebuild that a newer
  query has overtaken. Names arriving later (symbol generation change) trigger a rebuild only where
  grouping depends on names.
  Context: plan §4.4, §4.7 threading model; T2d, T2e, T2f Notes.
  Done when: a test shows incremental results equal to a full rebuild after every batch; a test
  changes the query repeatedly during ingest under ThreadSanitizer with no report; build and ctest
  pass.
  Needs: T2d, T2e, T2f.
  Agent: systems.
  Notes:
  Names: `src/session/agg_live.{h,c}` (`AggLive`, `AggLiveKind` PROFILE/WAITS/CHART/TIMELINE,
  `agg_live_create/destroy/set_query/set_window/frame/current/serial/status/busy/wait_idle/builds/drop/rebuild`),
  `tests/test_agg_live.c` (ctest `agg_live_tsan`, not on MSVC). aggregate_tree.c: dirty list of changed leaves,
  `reserved` marks on AggFunction/AggEdge are chain marks (views must not read them).
  Decisions: one AggLive per result kind per session, own worker and serial; one AggSymResolver per AggLive,
  UI passes its own to `agg_live_frame`. UI folds pass no cancel; fold or build out of space drops the result and
  sets AGG_NO_SPACE until next query. Rebuild with same serial when symbol generation passes the one at build
  start and the result depended on provisional keys, no-function keys, inlined frames or name_matches; only
  when worker idle. Timeline rebuilds when window changes or new data arrives in window. Clear: call
  `agg_live_drop` before (steps 1-2), `agg_live_rebuild` after epoch advances (step 4); while dropped no build
  is posted. Assumed: resolved (module, func_start) keys and system flags do not change later.
  Limits: agg_live_tsan runs only test_generation, test_leaf_race, test_threads (whole file >30 s under TSan);
  TSan does not cover drop/rebuild during a running build or AggSymResolver; same-serial rebuild ending in
  AGG_NO_SPACE keeps old result and stops refreshes until next set_query/rebuild; 4+ threads per session; a
  search string over 1 MB gives AGG_NO_SPACE. Reviewed, two problems (build during clear, lost splice) fixed
  with tests; ticked without a re-review.

- [x] **T2v. Verify phase 2.**
  Goal: clean build and tests with all of phase 2 landed; add a benchmark test that ingests ten
  simulated minutes at 10 kHz and prints bytes per sample and fold time per frame.
  Context: plan §4.3 (30 bytes of frames per sample without deduplication).
  Done when: clean build, ctest passes, the benchmark's numbers are in the report.
  Needs: T2c, T2g.
  Agent: implementer.
  Notes:
  Names: `tests/test_bench.c` (`test_bench`), in prof_tests. Clean rebuild no warnings, ctest 4/4 (prof_tests ~25 s).
  Numbers (Debug, 600 s at 10 kHz, 6,000,000 samples, 13.4 frames/sample): 33.57 bytes/sample (data arena 33.54, tables
  0.03; the SessionCpuSample is 24 bytes, the rest is slack in the last doubling SegArray chunk, 30.5 at 100k samples);
  107.3 bytes of frames without dedup; fold 75 ns/stack-frame, 1.0 us/sample, 161 us per UI frame (160 samples), max
  681 us. Only agg_profile_fold timed; synthetic workload (one thread, 256 shapes, 8-19 deep). `PROF_BENCH_SECONDS=N`
  shortens it; wall ~9 s. Known: `test_prof_dump` may leak a `profiler-helper --fake` when interrupted (not investigated).

---

## Phase 3: symbols

Behaviour: none visible. Needs only T0v, so it may run alongside phases 1 and 2. Every check here
compares against Apple's tools (`nm`, `atos`, `dwarfdump`, `dyld_info`) on `build/spike_target` and its
dSYM, with no root.

- [x] **T3a. Mach-O reader.**
  Goal: `src/symbols/macho.c`: map a file, pick the slice for the host architecture from a fat
  binary, and read UUID, segments, the symbol table, `LC_FUNCTION_STARTS`, and stub sections named
  as `DYLD-STUB$$name`. For a stripped binary, function boundaries come from function starts. Every
  offset read from the file is bounds-checked.
  Context: plan §3.4 last bullet, §3.5 first bullet, §5.4 item 8; `symbols.h`.
  Done when: a test compares names and addresses with `nm -n` for `build/spike_target`, and function
  starts with `dyld_info -function_starts` for a `strip`ped copy; truncated-file tests do not crash
  under AddressSanitizer; build and ctest pass.
  Needs: T0v. **PARALLEL** with R3, R4, T3b.
  Agent: implementer.
  Notes: `src/symbols/macho.{h,c}`, `tests/test_macho.c`. API: `MachOWant {cputype, use_subtype,
  cpusubtype, uuid}`; `macho_open(m, path, const MachOWant*, arena)`, `macho_open_mem(m, bytes, size, want,
  arena)`; NULL want = host cputype, first slice (arm64, not arm64e, in system fat files): callers must pass
  the UUID from the image event, and `MACHO_CPU_X86_64` for Rosetta. Slice score: UUID 100, exact subtype 20,
  low-24-bit subtype 10. `macho_open` preads the chosen slice into an owned heap buffer (no mmap, no SIGBUS);
  names valid until `macho_close`, so the resolver (T3f) interns what it needs and closes early. Import slots
  keep their index (bad name = ""). Symbol ties sort by `nlist_index`. `macho_exports_walk` returns false if
  a subtree was skipped for a name over min(trie size, 1 MiB). Shared-cache images cannot use
  `macho_open_mem` (offsets are cache-relative): T3d. Verified identical to nm, dyld_info and otool on
  system libs incl. 395k-symbol libclang. Not in SPEC.md: the `MachOWant` signature. Cosmetic: the
  `MachOWant` comment's "arm64e vs arm64e.x1" example for the low-24-bit match is wrong (real subtypes
  0x80000002 vs 0x8000000C differ in the low bits); fix when next touched.

- [x] **T3b. DWARF line tables.**
  Goal: `src/symbols/dwarf_line.c`: parse `.debug_line` (DWARF 4 and 5) from a section given as
  bytes, to a sorted address-to-file-and-line table.
  Context: plan §3.3 row Source, §3.5; `symbols.h`.
  Done when: a test compares the table for `build/spike_target.dSYM` with `dwarfdump --debug-line`;
  build and ctest pass.
  Needs: T0v. **PARALLEL** with T3a, R3, R4.
  Agent: implementer.
  Notes: `src/symbols/dwarf_line.{h,c}`, `tests/test_dwarf_line.c`. Rows sorted by address; rule:
  a sequence with decreasing addresses is dropped; after sorting by (start, end, program order) a sequence
  starting below the previous kept end is dropped whole; counted in `dropped_seqs`. Check `bad_units`
  (parse returns true on malformed input) and `paths_dropped` (path text capped at ~64x .debug_line +
  .debug_line_str). Row `file` index is global: DWARF file number + the unit's first slot. DWARF 2-4
  directory 0 is NOT prefixed: T3c must apply `DW_AT_comp_dir`. `DW_LNE_define_file` not followed (file =
  `DWARF_LINE_NO_FILE`); op_index and discriminator not stored; forms understood: string, strp, line_strp,
  udata, data1/2/4/8/16, block (others skip the unit). dwarfdump comparison covers `spike_target` only
  (101 rows, prints SKIPPED if dsymutil fails); multi-unit cases are in the hand-built `test_two_units`.
  Reviewer's last note (v5 empty-format test layout) was fixed and the test shown to fail without the fix;
  ticked without a final review round. Needs one full `cmake --build && ctest` confirmation in the next
  task that builds.

- [x] **T3c. dSYM lookup and inlined functions.**
  Goal: find a dSYM by UUID next to the binary and in the search paths; reject a UUID mismatch; walk
  `.debug_info` far enough to list functions and their inlined subroutines with call file and line.
  Context: plan §3.5 bullets 1 and 4; T3a and T3b Notes.
  Done when: a test resolves addresses in `build/spike_target` and matches `atos -i -o` for name,
  line and inlined frames (build the target with `-O2 -g` so that inlining occurs); a dSYM from a
  different build is refused; build and ctest pass.
  Needs: T3a, T3b.
  Agent: implementer.
  Notes: `src/symbols/dsym.{h,c}`, `tests/test_dsym.c`; CMake target `spike_inline` (`tools/spike/target.c`
  at `-O2 -g`, `SPIKE_INLINE_PATH`): `spike_target` stays `-O1 -fno-inline` for T3a/T3b (deviation from the
  Done-when wording). API: `dsym_find`, `dsym_file_uuid`, `dsym_open`, `dsym_open_mem`, `dsym_close`,
  `dsym_lookup`, `dsym_error_string`; types `Dsym`, `DsymFrame`, `DsymError`. `dsym_lookup(offset)` returns
  frames innermost first ending with the real function; `decl_file/decl_line/func_start` for T3f identity
  (func_start = first range's start, may not be the entry point for DW_AT_ranges functions). `dsym_find`:
  beside the binary, beside enclosing bundles (4 levels), then search paths (.dSYM bundle or a directory of
  them, 65536-entry cap); returns MISMATCH when it saw dSYMs with other UUIDs (settings panel: "dSYM is from
  a different build"); it rescans a directory per call, so T3f may keep a UUID index built with
  `dsym_file_uuid`. `dsym_open` with cputype 0 = host CPU: a Rosetta module reports MISMATCH unless T3f
  passes its cputype. Use `Dsym.image_base` (vmaddr of the segment named __TEXT, since newer dsymutil copies
  __eh_frame in and __TEXT then has fileoff != 0), NOT `MachO.image_base` (fileoff==0 rule is wrong for
  MH_DSYM). Check `bad_units`, `bad_lines`, `truncated` after open. Names: DW_AT_linkage_name else name,
  following abstract_origin/specification (8 hops); linkage name has one underscore less than the symbol;
  C++ stays mangled (atos demangles); per §4.8 the real function's name should come from the dSYM's
  symbol table: not done, T3f decides. DWARF 4 and 5 read; type/skeleton units skipped; abbrev budget
  counts bytes parsed (parallel-linker dSYMs have one table per unit; test `check_parallel` with 201 units).
  Verified against `atos -i -o`: 224-255 addresses on spike_inline, 543 on 3-unit builds, 12,966 on a large
  one; ~255,000 damaged files clean under ASan/UBSan. Last round (test fixture with __eh_frame, budget fix)
  was checked by the worker (test fails with the fix reverted), not re-reviewed.

- [x] **R3. Research: dyld shared cache and its local symbols.**
  Goal: report `docs/research/shared-cache.md`: how to find the cache files for the running system,
  map an address in the shared region to an image and its symbols, and read the local symbols file
  for names missing from the images' own tables.
  Context: plan §5.4 item 6 (two `libsystem_m` functions without names), item 4 ("one address per
  boot").
  Done when: the report exists with layouts sourced from dyld, and a probe in `tools/spike/` that
  names one local-only symbol on this machine. Met by the corrected finding: this OS has no
  local-symbols file and `libsystem_m` has no local symbols; the probe names a local in `libsystem_c`.
  Needs: T0v. **PARALLEL** with T3a, T3b, R4.
  Agent: researcher.
  Notes: Report `docs/research/shared-cache.md`, probe `tools/spike/dsc_spike.c` (`-uuid` mode runs
  unprivileged). Findings for T3d/T3e: macOS 27 has no local-symbols file; locals sit in each image's own
  symbol table and `libsystem_m` has none. The two unnamed hot `libsystem_m` functions are the sin/cos
  kernels reached by branch: name them `module+0x<function start>`, never preceding symbol+offset
  (dyld_info says `_tanl+...`, wrong). They have no prologue and run in sin's frame, so a link-register
  splice there would duplicate `burn_sin`: use as T3e's no-duplicate-frame test. Identify the cache from the
  `MODULE_SHARED_CACHE` event UUID and base (no task port), choosing the file by header UUID. Cache
  images carry no bind info: `resolve_import` uses the undefined symbols (LC_DYSYMTAB range). `/usr/lib/dyld`
  is in the cache with no LC_ID_DYLIB. Executable mappings with no image (stub islands) must return
  `<cache>+0x...`, not crash. Alias rule: exported name, then without `l` suffix, then lexically smaller.
  Old headers (`mappingOffset <= 0x1c0`) and main-file local symbols are read from dyld source only,
  unverified. Plan §5.4.6 and §4.8 rewritten; T3d Done-when replaced.

- [x] **T3d. Shared cache reader.**
  Goal: `src/symbols/shared_cache.c`: implement R3's approach behind `symbols.h`.
  Context: R3 report; plan §5.4 item 6; T3a Notes.
  Done when: a test resolves `sin` and `sqrt`, taken from the running test process with `dlsym`, to `libsystem_m.dylib` with the right image offset and the alias the reader's rule picks. It resolves `___findenv_locked` (a local in libsystem_c's own symbol table). It checks every function start of `libsystem_m` against `dyld_info -function_starts`: exact names for named starts, `libsystem_m.dylib+0x<off>` for unnamed ones, never `_tanl+...`. An address in a cache stub range returns an answer, not a crash. A cache file with a different UUID is refused. The `.symbols` and old-header paths are tested on synthetic files. Build and ctest pass. No hardcoded addresses in tests.
  Needs: R3, T3a.
  Agent: implementer.
  Notes: `src/symbols/shared_cache.{h,c}`, `tests/test_shared_cache.c`. Standalone reader: T3f owns one
  `SharedCache` per UUID and registers each image as a `SymModule`. API: `shared_cache_open/close/find/
  lookup/fallback/import/export/find_image/image/image_info/mapping/base`. `shared_cache_lookup` takes the
  offset from the cache base (runtime address - registered base). Statuses NAMED, UNNAMED (caller writes
  `module+0x<func_start>`), NO_FUNC, OUTSIDE (caller writes `<cache>+0x..` via `shared_cache_fallback`), BAD.
  Names raw (leading underscore), point into the mmapped files: valid only while open, copy before close;
  SIGBUS if a cache file is truncated (files are on the sealed Cryptex volume). Single-threaded per
  `SharedCache`, even const-looking accessors (`load_image` writes lazily): T3f must serialise. Aliases:
  23 of libsystem_m's starts get a different (valid, same-offset export) alias than dyld_info prints; local
  `.cold.N` aliases pick the lexically smaller name. `shared_cache_find_image` matches the imagesText path.
  Base = header sharedRegionStart (0xE0); equals mappings[0].address here; Intel/DriverKit layouts unchecked.
  `.symbols`/old-header paths only on synthetic files. The real-cache test needs `dyld_info` (fails, not
  skips, without CLT) and skips if the running cache's file is absent. Function-start array sized fs_size*8
  per image (upper bound). Verified by reviewer: 343/343 libsystem_m starts, 18,882 stub-range pages,
  UUID refusal, ~60k fuzz iterations clean.

- [x] **R4. Research: recovering a frameless leaf's caller.**
  Goal: report `docs/research/leaf-unwind.md`: how to decide, from compact unwind information (and
  DWARF CFI or prologue scanning where that is absent), whether the sampled pc is in a function or
  a region of one where the caller is only in the link register, on arm64; the x86_64 equivalent;
  and where the splice should happen given that ingest must not block on reading module files.
  Context: plan §5.4 item 1; spike `report`, the "link register" counters; §4.7 threading model.
  Done when: the report exists and its rule, applied by a probe to the spike's saved report or a
  recorded trace, accounts for the 17% of samples the plan cites.
  Needs: T0v, T1c. **PARALLEL** with T3a, T3b, R3.
  Agent: researcher.
  Notes:

- [x] **T3e. Link-register splice.**
  Goal: implement R4's rule: unwind-information reader in `src/symbols/`, and the splice at the
  point R4 chose, so that stored stacks include the leaf's caller. Samples that arrive before a
  module's unwind information is read must still end up corrected.
  Context: R4 report; plan §5.4 item 1; T3a and T2a Notes.
  Done when: on a recorded trace, the share of samples whose leaf caller is missing drops from about
  17% to under 1% by the spike's own measure, and no stack gains a duplicate frame; build and ctest
  pass.
  Needs: R4, T3a, T2a.
  Agent: systems.
  Notes: `src/symbols/unwind.{h,c}` (`UnwindRun`, `UnwindTable`, `UnwindImage`, `UnwindCode`, `unwind_image_from_header`,
  `unwind_build`, `unwind_state`, `unwind_compact_find`): a sorted run table per image (NONE/FRAME/LINK), built on the
  resolver worker when the image is read (`Tables.leaf`; file images from the slice's __TEXT + LC_FUNCTION_STARTS, cache
  images via the new `shared_cache_image_text`). `symbols.h`: `SymLeafState`, `SymbolsOps.leaf_state` (last member; a
  region answers for its image). `session.h`: `AggResolver.leaf_caller` (last member), `AggSplice`, `agg_splice_init`,
  `agg_splice` (`src/session/leaf_splice.c`); `agg_profile_fold` splices on-CPU and wait samples, the module filter and
  search see lr. `src/capture/macos/kdraw_replay.{h,c}` replays a .kdraw through the decoder (no kdebug types in the
  header). Tests `tests/test_unwind.c`, `tests/test_leaf_splice.c`. For T2e: every builder that walks a stack must call
  `agg_splice` and descend [parent chain, lr with AGG_RESOLVE_RETURN, leaf]; the leaf's tree node is then per sample, not
  cached. For T3f/T3v: leaf_state is PENDING like lookup, splice is "no" until the module is read (generation rebuild);
  a module map over AGG_SPLICE_MODULES (8192) gives no splice; lr in no module is spliced as a no-module frame.
  Deviations from R4: a function start without its own compact entry takes the covering entry's encoding (ld merges
  equal neighbours; R4's probe said "no info", corrected in leaf-unwind.md); epilogue class includes ldp/ldnp of any
  registers in every addressing form from sp (review fix); x86_64 STACK_IMMD counts as LINK for stack size field <= 1,
  not 0 (libunwind puts the return address at rsp + size - 8); autiasp is 0xD50323BF (the probe's 0xD503233F is
  paciasp); not implemented: the optional `bl` before lr check (arm64) and the x86_64 "bytes before the word are a
  call" condition (SPEC §5.4.1 says so). Result (prof_tests output): on-CPU caller missing 416/2362 (17.6%) -> 2
  (0.08%), 10k 3994/23495 (17.0%) -> 15 (0.06%); spliced 414 / 3979 (R4's counts); lr == frame 1 left alone 557 /
  5813; duplicates 0 (turning the frame-1 test off gives 557 / 5812 duplicates, caught). Wait samples on the recordings:
  668 of 672 and 660 of 663 spliced, 3 left per trace (lr == 0), no duplicates. The trace test supplies the module
  map itself (exe base by R4's most-common-pc rule, this boot's cache), drops the decoder's module events and re-maps
  after the target's exec. It prints "skipped" and passes when the machine no longer matches the traces (reboot, OS
  update, rebuilt spike_target): T3v must check the "leaf splice trace_*" lines show numbers, not "skipped". DWARF mode
  is checked on synthetic FDEs (incl. remember/restore_state) and confirmed against a real linker FDE by the reviewer;
  epilogue branch only synthetic. x86_64 only synthetic.

- [x] **T3f. Background resolver and late loading.**
  Goal: `src/symbols/resolver.c`: the `symbols.h` implementation that ties T3a, T3c and T3d
  together: lookups never block, modules are parsed on a worker thread in order of demand, results
  are cached per module UUID, the generation counter advances as names arrive, and adding a dSYM
  search path re-resolves modules that lacked debug information.
  Context: plan §3.5 bullets 2, 3 and 5; §4.8; T3a, T3c, T3d Notes.
  Done when: tests show a lookup returning `module+0x…` first and the name later, re-resolution
  after a search path is added, and a missing file degrading to offsets; ThreadSanitizer is clean;
  build and ctest pass.
  Needs: T3c, T3d.
  Agent: implementer.
  Notes:

- [x] **T3v. Verify phase 3.**
  Goal: clean build and tests; a tool `tools/prof_symcheck.c` that takes a binary and a list of
  addresses and prints what the resolver returns, and a test that diffs it against `atos` for every
  function in `build/spike_target`.
  Context: T3f Notes.
  Done when: clean build, ctest passes, the diff is empty.
  Needs: T3e, T3f.
  Agent: implementer.
  Notes:
  Names: `tools/prof_symcheck.c` (target `prof-symcheck`, `[-l LOAD] [-r] BINARY ADDR...`), `tests/test_symcheck.c`
  (`test_symcheck`, arm64, load 0x100000000, nm T/t symbols at start and start+4, atos under perl alarm 30).
  Results: clean build 0 warnings, ctest 4/4, `symcheck: 8 functions (x2 addresses) match atos`. Traces re-recorded
  2026-12-20 (the old ones were deleted when a worker wiped `build/`; workers must use a temp build dir): leaf splice
  trace_1k missing 331 (16.31%) -> 1 (0.05%), spliced 330; trace_10k 4037 (17.15%) -> 9 (0.04%), spliced 4028.
  Two test assumptions fixed (no src change): module_events skips on-disk dyld checks when exec is >= DECODE_HOLD_NS
  (50 ms) before the first dyld event (trace_1k exec took 274 ms); leaf splice "duplicate" now means same return
  address in same module (a recursive function is legal; counted separately).
  OPEN QUESTION for the person: after a slow exec (> 50 ms) samples in the on-disk dyld get no module; attributing them
  would change the hold design (decode.h, plan §5.4.5). Not done.

---

## Phase 4: GUI

Behaviour: the application becomes usable. Every view is checked by an agent on synthetic data through
a screenshot; live capture is checked by the person at the end.

- [x] **T4a. Application shell and view interface (new plan §4.9).**
  Goal: `src/ui/app.c`: window, dockspace with saved layouts, one empty docked panel per view of
  §3.3, a toolbar and a status line. `profiler --fake` starts `profiler-helper --fake` and ingests
  its stream; without it the GUI connects to a running helper and says plainly when there is none.
  `profiler --fake --screenshot <png> [--view <name>] [--at <seconds>]` renders deterministically
  and exits. Define the view interface: one file and one draw function per view, and a shared view
  state (current query, selected function, on-CPU or waiting, follow or frozen) that views read and
  change. Write it into the plan as §4.9.
  Context: plan §4.1, §4.4, §4.5, §4.7; `cui_dockspace_begin` in `modules/CUI/include/cui/cui.h`;
  `modules/CUI/tests/screenshots.c` for offscreen rendering; T1b and T2g Notes.
  Done when: the screenshot command writes an image showing the docked empty panels and a sample
  count in the status line; two runs give identical images; build and ctest pass.
  Needs: T1b, T2g, T3f.
  Agent: ui.
  Notes: Names: `src/ui/app.{h,c}` (`App`, `app_create/frame/screenshot`, view table `k_views`), `feed.{h,c}` (ingest thread owns
  helper connection, stays writer until quit, serves clear, accepts new `feed_connect`; `feed_send`), `view.h/.c`
  (`ViewCtx`, `ViewDesc`), `view_state.{h,c}`, `view_*.c` placeholders, `config_dir.{h,c}`, `args.{h,c}`
  (`ui_parse_seconds`), tests `test_view_state.c`, `test_feed.c`; SPEC §4.9. New view: file in CMake, `view_<name>_draw` in
  view.h, one line in `k_views` (title = identity in saved layouts). Query changes post to all four AggLive at the start of
  next frame. Clearing: `agg_live_drop`, `session_request_clear`, `agg_live_rebuild` (§4.7). Screenshots: dark, scale 1,
  60 frames, need `--fake`, never touch layout.txt. Limits: feed_send commands queued at stream end are dropped silently
  (T4c); screenshot settle waits for AggLive only, not the resolver (T4e+); timeline width is the whole viewport, T4d
  should pass panel width; killing profiler before connect can leave `profiler-helper --fake --once` and its temp dir;
  `--view` first prefix match; out-of-memory stop path untested. PERSON: open `build/profiler --fake` once (docking, layout
  save, Follow, View > Reset layout) and `build/profiler` with no helper. Reviewed, six problems fixed; ticked without a
  re-review.
  Notes:

- [x] **T4b. Launch dialog and recent targets (§3.1).**
  Goal: a launch panel with executable (native file dialog), arguments, working directory and
  environment; every launch configuration persisted in the user's own config directory; the recent
  list with missing executables in red, remove-one and clear-all.
  Context: plan §3.1; `cui_file_dialog_opts` in `modules/CUI/include/cui/cui_app.h`; T4a Notes.
  Done when: a test round-trips the recents file, including arguments with spaces and quotes; a
  screenshot shows a list with one missing entry in red; build and ctest pass.
  Needs: T4a. **PARALLEL** with T4c to T4k (all share the view registration in `src/ui/app.c`).
  Agent: ui.
  Notes:
  Names: `src/ui/recents.{h,c}` (`LaunchConfig`, `RecentList`, `recents_add/remove/clear/format/parse/load/save`,
  `launch_split_args`, `launch_build_command`, `launch_resolve_exe`, `launch_config_equal`), `src/ui/view_launch.c`,
  `tests/test_recents.c`; `ViewCtx` gained `feed`, `screenshot`, `rate_hz`, `cmd_seq` (one app-owned counter for every
  command). Panel "Launch" starts closed (View menu). Recents file `recents.txt` in the config dir. Launch sends the
  GUI's environment with the user's NAME=value lines on top, the toolbar rate, wait stacks and child following on; the exe
  path is made absolute by realpath at launch (helper does chdir then execve, no PATH search). Launch works only in
  FEED_CONNECTED. Limits: a launch is added to recents when queued even if the helper refuses; a bad recents.txt loads empty
  and the next launch overwrites it; the existence check runs access() on the UI thread about once a second; the native file
  dialog blocks; recent entries are centred (CUI list item has no colour). Reviewed, four problems fixed with tests; ticked
  without a re-review. PERSON (T5a): Browse dialogs, a real launch, recents across restarts.


- [x] **T4c. Attach picker and capture controls (§3.1, §3.2).**
  Goal: a process picker with a name filter; toolbar controls for pause, resume, clear and sample
  rate (1 kHz default, up to 10 kHz); visible notices for lost events, "trace session in use by
  another tool", target exit and capture stopped for memory.
  Context: plan §3.1 Attach, §3.2, §5.3; §4.6 commands; T4a and T2c Notes.
  Done when: screenshots show the picker filtered by a name, and the toolbar with a lost-events
  notice from the synthetic stream; build and ctest pass.
  Needs: T4a. **PARALLEL** with T4b, T4d to T4k (shares `src/ui/app.c`).
  Agent: ui.
  Notes: Names: `capture/proclist.{h,c}` (+ `macos/proclist_macos.c`, `proclist_none.c`), `ui/attach_list.{h,c}`, `ui/notices.{h,c}`,
  `ui/view_attach.{h,c}` (panel "Attach", closed in the first layout), `app.c` `capture_controls`, `notices_row`, `clear_step`, `send_cmd`;
  options `--attach-filter <text>`, `--clear` (screenshot); `tests/test_t4c.c`. SPEC 4.9 "Capture controls", "Notices", "Attach picker".
  Clear protocol is implemented (stale frames, zero snapshot, range reset to follow). Limits: attaching after a capture ended needs a
  new Session and Feed (not built); pause, rate and attach replies are shown only when refused; CUI's toolbar cycle wraps a label with a space ("1 kHz"
  shows "1 k..."), so rates read "1kHz"; the clear and live Pause/Resume/Attach clicks run only in a window, PERSON to try against
  `profiler --fake` and a real helper.
  Review round: only the newest command reply is kept (an earlier refusal is lost); a refusal notice stays until the next command, even
  after a successful launch from the Launch panel; Attach clears the selection when sent (no double send) and whenever the chosen process
  (pid and name) is gone or filtered out; Clear is disabled when FEED_LOST_HELPER; a full feed queue shows a notice; the process list
  refresh (about 0.6 ms) runs on the UI thread once a second.

- [x] **T4d. Timeline view.**
  Goal: one lane per thread grouped by process showing running, waiting and preempted time, the CPU
  usage graph above, drag to select a time range (which sets the query), follow-the-present with a
  freeze toggle. Use the trace view; use a canvas for the lanes if it cannot draw three states
  densely.
  Context: plan §3.3 row Timeline, §4.5; `cui_trace_view`, `cui_line_chart_ex` in `cui.h`; T2e and
  T4a Notes.
  Done when: a screenshot at a fixed time shows both synthetic processes, the callback thread mostly
  running and the waiter mostly waiting; a second with a selected range; build and ctest pass.
  Needs: T4a. **PARALLEL** with T4b, T4c, T4e to T4k (shares `src/ui/app.c`).
  Agent: ui.
  Notes: `src/ui/view_timeline.c`; `ViewState.timeline_px` (panel width, written by the view); the timeline window is now always the whole capture (selection is the query range); `--from <s>` screenshot option; default layout top share 0.26 to 0.38. Shift+drag selects (CUI trace view). Screenshots `/tmp/t4d/a.png`, `b.png`. Review fixes applied (zoom latch, mark clamping, --from < --at, epoch reset, chart alignment, no per-drag timeline rebuild). No live-window check was made. The filter bar is drawn only when !only_view, so `--view` screenshots never show it. After Clear, `clear_step` calls `agg_live_rebuild` with the old epoch's lists and `view_filters_reset_lists` then posts a second build in the same frame (one wasted build, result correct). `--filter` search text is trimmed. Not ticked.

- [x] **T4e. Call tree view.**
  Goal: top-down tree table with total, self, sample count and module columns, sortable, with
  "expand hot path". Selecting a row sets the shared selected function.
  Context: plan §3.3 row Call tree, §4.5; `cui_tree_table_begin` in `cui.h`; T2d and T4a Notes.
  Done when: a screenshot with the hot path expanded shows the two burn functions near 3:1; build
  and ctest pass.
  Needs: T4a. **PARALLEL** with T4b to T4d, T4f to T4k (shares `src/ui/app.c`).
  Agent: ui.
  Notes: `src/ui/view_call_tree.c`, `src/ui/func_label.{h,c}` (shared name/module/time text for views; added to the profiler target in CMake), `settle_symbols` in `app.c`; SPEC 4.9. Open state is a sorted set of path hashes; the node array covers open rows only. Screenshot `build/profiler --fake --screenshot /tmp/shots/ct1.png --view call-tree` shows sin path 108 ms and sqrt path 36 ms (3:1), two runs byte-identical. Fake stream modules have no file, so names are `target+0x1224` fallbacks. No unit test added (view only). Limits: no horizontal scroll tuning, double click does nothing, no context menu. Review fixes: automatic expansion redoes itself when the result's symbol generation changes until the user opens or closes a node (provisional keys change identity when resolved; user-opened nodes and the selected node under provisional keys do not survive a regroup); keyboard cursor stored as a path hash; sibling labels formatted once per level before sorting; hot path budget counts only hashes added by that call and the open set is pruned against the tree when it passes 4096; Clear (`vc->stale`) resets open set and auto expansion; `view_format_ns` moved to `src/ui/fmt_ns.{h,c}` (still declared by `func_label.h`), seconds from 1e9 ns with two decimals below 10 s, test `tests/test_fmt_ns.c`; `settle_symbols` timeout prints to stderr and `app_screenshot` returns 1. Names in the fake stream are offsets inside functions (burn_sin+0x10 = target+0x1110); burn_sqrt shows under _pthread_start, not callback_thread, because the tree has no lr splice (T2d, not this task). Node array, scratch and open set use malloc/realloc as UI state.

- [x] **T4f. Functions and caller/callee views.**
  Goal: the flat function list sorted by self time, each row expanding to its callers; and the
  caller/callee view for the shared selected function, callers above and callees below.
  Context: plan §3.3 rows Functions, Caller/callee; `cui_tree_table_begin`; T2d and T4a Notes.
  Done when: screenshots of both views on synthetic data, the second with a burn function selected;
  build and ctest pass.
  Needs: T4a. **PARALLEL** with T4b to T4e, T4g to T4k (shares `src/ui/app.c`).
  Agent: ui.
  Notes: `src/ui/view_functions.c`, `src/ui/view_caller_callee.c`; SPEC 4.9. Screenshots `build/profiler --fake --screenshot /tmp/shots/t4f_functions.png --view functions` (first row opened) and `/tmp/shots/t4f_caller.png --view caller` (top self function selected, a screenshot-only default); runs are byte-identical. Name and module sorts format each text once into a pool before qsort, every frame (not cached across frames). Caller/callee cursors reset when the selection generation changes. Edges and the inverted tree include the process node, so "No callers: a root of the stack" never shows in practice. Samples in Functions is the function's total for a function row but the path's for an inverted row. Opening a row by caller edges merges all contexts, so a nested edge row's Total is that pair's time in every context. The keyboard cursor and clicked-row highlight can land on another function when a live rebuild re-sorts (same as the call tree). Per-frame scratch (nodes, rows, open set) is UI state grown with realloc. Not tested with callees (the fake burn functions are leaves). PERSON: click through Functions to Caller/callee in the window.

- [x] **T4g. Flame graph and flame chart.**
  Goal: the aggregated flame graph (width is sample count) and, as a second mode, the time-ordered
  per-thread flame chart. Clicking a frame sets the shared selected function.
  Context: plan §3.3 row Flame graph, §4.5; `cui_flame_graph_ex` in `cui.h`; T2d, T2e and T4a Notes.
  Done when: screenshots of both modes on synthetic data; build and ctest pass.
  Needs: T4a. **PARALLEL** with T4b to T4f, T4h to T4k (shares `src/ui/app.c`).
  Agent: ui.
  Notes:

- [x] **T4h. Waits view.**
  Goal: wait stacks ranked by total time waited, with wait count and the threads that most often
  ended the wait; interrupt wake-ups shown as such, not as a thread.
  Context: plan §3.3 row Waits, §5.4 item 7; `cui_tree_table_begin`; T2e and T4a Notes.
  Done when: a screenshot shows the synthetic waiter's stack first with the callback thread as its
  waker; build and ctest pass.
  Needs: T4a. **PARALLEL** with T4b to T4g, T4i to T4k (shares `src/ui/app.c`).
  Agent: ui.
  Notes: `src/ui/view_waits.c`, `src/ui/waits_rank.{h,c}` (pure ranking and share helpers), test `tests/test_waits_rank.c`; SPEC 4.9. Screenshot `build/profiler --fake --screenshot /tmp/shots/t4h_waits.png --view waits` (heaviest stack opened, a screenshot-only default): the sleeping stack first, 141 ms, 36 waits, ended by `callback (tid 1002)` x35 plus one with no wake-up and one of unknown length; the second stack's 35 waits are all interrupt wake-ups. Two runs byte-identical. Tree table rows: stacks; children are wakers (count, then time, then creation order, the same in the Ended by column), then interrupt and no wake-up rows, then "Of these, length unknown", a subset of the stack's count (its waits are also under a waker, interrupt or no-wake-up row), so children add to more than the count by that row. Review fixes: Collapse all sets a flag applied before the next frame's tree is built; open-set pruning is one binary search per top row and runs only when the set exceeds 4096 and twice the stacks. Clicking a stack whose leaf is a process or truncated node calls view_deselect, so nothing is highlighted; a clicked waker row never shows as selected (flags are rebuilt every frame); every stack row's path hash is recomputed by walking to the root each frame (O(stacks x depth)); labels only for visible rows. Scratch and open set are UI state grown with realloc. Not tested with many stacks or live data. PERSON: click rows and sort headers in the window.

- [x] **T4i. Source view.**
  Goal: the selected function's source file with per-line sample counts and heat in the gutter;
  a clear message when there is no debug information or the file is missing.
  Context: plan §3.3 row Source, §3.5 last bullet, §4.5 last line; `cui_code_editor_opts` in
  `cui.h`; §4.8; T4a Notes.
  Done when: a screenshot on a fixture (a small C file plus hand-written line counts) shows the
  gutter; a second shows the no-debug-information message; build and ctest pass.
  Needs: T4a. **PARALLEL** with T4b to T4h, T4j, T4k (shares `src/ui/app.c`).
  Agent: ui.
  Notes: `src/ui/view_source.c`, `source_file.{h,c}` (bounded, sanitised, no-symlink read), `source_heat.{h,c}` (hits to lines, heat level), `source_cache.{h,c}` (worker thread, 4 files), test `tests/test_source.c`; `ViewCtx.source` added; SPEC 4.9 "Source view". Screenshots `PROFILER_SOURCE_FIXTURE=1 build/profiler --fake --screenshot /tmp/shots/t4i_source.png --view source` (built-in fixture, gutter) and `build/profiler --fake --screenshot /tmp/shots/t4i_nodebug.png --view source` (no-debug-information message); two runs byte-identical. GAP: `agg_source_*` has no implementation and `AggLive` no kind, so live counts are not wired (`vc->source` is NULL; the view shows the file without counts). Needs a session task (builder, then an AggLive kind and one `vc.source =` line in `app.c`). Text is drawn on a canvas: CUI has no gutter annotation in `cui_code_editor`. PERSON: wheel, shift-wheel and strip click in the window; a real dSYM file on disk. Review fixes: a symlinked directory in the path now gives "not shown: symbolic link" (fstatat after ENOTDIR or ELOOP; a doubled root slash is normalised); scroll and column counts are clamped by pure `source_scroll_clamp` and `source_cols_fit` before any unsigned conversion; C1 controls (U+0080..9F) become `?`; the fixture refills after a Clear and its counts are burn_sqrt's. Known limits: the loader thread is detached and never joined (deliberate: a read stuck on a network mount must not hang exit); a failed file is retried every 2 s, so its message may flicker; one stalled read holds up every load (single worker, no cancel); once wired, `source_heat_collect` runs up to 20000 lookups on the UI thread at most every 20 frames, unmeasured; a debug path of 1024 bytes or more gets its own "not opened" message.

- [x] **T4j. Filter bar.**
  Goal: controls that edit the shared query: thread, process and module filters, hide or collapse
  system libraries, function-name search, the on-CPU or waiting switch, and the inlined-frames
  toggle.
  Context: plan §3.3 first and last lines, §3.4, §3.5 bullet 4; §4.9; T2f and T4a Notes.
  Done when: screenshots before and after "hide system libraries" show the call tree change; build
  and ctest pass.
  Needs: T4a. **PARALLEL** with T4b to T4i, T4k (shares `src/ui/app.c`).
  Agent: ui.
  Notes: `src/ui/filter_bar.{h,c}` (`view_filter_bar_draw`, `view_filters_reset`, `view_filters_reset_lists`), `src/ui/filter_ids.{h,c}` (sorted-id list ops, search trim, system mode, `--filter` parser), `tests/test_filter.c`; SPEC 4.9 "Filter bar". `--filter hide-system` screenshot: `build/profiler --fake --screenshot /tmp/t4j/a2.png --view call-tree --filter hide-system` against the same without `--filter` (b2.png): the libpthread frames vanish. Needed a screenshot-only `is_system` shim in `app.c` (fake libs are under /fake/lib). No time-range control (the timeline selection is the range). Not ticked.

- [x] **T4k. Symbol settings.**
  Goal: a panel listing dSYM search paths (add with the folder dialog, remove), persisted, and a
  per-module table showing where each module's symbols came from (dSYM, symbol table, function
  starts, none). Adding a path re-resolves.
  Context: plan §3.5 bullets 1 and 3; §4.8; T3f and T4a Notes.
  Done when: a screenshot shows the module table for the synthetic modules; a test round-trips the
  search-path file; build and ctest pass.
  Needs: T4a. **PARALLEL** with T4b to T4j (shares `src/ui/app.c`).
  Agent: ui.
  Notes: `src/ui/view_symbols.{h,c}` (panel "Symbols", closed at first), `sym_paths.{h,c}` (validation, list, text form, load/save, `sym_source_text`), test `tests/test_sym_paths.c` (strings, plus files in a private HOME: round trip and mode 0600, symlink, FIFO, size limit, stale and symlinked `.tmp`, bad header, recents and layout through the same helpers); `ui_config_read/write` hardened (SPEC 4.9 "Symbol settings"). Screenshot `build/profiler --fake --screenshot /tmp/shots/t4k_symbols.png --view symbols` (7 synthetic modules, all "None" because the fake modules have no files; two fixture paths shown only). Known limits: a bad-header `symbol-paths.txt` loads empty and the next Add/Remove overwrites it; because of `O_NOFOLLOW` a symlinked `layout.txt`, `recents.txt` or `symbol-paths.txt` is ignored on read and replaced by a regular file on save (behaviour change); `make_dir` does not check the owner or 0700 of an existing config directory and `stat` follows a symlink there (pre-existing); invalid UTF-8, C1 controls and bidi overrides are accepted in paths (display only); a folder whose name ends in a space cannot be added (outer spaces are trimmed); two instances share the predictable `.tmp` name, so a save can fail, but the file is never half written; the settings file is read on the main thread at startup (at most about 33 KB); the folder dialog blocks the UI. PERSON: a real dSYM that matches a module should turn its source to "dSYM" after Add; the saved list across a restart; Browse.

- [x] **T4v. Verify phase 4.**
  Goal: clean build and tests with all views landed; a script `tools/shots.sh` that renders every
  view to `build/shots/`; look at each image and list anything that contradicts plan §3.3.
  Context: T4a to T4k Notes; plan §3.3 table.
  Done when: clean build, ctest passes, the script produces one image per view, the list of
  contradictions is in the report (empty or not).
  Needs: T4b, T4c, T4d, T4e, T4f, T4g, T4h, T4i, T4j, T4k.
  Agent: ui.
  Notes:
  Clean build in a temp dir: 0 warnings; ctest 4/4 (~58 s). `tools/shots.sh` renders 14 images to `build/shots/` (full, timeline,
  call-tree, call-tree-hide-system, functions, caller-callee, flame-graph, flame-chart, waits, source, source-nodebug, launch, attach,
  symbols), each command under perl alarm 30; refuses to start or finish with a profiler-helper running. Contradictions with §3.3:
  (1) Source per-line counts only from the fixture: `agg_source_*` unimplemented, no AggLive kind (T4i GAP; needs a session task);
  (2) flame caption "Width is time on CPU" vs §3.3 "sample count" (same at a fixed period; wording); (3) timeline: `main (1001)` is
  "no data" the whole run and other lanes start with "no data", no preempted segment seen (fake stream or rendering gap, unchecked);
  (4) timeline: "Clear selection" greyed and "0.000 s to now" after the stream stopped; (5) full layout at 1280x800: Waits and Source
  panels cramped, Caller/callee small. Not checked: the on-CPU/waiting switch on the single-view shots.



- [x] **T4l. Per-line source counts (AggSource).**
  Goal: implement `agg_source_create/fold/release` declared in `src/session/session.h`: for a selected function, hits per source
  line (a hit with self time is a pc, one without is a return address; the line comes from the first frame of the lookup, innermost
  first, in the shown file, so time in an inlined function lands on its call site). Add an `AggLive` kind for it and set
  `vc.source` in `src/ui/app.c`, so the Source view shows counts in a real run.
  Context: plan §4.7, §4.8, §4.9 "Source view"; T2d, T2e, T2g, T3f and T4i Notes; `src/ui/source_heat.{h,c}`.
  Done when: a test shows the incremental result equals a full build after every batch on the fake stream; a TSan test changes
  the selected function repeatedly during ingest with no report; the Source view screenshot with the fake stream shows counts
  not from the fixture (or says plainly why a fake module has no lines); build and ctest pass.
  Needs: T2g, T4i.
  Agent: systems.
  Notes:
    Done: `src/session/aggregate_source.c` (`agg_source_create/fold/release`), `AGG_LIVE_SOURCE`, `agg_live_set_func` (called every
    frame from `update_lives` with the selection), `AggResolver.image_offset` (optional last field; `sr_image_offset`), `vc.source`,
    `counts_line` in `view_source.c`. Hit offsets are pc-like (return address minus 1); `source_heat_collect` looks every hit up with
    flags 0. Tests: `test_source_live`, `test_source_threads` (in `agg_live_tsan`). Reviewer PASS (clean build, ctest 7/7).
    Open: `sr_image_offset` (shared cache) only tested via a stand-in; check in T5a. While a new function's build runs the subtitle
    says "the Source aggregate is not running" (misleading for a moment). Hits beyond `SOURCE_HEAT_MAX_HITS` (20000) are dropped
    without counting in `other_file`. A selection with a still-provisional name keeps it after symbols load: Source shows zeros
    until reselected. Per-line spread needs a real target with a dSYM (T5a).

- [x] **T4m. Start a new capture after one ends.**
  Goal: when a capture has ended, Launch and Attach build a new Session, AggLive results and Feed, and shut the old ones down in the
  order of plan §4.7 (drop, stop ingest, destroy); keep the query, layout and settings. Check that the helper serves a second
  capture and report what it does if not.
  Context: plan §3.1, §3.2, §4.7, §4.9; T4a, T4b and T4c Notes (`feed_destroy`, `app_create` builds one session, Launch works only
  in FEED_CONNECTED, Attach disabled after a stream ends).
  Done when: a test with the fake helper runs two captures in one app, the second after the first ended, with no leaked processes,
  arenas or threads and no TSan report; a screenshot shows a second capture's counts; build and ctest pass.
  Needs: T4b, T4c.
  Agent: ui.
  Notes:
    Done: see plan 4.9 "New capture". `app.c` has `open_session`, `close_session`, `begin_capture`, `restart_capture`,
    `app_send_command`, `app_request_capture`; `ViewCtx.send`; `--captures N` (screenshot). Tests: `app_cycle_test` and
    `app_cycle_tsan` (`tests/test_app_cycle.c`, built from the profiler's source list). The real helper's connection serves any
    number of captures; the GUI's one connection per capture needs a helper started without `--once`.
    Review fixes (rate control allowed in FEED_STOPPED; exit only if `open_session` fails; shared `feed_record_ok`; request-refusal
    test; `ViewCtx.reset_serial` resets Call tree/Functions for hidden tabs) were not re-reviewed. No retry after FEED_NO_HELPER
    (restart the GUI). The screenshot globals (`g_shim_symbols`, `g_real_is_system`) are set once per process; a second App in
    one process points at the first's destroyed Symbols (harmless until hide/collapse filters are used in that test).
---

## Phase 5: end to end

Behaviour: the real profiler on real targets. Most checks here need root and are for the person.

- [x] **T5a. Live run of the whole application. PERSON RUN.**
  Goal: write `docs/research/v1-acceptance.md`: a walk through every bullet of plan §3 on
  `build/spike_target` and on one real audio or GPU program, each with what to do and what to see.
  Context: plan §3 in full; phase 1 runbook; T4v Notes.
  Done when: the document exists and covers every §3 bullet. PERSON RUN: the person walks it with
  `sudo build/profiler-helper` and `build/profiler` and marks each line.
  Needs: G1, T3v, T4v, T4l, T4m.
  Agent: implementer.
  Notes:
    Person walked the acceptance document on a third-party app bundle on 2026-12-21 and ticked the box (results not recorded row by row). The file
    `docs/research/v1-acceptance.md` no longer exists (it was written, rewritten for that app, then missing by 2026-12-21 11:30;
    it was never tracked in git, so it cannot be restored). Per-line Source counts against a real dSYM and shared-cache offsets were
    not part of that walk (no dSYM), so they are unchecked on a real target.

- [x] **T5b. Overhead on the target (§5.5). PERSON RUN.**
  Goal: `tools/overhead_target.c`: a program with a real-time-priority callback at audio block rate
  that records each callback's lateness and duration and prints percentiles; a script that runs it
  alone, then profiled at 1 kHz and at 10 kHz.
  Context: plan §5.5 "Overhead on the target"; `tools/spike/target.c` `callback_thread`.
  Done when: the program builds and prints percentiles unprofiled. PERSON RUN: the script as root;
  the three sets of percentiles go into plan §5.1 or §5.5.
  Needs: G1. **PARALLEL** with T5a, T5c, R5, R6.
  Agent: implementer.
  Notes: new `tools/overhead_target.c` (`overhead_target [seconds [outfile]]`), `tools/overhead.sh`, CMake target `overhead_target` (macOS only). Person ran it twice as root; the first run was confounded by CPU-state drift (alone p50 work 2614 us vs 486 us) and discarded; the second is in plan §5.5: 1 kHz adds little, 10 kHz grows the tail (p99 work duration 2438 us vs 523 us alone). No reviewer agent run. prof-dump's thread table printed no rows in both runs (header only); not investigated.

- [x] **T5c. Compatibility self-test (§5.3) and attach without a task port (§5.4.4). PERSON RUN.**
  Goal: `profiler-helper --selftest`: launch a built-in known-shape workload, capture it, and check
  what plan §5.1 checked (sample count against prediction, wake-up attribution, expected wait
  stacks, a forced lost-events record), printing pass or fail per claim with the macOS version. Add
  a case that attaches to a process that refuses debuggers and checks that its own module is found
  from the trace stream.
  Context: plan §5.1, §5.3 "Private interfaces", §5.4 item 4, §5.5; T1h, T1i Notes.
  Done when: builds; the checks run against the fake backend in ctest. PERSON RUN:
  `sudo build/profiler-helper --selftest`; result recorded in plan §5.1.
  Needs: G1. **PARALLEL** with T5a, T5b, R5, R6.
  Agent: systems.
  Notes:
    Done: `profiler-helper --selftest [--fake]` (`src/capture/selftest.{h,c}`, `fake/fake_selftest.c`, `macos/selftest_macos.c`), ctest
    `helper_selftest_fake`, `build/profiler-selftest-hardened`. Person's root run on macOS 27.0.1: 26 passed, 0 failed (recorded in
    plan §5.1). No reviewer agent run. First run failed the lost-events claim (selftest flaw: stalled reading wrapped the buffer
    and overwrote the target's exec/new-thread records) and was fixed. Open: after a lost record a launched target's threads
    created during the lost stretch stay unrecognised (decoder limit, `test_after_lost`; likely fix is re-reading the thread list
    after a loss; not decided). In the lost run the capture reported 1.16 M wait samples and 1.24 M switches against 18k on-CPU
    samples in 3.65 s: implausible, not investigated. The second run printed "another tool (pid 23414) had the system trace
    session; the profiler took it over", probably a leftover from the first run.

- [x] **R5. Research: wait stacks on code that does not block (§5.4.3).**
  Goal: report `docs/research/stray-wait-stacks.md`: find the stray wait stacks in the recorded
  traces, show the events around each, and decide between "a wait inside the kernel such as a page
  fault" and "a flaw in sample-kind attribution", with the fix or the UI label that follows.
  Context: plan §5.4 item 3, §5.2 "Telling sample kinds apart"; `build/trace_*.kdraw`; T1e Notes.
  Done when: the report exists with the event sequences and a conclusion, or a root command that
  would settle it; plan §5.4 item 3 is updated.
  Needs: G1. **PARALLEL** with T5a, T5b, T5c, R6.
  Agent: researcher.
  Notes: Done 2026-12-20, no root needed. Cause: kernel emits a duplicate PERF_LZ_WAITSAMPLE on self re-selection
  (1 of 583, 18 of 692 wait stacks); fix is a decoder rule (no switch-out since the thread's last LZ: drop), about 20
  lines in `decode.c` + `decode_test.c`, to be scheduled (not yet implemented). Report: `docs/research/stray-wait-stacks.md`;
  probes `tools/spike/r5_stray/`.
  Notes: Fix implemented 2026-12-20 in `on_lz_wait` (`src/capture/macos/decode.c`, flag set in `on_switch`; the pended stack is swallowed in `on_gen_start`/`stack_finish`; counter `lz_spurious`: 1 and 19, wait stacks 582 and 674); test `test_lz_duplicate`.

- [x] **R7. Research: stack samples for followed children (after G1).**
  Goal: report `docs/research/child-stacks.md`: how to get stack samples for processes the target
  spawns, given kperf's action filter takes one pid. Options to test with throwaway probes: changing
  the filter as children appear, one sampling action per tracked process, a pid-set or task-level
  filter if kperf has one, sampling all processes and filtering in the decoder. For each: whether it
  works on macOS 27, the kernel buffer and CPU cost against the spike's numbers (events per second,
  buffer fill at 1 kHz and 10 kHz), what it exposes about other users' processes, and what the
  helper and decoder must change. Recommend one or recommend staying with lifecycle-only.
  Context: plan §3.1 "Child processes", §5.2 "Sampling", §5.5; T1f Notes (children get no stacks);
  T1c recordings for volume. DECISION OF THE PERSON, 2026-12-20: v1 ships children without stacks
  (plan updated); this research runs after G1 is passed.
  Done when: the report exists with a recommendation, measured costs and what it changes.
  Needs: G1. Root probes need PERSON RUN steps, each under 30 s.
  Agent: researcher.
  Notes:
    Report `docs/research/child-stacks.md`. Root run 2026-12-21: pid filter -1 on both actions costs 0.3-0.9% of spinner throughput, 0 lost
    records in all probes, buffer 0.72 of 1M events/s worst case (8 busy cores, 10 kHz); other users' samples appear in the buffer, so
    the decoder must drop them; rotating the filter and one-timer-per-process rejected. Recommendation: -1 behind a setting, helper
    change only in `kds_start`; v1 decision unchanged (children without stacks); implementation would be a follow-up task. Side
    finding: the kperf action count can only grow (became T5g). Not reviewed by a reviewer agent.

- [x] **R6. Research: installing and authorising the helper (§8 item 1).**
  Goal: report `docs/research/helper-install.md`: the options on macOS for a root helper that is
  authorised once and then starts without prompts, what each needs (signing, entitlements, bundle
  layout, notarisation), how the GUI finds and verifies it, how it is updated and removed, and the
  first-run experience of each. One paragraph each on the Windows and Linux equivalents.
  Context: plan §4.1 "authorised once at install", §8 item 1; T1b Notes on peer checks.
  Done when: the report exists with a recommendation and what it costs.
  Needs: T1b. **PARALLEL** with T5a, T5b, T5c, R5.
  Agent: researcher.
  Notes:
  Report: `docs/research/helper-install.md`. Root is required (kern_ktrace.c: root on release kernels; entitlement only on
  development kernels); setuid rejected. Recommendation: ship an .app with the helper and a launchd daemon plist, registered
  by `SMAppService.daemon` (macOS 13+), one approval in System Settings > Login Items, launchd starts the helper on demand via
  a socket it owns, helper exits when idle; releases need Developer ID signing + notarisation. Options compared: SMAppService,
  notarised .pkg, `profiler --install-helper` under one sudo (fallback for tarball/brew), SMJobBless (deprecated), per-launch
  prompt (rejected). Cost ~400 lines + CMake/plist. Helper changes: under launchd there is no SUDO_UID, so take the user's
  identity from each connection (peer uid), not `--uid`; a launched target gets no terminal/stdio from sudo, so cwd, env and
  stdio must come from the GUI request (T1g flagged, unverified). Open for G2: choose the option; is one Objective-C .m file
  acceptable (else `launchctl` route, ~100 lines of C). Not verified: SMAppService with a locally signed non-notarised bundle,
  System Settings on macOS 27, launchd socket activation under /var/run/profiler (all need a hands-on run in T5d). Not reviewed.


- [x] **G2. GATE: how the helper is installed.**
  The person reads R6 and chooses. The choice is written into plan §4.1 and §8, and T5d's brief is
  completed from it.
  Needs: R6.
  Notes:
  Decision (person, 2026-12-20): option B for v1: `profiler --install-helper` under one `sudo`, C only, no signing: copies the
  helper to a root-owned directory, writes a launchd daemon plist in /Library/LaunchDaemons, `launchctl bootstrap`; launchd
  starts the helper on demand through a socket it owns and it exits when idle. `SMAppService.daemon` (Objective-C, signed .app)
  is later polish, not v1. Written into plan §4.1 and §8.

- [x] **T4n. One-click launch of an application bundle.**
  Goal: make launching a target a few clicks in the GUI with no terminal: the Launch panel accepts a `.app` bundle (it resolves
  `Contents/MacOS/<CFBundleExecutable>` from `Info.plist`, shows the resolved path, and uses the bundle's directory as the
  default working directory), the file dialog can pick `.app` bundles, a recent entry is one click to launch (a "Launch" button
  on the entry itself, no separate form step), the Launch panel is open in the first layout and in a fresh layout, `profiler
  --target PATH` pre-fills the form (a default for the person's shell alias or Dock launcher), a Stop button ends a running
  capture and kills the launched app, and "Launch again" after a capture ends is one click (T4m).
  Context: plan §4.9 "Launch panel", "Capture controls", "New capture"; T4c, T4m Notes; `view_launch.c`, `recents.c`, `args.c`;
  an example bundle `Example.app` (executable `Contents/MacOS/Example`), standing in for any third-party app.
  Done when: unit tests for the bundle resolver (valid bundle, missing Info.plist, missing executable, executable name from
  CFBundleExecutable differing from the bundle name, symlinks, path caps; plist read as untrusted input); a screenshot shows the
  first-layout Launch panel with a bundle recent and its one-click button; the bundle path of Example.app resolves to
  `Contents/MacOS/Example` in a test using a fixture bundle under tests/; build and ctest pass; SPEC §4.9 updated.
  Needs: T4m.
  Agent: ui.
  Notes:
  Done: `ui/bundle.{h,c}` (`bundle_is_app`, `bundle_resolve`, `bundle_plist_executable`), `launch_resolve_exe` takes a `.app` (and defaults the
  cwd), `view_launch.c` (`launch_config`, `view_launch_again`, `view_launch_set_target`, per-entry Launch button, "App" button,
  resolved-path line, "More options"), `app.c` Stop and Launch again toolbar buttons and a new first layout, `--target PATH`,
  `helper.c` CMD_STOP sends SIGTERM to the launched target. Tests: `tests/test_bundle.c` (fixture `tests/fixtures/Example.app`);
  SPEC 4.9 updated. CUI gaps: a button's label cannot be left aligned (recent entries read centred); no way to size a dock panel.
  Review round: the bundle checks no longer cost file access per frame (suffix test for labels, debounced preview, stat per recent).
  Known and accepted: a `Contents/MacOS/<name>` symlink can run a file outside the bundle (by design; "Runs ..." shows the in-bundle path);
  the executable path is not realpath'd, so it can change between resolve and exec (harmless, the helper execs as the user); the XML
  reader does not decode CDATA, `&#..;` or NUL, so it can pick a different CFBundleExecutable than macOS (always a plain name in
  Contents/MacOS); a binary plist with a UTF-16 name is rejected; the first layout puts Launch in front of Call tree (Call tree starts
  as a hidden tab) and a saved older layout needs View > Reset layout to show Launch; Launch again only remembers launches sent this session.
  Not verified: the macOS `.app` file dialog filter, Stop killing a real target (needs root helper), clicking Launch against a live helper.


- [x] **T5e. Investigate inflated wait and switch counts after lost events.**
  Goal: find why the T5c forced-loss run reported 1,164,039 wait samples and 1,242,367 switches against 17,992 on-CPU samples in
  3.65 s, and fix it if it is a decoder fault (or document why it is true).
  Context: T5c Notes; plan §5.1, §5.2 "Target filter" and lost-events handling; `src/capture/macos/decode.c`, `decode_test.c`
  (`test_after_lost`), `selftest_macos.c`; R5 Notes (duplicate wait records).
  Done when: the cause is stated in plan §5.2 or §5.5; a decode test reproduces it with a synthetic lost-records stream and passes
  after the fix; a selftest claim fails if wait or switch counts exceed what the workload can produce (for example waits per
  second of the waiter and callback thread bounded by their sleep period); build and ctest pass. A root run, if needed, gets the
  exact command (<30 s) for the person.
  Needs: T5c.
  Agent: systems.
  Notes:
    Root run 2026-12-21 (after T5g): selftest 34 passed, 0 failed; wait bound and switch bound pass in all four runs; forced-loss run had OS 1,720,812 context switches vs 1,144,566 waits and 1,221,660 switches. Not reviewed by a reviewer agent. Cause: not a decoder fault. The lost run's workload is `flood` (condition-variable ping-pong as fast as it can) with
  wait stacks for every wait (threshold 0), so each hand-off is a block, a switch and a wait sample; unprivileged the flood
  alone makes 2,171,879 context switches in 3.5 s (wait4 rusage). Written in plan 5.5 "Dropped-event detection". Tests:
  `decode_test.c` `test_flood_lost` (synthetic flood with lost records at every place in a hand-off) and `test_trace_lost`
  (T1c recordings with 104 / 271 gaps cut in: no count above the whole recording's). Selftest claims "wait bound" and
  "switch bound" in every run (`claims_bounds` in `selftest.c`; `SelftestEnv.reap` now returns the target's rusage context
  switches, `mac_reap` uses wait4); `test_selftest.c` has an inflating backend that fails both in every run. R5 logic
  untouched. PERSON RUN to see the new claims on real hardware: `sudo build/profiler-helper --selftest` (about 20 s).
  Notes:

- [x] **T5f. prof-dump thread table prints no rows.**
  Goal: find why `prof-dump`'s thread table prints its header and no rows in the T5b runs (and once in T1g) and fix it.
  Context: T5b and T1g Notes; `tools/` prof-dump source; `build/trace_*.kdraw` replay.
  Done when: replaying `build/trace_1k.kdraw` and `trace_10k.kdraw` prints one row per thread of the target with the columns
  the header names; a test covers it; build and ctest pass.
  Needs: T1g.
  Agent: implementer.
  Notes:
    Done: the T5b "empty" table was `tools/overhead.sh` filtering with `grep -E 'samples|lost|stop reason'`, which matches the table
    header and no rows (T1g probably the same; not confirmed). Real fixes: `prof-dump`'s table listed every thread seen in a switch
    (~250 other-process rows) and dropped target threads past 256; now 4096 entries, evicts a thread with an unlearned pid, never a
    target thread, prints only rows with a known pid plus one `other processes: N threads not listed` line. Report logic moved to
    `tools/prof_report.{c,h}` (print takes a `FILE *`); `tools/overhead.sh` prints the table; test `tests/test_prof_report.c`
    (replays both traces; 12000 other threads). ctest 7/7. No reviewer agent run.

- [x] **T5g. Helper fails when the kernel's kperf action count is already larger than 2.**
  Goal: `kperf_action_count_set` cannot shrink the count (xnu `kperf_action_set_count` returns EINVAL for a smaller value and
  `kperf_reset` does not shrink it), so once any tool has set a larger count (found by the R7 `limits` probe, which set 32) the
  helper's `kds_start` call with 2 fails and every launch reports "system error". Make the helper work with any current count.
  Context: R7 report `docs/research/child-stacks.md` (action count defect); `src/capture/macos/` `kds_start`; T5c, T5e Notes.
  Done when: the helper tries counts upward from 2 (up to the kernel's 32) until one is accepted and uses only actions 1 and 2
  (other actions left unused); a clear error names the call and errno when none works (no bare "system error"); the selftest
  launch error prints the failing call and errno; a unit test with a fake kperf layer covers "current count 32" and "current
  count 2"; build and ctest pass; plan §5.2 or §5.5 updated. PERSON RUN: `sudo build/profiler-helper --selftest` passes on this
  machine without a reboot (the count is 32 now).
  Needs: T5c.
  Agent: systems.
  Notes:
    Root run 2026-12-21: selftest launches work with the kernel's action count at 32 (34 passed, 0 failed). Not reviewed by a reviewer agent. The GUI still shows only the generic launch-refused status; the errno detail goes to the helper's stderr. `kds_start` asks `kperf_action_count_set` 2..32 upward (`action_count_set` in `kd_session.c`, `KD_ACTION_COUNT_MAX`,
  `KdSession.action_count`), any errno but EINVAL stops; step name `kperf_action_count_set(2..32)`. Errors: new
  `backend_native_start_error` (backend.h, macos_backend.c) gives "<call> failed: errno N (text)"; helper prints it on stderr
  for a refused launch/attach (`HelperConfig.start_error`), selftest after the status (`SelftestEnv.start_error`,
  `start_why`). Tests: `macos_test.c` `test_action_count` (fake kernel count 2, 32, 33, EBUSY), `test_selftest.c` failing-start
  case. Plan 5.2 "Implementation (T1d)" and 5.5 updated. T5e bound claims unaffected (they run after a successful start).
  Notes:

- [ ] **T5d. Helper installation.**
  Goal: implement the mechanism chosen at G2: install, authorise once, start on demand, verify the
  peer on both ends, uninstall. The manual `sudo` flow stays for development.
  Context: G2 Notes; R6 report; `src/helper/`, `src/ipc/`.
  Done when: `profiler --install-helper` (under sudo) installs the helper and daemon plist; `profiler --uninstall-helper` removes
  both and leaves nothing behind; after install the GUI connects to the helper that launchd starts on demand and the helper
  exits when idle; the helper takes the user's identity from the connection's peer uid (no `SUDO_UID`), and a launched target
  gets cwd, environment and stdio from the GUI request; both ends verify the peer (owner of the helper binary and socket on
  the GUI side; peer uid and parent directory checks on the helper side, as in `ipc_listen`); unit tests for the plist
  writer, path checks and identity handling run without root; build and ctest pass. PERSON RUN: install, one capture,
  uninstall, each command under 30 s, with the expected output written in the report; verify launchd socket activation
  under /var/run/profiler (R6 left it unverified).
  GUI install (added 2026-12-20, user asked for no terminal): when the GUI finds no helper (`FEED_NO_HELPER`) it shows an "Install
  helper" button that runs the same install as `--install-helper` through the system's administrator password dialog (for
  example `osascript` `do shell script ... with administrator privileges`), then connects and retries; a matching
  "Uninstall helper" button sits in Preferences/Symbols-style settings. The person never types a command.
  Needs: G2.
  Agent: systems.
  Notes:
    DEFERRED (user, 2026-12-20): v1 keeps the manual `sudo build/profiler-helper` start (one terminal line). The install button and
    launchd flow wait for later polish; do not start T5d.

- [x] **T5v. Verify v1.**
  Goal: clean build and tests; update the plan: status line, §5.4 and §5.5 items marked solved or
  still open with a pointer to the research report, §8 questions that were answered.
  Context: Notes of T5a to T5d, R5; plan status line, §5.4, §5.5, §8.
  Done when: clean build, ctest passes, every §5.4 and §5.5 item in the plan carries a current
  status.
  Needs: T5a, T5b, T5c, R5, R7, T5e, T5f, T5g. (T5d deferred by the person, 2026-12-20.)
  Agent: implementer.
  Notes:
