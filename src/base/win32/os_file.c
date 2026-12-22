#include "base/os_file.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "base/os_path.h"
#include "base/win32/os_win.h"

#ifndef SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
#define SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE 0x2
#endif

#define SHARE_ALL (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)

struct OsDir {
    HANDLE          h;
    bool            pending;     /* fd holds the first entry, not yet returned */
    WIN32_FIND_DATAW fd;
    char            name[1024];  /* 255 wide chars are at most 765 UTF-8 bytes */
};

static OsError last_error(void) { return os_win_error(GetLastError()); }

static HANDLE h_of(OsFile f) { return (HANDLE)f.h; }

/* Open for reading or for attributes only; directories and reparse points
 * included. reparse: open a link itself instead of what it points to. */
static HANDLE open_any(const wchar_t *w, DWORD access, bool reparse)
{
    return CreateFileW(w, access, SHARE_ALL, NULL, OPEN_EXISTING,
                       FILE_FLAG_BACKUP_SEMANTICS | (reparse ? FILE_FLAG_OPEN_REPARSE_POINT : 0),
                       NULL);
}

#ifndef IO_REPARSE_TAG_SYMLINK
#define IO_REPARSE_TAG_SYMLINK 0xA000000Cl
#endif
#ifndef IO_REPARSE_TAG_MOUNT_POINT
#define IO_REPARSE_TAG_MOUNT_POINT 0xA0000003l
#endif

/* A reparse point that redirects a path: a symbolic link or a junction. Other
 * reparse points (OneDrive placeholders, dedup, WSL files) are ordinary files
 * and directories to a reader and do not count as links. */
static bool tag_is_link(DWORD tag)
{
    return tag == (DWORD)IO_REPARSE_TAG_SYMLINK || tag == (DWORD)IO_REPARSE_TAG_MOUNT_POINT;
}

/* Whether the open handle h, with attributes attrs, is a link (symlink or
 * junction). Unknown counts as a link. */
static bool handle_is_link(HANDLE h, DWORD attrs)
{
    FILE_ATTRIBUTE_TAG_INFO ti;
    if (!(attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &ti, sizeof ti)) return true;
    return tag_is_link(ti.ReparseTag);
}

/* No component of the absolute \?\ path w may be a link. Each directory on
 * the way is opened (itself, not what it points to) and kept open, without
 * FILE_SHARE_DELETE, so it cannot be renamed or replaced by a junction until
 * the caller has opened the file and calls close_held. Attributes are read from
 * the handle. The handles are returned in *held (malloc'd, *nheld of them).
 * Edits w temporarily. */
static void close_held(HANDLE *held, size_t n)
{
    for (size_t i = 0; i < n; i++) CloseHandle(held[i]);
    free(held);
}

static OsError walk_no_links(wchar_t *w, HANDLE **held_out, size_t *nheld_out)
{
    size_t i = 0, n = 0, len = wcslen(w);
    HANDLE *held = (HANDLE *)malloc((len / 2 + 2) * sizeof(HANDLE));
    OsError err = OS_OK;
    *held_out = NULL;
    *nheld_out = 0;
    if (!held) return OS_ERR_NO_MEMORY;
    if (wcsncmp(w, L"\\\\?\\UNC\\", 8) == 0) {
        i = 8;
        for (int part = 0; part < 2; part++) {   /* server, share */
            while (w[i] && w[i] != L'\\') i++;
            if (w[i]) i++;
        }
    } else if (wcsncmp(w, L"\\\\?\\", 4) == 0 || wcsncmp(w, L"\\\\.\\", 4) == 0) {
        i = 4;
        if (w[i] && w[i + 1] == L':' && w[i + 2] == L'\\') i += 3;   /* drive root */
    }
    while (w[i] && err == OS_OK) {
        size_t j = i;
        while (w[j] && w[j] != L'\\') j++;
        if (j > i) {
            wchar_t save = w[j];
            w[j] = 0;
            HANDLE h = CreateFileW(w, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                   OPEN_EXISTING,
                                   FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
            w[j] = save;
            if (h == INVALID_HANDLE_VALUE) {
                err = last_error();
            } else {
                held[n++] = h;
                BY_HANDLE_FILE_INFORMATION bi;
                if (!GetFileInformationByHandle(h, &bi)) err = last_error();
                else if (handle_is_link(h, bi.dwFileAttributes)) err = OS_ERR_LINK;
            }
        }
        i = w[j] ? j + 1 : j;
    }
    if (err != OS_OK) {
        close_held(held, n);
        return err;
    }
    *held_out = held;
    *nheld_out = n;
    return OS_OK;
}

static OsError open_wide(wchar_t *w, uint32_t flags, OsFile *f)
{
    bool nofollow = (flags & (OS_OPEN_NOFOLLOW | OS_OPEN_NO_LINKS)) != 0;
    HANDLE *held = NULL;
    size_t nheld = 0;
    OsError err;
    if (flags & OS_OPEN_NO_LINKS) {
        err = walk_no_links(w, &held, &nheld);
        if (err != OS_OK) return err;
    }
    HANDLE h = open_any(w, GENERIC_READ, nofollow);
    BY_HANDLE_FILE_INFORMATION bi;
    err = OS_OK;
    if (h == INVALID_HANDLE_VALUE) {
        err = last_error();
    } else if (!GetFileInformationByHandle(h, &bi)) {
        err = last_error();
    } else if (nofollow && (bi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        if (handle_is_link(h, bi.dwFileAttributes)) {
            err = OS_ERR_LINK;
        } else {
            /* a placeholder or similar: read it as the file it presents */
            CloseHandle(h);
            h = open_any(w, GENERIC_READ, false);
            if (h == INVALID_HANDLE_VALUE) err = last_error();
            else if (!GetFileInformationByHandle(h, &bi)) err = last_error();
        }
    }
    if (err == OS_OK && (flags & OS_OPEN_REGULAR) &&
        ((bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || GetFileType(h) != FILE_TYPE_DISK))
        err = OS_ERR_NOT_FILE;
    if (held) close_held(held, nheld);
    if (err != OS_OK) {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        return err;
    }
    f->h = (intptr_t)h;
    return OS_OK;
}

OsError os_file_open_read(const char *path, uint32_t flags, OsFile *f)
{
    f->h = -1;
    wchar_t *w;
    OsError err = os_win_path(path, &w);
    if (err != OS_OK) return err;
    err = open_wide(w, flags, f);
    free(w);
    return err;
}

OsError os_file_read_at(OsFile f, void *buf, size_t n, uint64_t off, size_t *got)
{
    size_t total = 0;
    *got = 0;
    if (f.h == -1) return OS_ERR_IO;
    while (total < n) {
        size_t left = n - total;
        DWORD chunk = left > (1u << 30) ? (1u << 30) : (DWORD)left;
        uint64_t o = off + total;
        OVERLAPPED ov;
        DWORD r = 0;
        memset(&ov, 0, sizeof ov);
        ov.Offset = (DWORD)o;
        ov.OffsetHigh = (DWORD)(o >> 32);
        if (!ReadFile(h_of(f), (char *)buf + total, chunk, &r, &ov)) {
            DWORD e = GetLastError();
            if (e == ERROR_HANDLE_EOF) break;
            return os_win_error(e);
        }
        if (r == 0) break;
        total += r;
    }
    *got = total;
    return OS_OK;
}

OsError os_file_size(OsFile f, uint64_t *size)
{
    LARGE_INTEGER s;
    *size = 0;
    if (f.h == -1 || !GetFileSizeEx(h_of(f), &s)) return f.h == -1 ? OS_ERR_IO : last_error();
    *size = (uint64_t)s.QuadPart;
    return OS_OK;
}

void os_file_close(OsFile *f)
{
    if (f->h == -1) return;
    CloseHandle(h_of(*f));
    f->h = -1;
}

OsError os_file_read_all(const char *path, uint32_t flags, size_t max, char **data, size_t *len)
{
    OsFile f = OS_FILE_INIT;
    uint64_t size;
    size_t got;
    *data = NULL;
    *len = 0;
    OsError err = os_file_open_read(path, flags | OS_OPEN_REGULAR, &f);
    if (err != OS_OK) return err;
    err = os_file_size(f, &size);
    if (err == OS_OK && size > max) err = OS_ERR_TOO_BIG;
    if (err != OS_OK) {
        os_file_close(&f);
        return err;
    }
    char *p = (char *)malloc((size_t)size + 1);
    if (!p) {
        os_file_close(&f);
        return OS_ERR_NO_MEMORY;
    }
    err = os_file_read_at(f, p, (size_t)size, 0, &got);
    os_file_close(&f);
    if (err != OS_OK) {
        free(p);
        return err;
    }
    p[got] = 0;
    *data = p;
    *len = got;
    return OS_OK;
}

OsError os_file_map(const char *path, const void **data, uint64_t *size)
{
    OsFile f = OS_FILE_INIT;
    *data = NULL;
    *size = 0;
    OsError err = os_file_open_read(path, OS_OPEN_REGULAR, &f);
    if (err != OS_OK) return err;
    uint64_t sz;
    err = os_file_size(f, &sz);
    if (err == OS_OK && sz == 0) err = OS_ERR_NOT_FILE;
    if (err != OS_OK) {
        os_file_close(&f);
        return err;
    }
    HANDLE m = CreateFileMappingW(h_of(f), NULL, PAGE_READONLY, 0, 0, NULL);
    if (!m) {
        err = last_error();
        os_file_close(&f);
        return err;
    }
    void *view = MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
    err = view ? OS_OK : last_error();
    CloseHandle(m);   /* the view keeps the mapping alive */
    os_file_close(&f);
    if (!view) return err;
    *data = view;
    *size = sz;
    return OS_OK;
}

void os_file_unmap(const void *data, uint64_t size)
{
    (void)size;
    if (data) UnmapViewOfFile(data);
}

static void remove_tmp(const wchar_t *wt)
{
    DWORD a = GetFileAttributesW(wt);
    if (a == INVALID_FILE_ATTRIBUTES) return;
    if (a & FILE_ATTRIBUTE_DIRECTORY) {
        if (a & FILE_ATTRIBUTE_REPARSE_POINT) RemoveDirectoryW(wt);   /* the link, not its target */
        return;
    }
    if (a & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(wt, a & ~(DWORD)FILE_ATTRIBUTE_READONLY);
    DeleteFileW(wt);
}

OsError os_file_write_atomic(const char *path, const void *data, size_t n)
{
    wchar_t *wp;
    OsError err = os_win_path(path, &wp);
    if (err != OS_OK) return err;
    size_t len = wcslen(wp);
    wchar_t *wt = (wchar_t *)malloc((len + 5) * sizeof(wchar_t));
    if (!wt) {
        free(wp);
        return OS_ERR_NO_MEMORY;
    }
    memcpy(wt, wp, len * sizeof(wchar_t));
    memcpy(wt + len, L".tmp", 5 * sizeof(wchar_t));
    remove_tmp(wt);
    HANDLE h = CreateFileW(wt, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        err = last_error();
        goto done;
    }
    const char *p = (const char *)data;
    size_t left = n;
    while (left > 0) {
        DWORD chunk = left > (1u << 30) ? (1u << 30) : (DWORD)left;
        DWORD w = 0;
        if (!WriteFile(h, p, chunk, &w, NULL) || w == 0) {
            err = last_error();
            if (err == OS_OK) err = OS_ERR_IO;
            break;
        }
        p += w;
        left -= w;
    }
    if (err == OS_OK && !FlushFileBuffers(h)) err = last_error();
    CloseHandle(h);
    if (err == OS_OK &&
        !MoveFileExW(wt, wp, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        err = last_error();
    if (err != OS_OK) DeleteFileW(wt);
done:
    free(wt);
    free(wp);
    return err;
}

OsError os_stat(const char *path, bool follow, OsFileInfo *info)
{
    wchar_t *w;
    info->kind = OS_KIND_NONE;
    info->size = 0;
    OsError err = os_win_path(path, &w);
    if (err != OS_OK) return err;
    HANDLE h = open_any(w, FILE_READ_ATTRIBUTES, !follow);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return last_error();
    BY_HANDLE_FILE_INFORMATION bi;
    if (!GetFileInformationByHandle(h, &bi)) {
        err = last_error();
        CloseHandle(h);
        return err;
    }
    DWORD type = GetFileType(h);
    bool is_link = !follow && handle_is_link(h, bi.dwFileAttributes);
    CloseHandle(h);
    if (!follow && is_link) {
        info->kind = OS_KIND_LINK;
    } else if (bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        info->kind = OS_KIND_DIR;
    } else if (type != FILE_TYPE_DISK) {
        info->kind = OS_KIND_OTHER;
    } else {
        info->kind = OS_KIND_FILE;
        info->size = ((uint64_t)bi.nFileSizeHigh << 32) | bi.nFileSizeLow;
    }
    return OS_OK;
}

bool os_file_is_executable(const char *path)
{
    OsFileInfo fi;
    size_t n = strlen(path);
    if (n < 4 || _stricmp(path + n - 4, ".exe") != 0) return false;
    return os_stat(path, true, &fi) == OS_OK && fi.kind == OS_KIND_FILE;
}

OsError os_mkdir(const char *path)
{
    wchar_t *w;
    OsError err = os_win_path(path, &w);
    if (err != OS_OK) return err;
    err = CreateDirectoryW(w, NULL) ? OS_OK : last_error();
    free(w);
    return err;
}

OsError os_remove_file(const char *path)
{
    wchar_t *w;
    OsError err = os_win_path(path, &w);
    if (err != OS_OK) return err;
    DWORD a = GetFileAttributesW(w);
    BOOL ok;
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) &&
        (a & FILE_ATTRIBUTE_REPARSE_POINT))
        ok = RemoveDirectoryW(w);   /* a link to a directory */
    else
        ok = DeleteFileW(w);
    err = ok ? OS_OK : last_error();
    free(w);
    return err;
}

OsError os_remove_dir(const char *path)
{
    wchar_t *w;
    OsError err = os_win_path(path, &w);
    if (err != OS_OK) return err;
    err = RemoveDirectoryW(w) ? OS_OK : last_error();
    free(w);
    return err;
}

OsError os_rename(const char *from, const char *to)
{
    wchar_t *wf, *wt;
    OsError err = os_win_path(from, &wf);
    if (err != OS_OK) return err;
    err = os_win_path(to, &wt);
    if (err != OS_OK) {
        free(wf);
        return err;
    }
    err = MoveFileExW(wf, wt, MOVEFILE_REPLACE_EXISTING) ? OS_OK : last_error();
    free(wf);
    free(wt);
    return err;
}

static uint64_t mix64(uint64_t x)
{
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

OsError os_temp_dir(const char *prefix, char *buf, size_t cap)
{
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    static volatile LONG64 counter;
    wchar_t tmp[MAX_PATH + 2];
    if (cap > 0) buf[0] = 0;
    if (cap == 0) return OS_ERR_TOO_LONG;
    for (const char *p = prefix; *p; p++)
        if (os_path_is_sep(*p)) return OS_ERR_BAD_PATH;
    DWORD n = GetTempPathW((DWORD)(sizeof tmp / sizeof tmp[0]), tmp);
    if (n == 0 || n >= sizeof tmp / sizeof tmp[0]) return n == 0 ? last_error() : OS_ERR_TOO_LONG;
    OsError err = os_win_to_utf8(tmp, (int)n, buf, cap);
    if (err != OS_OK) {
        buf[0] = 0;
        return err;
    }
    size_t dl = strlen(buf), pl = strlen(prefix);
    while (dl > 0 && os_path_is_sep(buf[dl - 1])) buf[--dl] = 0;
    if (dl + 1 + pl + 6 + 1 > cap) {
        buf[0] = 0;
        return OS_ERR_TOO_LONG;
    }
    buf[dl++] = '\\';
    memcpy(buf + dl, prefix, pl);
    dl += pl;
    for (int attempt = 0; attempt < 100; attempt++) {
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        uint64_t r = mix64((uint64_t)q.QuadPart ^ ((uint64_t)GetCurrentProcessId() << 32) ^
                           ((uint64_t)GetCurrentThreadId() << 16) ^
                           (uint64_t)InterlockedIncrement64(&counter));
        for (int i = 0; i < 6; i++) {
            buf[dl + (size_t)i] = alphabet[r % 36];
            r /= 36;
        }
        buf[dl + 6] = 0;
        err = os_mkdir(buf);
        if (err != OS_ERR_EXISTS) break;
    }
    if (err != OS_OK) buf[0] = 0;
    return err;
}

OsError os_symlink(const char *target, const char *path, bool dir)
{
    wchar_t *wt, *wp;
    OsError err = os_win_wide_dup(target, 0, &wt);
    if (err != OS_OK) return err;
    for (wchar_t *c = wt; *c; c++)
        if (*c == L'/') *c = L'\\';   /* a link target keeps its separators as written */
    err = os_win_path(path, &wp);
    if (err != OS_OK) {
        free(wt);
        return err;
    }
    DWORD fl = dir ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0;
    BOOL ok = CreateSymbolicLinkW(wp, wt, fl | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE);
    if (!ok && GetLastError() == ERROR_INVALID_PARAMETER) ok = CreateSymbolicLinkW(wp, wt, fl);
    if (ok) err = OS_OK;
    else if (GetLastError() == ERROR_PRIVILEGE_NOT_HELD) err = OS_ERR_UNSUPPORTED;
    else err = last_error();
    free(wt);
    free(wp);
    return err;
}

OsError os_real_path(const char *path, char *buf, size_t cap)
{
    wchar_t *w;
    if (cap > 0) buf[0] = 0;
    OsError err = os_win_path(path, &w);
    if (err != OS_OK) return err;
    HANDLE h = open_any(w, 0, false);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return last_error();
    DWORD need = GetFinalPathNameByHandleW(h, NULL, 0, VOLUME_NAME_DOS);
    if (need == 0) {
        err = last_error();
        CloseHandle(h);
        return err;
    }
    wchar_t *fp = (wchar_t *)malloc(((size_t)need + 1) * sizeof(wchar_t));
    if (!fp) {
        CloseHandle(h);
        return OS_ERR_NO_MEMORY;
    }
    DWORD got = GetFinalPathNameByHandleW(h, fp, need + 1, VOLUME_NAME_DOS);
    CloseHandle(h);
    if (got == 0 || got > need) {
        free(fp);
        return OS_ERR_IO;
    }
    const wchar_t *s = fp;
    wchar_t *unc = NULL;
    if (wcsncmp(fp, L"\\\\?\\UNC\\", 8) == 0) {
        unc = fp + 6;   /* keep "\\" */
        unc[0] = L'\\';
        unc[1] = L'\\';
        s = unc;
    } else if (wcsncmp(fp, L"\\\\?\\", 4) == 0) {
        s = fp + 4;
    }
    err = os_win_to_utf8(s, -1, buf, cap);
    free(fp);
    return err;
}

OsError os_full_path(const char *path, char *buf, size_t cap)
{
    wchar_t *w;
    if (cap > 0) buf[0] = 0;
    OsError err = os_win_wide_dup(path, 0, &w);
    if (err != OS_OK) return err;
    DWORD need = GetFullPathNameW(w, 0, NULL, NULL);
    if (need == 0) {
        err = last_error();
        free(w);
        return err;
    }
    wchar_t *fp = (wchar_t *)malloc(((size_t)need + 1) * sizeof(wchar_t));
    if (!fp) {
        free(w);
        return OS_ERR_NO_MEMORY;
    }
    DWORD got = GetFullPathNameW(w, need + 1, fp, NULL);
    free(w);
    if (got == 0 || got > need) {
        free(fp);
        return OS_ERR_IO;
    }
    err = os_win_to_utf8(fp, -1, buf, cap);
    free(fp);
    return err;
}

OsError os_dir_open(const char *path, OsDir **out)
{
    wchar_t *w;
    *out = NULL;
    OsError err = os_win_path(path, &w);
    if (err != OS_OK) return err;
    DWORD a = GetFileAttributesW(w);
    if (a == INVALID_FILE_ATTRIBUTES) {
        err = last_error();
        free(w);
        return err;
    }
    if (!(a & FILE_ATTRIBUTE_DIRECTORY)) {
        free(w);
        return OS_ERR_NOT_DIR;
    }
    size_t len = wcslen(w);
    wchar_t *pat = (wchar_t *)realloc(w, (len + 3) * sizeof(wchar_t));
    if (!pat) {
        free(w);
        return OS_ERR_NO_MEMORY;
    }
    if (pat[len - 1] != L'\\') pat[len++] = L'\\';
    pat[len++] = L'*';
    pat[len] = 0;
    OsDir *d = (OsDir *)calloc(1, sizeof *d);
    if (!d) {
        free(pat);
        return OS_ERR_NO_MEMORY;
    }
    d->h = FindFirstFileExW(pat, FindExInfoBasic, &d->fd, FindExSearchNameMatch, NULL,
                            FIND_FIRST_EX_LARGE_FETCH);
    free(pat);
    if (d->h == INVALID_HANDLE_VALUE) {
        err = last_error();
        free(d);
        return err;
    }
    d->pending = true;
    *out = d;
    return OS_OK;
}

const char *os_dir_next(OsDir *d, OsKind *kind)
{
    if (kind) *kind = OS_KIND_NONE;
    if (!d || d->h == INVALID_HANDLE_VALUE) return NULL;
    for (;;) {
        if (d->pending) d->pending = false;
        else if (!FindNextFileW(d->h, &d->fd)) return NULL;
        const wchar_t *n = d->fd.cFileName;
        if (n[0] == L'.' && (n[1] == 0 || (n[1] == L'.' && n[2] == 0))) continue;
        if (os_win_to_utf8(n, -1, d->name, sizeof d->name) != OS_OK) continue;
        if (kind) {
            DWORD a = d->fd.dwFileAttributes;
            if ((a & FILE_ATTRIBUTE_REPARSE_POINT) && tag_is_link(d->fd.dwReserved0)) *kind = OS_KIND_LINK;
            else if (a & FILE_ATTRIBUTE_DIRECTORY) *kind = OS_KIND_DIR;
            else *kind = OS_KIND_FILE;
        }
        return d->name;
    }
}

void os_dir_close(OsDir **d)
{
    if (!d || !*d) return;
    if ((*d)->h != INVALID_HANDLE_VALUE) FindClose((*d)->h);
    free(*d);
    *d = NULL;
}
