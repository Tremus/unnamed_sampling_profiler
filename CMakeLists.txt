cmake_minimum_required(VERSION 3.14)
project(sampling_profiler C)

# On Windows the compiler is clang-cl (CMake sets MSVC for it), nothing else.
if(WIN32)
    if(NOT (CMAKE_C_COMPILER_ID STREQUAL "Clang" AND MSVC))
        message(FATAL_ERROR
            "On Windows the C compiler must be clang-cl (found ${CMAKE_C_COMPILER_ID}: ${CMAKE_C_COMPILER}).\n"
            "Configure from a plain command prompt with LLVM's bin and ninja on PATH, in a fresh build directory:\n"
            "  cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=clang-cl -DCMAKE_BUILD_TYPE=Debug")
    endif()
endif()

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(WIN32)
    add_compile_options(/W4)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)   # the code is C99 with strcpy, fopen and getenv; /W4 stays
elseif(NOT MSVC)
    add_compile_options(-Wall -Wextra)
endif()

enable_testing()

# The platform layer: src/base/win32 on Windows, src/base/posix elsewhere.
# Built once as a static library that every target below links.
add_library(prof_os STATIC src/base/_unity.c)
target_include_directories(prof_os PUBLIC src)
if(WIN32)
    target_link_libraries(prof_os PUBLIC advapi32)      # os_user.c, and transport_win32.c in prof_ipc
endif()

# The rest of src/, one static library per folder, each built from that folder's _unity.c.
find_package(Threads REQUIRED)
add_library(prof_ipc STATIC src/ipc/_unity.c)               # transport and the platform's channel
target_link_libraries(prof_ipc PUBLIC prof_os)
add_library(prof_symbols STATIC src/symbols/_unity.c)
target_link_libraries(prof_symbols PUBLIC prof_os Threads::Threads)
add_library(prof_session STATIC src/session/_unity.c)
target_link_libraries(prof_session PUBLIC prof_symbols)

# src/capture is split by who uses it, not by folder: the GUI needs only the process list, which
# is listed in the programs that use it.
add_library(prof_capture_fake STATIC src/capture/fake/_unity.c)     # the synthetic backend
target_link_libraries(prof_capture_fake PUBLIC prof_os)
# The ETW decoder on its own: prof_tests replays recorded ETW files with it on every platform.
add_library(prof_etw_decode STATIC src/capture/windows/decode.c)
target_link_libraries(prof_etw_decode PUBLIC prof_os)
if(WIN32)
    add_library(prof_capture STATIC src/capture/windows/_unity.c)   # the native backend
    target_link_libraries(prof_capture PUBLIC prof_etw_decode rpcrt4 userenv)
elseif(APPLE)
    add_library(prof_capture STATIC src/capture/macos/_unity.c)
    target_link_libraries(prof_capture PUBLIC prof_os)
endif()

# ---------------------------------------------------------------------------------------------
# The profiler (GUI) and prof-dump, on every platform.
# ---------------------------------------------------------------------------------------------
if(TRUE)
    # CUI is a submodule and is never edited. Skip its own examples and tests.
    set(CUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(CUI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    add_subdirectory(modules/CUI)

    # All of src/ui but main.c, for the profiler, app_cycle_test and prof_tests.
    add_library(prof_ui STATIC src/ui/_unity.c)
    target_link_libraries(prof_ui PUBLIC cui::cui prof_session prof_ipc)

    # The process list the GUI's attach picker reads (src/capture/), linked beside prof_ui.
    if(APPLE)
        set(PROF_GUI_PROCLIST src/capture/proclist.c src/capture/macos/proclist_macos.c)
    else()
        set(PROF_GUI_PROCLIST src/capture/proclist.c src/capture/proclist_none.c)
    endif()

    add_executable(profiler src/ui/main.c ${PROF_GUI_PROCLIST})
    target_link_libraries(profiler PRIVATE prof_ui)

    add_executable(prof-dump
        tools/prof_dump.c
        tools/prof_report.c
        )
    target_include_directories(prof-dump PRIVATE tools)
    target_link_libraries(prof-dump PRIVATE prof_ipc)
endif()

# ---------------------------------------------------------------------------------------------
# The helper and its unit test, portable sources first, then each platform's backend.
# ---------------------------------------------------------------------------------------------
add_executable(profiler-helper
    src/helper/main.c
    src/helper/helper.c
    # --selftest; --selftest --fake runs it over the synthetic backend.
    src/helper/selftest.c
    src/capture/fake/fake_selftest.c
    )
target_link_libraries(profiler-helper PRIVATE prof_ipc prof_capture_fake)
if(WIN32)
    target_sources(profiler-helper PRIVATE
        src/helper/windows/selfcheck_win.c
        # --selftest's native env and workload (named code sections, timeBeginPeriod), launched from
        # an unelevated explorer.exe found with the attach picker's process list.
        src/helper/windows/selftest_windows.c
        src/capture/windows/proclist_win32.c
        src/capture/proclist.c
        )
    target_link_libraries(profiler-helper PRIVATE prof_capture winmm)
elseif(APPLE)
    target_sources(profiler-helper PRIVATE
        src/helper/macos/selfcheck.c
        # --selftest's native env and workload.
        src/helper/macos/selftest_macos.c
        )
    target_link_libraries(profiler-helper PRIVATE prof_capture)
    # The copy of the helper that refuses debuggers (hardened runtime, ad hoc, no get-task-allow)
    # for --selftest's attach case.
    add_custom_command(TARGET profiler-helper POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:profiler-helper> $<TARGET_FILE_DIR:profiler-helper>/profiler-selftest-hardened
        COMMAND codesign -s - -f -o runtime $<TARGET_FILE_DIR:profiler-helper>/profiler-selftest-hardened
        VERBATIM)
endif()
add_test(NAME helper_selftest_fake COMMAND profiler-helper --selftest --fake)

add_executable(helper_unit_test tests/test_helper_unit.c)
target_link_libraries(helper_unit_test PRIVATE prof_ipc prof_capture_fake)
add_test(NAME helper_unit_test COMMAND helper_unit_test)

# ---------------------------------------------------------------------------------------------
# prof_tests: every unit test in one executable, portable sources first, then each platform's.
# The test table in tests/test_main.c has the matching per-OS entries.
# ---------------------------------------------------------------------------------------------
add_executable(prof_tests
    tests/test_main.c
    # The headers compile on their own; test_os_headers also checks every signature.
    tests/test_capture_headers.c
    tests/test_session_header.c
    tests/test_symbols_header.c
    tests/test_os_headers.c
    tests/test_os.c
    # Symbols (prof_symbols). Most of the readers' tests are macOS-only.
    tests/test_dwarf_line.c
    tests/test_pe.c
    tests/test_pdb.c
    # Session (prof_session)
    tests/test_modules.c
    tests/test_module_key.c
    tests/test_leaf_splice.c
    tests/test_ingest.c
    tests/test_aggregate_tree.c
    tests/test_agg_filters.c
    tests/test_agg_resolver.c
    tests/test_aggregate_time.c
    tests/test_agg_live.c
    tests/test_growth.c
    tests/test_bench.c
    # Capture: the fake backend (prof_capture_fake), the selftest over it, and the ETW decoder
    # (prof_etw_decode) and replay format (plain C; build/etw_1k.raw replays where present).
    src/capture/fake/fake_selftest.c
    src/capture/proclist.c
    tests/capture/windows/etw_raw.c
    tests/capture/windows/test_decode.c
    tests/test_fake_backend.c
    tests/test_selftest.c
    # The transport (prof_ipc), the helper over a real connection, and its selftest.
    src/helper/helper.c
    src/helper/selftest.c
    tests/test_transport.c
    tests/test_helper.c
    # UI logic (prof_ui)
    tests/test_view_state.c
    tests/test_recents.c
    tests/test_launch_args.c
    tests/test_t4c.c
    tests/test_rate_label.c
    tests/test_fmt_ns.c
    tests/test_flame_layout.c
    tests/test_waits_rank.c
    tests/test_source.c
    tests/test_filter.c
    tests/test_sym_paths.c
    tests/test_feed.c
    # prof-dump
    tools/prof_report.c
    tests/test_prof_dump.c
    )
target_include_directories(prof_tests PRIVATE tools)
target_compile_definitions(prof_tests PRIVATE
    "BUNDLE_FIXTURE_DIR=\"${CMAKE_SOURCE_DIR}/tests/fixtures\""
    "ETWRAW_DIR=\"${CMAKE_BINARY_DIR}\""
    "HELPER_PATH=\"$<TARGET_FILE:profiler-helper>\""
    "PROF_DUMP_PATH=\"$<TARGET_FILE:prof-dump>\"")
add_dependencies(prof_tests profiler-helper prof-dump)
target_link_libraries(prof_tests PRIVATE prof_ui prof_capture_fake prof_etw_decode)

if(WIN32)
    target_sources(prof_tests PRIVATE
        # Test hooks that keep windows.h out of test_os.c; not part of prof_os.
        tests/win32_hooks.c
        src/capture/windows/proclist_win32.c
        tests/test_t4c_win.c
        # The PE format in the resolver, and the DbgHelp oracle test that reads sym_fixture's PDB.
        tests/test_fmt_pe.c
        tests/dbghelp_oracle.c
        tests/test_sym_fixture.c
        # The native backend (prof_capture): the ETW session layer over a fake EtwSys and the real
        # layer, launch held, attach and belongs tested unelevated, and the backend over a fake EtwSys.
        tests/capture/windows/test_etw_session.c
        tests/capture/windows/test_win_proc.c
        tests/capture/windows/test_windows_backend.c
        )
    target_include_directories(prof_tests PRIVATE tests)
    target_compile_definitions(prof_tests PRIVATE
        "SYM_FIXTURE_EXE=\"$<TARGET_FILE:sym_fixture>\""
        "SYM_FIXTURE_PDB=\"$<TARGET_PDB_FILE:sym_fixture>\""
        "SYM_FIXTURE_DIR=\"${CMAKE_SOURCE_DIR}/tests\"")
    add_dependencies(prof_tests sym_fixture)
    target_link_libraries(prof_tests PRIVATE prof_capture shell32 dbghelp)
elseif(APPLE)
    target_sources(prof_tests PRIVATE
        src/capture/macos/proclist_macos.c
        tests/test_bundle.c   # bundles are macOS only
        # The symbol readers' tests, and prof-symcheck run over the spike targets.
        tests/test_shared_cache.c
        tests/test_macho.c
        tests/test_dsym.c
        tests/test_resolver.c
        tests/test_unwind.c
        tests/test_symcheck.c
        # The kdebug backend (prof_capture) over a fake system layer, its decoders, and recorded
        # traces (build/trace_*.kdraw) replayed where present.
        tests/capture/macos/kdraw_replay.c
        tests/capture/macos/test_macos_backend.c
        tests/capture/macos/test_decode.c
        tests/capture/macos/test_decode_dyld.c
        tests/capture/macos/test_mac_images.c
        tests/capture/macos/test_launch.c
        tests/capture/macos/test_proc_info.c
        tests/test_module_events.c
        tests/test_prof_report.c   # replays a kdebug capture
        )
    target_compile_definitions(prof_tests PRIVATE
        "KDRAW_DIR=\"${CMAKE_BINARY_DIR}\""
        "SPIKE_INLINE_PATH=\"$<TARGET_FILE:spike_inline>\""
        "SPIKE_TARGET_PATH=\"$<TARGET_FILE:spike_target>\""
        "PROF_SYMCHECK_PATH=\"$<TARGET_FILE:prof-symcheck>\"")
    add_dependencies(prof_tests spike_target spike_inline prof-symcheck)
    target_link_libraries(prof_tests PRIVATE prof_capture)
else()
    target_sources(prof_tests PRIVATE
        src/capture/proclist_none.c
        tests/test_prof_report.c   # replays a kdebug capture
        )
endif()
add_test(NAME prof_tests COMMAND prof_tests)

# Incremental folding and worker rebuilds again under ThreadSanitizer.
if(NOT MSVC)
    # Its own copy of session, symbols and the fake backend (not the libraries), so they are
    # instrumented too.
    add_executable(agg_live_tsan
        tests/test_agg_live.c
        src/session/_unity.c
        src/symbols/_unity.c
        src/capture/fake/_unity.c
        )
    target_include_directories(agg_live_tsan PRIVATE src)
    target_compile_definitions(agg_live_tsan PRIVATE AGG_LIVE_TEST_MAIN)
    target_compile_options(agg_live_tsan PRIVATE -fsanitize=thread -g)
    target_link_options(agg_live_tsan PRIVATE -fsanitize=thread)
    target_link_libraries(agg_live_tsan PRIVATE prof_os Threads::Threads)
    add_test(NAME agg_live_tsan COMMAND agg_live_tsan)
endif()

# ---------------------------------------------------------------------------------------------
# Windows
# ---------------------------------------------------------------------------------------------
if(WIN32)

    # Win32 test targets for the ETW spike and the overhead measurement.
    add_executable(spike_target tools/spike/target_win.c)
    target_compile_options(spike_target PRIVATE /O1 /Ob0 /Zi)
    target_link_options(spike_target PRIVATE /DEBUG)
    target_link_libraries(spike_target PRIVATE winmm)
    add_executable(overhead_target tools/overhead_target_win.c)
    target_compile_options(overhead_target PRIVATE /O2 /Zi)
    target_link_options(overhead_target PRIVATE /DEBUG)
    target_link_libraries(overhead_target PRIVATE winmm avrt)

    # Throwaway ETW spike.
    add_executable(etw_spike tools/spike/etw_spike.c)
    target_link_libraries(etw_spike PRIVATE advapi32 rpcrt4)
    # Offline analyser of etw_spike's raw files (DbgHelp names, tool only).
    add_executable(etw_report tools/spike/etw_report.c)
    target_link_libraries(etw_report PRIVATE dbghelp)

    # Throwaway probe for launching a child as the user from an elevated process.
    add_executable(launch_probe tools/spike/launch_probe.c)
    target_link_libraries(launch_probe PRIVATE advapi32 userenv)

    # The symbol fixture (known functions, same-named statics, an inline chain, its own section)
    # whose PDB prof_tests' DbgHelp oracle test reads.
    add_executable(sym_fixture
        tests/sym_fixture_a.c
        tests/sym_fixture_b.c
        )
    target_compile_options(sym_fixture PRIVATE /Zi /O2)
    target_link_options(sym_fixture PRIVATE /DEBUG)

    # prof-symcheck compares the resolver with DbgHelp for every function of a binary.
    add_executable(prof-symcheck
        tools/prof_symcheck.c
        tests/dbghelp_oracle.c
        )
    target_include_directories(prof-symcheck PRIVATE tests)
    target_link_libraries(prof-symcheck PRIVATE prof_symbols dbghelp)
    add_test(NAME symcheck_sym_fixture COMMAND prof-symcheck $<TARGET_FILE:sym_fixture>)
    add_test(NAME symcheck_spike_target COMMAND prof-symcheck $<TARGET_FILE:spike_target>)
endif()

# ---------------------------------------------------------------------------------------------
# macOS: the kperf spike, the spike targets, and the TSan and symcheck tools over them.
# ---------------------------------------------------------------------------------------------
if(APPLE)
    add_executable(kperf_spike tools/spike/kperf_spike.c)
    add_executable(spike_target tools/spike/target.c)
    target_compile_options(spike_target PRIVATE -O1 -fno-inline)
    target_link_libraries(spike_target PRIVATE Threads::Threads m)
    add_executable(spike_inline tools/spike/target.c)
    target_compile_options(spike_inline PRIVATE -O2 -g)
    target_link_libraries(spike_inline PRIVATE Threads::Threads m)
    add_executable(overhead_target tools/overhead_target.c)
    target_compile_options(overhead_target PRIVATE -O2)
    target_link_libraries(overhead_target PRIVATE Threads::Threads m)
    # The resolver's tests again under ThreadSanitizer, over its own instrumented copy of symbols.
    add_executable(resolver_tsan
        tests/test_resolver.c
        src/symbols/_unity.c
        )
    target_include_directories(resolver_tsan PRIVATE src)
    target_compile_definitions(resolver_tsan PRIVATE RESOLVER_TEST_MAIN "SPIKE_INLINE_PATH=\"$<TARGET_FILE:spike_inline>\"" "SPIKE_TARGET_PATH=\"$<TARGET_FILE:spike_target>\"")
    target_compile_options(resolver_tsan PRIVATE -fsanitize=thread -g)
    target_link_options(resolver_tsan PRIVATE -fsanitize=thread)
    target_link_libraries(resolver_tsan PRIVATE prof_os Threads::Threads)
    add_dependencies(resolver_tsan spike_target spike_inline)
    add_executable(prof-symcheck tools/prof_symcheck.c)
    target_link_libraries(prof-symcheck PRIVATE prof_symbols)
    add_test(NAME resolver_tsan COMMAND resolver_tsan)
endif()

# ---------------------------------------------------------------------------------------------
# Captures one after the other in one App (fake helper), plain and under ThreadSanitizer: the
# profiler without its main.c. The TSan one compiles its own instrumented copy of the libraries.
# ---------------------------------------------------------------------------------------------
if(TRUE)
    add_executable(app_cycle_test
        tests/test_app_cycle.c
        ${PROF_GUI_PROCLIST})
    target_link_libraries(app_cycle_test PRIVATE prof_ui)
    target_compile_definitions(app_cycle_test PRIVATE "HELPER_PATH=\"$<TARGET_FILE:profiler-helper>\"")
    add_dependencies(app_cycle_test profiler-helper)
    add_test(NAME app_cycle_test COMMAND app_cycle_test)
    if(NOT MSVC)
        add_executable(app_cycle_tsan
            tests/test_app_cycle.c
            ${PROF_GUI_PROCLIST}
            src/ui/_unity.c
            src/session/_unity.c
            src/symbols/_unity.c
            src/ipc/_unity.c)
        target_include_directories(app_cycle_tsan PRIVATE src)
        target_link_libraries(app_cycle_tsan PRIVATE prof_os cui::cui Threads::Threads)
        target_compile_definitions(app_cycle_tsan PRIVATE "HELPER_PATH=\"$<TARGET_FILE:profiler-helper>\"")
        target_compile_options(app_cycle_tsan PRIVATE -fsanitize=thread -g)
        target_link_options(app_cycle_tsan PRIVATE -fsanitize=thread)
        add_dependencies(app_cycle_tsan profiler-helper)
        add_test(NAME app_cycle_tsan COMMAND app_cycle_tsan)
    endif()
endif()
