// The ETW backend for the helper and prof_tests. decode.c is not here: prof_tests builds it on every
// platform, to replay recorded ETW files.
//
// windows_backend.c first: windows.h must come after events.h (winerror.h defines SEVERITY_ERROR,
// an events.h name), and etw_sys_win32.c sets _WIN32_WINNT before it is first included.
#include "windows_backend.c"
#include "etw_session.c"
#include "etw_sys_win32.c"
#include "win_proc.c"
