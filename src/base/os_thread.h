#ifndef BASE_OS_THREAD_H
#define BASE_OS_THREAD_H

#include <stdbool.h>
#include <stdint.h>

/* Threads, locks and sleeping. pthreads on POSIX
 * (src/base/posix/os_thread.c), SRWLOCK and CONDITION_VARIABLE on Windows
 * (src/base/win32/os_thread.c).
 *
 * Every function may be called from any thread. Init functions return false
 * when the system refuses; lock, unlock, wait, signal and join cannot fail in
 * correct use (misuse, such as unlocking a mutex the thread does not hold, is
 * undefined as with pthreads). An initialised OsMutex or OsCond must not be
 * moved or copied; destroy it only when no thread uses it.
 *
 * Mutexes are not recursive. Condition waits can wake spuriously: wait in a
 * loop on the predicate, as with pthread_cond_wait. */

/* A thread's entry point. The return value is ignored (it exists so the
 * POSIX implementation can pass the function straight to pthread_create). */
typedef void *(*OsThreadFn)(void *arg);

/* pthread_t on POSIX, the thread HANDLE on Windows. */
typedef struct { uintptr_t h; } OsThread;

/* Storage big enough for pthread_mutex_t and pthread_cond_t on macOS (64 and
 * 48 bytes) and glibc (40 and 48), and for SRWLOCK and CONDITION_VARIABLE (one
 * pointer each). The implementations check the size at compile time. */
#define OS_MUTEX_BYTES 64
#define OS_COND_BYTES  64

typedef struct { union { uint64_t align; void *p; unsigned char b[OS_MUTEX_BYTES]; } u; } OsMutex;
typedef struct { union { uint64_t align; void *p; unsigned char b[OS_COND_BYTES]; } u; } OsCond;

/* Run fn once per OsOnce, however many threads call os_once at the same time;
 * every caller returns after fn has returned. Zero-initialised storage
 * (OS_ONCE_INIT) is "not yet run", so a static OsOnce needs no set-up. This is
 * how a static mutex is made: there is no static initialiser for OsMutex. */
typedef struct { void *volatile state; } OsOnce;
#define OS_ONCE_INIT { 0 }

/* Start a thread running fn(arg). False if it could not be started, and *t
 * is then not a thread. */
bool os_thread_start(OsThread *t, OsThreadFn fn, void *arg);

/* Wait for the thread to end and release it. Exactly one of join or detach per
 * started thread. */
void os_thread_join(OsThread *t);

/* Release the thread without waiting; it runs on and is cleaned up when it
 * ends. */
void os_thread_detach(OsThread *t);

bool os_mutex_init(OsMutex *m);
void os_mutex_destroy(OsMutex *m);
void os_mutex_lock(OsMutex *m);
void os_mutex_unlock(OsMutex *m);

bool os_cond_init(OsCond *c);
void os_cond_destroy(OsCond *c);
/* m must be locked by the caller; it is locked again when this returns. */
void os_cond_wait(OsCond *c, OsMutex *m);
void os_cond_signal(OsCond *c);
void os_cond_broadcast(OsCond *c);

void os_once(OsOnce *o, void (*fn)(void));

/* Sleep at least ms milliseconds (longer by up to the system's timer
 * granularity, about 1 ms on macOS and 1 to 16 ms on Windows). Restarted when
 * interrupted by a signal. */
void os_sleep_ms(uint32_t ms);

/* Give up the rest of this time slice (sched_yield, SwitchToThread). */
void os_yield(void);

#endif
