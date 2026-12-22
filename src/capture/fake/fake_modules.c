#include "capture/fake/fake_modules.h"

#include <string.h>

#include "base/module_id.h"

#define U(n) { (n), (n) + 1, (n) + 2, (n) + 3, (n) + 4, (n) + 5, (n) + 6, (n) + 7, \
               (n) + 8, (n) + 9, (n) + 10, (n) + 11, (n) + 12, (n) + 13, (n) + 14, (n) + 15 }

const FakeModule fake_modules[FAKE_MOD_COUNT] = {
    [FAKE_MOD_TARGET] = { "/fake/bin/target",                0x100000000ull, 0x10000,  U(0x10) },
    [FAKE_MOD_CACHE]  = { "/fake/cache/dyld_shared_cache_fake", 0x180000000ull, 0x100000, U(0x50) },
    [FAKE_MOD_SYSTEM] = { "/fake/lib/libsystem_fake.dylib",  0x180004000ull, 0x20000,  U(0x20) },
    [FAKE_MOD_PTHREAD] = { "/fake/lib/libpthread_fake.dylib", 0x180030000ull, 0x10000,  U(0x60) },
    [FAKE_MOD_LIBM]   = { "/fake/lib/libm_fake.dylib",       0x180050000ull, 0x10000,  U(0x70) },
    [FAKE_MOD_PLUGIN] = { "/fake/lib/libplugin_fake.dylib",  0x1a0000000ull, 0x4000,   U(0x30) },
    [FAKE_MOD_CHILD]  = { "/fake/bin/child",                 0x100000000ull, 0x4000,   U(0x40) },
};

const FakeFunc fake_funcs[FAKE_FUNC_COUNT] = {
    [FAKE_FUNC_MAIN]            = { "main",            FAKE_MOD_TARGET, 0x1000, 0x100 },
    [FAKE_FUNC_BURN_SIN]        = { "burn_sin",        FAKE_MOD_TARGET, 0x1100, 0x80 },
    [FAKE_FUNC_BURN_SQRT]       = { "burn_sqrt",       FAKE_MOD_TARGET, 0x1180, 0x80 },
    [FAKE_FUNC_CALLBACK_THREAD] = { "callback_thread", FAKE_MOD_TARGET, 0x1200, 0x100 },
    [FAKE_FUNC_WAITER_THREAD]   = { "waiter_thread",   FAKE_MOD_TARGET, 0x1300, 0x100 },
    [FAKE_FUNC_HANDLE_BLOCK]    = { "handle_block",    FAKE_MOD_TARGET, 0x1400, 0x80 },
    [FAKE_FUNC_PTHREAD_START]   = { "_pthread_start",  FAKE_MOD_PTHREAD, 0x1000, 0x80 },
    [FAKE_FUNC_THREAD_START]    = { "thread_start",    FAKE_MOD_PTHREAD, 0x1080, 0x40 },
    [FAKE_FUNC_PSYNCH_CVWAIT]   = { "_psynch_cvwait",  FAKE_MOD_SYSTEM, 0x2100, 0x40 },
    [FAKE_FUNC_NANOSLEEP_WAIT]  = { "__semwait_signal", FAKE_MOD_SYSTEM, 0x2140, 0x40 },
    [FAKE_FUNC_START]           = { "start",           FAKE_MOD_SYSTEM, 0x2200, 0x40 },
    [FAKE_FUNC_LIBM_SIN]        = { "sin",             FAKE_MOD_LIBM,   0x400,  0x200 },
    [FAKE_FUNC_LIBM_SQRT]       = { "sqrt",            FAKE_MOD_LIBM,   0x600,  0x40 },
    [FAKE_FUNC_PLUGIN_PROCESS]  = { "plugin_process",  FAKE_MOD_PLUGIN, 0x800,  0x100 },
    [FAKE_FUNC_CHILD_MAIN]      = { "child_main",      FAKE_MOD_CHILD,  0x1000, 0x100 },
    [FAKE_FUNC_CHILD_WORK]      = { "child_work",      FAKE_MOD_CHILD,  0x1100, 0x80 },
};

const FakeStub fake_stubs[FAKE_STUB_COUNT] = {
    { FAKE_MOD_TARGET, 0x800, 0x10, FAKE_FUNC_LIBM_SIN },
    { FAKE_MOD_TARGET, 0x810, 0x10, FAKE_FUNC_LIBM_SQRT },
};

int fake_stub_find(FakeModuleId module, uint64_t addr)
{
    if ((unsigned)module >= FAKE_MOD_COUNT) return -1;
    const FakeModule *m = &fake_modules[module];
    if (addr < m->base) return -1;
    for (int i = 0; i < FAKE_STUB_COUNT; i++) {
        const FakeStub *st = &fake_stubs[i];
        if (st->module == (uint32_t)module && addr - m->base >= st->offset &&
            addr - m->base - st->offset < st->size)
            return i;
    }
    return -1;
}

FakeModuleId fake_module_by_path(const char *path, size_t len)
{
    for (int i = 0; i < FAKE_MOD_COUNT; i++)
        if (strlen(fake_modules[i].path) == len && memcmp(fake_modules[i].path, path, len) == 0)
            return (FakeModuleId)i;
    return FAKE_MOD_COUNT;
}

FakeModuleId fake_module_by_id(uint32_t id_kind, uint32_t id_len, const uint8_t *id)
{
    if (id_kind != MODULE_ID_MACHO_UUID || id_len != 16) return FAKE_MOD_COUNT;
    for (int i = 0; i < FAKE_MOD_COUNT; i++)
        if (memcmp(fake_modules[i].id, id, 16) == 0) return (FakeModuleId)i;
    return FAKE_MOD_COUNT;
}

FakeFuncId fake_func_find(FakeModuleId module, uint64_t addr)
{
    if ((unsigned)module >= FAKE_MOD_COUNT) return FAKE_FUNC_COUNT;
    const FakeModule *m = &fake_modules[module];
    if (addr < m->base || addr - m->base >= m->size) return FAKE_FUNC_COUNT;
    uint64_t off = addr - m->base;
    for (int i = 0; i < FAKE_FUNC_COUNT; i++) {
        const FakeFunc *f = &fake_funcs[i];
        if (f->module == (uint32_t)module && off >= f->offset && off - f->offset < f->size)
            return (FakeFuncId)i;
    }
    return FAKE_FUNC_COUNT;
}
