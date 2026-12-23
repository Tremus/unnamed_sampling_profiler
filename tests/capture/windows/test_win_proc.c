/* Launch held and released, discard, attach open and belongs on Windows,
 * unelevated: the real win_proc.c with this test process as the launch parent
 * (the GUI's place). Lives in tests/capture/windows/ because it uses windows.h;
 * tests/test_main.c calls test_windows_proc() (_WIN32 builds). The elevated
 * path (the helper as creator) is checked by hand. */
#include <stdio.h>
#include <string.h>

/* Before windows.h: winerror.h defines SEVERITY_ERROR, an events.h name. */
#include "base/os_file.h"
#include "base/os_path.h"
#include "base/os_proc.h"
#include "base/os_user.h"
#include "capture/backend.h"
#include "capture/windows/win_proc.h"

#include <windows.h>

int test_windows_proc(void);

static int failures;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static bool self_elevated(void)
{
    HANDLE t;
    TOKEN_ELEVATION el = { 0 };
    DWORD n = 0;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return false;
    GetTokenInformation(t, TokenElevation, &el, sizeof el, &n);
    CloseHandle(t);
    return el.TokenIsElevated != 0;
}

static uint64_t qpc_now(void)
{
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return (uint64_t)q.QuadPart;
}

static uint64_t qpc_freq(void)
{
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return (uint64_t)f.QuadPart;
}

static void check_pure(void)
{
    /* The token rule. */
    CHECK(win_proc_token_ok(true, false, 0x2000, 0x2000, true));
    CHECK(!win_proc_token_ok(false, false, 0x2000, 0x2000, false));     /* another user */
    CHECK(!win_proc_token_ok(true, false, 0x3000, 0x2000, false));      /* above the GUI */
    CHECK(win_proc_token_ok(true, false, 0x1000, 0x2000, false));       /* below is fine */
    CHECK(!win_proc_token_ok(true, true, 0x3000, 0x3000, true));        /* launch: never elevated */
    CHECK(win_proc_token_ok(true, true, 0x3000, 0x3000, false));        /* belongs: integrity only */

    char line[256];
    WinProcError e = { WIN_STAGE_WOW64, 0 };
    win_proc_error_line(&e, line, sizeof line);
    CHECK(strstr(line, "WoW64") != NULL);
    e.stage = WIN_STAGE_CREATE;
    e.code = 2;
    win_proc_error_line(&e, line, sizeof line);
    CHECK(strcmp(line, "CreateProcessW: error 2") == 0);
    win_proc_error_line(NULL, line, sizeof line);
    CHECK(line[0] == 0);
}

static void check_belongs(const OsUser *me)
{
    CHECK(backend_native_belongs(GetCurrentProcessId(), me));
    CHECK(!backend_native_belongs(4, me));  /* System */
    CHECK(!backend_native_belongs(0, me));  /* Idle */
    CHECK(!backend_native_belongs(0xFFFFFFF0u, me));

    WinTarget t;
    WinProcError e;
    CHECK(win_proc_open(GetCurrentProcessId(), me, &t, &e) == BACKEND_OK);
    char path[1024], own[1024];
    CHECK(win_proc_exe_path(t.process, path, sizeof path));
    CHECK(os_proc_self_path(own, sizeof own) == OS_OK);
    CHECK(os_path_equal(path, own));
    CHECK(!win_proc_exited(t.process, NULL));
    win_proc_target_close(&t);
    CHECK(t.process == 0);
    BackendStatus s = win_proc_open(4, me, &t, &e);
    CHECK(s == BACKEND_ERR_PERMISSION);
    CHECK(t.process == 0);
    CHECK(win_proc_open(0xFFFFFFF0u, me, &t, &e) == BACKEND_ERR_NO_PROCESS);
    CHECK(win_proc_open(0, me, &t, &e) == BACKEND_ERR_INVALID);
    CHECK(win_proc_open(GetCurrentProcessId(), NULL, &t, &e) == BACKEND_ERR_PERMISSION); /* no connection user */
    CHECK(t.process == 0);
}

/* Wait for the helper-side handle from win_proc_dup_process. os_proc_wait
 * closes it once the process exited; on a timeout it is ended and released
 * here, so no handle is left either way. */
static void wait_owned(OsProc *owned, int *code)
{
    OsProcState st = os_proc_wait(owned, 10000, code);
    CHECK(st == OS_PROC_EXITED);
    if (st == OS_PROC_RUNNING) {
        os_proc_terminate(owned);
        if (os_proc_wait(owned, 5000, NULL) == OS_PROC_RUNNING) os_proc_release(owned);
    }
}

/* cmd.exe exits with %W3E_MARK% only when run in the directory holding
 * w3e_cwd.mark, without the creator's W3E_CREATOR and with the user's own
 * SystemRoot: envp merged over the user's block, not the creator's, and cwd
 * honoured (variant B). */
static void check_launch(const OsUser *gui, const char *cmd, const char *dir, bool elevated)
{
    const char *argv[] = { "cmd.exe", "/d", "/c",
                           "if exist w3e_cwd.mark if not defined W3E_CREATOR if defined SystemRoot exit %W3E_MARK%",
                           NULL };
    const char *envp[] = { "W3E_MARK=3", "w3e_mark=7", NULL }; /* same name, any case: the last wins */
    LaunchSpec spec = { cmd, argv, envp, dir, gui };
    WinHeld h;
    WinProcError e;
    uint64_t q0 = qpc_now();
    BackendStatus s = win_proc_launch_held(&spec, &h, &e);
    if (elevated) {
        /* The parent is this elevated process: the child would be elevated. */
        CHECK(s == BACKEND_ERR_PERMISSION);
        CHECK(e.stage == WIN_STAGE_TOKEN && e.code == 0);
        CHECK(h.process == 0);
        return;
    }
    CHECK(s == BACKEND_OK);
    if (s != BACKEND_OK) {
        char line[256];
        win_proc_error_line(&e, line, sizeof line);
        fprintf(stderr, "win_proc_launch_held: %s\n", line);
        return;
    }
    CHECK(h.pid != 0 && h.process && h.thread && h.job && !h.released);

    /* Held: not running after 300 ms, in the job. */
    CHECK(WaitForSingleObject((HANDLE)h.process, 300) == WAIT_TIMEOUT);
    BOOL in_job = FALSE;
    CHECK(IsProcessInJob((HANDLE)h.process, (HANDLE)h.job, &in_job) && in_job);

    /* The followed-child check on it (its parent is this process). */
    WinBelongsCtx bc;
    win_proc_belongs_init(&bc, gui, qpc_freq());
    CHECK(win_proc_belongs_at(&bc, h.pid, GetCurrentProcessId(), q0) == 1);
    CHECK(win_proc_belongs_at(&bc, h.pid, 0, q0) == 0);                                   /* no parent: never matches */
    CHECK(win_proc_belongs_at(&bc, h.pid, GetCurrentProcessId(), q0 - qpc_freq()) == 0);   /* 1 s off: reused */
    CHECK(win_proc_belongs_at(&bc, h.pid, GetCurrentProcessId(), q0 + qpc_freq()) == 0);
    CHECK(win_proc_belongs_at(&bc, h.pid, 4, q0) == 0);                                   /* another parent */
    CHECK(win_proc_belongs_at(&bc, 0xFFFFFFF0u, 1, q0) == -1);
    CHECK(bc.checked == 6 && bc.passed == 1 && bc.time_mismatch == 2 && bc.parent_mismatch == 2 && bc.gone == 1);
    printf("win_proc: creation time vs QPC before CreateProcess: %.3f ms\n", (double)bc.max_diff_ns / 1e6);

    OsProc owned;
    CHECK(win_proc_dup_process(h.process, h.pid, &owned));
    CHECK(win_proc_release(&h, &e) == BACKEND_OK);
    CHECK(h.released && h.thread == 0 && h.job == 0 && !h.job_kept);
    int code = -1;
    wait_owned(&owned, &code); /* closes the duplicate */
    CHECK(code == 7);
    uint32_t c2 = 0;
    CHECK(win_proc_exited(h.process, &c2) && c2 == 7);
    CHECK(win_proc_release(&h, &e) == BACKEND_ERR_STATE);
    win_proc_close(&h);
    CHECK(h.process == 0);

    /* Discard: the held child is gone and never ran. */
    CHECK(win_proc_launch_held(&spec, &h, &e) == BACKEND_OK);
    CHECK(win_proc_dup_process(h.process, h.pid, &owned));
    win_proc_discard(&h);
    CHECK(h.process == 0);
    code = -1;
    wait_owned(&owned, &code); /* closes the duplicate */
    CHECK(code == 125);
}

static void check_refusals(const OsUser *gui, const OsUser *no_handle, const char *cmd, const char *dir)
{
    const char *argv[] = { "cmd.exe", "/d", "/c", "exit 0", NULL };
    WinHeld h;
    WinProcError e;

    LaunchSpec spec = { cmd, argv, NULL, dir, no_handle };
    CHECK(win_proc_launch_held(&spec, &h, &e) == BACKEND_ERR_PERMISSION && e.stage == WIN_STAGE_PARENT);

    spec.user = gui;
    const char *bad_env[] = { "NOEQUALS", NULL };
    spec.envp = bad_env;
    CHECK(win_proc_launch_held(&spec, &h, &e) == BACKEND_ERR_INVALID && e.stage == WIN_STAGE_ARGS);
    const char *bad_env2[] = { "=x", NULL };
    spec.envp = bad_env2;
    CHECK(win_proc_launch_held(&spec, &h, &e) == BACKEND_ERR_INVALID);
    const char *bad_utf8[] = { "A=\xff\xfe", NULL };
    spec.envp = bad_utf8;
    CHECK(win_proc_launch_held(&spec, &h, &e) == BACKEND_ERR_INVALID);
    spec.envp = NULL;

    spec.path = "cmd.exe"; /* not absolute */
    CHECK(win_proc_launch_held(&spec, &h, &e) == BACKEND_ERR_INVALID);
    spec.path = cmd;
    spec.cwd = "relative\\dir";
    CHECK(win_proc_launch_held(&spec, &h, &e) == BACKEND_ERR_INVALID);
    spec.cwd = dir;

    char missing[600];
    snprintf(missing, sizeof missing, "%s\\no_such_program_w3e.exe", dir);
    spec.path = missing;
    CHECK(win_proc_launch_held(&spec, &h, &e) == BACKEND_ERR_LAUNCH);
    CHECK(e.stage == WIN_STAGE_CREATE && e.code == ERROR_FILE_NOT_FOUND);
    CHECK(h.process == 0);
    spec.path = cmd;

    /* No cwd: the user's profile directory. */
    spec.cwd = NULL;
    if (win_proc_launch_held(&spec, &h, &e) == BACKEND_OK) {
        CHECK(win_proc_release(&h, &e) == BACKEND_OK);
        CHECK(WaitForSingleObject((HANDLE)h.process, 10000) == WAIT_OBJECT_0);
        win_proc_close(&h);
    } else {
        CHECK(self_elevated());
    }
    spec.cwd = dir;

    /* WoW64: refused before it runs, at launch and at attach. */
    char wow[MAX_PATH];
    UINT n = GetSystemWow64DirectoryA(wow, sizeof wow);
    if (n == 0 || n >= sizeof wow - 16) return;
    strcat(wow, "\\cmd.exe");
    spec.path = wow;
    BackendStatus s = win_proc_launch_held(&spec, &h, &e);
    CHECK(s == BACKEND_ERR_UNSUPPORTED || (self_elevated() && s == BACKEND_ERR_PERMISSION));
    CHECK(h.process == 0);
    if (s == BACKEND_ERR_UNSUPPORTED) CHECK(e.stage == WIN_STAGE_WOW64);

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    char line[] = "cmd.exe /d /c exit 0";
    if (CreateProcessA(wow, line, NULL, NULL, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        WinTarget t;
        CHECK(win_proc_open(pi.dwProcessId, gui, &t, &e) == BACKEND_ERR_UNSUPPORTED);
        CHECK(t.process == 0);
        TerminateProcess(pi.hProcess, 0);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

int test_windows_proc(void)
{
    failures = 0;
    check_pure();

    OsUser me, gui;
    CHECK(os_user_current(&me) == OS_OK);
    /* The GUI's place: this process, opened as the transport opens a client. */
    CHECK(os_user_from_client_pid(&gui, GetCurrentProcessId()) == OS_OK);
    check_belongs(&me);

    char sys[MAX_PATH], cmd[MAX_PATH + 16], dir[512], mark[600];
    UINT n = GetSystemDirectoryA(sys, sizeof sys);
    CHECK(n > 0 && n < sizeof sys);
    snprintf(cmd, sizeof cmd, "%s\\cmd.exe", sys);
    CHECK(os_temp_dir("w3e_", dir, sizeof dir) == OS_OK);
    snprintf(mark, sizeof mark, "%s\\w3e_cwd.mark", dir);
    CHECK(os_file_write_atomic(mark, "x", 1) == OS_OK);
    SetEnvironmentVariableA("W3E_CREATOR", "1");

    bool elevated = self_elevated();
    check_launch(&gui, cmd, dir, elevated);
    check_refusals(&gui, &me, cmd, dir);

    /* The attach seed's TimeDateStamp, read from a process's memory:
     * this one's exe and ntdll as their headers here say; nothing at 0 */
    const uint8_t *exe = (const uint8_t *)GetModuleHandleW(NULL), *nt = (const uint8_t *)GetModuleHandleW(L"ntdll.dll");
    const IMAGE_NT_HEADERS *eh = (const IMAGE_NT_HEADERS *)(exe + ((const IMAGE_DOS_HEADER *)exe)->e_lfanew);
    const IMAGE_NT_HEADERS *nh = (const IMAGE_NT_HEADERS *)(nt + ((const IMAGE_DOS_HEADER *)nt)->e_lfanew);
    uint32_t self = GetCurrentProcessId();
    CHECK(eh->FileHeader.TimeDateStamp != 0 &&
          win_proc_image_tds(self, (uint64_t)(uintptr_t)exe) == eh->FileHeader.TimeDateStamp);
    CHECK(win_proc_image_tds(self, (uint64_t)(uintptr_t)nt) == nh->FileHeader.TimeDateStamp);
    CHECK(win_proc_image_tds(self, 0) == 0 && win_proc_image_tds(0xfffffff0u, (uint64_t)(uintptr_t)exe) == 0);

    SetEnvironmentVariableA("W3E_CREATOR", NULL);
    os_remove_file(mark);
    os_remove_dir(dir);
    os_user_release(&gui);
    os_user_release(&me);
    return failures;
}
