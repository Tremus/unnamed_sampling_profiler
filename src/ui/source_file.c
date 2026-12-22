#include "ui/source_file.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_file.h"
#include "base/os_path.h"

const char *source_status_text(SourceStatus st)
{
    switch (st) {
    case SRC_OK:        return "ok";
    case SRC_BAD_PATH:  return "The path is not one this view will open (it must be absolute, free of \"..\", and name a source file).";
    case SRC_NOT_FOUND: return "The file does not exist on this machine.";
    case SRC_DENIED:    return "The file is not shown: it is a symbolic link or junction, not a regular file, or not readable.";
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
    while (i > 0 && path[i - 1] != '.' && !os_path_is_sep(path[i - 1])) i--;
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
    if (!path || !os_path_is_absolute(path)) return SRC_BAD_PATH;
    size_t n = strlen(path);
    if (n == 0 || n >= SRC_MAX_PATH) return SRC_BAD_PATH;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)path[i] < 0x20 || path[i] == 0x7f) return SRC_BAD_PATH;
#ifdef _WIN32
    /* Only "X:\" or "X:/": a UNC path (\\server\share, \\?\, \\.\) in debug info would make the GUI open a network
     * connection and offer the user's credentials. */
    {
        char d = path[0];
        bool letter = (d >= 'A' && d <= 'Z') || (d >= 'a' && d <= 'z');
        if (!letter || path[1] != ':' || !os_path_is_sep(path[2])) return SRC_BAD_PATH;
    }
    /* A colon names a stream and the rest are wildcards or reserved: only the drive's colon is a name character here. */
    for (size_t i = 0; i < n; i++)
        if (strchr("*?\"<>|", path[i]) || (path[i] == ':' && i != 1)) return SRC_BAD_PATH;
#endif
    /* no ".." component (and no "." one: nothing legitimate writes it) */
    for (size_t i = 0; i < n;) {
        while (i < n && os_path_is_sep(path[i])) i++;
        size_t s = i;
        while (i < n && !os_path_is_sep(path[i])) i++;
        size_t cl = i - s;
        if (cl == 2 && path[s] == '.' && path[s + 1] == '.') return SRC_BAD_PATH;
        if (cl == 1 && path[s] == '.') return SRC_BAD_PATH;
    }
    if (os_path_is_sep(path[n - 1])) return SRC_BAD_PATH;
    return ext_ok(path, n) ? SRC_OK : SRC_BAD_PATH;
}

/* ------------------------------------------------------------------ open */

/* Open path read-only with no link on the way (a symlink, or on Windows a junction), a regular file
 * at the end (os_file_open_read with OS_OPEN_NO_LINKS walks it from the root a component at a time).
 * The three root links of macOS are rewritten to their targets first, since they are links. */
static OsError open_nolinks(const char *path, OsFile *f)
{
#ifndef _WIN32
    while (path[0] == '/' && path[1] == '/') path++;   /* "//tmp/x" is "/tmp/x" */
#endif
#ifdef __APPLE__
    char buf[SRC_MAX_PATH + 16];
    static const char *const roots[] = { "/tmp", "/var", "/etc" };
    for (size_t i = 0; i < 3; i++) {
        size_t rl = strlen(roots[i]);
        if (strncmp(path, roots[i], rl) == 0 && (path[rl] == '/' || path[rl] == 0)) {
            snprintf(buf, sizeof buf, "/private%s", path);
            path = buf;
            break;
        }
    }
#endif
    return os_file_open_read(path, OS_OPEN_NO_LINKS | OS_OPEN_REGULAR, f);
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
    OsFile f;
    OsError e = open_nolinks(path, &f);
    if (e != OS_OK) {
        switch (e) {
        case OS_ERR_NOT_FOUND: case OS_ERR_NOT_DIR: return SRC_NOT_FOUND;
        case OS_ERR_LINK: case OS_ERR_DENIED: case OS_ERR_NOT_FILE: return SRC_DENIED;
        case OS_ERR_BAD_PATH: return SRC_BAD_PATH;
        case OS_ERR_NO_MEMORY: return SRC_NO_MEMORY;
        default: return SRC_IO;
        }
    }
    char *buf = malloc((size_t)SRC_MAX_BYTES + 2);
    if (!buf) { os_file_close(&f); return SRC_NO_MEMORY; }
    size_t got = 0;
    /* up to one byte more than the cap, to tell "exactly the cap" from "cut" */
    e = os_file_read_at(f, buf, (size_t)SRC_MAX_BYTES + 1, 0, &got);
    os_file_close(&f);
    if (e != OS_OK) { free(buf); return SRC_IO; }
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
