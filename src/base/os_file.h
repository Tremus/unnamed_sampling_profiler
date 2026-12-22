#ifndef BASE_OS_FILE_H
#define BASE_OS_FILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Files and directories. POSIX in src/base/posix/os_file.c,
 * Win32 in src/base/win32/os_file.c.
 *
 * Strings. Every path in and every name out is UTF-8. The Win32 side converts
 * to UTF-16 at the call and back; a path that is not valid UTF-8 fails with
 * OS_ERR_BAD_PATH and never reaches the system. Absolute paths longer than
 * MAX_PATH work on Windows (the implementation adds the \\?\ prefix). Output
 * strings go to a caller buffer, are always NUL-ended, and a result that does
 * not fit fails with OS_ERR_TOO_LONG.
 *
 * Errors. Functions that can fail return OsError, OS_OK (0) on success; errno
 * and GetLastError are not part of the contract. On failure every out-value
 * is cleared (file handles to h == -1, pointers to NULL, sizes to 0, strings
 * to ""). OS_ERR_LINK means a symbolic link, or on Windows a symlink or junction
 * (other reparse points, such as OneDrive placeholders, are not links), was met where the call refuses one.
 *
 * Threads. Every function may be called from any thread. One OsFile may be
 * read by several threads at once through os_file_read_at, which takes an
 * offset and has no file position. An OsDir belongs to one thread at a time.
 *
 * Files are opened so that they never block (a FIFO or device fails or reads
 * nothing at once), are not inherited by child processes, and, on Windows,
 * share read, write and delete with other openers. */

typedef enum {
    OS_OK = 0,
    OS_ERR_NOT_FOUND,     /* the path or a directory on it does not exist */
    OS_ERR_DENIED,        /* no permission */
    OS_ERR_LINK,          /* a symbolic link or junction where none is allowed */
    OS_ERR_NOT_FILE,      /* not a regular file (directory, FIFO, device) where one is required */
    OS_ERR_NOT_DIR,       /* not a directory where one is required */
    OS_ERR_EXISTS,        /* os_mkdir: something already has that name */
    OS_ERR_BAD_PATH,      /* empty, not UTF-8, or refused by the system as a name */
    OS_ERR_TOO_LONG,      /* a path or result does not fit */
    OS_ERR_TOO_BIG,       /* os_file_read_all: the file is over the limit */
    OS_ERR_NO_MEMORY,
    OS_ERR_UNSUPPORTED,   /* not possible here (os_symlink without the right on Windows) */
    OS_ERR_IO             /* anything else */
} OsError;

/* What a path names. */
typedef enum {
    OS_KIND_NONE = 0,     /* nothing there (only from os_dir_next: unknown, ask os_stat) */
    OS_KIND_FILE,         /* a regular file */
    OS_KIND_DIR,
    OS_KIND_LINK,         /* symbolic link or junction, seen only when not followed */
    OS_KIND_OTHER         /* FIFO, socket, device */
} OsKind;

typedef struct {
    OsKind   kind;
    uint64_t size;        /* bytes, for a regular file; 0 otherwise */
} OsFileInfo;

/* An open file: the fd on POSIX, the HANDLE on Windows. h == -1 is "no file"
 * (also INVALID_HANDLE_VALUE). OS_FILE_INIT is an initialiser, valid for a
 * static too: OsFile f = OS_FILE_INIT; to clear one, set f.h = -1. */
typedef struct { intptr_t h; } OsFile;
#define OS_FILE_INIT { -1 }

/* os_file_open_read flags. */
enum {
    OS_OPEN_NOFOLLOW = 1u << 0,  /* the last component may not be a link: OS_ERR_LINK */
    OS_OPEN_NO_LINKS = 1u << 1,  /* no component may be a link (implies NOFOLLOW): the path is
                                    walked from the root, one component at a time */
    OS_OPEN_REGULAR  = 1u << 2   /* must be a regular file, else OS_ERR_NOT_FILE */
};

/* Open for reading. flags is a set of OS_OPEN_*. */
OsError os_file_open_read(const char *path, uint32_t flags, OsFile *f);

/* Read up to n bytes at off, retrying short reads and interrupts until n bytes
 * or the end of the file. *got is the count read; *got < n only at the end.
 * Does not move any file position. */
OsError os_file_read_at(OsFile f, void *buf, size_t n, uint64_t off, size_t *got);

/* Size in bytes of an open file. */
OsError os_file_size(OsFile f, uint64_t *size);

/* Close and set f->h to -1. Does nothing when f->h is already -1. */
void os_file_close(OsFile *f);

/* Read a whole file into a malloc'd buffer with a NUL after the last byte
 * (*len excludes it); the caller frees it. A file of more than max bytes is
 * OS_ERR_TOO_BIG and nothing is returned. flags as os_file_open_read;
 * OS_OPEN_REGULAR is always implied. */
OsError os_file_read_all(const char *path, uint32_t flags, size_t max, char **data, size_t *len);

/* Map a whole regular file read-only and private; no handle stays open. A
 * file cut short while mapped can fault on access (SIGBUS on POSIX), so map
 * only files that do not change (the shared cache). An empty file is
 * OS_ERR_NOT_FILE. */
OsError os_file_map(const char *path, const void **data, uint64_t *size);

/* Undo os_file_map. Exactly the data and size it returned. */
void os_file_unmap(const void *data, uint64_t size);

/* Replace path's contents with data, all or nothing: write "<path>.tmp" (an
 * old one, or a link of that name, is removed first and never written
 * through; created owner-only, 0600 on POSIX), then rename it over path. If
 * path is a link, the link is replaced, not followed. On failure path is
 * unchanged and the temporary is removed. */
OsError os_file_write_atomic(const char *path, const void *data, size_t n);

/* What path names. follow: whether a final link is followed (stat) or
 * reported as OS_KIND_LINK (lstat). A missing path is OS_ERR_NOT_FOUND. */
OsError os_stat(const char *path, bool follow, OsFileInfo *info);

/* True if path is a regular file this user may run: access(X_OK) on POSIX; on
 * Windows a regular file whose name ends in ".exe" (any case). Links are
 * followed. */
bool os_file_is_executable(const char *path);

/* Create one directory, owner-only (0700 on POSIX, the inherited ACL on
 * Windows). Something already there of any kind is OS_ERR_EXISTS. */
OsError os_mkdir(const char *path);

/* Remove a file or a link (not what it points to). */
OsError os_remove_file(const char *path);

/* Remove an empty directory. */
OsError os_remove_dir(const char *path);

/* Rename from over to, replacing a file at to (MoveFileExW with
 * MOVEFILE_REPLACE_EXISTING on Windows). */
OsError os_rename(const char *from, const char *to);

/* Create a new, owner-only directory with a unique name
 * "<system temp dir>/<prefix>XXXXXX" (mkdtemp under $TMPDIR, else /tmp; under
 * GetTempPathW on Windows) and put its absolute path in buf. */
OsError os_temp_dir(const char *prefix, char *buf, size_t cap);

/* Make a symbolic link at path pointing to target. For tests. On Windows it
 * needs Developer Mode or the symlink privilege; without them it is
 * OS_ERR_UNSUPPORTED and the test skips that check. dir says whether the
 * target is a directory (Windows needs to know). */
OsError os_symlink(const char *target, const char *path, bool dir);

/* The absolute, canonical path of an existing file or directory, with every
 * link resolved (realpath; on Windows GetFinalPathNameByHandleW with the \\?\
 * prefix removed). A missing path is OS_ERR_NOT_FOUND. */
OsError os_real_path(const char *path, char *buf, size_t cap);

/* The absolute form of path against the current directory, without looking at
 * the file or resolving links: the path need not exist (GetFullPathNameW on
 * Windows, which also turns '/' into '\' and drops "." and ".." components;
 * POSIX: path as given when absolute, else the current directory, a '/' and
 * path). */
OsError os_full_path(const char *path, char *buf, size_t cap);


/* Directory iteration. "." and ".." are never returned; a name that cannot be
 * converted to UTF-8 is skipped. Order is the file system's. */
typedef struct OsDir OsDir;

OsError os_dir_open(const char *path, OsDir **d);

/* The next entry's name, valid until the next call or os_dir_close; NULL at
 * the end or on an error. *kind (if not NULL) is the entry's kind without
 * following links, or OS_KIND_NONE when the file system does not say (then
 * use os_stat). */
const char *os_dir_next(OsDir *d, OsKind *kind);

/* Close and set *d to NULL. Does nothing for NULL. */
void os_dir_close(OsDir **d);

#endif
