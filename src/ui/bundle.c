/* Application bundles: find the executable named by
 * a bundle's Info.plist. The property list is read as untrusted input: size
 * capped, every offset checked, only the top level dictionary looked at, the
 * name accepted only as a plain file name. */
#include "ui/bundle.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_file.h"
#include "base/os_path.h"

#define PLIST_MAX     ((size_t)1 << 20)
#define NAME_MAX_LEN  255
#define PATH_CAP      1024
#define KEY_EXE       "CFBundleExecutable"

static void bundle_set_err(char *err, size_t cap, const char *msg)
{
    if (err && cap) snprintf(err, cap, "%s", msg);
}

/* A name that cannot leave Contents/MacOS. */
static bool name_ok(const char *s)
{
    size_t n = strlen(s);
    if (n == 0 || n > NAME_MAX_LEN) return false;
    if (!strcmp(s, ".") || !strcmp(s, "..")) return false;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] < 0x20 || s[i] == 0x7f || s[i] == '/') return false;
    return true;
}

/* ------------------------------------------------------------------- XML */

/* Decodes the five predefined entities of text[0..n) into out. False when it
 * does not fit. */
static bool xml_text(const char *text, size_t n, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; i < n;) {
        char c = text[i];
        size_t adv = 1;
        if (c == '&') {
            static const struct { const char *ent; char ch; } k[] = {
                { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' }, { "&apos;", '\'' },
            };
            for (size_t e = 0; e < sizeof k / sizeof k[0]; e++) {
                size_t l = strlen(k[e].ent);
                if (i + l <= n && !memcmp(text + i, k[e].ent, l)) { c = k[e].ch; adv = l; break; }
            }
        }
        if (o + 1 >= cap) return false;
        out[o++] = c;
        i += adv;
    }
    out[o] = 0;
    return true;
}

/* The text between the end of the tag at `p` and the next occurrence of `close`;
 * *end is set after the closing tag. NULL when there is none. */
static const char *until(const char *p, const char *stop, const char *close, const char **end)
{
    size_t l = strlen(close);
    for (const char *q = p; q + l <= stop; q++) {
        if (*q == '<' && !memcmp(q, close, l)) {
            *end = q + l;
            return q;
        }
    }
    return NULL;
}

static bool xml_executable(const char *s, size_t len, char *name, size_t cap)
{
    const char *stop = s + len;
    int dict = 0, array = 0;
    bool want = false;
    const char *p = s;
    while (p < stop) {
        const char *lt = memchr(p, '<', (size_t)(stop - p));
        if (!lt) break;
        p = lt;
        if (stop - p >= 4 && !memcmp(p, "<!--", 4)) {
            const char *e = strstr(p + 4, "-->");
            if (!e || e >= stop) return false;
            p = e + 3;
            continue;
        }
        if (stop - p >= 2 && (p[1] == '?' || p[1] == '!')) {
            const char *e = memchr(p, '>', (size_t)(stop - p));
            if (!e) return false;
            p = e + 1;
            continue;
        }
        const char *gt = memchr(p, '>', (size_t)(stop - p));
        if (!gt) return false;
        bool closing = p[1] == '/';
        bool selfclose = gt[-1] == '/';
        const char *t = p + 1 + (closing ? 1 : 0);
        size_t tl = 0;
        while (t + tl < gt && t[tl] != ' ' && t[tl] != '\t' && t[tl] != '\n' && t[tl] != '\r' && t[tl] != '/') tl++;
        bool top = dict == 1 && array == 0;
        const char *after = gt + 1;

        if (tl == 4 && !memcmp(t, "dict", 4)) {
            if (!closing && want) return false; /* the value of the key is not a string */
            if (closing) dict--;
            else if (!selfclose) dict++;
            if (dict < 0) return false;
            p = after;
            continue;
        }
        if (tl == 5 && !memcmp(t, "array", 5)) {
            if (!closing && want && top) return false;
            if (closing) array--;
            else if (!selfclose) array++;
            if (array < 0) return false;
            p = after;
            continue;
        }
        if (closing) { p = after; continue; }
        if (top && tl == 3 && !memcmp(t, "key", 3) && !selfclose) {
            const char *end;
            const char *te = until(after, stop, "</key>", &end);
            if (!te) return false;
            char key[64];
            want = xml_text(after, (size_t)(te - after), key, sizeof key) && !strcmp(key, KEY_EXE);
            p = end;
            continue;
        }
        if (top && want) {
            if (tl != 6 || memcmp(t, "string", 6) || selfclose) return false;
            const char *end;
            const char *te = until(after, stop, "</string>", &end);
            if (!te) return false;
            char dec[NAME_MAX_LEN + 8];
            if (!xml_text(after, (size_t)(te - after), dec, sizeof dec) || !name_ok(dec) || strlen(dec) >= cap) return false;
            memcpy(name, dec, strlen(dec) + 1);
            return true;
        }
        p = after;
    }
    return false;
}

/* ---------------------------------------------------------------- binary */

static bool be_read(const unsigned char *d, size_t len, uint64_t off, unsigned n, uint64_t *out)
{
    if (n == 0 || n > 8 || off > len || len - off < n) return false;
    uint64_t v = 0;
    for (unsigned i = 0; i < n; i++) v = v << 8 | d[off + i];
    *out = v;
    return true;
}

typedef struct {
    const unsigned char *d;
    size_t               len;     /* of the whole file */
    size_t               objs_end; /* the trailer starts here */
    unsigned             off_size, ref_size;
    uint64_t             count, table;
} BPlist;

/* Offset of object `ref`, or false. */
static bool bp_offset(const BPlist *b, uint64_t ref, uint64_t *off)
{
    if (ref >= b->count) return false;
    uint64_t o;
    if (!be_read(b->d, b->objs_end, b->table + ref * b->off_size, b->off_size, &o)) return false;
    if (o < 8 || o >= b->objs_end) return false;
    *off = o;
    return true;
}

/* Marker nibble and element count at `off`; *data is where the payload starts. */
static bool bp_head(const BPlist *b, uint64_t off, unsigned *kind, uint64_t *n, uint64_t *data)
{
    if (off >= b->objs_end) return false;
    unsigned m = b->d[off];
    *kind = m >> 4;
    *n = m & 15;
    *data = off + 1;
    if (*n == 15) {
        if (*data >= b->objs_end) return false;
        unsigned im = b->d[*data];
        if ((im >> 4) != 1 || (im & 15) > 3) return false; /* an int of 1, 2, 4 or 8 bytes; 8 is allowed below */
        unsigned sz = 1u << (im & 15);
        if (!be_read(b->d, b->objs_end, *data + 1, sz, n)) return false;
        *data += 1 + sz;
    }
    return true;
}

static bool bp_equal_ascii(const BPlist *b, uint64_t ref, const char *want)
{
    uint64_t off, n, data;
    unsigned kind;
    if (!bp_offset(b, ref, &off) || !bp_head(b, off, &kind, &n, &data) || kind != 5) return false;
    return n == strlen(want) && data + n <= b->objs_end && !memcmp(b->d + data, want, (size_t)n);
}

static bool bplist_executable(const unsigned char *d, size_t len, char *name, size_t cap)
{
    if (len < 8 + 32 || memcmp(d, "bplist00", 8)) return false;
    BPlist b = { .d = d, .len = len, .objs_end = len - 32 };
    const unsigned char *t = d + len - 32;
    b.off_size = t[6];
    b.ref_size = t[7];
    uint64_t top;
    if (b.off_size == 0 || b.off_size > 8 || b.ref_size == 0 || b.ref_size > 8) return false;
    if (!be_read(t, 32, 8, 8, &b.count) || !be_read(t, 32, 16, 8, &top) || !be_read(t, 32, 24, 8, &b.table)) return false;
    if (b.count == 0 || b.count > len || top >= b.count) return false;
    if (b.table < 8 || b.table > b.objs_end || (b.objs_end - b.table) / b.off_size < b.count) return false;

    uint64_t off, n, data;
    unsigned kind;
    if (!bp_offset(&b, top, &off) || !bp_head(&b, off, &kind, &n, &data) || kind != 0xD) return false;
    if (n > b.count || (b.objs_end - data) / b.ref_size / 2 < n) return false;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t kref, vref;
        if (!be_read(d, b.objs_end, data + i * b.ref_size, b.ref_size, &kref)) return false;
        if (!bp_equal_ascii(&b, kref, KEY_EXE)) continue;
        if (!be_read(d, b.objs_end, data + (n + i) * b.ref_size, b.ref_size, &vref)) return false;
        uint64_t voff, vn, vdata;
        unsigned vkind;
        if (!bp_offset(&b, vref, &voff) || !bp_head(&b, voff, &vkind, &vn, &vdata) || vkind != 5) return false;
        if (vn > NAME_MAX_LEN || vdata + vn > b.objs_end || vn >= cap) return false;
        memcpy(name, d + vdata, (size_t)vn);
        name[vn] = 0;
        return name_ok(name) && strlen(name) == vn; /* an embedded NUL fails here */
    }
    return false;
}

bool bundle_plist_executable(const unsigned char *data, size_t len, char *name, size_t cap)
{
    if (!data || !len || len > PLIST_MAX || !cap) return false;
    if (len >= 8 && !memcmp(data, "bplist00", 8)) return bplist_executable(data, len, name, cap);
    char *copy = malloc(len + 1);
    if (!copy) return false;
    memcpy(copy, data, len);
    copy[len] = 0;
    bool ok = xml_executable(copy, len, name, cap);
    free(copy);
    return ok;
}

/* ---------------------------------------------------------------- bundle */

#ifdef __APPLE__

/* path without trailing slashes in out; false when too long. */
static bool strip_slashes(const char *path, char *out, size_t cap)
{
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/') n--;
    if (n == 0 || n >= cap) return false;
    memcpy(out, path, n);
    out[n] = 0;
    return true;
}

static bool has_app_suffix(const char *p)
{
    size_t n = strlen(p);
    if (n <= 4) return false;
    static const char ext[] = ".app";
    for (size_t i = 0; i < 4; i++) {
        char c = p[n - 4 + i];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        if (c != ext[i]) return false;
    }
    return true;
}

bool bundle_name_is_app(const char *path)
{
    char p[PATH_CAP];
    return path && strip_slashes(path, p, sizeof p) && has_app_suffix(p);
}

bool bundle_is_app(const char *path)
{
    char p[PATH_CAP];
    OsFileInfo fi;
    return path && strip_slashes(path, p, sizeof p) && has_app_suffix(p) && os_stat(p, true, &fi) == OS_OK &&
           fi.kind == OS_KIND_DIR;
}

bool bundle_resolve(const char *path, char *exe, size_t exe_cap, char *dir, size_t dir_cap, char *err, size_t err_cap)
{
    char p[PATH_CAP], real[PATH_CAP];
    if (!path || !path[0]) { bundle_set_err(err, err_cap, "Choose an application first."); return false; }
    if (!strip_slashes(path, p, sizeof p)) { bundle_set_err(err, err_cap, "The application path is too long."); return false; }
    OsFileInfo fi;
    if (os_real_path(p, real, sizeof real) != OS_OK) { bundle_set_err(err, err_cap, "No such application."); return false; }
    if (os_stat(real, true, &fi) != OS_OK || fi.kind != OS_KIND_DIR) { bundle_set_err(err, err_cap, "That is not an application bundle."); return false; }

    char plist[PATH_CAP];
    if (snprintf(plist, sizeof plist, "%s/Contents/Info.plist", real) >= (int)sizeof plist) {
        bundle_set_err(err, err_cap, "The application path is too long.");
        return false;
    }
    /* a regular file (a link is followed), at most PLIST_MAX bytes */
    char *data = NULL;
    size_t len = 0;
    OsError e = os_file_read_all(plist, 0, PLIST_MAX, &data, &len);
    if (e == OS_ERR_TOO_BIG) { bundle_set_err(err, err_cap, "Info.plist is too large to be one."); return false; }
    if (e == OS_ERR_NOT_FOUND || e == OS_ERR_NOT_DIR || e == OS_ERR_DENIED) {
        bundle_set_err(err, err_cap, "The bundle has no Contents/Info.plist.");
        return false;
    }
    if (e != OS_OK) { bundle_set_err(err, err_cap, "Info.plist cannot be read."); return false; }

    char name[NAME_MAX_LEN + 1];
    bool got = bundle_plist_executable((const unsigned char *)data, len, name, sizeof name);   /* an empty file fails here */
    free(data);
    if (!got) { bundle_set_err(err, err_cap, "Info.plist does not name a usable CFBundleExecutable."); return false; }

    char full[PATH_CAP];
    if (snprintf(full, sizeof full, "%s/Contents/MacOS/%s", real, name) >= (int)sizeof full) {
        bundle_set_err(err, err_cap, "The executable path is too long.");
        return false;
    }
    if (os_stat(full, true, &fi) != OS_OK) { bundle_set_err(err, err_cap, "The bundle's executable is missing (Contents/MacOS)."); return false; }
    if (fi.kind != OS_KIND_FILE || !os_file_is_executable(full)) {
        bundle_set_err(err, err_cap, "The bundle's executable is not an executable file.");
        return false;
    }

    char parent[PATH_CAP];
    size_t pl = os_path_dir_len(real);
    memcpy(parent, real, pl);
    parent[pl] = 0;
    if ((exe && strlen(full) >= exe_cap) || (dir && strlen(parent) >= dir_cap)) {
        bundle_set_err(err, err_cap, "The executable path is too long.");
        return false;
    }
    if (exe) memcpy(exe, full, strlen(full) + 1);
    if (dir) memcpy(dir, parent, strlen(parent) + 1);
    return true;
}

#else /* bundles are a macOS thing: elsewhere nothing is a bundle and a path stays as it is */

bool bundle_name_is_app(const char *path) { (void)path; return false; }

bool bundle_is_app(const char *path) { (void)path; return false; }

bool bundle_resolve(const char *path, char *exe, size_t exe_cap, char *dir, size_t dir_cap, char *err, size_t err_cap)
{
    if (!path || !path[0]) { bundle_set_err(err, err_cap, "Choose an executable first."); return false; }
    size_t n = strlen(path), dl = os_path_dir_len(path);
    if ((exe && n >= exe_cap) || (dir && dl >= dir_cap)) { bundle_set_err(err, err_cap, "The executable path is too long."); return false; }
    if (exe) memcpy(exe, path, n + 1);
    if (dir) { memcpy(dir, path, dl); dir[dl] = 0; }
    return true;
}

#endif
