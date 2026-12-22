#ifndef BASE_WIN32_TEST_HOOKS_H
#define BASE_WIN32_TEST_HOOKS_H

/* Test hooks for tests/test_os.c, so the tests need no windows.h. Not used by
 * the product. All strings are UTF-8. */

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
