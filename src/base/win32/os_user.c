#include "base/os_user.h"

#include <string.h>

#include <windows.h>
#include <sddl.h>

#include "base/win32/os_win.h"

/* The opaque storage. valid tells a user that was set from a zeroed one. */
typedef struct {
    uint32_t valid;
    uint32_t integrity;           /* mandatory-label RID of the token read */
    uint32_t pid;                 /* the client's pid, 0 unless from os_user_from_client_pid */
    uint32_t sid_len;
    intptr_t process;             /* the client's process HANDLE, 0 likewise */
    unsigned char sid[SECURITY_MAX_SID_SIZE];
} WinUser;

#define OS_STATIC_ASSERT(name, cond) typedef char os_assert_##name[(cond) ? 1 : -1]
OS_STATIC_ASSERT(user_size, sizeof(WinUser) <= sizeof(OsUser));

static WinUser *wu(OsUser *u) { return (WinUser *)(void *)u->u.b; }
static const WinUser *cwu(const OsUser *u) { return (const WinUser *)(const void *)u->u.b; }

/* Read the token's user SID and integrity into u (already zeroed). */
static OsError from_token(OsUser *u, HANDLE token)
{
    union { TOKEN_USER t; unsigned char b[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]; } user;
    union { TOKEN_MANDATORY_LABEL t; unsigned char b[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE]; } label;
    DWORD n = 0;
    if (!GetTokenInformation(token, TokenUser, &user, sizeof user, &n)) return OS_ERR_DENIED;
    if (!GetTokenInformation(token, TokenIntegrityLevel, &label, sizeof label, &n)) return OS_ERR_DENIED;
    PSID sid = user.t.User.Sid;
    if (!IsValidSid(sid)) return OS_ERR_DENIED;
    DWORD len = GetLengthSid(sid);
    if (len > SECURITY_MAX_SID_SIZE || !CopySid(len, wu(u)->sid, sid)) return OS_ERR_DENIED;
    PSID ls = label.t.Label.Sid;
    UCHAR subs = *GetSidSubAuthorityCount(ls);
    wu(u)->integrity = subs ? (uint32_t)*GetSidSubAuthority(ls, subs - 1u) : 0;
    wu(u)->sid_len = len;
    wu(u)->valid = 1;
    return OS_OK;
}

OsError os_user_current(OsUser *u)
{
    memset(u, 0, sizeof *u);
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return OS_ERR_DENIED;
    OsError e = from_token(u, token);
    CloseHandle(token);
    if (e != OS_OK) memset(u, 0, sizeof *u);
    return e;
}

OsError os_user_from_client_pid(OsUser *u, uint32_t pid)
{
    memset(u, 0, sizeof *u);
    if (pid == 0) return OS_ERR_DENIED;
    HANDLE p = OpenProcess(PROCESS_CREATE_PROCESS | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return OS_ERR_DENIED;
    HANDLE token;
    if (!OpenProcessToken(p, TOKEN_QUERY, &token)) {
        CloseHandle(p);
        return OS_ERR_DENIED;
    }
    OsError e = from_token(u, token);
    CloseHandle(token);
    if (e != OS_OK) {
        CloseHandle(p);
        memset(u, 0, sizeof *u);
        return e;
    }
    wu(u)->process = (intptr_t)p;
    wu(u)->pid = pid;
    return OS_OK;
}

bool os_user_same(const OsUser *a, const OsUser *b)
{
    if (!cwu(a)->valid || !cwu(b)->valid) return false;
    return EqualSid((PSID)cwu(a)->sid, (PSID)cwu(b)->sid) != 0;
}

OsError os_user_id_string(const OsUser *u, char *buf, size_t cap)
{
    if (cap == 0) return OS_ERR_TOO_LONG;
    buf[0] = 0;
    if (!cwu(u)->valid) return OS_ERR_IO;
    char *s = NULL;
    if (!ConvertSidToStringSidA((PSID)cwu(u)->sid, &s)) return os_win_error(GetLastError());
    size_t n = strlen(s);
    OsError e = OS_OK;
    if (n >= cap) e = OS_ERR_TOO_LONG;
    else memcpy(buf, s, n + 1);
    LocalFree(s);
    return e;
}

void os_user_release(OsUser *u)
{
    WinUser *w = wu(u);
    if (w->process) CloseHandle((HANDLE)w->process);
    w->process = 0;
    w->pid = 0;
}

const void *os_user_sid(const OsUser *u) { return cwu(u)->valid ? cwu(u)->sid : NULL; }
uint32_t os_user_integrity(const OsUser *u) { return cwu(u)->integrity; }
intptr_t os_user_process(const OsUser *u) { return cwu(u)->process; }
uint32_t os_user_pid(const OsUser *u) { return cwu(u)->pid; }
