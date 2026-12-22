#include "posix_priv.h"

#include <string.h>

#include "base/os_path.h"

bool os_path_is_sep(char c) { return c == '/'; }

bool os_path_is_absolute(const char *path) { return path && path[0] == '/'; }

const char *os_path_basename(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

size_t os_path_dir_len(const char *path)
{
    const char *s = strrchr(path, '/');
    if (!s) return 0;
    size_t i = (size_t)(s - path);
    while (i > 0 && path[i - 1] == '/') i--;
    return i == 0 ? 1 : i;   /* the root stays whole */
}

bool os_path_join(char *buf, size_t cap, const char *dir, const char *name)
{
    size_t dl = strlen(dir), nl = strlen(name);
    bool sep = dl > 0 && dir[dl - 1] != '/';
    if (cap == 0) return false;
    if (dl + (sep ? 1 : 0) + nl >= cap) { buf[0] = 0; return false; }
    memcpy(buf, dir, dl);
    if (sep) buf[dl++] = '/';
    memcpy(buf + dl, name, nl + 1);
    return true;
}

bool os_path_equal(const char *a, const char *b) { return strcmp(a, b) == 0; }

bool os_path_has_prefix(const char *path, const char *dir)
{
    size_t dl = strlen(dir);
    if (strncmp(path, dir, dl) != 0) return false;
    if (path[dl] == 0) return true;
    return (dl > 0 && dir[dl - 1] == '/') || path[dl] == '/';
}
