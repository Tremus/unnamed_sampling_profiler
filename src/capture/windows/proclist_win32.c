/* The attach picker's process list on Windows. A Toolhelp snapshot, then per process
 * a limited-rights open to read its token: kept when the user is ours and the token is not
 * elevated (the helper runs elevated and attaches only to the user's own, unelevated programs). */
#include <windows.h>
#include <tlhelp32.h>
#include <stdlib.h>
#include <string.h>

#include "capture/proclist.h"

int proclist_compare(const void *pa, const void *pb); /* proclist.c */

#define PL_SID_MAX 128u /* SECURITY_MAX_SID_SIZE is 68; TOKEN_USER adds a header */

/* TOKEN_USER into buf; false on failure. */
static BOOL pl_token_user(HANDLE token, BYTE *buf, DWORD cap)
{
    DWORD need = 0;
    return GetTokenInformation(token, TokenUser, buf, cap, &need);
}

static BOOL pl_token_elevated(HANDLE token)
{
    TOKEN_ELEVATION e;
    DWORD need = 0;
    if (!GetTokenInformation(token, TokenElevation, &e, sizeof e, &need)) return TRUE; /* unknown: leave it out */
    return e.TokenIsElevated != 0;
}

/* The basename of wide path as UTF-8 into name (PROCLIST_NAME_MAX), cut on a character boundary. */
static BOOL pl_name_utf8(const wchar_t *path, char name[PROCLIST_NAME_MAX])
{
    const wchar_t *base = path;
    for (const wchar_t *p = path; *p; p++)
        if (*p == L'\\' || *p == L'/') base = p + 1;
    char tmp[MAX_PATH * 4];
    int len = WideCharToMultiByte(CP_UTF8, 0, base, -1, tmp, (int)sizeof tmp, NULL, NULL);
    if (len <= 1) return FALSE;
    len--; /* without the NUL */
    if ((unsigned)len >= PROCLIST_NAME_MAX) {
        len = (int)PROCLIST_NAME_MAX - 1;
        while (len > 0 && ((unsigned char)tmp[len] & 0xC0) == 0x80) len--; /* not inside a sequence */
    }
    memcpy(name, tmp, (size_t)len);
    name[len] = 0;
    return len > 0;
}

uint32_t proclist_read(ProcEntry *out, uint32_t cap)
{
    if (cap == 0) return 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;

    HANDLE self_token = NULL;
    BYTE self_buf[PL_SID_MAX + sizeof(TOKEN_USER)];
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &self_token)
        || !pl_token_user(self_token, self_buf, (DWORD)sizeof self_buf)) {
        if (self_token) CloseHandle(self_token);
        CloseHandle(snap);
        return 0;
    }
    PSID me = ((TOKEN_USER *)self_buf)->User.Sid;
    DWORD self_pid = GetCurrentProcessId();

    uint32_t n = 0;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof pe;
    for (BOOL ok = Process32FirstW(snap, &pe); ok && n < cap; ok = Process32NextW(snap, &pe)) {
        if (pe.th32ProcessID == 0 || pe.th32ProcessID == self_pid) continue;
        HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
        if (!proc) continue; /* another user's, or protected */
        HANDLE token = NULL;
        BYTE buf[PL_SID_MAX + sizeof(TOKEN_USER)];
        BOOL keep = OpenProcessToken(proc, TOKEN_QUERY, &token)
                    && pl_token_user(token, buf, (DWORD)sizeof buf)
                    && EqualSid(((TOKEN_USER *)buf)->User.Sid, me)
                    && !pl_token_elevated(token);
        if (token) CloseHandle(token);
        if (keep) {
            wchar_t path[MAX_PATH * 2];
            DWORD plen = (DWORD)(sizeof path / sizeof path[0]);
            const wchar_t *src = pe.szExeFile;
            if (QueryFullProcessImageNameW(proc, 0, path, &plen) && plen > 0) src = path;
            if (pl_name_utf8(src, out[n].name)) {
                out[n].pid = pe.th32ProcessID;
                n++;
            }
        }
        CloseHandle(proc);
    }
    CloseHandle(self_token);
    CloseHandle(snap);
    qsort(out, n, sizeof out[0], proclist_compare);
    return n;
}
