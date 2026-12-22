/* The selftest's synthetic env (selftest.h): the runs over
 * backend_create_fake, with the workload recognised through fake_modules.h.
 * Needs no root and no OS; `profiler-helper --selftest --fake` and the tests
 * use it. */
#include <string.h>

#include "capture/fake/fake_backend.h"
#include "capture/fake/fake_modules.h"
#include "capture/selftest.h"

static StLeaf fake_leaf(void *ctx, uint64_t addr)
{
    (void)ctx;
    FakeFuncId f = fake_func_find(FAKE_MOD_SYSTEM, addr);
    if (f == FAKE_FUNC_PSYNCH_CVWAIT) return ST_LEAF_CONDWAIT;
    if (f == FAKE_FUNC_NANOSLEEP_WAIT) return ST_LEAF_SLEEP;
    return ST_LEAF_OTHER;
}

static Backend *fake_create(void *ctx, StRun run, BackendStatus *status)
{
    (void)ctx;
    (void)run;
    return backend_create_fake(status);
}

static bool fake_workload(void *ctx, StRun run, LaunchSpec *spec, const char **why)
{
    (void)ctx;
    (void)run;
    (void)why;
    static const char *const argv[] = { "/fake/bin/target", NULL };
    static const char *const envp[] = { NULL };
    static const OsUser user; /* zeroed */
    spec->path = argv[0];
    spec->argv = argv;
    spec->envp = envp;
    spec->cwd = "/";
    spec->user = &user; /* the fake backend only checks it is set; the target is not a process */
    return true;
}

static StRange fake_range(FakeFuncId f)
{
    StRange r = { fake_funcs[f].offset, fake_funcs[f].size };
    return r;
}

void fake_selftest_env(SelftestEnv *env, FILE *out)
{
    memset(env, 0, sizeof *env);
    env->out = out;
    env->system = "synthetic (fake backend, no OS)";
    env->backend_name = "fake";
    memcpy(env->id, fake_modules[FAKE_MOD_TARGET].id, 16);
    env->id_kind = MODULE_ID_MACHO_UUID;
    env->id_len = 16;
    /* In the synthetic stream the callback thread burns burn_sin and
     * burn_sqrt and wakes the waiter; the waiter's work is handle_block. */
    env->funcs[ST_FN_BURN_SIN] = fake_range(FAKE_FUNC_BURN_SIN);
    env->funcs[ST_FN_BURN_SQRT] = fake_range(FAKE_FUNC_BURN_SQRT);
    env->funcs[ST_FN_CALLBACK] = fake_range(FAKE_FUNC_CALLBACK_THREAD);
    env->funcs[ST_FN_WAITER] = fake_range(FAKE_FUNC_WAITER_THREAD);
    env->leaf = fake_leaf;
    env->sleep_min_ns = 500000;  /* the callback sleeps 1 ms per cycle */
    env->sleep_max_ns = 2000000;
    env->attach_refused = false; /* the fake attach lists threads and modules */
    env->loss_every_run = true;  /* one EVENT_LOST at 100 ms in every stream */
    env->stall_after_ms = 0;
    env->stall_ms = 0;
    env->deadline_ms = 5000;     /* the stream ends by itself at 200 ms simulated */
    env->create = fake_create;
    env->workload = fake_workload;
}
