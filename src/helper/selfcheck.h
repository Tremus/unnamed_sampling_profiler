#ifndef HELPER_SELFCHECK_H
#define HELPER_SELFCHECK_H

#include <stdint.h>

/* `profiler-helper --selfcheck` (root, or elevated on Windows): set up the
 * platform's tracing with the helper itself as the target, print every step
 * and its result, sample briefly, pause, resume, change the rate, tear down
 * and check the system trace state is released; then the same through the
 * backend interface. Prints to stdout. Returns 0 when every check passed, 3
 * when another tool holds the trace session, 4 when the session was taken
 * during the check (then left alone, not restored; on Windows the session is
 * already gone and only the machine-wide profile interval, ours, is put
 * back), 1 otherwise. Defined in
 * src/helper/<os>/ (macos/selfcheck.c, windows/selfcheck_win.c). */
int helper_selfcheck(void);

/* The Windows selfcheck's burner child: `profiler-helper --selfcheck-burn
 * <ms>` keeps one thread on the CPU for ms and exits 0 (the backend part of
 * the selfcheck attaches to it, so its target is not the process consuming
 * the trace). `--selfcheck-burn <ms> <parent pid>`: it also exits (1) when
 * the selfcheck, parent_pid, is gone. Windows only
 * (src/helper/windows/selfcheck_win.c). */
int helper_selfcheck_burn(uint32_t ms, uint32_t parent_pid);

#endif
