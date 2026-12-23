// The platform's channel first: transport_posix.c sets feature macros that must come before any
// system header.
#ifdef _WIN32
#include "transport_win32.c"
#else // APPLE, LINUX
#include "transport_posix.c"
#endif

#include "transport.c"
