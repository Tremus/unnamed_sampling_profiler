#include "base/os_path.h"

#include <string.h>

bool os_path_is_sep(char c) { return c == '\\' || c == '/'; }

static bool is_drive(const char *p)
{
    return ((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':';
}

bool os_path_is_absolute(const char *path)
{
    if (is_drive(path) && os_path_is_sep(path[2])) return true;
    return os_path_is_sep(path[0]) && os_path_is_sep(path[1]);
}

const char *os_path_basename(const char *path)
{
    const char *b = path;
    if (is_drive(path)) b = path + 2;
    for (const char *p = b; *p; p++)
        if (os_path_is_sep(*p)) b = p + 1;
    return b;
}

/* Length of the root, with the separator that ends it: "C:\" 3, "C:" 2,
 * "\" 1, "\\srv\share\" 12. */
static size_t root_len(const char *p)
{
    size_t n = 0;
    if (is_drive(p)) return os_path_is_sep(p[2]) ? 3 : 2;
    if (os_path_is_sep(p[0]) && os_path_is_sep(p[1])) {
        n = 2;
        for (int part = 0; part < 2; part++) {   /* server, then share */
            while (p[n] && !os_path_is_sep(p[n])) n++;
            if (!p[n]) return n;
            n++;
        }
        return n;
    }
    return os_path_is_sep(p[0]) ? 1 : 0;
}

size_t os_path_dir_len(const char *path)
{
    size_t root = root_len(path);
    size_t n = (size_t)(os_path_basename(path) - path);
    while (n > root && os_path_is_sep(path[n - 1])) n--;
    return n < root ? root : n;
}

bool os_path_join(char *buf, size_t cap, const char *dir, const char *name)
{
    size_t dl = strlen(dir), nl = strlen(name);
    bool sep = dl > 0 && !os_path_is_sep(dir[dl - 1]);
    if (cap == 0) return false;
    if (dl + (sep ? 1 : 0) + nl + 1 > cap) {
        buf[0] = 0;
        return false;
    }
    memcpy(buf, dir, dl);
    if (sep) buf[dl++] = OS_PATH_SEP;
    memcpy(buf + dl, name, nl + 1);
    return true;
}

static char fold(char c)
{
    if (c == '/') return '\\';
    if (c >= 'A' && c <= 'Z') return (char)(c - 'A' + 'a');
    return c;
}

bool os_path_equal(const char *a, const char *b)
{
    for (; *a && *b; a++, b++)
        if (fold(*a) != fold(*b)) return false;
    return *a == *b;
}

bool os_path_has_prefix(const char *path, const char *dir)
{
    size_t dl = strlen(dir);
    if (dl == 0) return false;
    for (size_t i = 0; i < dl; i++)
        if (!path[i] || fold(path[i]) != fold(dir[i])) return false;
    return os_path_is_sep(dir[dl - 1]) || path[dl] == 0 || os_path_is_sep(path[dl]);
}
