#include "posix_priv.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base/os_file.h"

/* ------------------------------------------------------------------ open */

/* The walk now in source_file.c (open_nofollow), minus the rewrite of the
 * three macOS root links (/tmp, /var, /etc), which stays there. Every
 * component is opened relative to its parent with O_NOFOLLOW. Returns an fd,
 * or -1 with errno set (ELOOP for a link). */
static int open_no_links(const char *path)
{
    char work[PATH_MAX];
    size_t n = strlen(path);
    if (n >= sizeof work) { errno = ENAMETOOLONG; return -1; }
    memcpy(work, path, n + 1);

    int dir = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) return -1;
    char *s = work;
    for (;;) {
        while (*s == '/') s++;
        if (!*s) { close(dir); errno = EISDIR; return -1; }
        char *e = s;
        while (*e && *e != '/') e++;
        char *rest = e;
        while (*rest == '/') rest++;
        bool last = *rest == 0;
        *e = 0;
        int fd;
        if (last)
            fd = openat(dir, s, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        else
            fd = openat(dir, s, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int saved = errno;
        if (fd < 0 && !last && (saved == ENOTDIR || saved == ELOOP)) {
            /* macOS answers ENOTDIR for a symbolic link with O_DIRECTORY|O_NOFOLLOW */
            struct stat lst;
            if (fstatat(dir, s, &lst, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(lst.st_mode)) saved = ELOOP;
        }
        close(dir);
        if (fd < 0) { errno = saved; return -1; }
        if (last) return fd;
        dir = fd;
        s = rest;
    }
}

OsError os_file_open_read(const char *path, uint32_t flags, OsFile *f)
{
    f->h = -1;
    if (!path || !*path) return OS_ERR_BAD_PATH;
    int fd;
    if (flags & OS_OPEN_NO_LINKS) {
        if (path[0] != '/') return OS_ERR_BAD_PATH;   /* the walk starts at the root */
        fd = open_no_links(path);
    } else {
        int of = O_RDONLY | O_NONBLOCK | O_CLOEXEC;
        if (flags & OS_OPEN_NOFOLLOW) of |= O_NOFOLLOW;
        fd = open(path, of);
    }
    if (fd < 0) return os_err_from_errno(errno);
    if (flags & OS_OPEN_REGULAR) {
        struct stat st;
        if (fstat(fd, &st) != 0) { int e = errno; close(fd); return os_err_from_errno(e); }
        if (!S_ISREG(st.st_mode)) { close(fd); return OS_ERR_NOT_FILE; }
    }
    f->h = fd;
    return OS_OK;
}

OsError os_file_read_at(OsFile f, void *buf, size_t n, uint64_t off, size_t *got)
{
    uint8_t *p = buf;
    size_t done = 0;
    if (got) *got = 0;
    if (f.h < 0) return OS_ERR_IO;
    if (off > (uint64_t)INT64_MAX) return OS_ERR_IO;
    while (done < n) {
        ssize_t r = pread((int)f.h, p + done, n - done, (off_t)(off + done));
        if (r < 0) {
            if (errno == EINTR) continue;
            return os_err_from_errno(errno);
        }
        if (r == 0) break;
        done += (size_t)r;
    }
    if (got) *got = done;
    return OS_OK;
}

OsError os_file_size(OsFile f, uint64_t *size)
{
    struct stat st;
    *size = 0;
    if (f.h < 0) return OS_ERR_IO;
    if (fstat((int)f.h, &st) != 0) return os_err_from_errno(errno);
    if (st.st_size < 0) return OS_ERR_IO;
    *size = (uint64_t)st.st_size;
    return OS_OK;
}

void os_file_close(OsFile *f)
{
    if (f->h >= 0) close((int)f->h);
    f->h = -1;
}

OsError os_file_read_all(const char *path, uint32_t flags, size_t max, char **data, size_t *len)
{
    *data = NULL;
    *len = 0;
    OsFile f = OS_FILE_INIT;
    OsError err = os_file_open_read(path, flags | OS_OPEN_REGULAR, &f);
    if (err != OS_OK) return err;
    uint64_t size = 0;
    err = os_file_size(f, &size);
    if (err != OS_OK) { os_file_close(&f); return err; }

    if (max > SIZE_MAX - 2) max = SIZE_MAX - 2;
    size_t limit = max + 1;   /* reading one byte past max is how "too big" is seen */
    size_t cap = size < (uint64_t)limit ? (size_t)size + 1 : limit;
    char *buf = malloc(cap + 1);
    if (!buf) { os_file_close(&f); return OS_ERR_NO_MEMORY; }
    size_t total = 0;
    while (total < limit) {
        if (total == cap) {
            size_t ncap = cap > limit / 2 ? limit : cap * 2;
            char *nb = realloc(buf, ncap + 1);
            if (!nb) { free(buf); os_file_close(&f); return OS_ERR_NO_MEMORY; }
            buf = nb;
            cap = ncap;
        }
        size_t want = cap - total, got = 0;
        err = os_file_read_at(f, buf + total, want, total, &got);
        if (err != OS_OK) { free(buf); os_file_close(&f); return err; }
        total += got;
        if (got < want) break;   /* short read: the end of the file */
    }
    os_file_close(&f);
    if (total > max) { free(buf); return OS_ERR_TOO_BIG; }
    buf[total] = 0;
    *data = buf;
    *len = total;
    return OS_OK;
}

/* ------------------------------------------------------------------- map */

OsError os_file_map(const char *path, const void **data, uint64_t *size)
{
    *data = NULL;
    *size = 0;
    OsFile f = OS_FILE_INIT;
    OsError err = os_file_open_read(path, OS_OPEN_REGULAR, &f);
    if (err != OS_OK) return err;
    uint64_t sz = 0;
    err = os_file_size(f, &sz);
    if (err != OS_OK) { os_file_close(&f); return err; }
    if (sz == 0) { os_file_close(&f); return OS_ERR_NOT_FILE; }
    if (sz > (uint64_t)SIZE_MAX) { os_file_close(&f); return OS_ERR_TOO_BIG; }
    void *p = mmap(NULL, (size_t)sz, PROT_READ, MAP_PRIVATE, (int)f.h, 0);
    int e = errno;
    os_file_close(&f);
    if (p == MAP_FAILED) return e == ENOMEM ? OS_ERR_NO_MEMORY : OS_ERR_IO;
    *data = p;
    *size = sz;
    return OS_OK;
}

void os_file_unmap(const void *data, uint64_t size)
{
    if (data) munmap((void *)data, (size_t)size);
}

/* ----------------------------------------------------------------- write */

OsError os_file_write_atomic(const char *path, const void *data, size_t n)
{
    char tmp[PATH_MAX + 8];
    if (!path || !*path) return OS_ERR_BAD_PATH;
    if (strlen(path) + 5 > PATH_MAX) return OS_ERR_TOO_LONG;
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    unlink(tmp); /* a stale or planted temporary never gets written through */
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return os_err_from_errno(errno);
    const uint8_t *p = data;
    size_t done = 0;
    int e = 0;
    while (done < n) {
        ssize_t w = write(fd, p + done, n - done);
        if (w < 0) {
            if (errno == EINTR) continue;
            e = errno;
            break;
        }
        done += (size_t)w;
    }
    if (close(fd) != 0 && e == 0) e = errno;
    if (e == 0 && rename(tmp, path) != 0) e = errno;
    if (e != 0) {
        unlink(tmp);
        return os_err_from_errno(e);
    }
    return OS_OK;
}

/* ------------------------------------------------------------------ stat */

static OsKind kind_of_mode(mode_t m)
{
    if (S_ISREG(m)) return OS_KIND_FILE;
    if (S_ISDIR(m)) return OS_KIND_DIR;
    if (S_ISLNK(m)) return OS_KIND_LINK;
    return OS_KIND_OTHER;
}

OsError os_stat(const char *path, bool follow, OsFileInfo *info)
{
    struct stat st;
    info->kind = OS_KIND_NONE;
    info->size = 0;
    if (!path || !*path) return OS_ERR_BAD_PATH;
    if ((follow ? stat(path, &st) : lstat(path, &st)) != 0) return os_err_from_errno(errno);
    info->kind = kind_of_mode(st.st_mode);
    if (info->kind == OS_KIND_FILE && st.st_size > 0) info->size = (uint64_t)st.st_size;
    return OS_OK;
}

bool os_file_is_executable(const char *path)
{
    struct stat st;
    if (!path || !*path) return false;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode) && access(path, X_OK) == 0;
}

OsError os_mkdir(const char *path)
{
    if (!path || !*path) return OS_ERR_BAD_PATH;
    return mkdir(path, 0700) == 0 ? OS_OK : os_err_from_errno(errno);
}

OsError os_remove_file(const char *path)
{
    if (!path || !*path) return OS_ERR_BAD_PATH;
    return unlink(path) == 0 ? OS_OK : os_err_from_errno(errno);
}

OsError os_remove_dir(const char *path)
{
    if (!path || !*path) return OS_ERR_BAD_PATH;
    return rmdir(path) == 0 ? OS_OK : os_err_from_errno(errno);
}

OsError os_rename(const char *from, const char *to)
{
    if (!from || !*from || !to || !*to) return OS_ERR_BAD_PATH;
    return rename(from, to) == 0 ? OS_OK : os_err_from_errno(errno);
}

OsError os_temp_dir(const char *prefix, char *buf, size_t cap)
{
    char tmpl[PATH_MAX];
    if (cap == 0) return OS_ERR_TOO_LONG;
    buf[0] = 0;
    if (!prefix || strchr(prefix, '/')) return OS_ERR_BAD_PATH;
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    size_t tl = strlen(tmp);
    while (tl > 1 && tmp[tl - 1] == '/') tl--;   /* macOS's TMPDIR ends in a slash */
    int w = snprintf(tmpl, sizeof tmpl, "%.*s/%sXXXXXX", (int)tl, tmp, prefix);
    if (w < 0 || (size_t)w >= sizeof tmpl || (size_t)w >= cap) return OS_ERR_TOO_LONG;
    if (!mkdtemp(tmpl)) return os_err_from_errno(errno);
    memcpy(buf, tmpl, (size_t)w + 1);
    return OS_OK;
}

OsError os_symlink(const char *target, const char *path, bool dir)
{
    (void)dir;   /* only Windows needs to know */
    if (!target || !path || !*path) return OS_ERR_BAD_PATH;
    return symlink(target, path) == 0 ? OS_OK : os_err_from_errno(errno);
}

OsError os_real_path(const char *path, char *buf, size_t cap)
{
    char real[PATH_MAX];
    if (cap == 0) return OS_ERR_TOO_LONG;
    buf[0] = 0;
    if (!path || !*path) return OS_ERR_BAD_PATH;
    if (!realpath(path, real)) return os_err_from_errno(errno);
    size_t n = strlen(real);
    if (n >= cap) return OS_ERR_TOO_LONG;
    memcpy(buf, real, n + 1);
    return OS_OK;
}

OsError os_full_path(const char *path, char *buf, size_t cap)
{
    if (cap == 0) return OS_ERR_TOO_LONG;
    buf[0] = 0;
    if (!path || !*path) return OS_ERR_BAD_PATH;
    char cwd[PATH_MAX];
    const char *dir = "";
    if (path[0] != '/') {
        if (!getcwd(cwd, sizeof cwd)) return os_err_from_errno(errno);
        dir = cwd;
    }
    size_t dl = strlen(dir), pl = strlen(path);
    size_t slash = dl && dir[dl - 1] != '/' ? 1 : 0;   /* the cwd "/" already ends in one */
    size_t need = dl + slash + pl;
    if (need >= cap) return OS_ERR_TOO_LONG;
    memcpy(buf, dir, dl);
    if (slash) buf[dl++] = '/';
    memcpy(buf + dl, path, pl + 1);
    return OS_OK;
}

/* ------------------------------------------------------------------- dir */

struct OsDir {
    DIR *d;
};

OsError os_dir_open(const char *path, OsDir **out)
{
    *out = NULL;
    if (!path || !*path) return OS_ERR_BAD_PATH;
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return os_err_from_errno(errno);
    OsDir *d = malloc(sizeof *d);
    if (!d) { close(fd); return OS_ERR_NO_MEMORY; }
    d->d = fdopendir(fd);
    if (!d->d) {
        int e = errno;
        close(fd);
        free(d);
        return os_err_from_errno(e);
    }
    *out = d;
    return OS_OK;
}

const char *os_dir_next(OsDir *d, OsKind *kind)
{
    if (kind) *kind = OS_KIND_NONE;
    if (!d) return NULL;
    struct dirent *e;
    while ((e = readdir(d->d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if (kind) {
            switch (e->d_type) {
            case DT_REG: *kind = OS_KIND_FILE; break;
            case DT_DIR: *kind = OS_KIND_DIR; break;
            case DT_LNK: *kind = OS_KIND_LINK; break;
            case DT_UNKNOWN: *kind = OS_KIND_NONE; break;
            default: *kind = OS_KIND_OTHER; break;
            }
        }
        return e->d_name;
    }
    return NULL;
}

void os_dir_close(OsDir **d)
{
    if (!d || !*d) return;
    closedir((*d)->d);
    free(*d);
    *d = NULL;
}
