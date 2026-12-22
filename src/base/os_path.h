#ifndef BASE_OS_PATH_H
#define BASE_OS_PATH_H

#include <stdbool.h>
#include <stddef.h>

/* Path strings under the host's rules. Pure string code: no
 * file system access, no allocation, any thread. Paths are UTF-8.
 *
 * POSIX: '/' is the only separator; absolute is "/..."; names compare byte
 * for byte (as the code always has, though APFS is case-insensitive).
 * Windows: '\\' and '/' are both separators and '\\' is the one written;
 * absolute is "C:\..." or "C:/..." (a drive letter, a colon, a separator) or
 * UNC "\\server\share..." (which covers "\\?\" and "\\.\"); "\x" and "C:x"
 * are not absolute. Names compare without ASCII case, and '/' equals '\\';
 * bytes outside ASCII compare exactly (an approximation of NTFS's upcase
 * table that is right for every ASCII path). */

#ifdef _WIN32
#define OS_PATH_SEP     '\\'
#define OS_PATH_SEP_STR "\\"
#else
#define OS_PATH_SEP     '/'
#define OS_PATH_SEP_STR "/"
#endif

bool os_path_is_sep(char c);
bool os_path_is_absolute(const char *path);

/* The last component: a pointer into path after the last separator (on
 * Windows also after a "C:" drive). "" when path ends in a separator. */
const char *os_path_basename(const char *path);

/* Length of the directory part, without the separator before the last
 * component, but keeping a root whole: "/a/b" 2, "/a" 1, "a" 0, "C:\a" 3,
 * "\\srv\share\a" 12. */
size_t os_path_dir_len(const char *path);

/* dir, one separator (OS_PATH_SEP, unless dir already ends in one or is
 * empty), name into buf. False, with buf "", if it does not fit. */
bool os_path_join(char *buf, size_t cap, const char *dir, const char *name);

/* Same path under the host's case and separator rule. No normalisation of
 * ".", ".." or doubled separators. */
bool os_path_equal(const char *a, const char *b);

/* True when path is dir or lies under it, by the same rule: "/usr/lib/x" is
 * under "/usr/lib" and "/usr/lib/", "/usr/libx" is not. */
bool os_path_has_prefix(const char *path, const char *dir);

#endif
