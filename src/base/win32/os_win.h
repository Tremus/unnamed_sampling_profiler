#ifndef BASE_WIN32_OS_WIN_H
#define BASE_WIN32_OS_WIN_H

/* Private to src/base/win32: UTF-8 / UTF-16 conversion and error mapping shared
 * by os_file.c and os_proc.c. Nothing outside this directory includes it. */

#include <windows.h>

#include "base/os_file.h"

/* OsError for a GetLastError value. */
OsError os_win_error(DWORD e);

/* UTF-8 to a malloc'd UTF-16 string with `extra` spare wide chars after the
 * NUL. Empty or invalid input is OS_ERR_BAD_PATH. The caller frees *out. */
OsError os_win_wide_dup(const char *s, size_t extra, wchar_t **out);

/* UTF-16 (n wide chars, or -1 for NUL-ended) to UTF-8 in buf. A string that is
 * not valid UTF-16 is OS_ERR_BAD_PATH, one that does not fit OS_ERR_TOO_LONG. */
OsError os_win_to_utf8(const wchar_t *w, int n, char *buf, size_t cap);

/* UTF-8 path to a malloc'd absolute UTF-16 path with the \\?\ (or \\?\UNC\)
 * prefix, so it may pass MAX_PATH. The caller frees *out. */
OsError os_win_path(const char *path, wchar_t **out);

#endif
