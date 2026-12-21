#include "ui/source_file.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

const char *source_status_text(SourceStatus st)
{
    switch (st) {
    case SRC_OK:        return "ok";
    case SRC_BAD_PATH:  return "The path is not one this view will open (it must be absolute, free of \"..\", and name a source file).";
    case SRC_NOT_FOUND: return "The file does not exist on this machine.";
    case SRC_DENIED:    return "The file is not shown: it is a symbolic link, not a regular file, or not readable.";
    case SRC_IO:        return "The file could not be read.";
    case SRC_NO_MEMORY: return "Out of memory.";
    }
    return "";
}

/* ------------------------------------------------------------------ path */

static const char *const k_ext[] = {
    "c", "h", "cc", "cpp", "cxx", "c++", "hh", "hpp", "hxx", "h++", "inl", "inc", "ipp", "tcc", "m", "mm",
    "s", "asm", "rs", "go", "swift", "zig", "d", "f", "f90", "cl", "metal", "def", "y", "l", "ixx", "cu",
};

static bool ext_ok(const char *path, size_t n)
{
    size_t i = n;
    while (i > 0 && path[i - 1] != '.' && path[i - 1] != '/') i--;
    if (i == 0 || path[i - 1] != '.') return false;
    const char *e = path + i;
    size_t en = n - i;
    if (en == 0 || en > 8) return false;
    char low[9];
    for (size_t k = 0; k < en; k++) {
        char c = e[k];
        low[k] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    low[en] = 0;
    for (size_t k = 0; k < sizeof k_ext / sizeof k_ext[0]; k++)
        if (strcmp(low, k_ext[k]) == 0) return true;
    return false;
}

SourceStatus source_path_check(const char *path)
{
    if (!path || path[0] != '/') return SRC_BAD_PATH;
    size_t n = strlen(path);
    if (n == 0 || n >= SRC_MAX_PATH) return SRC_BAD_PATH;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)path[i] < 0x20 || path[i] == 0x7f) return SRC_BAD_PATH;
    /* no ".." component (and no "." one: nothing legitimate writes it) */
    for (size_t i = 0; i < n;) {
        while (i < n && path[i] == '/') i++;
        size_t s = i;
        while (i < n && path[i] != '/') i++;
        size_t cl = i - s;
        if (cl == 2 && path[s] == '.' && path[s + 1] == '.') return SRC_BAD_PATH;
        if (cl == 1 && path[s] == '.') return SRC_BAD_PATH;
    }
    if (path[n - 1] == '/') return SRC_BAD_PATH;
    return ext_ok(path, n) ? SRC_OK : SRC_BAD_PATH;
}

/* ------------------------------------------------------------------ open */

/* Open path component by component with O_NOFOLLOW, so no directory or file on
 * the way may be a symbolic link. The three root links of macOS are rewritten
 * to their targets first. Returns an fd or -1 with errno set (ELOOP for a link). */
static int open_nofollow(const char *path)
{
    char buf[SRC_MAX_PATH + 16];
    while (path[0] == '/' && path[1] == '/') path++;   /* "//tmp/x" is "/tmp/x" */
    const char *p = path;
    static const char *const roots[] = { "/tmp", "/var", "/etc" };
    for (size_t i = 0; i < 3; i++) {
        size_t rl = strlen(roots[i]);
        if (strncmp(path, roots[i], rl) == 0 && (path[rl] == '/' || path[rl] == 0)) {
            snprintf(buf, sizeof buf, "/private%s", path);
            p = buf;
            break;
        }
    }
    char work[SRC_MAX_PATH + 16];
    size_t n = strlen(p);
    if (n >= sizeof work) { errno = ENAMETOOLONG; return -1; }
    memcpy(work, p, n + 1);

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

/* -------------------------------------------------------------- sanitise */

static bool cont(unsigned char c) { return (c & 0xC0u) == 0x80u; }

/* Replaces, byte for byte, whatever the drawing code must not see. */
static void sanitise(char *t, size_t n)
{
    unsigned char *b = (unsigned char *)t;
    size_t i = 0;
    while (i < n) {
        unsigned char c = b[i];
        if (c < 0x80) {
            if (c < 0x20 && c != '\n' && c != '\t' && c != '\r') b[i] = '?';
            else if (c == 0x7f) b[i] = '?';
            i++;
            continue;
        }
        size_t len = 0;
        if (c >= 0xC2 && c <= 0xDF) len = 2;
        else if (c >= 0xE0 && c <= 0xEF) len = 3;
        else if (c >= 0xF0 && c <= 0xF4) len = 4;
        bool ok = len && i + len <= n;
        for (size_t k = 1; ok && k < len; k++) ok = cont(b[i + k]);
        if (ok && len >= 3) {
            unsigned char c1 = b[i + 1];
            if (c == 0xE0 && c1 < 0xA0) ok = false;
            else if (c == 0xED && c1 > 0x9F) ok = false;
            else if (c == 0xF0 && c1 < 0x90) ok = false;
            else if (c == 0xF4 && c1 > 0x8F) ok = false;
        }
        if (ok && c == 0xC2 && b[i + 1] < 0xA0) ok = false;                /* C1 controls, NEL */
        if (ok && len == 2 && c == 0xD8 && b[i + 1] == 0x9C) ok = false;   /* U+061C arabic letter mark */
        if (ok && c == 0xE2) {
            unsigned char c1 = b[i + 1], c2 = b[i + 2];
            if (c1 == 0x80 && (c2 == 0x8E || c2 == 0x8F || (c2 >= 0xA8 && c2 <= 0xAE))) ok = false; /* marks, separators, overrides */
            if (c1 == 0x81 && c2 >= 0xA6 && c2 <= 0xA9) ok = false;                                   /* isolates */
        }
        if (!ok) { b[i++] = '?'; continue; }
        i += len;
    }
}

/* Takes ownership of text (malloc'd, len bytes, room for a NUL). */
static SourceStatus index_text(char *text, size_t len, bool truncated, SourceFile *out)
{
    sanitise(text, len);
    /* line count, capped */
    uint32_t lines = 0;
    size_t cut = len;
    for (size_t i = 0; i < len; i++) {
        if (text[i] == '\n') {
            lines++;
            if (lines == SRC_MAX_LINES) { cut = i + 1; truncated = true; break; }
        }
    }
    len = cut;
    if (len && text[len - 1] != '\n') lines++;
    text[len] = 0;
    uint32_t *starts = malloc(((size_t)lines + 1) * sizeof *starts);
    if (!starts) { free(text); return SRC_NO_MEMORY; }
    uint32_t li = 0;
    size_t i = 0;
    while (i < len && li < lines) {
        starts[li++] = (uint32_t)i;
        const char *nl = memchr(text + i, '\n', len - i);
        i = nl ? (size_t)(nl - text) + 1 : len;
    }
    starts[lines] = (uint32_t)len;
    out->text = text;
    out->starts = starts;
    out->len = (uint32_t)len;
    out->lines = lines;
    out->truncated = truncated;
    return SRC_OK;
}

SourceStatus source_file_from_memory(const char *text, size_t len, SourceFile *out)
{
    memset(out, 0, sizeof *out);
    bool trunc = false;
    if (len > SRC_MAX_BYTES) { len = SRC_MAX_BYTES; trunc = true; }
    char *c = malloc(len + 1);
    if (!c) return SRC_NO_MEMORY;
    if (len) memcpy(c, text, len);
    return index_text(c, len, trunc, out);
}

SourceStatus source_file_read(const char *path, SourceFile *out)
{
    memset(out, 0, sizeof *out);
    SourceStatus st = source_path_check(path);
    if (st != SRC_OK) return st;
    int fd = open_nofollow(path);
    if (fd < 0) {
        switch (errno) {
        case ENOENT: case ENOTDIR: return SRC_NOT_FOUND;
        case ELOOP: case EACCES: case EPERM: case EISDIR: return SRC_DENIED;
        default: return SRC_IO;
        }
    }
    struct stat sb;
    if (fstat(fd, &sb) != 0) { close(fd); return SRC_IO; }
    if (!S_ISREG(sb.st_mode)) { close(fd); return SRC_DENIED; }
    char *buf = malloc((size_t)SRC_MAX_BYTES + 2);
    if (!buf) { close(fd); return SRC_NO_MEMORY; }
    size_t got = 0;
    while (got < (size_t)SRC_MAX_BYTES + 1) {
        ssize_t r = read(fd, buf + got, (size_t)SRC_MAX_BYTES + 1 - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(buf);
            close(fd);
            return SRC_IO;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    close(fd);
    bool trunc = got > (size_t)SRC_MAX_BYTES;
    if (trunc) got = SRC_MAX_BYTES;
    char *small = realloc(buf, got + 1);   /* give back the 4 MiB a small file did not use */
    if (small) buf = small;
    /* the file grew or shrank under us: whatever was read is what is shown */
    return index_text(buf, got, trunc, out);
}

void source_file_free(SourceFile *f)
{
    free(f->text);
    free(f->starts);
    memset(f, 0, sizeof *f);
}

bool source_file_line(const SourceFile *f, uint32_t n, const char **text, uint32_t *len)
{
    if (!f->starts || n == 0 || n > f->lines) return false;
    uint32_t a = f->starts[n - 1], b = f->starts[n];
    if (b > a && f->text[b - 1] == '\n') b--;
    if (b > a && f->text[b - 1] == '\r') b--;
    *text = f->text + a;
    *len = b - a;
    return true;
}
