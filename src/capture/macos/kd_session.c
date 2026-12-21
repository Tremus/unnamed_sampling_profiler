#include "capture/macos/kd_session.h"

#include <errno.h>
#include <string.h>

#define KDS_BUF_EVENTS_BASE    (1 << 20) /* the spike's KERN_KDSETBUF */
#define KDS_BUF_EVENTS_PER_CPU 65536
#define KDS_BUF_EVENTS_MAX     (1 << 24) /* 1 GiB of kd_buf: a sanity cap */

void kds_init(KdSession *s, const KdSys *sys)
{
    memset(s, 0, sizeof *s);
    s->sys = sys;
}

int kds_buffer_events(uint32_t ncpu)
{
    if (ncpu == 0) ncpu = 1;
    if (ncpu > 1024) ncpu = 1024;
    long n = KDS_BUF_EVENTS_BASE;
    long kmin = ((long)ncpu + 16) * 4 * 2048; /* bsd/kern/kdebug.c, EXTRA_COPROC_COUNT 16 (R1) */
    long intr = (long)ncpu * KDS_BUF_EVENTS_PER_CPU;
    if (kmin > n) n = kmin;
    if (intr > n) n = intr;
    if (n > KDS_BUF_EVENTS_MAX) n = KDS_BUF_EVENTS_MAX;
    return (int)n;
}

static void allow(uint8_t *bits, unsigned cls, unsigned sub)
{
    unsigned i = cls << 8 | sub;
    bits[i / 8] |= (uint8_t)(1u << (i % 8));
}

bool kds_typefilter_has(const uint8_t bits[KD_TYPEFILTER_BYTES], unsigned cls, unsigned sub)
{
    unsigned i = (cls & 0xffu) << 8 | (sub & 0xffu);
    return (bits[i / 8] >> (i % 8)) & 1u;
}

void kds_build_typefilter(uint8_t bits[KD_TYPEFILTER_BYTES])
{
    memset(bits, 0, KD_TYPEFILTER_BYTES);
    /* the spike's set */
    allow(bits, DBG_MACH, DBG_MACH_SCHED);
    allow(bits, DBG_MACH, DBG_MACH_EXCP_INTR);
    allow(bits, DBG_DYLD, DBG_DYLD_UUID);
    allow(bits, DBG_TRACE, DBG_TRACE_DATA);
    allow(bits, DBG_PERF, PERF_GENERIC);
    allow(bits, DBG_PERF, PERF_CALLSTACK);
    allow(bits, DBG_PERF, PERF_LAZY);
    /* R1: thread names and exec paths (strings), lost events, fork/exec/exit */
    allow(bits, DBG_TRACE, DBG_TRACE_STRING);
    allow(bits, DBG_TRACE, DBG_TRACE_INFO);
    allow(bits, DBG_BSD, DBG_BSD_PROC);
}

static BackendStatus status_for(int err)
{
    switch (err) {
    case EBUSY:  return BACKEND_ERR_IN_USE;
    case EPERM:
    case EACCES: return BACKEND_ERR_PERMISSION;
    default:     return BACKEND_ERR_SYSTEM;
    }
}

static int logged(KdSession *s, const char *step, int err)
{
    if (s->log) s->log(s->log_ctx, step, err);
    if (err && !s->failed_step) {
        s->failed_step = step;
        s->err = err;
    }
    return err;
}

#define SYS (s->sys)
#define CTX (s->sys->ctx)
#define STEP(name, call)                                  \
    do {                                                  \
        if (logged(s, name, (call)) != 0) goto fail;      \
    } while (0)

/* kperf's action count can only grow: osfmk/kperf/action.c
 * kperf_action_set_count returns EINVAL for a count below the current one
 * ("TODO: allow shrinking") and kperf_reset leaves the count alone, so after
 * any tool set a larger count, asking for 2 fails until reboot (R7). The count
 * is a hidden sysctl, so ask upward from 2 to the kernel's maximum
 * (KD_ACTION_COUNT_MAX, 32: R7 saw 33 refused); the current count is accepted
 * as a no-op. Only actions 1 and 2 are configured; the others keep the empty
 * samplers kperf_reset gave them and do nothing. Any errno but EINVAL ends the
 * search (EBUSY: another tool is sampling). */
static int action_count_set(KdSession *s)
{
    int e = EINVAL;
    for (uint32_t n = KD_ACTION_COUNT; n <= KD_ACTION_COUNT_MAX; n++) {
        e = SYS->kperf_action_count_set(CTX, n);
        if (e == 0) {
            s->action_count = n;
            return 0;
        }
        if (e != EINVAL) break;
    }
    return e;
}

BackendStatus kds_start(KdSession *s, int32_t pid, uint32_t rate_hz, bool wait_stacks)
{
    if (s->configured || pid <= 0 || rate_hz == 0) return BACKEND_ERR_STATE;
    s->failed_step = NULL;
    s->err = 0;
    s->pid = pid;
    s->rate_hz = rate_hz;
    s->self_pid = SYS->self_pid(CTX);
    s->wait_stacks = s->wait_refused = false;
    s->typefilter_ok = false;
    s->owner_known = false;

    /* Who has the session now? Read-only, allowed while another tool owns it. */
    memset(&s->before, 0, sizeof s->before);
    s->before.bufid = -1;
    if (logged(s, "KERN_KDGETBUF (before)", SYS->kd_getbuf(CTX, &s->before)) != 0) {
        s->failed_step = NULL; /* not fatal: the configuring calls decide */
        s->err = 0;
        s->before.bufid = -1;
    }
    bool other_owner = s->before.bufid > 0 && s->before.bufid != s->self_pid;
    s->held_before = s->before.nkdbufs > 0 || other_owner;
    s->holder_pid = other_owner ? s->before.bufid : 0;

    /* The first configuring call takes ktrace ownership, or fails with EBUSY
     * when a live foreground tool owns it; then nothing has changed. */
    SYS->guard(CTX, true);
    if (logged(s, "KERN_KDREMOVE", SYS->kd_remove(CTX)) != 0) {
        SYS->guard(CTX, false);
        return status_for(s->err);
    }
    s->configured = true;

    STEP("kperf_reset", SYS->kperf_reset(CTX));
    s->action_count = 0;
    STEP("kperf_action_count_set(2..32)", action_count_set(s));
    STEP("kperf_action_samplers_set(timer, USTACK)",
         SYS->kperf_action_samplers_set(CTX, KD_ACTION_TIMER, KPERF_SAMPLER_USTACK));
    STEP("kperf_action_filter_set_by_pid(timer)", SYS->kperf_action_filter_set_by_pid(CTX, KD_ACTION_TIMER, pid));
    STEP("kperf_action_samplers_set(wait, USTACK)",
         SYS->kperf_action_samplers_set(CTX, KD_ACTION_WAIT, KPERF_SAMPLER_USTACK));
    STEP("kperf_action_filter_set_by_pid(wait)", SYS->kperf_action_filter_set_by_pid(CTX, KD_ACTION_WAIT, pid));
    STEP("kperf_timer_count_set(1)", SYS->kperf_timer_count_set(CTX, 1));
    STEP("kperf_timer_period_set",
         SYS->kperf_timer_period_set(CTX, KD_TIMER_ID, SYS->kperf_ns_to_ticks(CTX, 1000000000ull / rate_hz)));
    STEP("kperf_timer_action_set(0, timer)", SYS->kperf_timer_action_set(CTX, KD_TIMER_ID, KD_ACTION_TIMER));
    if (wait_stacks) {
        /* Not fatal: on-CPU sampling is still worth having without it (spike). */
        const char *fs = s->failed_step;
        int a = logged(s, "kperf_lazy_wait_time_threshold_set(0)",
                       SYS->kperf_lazy_wait_time_threshold_set(CTX, SYS->kperf_ns_to_ticks(CTX, 0)));
        int b = logged(s, "kperf_lazy_wait_action_set(wait)", SYS->kperf_lazy_wait_action_set(CTX, KD_ACTION_WAIT));
        if (a == EBUSY || b == EBUSY) goto fail;
        s->failed_step = fs;
        s->err = 0;
        s->wait_stacks = a == 0 && b == 0;
        s->wait_refused = !s->wait_stacks;
    }

    s->buf_events = s->buf_events_req > 0 ? s->buf_events_req : kds_buffer_events(SYS->ncpu(CTX));
    STEP("KERN_KDSETBUF", SYS->kd_setbuf(CTX, s->buf_events));
    STEP("KERN_KDSETUP", SYS->kd_setup(CTX));
    {
        uint8_t bits[KD_TYPEFILTER_BYTES];
        kds_build_typefilter(bits);
        int e = logged(s, "KERN_KDSET_TYPEFILTER", SYS->kd_set_typefilter(CTX, bits));
        if (e == EBUSY) goto fail;
        if (e) { /* spike: read every class instead */
            s->failed_step = NULL;
            s->err = 0;
        }
        s->typefilter_ok = e == 0;
    }
    STEP("KERN_KDENABLE(1)", SYS->kd_enable(CTX, 1));
    STEP("kperf_sample_set(1)", SYS->kperf_sample_set(CTX, 1));
    s->sampling = true;

    /* Learn whether bufid names the ktrace owner, so kds_check may rely on it. */
    KdBufInfo now;
    memset(&now, 0, sizeof now);
    if (SYS->kd_getbuf(CTX, &now) == 0) {
        s->owner_known = now.bufid == s->self_pid;
        if (now.nkdbufs > 0) s->buf_events = now.nkdbufs;
    }
    return BACKEND_OK;

fail:;
    BackendStatus st = status_for(s->err);
    const char *fs = s->failed_step;
    int err = s->err;
    kds_teardown(s);
    s->failed_step = fs;
    s->err = err;
    return st;
}

BackendStatus kds_sampling(KdSession *s, bool on)
{
    if (!s->configured) return BACKEND_ERR_STATE;
    if (s->sampling == on) return BACKEND_OK;
    int e = logged(s, on ? "kperf_sample_set(1)" : "kperf_sample_set(0)", SYS->kperf_sample_set(CTX, on ? 1u : 0u));
    if (e) return status_for(e);
    s->sampling = on;
    return BACKEND_OK;
}

BackendStatus kds_set_rate(KdSession *s, uint32_t rate_hz)
{
    if (!s->configured) return BACKEND_ERR_STATE;
    if (rate_hz == 0) return BACKEND_ERR_INVALID;
    bool was = s->sampling;
    if (was) {
        BackendStatus st = kds_sampling(s, false);
        if (st != BACKEND_OK) return st;
    }
    int e = logged(s, "kperf_timer_period_set",
                   SYS->kperf_timer_period_set(CTX, KD_TIMER_ID, SYS->kperf_ns_to_ticks(CTX, 1000000000ull / rate_hz)));
    if (e) {
        SYS->kperf_timer_period_set(CTX, KD_TIMER_ID, SYS->kperf_ns_to_ticks(CTX, 1000000000ull / s->rate_hz));
    } else {
        s->rate_hz = rate_hz;
    }
    if (was) {
        BackendStatus st = kds_sampling(s, true);
        if (!e && st != BACKEND_OK) return st;
    }
    return e ? status_for(e) : BACKEND_OK;
}

KdsResult kds_read(KdSession *s, KdBuf *buf, size_t cap, size_t *n)
{
    *n = 0;
    if (!s->configured) return KDS_ERROR;
    int e = SYS->kd_read(CTX, buf, cap, n);
    if (e == 0) {
        if (*n > cap) *n = cap;
        return KDS_OK;
    }
    *n = 0;
    s->err = e;
    if (e == EBUSY) return KDS_TAKEN;
    return kds_check(s) == KDS_TAKEN ? KDS_TAKEN : KDS_ERROR;
}

KdsResult kds_check(KdSession *s)
{
    if (!s->configured) return KDS_ERROR;
    KdBufInfo info;
    memset(&info, 0, sizeof info);
    int e = SYS->kd_getbuf(CTX, &info);
    if (e) {
        s->err = e;
        return KDS_ERROR;
    }
    if (info.nkdbufs <= 0) return KDS_TAKEN;                         /* our buffer was removed */
    if (s->owner_known && info.bufid != s->self_pid) return KDS_TAKEN; /* another owner */
    return KDS_OK;
}

int kds_teardown(KdSession *s)
{
    if (!s->configured) return 0;
    int first = 0, e;
    /* the spike's teardown order */
    e = logged(s, "kperf_sample_set(0)", SYS->kperf_sample_set(CTX, 0));
    if (e && !first) first = e;
    e = logged(s, "KERN_KDENABLE(0)", SYS->kd_enable(CTX, 0));
    if (e && !first) first = e;
    e = logged(s, "kperf_reset", SYS->kperf_reset(CTX));
    if (e && !first) first = e;
    e = logged(s, "KERN_KDREMOVE", SYS->kd_remove(CTX));
    if (e && !first) first = e;
    s->configured = false;
    s->sampling = false;
    SYS->guard(CTX, false);
    return first;
}

void kds_abandon(KdSession *s)
{
    if (!s->configured) return;
    s->configured = false;
    s->sampling = false;
    SYS->guard(CTX, false);
}
