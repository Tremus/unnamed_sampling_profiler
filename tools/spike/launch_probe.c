/* Spike: launching a target as the user from an elevated process.
 *
 * Build (see docs/research/windows-launch.md):
 *   cmake --build build --target launch_probe
 * Run unelevated (control) or elevated (the real answer):
 *   build\launch_probe.exe            (finds an unelevated explorer.exe of the same user)
 *   build\launch_probe.exe --parent-pid N
 * Throwaway; not product code.
 */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <tlhelp32.h>
#include <userenv.h>
#include <sddl.h>
#include <aclapi.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "userenv.lib")

static FILE *g_out;

static void
say(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vfprintf(g_out, fmt, ap);
	va_end(ap);
	fflush(g_out);
}

/* ---- token reporting ---- */

static BOOL
token_user(HANDLE tok, wchar_t *sidstr, size_t n, wchar_t *name, size_t nn)
{
	BYTE buf[256];
	DWORD len = 0;
	if (!GetTokenInformation(tok, TokenUser, buf, sizeof buf, &len)) return FALSE;
	PSID sid = ((TOKEN_USER *)buf)->User.Sid;
	LPWSTR s = NULL;
	if (ConvertSidToStringSidW(sid, &s)) {
		wcsncpy_s(sidstr, n, s, _TRUNCATE);
		LocalFree(s);
	}
	wchar_t nm[128], dom[128];
	DWORD a = 128, b = 128;
	SID_NAME_USE use;
	name[0] = 0;
	if (LookupAccountSidW(NULL, sid, nm, &a, dom, &b, &use))
		swprintf(name, nn, L"%ls\\%ls", dom, nm);
	return TRUE;
}

static DWORD
token_integrity(HANDLE tok)
{
	BYTE buf[128];
	DWORD len = 0;
	if (!GetTokenInformation(tok, TokenIntegrityLevel, buf, sizeof buf, &len)) return 0xFFFFFFFF;
	PSID sid = ((TOKEN_MANDATORY_LABEL *)buf)->Label.Sid;
	return *GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1);
}

static void
report_token(const char *label, HANDLE tok)
{
	wchar_t sid[96] = L"?", name[300] = L"?";
	token_user(tok, sid, 96, name, 300);
	TOKEN_ELEVATION el = {0};
	TOKEN_ELEVATION_TYPE et = 0;
	TOKEN_TYPE tt = 0;
	DWORD len, sess = (DWORD)-1;
	GetTokenInformation(tok, TokenElevation, &el, sizeof el, &len);
	GetTokenInformation(tok, TokenElevationType, &et, sizeof et, &len);
	GetTokenInformation(tok, TokenType, &tt, sizeof tt, &len);
	GetTokenInformation(tok, TokenSessionId, &sess, sizeof sess, &len);
	DWORD il = token_integrity(tok);
	const char *ilname = il >= 0x4000 ? "System" : il >= 0x3000 ? "High" : il >= 0x2000 ? "Medium"
	                   : il >= 0x1000 ? "Low" : "?";
	say("  %s: user=%ls (%ls) elevated=%lu elevation_type=%d(1=default,2=full,3=limited) "
	    "integrity=0x%lX(%s) token_type=%d session=%lu\n",
	    label, name, sid, (unsigned long)el.TokenIsElevated, (int)et, (unsigned long)il, ilname,
	    (int)tt, (unsigned long)sess);
}

static void
report_pid_token(const char *label, DWORD pid)
{
	HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!p) { say("  %s: OpenProcess(%lu) failed %lu\n", label, (unsigned long)pid, GetLastError()); return; }
	HANDLE t;
	if (!OpenProcessToken(p, TOKEN_QUERY, &t)) {
		say("  %s: OpenProcessToken(%lu) failed %lu\n", label, (unsigned long)pid, GetLastError());
	} else {
		report_token(label, t);
		CloseHandle(t);
	}
	CloseHandle(p);
}

static void
report_self(const char *label)
{
	HANDLE t;
	if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) { report_token(label, t); CloseHandle(t); }
}

/* ---- process helpers ---- */

static DWORD
parent_pid_of(DWORD pid)
{
	DWORD r = 0;
	HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	PROCESSENTRY32W e = { .dwSize = sizeof e };
	if (s == INVALID_HANDLE_VALUE) return 0;
	for (BOOL ok = Process32FirstW(s, &e); ok; ok = Process32NextW(s, &e))
		if (e.th32ProcessID == pid) { r = e.th32ParentProcessID; break; }
	CloseHandle(s);
	return r;
}

static void
self_path(wchar_t *buf, DWORD n)
{
	GetModuleFileNameW(NULL, buf, n);
}

/* Find an explorer.exe whose token user is ours and which is not elevated. */
static DWORD
find_parent(void)
{
	HANDLE me;
	wchar_t mysid[96] = L"", nm[300], sid[96];
	OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &me);
	token_user(me, mysid, 96, nm, 300);
	CloseHandle(me);
	DWORD found = 0;
	HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	PROCESSENTRY32W e = { .dwSize = sizeof e };
	for (BOOL ok = Process32FirstW(s, &e); ok && !found; ok = Process32NextW(s, &e)) {
		if (_wcsicmp(e.szExeFile, L"explorer.exe")) continue;
		HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, e.th32ProcessID), t;
		if (!p) continue;
		if (OpenProcessToken(p, TOKEN_QUERY, &t)) {
			TOKEN_ELEVATION el = {0};
			DWORD len;
			GetTokenInformation(t, TokenElevation, &el, sizeof el, &len);
			token_user(t, sid, 96, nm, 300);
			if (!wcscmp(sid, mysid) && !el.TokenIsElevated) found = e.th32ProcessID;
			CloseHandle(t);
		}
		CloseHandle(p);
	}
	CloseHandle(s);
	return found;
}

/* Create a process. parent may be NULL (plain CreateProcess). */
static BOOL
spawn(HANDLE parent, const wchar_t *cmd, void *env, const wchar_t *cwd, DWORD flags,
      PROCESS_INFORMATION *pi)
{
	STARTUPINFOEXW si = {0};
	SIZE_T sz = 0;
	si.StartupInfo.cb = sizeof si;
	if (parent) {
		InitializeProcThreadAttributeList(NULL, 1, 0, &sz);
		si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(sz);
		InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &sz);
		if (!UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PARENT_PROCESS,
		                               &parent, sizeof parent, NULL, NULL)) {
			say("  UpdateProcThreadAttribute failed %lu\n", GetLastError());
			return FALSE;
		}
		flags |= EXTENDED_STARTUPINFO_PRESENT;
	}
	if (env) flags |= CREATE_UNICODE_ENVIRONMENT;
	wchar_t *c = _wcsdup(cmd);
	BOOL ok = CreateProcessW(NULL, c, NULL, NULL, FALSE, flags | CREATE_NO_WINDOW, env, cwd,
	                         &si.StartupInfo, pi);
	if (!ok) say("  CreateProcessW failed %lu\n", GetLastError());
	free(c);
	if (si.lpAttributeList) { DeleteProcThreadAttributeList(si.lpAttributeList); free(si.lpAttributeList); }
	return ok;
}

static void
temp_file(wchar_t *buf, const wchar_t *tag)
{
	wchar_t d[MAX_PATH];
	GetTempPathW(MAX_PATH, d);
	swprintf(buf, MAX_PATH, L"%lsw1d-%lu-%ls.txt", d, (unsigned long)GetCurrentProcessId(), tag);
}

static void
cat_file(const wchar_t *path)
{
	FILE *f = _wfopen(path, L"rb");
	if (!f) { say("  (no report file %ls)\n", path); return; }
	char line[512];
	while (fgets(line, sizeof line, f)) fputs(line, g_out);
	fclose(f);
	DeleteFileW(path);
}

static HANDLE
make_job(BOOL kill_on_close)
{
	HANDLE j = CreateJobObjectW(NULL, NULL);
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {0};
	if (kill_on_close) li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	if (!SetInformationJobObject(j, JobObjectExtendedLimitInformation, &li, sizeof li))
		say("  SetInformationJobObject failed %lu\n", GetLastError());
	return j;
}

static void
clear_job_limit(HANDLE j)
{
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {0};
	if (!SetInformationJobObject(j, JobObjectExtendedLimitInformation, &li, sizeof li))
		say("  clearing limit failed %lu\n", GetLastError());
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION rb = {0};
	QueryInformationJobObject(j, JobObjectExtendedLimitInformation, &rb, sizeof rb, NULL);
	say("  limit flags after clear: 0x%lX\n", (unsigned long)rb.BasicLimitInformation.LimitFlags);
}

/* ---- child mode: report own state, then do what the mode says ---- */

static void
pipe_client(const wchar_t *pipe)
{
	say("  client: connecting to %ls\n", pipe);
	HANDLE h = CreateFileW(pipe, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE) { say("  client: CreateFile failed %lu\n", GetLastError()); return; }
	say("  client: connected\n");
	DWORD spid = 0, n;
	GetNamedPipeServerProcessId(h, &spid);
	say("  client: GetNamedPipeServerProcessId=%lu\n", (unsigned long)spid);
	/* Check 1: open the server's token. */
	report_pid_token("client sees server token (OpenProcessToken)", spid);
	/* Check 2: owner of the pipe object. */
	PSID owner = NULL;
	PSECURITY_DESCRIPTOR sd = NULL;
	DWORD r = GetSecurityInfo(h, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner, NULL, NULL,
	                          NULL, &sd);
	if (r == ERROR_SUCCESS) {
		LPWSTR s = NULL;
		ConvertSidToStringSidW(owner, &s);
		wchar_t nm[128] = L"?", dom[128] = L"?";
		DWORD a = 128, b = 128;
		SID_NAME_USE use;
		LookupAccountSidW(NULL, owner, nm, &a, dom, &b, &use);
		say("  client: pipe object owner = %ls\\%ls (%ls)\n", dom, nm, s);
		LocalFree(s);
		LocalFree(sd);
	} else {
		say("  client: GetSecurityInfo(owner) failed %lu\n", (unsigned long)r);
	}
	/* Check 3: image path of the server. */
	HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, spid);
	if (p) {
		wchar_t path[MAX_PATH];
		DWORD pn = MAX_PATH;
		if (QueryFullProcessImageNameW(p, 0, path, &pn)) say("  client: server image = %ls\n", path);
		CloseHandle(p);
	} else {
		say("  client: OpenProcess(server) failed %lu\n", GetLastError());
	}
	char b = 'x';
	WriteFile(h, &b, 1, &n, NULL);
	ReadFile(h, &b, 1, &n, NULL);
	CloseHandle(h);
}

static int
child_main(const wchar_t *file, const wchar_t *mode, const wchar_t *arg)
{
	g_out = _wfopen(file, L"wb");
	if (!g_out) return 2;
	DWORD pid = GetCurrentProcessId();
	say("  child pid=%lu, parent pid (Toolhelp)=%lu\n", (unsigned long)pid,
	    (unsigned long)parent_pid_of(pid));
	report_self("child own token");
	wchar_t cwd[MAX_PATH];
	GetCurrentDirectoryW(MAX_PATH, cwd);
	say("  child cwd=%ls\n", cwd);
	const wchar_t *vars[] = { L"PROBE_MARK", L"USERNAME", L"USERPROFILE", L"TEMP", L"APPDATA",
	                          L"USERDOMAIN", L"SESSIONNAME" };
	for (int i = 0; i < 7; i++) {
		wchar_t v[512];
		DWORD n = GetEnvironmentVariableW(vars[i], v, 512);
		say("  child env %ls=%ls\n", vars[i], n ? v : L"(unset)");
	}
	if (!wcscmp(mode, L"sleep")) Sleep(6000);
	else if (!wcscmp(mode, L"client")) pipe_client(arg);
	fclose(g_out);
	return 0;
}

/* ---- holder mode: an elevated process that creates a held child and then dies ---- */

static int
holder_main(const wchar_t *kind, const wchar_t *pidfile, DWORD parentpid)
{
	g_out = stderr;
	HANDLE parent = OpenProcess(PROCESS_CREATE_PROCESS | PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
	                            parentpid);
	if (!parent) return 3;
	wchar_t exe[MAX_PATH], cmd[2 * MAX_PATH + 64], dummy[MAX_PATH];
	self_path(exe, MAX_PATH);
	temp_file(dummy, L"holder-child");
	swprintf(cmd, 2 * MAX_PATH + 64, L"\"%ls\" --child \"%ls\" sleep", exe, dummy);
	HANDLE job = make_job(TRUE);
	PROCESS_INFORMATION pi;
	if (!spawn(parent, cmd, NULL, NULL, CREATE_SUSPENDED, &pi)) return 4;
	if (!AssignProcessToJobObject(job, pi.hProcess)) return 5;
	if (!wcscmp(kind, L"survive") || !wcscmp(kind, L"noclear")) {
		ResumeThread(pi.hThread);
		if (!wcscmp(kind, L"survive")) clear_job_limit(job);
	}
	FILE *f = _wfopen(pidfile, L"wb");
	fprintf(f, "%lu\n", (unsigned long)pi.dwProcessId);
	fclose(f);
	Sleep(800);
	TerminateProcess(GetCurrentProcess(), 99); /* a crash: no cleanup, handles closed by the kernel */
	return 0;
}

/* ---- driver ---- */

static void
variant(const char *title, HANDLE parent, void *env, const wchar_t *cwd)
{
	say("\n[%s]\n", title);
	wchar_t exe[MAX_PATH], cmd[2 * MAX_PATH + 64], rep[MAX_PATH];
	self_path(exe, MAX_PATH);
	temp_file(rep, L"variant");
	swprintf(cmd, 2 * MAX_PATH + 64, L"\"%ls\" --child \"%ls\" exit", exe, rep);
	PROCESS_INFORMATION pi;
	if (!spawn(parent, cmd, env, cwd, CREATE_SUSPENDED, &pi)) return;
	say("  created suspended pid=%lu\n", (unsigned long)pi.dwProcessId);
	say("  creator-side view while suspended: parent pid (Toolhelp)=%lu\n",
	    (unsigned long)parent_pid_of(pi.dwProcessId));
	HANDLE t;
	if (OpenProcessToken(pi.hProcess, TOKEN_QUERY, &t)) {
		report_token("suspended child token", t);
		CloseHandle(t);
	} else {
		say("  OpenProcessToken(child) failed %lu\n", GetLastError());
	}
	ResumeThread(pi.hThread);
	WaitForSingleObject(pi.hProcess, 10000);
	cat_file(rep);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
}

static void
holder_test(const wchar_t *kind, const char *title, DWORD parentpid, BOOL expect_alive)
{
	say("\n[%s]\n", title);
	wchar_t exe[MAX_PATH], cmd[2 * MAX_PATH + 128], pidf[MAX_PATH];
	self_path(exe, MAX_PATH);
	temp_file(pidf, kind);
	swprintf(cmd, 2 * MAX_PATH + 128, L"\"%ls\" --holder %ls \"%ls\" %lu", exe, kind, pidf,
	         (unsigned long)parentpid);
	PROCESS_INFORMATION pi;
	if (!spawn(NULL, cmd, NULL, NULL, 0, &pi)) return;
	WaitForSingleObject(pi.hProcess, 10000);
	DWORD code = 0;
	GetExitCodeProcess(pi.hProcess, &code);
	say("  holder exited code=%lu (99 = TerminateProcess crash, as designed)\n", (unsigned long)code);
	FILE *f = _wfopen(pidf, L"rb");
	unsigned long cpid = 0;
	if (!f || fscanf(f, "%lu", &cpid) != 1) { say("  no child pid written\n"); return; }
	fclose(f);
	DeleteFileW(pidf);
	HANDLE c = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE,
	                       (DWORD)cpid);
	if (!c) {
		say("  child pid=%lu: OpenProcess failed %lu (gone already)\n", cpid, GetLastError());
		say("  RESULT: child is gone after the holder died (expected alive: %s)\n",
		    expect_alive ? "yes" : "no");
		return;
	}
	DWORD w = WaitForSingleObject(c, 2500); /* the child sleeps 6 s once resumed; holder died ~0.8 s in */
	DWORD ec = 0;
	GetExitCodeProcess(c, &ec);
	say("  child pid=%lu after 2.5 s wait: %s (exit code %lu)\n", cpid,
	    w == WAIT_OBJECT_0 ? "EXITED" : "STILL RUNNING", (unsigned long)ec);
	say("  RESULT: child %s the holder's death (expected alive: %s)\n",
	    w == WAIT_OBJECT_0 ? "did not outlive" : "outlived", expect_alive ? "yes" : "no");
	if (w != WAIT_OBJECT_0) TerminateProcess(c, 0);
	CloseHandle(c);
}

static void
pipe_test(HANDLE parent)
{
	say("\n[pipe: server gets the client's SID and integrity; client checks the server]\n");
	HANDLE me;
	OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &me);
	wchar_t sid[96], nm[300], pipe[128], sddl[256];
	token_user(me, sid, 96, nm, 300);
	CloseHandle(me);
	swprintf(pipe, 128, L"\\\\.\\pipe\\w1d-probe-%lu", (unsigned long)GetCurrentProcessId());
	swprintf(sddl, 256, L"D:(A;;GA;;;%ls)(A;;GA;;;BA)", sid);
	SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, FALSE };
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1,
	                                                          &sa.lpSecurityDescriptor, NULL)) {
		say("  SDDL failed %lu\n", GetLastError());
		return;
	}
	say("  DACL: %ls\n", sddl);
	HANDLE srv = CreateNamedPipeW(pipe, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
	                              PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
	                              1, 4096, 4096, 0, &sa);
	if (srv == INVALID_HANDLE_VALUE) { say("  CreateNamedPipe failed %lu\n", GetLastError()); return; }
	HANDLE dup = CreateNamedPipeW(pipe, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
	                              PIPE_TYPE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, &sa);
	say("  second FIRST_PIPE_INSTANCE create: %s (error %lu; 5=denied, 231=busy, 0x0=allowed)\n",
	    dup == INVALID_HANDLE_VALUE ? "refused" : "ALLOWED", dup == INVALID_HANDLE_VALUE ? GetLastError() : 0);
	wchar_t exe[MAX_PATH], cmd[2 * MAX_PATH + 160], rep[MAX_PATH];
	self_path(exe, MAX_PATH);
	temp_file(rep, L"client");
	swprintf(cmd, 2 * MAX_PATH + 160, L"\"%ls\" --child \"%ls\" client %ls", exe, rep, pipe);
	OVERLAPPED ov = {0};
	ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	BOOL pending = !ConnectNamedPipe(srv, &ov) && GetLastError() == ERROR_IO_PENDING;
	PROCESS_INFORMATION pi;
	if (!spawn(parent, cmd, NULL, NULL, 0, &pi)) return;
	if (pending && WaitForSingleObject(ov.hEvent, 8000) != WAIT_OBJECT_0) {
		say("  no client connected in 8 s\n");
		TerminateProcess(pi.hProcess, 1);
		cat_file(rep);
		return;
	}
	say("  server: client connected\n");
	ULONG cpid = 0;
	GetNamedPipeClientProcessId(srv, &cpid);
	say("  server: GetNamedPipeClientProcessId=%lu (child pid %lu)\n", (unsigned long)cpid,
	    (unsigned long)pi.dwProcessId);
	/* Method 1: process token of the client pid. */
	report_pid_token("server, method 1 (pid -> OpenProcessToken)", cpid);
	/* Method 2: impersonate; needs a read first. */
	char b;
	DWORD n = 0;
	OVERLAPPED rv = {0};
	rv.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	if (!ReadFile(srv, &b, 1, &n, &rv) && GetLastError() == ERROR_IO_PENDING)
		WaitForSingleObject(rv.hEvent, 5000);
	if (ImpersonateNamedPipeClient(srv)) {
		HANDLE t;
		if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &t)) {
			report_token("server, method 2 (ImpersonateNamedPipeClient + OpenThreadToken)", t);
			CloseHandle(t);
		} else {
			say("  OpenThreadToken failed %lu\n", GetLastError());
		}
		RevertToSelf();
	} else {
		say("  ImpersonateNamedPipeClient failed %lu\n", GetLastError());
	}
	WriteFile(srv, &b, 1, &n, NULL);
	WaitForSingleObject(pi.hProcess, 8000);
	say("  client's report:\n");
	cat_file(rep);
	DisconnectNamedPipe(srv);
	CloseHandle(srv);
}

int
wmain(int argc, wchar_t **argv)
{
	g_out = stdout;
	if (argc >= 4 && !wcscmp(argv[1], L"--child"))
		return child_main(argv[2], argv[3], argc > 4 ? argv[4] : L"");
	if (argc >= 5 && !wcscmp(argv[1], L"--holder"))
		return holder_main(argv[2], argv[3], (DWORD)wcstoul(argv[4], NULL, 10));

	DWORD ppid = 0;
	if (argc >= 3 && !wcscmp(argv[1], L"--parent-pid")) ppid = (DWORD)wcstoul(argv[2], NULL, 10);
	say("== launch probe ==\n");
	report_self("this process");
	if (!ppid) ppid = find_parent();
	if (!ppid) { say("no unelevated explorer.exe of this user; pass --parent-pid\n"); return 1; }
	say("chosen parent pid=%lu\n", (unsigned long)ppid);
	report_pid_token("parent", ppid);
	HANDLE parent = OpenProcess(PROCESS_CREATE_PROCESS | PROCESS_QUERY_LIMITED_INFORMATION |
	                            PROCESS_QUERY_INFORMATION, FALSE, ppid);
	if (!parent) parent = OpenProcess(PROCESS_CREATE_PROCESS | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, ppid);
	if (!parent) { say("OpenProcess(parent, CREATE_PROCESS) failed %lu\n", GetLastError()); return 1; }

	SetEnvironmentVariableW(L"PROBE_MARK", L"set-by-creator");
	SetCurrentDirectoryW(L"C:\\Windows");

	variant("control: plain CreateProcess, no parent attribute", NULL, NULL, NULL);
	variant("A: parent attribute, env=NULL, cwd=NULL", parent, NULL, NULL);

	/* B: environment of the parent's user via CreateEnvironmentBlock on the parent's token. */
	HANDLE pt, dt;
	void *env = NULL;
	if (OpenProcessToken(parent, TOKEN_QUERY | TOKEN_DUPLICATE, &pt) ||
	    (say("  OpenProcessToken(parent, DUPLICATE) failed %lu\n", GetLastError()), 0)) {
		if (DuplicateTokenEx(pt, TOKEN_QUERY | TOKEN_IMPERSONATE | TOKEN_DUPLICATE, NULL,
		                     SecurityImpersonation, TokenImpersonation, &dt)) {
			if (!CreateEnvironmentBlock(&env, dt, FALSE))
				say("  CreateEnvironmentBlock failed %lu\n", GetLastError());
			CloseHandle(dt);
		} else {
			say("  DuplicateTokenEx failed %lu\n", GetLastError());
		}
		CloseHandle(pt);
	}
	if (env) {
		wchar_t prof[MAX_PATH] = L"C:\\";
		GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH); /* creator's; same user in the usual case */
		variant("B: parent attribute, env=CreateEnvironmentBlock(parent token), cwd=USERPROFILE",
		        parent, env, prof);
		DestroyEnvironmentBlock(env);
	}

	holder_test(L"kill", "C1: suspended child in KILL_ON_JOB_CLOSE job; holder crashes while it is suspended",
	            ppid, FALSE);
	holder_test(L"noclear", "C2: resumed but limit NOT cleared; holder crashes", ppid, FALSE);
	holder_test(L"survive", "C3: resumed, limit cleared after ResumeThread; holder crashes", ppid, TRUE);

	pipe_test(parent);
	CloseHandle(parent);
	say("\n== done ==\n");
	return 0;
}
