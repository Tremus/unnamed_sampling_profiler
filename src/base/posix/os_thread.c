#include "posix_priv.h"

#include <pthread.h>
#include <sched.h>
#include <string.h>
#include <time.h>

#include "base/atomic.h"
#include "base/os_thread.h"

/* The opaque storage must hold the real types and be aligned for them. */
#define OS_STATIC_ASSERT(name, cond) typedef char os_assert_##name[(cond) ? 1 : -1]
OS_STATIC_ASSERT(mutex_size, sizeof(pthread_mutex_t) <= sizeof(OsMutex));
OS_STATIC_ASSERT(cond_size, sizeof(pthread_cond_t) <= sizeof(OsCond));
OS_STATIC_ASSERT(thread_size, sizeof(pthread_t) <= sizeof(uintptr_t));
struct mutex_probe { char c; pthread_mutex_t m; };
struct cond_probe { char c; pthread_cond_t m; };
OS_STATIC_ASSERT(mutex_align, offsetof(struct mutex_probe, m) <= sizeof(uint64_t));
OS_STATIC_ASSERT(cond_align, offsetof(struct cond_probe, m) <= sizeof(uint64_t));

static pthread_mutex_t *mu(OsMutex *m) { return (pthread_mutex_t *)(void *)m->u.b; }
static pthread_cond_t  *cv(OsCond *c)  { return (pthread_cond_t *)(void *)c->u.b; }

/* pthread_t is a pointer on macOS and an integer on glibc: copy the bytes. */
bool os_thread_start(OsThread *t, OsThreadFn fn, void *arg)
{
    pthread_t th;
    t->h = 0;
    if (pthread_create(&th, NULL, fn, arg) != 0) return false;
    memcpy(&t->h, &th, sizeof th);
    return true;
}

static pthread_t thread_of(const OsThread *t)
{
    pthread_t th;
    memcpy(&th, &t->h, sizeof th);
    return th;
}

void os_thread_join(OsThread *t)
{
    pthread_join(thread_of(t), NULL);
    t->h = 0;
}

void os_thread_detach(OsThread *t)
{
    pthread_detach(thread_of(t));
    t->h = 0;
}

bool os_mutex_init(OsMutex *m)   { return pthread_mutex_init(mu(m), NULL) == 0; }
void os_mutex_destroy(OsMutex *m) { pthread_mutex_destroy(mu(m)); }
void os_mutex_lock(OsMutex *m)   { pthread_mutex_lock(mu(m)); }
void os_mutex_unlock(OsMutex *m) { pthread_mutex_unlock(mu(m)); }

bool os_cond_init(OsCond *c)     { return pthread_cond_init(cv(c), NULL) == 0; }
void os_cond_destroy(OsCond *c)  { pthread_cond_destroy(cv(c)); }
void os_cond_wait(OsCond *c, OsMutex *m) { pthread_cond_wait(cv(c), mu(m)); }
void os_cond_signal(OsCond *c)   { pthread_cond_signal(cv(c)); }
void os_cond_broadcast(OsCond *c) { pthread_cond_broadcast(cv(c)); }

/* os_once: state 0 not run, 1 running, 2 done. One pair of process-wide
 * statics serialises the slow path; the fast path is one acquire load. */
#define ONCE_RUNNING ((void *)(uintptr_t)1)
#define ONCE_DONE    ((void *)(uintptr_t)2)

static pthread_mutex_t g_once_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_once_cv = PTHREAD_COND_INITIALIZER;

void os_once(OsOnce *o, void (*fn)(void))
{
    void **state = (void **)&o->state;
    if (atomic_load_acquire_ptr(state) == ONCE_DONE) return;
    pthread_mutex_lock(&g_once_mu);
    while (atomic_load_acquire_ptr(state) == ONCE_RUNNING) pthread_cond_wait(&g_once_cv, &g_once_mu);
    if (atomic_load_acquire_ptr(state) == ONCE_DONE) { pthread_mutex_unlock(&g_once_mu); return; }
    atomic_store_release_ptr(state, ONCE_RUNNING);
    pthread_mutex_unlock(&g_once_mu);
    fn();
    pthread_mutex_lock(&g_once_mu);
    atomic_store_release_ptr(state, ONCE_DONE);
    pthread_cond_broadcast(&g_once_cv);
    pthread_mutex_unlock(&g_once_mu);
}

/* nanosleep restarted with the remaining time on a signal; every caller used
 * whole milliseconds. */
void os_sleep_ms(uint32_t ms)
{
    struct timespec ts, rem;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &rem) != 0 && errno == EINTR) ts = rem;
}

void os_yield(void) { sched_yield(); }
