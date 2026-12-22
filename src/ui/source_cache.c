#include "ui/source_cache.h"

#include <stdbool.h>
#include <string.h>

#include "base/os_thread.h"
#include "base/os_time.h"

enum { SLOTS = 4, RETRY_MS = 2000 };

typedef enum { S_EMPTY, S_LOADING, S_READY, S_FAILED } SlotState;

typedef struct {
    SlotState    state;
    char         path[SRC_MAX_PATH];
    SourceFile   file;
    SourceStatus status;
    uint64_t     used;     /* tick of the last get */
    uint64_t     done_ms;  /* when a failure was recorded */
} Slot;

/* There is no static initialiser for an OsMutex: the first call makes both (os_once). */
static OsOnce   g_once = OS_ONCE_INIT;
static OsMutex  g_mu;
static OsCond   g_cv;
static bool     g_sync_ok;
static Slot     g_slot[SLOTS];
static uint64_t g_tick;
static bool     g_started;

static void sync_init(void)
{
    g_sync_ok = os_mutex_init(&g_mu);
    if (g_sync_ok && !os_cond_init(&g_cv)) {
        os_mutex_destroy(&g_mu);
        g_sync_ok = false;
    }
}

/* The worker owns a slot's path and file while it is S_LOADING; the UI thread
 * never touches a loading slot, so the read itself runs outside the lock. */
static void *worker(void *arg)
{
    (void)arg;
    os_mutex_lock(&g_mu);
    for (;;) {
        Slot *s = NULL;
        for (int i = 0; i < SLOTS; i++)
            if (g_slot[i].state == S_LOADING) { s = &g_slot[i]; break; }
        if (!s) { os_cond_wait(&g_cv, &g_mu); continue; }
        char path[SRC_MAX_PATH];
        memcpy(path, s->path, sizeof path);
        os_mutex_unlock(&g_mu);
        SourceFile f;
        SourceStatus st = source_file_read(path, &f);
        os_mutex_lock(&g_mu);
        s->file = f;
        s->status = st;
        s->done_ms = os_mono_ms();
        s->state = st == SRC_OK ? S_READY : S_FAILED;   /* last: the UI reads it */
    }
    return NULL;
}

static void start_worker_locked(void)
{
    if (g_started) return;
    OsThread t;
    if (os_thread_start(&t, worker, NULL)) {
        os_thread_detach(&t);
        g_started = true;
    }
}

SourceCacheState source_cache_get(const char *path, const SourceFile **file, SourceStatus *status)
{
    *file = NULL;
    *status = SRC_OK;
    SourceStatus pc = source_path_check(path);
    if (pc != SRC_OK) { *status = pc; return SRC_CACHE_FAILED; }
    os_once(&g_once, sync_init);
    if (!g_sync_ok) { *status = SRC_IO; return SRC_CACHE_FAILED; }
    uint64_t now = os_mono_ms();
    os_mutex_lock(&g_mu);
    g_tick++;
    Slot *hit = NULL;
    for (int i = 0; i < SLOTS; i++)
        if (g_slot[i].state != S_EMPTY && strcmp(g_slot[i].path, path) == 0) { hit = &g_slot[i]; break; }
    SourceCacheState r = SRC_CACHE_LOADING;
    if (hit) {
        hit->used = g_tick;
        if (hit->state == S_READY) { *file = &hit->file; r = SRC_CACHE_READY; }
        else if (hit->state == S_FAILED) {
            if (now - hit->done_ms >= RETRY_MS) {
                hit->state = S_LOADING;
                start_worker_locked();
                os_cond_signal(&g_cv);
            } else { *status = hit->status; r = SRC_CACHE_FAILED; }
        }
    } else {
        /* an empty slot, else the least recently used one that is not loading */
        Slot *v = NULL;
        for (int i = 0; i < SLOTS; i++) {
            Slot *c = &g_slot[i];
            if (c->state == S_LOADING) continue;
            if (c->state == S_EMPTY) { v = c; break; }
            if (!v || c->used < v->used) v = c;
        }
        if (v) {
            source_file_free(&v->file);
            memset(v->path, 0, sizeof v->path);
            strncpy(v->path, path, sizeof v->path - 1);
            v->used = g_tick;
            v->status = SRC_OK;
            v->state = S_LOADING;
            start_worker_locked();
            if (!g_started) {   /* no thread could start: say so rather than wait for ever */
                memset(v, 0, sizeof *v);
                *status = SRC_IO;
                r = SRC_CACHE_FAILED;
            } else os_cond_signal(&g_cv);
        }
    }
    os_mutex_unlock(&g_mu);
    return r;
}

void source_cache_clear(void)
{
    os_once(&g_once, sync_init);
    if (!g_sync_ok) return;
    os_mutex_lock(&g_mu);
    for (int i = 0; i < SLOTS; i++) {
        if (g_slot[i].state == S_LOADING) continue;
        source_file_free(&g_slot[i].file);
        memset(&g_slot[i], 0, sizeof g_slot[i]);
    }
    os_mutex_unlock(&g_mu);
}
