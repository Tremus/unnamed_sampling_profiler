#ifndef TESTS_WIN32_HOOKS_H
#define TESTS_WIN32_HOOKS_H

/* Test hooks for tests/test_os.c and tests/test_launch_args.c, so the tests need
 * no windows.h. Built into prof_tests only, never into prof_os. All strings are UTF-8. */

#include <stdbool.h>
#include <stdint.h>

/* Split a command line the way CommandLineToArgvW does. Each argument goes to
 * out[i] (512 bytes each); returns the argument count (at most max_args), or -1. */
int os_win_test_split_cmdline(const char *cmd, char out[][512], int max_args);

/* Set (value != NULL) or remove an environment variable through the wide API. */
bool os_win_test_setenv(const char *name, const char *value);

/* Terminate a process by pid. */
bool os_win_test_kill_pid(uint32_t pid);

#endif
