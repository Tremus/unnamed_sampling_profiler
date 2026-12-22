#ifndef BASE_POSIX_PRIV_H
#define BASE_POSIX_PRIV_H

/* Shared by src/base/posix/os_*.c only. The feature macros must come before
 * the first system header, so every file includes this one first. The build
 * is -std=c99 without extensions, which hides POSIX and BSD names. */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE 1
#else
#define _GNU_SOURCE 1
#endif

#include <errno.h>
#include <limits.h>

#include "base/os_file.h"

/* errno to OsError. */
static inline OsError os_err_from_errno(int e)
{
    switch (e) {
    case 0:            return OS_OK;
    case ENOENT:       return OS_ERR_NOT_FOUND;
    case EACCES:
    case EPERM:
    case EROFS:        return OS_ERR_DENIED;
    case ELOOP:        return OS_ERR_LINK;
    case EISDIR:       return OS_ERR_NOT_FILE;
    case ENOTDIR:      return OS_ERR_NOT_DIR;
    case EEXIST:       return OS_ERR_EXISTS;
    case ENAMETOOLONG: return OS_ERR_TOO_LONG;
    case EFBIG:
    case EOVERFLOW:    return OS_ERR_TOO_BIG;
    case ENOMEM:       return OS_ERR_NO_MEMORY;
    default:           return OS_ERR_IO;
    }
}

#endif
