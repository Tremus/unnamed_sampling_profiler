#ifndef BASE_OS_USER_H
#define BASE_OS_USER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/os_file.h"

/* The user a capture serves. POSIX in
 * src/base/posix/os_user.c, Win32 in src/base/win32/os_user.c.
 *
 * What it holds. POSIX: a uid and a gid, both nonzero for a user targets may
 * run as (the supplementary groups are looked up from them at launch, as the
 * macOS backend does today). Windows: the account's SID, the integrity level
 * of the token it was read from and, for a user taken from a connection, an
 * open handle on the client's process (the GUI): the launch parent of
 * the launch and the integrity bound of "belongs".
 *
 * Where one comes from:
 *   - the helper's served user, fixed at start (HelperConfig.user): on POSIX
 *     os_user_from_ids (--uid, SUDO_UID); on Windows os_user_current, the
 *     helper's own token user (an elevated process of the same
 *     account), whose integrity is High and is never used as a bound;
 *   - the peer of an accepted connection (ipc_peer_is_user in
 *     ipc/transport.h): on POSIX a copy of the served user; on Windows the
 *     client process's token user and integrity, and its process handle. This
 *     is the user LaunchSpec and "belongs" are given;
 *   - the GUI and tests: os_user_current.
 * The user is always the connection's, never a field of a record.
 *
 * Opaque storage, like OsMutex: only src/base/<os>/os_user.c looks inside, and
 * checks the size at compile time. An OsUser may be copied byte for byte; a
 * copy borrows the original's process handle and is valid while the original
 * is, and only the original is released. Strings are UTF-8, errors OsError
 * (os_file.h) with out-values cleared on failure. Every function may be called
 * from any thread; one OsUser is changed by one thread at a time. */

/* Room for a SID (at most 68 bytes), a handle, a pid, an integrity level and
 * flags on Windows; a uid and a gid on POSIX. */
#define OS_USER_BYTES 128

typedef struct { union { uint64_t align; void *p; unsigned char b[OS_USER_BYTES]; } u; } OsUser;

/* The user this process runs as: the real uid and gid (POSIX); the token
 * user SID and integrity of this process, no process handle (Windows). On
 * POSIX uid 0 is returned as it is: the caller decides whether root may be
 * served (the helper refuses). */
OsError os_user_current(OsUser *u);

/* Same account: the uid (POSIX), the SID (Windows). The gid, integrity and
 * process handle are not compared. */
bool os_user_same(const OsUser *a, const OsUser *b);

/* The account as text for messages and for the default endpoint
 * (ipc_default_endpoint): the decimal uid ("501") on POSIX, the SID string
 * ("S-1-5-21-...") on Windows. OS_ERR_TOO_LONG if it does not fit. */
OsError os_user_id_string(const OsUser *u, char *buf, size_t cap);

/* Close the process handle of a user taken from a connection (Windows); does
 * nothing on POSIX or for any other OsUser. Safe on a zeroed or already
 * released OsUser. Never call it on a copy. */
void os_user_release(OsUser *u);

#ifndef _WIN32
/* The user given by ids: the helper as root, from --uid / SUDO_UID and the
 * gid main.c picks. uid or gid 0 is OS_ERR_DENIED. */
OsError os_user_from_ids(OsUser *u, uint32_t uid, uint32_t gid);

/* The ids, for the POSIX backends (setuid/setgid at launch, the belongs
 * check, the decoder's uid filter) and the transport's socket owner. */
uint32_t os_user_uid(const OsUser *u);
uint32_t os_user_gid(const OsUser *u);
#else
/* The user of the process pid, the connected client of a pipe (the transport
 * calls it after GetNamedPipeClientProcessId): opens the process with
 * PROCESS_CREATE_PROCESS | PROCESS_QUERY_LIMITED_INFORMATION and keeps that
 * handle (released by os_user_release), reads its token's user SID and
 * integrity. OS_ERR_DENIED if either cannot be opened or read. */
OsError os_user_from_client_pid(OsUser *u, uint32_t pid);

/* For src/capture/windows and the transport, which compare tokens and set the
 * launch parent. os_user_sid: the SID (a PSID), valid while u is. Integrity:
 * the token's mandatory-label RID (0x2000 Medium, 0x3000 High).
 * os_user_process: the client's process HANDLE as an intptr_t, 0 when u was
 * not taken from a connection; os_user_pid: its pid, 0 likewise. */
const void *os_user_sid(const OsUser *u);
uint32_t    os_user_integrity(const OsUser *u);
intptr_t    os_user_process(const OsUser *u);
uint32_t    os_user_pid(const OsUser *u);
#endif

#endif
