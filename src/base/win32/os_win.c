#include "base/win32/os_win.h"

#include <stdlib.h>
#include <string.h>

OsError os_win_error(DWORD e)
{
    switch (e) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_DRIVE:
    case ERROR_BAD_NETPATH:
    case ERROR_BAD_NET_NAME:
        return OS_ERR_NOT_FOUND;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
    case ERROR_PRIVILEGE_NOT_HELD:
        return OS_ERR_DENIED;
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS:
        return OS_ERR_EXISTS;
    case ERROR_DIRECTORY:
        return OS_ERR_NOT_DIR;
    case ERROR_INVALID_NAME:
    case ERROR_BAD_PATHNAME:
    case ERROR_NO_UNICODE_TRANSLATION:
        return OS_ERR_BAD_PATH;
    case ERROR_FILENAME_EXCED_RANGE:
    case ERROR_INSUFFICIENT_BUFFER:
        return OS_ERR_TOO_LONG;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
        return OS_ERR_NO_MEMORY;
    default:
        return OS_ERR_IO;
    }
}

OsError os_win_wide_dup(const char *s, size_t extra, wchar_t **out)
{
    *out = NULL;
    if (!s || !s[0]) return OS_ERR_BAD_PATH;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    if (n <= 0) return OS_ERR_BAD_PATH;
    wchar_t *w = (wchar_t *)malloc(((size_t)n + extra) * sizeof(wchar_t));
    if (!w) return OS_ERR_NO_MEMORY;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n) != n) {
        free(w);
        return OS_ERR_BAD_PATH;
    }
    *out = w;
    return OS_OK;
}

OsError os_win_to_utf8(const wchar_t *w, int n, char *buf, size_t cap)
{
    if (cap == 0) return OS_ERR_TOO_LONG;
    buf[0] = 0;
    if (n == 0) return OS_OK;
    int need = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, n, NULL, 0, NULL, NULL);
    if (need <= 0) return OS_ERR_BAD_PATH;
    /* need excludes the NUL when n >= 0 and includes it when n == -1 */
    size_t total = (size_t)need + (n < 0 ? 0 : 1);
    if (total > cap) return OS_ERR_TOO_LONG;
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, n, buf, (int)cap, NULL, NULL) != need) {
        buf[0] = 0;
        return OS_ERR_IO;
    }
    buf[total - 1] = 0;
    return OS_OK;
}

OsError os_win_path(const char *path, wchar_t **out)
{
    static const wchar_t pfx[] = L"\\\\?\\";
    static const wchar_t unc[] = L"\\\\?\\UNC\\";
    wchar_t *w;
    OsError err = os_win_wide_dup(path, 0, &w);
    *out = NULL;
    if (err != OS_OK) return err;
    if (wcsncmp(w, pfx, 4) == 0 || wcsncmp(w, L"\\\\.\\", 4) == 0) {
        *out = w;
        return OS_OK;
    }
    DWORD need = GetFullPathNameW(w, 0, NULL, NULL);
    if (need == 0) {
        err = os_win_error(GetLastError());
        free(w);
        return err == OS_ERR_IO ? OS_ERR_BAD_PATH : err;
    }
    wchar_t *full = (wchar_t *)malloc((size_t)need * sizeof(wchar_t));
    if (!full) {
        free(w);
        return OS_ERR_NO_MEMORY;
    }
    DWORD got = GetFullPathNameW(w, need, full, NULL);
    free(w);
    if (got == 0 || got >= need) {
        free(full);
        return OS_ERR_BAD_PATH;
    }
    bool is_unc = full[0] == L'\\' && full[1] == L'\\';
    size_t plen = is_unc ? 8 : 4;
    size_t skip = is_unc ? 2 : 0;
    wchar_t *o = (wchar_t *)malloc((plen + (size_t)got - skip + 1) * sizeof(wchar_t));
    if (!o) {
        free(full);
        return OS_ERR_NO_MEMORY;
    }
    memcpy(o, is_unc ? unc : pfx, plen * sizeof(wchar_t));
    memcpy(o + plen, full + skip, ((size_t)got - skip + 1) * sizeof(wchar_t));
    free(full);
    *out = o;
    return OS_OK;
}
