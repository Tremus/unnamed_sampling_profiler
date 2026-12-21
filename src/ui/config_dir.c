#include "ui/config_dir.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool make_dir(const char *path)
{
    if (mkdir(path, 0700) == 0) return true;
    struct stat st;
    return errno == EEXIST && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

bool ui_config_path(char *buf, size_t cap, const char *name)
{
    char dir[1024];
    const char *home = getenv("HOME");
    const char *xdg = getenv("XDG_CONFIG_HOME");
    int n;
#ifdef __APPLE__
    (void)xdg;
    if (!home || !*home) return false;
    snprintf(dir, sizeof dir, "%s/Library", home);
    if (!make_dir(dir)) return false;
    snprintf(dir, sizeof dir, "%s/Library/Application Support", home);
    if (!make_dir(dir)) return false;
    n = snprintf(dir, sizeof dir, "%s/Library/Application Support/profiler", home);
#else
    if (xdg && *xdg) {
        n = snprintf(dir, sizeof dir, "%s", xdg);
    } else {
        if (!home || !*home) return false;
        n = snprintf(dir, sizeof dir, "%s/.config", home);
    }
    if (n < 0 || (size_t)n >= sizeof dir || !make_dir(dir)) return false;
    n = snprintf(dir + n, sizeof dir - (size_t)n, "/profiler");
    if (n < 0) return false;
    n = (int)strlen(dir);
#endif
    if (n < 0 || (size_t)n >= sizeof dir || !make_dir(dir)) return false;
    int m = snprintf(buf, cap, "%s/%s", dir, name);
    return m > 0 && (size_t)m < cap;
}

bool ui_config_read(const char *name, char *buf, size_t cap)
{
    char path[1100];
    if (cap == 0 || !ui_config_path(path, sizeof path, name)) return false;
    /* no symlink at the file, and a FIFO cannot hang the read */
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    struct stat st;
    if (fd < 0) return false;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) { close(fd); return false; }
    FILE *f = fdopen(fd, "rb");
    if (!f) { close(fd); return false; }
    size_t n = fread(buf, 1, cap - 1, f);
    bool big = n == cap - 1 && fgetc(f) != EOF;
    fclose(f);
    if (big) return false;
    buf[n] = 0;
    return true;
}

bool ui_config_write(const char *name, const char *text)
{
    char path[1100], tmp[1120];
    if (!ui_config_path(path, sizeof path, name)) return false;
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    unlink(tmp); /* a stale or planted temporary never gets written through */
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    FILE *f = fdopen(fd, "wb");
    if (!f) { close(fd); remove(tmp); return false; }
    size_t len = strlen(text);
    bool ok = fwrite(text, 1, len, f) == len;
    ok = fclose(f) == 0 && ok;
    if (ok) ok = rename(tmp, path) == 0;
    if (!ok) remove(tmp);
    return ok;
}
