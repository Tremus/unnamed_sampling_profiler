/* Time-aware module map. Ingest thread only.
 *
 * The truth is Session.modules: one SessionModule per mapping, with
 * [load_ns, unload_ns). The only private state is a small direct-mapped cache
 * of the last sized module found per process; find re-checks every newer
 * module before trusting a hit, so an answer never depends on earlier calls.
 *
 * Order of writes in a load: the process's SessionMapChange slot is pushed
 * first, then the module; if add_module returns 0 or the module push fails,
 * the change slot is taken back (pending is decremented; it is unpublished).
 * Neither table is published here, so a new module or change stays invisible
 * to readers until session_publish. An unload or end is different: it
 * release-stores unload_ns on a module that may already be published, which
 * readers can see at once, before the matching change is published. Readers
 * tolerate that because they ignore anything with time_ns >= snap.time_ns. */
#include "session/session.h"

#define MODCACHE_SLOTS 16u

struct SessionModuleIndex {
    uint32_t process[MODCACHE_SLOTS]; /* SESSION_NONE: empty */
    uint32_t module[MODCACHE_SLOTS];
};

static SessionModuleIndex *modindex_get(Session *s)
{
    if (!s->modindex) {
        SessionModuleIndex *m = arena_push(&s->tables, sizeof *m);
        if (!m)
            return NULL;
        memset(m, 0xFF, sizeof *m);
        s->modindex = m;
    }
    return s->modindex;
}

static SessionModule *mod_at(const Session *s, uint32_t i)
{
    return (SessionModule *)seg_at(&s->modules, i);
}

/* Writer view: every pushed module, published or not. */
static uint32_t mod_count(const Session *s)
{
    return s->modules.pending;
}

static bool mod_open(const SessionModule *m)
{
    return atomic_load_acquire_u64(&m->unload_ns) == SESSION_TIME_OPEN;
}

static bool add_change(Session *s, uint32_t process, uint64_t time_ns)
{
    SessionProcess *p = (SessionProcess *)seg_at(&s->processes, process);
    SessionMapChange *c = seg_push(&p->map_changes, &s->tables);
    if (!c)
        return false;
    c->time_ns = time_ns;
    return true;
}

uint32_t session_module_loaded(Session *s, uint32_t process, const EventModule *ev)
{
    /* The shared-cache region is stored once per process: a repeat while one
     * is still mapped answers with that instance and changes nothing. */
    if (ev->flags & MODULE_SHARED_CACHE) {
        for (uint32_t i = mod_count(s); i-- > 0;) {
            SessionModule *m = mod_at(s, i);
            if (m->process == process && (m->flags & SESSION_MODULE_CACHE_REGION) && mod_open(m))
                return i;
        }
    }

    modindex_get(s); /* best effort: find works without the cache */
    SessionProcess *p = (SessionProcess *)seg_at(&s->processes, process);
    uint32_t pending_before = p->map_changes.pending;
    if (!add_change(s, process, ev->time_ns))
        return SESSION_NONE;

    SymModuleDesc d;
    memset(&d, 0, sizeof d);
    d.path = ev->path;
    d.path_len = ev->path_len;
    if (module_id_valid(ev->id_kind, ev->id_len)) {
        d.id_kind = ev->id_kind;
        d.id_len = ev->id_len;
        memcpy(d.id, ev->id, ev->id_len);
    }
    if (ev->flags & MODULE_SHARED_CACHE)
        d.flags |= SYM_DESC_SHARED_CACHE;
    d.size = ev->size;
    d.epoch = s->env.capture_id;

    SymModule sym = s->env.symbols->ops->add_module(s->env.symbols, &d);
    SessionModule *m = sym ? seg_push(&s->modules, &s->tables) : NULL;
    if (!m) {
        p->map_changes.pending = pending_before; /* unpublished slot: take it back */
        return SESSION_NONE;
    }
    m->base = ev->base;
    m->size = ev->size;
    m->load_ns = ev->time_ns;
    m->unload_ns = SESSION_TIME_OPEN;
    m->process = process;
    m->sym = sym;
    if (ev->flags & MODULE_AT_START)
        m->flags |= SESSION_MODULE_AT_START;
    if (ev->flags & MODULE_SHARED_CACHE)
        m->flags |= SESSION_MODULE_CACHE_REGION;
    return mod_count(s) - 1u;
}

void session_module_unloaded(Session *s, uint32_t process, const EventModule *ev)
{
    for (uint32_t i = mod_count(s); i-- > 0;) {
        SessionModule *m = mod_at(s, i);
        if (m->process != process || m->base != ev->base || !mod_open(m))
            continue;
        /* The change's slot comes first: if there is no room, the module
         * stays mapped and the map and its version still agree. */
        if (!add_change(s, process, ev->time_ns))
            return;
        atomic_store_release_u64(&m->unload_ns, ev->time_ns);
        return;
    }
}

void session_modules_end(Session *s, uint32_t process, uint64_t time_ns)
{
    bool any = false;
    for (uint32_t i = mod_count(s); i-- > 0;) {
        SessionModule *m = mod_at(s, i);
        if (m->process == process && mod_open(m)) {
            any = true;
            break;
        }
    }
    if (!any || !add_change(s, process, time_ns))
        return;
    for (uint32_t i = mod_count(s); i-- > 0;) {
        SessionModule *m = mod_at(s, i);
        if (m->process == process && mod_open(m))
            atomic_store_release_u64(&m->unload_ns, time_ns);
    }
}

static bool mapped_at(const SessionModule *m, uint64_t t)
{
    return m->load_ns <= t && t < atomic_load_acquire_u64(&m->unload_ns);
}

static bool sized_has(const SessionModule *m, uint64_t addr)
{
    return m->size != 0 && addr >= m->base && addr - m->base < m->size;
}

/* A module of unknown size covers its base up to the next mapped module's
 * base. Several sized modules mapping addr: the latest loaded. */
uint32_t session_module_find(const Session *s, uint32_t process, uint64_t addr, uint64_t time_ns)
{
    SessionModuleIndex *ix = s->modindex;
    uint32_t slot = process % MODCACHE_SLOTS;
    if (ix && ix->process[slot] == process) {
        /* A newer module mapping addr beats the cached one; scan those. */
        uint32_t cached = ix->module[slot];
        for (uint32_t i = mod_count(s); i-- > cached + 1u;) {
            const SessionModule *m = mod_at(s, i);
            if (m->process == process && sized_has(m, addr) && mapped_at(m, time_ns)) {
                ix->module[slot] = i;
                return i;
            }
        }
        const SessionModule *m = mod_at(s, cached);
        if (sized_has(m, addr) && mapped_at(m, time_ns))
            return cached;
    }

    /* Newest first: the latest sized module that maps addr wins. Meanwhile
     * track the unsized candidate (greatest base at or below addr); it holds
     * only if no other mapped module starts between its base and addr. */
    uint32_t unsized = SESSION_NONE;
    uint64_t unsized_base = 0;
    for (uint32_t i = mod_count(s); i-- > 0;) {
        const SessionModule *m = mod_at(s, i);
        if (m->process != process || !mapped_at(m, time_ns))
            continue;
        if (m->size != 0) {
            if (sized_has(m, addr)) {
                if (ix) {
                    ix->process[slot] = process;
                    ix->module[slot] = i;
                }
                return i;
            }
        } else if (m->base <= addr && (unsized == SESSION_NONE || m->base > unsized_base)) {
            unsized = i;
            unsized_base = m->base;
        }
    }
    if (unsized == SESSION_NONE)
        return SESSION_NONE;
    for (uint32_t i = mod_count(s); i-- > 0;) {
        const SessionModule *m = mod_at(s, i);
        if (m->process == process && mapped_at(m, time_ns) && m->base > unsized_base && m->base <= addr)
            return SESSION_NONE; /* another module starts before addr: this one ended there */
    }
    return unsized;
}
