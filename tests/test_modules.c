/* Time-aware module map (src/session/modules.c) over a Session built by hand. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "session/session.h"

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* Fake Symbols: the same path (or id) gives the same id. */
typedef struct {
    Symbols  base;
    char     keys[16][64];
    uint32_t count;
    uint32_t last_flags, last_epoch, last_id_kind, last_id_len;
    bool     fail;
} FakeSyms;

static SymModule fake_add_module(Symbols *s, const SymModuleDesc *d)
{
    FakeSyms *f = (FakeSyms *)s;
    char key[64];
    snprintf(key, sizeof key, "%.*s", (int)d->path_len, d->path);
    if (f->fail)
        return 0;
    f->last_flags = d->flags;
    f->last_epoch = d->epoch;
    f->last_id_kind = d->id_kind;
    f->last_id_len = d->id_len;
    for (uint32_t i = 0; i < f->count; i++)
        if (strcmp(f->keys[i], key) == 0)
            return i + 1u;
    strcpy(f->keys[f->count], key);
    return ++f->count;
}

static const SymbolsOps fake_ops = { .add_module = fake_add_module };

static void fixture_init(Session *s, FakeSyms *f, uint32_t nprocs)
{
    memset(s, 0, sizeof *s);
    memset(f, 0, sizeof *f);
    f->base.ops = &fake_ops;
    arena_init(&s->tables, (size_t)64 << 20);
    arena_init(&s->data, (size_t)64 << 20);
    seg_init(&s->modules, sizeof(SessionModule), 2);
    seg_init(&s->processes, sizeof(SessionProcess), 2);
    s->env.symbols = &f->base;
    s->env.capture_id = 7;
    for (uint32_t i = 0; i < nprocs; i++) {
        SessionProcess *p = seg_push(&s->processes, &s->tables);
        p->pid = 100 + i;
        seg_init(&p->map_changes, sizeof(SessionMapChange), 2);
    }
    seg_publish(&s->processes);
}

static void fixture_publish(Session *s)
{
    seg_publish(&s->modules);
    for (uint32_t i = 0; i < s->processes.pending; i++)
        seg_publish(&((SessionProcess *)seg_at(&s->processes, i))->map_changes);
}

static EventModule *ev_make(const char *path, uint64_t t, uint64_t base, uint64_t size, uint32_t flags)
{
    size_t n = strlen(path);
    EventModule *e = calloc(1, sizeof *e + n + 1);
    e->time_ns = t;
    e->base = base;
    e->size = size;
    e->flags = flags;
    e->path_len = (uint32_t)n;
    memcpy(e->path, path, n);
    return e;
}

static uint32_t load(Session *s, uint32_t proc, const char *path, uint64_t t, uint64_t base,
                     uint64_t size, uint32_t flags)
{
    EventModule *e = ev_make(path, t, base, size, flags);
    if (flags & MODULE_SHARED_CACHE) { /* the cache region carries its UUID */
        e->id_kind = MODULE_ID_MACHO_UUID;
        e->id_len = 16;
        memset(e->id, 0xAB, 16);
    }
    uint32_t r = session_module_loaded(s, proc, e);
    free(e);
    return r;
}

static void unload(Session *s, uint32_t proc, uint64_t t, uint64_t base)
{
    EventModule *e = ev_make("", t, base, 0, 0);
    session_module_unloaded(s, proc, e);
    free(e);
}

static uint32_t ver(Session *s, uint32_t proc, uint64_t t)
{
    return session_map_version(s, proc, t);
}

int test_modules(void)
{
    int failures = 0;
    Session s;
    FakeSyms f;
    fixture_init(&s, &f, 2);

    /* Load: two modules in process 0, one in process 1 at the same range. */
    uint32_t exe = load(&s, 0, "/bin/app", 100, 0x1000, 0x1000, MODULE_AT_START);
    uint32_t lib = load(&s, 0, "/lib/liba.dylib", 200, 0x4000, 0x2000, 0);
    uint32_t other = load(&s, 1, "/bin/other", 150, 0x1000, 0x1000, 0);
    fixture_publish(&s);
    CHECK(exe == 0 && lib == 1 && other == 2);
    CHECK(f.last_epoch == 7);
    CHECK(session_module(&s, exe)->flags == SESSION_MODULE_AT_START);
    CHECK(session_module(&s, lib)->sym == 2);
    CHECK(session_module(&s, lib)->unload_ns == SESSION_TIME_OPEN);

    CHECK(session_module_find(&s, 0, 0x1000, 100) == exe);
    CHECK(session_module_find(&s, 0, 0x1fff, 500) == exe);
    CHECK(session_module_find(&s, 0, 0x2000, 500) == SESSION_NONE);
    CHECK(session_module_find(&s, 0, 0x1000, 99) == SESSION_NONE);   /* before load */
    CHECK(session_module_find(&s, 0, 0x4800, 199) == SESSION_NONE);  /* before lib */
    CHECK(session_module_find(&s, 0, 0x4800, 200) == lib);
    CHECK(session_module_find(&s, 1, 0x1000, 200) == other);         /* per process */
    CHECK(session_module_find(&s, 1, 0x1000, 149) == SESSION_NONE);
    CHECK(session_module_find(&s, 1, 0x4800, 500) == SESSION_NONE);

    /* Map versions: one change per load. */
    CHECK(ver(&s, 0, 99) == 0);
    CHECK(ver(&s, 0, 100) == 1);
    CHECK(ver(&s, 0, 199) == 1);
    CHECK(ver(&s, 0, 200) == 2);
    CHECK(ver(&s, 1, 149) == 0 && ver(&s, 1, 150) == 1);

    /* Unload the lib, then a different module reuses its range. */
    unload(&s, 0, 300, 0x4000);
    uint32_t lib2 = load(&s, 0, "/lib/libb.dylib", 400, 0x4000, 0x1000, 0);
    fixture_publish(&s);
    CHECK(lib2 == 3);
    CHECK(session_module(&s, lib)->unload_ns == 300);
    CHECK(session_module_find(&s, 0, 0x4800, 250) == lib);
    CHECK(session_module_find(&s, 0, 0x4800, 299) == lib);
    CHECK(session_module_find(&s, 0, 0x4800, 300) == SESSION_NONE);  /* the gap */
    CHECK(session_module_find(&s, 0, 0x4800, 399) == SESSION_NONE);
    CHECK(session_module_find(&s, 0, 0x4800, 400) == lib2);
    CHECK(session_module_find(&s, 0, 0x5000, 9999) == SESSION_NONE); /* past lib2's size */
    CHECK(session_module_find(&s, 0, 0x4400, 9999) == lib2);
    CHECK(session_module_find(&s, 0, 0x5800, 250) == lib);           /* lib was bigger */
    CHECK(ver(&s, 0, 299) == 2 && ver(&s, 0, 300) == 3 && ver(&s, 0, 399) == 3 && ver(&s, 0, 400) == 4);

    /* An unload matching nothing adds no change; nor one for an unmapped base. */
    unload(&s, 0, 450, 0x9000);
    unload(&s, 0, 460, 0x4000 + 0); /* lib2 is open at 0x4000: this one does unload */
    fixture_publish(&s);
    CHECK(session_module(&s, lib2)->unload_ns == 460);
    CHECK(ver(&s, 0, 1000) == 5);
    unload(&s, 0, 470, 0x4000); /* already unloaded */
    fixture_publish(&s);
    CHECK(ver(&s, 0, 1000) == 5);

    /* Unsized module covers up to the next mapped module. */
    uint32_t u = load(&s, 0, "/lib/libu.dylib", 500, 0x20000, 0, 0);
    uint32_t v = load(&s, 0, "/lib/libv.dylib", 510, 0x30000, 0x1000, 0);
    fixture_publish(&s);
    CHECK(session_module_find(&s, 0, 0x20000, 600) == u);
    CHECK(session_module_find(&s, 0, 0x2ffff, 600) == u);
    CHECK(session_module_find(&s, 0, 0x30000, 600) == v);
    CHECK(session_module_find(&s, 0, 0x30800, 600) == v);
    CHECK(session_module_find(&s, 0, 0x31000, 600) == SESSION_NONE); /* v starts between u and addr: u ended there */
    CHECK(session_module_find(&s, 0, 0x31000, 505) == u);    /* before v loaded */
    CHECK(session_module_find(&s, 0, 0x2ffff, 505) == u);
    CHECK(session_module_find(&s, 0, 0x30000, 505) == u); /* v not loaded yet */
    CHECK(session_module_find(&s, 0, 0x1fff, 600) == exe);

    /* Shared-cache region: stored once, flagged, a repeat adds nothing. */
    uint32_t before = ver(&s, 0, UINT64_MAX - 1);
    uint32_t c = load(&s, 0, "dyld_shared_cache", 520, 0x180000000ull, 0x40000000ull,
                      MODULE_SHARED_CACHE);
    CHECK(c != SESSION_NONE);
    CHECK(session_module(&s, c)->flags == SESSION_MODULE_CACHE_REGION);
    CHECK(f.last_flags == SYM_DESC_SHARED_CACHE);
    CHECK(f.last_id_kind == MODULE_ID_MACHO_UUID && f.last_id_len == 16);
    uint32_t count = s.modules.pending;
    CHECK(load(&s, 0, "dyld_shared_cache", 530, 0x180000000ull, 0x40000000ull, MODULE_SHARED_CACHE) == c);
    CHECK(s.modules.pending == count);
    /* The same cache in another process is its own instance with the same image id. */
    uint32_t c1 = load(&s, 1, "dyld_shared_cache", 540, 0x180000000ull, 0x40000000ull, MODULE_SHARED_CACHE);
    CHECK(c1 != c && session_module(&s, c1)->sym == session_module(&s, c)->sym);
    fixture_publish(&s);
    CHECK(session_module_find(&s, 0, 0x190000000ull, 600) == c);
    CHECK(session_module_find(&s, 1, 0x190000000ull, 600) == c1);
    CHECK(ver(&s, 0, UINT64_MAX - 1) == before + 1);

    /* Exec: every module of the process ends at once, one change. */
    uint32_t before_end = ver(&s, 0, UINT64_MAX - 1);
    session_modules_end(&s, 0, 700);
    fixture_publish(&s);
    CHECK(ver(&s, 0, UINT64_MAX - 1) == before_end + 1);
    CHECK(session_module(&s, exe)->unload_ns == 700);
    CHECK(session_module(&s, u)->unload_ns == 700 && session_module(&s, v)->unload_ns == 700);
    CHECK(session_module(&s, c)->unload_ns == 700);
    CHECK(session_module(&s, lib)->unload_ns == 300); /* already unloaded: unchanged */
    CHECK(session_module_find(&s, 0, 0x1000, 699) == exe);
    CHECK(session_module_find(&s, 0, 0x1000, 700) == SESSION_NONE);
    CHECK(session_module_find(&s, 0, 0x190000000ull, 700) == SESSION_NONE);
    CHECK(session_module_find(&s, 1, 0x1000, 700) == other);          /* other process untouched */
    CHECK(session_module_find(&s, 1, 0x190000000ull, 700) == c1);
    /* A second end with nothing mapped adds no change. */
    session_modules_end(&s, 0, 800);
    fixture_publish(&s);
    CHECK(ver(&s, 0, UINT64_MAX - 1) == before_end + 1);
    /* After exec the new image loads at the old base. */
    uint32_t exe2 = load(&s, 0, "/bin/app2", 710, 0x1000, 0x1000, 0);
    uint32_t c2 = load(&s, 0, "dyld_shared_cache", 711, 0x180000000ull, 0x40000000ull, MODULE_SHARED_CACHE);
    fixture_publish(&s);
    CHECK(c2 != c);
    CHECK(session_module_find(&s, 0, 0x1000, 705) == SESSION_NONE);
    CHECK(session_module_find(&s, 0, 0x1000, 710) == exe2);
    CHECK(session_module_find(&s, 0, 0x1000, 699) == exe);
    CHECK(ver(&s, 0, UINT64_MAX - 1) == before_end + 3);

    /* add_module failing (id 0) adds no instance and no change. */
    {
        uint32_t m_before = s.modules.pending, c_before = ver(&s, 1, UINT64_MAX - 1);
        f.fail = true;
        CHECK(load(&s, 1, "/lib/nope", 900, 0x8000, 0x1000, 0) == SESSION_NONE);
        f.fail = false;
        fixture_publish(&s);
        CHECK(s.modules.pending == m_before && ver(&s, 1, UINT64_MAX - 1) == c_before);
        CHECK(load(&s, 1, "/lib/yes", 901, 0x8000, 0x1000, 0) == m_before);
        fixture_publish(&s);
        CHECK(ver(&s, 1, UINT64_MAX - 1) == c_before + 1);
    }
    /* Overlap: a newer module covers part of an older one's range. Results
     * must not depend on which lookups ran before (the cache). */
    {
        Session s2; FakeSyms f2;
        fixture_init(&s2, &f2, 1);
        uint32_t a = load(&s2, 0, "/lib/A", 100, 0x1000, 0x2000, 0);
        uint32_t b = load(&s2, 0, "/lib/B", 200, 0x1000, 0x1000, 0);
        CHECK(session_module_find(&s2, 0, 0x1800, 150) == a);
        CHECK(session_module_find(&s2, 0, 0x1800, 250) == b);
        CHECK(session_module_find(&s2, 0, 0x1800, 150) == a);
        CHECK(session_module_find(&s2, 0, 0x2800, 250) == a);
        arena_release(&s2.tables); arena_release(&s2.data);

        /* At-attach snapshot (time 50) overlapped by a later load, then unloaded. */
        fixture_init(&s2, &f2, 1);
        a = load(&s2, 0, "/lib/old", 50, 0x10000, 0x4000, MODULE_AT_START);
        CHECK(session_module_find(&s2, 0, 0x11000, 60) == a);
        b = load(&s2, 0, "/lib/new", 300, 0x10000, 0x2000, 0);
        CHECK(session_module_find(&s2, 0, 0x11000, 400) == b);
        CHECK(session_module_find(&s2, 0, 0x13000, 400) == a);
        unload(&s2, 0, 500, 0x10000); /* newest open at that base: b */
        CHECK(session_module_find(&s2, 0, 0x11000, 600) == a);
        CHECK(session_module_find(&s2, 0, 0x11000, 400) == b);
        /* Same answers with no prior lookups (fresh cache). */
        s2.modindex = NULL;
        CHECK(session_module_find(&s2, 0, 0x11000, 400) == b);
        CHECK(session_module_find(&s2, 0, 0x11000, 60) == a);
        arena_release(&s2.tables); arena_release(&s2.data);
    }

    /* Reader helper: images mapped at a time, in load order. */
    {
        SessionSnapshot snap;
        fixture_publish(&s);
        s.published_ns = 100000;
        session_snapshot(&s, &snap);
        uint32_t out[16];
        uint32_t n = session_modules_at(&s, &snap, 0, 505, out, 16);
        CHECK(n == 2 && out[0] == exe && out[1] == u);
        n = session_modules_at(&s, &snap, 0, 650, out, 16);
        CHECK(n == 4 && out[0] == exe && out[1] == u && out[2] == v && out[3] == c);
        n = session_modules_at(&s, &snap, 0, 650, out, 2);
        CHECK(n == 4 && out[1] == u);
        n = session_modules_at(&s, &snap, 0, 750, out, 16);
        CHECK(n == 2 && out[0] == exe2 && out[1] == c2);
        n = session_modules_at(&s, &snap, 1, 750, out, 16);
        CHECK(n == 2 && out[0] == other && out[1] == c1);
        n = session_modules_at(&s, &snap, 0, 50, out, 16);
        CHECK(n == 0);
    }

    arena_release(&s.tables);
    arena_release(&s.data);
    return failures;
}
