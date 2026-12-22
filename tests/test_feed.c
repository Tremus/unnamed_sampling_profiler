/* The feed (src/ui/feed.c): a late helper is picked up after a failed
 * connect, the writer outlives a missing helper, and a dying helper is reported. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_proc.h"
#include "base/os_thread.h"
#include "session/session.h"
#include "symbols/symbols.h"
#include "ui/feed.h"

#ifndef HELPER_PATH
#define HELPER_PATH "profiler-helper"
#endif

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static bool wait_state(Feed *f, FeedState want, int ms)
{
    for (int i = 0; i < ms / 10; i++) {
        if (feed_state(f) == want) return true;
        os_sleep_ms(10);
    }
    return feed_state(f) == want;
}

static bool open_session(Session *s, Symbols **sym)
{
    *sym = symbols_create(NULL, NULL);
    SessionEnv env;
    memset(&env, 0, sizeof env);
    env.symbols = *sym;
    env.capture_id = 1;
    return *sym && session_init(s, (size_t)256 << 20, &env);
}

int test_feed(void)
{
    int failures = 0;
    Session *s = calloc(1, sizeof *s);
    Symbols *sym = NULL;
    CHECK(s && open_session(s, &sym));
    if (failures) return failures;
    Feed *f = feed_create(s, NULL, NULL);
    CHECK(f != NULL);

    /* no helper: reported, and the writer keeps serving the session */
#ifdef _WIN32
    CHECK(feed_connect(f, "\\\\.\\pipe\\profiler-test-nonexistent"));
#else
    CHECK(feed_connect(f, "/nonexistent/profiler.sock"));
#endif
    CHECK(wait_state(f, FEED_NO_HELPER, 8000));
    CHECK(feed_done(f));
    char msg[256];
    feed_message(f, msg, sizeof msg);
    CHECK(strstr(msg, "No capture helper") != NULL);
    uint32_t epoch = session_request_clear(s);
    (void)epoch;
    for (int i = 0; i < 200 && session_epoch(s) == 0; i++) os_sleep_ms(10);
    CHECK(session_epoch(s) == 1);

    /* a helper started later is picked up by the same feed */
    CHECK(feed_start_fake(f, HELPER_PATH, 1000));
    CHECK(wait_state(f, FEED_STOPPED, 15000));
    CHECK(feed_done(f));
    SessionSnapshot snap;
    session_snapshot(s, &snap);
    CHECK(snap.cpu_samples == 190);
    feed_destroy(f);

    session_release(s);
    sym->ops->destroy(sym);
    free(s);

    /* a helper that dies at once: no stream, reported as such */
    s = calloc(1, sizeof *s);
    CHECK(s && open_session(s, &sym));
    if (failures) return failures;
    f = feed_create(s, NULL, NULL);
#ifdef _WIN32
    char quick[600]; /* a program that ends at once whatever it is given */
    CHECK(os_getenv("SystemRoot", quick, sizeof quick) == OS_OK);
    strncat(quick, "\\System32\\hostname.exe", sizeof quick - strlen(quick) - 1);
#else
    const char *quick = "/usr/bin/false";
#endif
    CHECK(feed_start_fake(f, quick, 1000));
    for (int i = 0; i < 800 && !feed_done(f); i++) os_sleep_ms(10);
    CHECK(feed_done(f) && feed_state(f) != FEED_STOPPED);
    feed_destroy(f);
    session_release(s);
    sym->ops->destroy(sym);
    free(s);
    return failures;
}
