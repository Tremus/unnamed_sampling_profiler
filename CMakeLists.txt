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
set(PROF_OS_SOURCES src/base/_unity.c)
if(PROF_OS_SOURCES)
    add_library(prof_os STATIC ${PROF_OS_SOURCES})
    target_include_directories(prof_os PUBLIC src)
endif()

# The transport's channel per platform, used by the helper, the profiler and prof-dump.
if(WIN32)
    set(PROF_IPC_CHAN src/ipc/transport_win32.c)
else()
    set(PROF_IPC_CHAN src/ipc/transport_posix.c)
endif()

# ---------------------------------------------------------------------------------------------
# The profiler (GUI) and prof-dump, on every platform.
# ---------------------------------------------------------------------------------------------
if(TRUE)
    # CUI is a submodule and is never edited. Skip its own examples and tests.
    set(CUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(CUI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    add_subdirectory(modules/CUI)

    add_executable(profiler
        src/ui/view_attach.c
        src/ui/attach_list.c
        src/ui/notices.c
        src/capture/proclist.c
        src/ui/main.c
        src/ui/app.c
        src/ui/view.c
        src/ui/view_state.c
        src/ui/args.c
        src/ui/feed.c
        src/ui/config_dir.c
        src/ui/view_timeline.c
        src/ui/view_call_tree.c
        src/ui/func_label.c
        src/ui/fmt_ns.c
        src/ui/rate_label.c
        src/ui/view_functions.c
        src/ui/view_caller_callee.c
        src/ui/view_flame.c
        src/ui/flame_layout.c
        src/ui/label_cache.c
        src/ui/view_waits.c
        src/ui/waits_rank.c
        src/ui/view_source.c
        src/ui/view_launch.c
        src/ui/recents.c
        src/ui/bundle.c
        src/ui/filter_ids.c
        src/ui/filter_bar.c
        src/session/agg_resolver.c
        src/session/agg_live.c
        src/session/ingest.c
        src/session/modules.c
        src/session/aggregate_tree.c
        src/session/aggregate_time.c
        src/session/agg_stack.c
        src/session/leaf_splice.c
        src/symbols/resolver.c
        src/symbols/image_format.c
        src/symbols/fmt_macho.c
        src/symbols/macho.c
        src/symbols/dsym.c
        src/symbols/dwarf_line.c
        src/symbols/shared_cache.c
        src/symbols/unwind.c
        src/ipc/transport.c
        ${PROF_IPC_CHAN} )
    target_include_directories(profiler PRIVATE src)
    target_sources(profiler PRIVATE
        src/ui/source_file.c
        src/ui/source_heat.c
        src/ui/source_cache.c
        src/ui/view_symbols.c
        src/ui/sym_paths.c)
    target_sources(profiler PRIVATE src/session/aggregate_source.c)
    if(APPLE)
        target_sources(profiler PRIVATE src/capture/macos/proclist_macos.c)
    else()
        target_sources(profiler PRIVATE src/capture/proclist_none.c)
    endif()
    find_package(Threads REQUIRED)
    target_link_libraries(profiler PRIVATE cui::cui Threads::Threads)
    if(WIN32)   # PE and PDB readers: img_fmt_pe is the native image format there (image_format.c)
        target_sources(profiler PRIVATE
            src/symbols/fmt_pe.c
            src/symbols/pe.c
            src/symbols/pdb.c
            )
    endif()

    add_executable(prof-dump
        tools/prof_dump.c
        tools/prof_report.c
        src/ipc/transport.c
        ${PROF_IPC_CHAN}
        )
    target_include_directories(prof-dump PRIVATE src tools)
endif()

# The helper and its unit test, on every platform.
add_executable(profiler-helper
    src/helper/main.c
    src/helper/helper.c
    src/ipc/transport.c
    ${PROF_IPC_CHAN}
    src/capture/fake/fake_backend.c
    src/capture/fake/fake_modules.c
    )
target_include_directories(profiler-helper PRIVATE src)
# --selftest (src/capture/selftest.c); --selftest --fake runs it over the synthetic backend.
target_sources(profiler-helper PRIVATE
    src/capture/selftest.c
    src/capture/fake/fake_selftest.c)
add_test(NAME helper_selftest_fake COMMAND profiler-helper --selftest --fake)

add_executable(helper_unit_test
    tests/test_helper_unit.c
    src/ipc/transport.c
    ${PROF_IPC_CHAN} src/capture/fake/fake_backend.c
    src/capture/fake/fake_modules.c
    )
target_include_directories(helper_unit_test PRIVATE src)
add_test(NAME helper_unit_test COMMAND helper_unit_test)
if(WIN32)
    foreach(t profiler-helper helper_unit_test)
        target_link_libraries(${t} PRIVATE prof_os advapi32)
    endforeach()
endif()

# ---------------------------------------------------------------------------------------------
# prof_tests: portable sources and tests first, then per-platform lists. The test table in
# tests/test_main.c has the matching per-OS entries.
# ---------------------------------------------------------------------------------------------
add_executable(prof_tests
    tests/test_main.c
    tests/test_capture_headers.c
    tests/test_session_header.c
    )
target_include_directories(prof_tests PRIVATE src)
target_sources(prof_tests PRIVATE tests/test_symbols_header.c)
# The platform layer's headers compile on their own; test_os_headers also checks every signature.
target_sources(prof_tests PRIVATE
    tests/test_os_headers.c
    tests/test_os.c)
if(WIN32)
    # Test hooks that keep windows.h out of test_os.c; not part of prof_os.
    target_sources(prof_tests PRIVATE tests/win32_hooks.c)
    target_link_libraries(prof_tests PRIVATE shell32)   # CommandLineToArgvW
endif()
target_sources(prof_tests PRIVATE
    src/session/modules.c
    tests/test_modules.c)
target_sources(prof_tests PRIVATE
    src/symbols/dwarf_line.c
    tests/test_dwarf_line.c)
# The symbol readers are parsers and build everywhere; their own tests are macOS-only (below).
target_sources(prof_tests PRIVATE
    src/symbols/shared_cache.c
    src/symbols/macho.c
    src/symbols/dsym.c
    src/symbols/pe.c
    tests/test_pe.c
    src/symbols/pdb.c
    tests/test_pdb.c
    )
target_sources(prof_tests PRIVATE
    src/symbols/resolver.c
    src/symbols/image_format.c
    src/symbols/fmt_macho.c
    src/symbols/unwind.c
    src/session/leaf_splice.c
    tests/test_leaf_splice.c
    )
target_sources(prof_tests PRIVATE tests/test_module_key.c)   # Module-id keys, portable
target_sources(prof_tests PRIVATE
    src/capture/fake/fake_backend.c
    src/capture/fake/fake_modules.c
    tests/test_fake_backend.c
    )
target_sources(prof_tests PRIVATE
    src/session/ingest.c
    tests/test_ingest.c
    )
target_sources(prof_tests PRIVATE
    src/session/aggregate_tree.c
    tests/test_aggregate_tree.c
    tests/test_agg_filters.c
    src/session/agg_resolver.c
    tests/test_agg_resolver.c)
target_sources(prof_tests PRIVATE
    src/session/agg_stack.c
    src/session/aggregate_time.c
    tests/test_aggregate_time.c
    )
target_sources(prof_tests PRIVATE
    tests/test_growth.c
    tests/test_bench.c
    )
target_sources(prof_tests PRIVATE
    src/session/agg_live.c
    tests/test_agg_live.c
    )
target_sources(prof_tests PRIVATE src/session/aggregate_source.c)
target_sources(prof_tests PRIVATE
    src/ui/view_state.c
    src/ui/config_dir.c
    src/ui/args.c
    tests/test_view_state.c
    src/ui/recents.c
    tests/test_recents.c
    tests/test_launch_args.c
    src/ui/bundle.c
    )
if(APPLE)
    target_sources(prof_tests PRIVATE tests/test_bundle.c)   # bundles are macOS only
endif()
target_compile_definitions(prof_tests PRIVATE "BUNDLE_FIXTURE_DIR=\"${CMAKE_SOURCE_DIR}/tests/fixtures\"")
target_sources(prof_tests PRIVATE
    src/ui/attach_list.c
    src/ui/notices.c
    src/capture/proclist.c
    tests/test_t4c.c
    )
target_sources(prof_tests PRIVATE
    src/ui/rate_label.c
    tests/test_rate_label.c
    src/ui/fmt_ns.c
    tests/test_fmt_ns.c
    src/ui/flame_layout.c
    src/ui/label_cache.c
    tests/test_flame_layout.c
    src/ui/waits_rank.c
    tests/test_waits_rank.c
    )
target_sources(prof_tests PRIVATE
    src/ui/source_file.c
    src/ui/source_heat.c
    src/ui/source_cache.c
    tests/test_source.c
    )
target_sources(prof_tests PRIVATE
    src/ui/filter_ids.c
    tests/test_filter.c
    )
target_sources(prof_tests PRIVATE
    src/ui/sym_paths.c
    tests/test_sym_paths.c
    )
target_sources(prof_tests PRIVATE
    src/capture/selftest.c
    src/capture/fake/fake_selftest.c
    tests/test_selftest.c
    )
# The ETW decoder and replay format are plain C; build/etw_1k.raw replays where present.
target_sources(prof_tests PRIVATE
    src/capture/windows/decode.c
    tests/capture/windows/etw_raw.c
    tests/capture/windows/test_decode.c
    )
target_compile_definitions(prof_tests PRIVATE "ETWRAW_DIR=\"${CMAKE_BINARY_DIR}\"")
# The transport, portable half and the platform's channel.
if(WIN32)
    target_sources(prof_tests PRIVATE
        src/ipc/transport.c
        src/ipc/transport_win32.c
        tests/test_transport.c
    )
else()
    target_sources(prof_tests PRIVATE
        src/ipc/transport.c
        src/ipc/transport_posix.c
        tests/test_transport.c
    )
endif()
if(TARGET prof_os)
    target_link_libraries(prof_tests PRIVATE prof_os)
endif()
add_test(NAME prof_tests COMMAND prof_tests)

# The helper over a real connection (every platform).
target_sources(prof_tests PRIVATE
    src/helper/helper.c
    tests/test_helper.c
    )
add_dependencies(prof_tests profiler-helper)
target_compile_definitions(prof_tests PRIVATE "HELPER_PATH=\"$<TARGET_FILE:profiler-helper>\"")

# The feed and prof-dump tests (every platform; test_prof_report replays a kdebug capture, so not on Windows).
if(TRUE)
    target_sources(prof_tests PRIVATE
        src/ui/feed.c
        tests/test_feed.c
        )
    target_sources(prof_tests PRIVATE
        tests/test_prof_dump.c
        tools/prof_report.c
        )
    if(NOT WIN32)
        target_sources(prof_tests PRIVATE tests/test_prof_report.c)
    endif()
    target_include_directories(prof_tests PRIVATE tools)
    add_dependencies(prof_tests prof-dump)
    target_compile_definitions(prof_tests PRIVATE "PROF_DUMP_PATH=\"$<TARGET_FILE:prof-dump>\"")
endif()

# Per-platform sources of the portable tests.
if(APPLE)
    target_sources(prof_tests PRIVATE src/capture/macos/proclist_macos.c)
elseif(WIN32)
    target_sources(prof_tests PRIVATE
        src/capture/windows/proclist_win32.c
        tests/test_t4c_win.c
        )
else()
    target_sources(prof_tests PRIVATE src/capture/proclist_none.c)
endif()

# Incremental folding and worker rebuilds again under ThreadSanitizer.
if(NOT MSVC)
    add_executable(agg_live_tsan
        tests/test_agg_live.c
        src/session/agg_live.c
        src/session/ingest.c
        src/session/modules.c
        src/session/aggregate_tree.c
        src/session/aggregate_time.c
        src/session/agg_stack.c
        src/session/leaf_splice.c
        src/capture/fake/fake_backend.c
        src/capture/fake/fake_modules.c
        )
    target_include_directories(agg_live_tsan PRIVATE src)
    target_sources(agg_live_tsan PRIVATE src/session/aggregate_source.c)
    target_compile_definitions(agg_live_tsan PRIVATE AGG_LIVE_TEST_MAIN)
    target_compile_options(agg_live_tsan PRIVATE -fsanitize=thread -g)
    target_link_options(agg_live_tsan PRIVATE -fsanitize=thread)
    find_package(Threads REQUIRED)
    target_link_libraries(agg_live_tsan PRIVATE Threads::Threads)
    if(TARGET prof_os)
        target_link_libraries(agg_live_tsan PRIVATE prof_os)
    endif()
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

    # The symbol fixture (known functions, same-named statics, an inline chain, its own section) and
    # the DbgHelp oracle test that reads its PDB.
    add_executable(sym_fixture
        tests/sym_fixture_a.c
        tests/sym_fixture_b.c
        )
    target_compile_options(sym_fixture PRIVATE /Zi /O2)
    target_link_options(sym_fixture PRIVATE /DEBUG)
    add_dependencies(prof_tests sym_fixture)
    target_sources(prof_tests PRIVATE
        tests/dbghelp_oracle.c
        tests/test_sym_fixture.c
        )
    target_include_directories(prof_tests PRIVATE tests)
    target_compile_definitions(prof_tests PRIVATE
        "SYM_FIXTURE_EXE=\"$<TARGET_FILE:sym_fixture>\""
        "SYM_FIXTURE_PDB=\"$<TARGET_PDB_FILE:sym_fixture>\""
        "SYM_FIXTURE_DIR=\"${CMAKE_SOURCE_DIR}/tests\"")
    target_link_libraries(prof_tests PRIVATE dbghelp)

    # The PE format in the resolver (Windows only), its test and prof-symcheck, which compares the
    # resolver with DbgHelp for every function of a binary.
    target_sources(prof_tests PRIVATE
        src/symbols/fmt_pe.c
        tests/test_fmt_pe.c
        )
    add_executable(prof-symcheck
        tools/prof_symcheck.c
        tests/dbghelp_oracle.c
        src/symbols/resolver.c
        src/symbols/image_format.c
        src/symbols/fmt_pe.c
        src/symbols/fmt_macho.c
        src/symbols/pe.c
        src/symbols/pdb.c
        src/symbols/macho.c
        src/symbols/dsym.c
        src/symbols/dwarf_line.c
        src/symbols/shared_cache.c
        src/symbols/unwind.c
        )
    target_include_directories(prof-symcheck PRIVATE src tests)
    target_link_libraries(prof-symcheck PRIVATE prof_os dbghelp)
    add_test(NAME symcheck_sym_fixture COMMAND prof-symcheck $<TARGET_FILE:sym_fixture>)
    add_test(NAME symcheck_spike_target COMMAND prof-symcheck $<TARGET_FILE:spike_target>)

    # The ETW session layer, its fake-EtwSys tests, and the real layer (built here until the helper is).
    target_sources(prof_tests PRIVATE
        src/capture/windows/etw_session.c
        tests/capture/windows/test_etw_session.c
        src/capture/windows/etw_sys_win32.c
        )
    target_link_libraries(prof_tests PRIVATE advapi32 rpcrt4)

    # Launch held, attach and belongs (src/capture/windows/win_proc.c), tested unelevated.
    target_sources(prof_tests PRIVATE
        src/capture/windows/win_proc.c
        tests/capture/windows/test_win_proc.c
        )
    target_link_libraries(prof_tests PRIVATE userenv)

    # The backend over the three (src/capture/windows/windows_backend.c), its tests over a fake
    # EtwSys, and the native backend and --selfcheck in the helper.
    target_sources(prof_tests PRIVATE
        src/capture/windows/windows_backend.c
        tests/capture/windows/test_windows_backend.c)
    target_sources(profiler-helper PRIVATE
        src/capture/windows/windows_backend.c
        src/capture/windows/selfcheck_win.c
        src/capture/windows/etw_session.c
        src/capture/windows/etw_sys_win32.c
        src/capture/windows/decode.c
        src/capture/windows/win_proc.c
        )
    target_link_libraries(profiler-helper PRIVATE rpcrt4 userenv)
    # --selftest's native env and workload (named code sections, timeBeginPeriod), launched from an
    # unelevated explorer.exe found with the attach picker's process list.
    target_sources(profiler-helper PRIVATE
        src/capture/windows/selftest_windows.c
        src/capture/windows/proclist_win32.c
        src/capture/proclist.c
        )
    target_link_libraries(profiler-helper PRIVATE winmm)
endif()

# ---------------------------------------------------------------------------------------------
# macOS: everything under src/capture/macos/, the Mach-O tests, the spike targets.
# ---------------------------------------------------------------------------------------------
if(APPLE)
    target_sources(prof_tests PRIVATE tests/test_shared_cache.c)
    target_sources(prof_tests PRIVATE tests/test_macho.c tests/test_dsym.c)
    target_sources(prof_tests PRIVATE
        tests/test_resolver.c
        tests/test_unwind.c
        tests/capture/macos/kdraw_replay.c
        )
    target_sources(prof_tests PRIVATE
        src/capture/macos/kd_session.c
        src/capture/macos/macos_backend.c
        src/capture/macos/decode.c
        tests/capture/macos/test_macos_backend.c
        )
    target_sources(prof_tests PRIVATE tests/capture/macos/test_decode.c)
    target_sources(prof_tests PRIVATE
        src/capture/macos/decode_dyld.c
        tests/capture/macos/test_decode_dyld.c
        tests/test_module_events.c
        )
    target_sources(profiler-helper PRIVATE src/capture/macos/decode_dyld.c)
    target_compile_definitions(prof_tests PRIVATE "KDRAW_DIR=\"${CMAKE_BINARY_DIR}\"")

    target_sources(profiler-helper PRIVATE src/capture/macos/mac_images.c)
    target_sources(prof_tests PRIVATE
        src/capture/macos/mac_images.c
        tests/capture/macos/test_mac_images.c
        )
    target_sources(profiler-helper PRIVATE src/capture/macos/mac_proc.c)
    target_sources(prof_tests PRIVATE
        src/capture/macos/mac_proc.c
        tests/capture/macos/test_launch.c
        )
    target_sources(prof_tests PRIVATE
        src/capture/macos/kd_sys_macos.c
        tests/capture/macos/test_proc_info.c
        )
    target_sources(profiler-helper PRIVATE
        src/capture/macos/kd_sys_macos.c
        src/capture/macos/kd_session.c
        src/capture/macos/macos_backend.c
        src/capture/macos/decode.c
        src/capture/macos/selfcheck.c
        )
    # The selftest's native env and workload, and the copy of the helper that refuses
    # debuggers (hardened runtime, ad hoc, no get-task-allow) for its attach case.
    target_sources(profiler-helper PRIVATE src/capture/macos/selftest_macos.c)
    add_custom_command(TARGET profiler-helper POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:profiler-helper> $<TARGET_FILE_DIR:profiler-helper>/profiler-selftest-hardened
        COMMAND codesign -s - -f -o runtime $<TARGET_FILE_DIR:profiler-helper>/profiler-selftest-hardened
        VERBATIM)
    add_executable(kperf_spike tools/spike/kperf_spike.c)
    add_executable(spike_target tools/spike/target.c)
    target_compile_options(spike_target PRIVATE -O1 -fno-inline)
    find_package(Threads REQUIRED)
    target_link_libraries(spike_target PRIVATE Threads::Threads m)
    add_executable(spike_inline tools/spike/target.c)
    target_compile_options(spike_inline PRIVATE -O2 -g)
    target_link_libraries(spike_inline PRIVATE Threads::Threads m)
    add_executable(overhead_target tools/overhead_target.c)
    target_compile_options(overhead_target PRIVATE -O2)
    target_link_libraries(overhead_target PRIVATE Threads::Threads m)
    add_dependencies(prof_tests spike_target spike_inline)
    target_compile_definitions(prof_tests PRIVATE "SPIKE_INLINE_PATH=\"$<TARGET_FILE:spike_inline>\"")
    target_compile_definitions(prof_tests PRIVATE "SPIKE_TARGET_PATH=\"$<TARGET_FILE:spike_target>\"")
    # The resolver's tests again under ThreadSanitizer.
    add_executable(resolver_tsan
        tests/test_resolver.c
        src/symbols/resolver.c
        src/symbols/image_format.c
        src/symbols/fmt_macho.c
        src/symbols/macho.c
        src/symbols/dsym.c
        src/symbols/dwarf_line.c
        src/symbols/shared_cache.c
        src/symbols/unwind.c
        )
    target_include_directories(resolver_tsan PRIVATE
src)
    target_compile_definitions(resolver_tsan PRIVATE RESOLVER_TEST_MAIN "SPIKE_INLINE_PATH=\"$<TARGET_FILE:spike_inline>\"" "SPIKE_TARGET_PATH=\"$<TARGET_FILE:spike_target>\"")
    target_compile_options(resolver_tsan PRIVATE -fsanitize=thread -g)
    target_link_options(resolver_tsan PRIVATE -fsanitize=thread)
    add_dependencies(resolver_tsan spike_target spike_inline)
    add_executable(prof-symcheck
        tools/prof_symcheck.c
        src/symbols/resolver.c
        src/symbols/image_format.c
        src/symbols/fmt_macho.c
        src/symbols/macho.c
        src/symbols/dsym.c
        src/symbols/dwarf_line.c
        src/symbols/shared_cache.c
        src/symbols/unwind.c
        )
    target_include_directories(prof-symcheck PRIVATE
src)
    target_sources(prof_tests PRIVATE tests/test_symcheck.c)
    add_dependencies(prof_tests prof-symcheck)
    target_compile_definitions(prof_tests PRIVATE "PROF_SYMCHECK_PATH=\"$<TARGET_FILE:prof-symcheck>\"")
    add_test(NAME resolver_tsan COMMAND resolver_tsan)
endif()

# Link the platform layer into every other executable that uses it.
if(TARGET prof_os AND NOT WIN32)
    foreach(t profiler profiler-helper prof-dump helper_unit_test resolver_tsan prof-symcheck)
        if(TARGET ${t})
            target_link_libraries(${t} PRIVATE prof_os)
        endif()
    endforeach()
endif()
if(WIN32)
    foreach(t profiler prof-dump)
        target_link_libraries(${t} PRIVATE prof_os advapi32)
    endforeach()
endif()

# ---------------------------------------------------------------------------------------------
# Captures one after the other in one App (fake helper), plain and under ThreadSanitizer.
# Built from the profiler's own sources (all but main.c), so both follow the profiler's list.
# ---------------------------------------------------------------------------------------------
if(TRUE)
    get_target_property(PROFILER_SOURCES profiler SOURCES)
    list(REMOVE_ITEM PROFILER_SOURCES src/ui/main.c)
    add_executable(app_cycle_test
        tests/test_app_cycle.c
        ${PROFILER_SOURCES})
    target_include_directories(app_cycle_test PRIVATE src)
    target_link_libraries(app_cycle_test PRIVATE cui::cui Threads::Threads)
    target_compile_definitions(app_cycle_test PRIVATE "HELPER_PATH=\"$<TARGET_FILE:profiler-helper>\"")
    add_dependencies(app_cycle_test profiler-helper)
    if(TARGET prof_os)
        target_link_libraries(app_cycle_test PRIVATE prof_os)
    endif()
    if(WIN32)
        target_link_libraries(app_cycle_test PRIVATE advapi32)
    endif()
    add_test(NAME app_cycle_test COMMAND app_cycle_test)
    if(NOT MSVC)
        add_executable(app_cycle_tsan
            tests/test_app_cycle.c
            ${PROFILER_SOURCES})
        target_include_directories(app_cycle_tsan PRIVATE src)
        target_link_libraries(app_cycle_tsan PRIVATE cui::cui Threads::Threads)
        target_compile_definitions(app_cycle_tsan PRIVATE "HELPER_PATH=\"$<TARGET_FILE:profiler-helper>\"")
        target_compile_options(app_cycle_tsan PRIVATE -fsanitize=thread -g)
        target_link_options(app_cycle_tsan PRIVATE -fsanitize=thread)
        add_dependencies(app_cycle_tsan profiler-helper)
        if(TARGET prof_os)
            target_link_libraries(app_cycle_tsan PRIVATE prof_os)
        endif()
        add_test(NAME app_cycle_tsan COMMAND app_cycle_tsan)
    endif()
endif()
