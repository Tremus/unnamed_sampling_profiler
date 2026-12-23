# Sampling profiler

Research reports (file formats, kernel event layouts, platform quirks): `docs/research/`.

## Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug && cmake --build build -j8
ctest --test-dir build --output-on-failure
```

Windows (clang-cl only; `cl` is refused). From a plain command prompt with LLVM's `bin` and `ninja` on
`PATH`, no developer shell:

```sh
cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=clang-cl -DCMAKE_BUILD_TYPE=Debug && cmake --build build
ctest --test-dir build --output-on-failure
```

Binaries land in `build/`: `profiler` (GUI), `profiler-helper` (root or elevated capture helper),
`prof-dump`, `prof_tests`, and the throwaway spikes from `tools/spike/` (`kperf_spike` on macOS,
`etw_spike` on Windows; `spike_target` on both).

## Layout

- `src/base/` arenas, strings, shared utilities
- `src/capture/<os>/` capture backends
- `src/helper/` the privileged capture helper
- `src/ipc/` event stream and commands between helper and GUI
- `src/session/` session data and aggregation
- `src/symbols/` symbolication
- `src/ui/` the GUI (entry point `main.c`) and its views, on CUI
- `tests/` `prof_tests`, run by ctest; `tests/capture/<os>/` holds each backend's tests
- `tools/spike/` the throwaway kperf and ETW spikes and probes
- `modules/CUI/` UI library submodule

## Rules

- C99, no C++. Match the style of the surrounding code.
- Session data (samples, frames, events, aggregates) lives in reserve/commit arenas, never in
  malloc/realloc-grown arrays.
- `src/base`, `src/ipc`, `src/symbols`, `src/session` and `src/ui` are unity builds: each folder's
  `_unity.c` includes its `.c` files and is one static library (`prof_os`, `prof_ipc`,
  `prof_symbols`, `prof_session`, `prof_ui`). A new `.c` file there goes in `_unity.c`, not
  `CMakeLists.txt`, and its file-local names (statics, macros, types, enumerators) must not clash
  with any other file in the folder.
- Never edit `modules/CUI`. If CUI lacks something, report it.
- Root is needed only by the helper; the GUI runs unprivileged. The target program is never modified.
- If a change alters behaviour described in a header comment or a `docs/research/` report, update that
  text in the same change. Comments and reports name files and functions, never task ids or plan
  sections.
