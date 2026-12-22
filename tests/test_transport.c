/* The transport (ipc/transport.h) on its own, client and server in one
 * thread: one server per endpoint, one client at a time, the peer check,
 * records split across reads, a full output queue, a peer that closes, the
 * waker. Also the OsUser calls the transport uses (base/os_user.h). */
#include <stdio.h>
#include <string.h>

#include "base/os_file.h"
#include "base/os_thread.h"
#include "base/os_time.h"
#include "base/os_user.h"
#include "ipc/transport.h"
#include "ipc/transport_chan.h"

static int failures;
#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static OsUser g_me;
static int g_next;
#ifndef _WIN32
static char g_dir[512];
#endif

/* A fresh endpoint: a pipe name on Windows, a socket in a temp dir on POSIX. */
static void endpoint(char *buf, size_t cap)
{
#ifdef _WIN32
    snprintf(buf, cap, "\\\\.\\pipe\\prof-test-%llu-%d", (unsigned long long)os_mono_ns(), g_next++);
#else
    if (!g_dir[0] && os_temp_dir("ptt", g_dir, sizeof g_dir) != OS_OK) g_dir[0] = 0;
    snprintf(buf, cap, "%s/s%d.sock", g_dir, g_next++);
#endif
}

/* Connect and accept: the server's handle in *sv, the client's in *cl. */
static bool pair(IpcServer *s, const char *ep, IpcHandle *cl, IpcHandle *sv)
{
    *sv = NULL;
    if (ipc_connect(ep, 0, cl) != IPC_OK) return false;
    if (!ipc_server_accept(s, 2000, sv)) {
        ipc_handle_close(*cl);
        *cl = NULL;
        return false;
    }
    return true;
}

static bool conn_pair(IpcServer *s, const char *ep, IpcConn *cl, IpcConn *sv, size_t cl_queue)
{
    IpcHandle a, b;
    memset(cl, 0, sizeof *cl);
    memset(sv, 0, sizeof *sv);
    if (!pair(s, ep, &a, &b)) return false;
    bool ok = ipc_conn_init(cl, a, cl_queue);
    ok = ipc_conn_init(sv, b, 1u << 20) && ok;
    return ok;
}

/* All n bytes through the raw channel, waiting for room. */
static bool raw_write(IpcHandle h, const void *buf, size_t n)
{
    const uint8_t *p = buf;
    for (int i = 0; n && i < 2000; i++) {
        ptrdiff_t r = ipc_chan_write(h, p, n);
        if (r == IPC_CHAN_ERROR) return false;
        if (r > 0) { p += r; n -= (size_t)r; continue; }
        os_sleep_ms(1);
    }
    return n == 0;
}

/* A record of size bytes (a multiple of 8), type 1, its words after the header
 * seq, seq + 1, ... */
static void make_rec(uint8_t *buf, uint32_t size, uint32_t seq)
{
    RecordHeader h = { size, 1, 0 };
    memcpy(buf, &h, sizeof h);
    for (uint32_t off = sizeof h, i = 0; off + 4 <= size; off += 4, i++) {
        uint32_t v = seq + i;
        memcpy(buf + off, &v, 4);
    }
}

static bool rec_ok(const RecordHeader *r, uint32_t size, uint32_t seq)
{
    if (r->size != size || r->type != 1) return false;
    const uint8_t *b = (const uint8_t *)r;
    for (uint32_t off = sizeof *r, i = 0; off + 4 <= size; off += 4, i++) {
        uint32_t v;
        memcpy(&v, b + off, 4);
        if (v != seq + i) return false;
    }
    return true;
}

/* Read into c and give the next record; waits up to 2 s. */
static IpcRecStatus next_rec(IpcConn *c, const RecordHeader **r)
{
    return ipc_conn_recv(c, 2000, r);
}

/* ------------------------------------------------------------------- user */

static void test_user(void)
{
    CHECK(os_user_current(&g_me) == OS_OK);
    CHECK(os_user_same(&g_me, &g_me));
    OsUser zero;
    memset(&zero, 0, sizeof zero);
    CHECK(!os_user_same(&zero, &zero) && !os_user_same(&zero, &g_me));
    char id[200];
    CHECK(os_user_id_string(&g_me, id, sizeof id) == OS_OK && id[0]);
    char tiny[2];
    CHECK(os_user_id_string(&g_me, tiny, sizeof tiny) == OS_ERR_TOO_LONG && tiny[0] == 0);
    CHECK(os_user_id_string(&zero, id, sizeof id) != OS_OK && id[0] == 0);
    os_user_release(&zero); /* a zeroed user is fine */
#ifdef _WIN32
    CHECK(os_user_id_string(&g_me, id, sizeof id) == OS_OK && strncmp(id, "S-1-", 4) == 0);
    CHECK(os_user_sid(&g_me) != NULL && os_user_process(&g_me) == 0 && os_user_pid(&g_me) == 0);
    CHECK(os_user_integrity(&g_me) >= 0x2000u);
    OsUser none;
    CHECK(os_user_from_client_pid(&none, 0) == OS_ERR_DENIED && os_user_process(&none) == 0);
#else
    char want[32];
    snprintf(want, sizeof want, "%u", (unsigned)os_user_uid(&g_me));
    CHECK(os_user_id_string(&g_me, id, sizeof id) == OS_OK && strcmp(id, want) == 0);
    OsUser u;
    CHECK(os_user_from_ids(&u, 0, 20) == OS_ERR_DENIED);
    CHECK(os_user_from_ids(&u, 501, 0) == OS_ERR_DENIED);
    CHECK(os_user_from_ids(&u, 501, 20) == OS_OK && os_user_uid(&u) == 501 && os_user_gid(&u) == 20);
    OsUser v;
    CHECK(os_user_from_ids(&v, 501, 30) == OS_OK && os_user_same(&u, &v)); /* the gid is not compared */
    CHECK(os_user_from_ids(&v, 502, 20) == OS_OK && !os_user_same(&u, &v));
    CHECK(os_user_id_string(&u, id, sizeof id) == OS_OK && strcmp(id, "501") == 0);
#endif
}

/* -------------------------------------------------------------- endpoints */

static void test_endpoints(void)
{
    char ep[IPC_ENDPOINT_MAX];
    CHECK(ipc_default_endpoint(&g_me, ep, sizeof ep));
    char id[200];
    CHECK(os_user_id_string(&g_me, id, sizeof id) == OS_OK);
    char want[IPC_ENDPOINT_MAX];
#ifdef _WIN32
    snprintf(want, sizeof want, "\\\\.\\pipe\\profiler-helper-%s", id);
#else
    snprintf(want, sizeof want, "/var/run/profiler/helper.%s.sock", id);
#endif
    CHECK(strcmp(ep, want) == 0);
    char small[8];
    CHECK(!ipc_default_endpoint(&g_me, small, sizeof small) && small[0] == 0);
    OsUser zero;
    memset(&zero, 0, sizeof zero);
    CHECK(!ipc_default_endpoint(&zero, ep, sizeof ep) && ep[0] == 0);

    IpcHandle h = (IpcHandle)(void *)&h;
    CHECK(ipc_connect("", 0, &h) == IPC_ERR_BAD_ENDPOINT && h == NULL);
    IpcServer *s = (IpcServer *)(void *)&s;
    CHECK(ipc_server_open("", &g_me, &s) == IPC_ERR_BAD_ENDPOINT && s == NULL);
#ifdef _WIN32
    CHECK(ipc_connect("C:\\not-a-pipe", 0, &h) == IPC_ERR_BAD_ENDPOINT);
    CHECK(ipc_connect("\\\\.\\pipe\\", 0, &h) == IPC_ERR_BAD_ENDPOINT);
#endif
    endpoint(ep, sizeof ep);
    CHECK(ipc_connect(ep, 0, &h) == IPC_ERR_NO_SERVER && h == NULL);
    CHECK(ipc_error_string(IPC_ERR_IN_USE)[0] && ipc_error_string((IpcError)99)[0]);
}

/* ------------------------------------------------------------ one server */

static void test_second_server(void)
{
    char ep[IPC_ENDPOINT_MAX];
    endpoint(ep, sizeof ep);
    IpcServer *s1 = NULL, *s2 = (IpcServer *)(void *)&s2;
    CHECK(ipc_server_open(ep, &g_me, &s1) == IPC_OK && s1);
    if (!s1) return;
    CHECK(ipc_server_open(ep, &g_me, &s2) == IPC_ERR_IN_USE && s2 == NULL);
    /* the first still serves */
    IpcHandle cl, sv;
    CHECK(pair(s1, ep, &cl, &sv));
    CHECK(ipc_server_open(ep, &g_me, &s2) == IPC_ERR_IN_USE && s2 == NULL); /* busy too */
    ipc_handle_close(cl);
    ipc_handle_close(sv);
    ipc_server_close(s1);
    /* gone: the name is free again */
    CHECK(ipc_server_open(ep, &g_me, &s2) == IPC_OK && s2);
    ipc_server_close(s2);
}

/* ------------------------------------------------------- one client at once */

static void test_one_client(void)
{
    char ep[IPC_ENDPOINT_MAX];
    endpoint(ep, sizeof ep);
    IpcServer *s = NULL;
    CHECK(ipc_server_open(ep, &g_me, &s) == IPC_OK);
    if (!s) return;
    IpcHandle c1, h1;
    CHECK(pair(s, ep, &c1, &h1));

    /* the peer check */
    OsUser peer, zero;
    memset(&zero, 0, sizeof zero);
    CHECK(ipc_peer_is_user(h1, &g_me, &peer) && os_user_same(&peer, &g_me));
#ifdef _WIN32
    CHECK(os_user_process(&peer) != 0 && os_user_pid(&peer) != 0);
    CHECK(os_user_integrity(&peer) == os_user_integrity(&g_me));
    os_user_release(&peer);
    CHECK(os_user_process(&peer) == 0);
#endif
    CHECK(!ipc_peer_is_user(h1, &zero, &peer) && !os_user_same(&peer, &peer)); /* fails closed, cleared */
    CHECK(ipc_peer_is_user(h1, &g_me, NULL));

    /* a second client is not served while the first is */
    IpcHandle c2 = NULL, h2 = NULL;
    IpcError e = ipc_connect(ep, 0, &c2);
#ifdef _WIN32
    CHECK(e == IPC_ERR_NO_SERVER && c2 == NULL); /* one instance: pipe busy */
#else
    CHECK(e == IPC_OK || e == IPC_ERR_NO_SERVER); /* the backlog may take it */
#endif
    CHECK(!ipc_server_accept(s, 50, &h2) && h2 == NULL);
    ipc_handle_close(h1);
    ipc_handle_close(c1);
    if (c2) { /* POSIX: queued in the backlog, served next */
        CHECK(ipc_server_accept(s, 2000, &h2));
        ipc_handle_close(h2);
        ipc_handle_close(c2);
    }
    /* the next client is served */
    IpcHandle c3 = NULL, h3 = NULL;
    for (int i = 0; i < 200 && ipc_connect(ep, 0, &c3) != IPC_OK; i++) os_sleep_ms(5);
    CHECK(c3 != NULL);
    CHECK(ipc_server_accept(s, 2000, &h3));
    CHECK(ipc_peer_is_user(h3, &g_me, NULL));
    ipc_handle_close(h3);
    ipc_handle_close(c3);

    /* IPC_CONNECT_PRIVILEGED_SERVER: refuses this test's server unless it runs
     * elevated (Windows); does nothing on POSIX */
    IpcHandle c4 = NULL, h4 = NULL;
    e = ipc_connect(ep, IPC_CONNECT_PRIVILEGED_SERVER, &c4);
#ifdef _WIN32
    if (os_user_integrity(&g_me) >= 0x3000u) CHECK(e == IPC_OK);
    else CHECK(e == IPC_ERR_NOT_PRIVILEGED && c4 == NULL);
#else
    CHECK(e == IPC_OK);
#endif
    ipc_handle_close(c4);
    /* after a client that came and went (the server may still be handed its
     * dead connection), the server serves the next */
    if (ipc_server_accept(s, 200, &h4)) ipc_handle_close(h4);
    IpcHandle c5 = NULL, h5 = NULL;
    for (int i = 0; i < 200 && ipc_connect(ep, 0, &c5) != IPC_OK; i++) os_sleep_ms(5);
    CHECK(c5 != NULL);
    CHECK(ipc_server_accept(s, 2000, &h5));
    ipc_handle_close(h5);
    ipc_handle_close(c5);
    ipc_server_close(s);
}

/* -------------------------------------------------------- partial records */

static void test_partial(void)
{
    char ep[IPC_ENDPOINT_MAX];
    endpoint(ep, sizeof ep);
    IpcServer *s = NULL;
    CHECK(ipc_server_open(ep, &g_me, &s) == IPC_OK);
    if (!s) return;
    IpcConn cl, sv;
    CHECK(conn_pair(s, ep, &cl, &sv, IPC_QUEUE_MIN));
    const RecordHeader *r;
    uint8_t buf[64];

    /* a header cut in two, then the rest with a whole record and part of a third */
    make_rec(buf, 16, 100);
    CHECK(raw_write(cl.ch, buf, 5));
    ipc_conn_fill(&sv);
    CHECK(ipc_conn_wait(&sv, 50, false, NULL));
    ipc_conn_fill(&sv);
    CHECK(ipc_conn_next(&sv, &r) == IPC_REC_AGAIN);
    CHECK(raw_write(cl.ch, buf + 5, 11));
    make_rec(buf, 24, 200);
    make_rec(buf + 24, 32, 300);
    CHECK(raw_write(cl.ch, buf, 24 + 3));
    CHECK(next_rec(&sv, &r) == IPC_REC_OK && rec_ok(r, 16, 100));
    CHECK(next_rec(&sv, &r) == IPC_REC_OK && rec_ok(r, 24, 200));
    CHECK(ipc_conn_recv(&sv, 20, &r) == IPC_REC_AGAIN);
    CHECK(raw_write(cl.ch, buf + 27, 29));
    CHECK(next_rec(&sv, &r) == IPC_REC_OK && rec_ok(r, 32, 300));

    /* the largest record, far over the channel's buffers, arrives whole */
    static uint8_t big[RECORD_SIZE_MAX];
    make_rec(big, RECORD_SIZE_MAX, 7);
    CHECK(ipc_conn_send(&cl, big));
    bool got = false;
    for (int i = 0; i < 2000 && !got; i++) {
        CHECK(ipc_conn_flush(&cl));
        IpcRecStatus st = ipc_conn_recv(&sv, 1, &r);
        if (st == IPC_REC_OK) { CHECK(rec_ok(r, RECORD_SIZE_MAX, 7)); got = true; }
        else CHECK(st == IPC_REC_AGAIN);
    }
    CHECK(got && ipc_conn_out_used(&cl) == 0);

    /* a framing violation: size not a multiple of 8 */
    RecordHeader bad = { 12, 1, 0 };
    CHECK(raw_write(cl.ch, &bad, sizeof bad));
    CHECK(next_rec(&sv, &r) == IPC_REC_BAD);
    ipc_conn_close(&cl);
    ipc_conn_close(&sv);
    ipc_server_close(s);
}

/* ----------------------------------------------------------- a full queue */

#define FULL_REC 8192u

static void test_full_queue(void)
{
    char ep[IPC_ENDPOINT_MAX];
    endpoint(ep, sizeof ep);
    IpcServer *s = NULL;
    CHECK(ipc_server_open(ep, &g_me, &s) == IPC_OK);
    if (!s) return;
    IpcConn cl, sv;
    CHECK(conn_pair(s, ep, &cl, &sv, 1000)); /* clamped up to IPC_QUEUE_MIN */
    CHECK(cl.out_cap == IPC_QUEUE_MIN);
    static uint8_t rec[FULL_REC];
    uint32_t sent = 0;
    /* the server reads nothing: the channel fills, then the queue */
    for (;;) {
        make_rec(rec, FULL_REC, sent * 4096u);
        size_t used = ipc_conn_out_used(&cl);
        if (!ipc_conn_send(&cl, rec)) {
            CHECK(ipc_conn_out_used(&cl) == used); /* nothing appended */
            CHECK(ipc_conn_out_free(&cl) < FULL_REC);
            break;
        }
        sent++;
        if (sent > 10000) break;
    }
    CHECK(sent >= IPC_QUEUE_MIN / FULL_REC && sent < 10000);
    CHECK(ipc_conn_flush(&cl)); /* full is not broken */
    CHECK(ipc_conn_wait(&cl, 0, true, NULL));

    /* the server reads; everything arrives, in order */
    uint32_t got = 0;
    bool order = true;
    for (int i = 0; i < 20000 && (got < sent || ipc_conn_out_used(&cl)); i++) {
        CHECK(ipc_conn_flush(&cl));
        ipc_conn_wait(&sv, 1, false, NULL);
        ipc_conn_fill(&sv);
        const RecordHeader *r;
        while (ipc_conn_next(&sv, &r) == IPC_REC_OK) {
            if (!rec_ok(r, FULL_REC, got * 4096u)) order = false;
            got++;
        }
    }
    CHECK(got == sent && order && ipc_conn_out_used(&cl) == 0);
    /* and the queue takes records again */
    make_rec(rec, FULL_REC, 1);
    CHECK(ipc_conn_send_blocking(&cl, rec, 2000));
    const RecordHeader *r;
    CHECK(next_rec(&sv, &r) == IPC_REC_OK && rec_ok(r, FULL_REC, 1));
    ipc_conn_close(&cl);
    ipc_conn_close(&sv);
    ipc_server_close(s);
}

/* ------------------------------------------------------------- peer close */

static void test_peer_close(void)
{
    char ep[IPC_ENDPOINT_MAX];
    endpoint(ep, sizeof ep);
    IpcServer *s = NULL;
    CHECK(ipc_server_open(ep, &g_me, &s) == IPC_OK);
    if (!s) return;
    IpcConn cl, sv;
    const RecordHeader *r;
    uint8_t buf[64];

    /* the client writes and goes: the server reads what was sent, then the end */
    CHECK(conn_pair(s, ep, &cl, &sv, IPC_QUEUE_MIN));
    make_rec(buf, 16, 1);
    CHECK(ipc_conn_send_blocking(&cl, buf, 2000));
    make_rec(buf, 40, 2);
    CHECK(ipc_conn_send_blocking(&cl, buf, 2000));
    ipc_conn_close(&cl);
    CHECK(next_rec(&sv, &r) == IPC_REC_OK && rec_ok(r, 16, 1));
    CHECK(next_rec(&sv, &r) == IPC_REC_OK && rec_ok(r, 40, 2));
    CHECK(next_rec(&sv, &r) == IPC_REC_EOF);
    CHECK(sv.eof);
    CHECK(ipc_conn_wait(&sv, 1000, false, NULL)); /* the end does not block */
    bool broke = false;
    for (int i = 0; i < 100 && !broke; i++) {
        make_rec(buf, 16, 3);
        if (!ipc_conn_send_blocking(&sv, buf, 100)) broke = true;
    }
    CHECK(broke);
    ipc_conn_close(&sv);

    /* the server goes: the client sees the end, and its writes fail */
    CHECK(conn_pair(s, ep, &cl, &sv, IPC_QUEUE_MIN));
    ipc_conn_close(&sv);
    CHECK(next_rec(&cl, &r) == IPC_REC_EOF);
    broke = false;
    for (int i = 0; i < 100 && !broke; i++) {
        make_rec(buf, 16, 4);
        if (!ipc_conn_send_blocking(&cl, buf, 100)) broke = true;
    }
    CHECK(broke);
    ipc_conn_close(&cl);

    /* and the server serves the next client */
    CHECK(conn_pair(s, ep, &cl, &sv, IPC_QUEUE_MIN));
    make_rec(buf, 16, 5);
    CHECK(ipc_conn_send_blocking(&sv, buf, 2000));
    CHECK(next_rec(&cl, &r) == IPC_REC_OK && rec_ok(r, 16, 5));
    ipc_conn_close(&cl);
    ipc_conn_close(&sv);
    ipc_server_close(s);
}

/* ------------------------------------------------------------------ waker */

static void *wake_later(void *arg)
{
    os_sleep_ms(50);
    ipc_waker_wake((IpcWaker *)arg);
    return NULL;
}

static void test_waker(void)
{
    IpcWaker *w = ipc_waker_create();
    CHECK(w != NULL);
    if (!w) return;
    CHECK(!ipc_waker_wait(w, 0));
    ipc_waker_wake(w);
    ipc_waker_wake(w); /* wakes do not count */
    CHECK(ipc_waker_wait(w, 0));
    CHECK(!ipc_waker_wait(w, 0));
    OsThread t;
    CHECK(os_thread_start(&t, wake_later, w));
    CHECK(ipc_waker_wait(w, -1));
    os_thread_join(&t);

    char ep[IPC_ENDPOINT_MAX];
    endpoint(ep, sizeof ep);
    IpcServer *s = NULL;
    CHECK(ipc_server_open(ep, &g_me, &s) == IPC_OK);
    if (s) {
        IpcConn cl, sv;
        CHECK(conn_pair(s, ep, &cl, &sv, IPC_QUEUE_MIN));
        /* a wake ends a connection's wait, and is consumed */
        ipc_waker_wake(w);
        uint64_t t0 = os_mono_ms();
        CHECK(ipc_conn_wait(&cl, 5000, false, w));
        CHECK(os_mono_ms() - t0 < 2000);
        CHECK(!ipc_waker_wait(w, 0));
        /* nothing at all: the wait times out */
        t0 = os_mono_ms();
        CHECK(ipc_conn_wait(&cl, 60, false, w));
        CHECK(os_mono_ms() - t0 >= 40);
        /* from another thread, during the wait */
        CHECK(os_thread_start(&t, wake_later, w));
        t0 = os_mono_ms();
        CHECK(ipc_conn_wait(&cl, 5000, false, w));
        CHECK(os_mono_ms() - t0 < 2000);
        os_thread_join(&t);
        /* input ends it too */
        uint8_t buf[16];
        make_rec(buf, 16, 9);
        CHECK(ipc_conn_send_blocking(&sv, buf, 2000));
        t0 = os_mono_ms();
        CHECK(ipc_conn_wait(&cl, 5000, false, w));
        CHECK(os_mono_ms() - t0 < 2000);
        const RecordHeader *r;
        CHECK(next_rec(&cl, &r) == IPC_REC_OK && rec_ok(r, 16, 9));
        ipc_conn_close(&cl);
        ipc_conn_close(&sv);
        ipc_server_close(s);
    }
    ipc_waker_destroy(w);
    ipc_waker_destroy(NULL);
}

int test_transport(void)
{
    failures = 0;
    test_user();
    test_endpoints();
    test_second_server();
    test_one_client();
    test_partial();
    test_full_queue();
    test_peer_close();
    test_waker();
    ipc_handle_close(NULL);
    ipc_server_close(NULL);
#ifndef _WIN32
    /* the sockets are gone with their servers; the lock files stay */
    for (int i = 0; g_dir[0] && i < g_next; i++) {
        char p[600];
        snprintf(p, sizeof p, "%s/s%d.sock.lock", g_dir, i);
        os_remove_file(p);
        snprintf(p, sizeof p, "%s/s%d.sock", g_dir, i);
        os_remove_file(p);
    }
    if (g_dir[0]) os_remove_dir(g_dir);
#endif
    if (failures) fprintf(stderr, "test_transport: %d check(s) failed\n", failures);
    return failures;
}
