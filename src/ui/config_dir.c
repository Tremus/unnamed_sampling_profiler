#include "ui/config_dir.h"

#include <stdlib.h>
#include <string.h>

#include "base/os_file.h"
#include "base/os_path.h"
#include "base/os_proc.h"

static bool make_dir(const char *path)
{
    OsError e = os_mkdir(path);
    if (e == OS_OK) return true;
    OsFileInfo fi;
    return e == OS_ERR_EXISTS && os_stat(path, true, &fi) == OS_OK && fi.kind == OS_KIND_DIR;
}

/* dir = dir/name, and make it. */
static bool descend(char *dir, size_t cap, const char *name)
{
    char t[1024];
    if (!os_path_join(t, sizeof t, dir, name) || strlen(t) >= cap) return false;
    memcpy(dir, t, strlen(t) + 1);
    return make_dir(dir);
}

bool ui_config_path(char *buf, size_t cap, const char *name)
{
    char dir[1024];
#if defined(_WIN32)
    /* %APPDATA%\profiler */
    if (os_getenv("APPDATA", dir, sizeof dir) != OS_OK) return false;
    if (!descend(dir, sizeof dir, "profiler")) return false;
#elif defined(__APPLE__)
    if (os_getenv("HOME", dir, sizeof dir) != OS_OK) return false;
    if (!descend(dir, sizeof dir, "Library") || !descend(dir, sizeof dir, "Application Support") ||
        !descend(dir, sizeof dir, "profiler"))
        return false;
#else
    if (os_getenv("XDG_CONFIG_HOME", dir, sizeof dir) == OS_OK) {
        if (!make_dir(dir)) return false;
    } else {
        if (os_getenv("HOME", dir, sizeof dir) != OS_OK) return false;
        if (!descend(dir, sizeof dir, ".config")) return false;
    }
    if (!descend(dir, sizeof dir, "profiler")) return false;
#endif
    return os_path_join(buf, cap, dir, name);
}

bool ui_config_read(const char *name, char *buf, size_t cap)
{
    char path[1100];
    if (cap == 0 || !ui_config_path(path, sizeof path, name)) return false;
    /* no link at the file (a symlink or a junction), a regular file only so a FIFO cannot hang the read,
     * and a file of cap bytes or more is refused */
    char *data;
    size_t len;
    if (os_file_read_all(path, OS_OPEN_NOFOLLOW, cap - 1, &data, &len) != OS_OK) return false;
    memcpy(buf, data, len);
    buf[len] = 0;
    free(data);
    return true;
}

bool ui_config_write(const char *name, const char *text)
{
    char path[1100];
    if (!ui_config_path(path, sizeof path, name)) return false;
    /* a stale or planted temporary, or a link at the file, is replaced and never written through */
    return os_file_write_atomic(path, text, strlen(text)) == OS_OK;
}
