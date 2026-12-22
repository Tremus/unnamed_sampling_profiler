/* Windows half of test_t4c: this process's parent, for the "own parent is listed" check. */
#include <windows.h>
#include <tlhelp32.h>
#include <stdint.h>

/* The parent's pid when it is alive and the process list should show it (same user, not
 * elevated); 0 otherwise (parent gone, pid reused, or another user's or an elevated shell). */
uint32_t t4c_parent_pid(void);

uint32_t t4c_self_pid(void);
uint32_t t4c_self_pid(void) { return GetCurrentProcessId(); }

uint32_t t4c_parent_pid(void)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    DWORD me = GetCurrentProcessId(), parent = 0;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof pe;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        if (pe.th32ProcessID == me) { parent = pe.th32ParentProcessID; break; }
    CloseHandle(snap);
    if (!parent) return 0;

    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, parent);
    if (!proc) return 0;
    uint32_t result = 0;
    HANDLE token = NULL, my_token = NULL;
    if (OpenProcessToken(proc, TOKEN_QUERY, &token) && OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &my_token)) {
        BYTE a[256], b[256];
        DWORD need;
        TOKEN_ELEVATION el;
        if (GetTokenInformation(token, TokenUser, a, sizeof a, &need)
            && GetTokenInformation(my_token, TokenUser, b, sizeof b, &need)
            && EqualSid(((TOKEN_USER *)a)->User.Sid, ((TOKEN_USER *)b)->User.Sid)
            && GetTokenInformation(token, TokenElevation, &el, sizeof el, &need) && !el.TokenIsElevated) {
            FILETIME created, x, y, z, mine;
            /* a parent that started after us is a reused pid */
            if (GetProcessTimes(proc, &created, &x, &y, &z) && GetProcessTimes(GetCurrentProcess(), &mine, &x, &y, &z)
                && CompareFileTime(&created, &mine) <= 0)
                result = parent;
        }
    }
    if (token) CloseHandle(token);
    if (my_token) CloseHandle(my_token);
    CloseHandle(proc);
    return result;
}
