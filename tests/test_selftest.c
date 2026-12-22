/* The selftest's runs and claims (src/capture/selftest.h) over the
 * synthetic backend: the plain env passes every claim it can check, and each
 * kind of fault in the stream or the shape makes its claim fail. */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "capture/fake/fake_backend.h"
#include "capture/fake/fake_modules.h"
#include "capture/selftest.h"

/* The fake backend only checks that LaunchSpec.user is set. */
static const OsUser zero_user;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static char g_text[1 << 16];

/* Run env with its report in g_text. */
static int run_env(SelftestEnv *env, SelftestResult *res)
{
    FILE *f = tmpfile();
    if (!f) return -1;
    env->out = f;
    int rc = selftest_run(env, res);
    rewind(f);
    size_t n = fread(g_text, 1, sizeof g_text - 1, f);
    g_text[n] = 0;
    fclose(f);
    return rc;
}

static bool has(const char *line) { return strstr(g_text, line) != NULL; }

/* A backend over the fake that spoils its stream: drops EVENT_LOST and clears
 * WAKEUP_IN_INTERRUPT. */
typedef struct {
    Backend  base;
    Backend *inner;
} Spoil;

static BackendStatus sp_launch(Backend *b, const CaptureConfig *c, const LaunchSpec *s, uint32_t *pid)
{
    Backend *i = ((Spoil *)b)->inner;
    return i->ops->launch(i, c, s, pid);
}
static BackendStatus sp_attach(Backend *b, const CaptureConfig *c, uint32_t pid)
{
    Backend *i = ((Spoil *)b)->inner;
    return i->ops->attach(i, c, pid);
}
static BackendStatus sp_pause(Backend *b) { Backend *i = ((Spoil *)b)->inner; return i->ops->pause(i); }
static BackendStatus sp_resume(Backend *b) { Backend *i = ((Spoil *)b)->inner; return i->ops->resume(i); }
static BackendStatus sp_rate(Backend *b, uint32_t r) { Backend *i = ((Spoil *)b)->inner; return i->ops->set_rate(i, r); }
static BackendStatus sp_stop(Backend *b) { Backend *i = ((Spoil *)b)->inner; return i->ops->stop(i); }
static BackendStatus sp_poll(Backend *b, void *buf, size_t cap, size_t *len, uint32_t ms)
{
    Backend *i = ((Spoil *)b)->inner;
    BackendStatus st = i->ops->poll(i, buf, cap, len, ms);
    uint8_t *p = buf;
    size_t in = 0, out = 0;
    while (in < *len) {
        RecordHeader h;
        memcpy(&h, p + in, sizeof h);
        if (h.type == EVENT_WAKEUP) ((EventWakeup *)(void *)(p + in))->flags &= (uint16_t)~WAKEUP_IN_INTERRUPT;
        if (h.type != EVENT_LOST) {
            memmove(p + out, p + in, h.size);
            out += h.size;
        }
        in += h.size;
    }
    *len = out;
    return st;
}
static void sp_destroy(Backend *b)
{
    Backend *i = ((Spoil *)b)->inner;
    i->ops->destroy(i);
    free(b);
}
static const BackendOps sp_ops = { "spoil", sp_launch, sp_attach, sp_pause, sp_resume, sp_rate, sp_stop, sp_poll,
                                   sp_destroy };

/* A backend that sends every wait sample and switch INFLATE times, as a
 * decoder re-emitting them would. */
#define INFLATE 30
static BackendStatus inf_poll(Backend *b, void *buf, size_t cap, size_t *len, uint32_t ms)
{
    static uint8_t in[RECORD_SIZE_MAX * 2];
    Backend *i = ((Spoil *)b)->inner;
    size_t got = 0, want = cap / (INFLATE + 1);
    BackendStatus st = i->ops->poll(i, in, want < RECORD_SIZE_MAX ? RECORD_SIZE_MAX : want > sizeof in ? sizeof in : want,
                                    &got, ms);
    uint8_t *p = buf;
    size_t off = 0, out = 0;
    while (off < got) {
        RecordHeader h;
        memcpy(&h, in + off, sizeof h);
        bool many = h.type == EVENT_CONTEXT_SWITCH ||
                    (h.type == EVENT_SAMPLE && ((const EventSample *)(const void *)(in + off))->kind == SAMPLE_WAIT);
        for (int k = 0; k < (many ? INFLATE : 1) && out + h.size <= cap; k++) {
            memcpy(p + out, in + off, h.size);
            out += h.size;
        }
        off += h.size;
    }
    *len = out;
    return st;
}
static const BackendOps inf_ops = { "inflate", sp_launch, sp_attach, sp_pause, sp_resume, sp_rate, sp_stop, inf_poll,
                                    sp_destroy };

static Backend *wrap_create(const BackendOps *ops, BackendStatus *status)
{
    Spoil *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->inner = backend_create_fake(status);
    if (!s->inner) { free(s); return NULL; }
    s->base.ops = ops;
    return &s->base;
}

static Backend *spoil_create(void *ctx, StRun run, BackendStatus *status)
{
    (void)ctx;
    (void)run;
    return wrap_create(&sp_ops, status);
}

static Backend *inflate_create(void *ctx, StRun run, BackendStatus *status)
{
    (void)ctx;
    (void)run;
    return wrap_create(&inf_ops, status);
}

/* A start refused in the tracing setup; the env names the call */
static BackendStatus fail_launch(Backend *b, const CaptureConfig *c, const LaunchSpec *s, uint32_t *pid)
{
    (void)b; (void)c; (void)s; (void)pid;
    return BACKEND_ERR_SYSTEM;
}
static BackendStatus fail_attach(Backend *b, const CaptureConfig *c, uint32_t pid)
{
    (void)b; (void)c; (void)pid;
    return BACKEND_ERR_SYSTEM;
}
static const BackendOps fail_ops = { "fail", fail_launch, fail_attach, sp_pause, sp_resume, sp_rate, sp_stop, sp_poll,
                                     sp_destroy };
static Backend *fail_create(void *ctx, StRun run, BackendStatus *status)
{
    (void)ctx;
    (void)run;
    return wrap_create(&fail_ops, status);
}
static void fail_why(void *ctx, const Backend *b, char *buf, size_t cap)
{
    (void)ctx;
    snprintf(buf, cap, "%s failed: errno 22 (Invalid argument)", b->ops == &fail_ops ? "kperf_action_count_set(2..32)" : "?");
}

/* The OS's count of the target's context switches, as a native env's reap
 * gives it: the fake stream has 71 waits and 152 switches per run. */
static uint64_t reap_100(void *ctx, uint32_t pid)
{
    (void)ctx;
    (void)pid;
    return 100;
}

static bool skip_attach(void *ctx, StRun run, LaunchSpec *spec, const char **why)
{
    static const char *const argv[] = { "/fake/bin/target", NULL };
    static const char *const envp[] = { NULL };
    (void)ctx;
    if (run == ST_RUN_ATTACH) { *why = "no attach target here"; return false; }
    spec->path = argv[0]; spec->argv = argv; spec->envp = envp; spec->cwd = "/"; spec->user = &zero_user;
    return true;
}

int test_selftest(void)
{
    int failures = 0;
    SelftestEnv env;
    SelftestResult res;

    /* The synthetic env: every claim passes; one is skipped per launch run
     * (the fake always reports one loss), two in the attach run (it does not
     * refuse inspection and has no trigger), and the switch bound in every run
     * (no OS count of the target's switches). */
    fake_selftest_env(&env, stdout);
    int rc = run_env(&env, &res);
    CHECK(rc == 0);
    CHECK(res.failed == 0);
    CHECK(res.passed == 8 + 8 + 5 + 5);
    CHECK(res.skipped == 2 + 2 + 1 + 3);
    CHECK(has("PASS  wait bound   71 wait samples of the target in 0.20 s; at most 1700 by the workload's cycle"));
    CHECK(has("SKIP  switch bound 152 switches"));
    CHECK(has("PASS  samples"));
    CHECK(has("PASS  profile      burn_sin 108, burn_sqrt 36 samples: ratio 3.00"));
    CHECK(has("PASS  wake-ups     waiter thread 1003 woken 36 times, 36 of them by the callback thread 1002"));
    CHECK(has("PASS  interrupts   callback thread woken 35 times, 35 flagged"));
    CHECK(has("PASS  wait stacks  top two by wait time: waiter's condition wait yes, callback's sleep yes"));
    CHECK(has("PASS  lost record"));
    CHECK(has("PASS  own module"));
    CHECK(has("RESULT: PASS"));
    if (failures) fputs(g_text, stderr);

    /* burn_sin and burn_sqrt swapped: the profile is 1:3 */
    fake_selftest_env(&env, stdout);
    StRange t = env.funcs[ST_FN_BURN_SIN];
    env.funcs[ST_FN_BURN_SIN] = env.funcs[ST_FN_BURN_SQRT];
    env.funcs[ST_FN_BURN_SQRT] = t;
    rc = run_env(&env, &res);
    CHECK(rc == 1);
    CHECK(res.failed == 2); /* 1 kHz and 10 kHz */
    CHECK(has("FAIL  profile      burn_sin 36, burn_sqrt 108"));
    CHECK(has("RESULT: FAIL"));

    /* Another image's UUID: no module, no function, no profile, no stacks */
    fake_selftest_env(&env, stdout);
    memcpy(env.id, fake_modules[FAKE_MOD_CHILD].id, 16);
    env.id_kind = MODULE_ID_MACHO_UUID;
    env.id_len = 16;
    rc = run_env(&env, &res);
    CHECK(rc == 1);
    CHECK(has("FAIL  module       workload module (by id) NOT seen"));
    CHECK(has("FAIL  own module   workload module (by id): NOT found"));
    CHECK(has("FAIL  wake-ups     the callback thread was not found"));

    /* The callback's sleep is not the expected length */
    fake_selftest_env(&env, stdout);
    env.sleep_min_ns = 3000000;
    rc = run_env(&env, &res);
    CHECK(rc == 1 && res.failed == 2);
    CHECK(has("FAIL  wait stacks  top two by wait time: waiter's condition wait yes, callback's sleep yes (mean 0.99"));

    /* A target that should refuse inspection, but the fake lists its modules */
    fake_selftest_env(&env, stdout);
    env.attach_refused = true;
    rc = run_env(&env, &res);
    CHECK(rc == 1 && res.failed == 2);
    CHECK(has("FAIL  refused      MESSAGE_NO_INSPECTION for the target: NO"));
    CHECK(has("FAIL  own module   workload module (by id): found, at attach"));

    /* No lost record and no interrupt flag in the stream; no attach target */
    fake_selftest_env(&env, stdout);
    env.create = spoil_create;
    env.workload = skip_attach;
    env.loss_every_run = false;
    rc = run_env(&env, &res);
    CHECK(rc == 1);
    CHECK(has("FAIL  lost record  0 lost-events records"));
    CHECK(has("FAIL  after loss"));
    CHECK(has("FAIL  interrupts   callback thread woken 35 times, 0 flagged"));
    CHECK(has("PASS  no loss"));
    CHECK(has("SKIP  run          no attach target here"));
    CHECK(res.failed == 4 && res.skipped == 1 + 3);

    /* With the OS's count both bounds pass; every wait sample and switch
     * sent 30 times fails them in every run (the forced-loss run has no rate
     * bound: the wait time per thread fails it) */
    fake_selftest_env(&env, stdout);
    env.reap = reap_100;
    rc = run_env(&env, &res);
    CHECK(rc == 0 && res.failed == 0 && res.skipped == 1 + 1 + 0 + 2);
    CHECK(has("PASS  wait bound   71 wait samples of the target in 0.20 s; at most 1700 by the workload's cycle; at most "
              "166 by the OS's 100 context switches"));
    CHECK(has("PASS  switch bound 152 switches with the target on a side, at most 268"));
    if (failures) fputs(g_text, stderr);
    env.create = inflate_create;
    rc = run_env(&env, &res);
    CHECK(rc == 1);
    CHECK(has("FAIL  wait bound   2130 wait samples of the target"));
    CHECK(has("FAIL  switch bound 4560 switches"));
    size_t bound_fails = 0;
    for (const char *q = g_text; (q = strstr(q, "FAIL  wait bound")) != NULL; q++) bound_fails++;
    CHECK(bound_fails == 4);
    for (const char *q = g_text; (q = strstr(q, "FAIL  switch bound")) != NULL; q++) bound_fails++;
    CHECK(bound_fails == 8);

    /* A refused start says which call failed, not a bare "system error" */
    fake_selftest_env(&env, stdout);
    env.create = fail_create;
    env.start_error = fail_why;
    rc = run_env(&env, &res);
    CHECK(rc == 1 && res.failed == 4);
    CHECK(has("FAIL  launch       system error: kperf_action_count_set(2..32) failed: errno 22 (Invalid argument)"));
    CHECK(has("FAIL  launch       the attach target could not be started: system error: kperf_action_count_set"));

    if (failures) fputs(g_text, stderr);
    return failures;
}
