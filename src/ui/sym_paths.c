#include "ui/sym_paths.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_path.h"
#include "symbols/symbols.h"
#include "ui/config_dir.h"

#define SP_HEADER "profiler-symbol-paths 1"
#define FILE_MAX (SYM_PATHS_MAX * (SYM_PATH_LEN + 1u) + 64u)

const char *sym_path_status_text(SymPathStatus s)
{
    switch (s) {
    case SYM_PATH_OK:        return "";
    case SYM_PATH_EMPTY:     return "Enter a folder path.";
    case SYM_PATH_TOO_LONG:  return "That path is too long.";
#ifdef _WIN32
    case SYM_PATH_RELATIVE:  return "The path must be absolute (C:\\folder or \\\\server\\share\\folder).";
#else
    case SYM_PATH_RELATIVE:  return "The path must be absolute (start with /).";
#endif
    case SYM_PATH_CONTROL:   return "The path has a control character.";
    case SYM_PATH_DOTS:      return "The path must not contain . or .. components.";
    case SYM_PATH_ROOT:      return "The root folder is too broad to search.";
    case SYM_PATH_DUPLICATE: return "That folder is already in the list.";
    case SYM_PATH_FULL:      return "The list is full.";
    }
    return "";
}

const char *sym_source_text(uint32_t source, uint32_t state)
{
    if (state == SYM_STATE_QUEUED) return "Queued";
    if (state == SYM_STATE_READING) return "Reading";
    if (state != SYM_STATE_DONE) return "Not read yet";
    switch (source) {
    case SYM_SOURCE_DSYM:            return "dSYM";
    case SYM_SOURCE_PDB:             return "PDB";
    case SYM_SOURCE_SHARED_CACHE:    return "Shared cache";
    case SYM_SOURCE_SYMBOL_TABLE:    return "Symbol table";
    case SYM_SOURCE_FUNCTION_STARTS: return "Function starts";
    case SYM_SOURCE_NONE:            return "None";
    }
    return "None";
}

static bool is_blank(char c) { return c == ' '; }

#ifdef _WIN32
static bool is_sep(char c) { return c == '\\' || c == '/'; }

static bool is_drive_at(const char *in, size_t n, size_t i)
{
    return i + 1 < n && ((in[i] >= 'A' && in[i] <= 'Z') || (in[i] >= 'a' && in[i] <= 'z')) && in[i + 1] == ':';
}

/* in[0..n) is trimmed and has no control character. Absolute is a drive ("C:" and a separator) or a UNC path (two
 * separators, then server and share). "\\?\" and "\\.\" in front are kept and looked through: what follows is
 * "C:" (a drive) or "UNC\" and a UNC path, else a UNC-like path. Written with '\', the drive letter in capitals,
 * doubled and trailing separators dropped. A drive root, a bare share and "\\server" are too broad or no folder
 * (ROOT, ROOT, RELATIVE); "C:x" and "\x" are relative. */
static SymPathStatus normalize_win(const char *in, size_t n, char *out)
{
    size_t o = 0, i = 0;
    bool drive = false;
    bool needsep;   /* the next component starts with a separator */
    if (n >= 3 && is_drive_at(in, n, 0) && is_sep(in[2])) {
        drive = true;
    } else if (n >= 2 && is_sep(in[0]) && is_sep(in[1])) {
        out[o++] = '\\';
        out[o++] = '\\';
        i = 2;
        if (i < n && (in[i] == '?' || in[i] == '.') && (i + 1 == n || is_sep(in[i + 1]))) {
            out[o++] = in[i];
            out[o++] = '\\';
            i += 1;
            while (i < n && is_sep(in[i])) i++;
            if (is_drive_at(in, n, i) && (i + 2 == n || is_sep(in[i + 2]))) {
                drive = true;
            } else if (i + 2 < n && (in[i] == 'U' || in[i] == 'u') && (in[i + 1] == 'N' || in[i + 1] == 'n') &&
                       (in[i + 2] == 'C' || in[i + 2] == 'c') && (i + 3 == n || is_sep(in[i + 3]))) {
                memcpy(out + o, "UNC\\", 4);
                o += 4;
                i += 3;
            }
        }
    } else {
        return SYM_PATH_RELATIVE;
    }
    if (drive) {
        out[o++] = (char)(in[i] >= 'a' ? in[i] - 32 : in[i]);
        out[o++] = ':';
        i += 2;
    }
    needsep = drive;
    size_t parts = 0;
    while (i < n) {
        while (i < n && is_sep(in[i])) i++;
        size_t s = i;
        while (i < n && !is_sep(in[i])) i++;
        size_t len = i - s;
        if (len == 0) break;
        if ((len == 1 && in[s] == '.') || (len == 2 && in[s] == '.' && in[s + 1] == '.')) return SYM_PATH_DOTS;
        if (needsep) out[o++] = '\\';
        memcpy(out + o, in + s, len);
        o += len;
        parts++;
        needsep = true;
    }
    if (drive && parts == 0) return SYM_PATH_ROOT;
    if (!drive && parts < 2) return SYM_PATH_RELATIVE;   /* no share */
    if (!drive && parts == 2) return SYM_PATH_ROOT;       /* "\\server\share" */
    out[o] = 0;
    return SYM_PATH_OK;
}
#endif

SymPathStatus sym_path_normalize(const char *in, char *out, size_t cap)
{
    if (cap < SYM_PATH_LEN) return SYM_PATH_TOO_LONG;
    while (is_blank(*in)) in++;
    size_t n = strlen(in);
    while (n && is_blank(in[n - 1])) n--;
    if (n == 0) return SYM_PATH_EMPTY;
    if (n >= SYM_PATH_LEN) return SYM_PATH_TOO_LONG;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)in[i] < 0x20 || in[i] == 0x7f) return SYM_PATH_CONTROL;
#ifdef _WIN32
    return normalize_win(in, n, out);
#else
    if (in[0] != '/') return SYM_PATH_RELATIVE;

    size_t o = 0;
    size_t i = 0;
    while (i < n) {
        while (i < n && in[i] == '/') i++;
        size_t s = i;
        while (i < n && in[i] != '/') i++;
        size_t len = i - s;
        if (len == 0) break;
        if ((len == 1 && in[s] == '.') || (len == 2 && in[s] == '.' && in[s + 1] == '.')) return SYM_PATH_DOTS;
        out[o++] = '/';
        memcpy(out + o, in + s, len);
        o += len;
    }
    if (o == 0) return SYM_PATH_ROOT;
    out[o] = 0;
    return SYM_PATH_OK;
#endif
}

static bool has(const SymPathList *l, const char *p)
{
    for (uint32_t i = 0; i < l->count; i++)
        if (os_path_equal(l->items[i], p)) return true;
    return false;
}

SymPathStatus sym_paths_add(SymPathList *l, const char *path, char *normalized, size_t cap)
{
    char tmp[SYM_PATH_LEN];
    SymPathStatus s = sym_path_normalize(path, tmp, sizeof tmp);
    if (s != SYM_PATH_OK) return s;
    if (has(l, tmp)) return SYM_PATH_DUPLICATE;
    if (l->count >= SYM_PATHS_MAX) return SYM_PATH_FULL;
    memcpy(l->items[l->count++], tmp, strlen(tmp) + 1);
    if (normalized && cap) snprintf(normalized, cap, "%s", tmp);
    return SYM_PATH_OK;
}

bool sym_paths_remove(SymPathList *l, uint32_t index)
{
    if (index >= l->count) return false;
    memmove(l->items[index], l->items[index + 1], (size_t)(l->count - index - 1) * SYM_PATH_LEN);
    l->count--;
    return true;
}

size_t sym_paths_format(const SymPathList *l, char *buf, size_t cap)
{
    size_t len = 0;
    const char *h = SP_HEADER "\n";
    size_t hl = strlen(h);
    if (len + hl < cap) memcpy(buf + len, h, hl);
    len += hl;
    for (uint32_t i = 0; i < l->count; i++) {
        size_t pl = strlen(l->items[i]);
        if (len + pl + 1 < cap) {
            memcpy(buf + len, l->items[i], pl);
            buf[len + pl] = '\n';
        }
        len += pl + 1;
    }
    if (cap) buf[len < cap ? len : cap - 1] = 0;
    return len;
}

bool sym_paths_parse(SymPathList *l, const char *text)
{
    l->count = 0;
    size_t hl = strlen(SP_HEADER);
    if (strncmp(text, SP_HEADER, hl) != 0 || (text[hl] != '\n' && text[hl] != '\r' && text[hl] != 0)) return false;
    const char *p = text + hl;
    while (*p) {
        while (*p == '\n' || *p == '\r') p++;
        const char *e = p;
        while (*e && *e != '\n' && *e != '\r') e++;
        size_t n = (size_t)(e - p);
        if (n > 0 && n < SYM_PATH_LEN) {
            char line[SYM_PATH_LEN];
            memcpy(line, p, n);
            line[n] = 0;
            sym_paths_add(l, line, NULL, 0); /* a bad, repeated or surplus line is skipped */
        }
        p = e;
    }
    return true;
}

bool sym_paths_load(SymPathList *l)
{
    char *text = malloc(FILE_MAX);
    bool ok = false;
    l->count = 0;
    if (text && ui_config_read(SYM_PATHS_FILE, text, FILE_MAX)) ok = sym_paths_parse(l, text);
    free(text);
    return ok;
}

bool sym_paths_save(const SymPathList *l)
{
    size_t need = sym_paths_format(l, NULL, 0);
    char *text = malloc(need + 1);
    if (!text) return false;
    sym_paths_format(l, text, need + 1);
    bool ok = ui_config_write(SYM_PATHS_FILE, text);
    free(text);
    return ok;
}
