#ifndef CAPTURE_FAKE_FAKE_MODULES_H
#define CAPTURE_FAKE_FAKE_MODULES_H

#include <stddef.h>
#include <stdint.h>

/* The small world the synthetic backend (fake_backend.h) reports. Tests and
 * the fake symbol provider read the same table, so an address in a fake
 * sample resolves to a name without any real image. Plain C types only.
 *
 * Address of a function = module base + function offset. Frames in samples
 * point into a function (offset + a small delta), never to its first byte
 * unless noted. The target's and the child's main executables sit at the same
 * base on purpose: an address means a module only together with a process and
 * a time. */

typedef enum {
    FAKE_MOD_TARGET = 0, /* the launched program, pid FAKE_PID_TARGET */
    FAKE_MOD_CACHE,      /* the dyld shared-cache region (MODULE_SHARED_CACHE); the three
                            images below lie inside it */
    FAKE_MOD_SYSTEM,     /* in the cache: wait primitives, process entry */
    FAKE_MOD_PTHREAD,    /* in the cache: thread start */
    FAKE_MOD_LIBM,       /* in the cache: sin and sqrt; the target calls them through stubs */
    FAKE_MOD_PLUGIN,     /* loaded and unloaded in the target while capturing */
    FAKE_MOD_CHILD,      /* the child's executable, same base as FAKE_MOD_TARGET */
    FAKE_MOD_COUNT
} FakeModuleId;

typedef enum {
    FAKE_FUNC_MAIN = 0,        /* TARGET */
    FAKE_FUNC_BURN_SIN,        /* TARGET */
    FAKE_FUNC_BURN_SQRT,       /* TARGET */
    FAKE_FUNC_CALLBACK_THREAD, /* TARGET */
    FAKE_FUNC_WAITER_THREAD,   /* TARGET */
    FAKE_FUNC_HANDLE_BLOCK,    /* TARGET */
    FAKE_FUNC_PTHREAD_START,   /* PTHREAD */
    FAKE_FUNC_THREAD_START,    /* PTHREAD */
    FAKE_FUNC_PSYNCH_CVWAIT,   /* SYSTEM: leaf of the waiter's wait stack */
    FAKE_FUNC_NANOSLEEP_WAIT,  /* SYSTEM: leaf of the callback's wait stack */
    FAKE_FUNC_START,           /* SYSTEM: process entry, bottom of the child's stack */
    FAKE_FUNC_LIBM_SIN,        /* LIBM (never sampled; has a stub in TARGET) */
    FAKE_FUNC_LIBM_SQRT,       /* LIBM (never sampled; has a stub in TARGET) */
    FAKE_FUNC_PLUGIN_PROCESS,  /* PLUGIN (never sampled) */
    FAKE_FUNC_CHILD_MAIN,      /* CHILD */
    FAKE_FUNC_CHILD_WORK,      /* CHILD */
    FAKE_FUNC_COUNT
} FakeFuncId;

typedef struct {
    const char *path;
    uint64_t    base;
    uint64_t    size;
    uint8_t     id[16];   /* MODULE_ID_MACHO_UUID, 16 bytes; distinct per module, never all zero */
} FakeModule;

typedef struct {
    const char *name;
    uint32_t    module;   /* FakeModuleId */
    uint64_t    offset;   /* from the module base */
    uint64_t    size;
} FakeFunc;

/* Indexed by FakeModuleId and FakeFuncId. */
extern const FakeModule fake_modules[FAKE_MOD_COUNT];
extern const FakeFunc   fake_funcs[FAKE_FUNC_COUNT];

/* Import stubs in the target's __stubs: code at module+offset that jumps to
 * another image's function. The stub is a symbol-less range of the target. No
 * sample lands in one; the table is for symbol and stub-folding tests. */
#define FAKE_STUB_COUNT 2
typedef struct {
    uint32_t module;  /* FakeModuleId holding the stub (FAKE_MOD_TARGET) */
    uint64_t offset;
    uint64_t size;
    uint32_t target;  /* FakeFuncId it jumps to */
} FakeStub;
extern const FakeStub fake_stubs[FAKE_STUB_COUNT];

/* Process and thread ids of the synthetic world. */
#define FAKE_PID_TARGET   100u
#define FAKE_PID_CHILD    101u
#define FAKE_PID_OTHER    500u   /* a process outside the capture: preempts, interrupts */
#define FAKE_TID_MAIN     1001u  /* target main thread, idle (joined) */
#define FAKE_TID_CALLBACK 1002u  /* burns CPU in burn_sin and burn_sqrt, 3:1 */
#define FAKE_TID_WAITER   1003u  /* woken by the callback thread */
#define FAKE_TID_CHILD0   2001u  /* the child's forking thread, the exec's caller: exits at exec */
#define FAKE_TID_CHILD2   2002u  /* a second child thread, exits at exec */
#define FAKE_TID_CHILD    2003u  /* the child's thread after the exec (new tid), runs child_work */
#define FAKE_TID_OTHER    9999u  /* in FAKE_PID_OTHER */

/* Address inside function f, delta bytes past its start. */
static inline uint64_t fake_func_addr(FakeFuncId f, uint64_t delta)
{
    return fake_modules[fake_funcs[f].module].base + fake_funcs[f].offset + delta;
}

/* The function containing addr when addr lies in module `module`, else
 * FAKE_FUNC_COUNT. The module must be chosen by the caller (process + time). */
FakeFuncId fake_func_find(FakeModuleId module, uint64_t addr);

/* Index of the stub holding addr in module `module`, or -1. */
int fake_stub_find(FakeModuleId module, uint64_t addr);

/* Module by path (len bytes, not NUL-terminated) or by id (kind, length and
 * bytes), as an EventModule carries them; FAKE_MOD_COUNT when unknown. */
FakeModuleId fake_module_by_path(const char *path, size_t len);
FakeModuleId fake_module_by_id(uint32_t id_kind, uint32_t id_len, const uint8_t *id);

#endif
