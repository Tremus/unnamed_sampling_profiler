/* The symbols-backed AggResolver (src/session/agg_resolver.c) over a fake
 * SymbolsOps and a hand-built module map. */
#include <stdio.h>
#include <string.h>

#include "session/agg_resolver.h"

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

typedef struct {
    Symbols  base;
    uint64_t generation;
    uint32_t import_calls;
} FSyms;

/* modules: 1 user exe, 2 and 3 two builds of "lib.dylib", 4 a cache region, 5 system lib */
static void set_frame(SymFrame *f, const char *name, uint64_t start, uint32_t flags)
{
    memset(f, 0, sizeof *f);
    f->name = name;
    f->name_len = (uint32_t)strlen(name);
    f->func_start = start;
    f->flags = flags;
}

static SymStatus f_lookup(Symbols *s, SymModule m, uint64_t off, uint32_t flags, SymLookup *out)
{
    (void)s;
    memset(out, 0, sizeof *out);
    out->asked = out->module = m;
    out->offset = out->image_offset = off;
    snprintf(out->fallback, sizeof out->fallback, "mod%u+0x%llx", m, (unsigned long long)off);
    if (flags & SYM_LOOKUP_RETURN_ADDRESS)
        off--;
    if (m == 0 || m > 6)
        return SYM_INVALID;
    if (m == 6) { /* an image inside a read cache: NO_FUNC, answered for image 5 */
        out->module = 5;
        out->image_offset = off >= 0x1000 ? off - 0x1000 : off;
        return SYM_NO_FUNC;
    }
    if (m == 4)
        return SYM_PENDING;
    if (m == 1 && off == 0x900) {
        set_frame(&out->frames[0], "DYLD-STUB$$foo", 0x900, SYM_FRAME_STUB);
        out->frames[0].stub_target = "foo";
        out->frames[0].stub_library = "lib.dylib";
        out->frames[0].stub_library_kind = SYM_LIB_NAMED;
        out->count = 1;
        return SYM_RESOLVED;
    }
    if (m == 1 && off >= 0x100 && off < 0x200) {
        if (off >= 0x140) { /* two inlined frames: inl2 inside inl1 inside main */
            set_frame(&out->frames[0], "inl2", 0x100, SYM_FRAME_INLINED);
            out->frames[0].decl_file = "y.c";
            out->frames[0].decl_line = 9;
            set_frame(&out->frames[1], "inl1", 0x100, SYM_FRAME_INLINED);
            out->frames[1].decl_file = "x.c";
            out->frames[1].decl_line = 5;
            set_frame(&out->frames[2], "main", 0x100, 0);
            out->count = 3;
        } else if (off >= 0x120) { /* inlined "inl" in main */
            set_frame(&out->frames[0], "inl", 0x100, SYM_FRAME_INLINED);
            out->frames[0].decl_file = "x.c";
            out->frames[0].decl_line = 7;
            set_frame(&out->frames[1], "main", 0x100, 0);
            out->count = 2;
        } else {
            set_frame(&out->frames[0], "main", 0x100, 0);
            out->count = 1;
        }
        return SYM_RESOLVED;
    }
    if ((m == 2 || m == 3 || m == 5) && off >= 0x40 && off < 0x80) {
        set_frame(&out->frames[0], "foo", 0x40, 0);
        out->count = 1;
        return SYM_RESOLVED;
    }
    return SYM_NO_FUNC;
}

static SymStatus f_resolve_import(Symbols *s, const SymModule *images, uint32_t n, SymModule from,
                                  uint32_t kind, const char *library, const char *symbol, SymRange *out)
{
    FSyms *f = (FSyms *)s;
    (void)from;
    f->import_calls++;
    if (f->generation == 1)
        return SYM_PENDING; /* an image needed is not read yet */
    if (kind != SYM_LIB_NAMED || strcmp(library, "lib.dylib") != 0 || strcmp(symbol, "foo") != 0)
        return SYM_NO_FUNC;
    for (uint32_t i = 0; i < n; i++)
        if (images[i] == 2 || images[i] == 3) { /* both claim the install name */
            out->module = images[i];
            out->start = 0x40;
            return SYM_RESOLVED;
        }
    return SYM_NO_FUNC;
}

static uint64_t f_generation(const Symbols *s) { return ((const FSyms *)s)->generation; }

static int f_module_info(const Symbols *s, SymModule m, SymModuleInfo *out)
{
    (void)s;
    memset(out, 0, sizeof *out);
    if (m == 0 || m > 6)
        return 0;
    if (m == 4) out->flags = SYM_MODULE_CACHE_REGION;
    if (m == 5) out->flags = SYM_MODULE_SYSTEM;
    return 1;
}

static const SymbolsOps f_ops = {
    .lookup = f_lookup, .resolve_import = f_resolve_import,
    .generation = f_generation, .module_info = f_module_info,
};

static SessionNode *rnode(Session *s, uint64_t addr, uint32_t parent, uint16_t depth, uint32_t module,
                          uint16_t flags)
{
    SessionNode *n = seg_push(&s->nodes, &s->tables);
    n->addr = addr;
    n->parent = parent;
    n->module = module;
    n->process = 0;
    n->depth = depth;
    n->flags = flags;
    return n;
}

static SessionModule *rmod(Session *s, uint64_t base, uint64_t load, uint64_t unload, SymModule sym)
{
    SessionModule *m = seg_push(&s->modules, &s->tables);
    memset(m, 0, sizeof *m);
    m->base = base;
    m->load_ns = load;
    m->unload_ns = unload;
    m->sym = sym;
    return m;
}

static AggFrameRef stub_ref(uint64_t t)
{
    AggFrameRef r = { 0x900, t, 1, 0 };
    return r;
}

int test_agg_resolver(void)
{
    int failures = 0;
    Session s;
    FSyms fs;
    memset(&s, 0, sizeof s);
    memset(&fs, 0, sizeof fs);
    fs.base.ops = &f_ops;
    fs.generation = 1;
    arena_init(&s.tables, (size_t)64 << 20);
    arena_init(&s.data, (size_t)64 << 20);
    seg_init(&s.processes, sizeof(SessionProcess), 2);
    seg_init(&s.threads, sizeof(SessionThread), 2);
    seg_init(&s.modules, sizeof(SessionModule), 2);
    seg_init(&s.nodes, sizeof(SessionNode), 4);
    seg_init(&s.cpu_samples, sizeof(SessionCpuSample), 4);
    seg_init(&s.marks, sizeof(SessionMark), 2);
    SessionProcess *pr = seg_push(&s.processes, &s.tables);
    pr->pid = 7;
    seg_init(&pr->map_changes, sizeof(SessionMapChange), 2);
    SessionThread *th = seg_push(&s.threads, &s.tables);
    th->tid = 70;
    seg_init(&th->transitions, sizeof(SessionTransition), 2);
    SessionMark *mk = seg_push(&s.marks, &s.data);
    mk->time_ns = 1;
    mk->kind = SESSION_MARK_STARTED;
    mk->value = 1000;

    /* the exe and libA are mapped from the start; libA is dlclosed at 5000 and
     * libB (same install name) loaded at 6000 */
    rmod(&s, 0x10000, 0, SESSION_TIME_OPEN, 1);
    rmod(&s, 0x20000, 0, 5000, 2);
    rmod(&s, 0x30000, 6000, SESSION_TIME_OPEN, 3);
    SessionMapChange *mc;
    uint64_t times[3] = { 0, 5000, 6000 };
    for (int i = 0; i < 3; i++) {
        mc = seg_push(&pr->map_changes, &s.tables);
        mc->time_ns = times[i];
    }

    rnode(&s, 0, SESSION_NONE, 0, SESSION_NONE, SESSION_NODE_ROOT);          /* 0 */
    rnode(&s, 0x10100 + 4, 0, 1, 0, SESSION_NODE_RETURN);                    /* 1 main */
    rnode(&s, 0x10900, 1, 2, 0, 0);                                          /* 2 stub leaf */
    uint64_t st[] = { 1000, 1500, 5500, 7000 };
    for (int i = 0; i < 4; i++) {
        SessionCpuSample *c = seg_push(&s.cpu_samples, &s.data);
        c->time_ns = st[i]; c->node = 2; c->thread = 0;
    }
    seg_publish(&s.processes);
    seg_publish(&s.threads);
    seg_publish(&s.modules);
    seg_publish(&s.nodes);
    seg_publish(&s.cpu_samples);
    seg_publish(&s.marks);
    seg_publish(&pr->map_changes);
    atomic_store_release_u64(&s.published_ns, 100000);

    AggSymResolver *sr = agg_sym_resolver_create(&fs.base, &s);
    CHECK(sr != NULL);
    if (!sr)
        return failures + 1;
    const AggResolver *r = agg_sym_resolver(sr);
    AggFuncKey k[4];

    /* a stub before the dlclose, in the gap, and after the dlopen of the second build */
    AggFrameRef f1 = stub_ref(1000), f1b = stub_ref(1500), f2 = stub_ref(5500), f3 = stub_ref(7000);
    /* generation 1: the answer is pending, so the stub keeps its own key, marked provisional */
    CHECK(r->frames(r->ctx, &f1, AGG_RESOLVE_STUBS, k, 4) == 1);
    CHECK(k[0].module == 1 && k[0].start == 0x900 && (k[0].flags & AGG_FUNC_PROVISIONAL));
    CHECK(fs.import_calls == 1);
    fs.generation = 2; /* the image got read: it now folds, without the flag */
    fs.import_calls = 0;
    uint64_t base_calls = agg_sym_resolver_import_calls(sr);
    CHECK(r->frames(r->ctx, &f1, AGG_RESOLVE_STUBS, k, 4) == 1);
    CHECK(k[0].module == 2 && k[0].start == 0x40 && !(k[0].flags & AGG_FUNC_PROVISIONAL));
    CHECK(r->frames(r->ctx, &f1b, AGG_RESOLVE_STUBS, k, 4) == 1 && k[0].module == 2);
    CHECK(agg_sym_resolver_import_calls(sr) == base_calls + 1 && fs.import_calls == 1); /* same version: cached */
    CHECK(r->frames(r->ctx, &f2, AGG_RESOLVE_STUBS, k, 4) == 1);
    CHECK(k[0].module == 1 && k[0].start == 0x900); /* nothing exports it: the stub's own identity */
    CHECK(r->frames(r->ctx, &f3, AGG_RESOLVE_STUBS, k, 4) == 1);
    CHECK(k[0].module == 3 && k[0].start == 0x40);
    CHECK(fs.import_calls == 3);
    CHECK(r->frames(r->ctx, &f3, AGG_RESOLVE_STUBS, k, 4) == 1 && fs.import_calls == 3);
    /* the generation advances: the cache is dropped */
    fs.generation++;
    CHECK(r->frames(r->ctx, &f1, AGG_RESOLVE_STUBS, k, 4) == 1 && k[0].module == 2);
    CHECK(fs.import_calls == 4);
    /* without the flag the stub keeps its identity and never asks */
    CHECK(r->frames(r->ctx, &f1, 0, k, 4) == 1 && k[0].module == 1 && k[0].start == 0x900);
    CHECK(fs.import_calls == 4);

    /* inlined frames: the real function first, then inward */
    AggFrameRef fi = { 0x124, 1000, 1, 0 };
    CHECK(r->frames(r->ctx, &fi, 0, k, 4) == 1 && k[0].module == 1 && k[0].start == 0x100);
    CHECK(r->frames(r->ctx, &fi, AGG_RESOLVE_INLINED, k, 4) == 2);
    CHECK(k[0].start == 0x100 && !(k[0].flags & AGG_FUNC_INLINED));
    CHECK((k[1].flags & AGG_FUNC_INLINED) && strcmp(k[1].inl_name, "inl") == 0 &&
          strcmp(k[1].inl_file, "x.c") == 0 && k[1].inl_line == 7);
    AggFrameRef f2i = { 0x144, 1000, 1, 0 };
    CHECK(r->frames(r->ctx, &f2i, AGG_RESOLVE_INLINED, k, 4) == 3);
    CHECK(k[0].start == 0x100 && !(k[0].flags & AGG_FUNC_INLINED));
    CHECK(strcmp(k[1].inl_name, "inl1") == 0 && k[1].inl_line == 5);  /* outer first */
    CHECK(strcmp(k[2].inl_name, "inl2") == 0 && k[2].inl_line == 9);  /* innermost last */
    /* a return address looks up offset - 1 */
    AggFrameRef fr = { 0x100, 1000, 1, 0 };
    CHECK(r->frames(r->ctx, &fr, 0, k, 4) == 1 && k[0].start == 0x100);
    CHECK(r->frames(r->ctx, &fr, AGG_RESOLVE_RETURN, k, 4) == 1 && !(k[0].flags & AGG_FUNC_NO_MODULE) &&
          k[0].module == 1 && k[0].start == 0x100 /* NO_FUNC at 0xff: keyed by its address */);

    /* pending and unknown modules */
    AggFrameRef fp = { 0x10, 1000, 4, 0 };
    CHECK(r->frames(r->ctx, &fp, 0, k, 4) == 1 && (k[0].flags & AGG_FUNC_PROVISIONAL) && k[0].module == 4 &&
          k[0].start == 0x10);
    AggFrameRef fx = { 0x10, 1000, 99, 0 };
    CHECK(r->frames(r->ctx, &fx, 0, k, 4) == 1 && (k[0].flags & AGG_FUNC_NO_MODULE));
    /* no function in an image inside a read cache: keyed by the image and its own offset */
    AggFrameRef fc = { 0x1077, 1000, 6, 0 };
    CHECK(r->frames(r->ctx, &fc, 0, k, 4) == 1 && k[0].module == 5 && k[0].start == 0x77 &&
          !(k[0].flags & (AGG_FUNC_NO_MODULE | AGG_FUNC_PROVISIONAL)));
    /* it has no name: a search tests the fallback text, not a fresh lookup at that offset */
    CHECK(!r->name_matches(r->ctx, &k[0], "foo", 3));
    CHECK(r->is_system(r->ctx, 4) && r->is_system(r->ctx, 5));
    CHECK(!r->is_system(r->ctx, 1) && !r->is_system(r->ctx, 2));

    /* names */
    AggFuncKey fk = { 0x40, NULL, NULL, 3, 0, 0, 0 };
    CHECK(r->name_matches(r->ctx, &fk, "oo", 2) && !r->name_matches(r->ctx, &fk, "zz", 2));
    AggFuncKey sk = { 0x900, NULL, NULL, 1, 0, 0, 0 };
    CHECK(r->name_matches(r->ctx, &sk, "DYLD-STUB$$fo", 13));
    AggFuncKey ik = { 0, "inl", "x.c", 1, 7, AGG_FUNC_INLINED, 0 };
    CHECK(r->name_matches(r->ctx, &ik, "nl", 2) && !r->name_matches(r->ctx, &ik, "main", 4));
    CHECK(r->generation(r->ctx) == fs.generation);

    /* a call tree built through the adapter: four samples of one stub leaf */
    SessionSnapshot snap;
    session_snapshot(&s, &snap);
    SessionQuery q;
    memset(&q, 0, sizeof q);
    q.end_ns = SESSION_TIME_OPEN;
    q.mode = QUERY_ON_CPU;
    q.flags = QUERY_FOLD_STUBS;
    AggProfile *p = agg_profile_create(&q, 1);
    CHECK(p && agg_profile_fold(p, &s, &snap, r, NULL) == AGG_DONE);
    if (p) {
        const AggTreeNode *root = seg_at(&p->tree, 0);
        CHECK(root->total_samples == 4);
        /* leaves under main: libA foo (2 samples), the stub itself (1), libB foo (1) */
        uint32_t main_n = ((const AggTreeNode *)seg_at(&p->tree, root->first_child))->first_child;
        uint32_t seen = 0;
        for (uint32_t c = ((const AggTreeNode *)seg_at(&p->tree, main_n))->first_child; c != SESSION_NONE;
             c = ((const AggTreeNode *)seg_at(&p->tree, c))->next_sibling) {
            const AggTreeNode *n = seg_at(&p->tree, c);
            const AggFunction *f = seg_at(&p->functions, n->func);
            seen++;
            if (f->key.module == 2) CHECK(n->self_samples == 2);
            else if (f->key.module == 1 && f->key.start == 0x900) CHECK(n->self_samples == 1);
            else if (f->key.module == 3) CHECK(n->self_samples == 1);
            else CHECK(0);
        }
        CHECK(seen == 3);
    }
    agg_profile_release(p);

    /* search "foo" with folding keeps the three folded or stub-named stacks; unfolded, the
     * stub's name DYLD-STUB$$foo also contains it */
    q.search = "foo";
    q.search_len = 3;
    p = agg_profile_create(&q, 1);
    CHECK(p && agg_profile_fold(p, &s, &snap, r, NULL) == AGG_DONE);
    if (p)
        CHECK(((const AggTreeNode *)seg_at(&p->tree, 0))->total_samples == 4);
    agg_profile_release(p);
    q.search = "main";
    q.search_len = 4;
    q.flags = 0;
    p = agg_profile_create(&q, 1);
    CHECK(p && agg_profile_fold(p, &s, &snap, r, NULL) == AGG_DONE);
    if (p)
        CHECK(((const AggTreeNode *)seg_at(&p->tree, 0))->total_samples == 4);
    agg_profile_release(p);

    agg_sym_resolver_destroy(sr);
    arena_release(&s.tables);
    arena_release(&s.data);
    return failures;
}
