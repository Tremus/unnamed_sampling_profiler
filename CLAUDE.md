# Sampling profiler

Plan: `docs/SPEC.md`. Task list: `docs/SPEC_TASKS.md`.

## Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug && cmake --build build -j8
ctest --test-dir build --output-on-failure
```

Binaries land in `build/`: `profiler` (GUI), `profiler-helper` (root capture helper), `prof_tests`,
and on macOS `kperf_spike` and `spike_target` (throwaway spike, `tools/spike/`).

## Layout

- `src/base/` arenas, strings, shared utilities
- `src/capture/<os>/` capture backends; the only place kperf, kdebug, ETW or perf types may appear
- `src/helper/` the privileged capture helper
- `src/ipc/` event stream and commands between helper and GUI
- `src/session/` session data and aggregation
- `src/symbols/` symbolication
- `src/ui/` the GUI (entry point `main.c`) and its views, on CUI
- `tests/` `prof_tests`, run by ctest
- `tools/spike/` the throwaway kperf spike
- `modules/CUI/` UI library submodule

## Rules (plan section 2)

- C99, no C++. Match the style of the surrounding code.
- Session data (samples, frames, events, aggregates) lives in reserve/commit arenas, never in
  malloc/realloc-grown arrays.
- No platform types above the backend: nothing outside `src/capture/<os>/` includes or mentions
  kperf, kdebug, ETW or perf types.
- Never edit `modules/CUI`. If CUI lacks something, report it.
- Root is needed only by the helper; the GUI runs unprivileged. The target program is never modified.
- If a change alters a decision in `docs/SPEC.md`, update the spec in the same change.
