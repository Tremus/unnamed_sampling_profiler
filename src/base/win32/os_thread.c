#include "base/os_thread.h"

#include <process.h>
#include <stdlib.h>
#include <windows.h>

typedef char os_mutex_fits[sizeof(SRWLOCK) <= sizeof(OsMutex) ? 1 : -1];
typedef char os_cond_fits[sizeof(CONDITION_VARIABLE) <= sizeof(OsCond) ? 1 : -1];
typedef char os_once_fits[sizeof(INIT_ONCE) == sizeof(OsOnce) ? 1 : -1];
typedef char os_thread_fits[sizeof(HANDLE) <= sizeof(OsThread) ? 1 : -1];

typedef struct {
    OsThreadFn fn;
    void      *arg;
} ThreadStart;

static unsigned __stdcall thread_main(void *p)
{
    ThreadStart s = *(ThreadStart *)p;
    free(p);
    (void)s.fn(s.arg);
    return 0;
}

bool os_thread_start(OsThread *t, OsThreadFn fn, void *arg)
{
    t->h = 0;
    ThreadStart *s = (ThreadStart *)malloc(sizeof *s);
    if (!s) return false;
    s->fn = fn;
    s->arg = arg;
    uintptr_t h = _beginthreadex(NULL, 0, thread_main, s, 0, NULL);
    if (h == 0) {
        free(s);
        return false;
    }
    t->h = h;
    return true;
}

void os_thread_join(OsThread *t)
{
    if (!t->h) return;
    WaitForSingleObject((HANDLE)t->h, INFINITE);
    CloseHandle((HANDLE)t->h);
    t->h = 0;
}

void os_thread_detach(OsThread *t)
{
    if (!t->h) return;
    CloseHandle((HANDLE)t->h);
    t->h = 0;
}

bool os_mutex_init(OsMutex *m)
{
    InitializeSRWLock((PSRWLOCK)m);
    return true;
}

void os_mutex_destroy(OsMutex *m) { (void)m; }
void os_mutex_lock(OsMutex *m) { AcquireSRWLockExclusive((PSRWLOCK)m); }
void os_mutex_unlock(OsMutex *m) { ReleaseSRWLockExclusive((PSRWLOCK)m); }

bool os_cond_init(OsCond *c)
{
    InitializeConditionVariable((PCONDITION_VARIABLE)c);
    return true;
}

void os_cond_destroy(OsCond *c) { (void)c; }

void os_cond_wait(OsCond *c, OsMutex *m)
{
    SleepConditionVariableSRW((PCONDITION_VARIABLE)c, (PSRWLOCK)m, INFINITE, 0);
}

void os_cond_signal(OsCond *c) { WakeConditionVariable((PCONDITION_VARIABLE)c); }
void os_cond_broadcast(OsCond *c) { WakeAllConditionVariable((PCONDITION_VARIABLE)c); }

static BOOL CALLBACK once_cb(PINIT_ONCE io, PVOID param, PVOID *ctx)
{
    (void)io;
    (void)ctx;
    (*(void (**)(void))param)();
    return TRUE;
}

void os_once(OsOnce *o, void (*fn)(void))
{
    InitOnceExecuteOnce((PINIT_ONCE)&o->state, once_cb, (PVOID)&fn, NULL);
}

void os_sleep_ms(uint32_t ms) { Sleep(ms); }
void os_yield(void) { SwitchToThread(); }
