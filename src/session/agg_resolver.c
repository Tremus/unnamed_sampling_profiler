/* Symbols-backed AggResolver (T2f), see agg_resolver.h. */
#include <string.h>

#include "session/agg_resolver.h"

#define CACHE_CAP   4096u          /* power of two */
#define IMAGES_MAX  8192u

typedef struct {
    uint64_t func_start;    /* the stub's */
    uint64_t start;         /* answer */
    uint32_t process;
    uint32_t version;
    uint32_t stub_module;
    uint32_t module;        /* answer: 0 = not folded */
    uint32_t used;
    uint32_t flags;         /* answer key flags (AGG_FUNC_PROVISIONAL when pending) */
} CacheEntry;

struct AggSymResolver {
    Arena        arena;
    AggResolver  r;
    Symbols     *sym;
    const Session *s;
    CacheEntry  *cache;
    uint32_t     cache_n;
    uint64_t     cache_gen;
    uint32_t    *idx;       /* IMAGES_MAX scratch */
    SymModule   *images;    /* IMAGES_MAX scratch */
    uint64_t     import_calls;
};

static uint64_t mix(uint64_t x)
{
    x ^= x >> 33; x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

static CacheEntry *cache_slot(AggSymResolver *a, uint32_t process, uint32_t version,
                              uint32_t stub_module, uint64_t func_start)
{
    uint64_t h = mix(((uint64_t)process << 32 | version) ^ mix(((uint64_t)stub_module << 32) ^ func_start));
    for (uint32_t pos = (uint32_t)h & (CACHE_CAP - 1u);; pos = (pos + 1u) & (CACHE_CAP - 1u)) {
        CacheEntry *e = &a->cache[pos];
        if (!e->used ||
            (e->process == process && e->version == version && e->stub_module == stub_module &&
             e->func_start == func_start))
            return e;
    }
}

static void cache_check_generation(AggSymResolver *a)
{
    uint64_t g = a->sym->ops->generation ? a->sym->ops->generation(a->sym) : 0;
    if (g != a->cache_gen || a->cache_n * 2u > CACHE_CAP) {
        memset(a->cache, 0, (size_t)CACHE_CAP * sizeof *a->cache);
        a->cache_n = 0;
        a->cache_gen = g;
    }
}

/* NO_FUNC keys carry key.reserved = 1: they have no name, so name_matches
 * tests the fallback text and never looks the address up again (the lookup
 * may have been of a return address, which name_matches cannot know). */
static void key_unresolved(AggFuncKey *k, const SymLookup *lk, const AggFrameRef *fr, SymStatus st)
{
    memset(k, 0, sizeof *k);
    if (st == SYM_INVALID || !lk->asked) {
        k->flags = AGG_FUNC_NO_MODULE;
        k->start = fr->offset;
    } else if (st == SYM_PENDING) {
        k->flags = AGG_FUNC_PROVISIONAL;
        k->module = lk->asked;
        k->start = fr->offset;
    } else { /* SYM_NO_FUNC: final; the image inside a read cache, its own offset */
        k->module = lk->module ? lk->module : lk->asked;
        k->start = lk->module ? lk->image_offset : fr->offset;
        k->reserved = 1;
    }
}

/* Where the stub's import lands, cached. Fills *key; true when folded. */
static void fold_stub(AggSymResolver *a, const AggFrameRef *fr, const SymLookup *lk,
                      const SymFrame *stub, AggFuncKey *key)
{
    const Session *s = a->s;
    memset(key, 0, sizeof *key);
    key->module = lk->module;
    key->start = stub->func_start;
    if (fr->process >= seg_count(&s->processes))
        return;
    uint32_t version = session_map_version(s, fr->process, fr->time_ns);
    CacheEntry *e = cache_slot(a, fr->process, version, lk->module, stub->func_start);
    if (!e->used) {
        SessionSnapshot snap;
        session_snapshot(s, &snap);
        uint32_t n = session_modules_at(s, &snap, fr->process, fr->time_ns, a->idx, IMAGES_MAX);
        if (n > IMAGES_MAX)
            return; /* too many to list: keep the stub's own identity, no cache */
        for (uint32_t i = 0; i < n; i++)
            a->images[i] = session_module(s, a->idx[i])->sym;
        SymRange out;
        memset(&out, 0, sizeof out);
        a->import_calls++;
        SymStatus st = a->sym->ops->resolve_import(a->sym, a->images, n, lk->module,
                                                   stub->stub_library_kind, stub->stub_library,
                                                   stub->stub_target, &out);
        e->used = 1;
        e->process = fr->process;
        e->version = version;
        e->stub_module = lk->module;
        e->func_start = stub->func_start;
        e->module = 0;
        e->flags = 0;
        if (st == SYM_RESOLVED) {
            e->module = out.module;
            e->start = out.start;
        } else if (st == SYM_PENDING) {
            e->flags = AGG_FUNC_PROVISIONAL;
        }
        a->cache_n++;
    }
    if (e->module) {
        key->module = e->module;
        key->start = e->start;
    }
    key->flags = e->flags;
}

static uint32_t sr_frames(void *ctx, const AggFrameRef *fr, uint32_t flags, AggFuncKey *out, uint32_t max)
{
    AggSymResolver *a = ctx;
    Symbols *sym = a->sym;
    SymLookup lk;
    memset(out, 0, sizeof *out);
    SymStatus st = sym->ops->lookup(sym, fr->module, fr->offset,
                                    (flags & AGG_RESOLVE_RETURN) ? SYM_LOOKUP_RETURN_ADDRESS : 0u, &lk);
    if (st != SYM_RESOLVED || lk.count == 0) {
        key_unresolved(&out[0], &lk, fr, st);
        return 1;
    }
    const SymFrame *real = &lk.frames[lk.count - 1];
    if ((flags & AGG_RESOLVE_STUBS) && (real->flags & SYM_FRAME_STUB) && real->stub_target &&
        real->stub_library && sym->ops->resolve_import) {
        cache_check_generation(a);
        fold_stub(a, fr, &lk, real, &out[0]);
        return 1;
    }
    out[0].module = lk.module;
    out[0].start = real->func_start;
    uint32_t n = 1;
    if (flags & AGG_RESOLVE_INLINED)
        for (uint32_t i = lk.count - 1; i-- > 0 && n < max;) {
            const SymFrame *f = &lk.frames[i];
            memset(&out[n], 0, sizeof out[n]);
            out[n].flags = AGG_FUNC_INLINED;
            out[n].module = lk.module;
            out[n].inl_name = f->name;
            out[n].inl_file = f->decl_file;
            out[n].inl_line = f->decl_line;
            n++;
        }
    return n;
}

static bool sr_is_system(void *ctx, SymModule m)
{
    AggSymResolver *a = ctx;
    SymModuleInfo mi;
    if (!a->sym->ops->module_info || !a->sym->ops->module_info(a->sym, m, &mi))
        return false;
    return (mi.flags & (SYM_MODULE_SYSTEM | SYM_MODULE_CACHE_REGION)) != 0;
}

static bool contains(const char *h, size_t hl, const char *t, uint32_t tl)
{
    for (size_t o = 0; o + tl <= hl; o++)
        if (memcmp(h + o, t, tl) == 0)
            return true;
    return false;
}

static bool sr_name_matches(void *ctx, const AggFuncKey *k, const char *text, uint32_t len)
{
    AggSymResolver *a = ctx;
    if (k->flags & AGG_FUNC_INLINED)
        return k->inl_name && contains(k->inl_name, strlen(k->inl_name), text, len);
    SymLookup lk;
    SymStatus st = a->sym->ops->lookup(a->sym, k->module, k->start, 0, &lk);
    if (k->reserved == 0 && st == SYM_RESOLVED && lk.count)
        return contains(lk.frames[lk.count - 1].name, lk.frames[lk.count - 1].name_len, text, len);
    return contains(lk.fallback, strlen(lk.fallback), text, len);
}

static uint64_t sr_generation(void *ctx)
{
    AggSymResolver *a = ctx;
    return a->sym->ops->generation ? a->sym->ops->generation(a->sym) : 0;
}

static bool sr_leaf_caller(void *ctx, const AggFrameRef *leaf)
{
    AggSymResolver *a = ctx;
    uint32_t state = SYM_LEAF_UNKNOWN;
    if (!a->sym->ops->leaf_state ||
        a->sym->ops->leaf_state(a->sym, leaf->module, leaf->offset, &state) != SYM_RESOLVED)
        return false;
    return state == SYM_LEAF_LINK;
}

/* For a shared-cache region once read, the offset inside the image the
 * address falls in; the lookup also says which image (SymLookup.module). */
static uint64_t sr_image_offset(void *ctx, const AggFrameRef *fr, uint32_t flags)
{
    AggSymResolver *a = ctx;
    SymLookup lk;
    SymStatus st = a->sym->ops->lookup(a->sym, fr->module, fr->offset,
                                       (flags & AGG_RESOLVE_RETURN) ? SYM_LOOKUP_RETURN_ADDRESS : 0u, &lk);
    return st != SYM_INVALID && lk.module ? lk.image_offset : fr->offset;
}

AggSymResolver *agg_sym_resolver_create(Symbols *sym, const Session *s)
{
    Arena ar;
    if (!sym || !s || !arena_init(&ar, (size_t)16 << 20))
        return NULL;
    AggSymResolver *a = arena_push(&ar, sizeof *a);
    if (!a) {
        arena_release(&ar);
        return NULL;
    }
    memset(a, 0, sizeof *a);
    a->arena = ar;
    a->sym = sym;
    a->s = s;
    a->cache = arena_push(&a->arena, (size_t)CACHE_CAP * sizeof *a->cache);
    a->idx = arena_push(&a->arena, (size_t)IMAGES_MAX * sizeof *a->idx);
    a->images = arena_push(&a->arena, (size_t)IMAGES_MAX * sizeof *a->images);
    if (!a->cache || !a->idx || !a->images) {
        Arena tmp = a->arena;
        arena_release(&tmp);
        return NULL;
    }
    memset(a->cache, 0, (size_t)CACHE_CAP * sizeof *a->cache);
    a->cache_gen = sr_generation(a);
    a->r.ctx = a;
    a->r.frames = sr_frames;
    a->r.is_system = sr_is_system;
    a->r.name_matches = sr_name_matches;
    a->r.generation = sr_generation;
    a->r.leaf_caller = sr_leaf_caller;
    a->r.image_offset = sr_image_offset;
    return a;
}

const AggResolver *agg_sym_resolver(const AggSymResolver *r) { return &r->r; }

void agg_sym_resolver_destroy(AggSymResolver *r)
{
    if (!r)
        return;
    Arena a = r->arena;
    arena_release(&a);
}

uint64_t agg_sym_resolver_import_calls(const AggSymResolver *r) { return r->import_calls; }
