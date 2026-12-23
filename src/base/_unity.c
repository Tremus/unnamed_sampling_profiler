#ifdef _WIN32

#include "win32/os_win.h"

#include "win32/os_file.c"
#include "win32/os_path.c"
#include "win32/os_proc.c"
#include "win32/os_thread.c"
#include "win32/os_time.c"
#include "win32/os_user.c"
#include "win32/os_win.c"
#include "win32/test_hooks.c"

#else // APPLE, LINUX

#include "posix/posix_priv.h"

#include "posix/os_file.c"
#include "posix/os_path.c"
#include "posix/os_proc.c"
#include "posix/os_thread.c"
#include "posix/os_time.c"
#include "posix/os_user.c"

#endif

#include "arena.c"