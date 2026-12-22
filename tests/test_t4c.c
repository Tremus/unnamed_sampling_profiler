#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#else
#define _GNU_SOURCE
#endif
/* The attach picker's filter, the process list's order, and the notices
 * computed from a session (the fake stream's lost events and target exit). */
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#define strcasecmp _stricmp   /* the MSVCRT name; strings.h and unistd.h are POSIX */
#else
#include <strings.h>
#include <unistd.h>
#endif

#include "capture/backend.h"
#include "capture/events.h"
#include "capture/proclist.h"
#include "capture/fake/fake_backend.h"
#include "session/session.h"
#include "symbols/symbols.h"
#include "ui/attach_list.h"
#include "ui/notices.h"

/* The fake backend only checks that LaunchSpec.user is set. */
static const OsUser zero_user;
#ifdef _WIN32
uint32_t t4c_parent_pid(void); /* test_t4c_win.c */
uint32_t t4c_self_pid(void);
#endif

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static SymModule t4c_add_module(Symbols *s, const SymModuleDesc *d)
{
    (void)s;
    (void)d;
    return 1;
}
static const SymbolsOps t4c_ops = { .add_module = t4c_add_module };

/* The fake stream through a session: a lost-events record and the target's exit. */
static int notices_from_session(void)
{
    int failures = 0;
    static Session sess;
    static unsigned char buf[RECORD_SIZE_MAX];
    Symbols syms;
    memset(&syms, 0, sizeof syms);
    syms.ops = &t4c_ops;
    SessionEnv env;
    memset(&env, 0, sizeof env);
    env.symbols = &syms;
    env.capture_id = 1;
    CHECK(session_init(&sess, (size_t)256 << 20, &env));
    BackendStatus st;
    Backend *b = backend_create_fake(&st);
    CHECK(b != NULL);
    if (!b) return failures;
    static const char *argv[] = { "/fake/bin/target", NULL };
    static const char *envp[] = { NULL };
    CaptureConfig cfg = { 1000, CAPTURE_WAIT_STACKS | CAPTURE_FOLLOW_CHILDREN, NULL };
    LaunchSpec ls = { "/fake/bin/target", argv, envp, "/", &zero_user };
    uint32_t pid = 0;
    CHECK(b->ops->launch(b, &cfg, &ls, &pid) == BACKEND_OK);
    SessionSnapshot snap;
    Notice n[NOTICES_MAX];
    session_snapshot(&sess, &snap);
    CHECK(notices_collect(&sess, &snap, n, NOTICES_MAX) == 0); /* nothing yet */
    for (int poll = 0; poll < 400; poll++) {
        size_t len = 0;
        if (b->ops->poll(b, buf, sizeof buf, &len, 1) != BACKEND_OK) break;
        for (size_t off = 0; off < len;) {
            const RecordHeader *h = (const RecordHeader *)(const void *)(buf + off);
            CHECK(session_ingest(&sess, h));
            off += h->size;
        }
        session_publish(&sess);
    }
    session_snapshot(&sess, &snap);
    uint32_t k = notices_collect(&sess, &snap, n, NOTICES_MAX);
    bool exited = false, lost = false;
    for (uint32_t i = 0; i < k; i++) {
        if (strstr(n[i].text, "target exited")) exited = true;
        if (strstr(n[i].text, "7 events lost")) lost = true;
    }
    CHECK(exited && lost);
    b->ops->destroy(b);
    session_release(&sess);

    /* LOST_STACK has its own line and is not a kernel loss */
    CHECK(session_init(&sess, (size_t)256 << 20, &env));
    EventCaptureStarted ls_st;
    memset(&ls_st, 0, sizeof ls_st);
    ls_st.h.size = sizeof ls_st;
    ls_st.h.type = EVENT_CAPTURE_STARTED;
    ls_st.time_ns = 1000;
    ls_st.pid = 7;
    ls_st.rate_hz = 1000;
    ls_st.mode = CAPTURE_LAUNCHED;
    CHECK(session_ingest(&sess, &ls_st.h));
    EventLost ls_lost;
    memset(&ls_lost, 0, sizeof ls_lost);
    ls_lost.h.size = sizeof ls_lost;
    ls_lost.h.type = EVENT_LOST;
    ls_lost.time_ns = 2000;
    ls_lost.count = 5;
    ls_lost.cpu = UINT32_MAX;
    ls_lost.flags = LOST_STACK | LOST_COUNT_KNOWN;
    CHECK(session_ingest(&sess, &ls_lost.h));
    session_publish(&sess);
    session_snapshot(&sess, &snap);
    k = notices_collect(&sess, &snap, n, NOTICES_MAX);
    CHECK(k == 1 && strcmp(n[0].text, "5 samples dropped: their user stack did not arrive.") == 0);
    session_release(&sess);
    return failures;
}

/* Is needle in hay, ASCII case ignored (strcasestr, which MSVCRT lacks). */
static bool contains_ci(const char *hay, const char *needle)
{
    for (size_t i = 0; hay[i]; i++) {
        size_t j = 0;
        while (needle[j] && tolower((unsigned char)hay[i + j]) == tolower((unsigned char)needle[j])) j++;
        if (!needle[j]) return true;
    }
    return false;
}

int test_t4c(void)
{
    int failures = 0;
    static ProcEntry list[64];
    uint32_t idx[64];
    uint32_t n = proclist_fixed(list, 64);
    CHECK(n > 10);
    for (uint32_t i = 1; i < n; i++) CHECK(strcasecmp(list[i - 1].name, list[i].name) <= 0);

    CHECK(attach_filter(list, n, "", idx, 64) == n);
    CHECK(attach_filter(list, n, NULL, idx, 64) == n);
    uint32_t k = attach_filter(list, n, "code", idx, 64); /* Code, Code Helper x2, Xcode */
    CHECK(k == 4);
    for (uint32_t i = 0; i < k; i++) CHECK(contains_ci(list[idx[i]].name, "code"));
    CHECK(attach_filter(list, n, "CODE HELPER", idx, 64) == 2);
    CHECK(attach_filter(list, n, "no such process", idx, 64) == 0);
    k = attach_filter(list, n, "1130", idx, 64); /* by pid */
    CHECK(k == 1 && list[idx[0]].pid == 1130);
    CHECK(attach_filter(list, n, "code", idx, 2) == 2); /* cap */

#ifdef __APPLE__
    { /* the real list: this user's processes, never this one, sorted */
        static ProcEntry real[ 4096 ];
        uint32_t m = proclist_read(real, 4096);
        CHECK(m > 0);
        for (uint32_t i = 0; i < m; i++) {
            CHECK(real[i].name[0] != 0 && real[i].pid != (uint32_t)getpid());
            if (i) CHECK(strcasecmp(real[i - 1].name, real[i].name) <= 0);
        }
    }
#endif
    failures += notices_from_session();
#ifdef _WIN32
    {   /* the parent shell is listed, this process is not */
        static ProcEntry all[4096];
        uint32_t m = proclist_read(all, 4096);
        uint32_t ppid = t4c_parent_pid(); /* 0: parent gone or not listable */
        bool parent = false, self = false;
        for (uint32_t i = 0; i < m; i++) {
            parent = parent || all[i].pid == ppid;
            self = self || all[i].pid == t4c_self_pid();
        }
        CHECK(m > 0);
        CHECK(!self);
        CHECK(parent || ppid == 0);
    }
#else
    {   /* a long-lived process of the user's must be listed (the list is not cut short) */
        static ProcEntry all[4096];
        uint32_t m = proclist_read(all, 4096);
        bool parent = false;
        for (uint32_t i = 0; i < m; i++) parent = parent || all[i].pid == (uint32_t)getppid();
        CHECK(parent || getppid() <= 1 || m == 0);
    }
#endif
    Notice x;
    CHECK(notice_command_failed("attach to process 5", NULL, BACKEND_OK, &x) == 0);
    CHECK(notice_command_failed("attach to process 5", NULL, BACKEND_ERR_PERMISSION, &x) == 1);
    CHECK(x.severity == NOTICE_ERROR && strstr(x.text, "attach to process 5") && strstr(x.text, "your own processes"));
    CHECK(notice_command_failed("pause", "no capture is running", BACKEND_ERR_STATE, &x) == 1 && strstr(x.text, "no capture is running"));
    return failures;
}
