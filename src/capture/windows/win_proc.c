/* The process side of the Windows backend: see win_proc.h. The launch
 * follows tools/spike/launch_probe.c, measured elevated: with the parent
 * attribute, CREATE_SUSPENDED and a parent-token environment block the child
 * is Medium and unelevated and sees the user's environment; a KILL_ON_JOB_CLOSE
 * job cleared after ResumeThread lets the target outlive the helper. */
#include "capture/windows/win_proc.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <windows.h> /* after win_proc.h: winerror.h defines SEVERITY_ERROR, an events.h name */

#include <userenv.h>

#include "base/os_path.h"
#include "capture/windows/etw_types.h"

typedef char win_proc_handle_fits[sizeof(HANDLE) <= sizeof(intptr_t) ? 1 : -1];

static HANDLE H(intptr_t h) { return (HANDLE)h; }
static intptr_t I(HANDLE h) { return (intptr_t)h; }

static void set_err(WinProcError *e, WinProcStage stage, DWORD code)
{
    if (!e) return;
    e->stage = (uint32_t)stage;
    e->code = (uint32_t)code;
}

/* ------------------------------------------------------------ strings */

/* UTF-8 to a malloc'd UTF-16 string; NULL when s is empty, not valid UTF-8 or
 * out of memory. */
static wchar_t *wdup(const char *s)
{
    if (!s || !s[0]) return NULL;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    if (n <= 0) return NULL;
    wchar_t *w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (!w) return NULL;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n) != n) {
        free(w);
        return NULL;
    }
    return w;
}

static void error_text(const WinProcError *e, char *buf, size_t cap)
{
    static const char *const call[] = {
        "", "launch request", "the GUI's process token", "CreateEnvironmentBlock",
        "GetUserProfileDirectoryW", "the job object", "CreateProcessW",
        "impersonating the user (SetThreadToken, RevertToSelf)", "the target's token", "IsWow64Process2",
        "ResumeThread", "OpenProcess",
    };
    const char *name = e->stage < sizeof call / sizeof call[0] ? call[e->stage] : "?";
    if (e->stage == WIN_STAGE_NONE) {
        snprintf(buf, cap, "%s", "");
    } else if (e->stage == WIN_STAGE_ARGS) {
        snprintf(buf, cap, "bad launch request (path and cwd must be absolute, text UTF-8, "
                           "environment entries NAME=value)");
    } else if (e->stage == WIN_STAGE_PARENT && e->code == 0) {
        snprintf(buf, cap, "the GUI's process is not available or not the connected user's");
    } else if (e->stage == WIN_STAGE_TOKEN && e->code == 0) {
        snprintf(buf, cap, "the target would not run as the user, unelevated: refused before it ran");
    } else if (e->stage == WIN_STAGE_WOW64 && e->code == 0) {
        snprintf(buf, cap, "the target is a 32-bit (WoW64) program; only x64 programs can be profiled");
    } else if (e->stage == WIN_STAGE_CREATE && e->code == ERROR_ELEVATION_REQUIRED) {
        snprintf(buf, cap, "CreateProcessW: the program asks to run elevated (error 740); "
                           "it cannot be launched as the user");
    } else {
        snprintf(buf, cap, "%s: error %lu", name, (unsigned long)e->code);
    }
}

void win_proc_error_line(const WinProcError *e, char *buf, size_t cap)
{
    if (!buf || cap == 0) return;
    buf[0] = 0;
    if (e) error_text(e, buf, cap);
}

/* ------------------------------------------------------------ tokens */

bool win_proc_token_ok(bool same_sid, bool elevated, uint32_t integrity, uint32_t bound, bool need_unelevated)
{
    if (!same_sid) return false;
    if (integrity > bound) return false;
    if (need_unelevated && elevated) return false;
    return true;
}

/* The token's user SID compared with sid, its elevation and integrity RID. */
static bool token_facts(HANDLE tok, const void *sid, bool *same, bool *elevated, uint32_t *integrity)
{
    union { TOKEN_USER t; unsigned char b[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]; } user;
    union { TOKEN_MANDATORY_LABEL t; unsigned char b[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE]; } label;
    TOKEN_ELEVATION el;
    DWORD n = 0;
    if (!sid) return false;
    if (!GetTokenInformation(tok, TokenUser, &user, sizeof user, &n)) return false;
    if (!GetTokenInformation(tok, TokenIntegrityLevel, &label, sizeof label, &n)) return false;
    if (!GetTokenInformation(tok, TokenElevation, &el, sizeof el, &n)) return false;
    PSID ls = label.t.Label.Sid;
    UCHAR subs = *GetSidSubAuthorityCount(ls);
    if (subs == 0) return false;
    *same = EqualSid(user.t.User.Sid, (PSID)(uintptr_t)sid) != 0;
    *elevated = el.TokenIsElevated != 0;
    *integrity = (uint32_t)*GetSidSubAuthority(ls, subs - 1u);
    return true;
}

/* The belongs rule on an open process. Fails closed. */
static bool process_ok(HANDLE p, const OsUser *user, bool need_unelevated, DWORD *code)
{
    HANDLE tok = NULL;
    bool same = false, elevated = true, ok = false;
    uint32_t il = UINT32_MAX;
    if (code) *code = 0;
    if (!OpenProcessToken(p, TOKEN_QUERY, &tok)) {
        if (code) *code = GetLastError();
        return false;
    }
    if (token_facts(tok, os_user_sid(user), &same, &elevated, &il))
        ok = win_proc_token_ok(same, elevated, il, os_user_integrity(user), need_unelevated);
    else if (code)
        *code = GetLastError();
    CloseHandle(tok);
    return ok;
}

/* 1 WoW64, 0 not, -1 cannot tell. */
static int is_wow64(HANDLE p)
{
    USHORT pm = 0, nm = 0;
    if (!IsWow64Process2(p, &pm, &nm)) return -1;
    return pm != IMAGE_FILE_MACHINE_UNKNOWN;
}

bool backend_native_belongs(uint32_t pid, const OsUser *user)
{
    if (pid == 0 || !user || !os_user_sid(user)) return false;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!p) return false;
    bool ok = process_ok(p, user, false, NULL);
    CloseHandle(p);
    return ok;
}

/* ------------------------------------------------------------ environment */

/* Length of the name of a "NAME=value" entry: up to the first '=' after the
 * first character ("=C:=C:\x" is the hidden per-drive entry, name "=C:"). 0
 * when there is no such '='. */
static size_t env_name_len(const wchar_t *e)
{
    if (!e[0]) return 0;
    const wchar_t *eq = wcschr(e + 1, L'=');
    return eq ? (size_t)(eq - e) : 0;
}

static bool env_same_name(const wchar_t *a, size_t an, const wchar_t *b, size_t bn)
{
    return an == bn && an <= INT_MAX && CompareStringOrdinal(a, (int)an, b, (int)bn, TRUE) == CSTR_EQUAL;
}

/* base (a block from CreateEnvironmentBlock) with envp merged over it, as a
 * malloc'd block. NULL with *bad set when an entry is not "NAME=value" UTF-8,
 * NULL with *bad clear when out of memory. */
static wchar_t *env_merge(const wchar_t *base, const char *const *envp, bool *bad)
{
    *bad = false;
    size_t n = 0;
    if (envp)
        while (envp[n]) n++;
    wchar_t **add = n ? (wchar_t **)calloc(n, sizeof *add) : NULL;
    size_t *addn = n ? (size_t *)calloc(n, sizeof *addn) : NULL;
    wchar_t *out = NULL;
    if (n && (!add || !addn)) goto done;
    for (size_t i = 0; i < n; i++) {
        add[i] = wdup(envp[i]);
        if (!add[i] || (addn[i] = env_name_len(add[i])) == 0) {
            *bad = true;
            goto done;
        }
    }
    /* Size: every base entry kept, every last-of-its-name envp entry, the end NUL. */
    size_t total = 1;
    for (const wchar_t *e = base; e && *e; e += wcslen(e) + 1) total += wcslen(e) + 1;
    for (size_t i = 0; i < n; i++) total += wcslen(add[i]) + 1;
    if (total > ((size_t)32 << 20)) {
        *bad = true;
        goto done;
    }
    out = (wchar_t *)malloc((total + 1) * sizeof(wchar_t));
    if (!out) goto done;
    wchar_t *w = out;
    for (const wchar_t *e = base; e && *e; e += wcslen(e) + 1) {
        size_t len = wcslen(e), en = env_name_len(e);
        bool replaced = false;
        for (size_t i = 0; i < n && en && !replaced; i++) replaced = env_same_name(e, en, add[i], addn[i]);
        if (replaced) continue;
        memcpy(w, e, (len + 1) * sizeof(wchar_t));
        w += len + 1;
    }
    for (size_t i = 0; i < n; i++) {
        bool later = false; /* a later entry of the same name wins */
        for (size_t j = i + 1; j < n && !later; j++) later = env_same_name(add[i], addn[i], add[j], addn[j]);
        if (later) continue;
        size_t len = wcslen(add[i]);
        memcpy(w, add[i], (len + 1) * sizeof(wchar_t));
        w += len + 1;
    }
    w[0] = 0;
    w[1] = 0; /* the end; an empty block is two NULs */
done:
    for (size_t i = 0; add && i < n; i++) free(add[i]);
    free(add);
    free(addn);
    return out;
}

/* ------------------------------------------------------------ launch */

static void kill_wait(HANDLE p)
{
    TerminateProcess(p, 125);
    WaitForSingleObject(p, WIN_PROC_KILL_WAIT_MS);
}

static void close_held(WinHeld *h)
{
    if (h->thread) CloseHandle(H(h->thread));
    if (h->job) CloseHandle(H(h->job));
    if (h->process) CloseHandle(H(h->process));
    memset(h, 0, sizeof *h);
}

static BackendStatus create_status(DWORD e)
{
    switch (e) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_ACCESS_DENIED:
    case ERROR_BAD_EXE_FORMAT:
    case ERROR_EXE_MACHINE_TYPE_MISMATCH:
    case ERROR_DIRECTORY:
    case ERROR_INVALID_NAME:
    case ERROR_ELEVATION_REQUIRED:
        return BACKEND_ERR_LAUNCH;
    default:
        return BACKEND_ERR_SYSTEM;
    }
}

BackendStatus win_proc_launch_held(const LaunchSpec *spec, WinHeld *h, WinProcError *err)
{
    BackendStatus st = BACKEND_ERR_SYSTEM;
    HANDLE parent = NULL, ptok = NULL, itok = NULL, job = NULL;
    void *ublock = NULL;
    wchar_t *wpath = NULL, *wcwd = NULL, *wcmd = NULL, *env = NULL;
    char *cmd = NULL;
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = NULL;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof pi);
    memset(h, 0, sizeof *h);
    set_err(err, WIN_STAGE_NONE, 0);

    /* The request: untrusted, from the GUI. */
    if (!spec || !spec->path || !spec->argv || !spec->argv[0] || !spec->user || !os_path_is_absolute(spec->path) ||
        (spec->cwd && spec->cwd[0] && !os_path_is_absolute(spec->cwd))) {
        set_err(err, WIN_STAGE_ARGS, 0);
        return BACKEND_ERR_INVALID;
    }
    enum { CMD_CAP = 3 * 32768 };
    cmd = (char *)malloc(CMD_CAP);
    if (!cmd) goto fail;
    wpath = wdup(spec->path);
    if (spec->cwd && spec->cwd[0]) wcwd = wdup(spec->cwd);
    if (!wpath || (spec->cwd && spec->cwd[0] && !wcwd) || !os_argv_to_cmdline(spec->argv, cmd, CMD_CAP) ||
        !(wcmd = wdup(cmd)) || wcslen(wcmd) >= 32767) {
        set_err(err, WIN_STAGE_ARGS, 0);
        st = BACKEND_ERR_INVALID;
        goto fail;
    }

    /* 1. The GUI's process and token, still the connection's user. */
    parent = H(os_user_process(spec->user));
    if (!parent || !os_user_sid(spec->user)) {
        set_err(err, WIN_STAGE_PARENT, 0);
        st = BACKEND_ERR_PERMISSION;
        goto fail;
    }
    if (!OpenProcessToken(parent, TOKEN_QUERY | TOKEN_DUPLICATE, &ptok)) {
        set_err(err, WIN_STAGE_PARENT, GetLastError());
        st = BACKEND_ERR_PERMISSION;
        goto fail;
    }
    {
        bool same = false, elevated = false;
        uint32_t il = 0;
        if (!token_facts(ptok, os_user_sid(spec->user), &same, &elevated, &il) || !same) {
            set_err(err, WIN_STAGE_PARENT, 0);
            st = BACKEND_ERR_PERMISSION;
            goto fail;
        }
    }

    /* 2. Variant B: the user's own environment block, envp over it; cwd. */
    if (!DuplicateTokenEx(ptok, TOKEN_QUERY | TOKEN_IMPERSONATE | TOKEN_DUPLICATE, NULL, SecurityImpersonation,
                          TokenImpersonation, &itok) ||
        !CreateEnvironmentBlock(&ublock, itok, FALSE)) {
        set_err(err, WIN_STAGE_ENV, GetLastError());
        goto fail;
    }
    {
        bool bad = false;
        env = env_merge((const wchar_t *)ublock, spec->envp, &bad);
        if (!env) {
            set_err(err, bad ? WIN_STAGE_ARGS : WIN_STAGE_ENV, bad ? 0 : ERROR_NOT_ENOUGH_MEMORY);
            st = bad ? BACKEND_ERR_INVALID : BACKEND_ERR_SYSTEM;
            goto fail;
        }
    }
    if (!wcwd) {
        DWORD n = 0;
        GetUserProfileDirectoryW(ptok, NULL, &n);
        if (n == 0 || !(wcwd = (wchar_t *)malloc((size_t)n * sizeof(wchar_t))) ||
            !GetUserProfileDirectoryW(ptok, wcwd, &n)) {
            set_err(err, WIN_STAGE_CWD, GetLastError());
            goto fail;
        }
    }

    /* 3. The job that kills a held child with the helper. */
    {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
        memset(&li, 0, sizeof li);
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        job = CreateJobObjectW(NULL, NULL);
        if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li)) {
            set_err(err, WIN_STAGE_JOB, GetLastError());
            goto fail;
        }
    }

    /* 4. Created held, with the GUI as parent (it takes the GUI's token) and
     * in the job from its creation (PROC_THREAD_ATTRIBUTE_JOB_LIST), so there
     * is no moment when a held child is outside it. */
    {
        SIZE_T sz = 0;
        HANDLE jobs[1] = { job };
        InitializeProcThreadAttributeList(NULL, 2, 0, &sz);
        attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(sz ? sz : 1);
        if (!attrs || !InitializeProcThreadAttributeList(attrs, 2, 0, &sz)) {
            set_err(err, WIN_STAGE_CREATE, attrs ? GetLastError() : ERROR_NOT_ENOUGH_MEMORY);
            free(attrs);
            attrs = NULL;
            goto fail;
        }
        if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_PARENT_PROCESS, &parent, sizeof parent, NULL,
                                       NULL) ||
            !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, jobs, sizeof jobs, NULL, NULL)) {
            set_err(err, WIN_STAGE_CREATE, GetLastError());
            goto fail;
        }
        STARTUPINFOEXW si;
        memset(&si, 0, sizeof si);
        si.StartupInfo.cb = sizeof si;
        si.lpAttributeList = attrs;
        /* As the user: the image and the directory are opened with the
         * user's rights, not the elevated helper's, so a file only
         * Administrators may read or run is refused (BACKEND_ERR_LAUNCH). */
        if (!SetThreadToken(NULL, itok)) {
            set_err(err, WIN_STAGE_IMPERSONATE, GetLastError());
            goto fail;
        }
        /* CREATE_NO_WINDOW: a console of its own, with no window (the
         * user is never shown one). Without a console flag the child is given the
         * creating helper's console, which does not exist in the parent's
         * context: with explorer.exe (no console) as the parent attribute the
         * child died in its DLL initialisation, 0xC0000142. */
        BOOL created = CreateProcessW(wpath, wcmd, NULL, NULL, FALSE,
                                      CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT |
                                          EXTENDED_STARTUPINFO_PRESENT,
                                      env, wcwd, &si.StartupInfo, &pi);
        DWORD e = created ? 0 : GetLastError();
        BOOL reverted = RevertToSelf();
        DWORD re = reverted ? 0 : GetLastError();
        if (!reverted) SetThreadToken(NULL, NULL); /* the other way to drop it; failed either way */
        if (created) {
            h->pid = (uint32_t)pi.dwProcessId;
            h->tid = (uint32_t)pi.dwThreadId;
            h->process = I(pi.hProcess);
            h->thread = I(pi.hThread);
            h->job = I(job);
            job = NULL;
        }
        /* A failed revert first, whether or not the process was created. */
        if (!reverted) {
            set_err(err, WIN_STAGE_IMPERSONATE, re);
            st = BACKEND_ERR_SYSTEM;
            if (created) goto kill;
            goto fail;
        }
        if (!created) {
            set_err(err, WIN_STAGE_CREATE, e);
            st = create_status(e);
            goto fail;
        }
    }

    /* 5. Nothing of it has run: its token, then its architecture. */
    {
        DWORD code = 0;
        if (!process_ok(pi.hProcess, spec->user, true, &code)) {
            set_err(err, WIN_STAGE_TOKEN, code);
            st = code ? BACKEND_ERR_SYSTEM : BACKEND_ERR_PERMISSION;
            goto kill;
        }
        int w = is_wow64(pi.hProcess);
        if (w != 0) {
            set_err(err, WIN_STAGE_WOW64, w < 0 ? GetLastError() : 0);
            st = w < 0 ? BACKEND_ERR_SYSTEM : BACKEND_ERR_UNSUPPORTED;
            goto kill;
        }
    }
    st = BACKEND_OK;
    goto done;

kill:
    kill_wait(pi.hProcess);
    close_held(h);
    goto done;
fail:
    memset(h, 0, sizeof *h);
done:
    if (attrs) {
        DeleteProcThreadAttributeList(attrs);
        free(attrs);
    }
    if (job) CloseHandle(job);
    if (ublock) DestroyEnvironmentBlock(ublock);
    if (itok) CloseHandle(itok);
    if (ptok) CloseHandle(ptok);
    free(env);
    free(wcmd);
    free(wcwd);
    free(wpath);
    free(cmd);
    return st;
}

BackendStatus win_proc_release(WinHeld *h, WinProcError *err)
{
    set_err(err, WIN_STAGE_NONE, 0);
    if (!h->process || !h->thread || h->released) {
        set_err(err, WIN_STAGE_RESUME, ERROR_INVALID_HANDLE);
        return BACKEND_ERR_STATE;
    }
    if (ResumeThread(H(h->thread)) == (DWORD)-1) {
        set_err(err, WIN_STAGE_RESUME, GetLastError());
        win_proc_discard(h);
        return BACKEND_ERR_SYSTEM;
    }
    h->released = true;
    CloseHandle(H(h->thread));
    h->thread = 0;
    /* The limit goes only after ResumeThread returned and before the job
     * handle closes (then the target outlives the helper). */
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li, rb;
    memset(&li, 0, sizeof li);
    memset(&rb, 0, sizeof rb);
    if (SetInformationJobObject(H(h->job), JobObjectExtendedLimitInformation, &li, sizeof li) &&
        QueryInformationJobObject(H(h->job), JobObjectExtendedLimitInformation, &rb, sizeof rb, NULL) &&
        !(rb.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE)) {
        CloseHandle(H(h->job));
        h->job = 0;
    } else {
        set_err(err, WIN_STAGE_JOB, GetLastError());
        h->job_kept = true;
    }
    return BACKEND_OK;
}

void win_proc_discard(WinHeld *h)
{
    if (h->process) kill_wait(H(h->process));
    close_held(h);
}

void win_proc_close(WinHeld *h) { close_held(h); }

bool win_proc_dup_process(intptr_t process, uint32_t pid, OsProc *out)
{
    HANDLE d = NULL;
    memset(out, 0, sizeof *out);
    if (!process) return false;
    if (!DuplicateHandle(GetCurrentProcess(), H(process), GetCurrentProcess(), &d,
                         SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, 0))
        return false;
    out->h = I(d);
    out->pid = pid;
    return true;
}

/* ------------------------------------------------------------ attach */

BackendStatus win_proc_open(uint32_t pid, const OsUser *user, WinTarget *t, WinProcError *err)
{
    memset(t, 0, sizeof *t);
    set_err(err, WIN_STAGE_NONE, 0);
    if (pid == 0) {
        set_err(err, WIN_STAGE_ARGS, 0);
        return BACKEND_ERR_INVALID;
    }
    if (!user || !os_user_sid(user)) {
        set_err(err, WIN_STAGE_PARENT, 0); /* no connection user */
        return BACKEND_ERR_PERMISSION;
    }
    HANDLE p = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!p) {
        DWORD e = GetLastError();
        set_err(err, WIN_STAGE_OPEN, e);
        return e == ERROR_INVALID_PARAMETER ? BACKEND_ERR_NO_PROCESS
             : e == ERROR_ACCESS_DENIED     ? BACKEND_ERR_PERMISSION
                                            : BACKEND_ERR_SYSTEM;
    }
    BackendStatus st = BACKEND_OK;
    DWORD code = 0;
    int w;
    if (WaitForSingleObject(p, 0) == WAIT_OBJECT_0) {
        set_err(err, WIN_STAGE_OPEN, 0);
        st = BACKEND_ERR_NO_PROCESS; /* ended, only its object is left */
    } else if (!process_ok(p, user, false, &code)) {
        set_err(err, WIN_STAGE_TOKEN, code);
        st = BACKEND_ERR_PERMISSION;
    } else if ((w = is_wow64(p)) != 0) {
        set_err(err, WIN_STAGE_WOW64, w < 0 ? GetLastError() : 0);
        st = w < 0 ? BACKEND_ERR_SYSTEM : BACKEND_ERR_UNSUPPORTED;
    }
    if (st != BACKEND_OK) {
        CloseHandle(p);
        return st;
    }
    t->pid = pid;
    t->process = I(p);
    return BACKEND_OK;
}

void win_proc_target_close(WinTarget *t)
{
    if (t->process) CloseHandle(H(t->process));
    memset(t, 0, sizeof *t);
}

bool win_proc_exe_path(intptr_t process, char *buf, size_t cap)
{
    if (!buf || cap == 0) return false;
    buf[0] = 0;
    if (!process || cap > INT_MAX) return false;
    wchar_t w[32768];
    DWORD n = (DWORD)(sizeof w / sizeof w[0]);
    if (!QueryFullProcessImageNameW(H(process), 0, w, &n)) return false;
    int r = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, (int)n, buf, (int)cap - 1, NULL, NULL);
    if (r <= 0) {
        buf[0] = 0;
        return false;
    }
    buf[r] = 0;
    return true;
}

bool win_proc_exited(intptr_t process, uint32_t *code)
{
    if (code) *code = 0;
    if (!process || WaitForSingleObject(H(process), 0) != WAIT_OBJECT_0) return false;
    DWORD c = 0;
    if (code && GetExitCodeProcess(H(process), &c)) *code = (uint32_t)c;
    return true;
}

/* ------------------------------------------------------------ followed children */

bool win_proc_birth_qpc(intptr_t process, uint64_t qpc_freq, uint64_t *qpc)
{
    FILETIME c, x, k, u, now;
    LARGE_INTEGER q;
    *qpc = 0;
    if (!process || qpc_freq == 0 || !GetProcessTimes(H(process), &c, &x, &k, &u)) return false;
    /* The pair, read back to back: QPC and the precise wall clock. */
    QueryPerformanceCounter(&q);
    GetSystemTimePreciseAsFileTime(&now);
    uint64_t born = ((uint64_t)c.dwHighDateTime << 32) | c.dwLowDateTime;
    uint64_t wall = ((uint64_t)now.dwHighDateTime << 32) | now.dwLowDateTime;
    uint64_t at = (uint64_t)q.QuadPart;
    uint64_t d = born <= wall ? wall - born : born - wall; /* 100 ns units */
    uint64_t ticks = (d / 10000000u) * qpc_freq + (d % 10000000u) * qpc_freq / 10000000u;
    if (born <= wall) *qpc = ticks < at ? at - ticks : 0;
    else *qpc = at + ticks;
    return true;
}

void win_proc_belongs_init(WinBelongsCtx *c, const OsUser *user, uint64_t qpc_freq)
{
    memset(c, 0, sizeof *c);
    if (user) c->user = *user; /* a copy borrows the handle; the original outlives the capture */
    c->qpc_freq = qpc_freq;
}

/* PROCESS_BASIC_INFORMATION as winternl.h and the WDK's ntddk.h give it
 * (winternl.h names the parent field Reserved3); the information class
 * ProcessBasicInformation is 0. Readable with
 * PROCESS_QUERY_LIMITED_INFORMATION. */
typedef struct {
    LONG      ExitStatus;
    void     *PebBaseAddress;
    ULONG_PTR AffinityMask;
    LONG      BasePriority;
    ULONG_PTR UniqueProcessId;
    ULONG_PTR InheritedFromUniqueProcessId;
} WinBasicInfo;

typedef LONG (WINAPI *WinNtQipFn)(HANDLE, int, void *, ULONG, ULONG *);

/* The parent pid recorded at the creation of the process p holds (the
 * PROC_THREAD_ATTRIBUTE_PARENT_PROCESS one when that was given). False when it
 * cannot be read. */
static bool parent_of(HANDLE p, uint32_t *parent)
{
    static WinNtQipFn qip;
    *parent = 0;
    if (!qip) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        FARPROC f = ntdll ? GetProcAddress(ntdll, "NtQueryInformationProcess") : NULL;
        if (!f) return false;
        qip = (WinNtQipFn)(void (*)(void))f;
    }
    WinBasicInfo bi;
    ULONG got = 0;
    memset(&bi, 0, sizeof bi);
    if (qip(p, 0 /* ProcessBasicInformation */, &bi, (ULONG)sizeof bi, &got) < 0 || got != sizeof bi) return false;
    *parent = (uint32_t)bi.InheritedFromUniqueProcessId;
    return true;
}

int win_proc_belongs_at(void *ctx, uint32_t pid, uint32_t parent_pid, uint64_t start_ts)
{
    WinBelongsCtx *c = (WinBelongsCtx *)ctx;
    if (!c) return 0;
    c->checked++;
    if (pid == 0 || c->qpc_freq == 0) return 0;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!p) {
        if (GetLastError() == ERROR_INVALID_PARAMETER) {
            c->gone++;
            return -1;
        }
        c->token_refused++;
        return 0;
    }
    /* From here the pid cannot be reused: p holds the process. */
    int r = 0;
    uint64_t born = 0;
    uint64_t tol = c->tolerance_ns ? c->tolerance_ns : WIN_PROC_BIRTH_TOLERANCE_NS;
    if (!win_proc_birth_qpc(I(p), c->qpc_freq, &born)) {
        c->time_mismatch++;
        goto out;
    }
    uint64_t diff = etw_qpc_to_ns(born > start_ts ? born - start_ts : start_ts - born, c->qpc_freq);
    if (diff > tol) {
        c->time_mismatch++;
        goto out;
    }
    uint32_t pp = 0;
    if (parent_pid == 0 || !parent_of(p, &pp) || pp != parent_pid) {
        c->parent_mismatch++;
        goto out;
    }
    if (!process_ok(p, &c->user, false, NULL)) {
        c->token_refused++;
        goto out;
    }
    c->passed++;
    if (diff > c->max_diff_ns) c->max_diff_ns = diff;
    r = 1;
out:
    CloseHandle(p);
    return r;
}

uint32_t win_proc_image_tds(uint32_t pid, uint64_t base)
{
    HANDLE p = OpenProcess(PROCESS_VM_READ, FALSE, (DWORD)pid);
    if (!p) return 0;
    IMAGE_DOS_HEADER dos;
    IMAGE_FILE_HEADER fh;
    DWORD sig = 0;
    SIZE_T got = 0;
    uint32_t tds = 0;
    if (ReadProcessMemory(p, (LPCVOID)(uintptr_t)base, &dos, sizeof dos, &got) && got == sizeof dos &&
        dos.e_magic == IMAGE_DOS_SIGNATURE && dos.e_lfanew > 0 && dos.e_lfanew < 0x10000 &&
        ReadProcessMemory(p, (LPCVOID)(uintptr_t)(base + (uint64_t)dos.e_lfanew), &sig, sizeof sig, &got) &&
        got == sizeof sig && sig == IMAGE_NT_SIGNATURE &&
        ReadProcessMemory(p, (LPCVOID)(uintptr_t)(base + (uint64_t)dos.e_lfanew + 4), &fh, sizeof fh, &got) &&
        got == sizeof fh)
        tds = fh.TimeDateStamp;
    CloseHandle(p);
    return tds;
}
