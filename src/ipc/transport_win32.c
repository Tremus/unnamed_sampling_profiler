/* The Windows channel of the transport (ipc/transport.h): a
 * named pipe in byte mode with overlapped I/O.
 *
 * Each channel keeps at most one read and one write in flight, each into its
 * own buffer (the IpcConn buffers move under memmove, so the kernel never gets
 * them). ipc_chan_read hands out what a finished read brought and starts the
 * next one; ipc_chan_write copies into the write buffer and starts a write,
 * then says "again" until that write has finished. ipc_conn_wait waits on the
 * two OVERLAPPED events and the waker's event.
 *
 * The server owns its one pipe instance for its whole life: an accepted handle
 * borrows it, and closing that handle disconnects the instance for the next
 * client (DisconnectNamedPipe) rather than closing it, so the name is never
 * free for another process while the server lives. */
#include "ipc/transport.h"

#include <stdlib.h>
#include <string.h>

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>

#include "ipc/transport_chan.h"

#define PIPE_PREFIX    "\\\\.\\pipe\\"
#define DEFAULT_NAME   "profiler-helper-"
#define BUF_BYTES      (64u * 1024u) /* each direction: our buffers and the pipe's quota */
#define CLOSE_WAIT_MS  1000u         /* how long a close lets a pending write finish */

/* What a client asks for and the served user is granted: FILE_GENERIC_READ
 * (0x120089) | FILE_WRITE_DATA (0x2) | FILE_WRITE_ATTRIBUTES (0x100). Not
 * GENERIC_WRITE: it carries FILE_APPEND_DATA, which on a pipe is
 * FILE_CREATE_PIPE_INSTANCE. */
#define USER_ACCESS      (FILE_GENERIC_READ | FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES)
#define USER_ACCESS_SDDL "0x12018b"
typedef char user_access_matches_sddl[(USER_ACCESS == 0x12018b) ? 1 : -1];

struct IpcChannel {
    HANDLE     pipe;
    IpcServer *srv;          /* the server that accepted it (pipe is the server's), NULL for a client */
    OVERLAPPED ro, wo;       /* hEvent: manual-reset events */
    bool       r_pending, r_eof, w_pending;
    bool       w_broken;     /* a write failed: sticky, the stream may be cut mid-record */
    DWORD      r_have, r_off, w_len;
    uint8_t    rbuf[BUF_BYTES];
    uint8_t    wbuf[BUF_BYTES];
};

struct IpcServer {
    HANDLE     pipe;
    OVERLAPPED co;           /* ConnectNamedPipe's */
    bool       connect_pending;
    bool       busy;         /* an accepted handle is still open */
};

struct IpcWaker {
    HANDLE ev;               /* auto-reset: a wait that sees it consumes it */
};

/* ------------------------------------------------------------- helpers */

static int start_listen(IpcServer *s);

/* The endpoint as a pipe name in UTF-16: \\.\pipe\<name>, name not empty, at
 * most 256 wide chars in all. NULL when it is not one. Free with free(). */
static wchar_t *pipe_name(const char *endpoint)
{
    size_t plen = strlen(PIPE_PREFIX);
    if (!endpoint) return NULL;
    size_t n = strlen(endpoint);
    if (n >= IPC_ENDPOINT_MAX || n <= plen || _strnicmp(endpoint, PIPE_PREFIX, plen) != 0) return NULL;
    int wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, endpoint, (int)n, NULL, 0);
    if (wn <= 0 || wn > 256) return NULL;
    wchar_t *w = malloc(((size_t)wn + 1) * sizeof *w);
    if (!w) return NULL;
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, endpoint, (int)n, w, wn);
    w[wn] = 0;
    return w;
}

/* Wait for an operation in flight to finish (after a cancel, at once). */
static void settle(HANDLE h, OVERLAPPED *o)
{
    DWORD n;
    CancelIoEx(h, o);
    GetOverlappedResult(h, o, &n, TRUE);
}

static IpcHandle new_channel(HANDLE pipe, IpcServer *srv)
{
    struct IpcChannel *ch = calloc(1, sizeof *ch);
    if (!ch) return NULL;
    ch->ro.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    ch->wo.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ch->ro.hEvent || !ch->wo.hEvent) {
        if (ch->ro.hEvent) CloseHandle(ch->ro.hEvent);
        if (ch->wo.hEvent) CloseHandle(ch->wo.hEvent);
        free(ch);
        return NULL;
    }
    ch->pipe = pipe;
    ch->srv = srv;
    return ch;
}

void ipc_handle_close(IpcHandle h)
{
    if (!h) return;
    /* What the queue handed over should still reach a reading peer, as data
     * written to a closed socket does on POSIX: let the write finish, briefly. */
    if (h->w_pending) WaitForSingleObject(h->wo.hEvent, CLOSE_WAIT_MS);
    if (h->w_pending) settle(h->pipe, &h->wo);
    if (h->r_pending) settle(h->pipe, &h->ro);
    if (h->srv) {
        /* Data the client has not read yet is dropped here (DisconnectNamedPipe).
         * Listening again at once keeps the gap in which a client would find the
         * pipe busy short. */
        DisconnectNamedPipe(h->pipe);
        h->srv->busy = false;
        start_listen(h->srv);
    } else {
        CloseHandle(h->pipe);
    }
    CloseHandle(h->ro.hEvent);
    CloseHandle(h->wo.hEvent);
    free(h);
}

/* ------------------------------------------------------------- endpoints */

bool ipc_default_endpoint(const OsUser *user, char *buf, size_t cap)
{
    if (cap) buf[0] = 0;
    char sid[192];
    if (os_user_id_string(user, sid, sizeof sid) != OS_OK) return false;
    size_t need = strlen(PIPE_PREFIX DEFAULT_NAME) + strlen(sid) + 1;
    if (need > cap || need > IPC_ENDPOINT_MAX) return false;
    strcpy(buf, PIPE_PREFIX DEFAULT_NAME);
    strcat(buf, sid);
    return true;
}

/* ---------------------------------------------------------------- server */

IpcError ipc_server_open(const char *endpoint, const OsUser *user, IpcServer **out)
{
    *out = NULL;
    wchar_t *name = pipe_name(endpoint);
    if (!name) return IPC_ERR_BAD_ENDPOINT;
    char sid[192];
    if (os_user_id_string(user, sid, sizeof sid) != OS_OK) {
        free(name);
        return IPC_ERR_DENIED;
    }
    /* Protected DACL: Administrators all access; the served user only what a
     * client needs (USER_ACCESS: read, FILE_WRITE_DATA, FILE_WRITE_ATTRIBUTES),
     * so not FILE_CREATE_PIPE_INSTANCE, WRITE_DAC or WRITE_OWNER. Nobody else.
     * The OWNER RIGHTS entry (OW) takes the owner's implicit READ_CONTROL and
     * WRITE_DAC away: an unelevated server's pipe is owned by the user itself
     * (an elevated one's by Administrators). */
    char sddl[256];
    strcpy(sddl, "D:P(A;;" USER_ACCESS_SDDL ";;;");
    strcat(sddl, sid);
    strcat(sddl, ")(A;;GA;;;BA)(A;;" USER_ACCESS_SDDL ";;;OW)");
    PSECURITY_DESCRIPTOR sd = NULL;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &sd, NULL)) {
        free(name);
        return IPC_ERR_SYSTEM;
    }
    IpcServer *s = calloc(1, sizeof *s);
    if (!s) {
        LocalFree(sd);
        free(name);
        return IPC_ERR_NO_MEMORY;
    }
    s->co.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!s->co.hEvent) {
        LocalFree(sd);
        free(name);
        free(s);
        return IPC_ERR_SYSTEM;
    }
    SECURITY_ATTRIBUTES sa = { sizeof sa, sd, FALSE };
    s->pipe = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                               PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                               1, BUF_BYTES, BUF_BYTES, 0, &sa);
    DWORD e = GetLastError();
    LocalFree(sd);
    free(name);
    if (s->pipe == INVALID_HANDLE_VALUE) {
        CloseHandle(s->co.hEvent);
        free(s);
        /* FIRST_PIPE_INSTANCE on a live name: access denied; the one-instance limit: busy */
        if (e == ERROR_ACCESS_DENIED || e == ERROR_PIPE_BUSY) return IPC_ERR_IN_USE;
        if (e == ERROR_INVALID_NAME || e == ERROR_BAD_PATHNAME || e == ERROR_FILENAME_EXCED_RANGE)
            return IPC_ERR_BAD_ENDPOINT;
        if (e == ERROR_NOT_ENOUGH_MEMORY || e == ERROR_OUTOFMEMORY) return IPC_ERR_NO_MEMORY;
        return IPC_ERR_SYSTEM;
    }
    *out = s;
    return IPC_OK;
}

/* Let the instance take a client: 1 one is already connected, 0 waiting
 * (connect_pending), -1 failed (a client came and went: ERROR_NO_DATA). */
static int start_listen(IpcServer *s)
{
    if (s->connect_pending) return 0;
    if (ConnectNamedPipe(s->pipe, &s->co)) {
        s->connect_pending = true; /* finished at once; the result comes from GetOverlappedResult */
        return 0;
    }
    DWORD e = GetLastError();
    if (e == ERROR_IO_PENDING) {
        s->connect_pending = true;
        return 0;
    }
    if (e == ERROR_PIPE_CONNECTED) return 1;
    DisconnectNamedPipe(s->pipe);
    return -1;
}

bool ipc_server_accept(IpcServer *s, int timeout_ms, IpcHandle *out)
{
    *out = NULL;
    if (s->busy) return false;
    int st = start_listen(s);
    if (st < 0) st = start_listen(s); /* once more after a client that came and went */
    if (st < 0) return false;
    if (st == 0) {
        if (WaitForSingleObject(s->co.hEvent, timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms) != WAIT_OBJECT_0)
            return false; /* still waiting; the next call goes on */
        DWORD n;
        s->connect_pending = false;
        if (!GetOverlappedResult(s->pipe, &s->co, &n, FALSE)) {
            DisconnectNamedPipe(s->pipe);
            return false;
        }
    }
    *out = new_channel(s->pipe, s);
    if (!*out) {
        DisconnectNamedPipe(s->pipe);
        return false;
    }
    s->busy = true;
    return true;
}

void ipc_server_close(IpcServer *s)
{
    if (!s) return;
    if (s->connect_pending) settle(s->pipe, &s->co);
    CloseHandle(s->pipe);
    CloseHandle(s->co.hEvent);
    free(s);
}

bool ipc_peer_is_user(IpcHandle h, const OsUser *user, OsUser *peer)
{
    if (peer) memset(peer, 0, sizeof *peer);
    if (!h || !h->srv) return false;
    ULONG pid = 0;
    if (!GetNamedPipeClientProcessId(h->pipe, &pid) || pid == 0) return false;
    OsUser u;
    if (os_user_from_client_pid(&u, (uint32_t)pid) != OS_OK) return false;
    if (!os_user_same(&u, user)) {
        os_user_release(&u);
        return false;
    }
    if (peer) *peer = u;
    else os_user_release(&u);
    return true;
}

/* ---------------------------------------------------------------- client */

/* The server of a connected client pipe is elevated or SYSTEM, and the pipe
 * object is owned by Administrators or SYSTEM (docs/research/windows-launch.md
 * section 6: both readable from an unelevated client). */
static bool server_privileged(HANDLE pipe)
{
    ULONG pid = 0;
    if (!GetNamedPipeServerProcessId(pipe, &pid) || pid == 0) return false;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return false;
    HANDLE token;
    BOOL ok = OpenProcessToken(p, TOKEN_QUERY, &token);
    CloseHandle(p);
    if (!ok) return false;
    TOKEN_ELEVATION el;
    union { TOKEN_USER t; unsigned char b[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]; } tu;
    DWORD n;
    bool priv = false;
    if (GetTokenInformation(token, TokenElevation, &el, sizeof el, &n) && el.TokenIsElevated) priv = true;
    if (!priv && GetTokenInformation(token, TokenUser, &tu, sizeof tu, &n) &&
        IsWellKnownSid(tu.t.User.Sid, WinLocalSystemSid))
        priv = true;
    CloseHandle(token);
    if (!priv) return false;
    PSID owner = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    if (GetSecurityInfo(pipe, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner, NULL, NULL, NULL, &sd) !=
        ERROR_SUCCESS)
        return false;
    bool owned = owner && (IsWellKnownSid(owner, WinBuiltinAdministratorsSid) ||
                           IsWellKnownSid(owner, WinLocalSystemSid));
    LocalFree(sd);
    return owned;
}

IpcError ipc_connect(const char *endpoint, uint32_t flags, IpcHandle *out)
{
    return ipc_connect_server(endpoint, flags, 0, out);
}

IpcError ipc_connect_server(const char *endpoint, uint32_t flags, uint32_t server_pid, IpcHandle *out)
{
    *out = NULL;
    wchar_t *name = pipe_name(endpoint);
    if (!name) return IPC_ERR_BAD_ENDPOINT;
    /* Identification only: the server may learn who we are but not act as us. */
    HANDLE pipe = CreateFileW(name, USER_ACCESS, 0, NULL, OPEN_EXISTING,
                              FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, NULL);
    DWORD e = GetLastError();
    free(name);
    if (pipe == INVALID_HANDLE_VALUE) {
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PIPE_BUSY || e == ERROR_PATH_NOT_FOUND) return IPC_ERR_NO_SERVER;
        if (e == ERROR_ACCESS_DENIED) return IPC_ERR_DENIED;
        if (e == ERROR_INVALID_NAME || e == ERROR_BAD_PATHNAME) return IPC_ERR_BAD_ENDPOINT;
        return IPC_ERR_SYSTEM;
    }
    if (server_pid != 0) {
        ULONG spid = 0;
        if (!GetNamedPipeServerProcessId(pipe, &spid) || spid != server_pid) {
            CloseHandle(pipe);
            return IPC_ERR_WRONG_SERVER;
        }
    }
    if ((flags & IPC_CONNECT_PRIVILEGED_SERVER) && !server_privileged(pipe)) {
        CloseHandle(pipe);
        return IPC_ERR_NOT_PRIVILEGED;
    }
    *out = new_channel(pipe, NULL);
    if (!*out) {
        CloseHandle(pipe);
        return IPC_ERR_NO_MEMORY;
    }
    return IPC_OK;
}

/* ------------------------------------------------------------ connection */

bool ipc_chan_prepare(IpcHandle h)
{
    (void)h; /* overlapped from the start */
    return true;
}

/* Finish or start the read. True when it has data or saw the end. */
static bool read_step(IpcHandle h)
{
    if (h->r_off < h->r_have || h->r_eof) return true;
    for (;;) {
        DWORD n = 0;
        if (h->r_pending) {
            if (!GetOverlappedResult(h->pipe, &h->ro, &n, FALSE)) {
                DWORD e = GetLastError();
                if (e == ERROR_IO_INCOMPLETE) return false;
                h->r_pending = false;
                h->r_eof = true; /* broken, or any other failure: as closed */
                return true;
            }
            h->r_pending = false;
            h->r_have = n;
            h->r_off = 0;
            if (n) return true;
            continue; /* a zero-byte message: read again */
        }
        if (ReadFile(h->pipe, h->rbuf, BUF_BYTES, NULL, &h->ro) || GetLastError() == ERROR_IO_PENDING) {
            h->r_pending = true; /* finished or not, the result comes from GetOverlappedResult */
            continue;
        }
        h->r_eof = true;
        return true;
    }
}

ptrdiff_t ipc_chan_read(IpcHandle h, void *buf, size_t cap)
{
    if (!read_step(h)) return IPC_CHAN_AGAIN;
    if (h->r_off == h->r_have) return 0; /* the end */
    size_t n = h->r_have - h->r_off;
    if (n > cap) n = cap;
    memcpy(buf, h->rbuf + h->r_off, n);
    h->r_off += (DWORD)n;
    return (ptrdiff_t)n;
}

/* Finish the write in flight. 1 none left, 0 still going, -1 broken. */
static int write_step(IpcHandle h)
{
    if (h->w_broken) return -1;
    if (!h->w_pending) return 1;
    DWORD n = 0;
    if (!GetOverlappedResult(h->pipe, &h->wo, &n, FALSE)) {
        DWORD e = GetLastError();
        if (e == ERROR_IO_INCOMPLETE) return 0;
        h->w_pending = false;
        h->w_broken = true;
        return -1;
    }
    h->w_pending = false;
    if (n != h->w_len) h->w_broken = true;
    return h->w_broken ? -1 : 1;
}

ptrdiff_t ipc_chan_write(IpcHandle h, const void *buf, size_t n)
{
    int st = write_step(h);
    if (st == 0) return IPC_CHAN_AGAIN;
    if (st < 0) return IPC_CHAN_ERROR;
    if (n > BUF_BYTES) n = BUF_BYTES;
    memcpy(h->wbuf, buf, n);
    h->w_len = (DWORD)n;
    if (WriteFile(h->pipe, h->wbuf, (DWORD)n, NULL, &h->wo) || GetLastError() == ERROR_IO_PENDING) {
        h->w_pending = true; /* the bytes are ours to deliver; the result comes later */
        return (ptrdiff_t)n;
    }
    h->w_broken = true;
    return IPC_CHAN_ERROR;
}

bool ipc_conn_wait(IpcConn *c, int timeout_ms, bool want_out, IpcWaker *waker)
{
    HANDLE hs[3];
    DWORD n = 0;
    IpcHandle h = c->ch;
    if (h) {
        if (read_step(h)) return true; /* input (or the end) is already here */
        hs[n++] = h->ro.hEvent;
        if (want_out) {
            if (write_step(h) != 0) return true; /* room, or broken: either way the caller acts */
            hs[n++] = h->wo.hEvent;
        }
    }
    if (waker) hs[n++] = waker->ev;
    if (n == 0) {
        if (timeout_ms != 0) Sleep(timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms);
        return true;
    }
    DWORD r = WaitForMultipleObjects(n, hs, FALSE, timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms);
    return r != WAIT_FAILED;
}

/* ----------------------------------------------------------------- waker */

IpcWaker *ipc_waker_create(void)
{
    IpcWaker *w = malloc(sizeof *w);
    if (!w) return NULL;
    w->ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!w->ev) {
        free(w);
        return NULL;
    }
    return w;
}

void ipc_waker_destroy(IpcWaker *w)
{
    if (!w) return;
    CloseHandle(w->ev);
    free(w);
}

void ipc_waker_wake(IpcWaker *w) { SetEvent(w->ev); }

bool ipc_waker_wait(IpcWaker *w, int timeout_ms)
{
    return WaitForSingleObject(w->ev, timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms) == WAIT_OBJECT_0;
}
