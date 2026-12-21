/* The leaf-caller splice (plan 5.4.1, T3e): see agg_splice in session.h. */
#include <string.h>

#include "session/session.h"

bool agg_splice_init(AggSplice *sp, Arena *a)
{
    memset(sp, 0, sizeof *sp);
    sp->process = SESSION_NONE;
    sp->mods = arena_push(a, (size_t)AGG_SPLICE_MODULES * sizeof *sp->mods);
    return sp->mods != NULL;
}

/* The module mapped at addr in process at time_ns: the newest sized module
 * that covers it, else the unsized one with the greatest base at or below
 * addr when no other module starts between that base and addr (the rule of
 * session_module_find, which readers may not call). False when the map is
 * not known (too many modules, or a bad process): then nothing is spliced. */
static bool module_at(AggSplice *sp, const Session *s, const SessionSnapshot *snap, uint32_t process,
                      uint64_t time_ns, uint64_t addr, uint32_t *out)
{
    *out = SESSION_NONE;
    if (process >= snap->processes)
        return false;
    uint32_t v = session_map_version(s, process, time_ns);
    if (sp->process != process || sp->version != v) {
        uint32_t n = session_modules_at(s, snap, process, time_ns, sp->mods, AGG_SPLICE_MODULES);
        sp->overflow = n > AGG_SPLICE_MODULES;
        sp->n = sp->overflow ? 0 : n;
        sp->process = process;
        sp->version = v;
    }
    if (sp->overflow)
        return false;
    uint32_t unsized = SESSION_NONE;
    uint64_t ubase = 0;
    for (uint32_t i = sp->n; i-- > 0;) {
        const SessionModule *m = session_module(s, sp->mods[i]);
        if (m->size) {
            if (addr >= m->base && addr - m->base < m->size) {
                *out = sp->mods[i];
                return true;
            }
        } else if (m->base <= addr && (unsized == SESSION_NONE || m->base > ubase)) {
            unsized = sp->mods[i];
            ubase = m->base;
        }
    }
    if (unsized == SESSION_NONE)
        return true;
    for (uint32_t i = 0; i < sp->n; i++) {
        const SessionModule *m = session_module(s, sp->mods[i]);
        if (m->base > ubase && m->base <= addr)
            return true;
    }
    *out = unsized;
    return true;
}

bool agg_splice(AggSplice *sp, const Session *s, const SessionSnapshot *snap, const AggResolver *r,
                uint32_t leaf, uint64_t lr, uint64_t time_ns, AggFrameRef *out)
{
    if (!lr || !r->leaf_caller || !sp->mods || leaf >= snap->nodes)
        return false;
    const SessionNode *ln = session_node(s, leaf);
    if ((ln->flags & (SESSION_NODE_ROOT | SESSION_NODE_TRUNCATED)) || ln->module == SESSION_NONE ||
        ln->module >= snap->modules)
        return false;
    /* lr == frame 1: the walk already has the caller (or the leaf runs in
     * its caller's frame, like the sin/cos kernels) */
    if (ln->parent != SESSION_NONE) {
        const SessionNode *pn = session_node(s, ln->parent);
        if (!(pn->flags & (SESSION_NODE_ROOT | SESSION_NODE_TRUNCATED)) && pn->addr == lr)
            return false;
    }
    const SessionModule *m = session_module(s, ln->module);
    AggFrameRef lf = { ln->addr - m->base, time_ns, m->sym, ln->process };
    if (!r->leaf_caller(r->ctx, &lf))
        return false;

    uint32_t mi;
    if (!module_at(sp, s, snap, ln->process, time_ns, lr, &mi))
        return false;
    memset(out, 0, sizeof *out);
    out->time_ns = time_ns;
    out->process = ln->process;
    if (mi == SESSION_NONE) {
        out->offset = lr;
        return true;
    }
    const SessionModule *lm = session_module(s, mi);
    out->offset = lr - lm->base;
    out->module = lm->sym;

    /* lr inside the leaf's own function: a call returned; not a caller */
    AggFuncKey a, b;
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    if (r->frames(r->ctx, &lf, 0, &a, 1) >= 1 && r->frames(r->ctx, out, AGG_RESOLVE_RETURN, &b, 1) >= 1 &&
        memcmp(&a, &b, sizeof a) == 0)
        return false;
    return true;
}
