#include "base/os_proc.h"

#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "base/win32/os_win.h"

#include <bcrypt.h>
#include <objbase.h>
#include <shellapi.h>

#pragma comment(lib, "bcrypt")
#pragma comment(lib, "shell32")
#pragma comment(lib, "ole32")

#define CMDLINE_MAX 32768   /* wide chars, with the NUL: CreateProcessW's limit is 32767 */

static bool no_handle(const OsProc *p) { return p->h == 0 || p->h == -1; }

/* ---- command line -------------------------------------------------------- */

typedef struct {
    char  *buf;
    size_t cap, n;
    bool   ok;
} Out;

static void put(Out *o, char c)
{
    if (o->n + 1 < o->cap) o->buf[o->n] = c;
    else o->ok = false;
    o->n++;
}

static void put_n(Out *o, char c, size_t count)
{
    while (count--) put(o, c);
}

bool os_argv_to_cmdline(const char *const *argv, char *buf, size_t cap)
{
    Out o = { buf, cap, 0, true };
    if (cap == 0) return false;
    for (size_t i = 0; argv[i]; i++) {
        const char *a = argv[i];
        bool quote = a[0] == 0;
        for (const char *p = a; *p; p++)
            if (*p == ' ' || *p == '\t' || *p == '"') quote = true;
        if (i > 0) put(&o, ' ');
        if (i == 0) {
            /* The first token is split by other rules: no escapes, it ends at the next quote
             * (or the first blank when unquoted). A quote inside it cannot be written. */
            for (const char *p = a; *p; p++)
                if (*p == '"') {
                    buf[0] = 0;
                    return false;
                }
            if (quote) put(&o, '"');
            for (const char *p = a; *p; p++) put(&o, *p);
            if (quote) put(&o, '"');
            continue;
        }
        if (!quote) {
            for (const char *p = a; *p; p++) put(&o, *p);
            continue;
        }
        put(&o, '"');
        for (const char *p = a;; p++) {
            size_t bs = 0;
            while (*p == '\\') {
                bs++;
                p++;
            }
            if (*p == 0) {
                put_n(&o, '\\', bs * 2);   /* before the closing quote */
                break;
            }
            if (*p == '"') {
                put_n(&o, '\\', bs * 2 + 1);
                put(&o, '"');
            } else {
                put_n(&o, '\\', bs);
                put(&o, *p);
            }
        }
        put(&o, '"');
    }
    if (!o.ok) {
        buf[0] = 0;
        return false;
    }
    buf[o.n] = 0;
    return true;
}

/* ---- processes ----------------------------------------------------------- */

OsError os_proc_spawn(OsProc *p, const char *path, const char *const *argv)
{
    p->h = 0;
    p->pid = 0;
    wchar_t *app = NULL, *cmd = NULL;
    char *cmd8 = (char *)malloc(CMDLINE_MAX);
    OsError err = OS_OK;
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = NULL;
    if (!cmd8) return OS_ERR_NO_MEMORY;
    if (!path || !argv || !argv[0]) {
        err = OS_ERR_BAD_PATH;
        goto done;
    }
    if (strchr(argv[0], '"')) {   /* the first token cannot hold a quote */
        err = OS_ERR_BAD_PATH;
        goto done;
    }
    err = os_win_wide_dup(path, 0, &app);
    if (err != OS_OK) goto done;
    for (wchar_t *c = app; *c; c++)
        if (*c == L'/') *c = L'\\';
    if (!os_argv_to_cmdline(argv, cmd8, CMDLINE_MAX)) {
        err = OS_ERR_TOO_LONG;
        goto done;
    }
    err = os_win_wide_dup(cmd8, 0, &cmd);
    if (err != OS_OK) goto done;
    if (wcslen(cmd) > 32766) {
        err = OS_ERR_TOO_LONG;
        goto done;
    }

    /* Inherit the standard handles and nothing else. Each goes to the child as a
     * private inheritable duplicate named in the handle list; the originals'
     * flags are never changed, so concurrent spawns do not disturb each other. */
    STARTUPINFOEXW si;
    memset(&si, 0, sizeof si);
    si.StartupInfo.cb = sizeof si;
    HANDLE std[3] = { GetStdHandle(STD_INPUT_HANDLE), GetStdHandle(STD_OUTPUT_HANDLE),
                      GetStdHandle(STD_ERROR_HANDLE) };
    HANDLE dup[3] = { NULL, NULL, NULL };   /* what the child gets for stdin, stdout, stderr */
    HANDLE list[3];
    int nlist = 0;
    for (int i = 0; i < 3; i++) {
        if (std[i] == NULL || std[i] == INVALID_HANDLE_VALUE || GetFileType(std[i]) == FILE_TYPE_UNKNOWN)
            continue;
        for (int j = 0; j < i; j++)
            if (std[j] == std[i] && dup[j]) {
                dup[i] = dup[j];   /* the same handle twice: one duplicate */
                break;
            }
        if (dup[i]) continue;
        if (!DuplicateHandle(GetCurrentProcess(), std[i], GetCurrentProcess(), &dup[i], 0, TRUE,
                             DUPLICATE_SAME_ACCESS)) {
            dup[i] = NULL;
            continue;   /* the child gets no such handle */
        }
        list[nlist++] = dup[i];
    }
    if (nlist > 0) {
        SIZE_T sz = 0;
        InitializeProcThreadAttributeList(NULL, 1, 0, &sz);
        attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(sz);
        if (!attrs) {
            err = OS_ERR_NO_MEMORY;
        } else if (!InitializeProcThreadAttributeList(attrs, 1, 0, &sz)) {
            err = os_win_error(GetLastError());
            free(attrs);
            attrs = NULL;
        } else if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list,
                                              (SIZE_T)nlist * sizeof(HANDLE), NULL, NULL)) {
            err = os_win_error(GetLastError());
        }
        si.lpAttributeList = attrs;
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = dup[0];
        si.StartupInfo.hStdOutput = dup[1];
        si.StartupInfo.hStdError = dup[2];
    }
    if (err == OS_OK) {
        PROCESS_INFORMATION pi;
        memset(&pi, 0, sizeof pi);
        BOOL ok = CreateProcessW(app, cmd, NULL, NULL, nlist > 0, EXTENDED_STARTUPINFO_PRESENT,
                                 NULL, NULL, &si.StartupInfo, &pi);
        if (ok) {
            CloseHandle(pi.hThread);
            p->h = (intptr_t)pi.hProcess;
            p->pid = pi.dwProcessId;
        } else {
            err = os_win_error(GetLastError());
        }
    }
    for (int i = 0; i < nlist; i++) CloseHandle(list[i]);

done:
    if (attrs) {
        DeleteProcThreadAttributeList(attrs);
        free(attrs);
    }
    free(app);
    free(cmd);
    free(cmd8);
    return err;
}

OsProcState os_proc_wait(OsProc *p, uint32_t timeout_ms, int *exit_code)
{
    if (no_handle(p)) return OS_PROC_GONE;
    DWORD r = WaitForSingleObject((HANDLE)p->h, timeout_ms);
    if (r == WAIT_TIMEOUT) return OS_PROC_RUNNING;
    if (r != WAIT_OBJECT_0) return OS_PROC_GONE;
    DWORD code = 0;
    GetExitCodeProcess((HANDLE)p->h, &code);
    CloseHandle((HANDLE)p->h);
    p->h = 0;
    if (exit_code) *exit_code = (int)code;
    return OS_PROC_EXITED;
}

bool os_proc_terminate(OsProc *p)
{
    if (no_handle(p)) return false;
    return TerminateProcess((HANDLE)p->h, 1) != 0;
}

void os_proc_release(OsProc *p)
{
    if (no_handle(p)) return;
    CloseHandle((HANDLE)p->h);
    p->h = 0;
}

OsError os_proc_start_elevated(const char *path, const char *params)
{
    wchar_t *w, *wp = NULL;
    OsError err = os_win_wide_dup(path, 0, &w);
    if (err != OS_OK) return err;
    if (params && params[0] && (err = os_win_wide_dup(params, 0, &wp)) != OS_OK) {
        free(w);
        return err;
    }
    for (wchar_t *c = w; *c; c++)
        if (*c == L'/') *c = L'\\';
    bool drive = ((w[0] >= L'A' && w[0] <= L'Z') || (w[0] >= L'a' && w[0] <= L'z')) && w[1] == L':' && w[2] == L'\\';
    bool unc = w[0] == L'\\' && w[1] == L'\\' && w[2] != 0;
    if (!drive && !unc) {   /* "C:x", "\x" and "x" are relative to something */
        free(w);
        free(wp);
        return OS_ERR_BAD_PATH;
    }
    wchar_t *dir = _wcsdup(w);
    if (!dir) {
        free(w);
        free(wp);
        return OS_ERR_NO_MEMORY;
    }
    wchar_t *slash = wcsrchr(dir, L'\\');
    if (slash) *slash = 0;
    else dir[0] = 0;
    SHELLEXECUTEINFOW sei;
    memset(&sei, 0, sizeof sei);
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"runas";
    sei.lpFile = w;
    sei.lpDirectory = dir[0] ? dir : NULL;
    sei.lpParameters = wp;
    sei.nShow = SW_HIDE; /* the helper's console is never shown */
    /* Microsoft: initialise COM first, apartment-threaded; a failure such as RPC_E_CHANGED_MODE
     * means the thread already has COM in another mode, usable and not ours to release. */
    HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (ShellExecuteExW(&sei)) err = OS_OK;
    else {
        DWORD e = GetLastError();
        err = e == ERROR_CANCELLED ? OS_ERR_DENIED : os_win_error(e);
    }
    if (SUCCEEDED(co)) CoUninitialize();
    free(dir);
    free(w);
    free(wp);
    return err;
}

OsError os_proc_self_path(char *buf, size_t cap)
{
    DWORD n = 512;
    wchar_t *w = NULL;
    if (cap > 0) buf[0] = 0;
    for (;;) {
        wchar_t *nw = (wchar_t *)realloc(w, (size_t)n * sizeof(wchar_t));
        if (!nw) {
            free(w);
            return OS_ERR_NO_MEMORY;
        }
        w = nw;
        DWORD got = GetModuleFileNameW(NULL, w, n);
        if (got == 0) {
            OsError e = os_win_error(GetLastError());
            free(w);
            return e;
        }
        if (got < n) break;
        if (n >= 65536) {
            free(w);
            return OS_ERR_TOO_LONG;
        }
        n *= 2;
    }
    OsError err = os_win_to_utf8(w, -1, buf, cap);
    free(w);
    return err;
}

OsError os_proc_image_path(uint32_t pid, char *buf, size_t cap)
{
    if (cap > 0) buf[0] = 0;
    if (cap == 0) return OS_ERR_TOO_LONG;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!h) {
        DWORD e = GetLastError();
        return e == ERROR_INVALID_PARAMETER ? OS_ERR_NOT_FOUND : os_win_error(e);   /* no such pid */
    }
    DWORD n = 32768;
    wchar_t *w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (!w) {
        CloseHandle(h);
        return OS_ERR_NO_MEMORY;
    }
    OsError err = OS_OK;
    if (!QueryFullProcessImageNameW(h, 0, w, &n)) err = os_win_error(GetLastError());
    else err = os_win_to_utf8(w, (int)n, buf, cap);
    free(w);
    CloseHandle(h);
    if (err != OS_OK) buf[0] = 0;
    return err;
}

OsError os_random_bytes(void *buf, size_t n)
{
    unsigned char *p = (unsigned char *)buf;
    size_t total = n;
    while (n > 0) {
        ULONG chunk = n > 0x10000u ? 0x10000u : (ULONG)n;
        if (BCryptGenRandom(NULL, p, chunk, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
            memset(buf, 0, total);
            return OS_ERR_IO;
        }
        p += chunk;
        n -= chunk;
    }
    return OS_OK;
}

OsError os_getenv(const char *name, char *buf, size_t cap)
{
    wchar_t *wn;
    if (cap > 0) buf[0] = 0;
    OsError err = os_win_wide_dup(name, 0, &wn);
    if (err != OS_OK) return err;
    DWORD need = GetEnvironmentVariableW(wn, NULL, 0);   /* with the NUL; 0 when missing */
    if (need <= 1) {
        free(wn);
        return OS_ERR_NOT_FOUND;   /* missing or empty */
    }
    wchar_t *v = (wchar_t *)malloc((size_t)need * sizeof(wchar_t));
    if (!v) {
        free(wn);
        return OS_ERR_NO_MEMORY;
    }
    DWORD got = GetEnvironmentVariableW(wn, v, need);
    free(wn);
    if (got == 0 || got >= need) {
        free(v);
        return got == 0 ? OS_ERR_NOT_FOUND : OS_ERR_IO;   /* removed or changed meanwhile */
    }
    err = os_win_to_utf8(v, -1, buf, cap);
    free(v);
    return err;
}

OsError os_cwd(char *buf, size_t cap)
{
    if (cap > 0) buf[0] = 0;
    DWORD need = GetCurrentDirectoryW(0, NULL);
    if (need == 0) return os_win_error(GetLastError());
    wchar_t *w = (wchar_t *)malloc((size_t)need * sizeof(wchar_t));
    if (!w) return OS_ERR_NO_MEMORY;
    DWORD got = GetCurrentDirectoryW(need, w);
    OsError err = OS_OK;
    if (got == 0 || got >= need) err = OS_ERR_IO;
    else err = os_win_to_utf8(w, -1, buf, cap);
    free(w);
    return err;
}

OsError os_chdir(const char *path)
{
    wchar_t *w;
    OsError err = os_win_wide_dup(path, 0, &w);
    if (err != OS_OK) return err;
    err = SetCurrentDirectoryW(w) ? OS_OK : os_win_error(GetLastError());
    free(w);
    return err;
}
