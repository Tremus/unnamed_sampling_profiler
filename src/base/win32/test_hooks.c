#include "base/win32/test_hooks.h"

#include <stdlib.h>
#include <windows.h>
#include <shellapi.h>

#include "base/win32/os_win.h"

int os_win_test_split_cmdline(const char *cmd, char out[][512], int max_args)
{
    wchar_t *w;
    int argc = 0;
    if (os_win_wide_dup(cmd, 0, &w) != OS_OK) return -1;
    wchar_t **av = CommandLineToArgvW(w, &argc);
    free(w);
    if (!av) return -1;
    if (argc > max_args) argc = max_args;
    for (int i = 0; i < argc; i++)
        if (os_win_to_utf8(av[i], -1, out[i], 512) != OS_OK) out[i][0] = 0;
    LocalFree(av);
    return argc;
}

bool os_win_test_setenv(const char *name, const char *value)
{
    wchar_t *wn, *wv = NULL;
    if (os_win_wide_dup(name, 0, &wn) != OS_OK) return false;
    if (value) {
        if (value[0] == 0) {
            wv = (wchar_t *)calloc(1, sizeof(wchar_t));
        } else if (os_win_wide_dup(value, 0, &wv) != OS_OK) {
            free(wn);
            return false;
        }
    }
    bool ok = SetEnvironmentVariableW(wn, wv) != 0;
    free(wn);
    free(wv);
    return ok;
}

bool os_win_test_kill_pid(uint32_t pid)
{
    HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
    if (!h) return false;
    bool ok = TerminateProcess(h, 1) != 0;
    CloseHandle(h);
    return ok;
}
