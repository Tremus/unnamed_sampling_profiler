#include "ui/source_cache.h"

#include <pthread.h>
#include <stdbool.h>
#include <string.h>
#include <time.h>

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

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv = PTHREAD_COND_INITIALIZER;
static Slot            g_slot[SLOTS];
static uint64_t        g_tick;
static bool            g_started;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* The worker owns a slot's path and file while it is S_LOADING; the UI thread
 * never touches a loading slot, so the read itself runs outside the lock. */
static void *worker(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_mu);
    for (;;) {
        Slot *s = NULL;
        for (int i = 0; i < SLOTS; i++)
            if (g_slot[i].state == S_LOADING) { s = &g_slot[i]; break; }
        if (!s) { pthread_cond_wait(&g_cv, &g_mu); continue; }
        char path[SRC_MAX_PATH];
        memcpy(path, s->path, sizeof path);
        pthread_mutex_unlock(&g_mu);
        SourceFile f;
        SourceStatus st = source_file_read(path, &f);
        pthread_mutex_lock(&g_mu);
        s->file = f;
        s->status = st;
        s->done_ms = now_ms();
        s->state = st == SRC_OK ? S_READY : S_FAILED;   /* last: the UI reads it */
    }
    return NULL;
}

static void start_worker_locked(void)
{
    if (g_started) return;
    pthread_t t;
    if (pthread_create(&t, NULL, worker, NULL) == 0) {
        pthread_detach(t);
        g_started = true;
    }
}

SourceCacheState source_cache_get(const char *path, const SourceFile **file, SourceStatus *status)
{
    *file = NULL;
    *status = SRC_OK;
    SourceStatus pc = source_path_check(path);
    if (pc != SRC_OK) { *status = pc; return SRC_CACHE_FAILED; }
    uint64_t now = now_ms();
    pthread_mutex_lock(&g_mu);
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
                pthread_cond_signal(&g_cv);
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
            } else pthread_cond_signal(&g_cv);
        }
    }
    pthread_mutex_unlock(&g_mu);
    return r;
}

void source_cache_clear(void)
{
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < SLOTS; i++) {
        if (g_slot[i].state == S_LOADING) continue;
        source_file_free(&g_slot[i].file);
        memset(&g_slot[i], 0, sizeof g_slot[i]);
    }
    pthread_mutex_unlock(&g_mu);
}
