/* symbols.h must compile on its own: this file includes it and nothing
 * platform-specific (only the C library), and fills in a fake SymbolsOps the
 * way the session's tests do. */
#include <stdio.h>
#include <string.h>

#include "symbols/symbols.h"

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* Module 1 "fake", the main executable: "main" at 0x1000..0x1100, a stub for
 * "sin" from libm at 0x2000..0x200c and a self-bound stub for "main" at
 * 0x2010..0x201c. Module 2 is a shared cache region whose image 3 "libm"
 * starts at cache offset 0x10000 and holds "sin" at image offset 0x40.
 * Module 4 is another copy of libm (same install name), "sin" at 0x80. */
static const char k_sin[] = "sin";
static const char k_libm[] = "/usr/lib/libm.dylib"; /* image 3's install name */

static SymModule fake_add(Symbols *s, const SymModuleDesc *d)
{
    (void)s;
    return (d->flags & SYM_DESC_SHARED_CACHE) ? 2 : 1;
}

static SymStatus fake_lookup(Symbols *s, SymModule m, uint64_t off, uint32_t flags, SymLookup *out)
{
    (void)s;
    memset(out, 0, sizeof *out);
    out->asked = out->module = m;
    out->offset = out->image_offset = off;
    out->module_name = m == 2 ? "cache" : "fake";
    if (m == 2 && off >= 0x10000) {
        out->module = 3;
        out->image_offset = off - 0x10000;
        out->module_name = "libm";
    }
    snprintf(out->fallback, sizeof out->fallback, "%s+0x%llx", out->module_name,
             (unsigned long long)out->image_offset);
    if (m < 1 || m > 3) return SYM_INVALID;
    if ((flags & SYM_LOOKUP_RETURN_ADDRESS) && out->image_offset == 0) return SYM_NO_FUNC;
    uint64_t at = (flags & SYM_LOOKUP_RETURN_ADDRESS) ? out->image_offset - 1 : out->image_offset;
    SymFrame *f = &out->frames[0];
    if (out->module == 3 && at >= 0x40 && at < 0x80) {
        f->name = k_sin; f->name_len = 3; f->func_start = 0x40; f->func_size = 0x40;
    } else if (out->module == 1 && at >= 0x1000 && at < 0x1100) {
        f->name = "main"; f->name_len = 4; f->func_start = 0x1000; f->func_size = 0x100;
    } else if (out->module == 1 && at >= 0x2000 && at < 0x200c) {
        f->name = "DYLD-STUB$$sin"; f->name_len = 14; f->func_start = 0x2000; f->func_size = 0xc;
        f->stub_target = k_sin; f->stub_target_len = 3; f->flags = SYM_FRAME_STUB;
        f->stub_library = k_libm; f->stub_library_len = (uint32_t)strlen(k_libm);
    } else if (out->module == 1 && at >= 0x2010 && at < 0x201c) {
        f->name = "DYLD-STUB$$main"; f->name_len = 15; f->func_start = 0x2010; f->func_size = 0xc;
        f->stub_target = "main"; f->stub_target_len = 4; f->flags = SYM_FRAME_STUB;
        f->stub_library = ""; f->stub_library_kind = SYM_LIB_SELF;
    } else {
        return SYM_NO_FUNC;
    }
    out->count = 1;
    return SYM_RESOLVED;
}

static SymStatus fake_range(Symbols *s, SymModule m, uint64_t off, uint32_t flags, SymRange *out)
{
    SymLookup l;
    SymStatus st = fake_lookup(s, m, off, flags, &l);
    if (st == SYM_RESOLVED) {
        out->module = l.module;
        out->start = l.frames[0].func_start;
        out->size = l.frames[0].func_size;
    }
    return st;
}

static uint64_t fake_generation(const Symbols *s) { (void)s; return 7; }
static uint32_t fake_count(const Symbols *s) { (void)s; return 4; }
static int fake_info(const Symbols *s, SymModule m, SymModuleInfo *out)
{
    (void)s;
    if (m < 1 || m > 4) return 0;
    memset(out, 0, sizeof *out);
    out->name = m == 1 ? "fake" : m == 2 ? "cache" : "libm";
    out->path = out->debug_path = out->error = "";
    out->install_name = m >= 3 ? k_libm : "";
    out->install_name_len = (uint32_t)strlen(out->install_name);
    out->state = SYM_STATE_DONE;
    out->source = m == 1 ? SYM_SOURCE_SYMBOL_TABLE : SYM_SOURCE_SHARED_CACHE;
    out->flags = m == 2 ? SYM_MODULE_CACHE_REGION | SYM_MODULE_SYSTEM
               : m == 3 ? SYM_MODULE_SHARED_CACHE | SYM_MODULE_SYSTEM : 0;
    out->container = m == 3 ? 2 : 0;
    return 1;
}
static int fake_path(Symbols *s, const char *p) { (void)s; (void)p; return 0; }
static void fake_trim(Symbols *s, const SymModule *keep, uint32_t n) { (void)s; (void)keep; (void)n; }
static void fake_destroy(Symbols *s) { (void)s; }

/* Exports of the fake images. Region 2 stands for image 3. */
typedef struct { SymModule module; const char *install; int exec; const char *sym; uint64_t start; } FakeExport;
static const FakeExport k_exports[] = {
    { 1, "",     1, "main", 0x1000 },
    { 3, k_libm, 0, k_sin,  0x40 },
    { 4, k_libm, 0, k_sin,  0x80 },
};

static const FakeExport *fake_find(SymModule m, const char *symbol)
{
    for (size_t i = 0; i < sizeof k_exports / sizeof k_exports[0]; i++)
        if (k_exports[i].module == m && strcmp(k_exports[i].sym, symbol) == 0) return &k_exports[i];
    return NULL;
}

static SymStatus fake_import(Symbols *s, const SymModule *images, uint32_t n, SymModule from,
                             uint32_t kind, const char *library, const char *symbol, SymRange *out)
{
    (void)s;
    if (!symbol || !library || kind > SYM_LIB_FLAT || (kind == SYM_LIB_NAMED && !*library))
        return SYM_INVALID;
    if (from < 1 || from > 4) return SYM_INVALID;
    const FakeExport *e = NULL;
    if (kind == SYM_LIB_SELF) e = fake_find(from, symbol);
    for (uint32_t i = 0; i < n && !e; i++) {
        if (images[i] < 1 || images[i] > 4) return SYM_INVALID;
        SymModule img = images[i] == 2 ? 3 : images[i];
        int is_exec = img == 1, named = img >= 3;
        if (kind == SYM_LIB_MAIN && is_exec) { e = fake_find(img, symbol); break; }
        if (kind == SYM_LIB_NAMED && named && strcmp(library, k_libm) == 0) { e = fake_find(img, symbol); break; }
        if (kind == SYM_LIB_FLAT) e = fake_find(img, symbol);
    }
    if (!e) return SYM_NO_FUNC;
    out->module = e->module; out->start = e->start; out->size = 0;
    return SYM_RESOLVED;
}

static const SymbolsOps fake_ops = {
    fake_add, fake_lookup, fake_range, fake_import, fake_generation, fake_count, fake_info,
    fake_path, fake_path, fake_trim, fake_destroy, NULL
};

/* Returns the number of failed checks. */
int test_symbols_header(void)
{
    int failures = 0;
    Symbols fake = { &fake_ops };
    Symbols *s = &fake;

    SymModuleDesc d = { "/bin/fake", 9, 0, { 1, 2, 3 }, MODULE_ID_MACHO_UUID, 16, 0x4000, 0, 0 };
    SymModule m = s->ops->add_module(s, &d);
    CHECK(m == 1);
    SymModuleDesc dc = { "", 0, SYM_DESC_SHARED_CACHE, { 9 }, MODULE_ID_MACHO_UUID, 16, 0, 0, 0 };
    SymModuleDesc dpe = { "C:\\a.dll", 8, 0, { 0x10, 0x20, 0x30, 0x40, 0, 0x70, 0x01, 0 }, MODULE_ID_PE, 8, 0x17000, 0, 0 };
    CHECK(sizeof d.id == MODULE_ID_MAX && dpe.id_kind == MODULE_ID_PE && dpe.id_len == 8 && dpe.size == 0x17000);
    CHECK((SYM_DESC_SHARED_CACHE & 0x0001u) == 0); /* 0x0001 was SYM_DESC_UUID_KNOWN */
    SymModule cache = s->ops->add_module(s, &dc);
    CHECK(cache == 2);

    SymLookup l;
    CHECK(s->ops->lookup(s, m, 0x1080, 0, &l) == SYM_RESOLVED);
    CHECK(l.count == 1 && strcmp(l.frames[l.count - 1].name, "main") == 0);
    CHECK(!(l.frames[0].flags & SYM_FRAME_INLINED));
    /* a return address one past the function's end still belongs to it */
    CHECK(s->ops->lookup(s, m, 0x1100, SYM_LOOKUP_RETURN_ADDRESS, &l) == SYM_RESOLVED);
    /* a return address of 0 has no call before it */
    CHECK(s->ops->lookup(s, m, 0, SYM_LOOKUP_RETURN_ADDRESS, &l) == SYM_NO_FUNC);
    CHECK(s->ops->lookup(s, m, 0x3000, 0, &l) == SYM_NO_FUNC);
    CHECK(strcmp(l.fallback, "fake+0x3000") == 0 && l.count == 0);
    CHECK(s->ops->lookup(s, 9, 0, 0, &l) == SYM_INVALID);

    /* a leaf stub folds into its target's identity, found among the images
     * of its own process only */
    SymLookup stub, target;
    CHECK(s->ops->lookup(s, m, 0x2004, 0, &stub) == SYM_RESOLVED);
    CHECK(s->ops->lookup(s, cache, 0x10050, 0, &target) == SYM_RESOLVED);
    const SymFrame *sf = &stub.frames[0];
    CHECK((sf->flags & SYM_FRAME_STUB) && sf->stub_library == k_libm);
    CHECK(sf->stub_library_kind == SYM_LIB_NAMED);
    SymModule proc[3] = { m, cache, 4 }; /* dyld state.loaded order, main not guaranteed first */
    SymRange into;
    CHECK(s->ops->resolve_import(s, proc, 2, stub.module, sf->stub_library_kind, sf->stub_library,
                                 sf->stub_target, &into) == SYM_RESOLVED);
    CHECK(into.module == target.module && into.start == target.frames[0].func_start);
    /* two images with one install name: the first in list order wins */
    CHECK(s->ops->resolve_import(s, proc, 3, m, SYM_LIB_NAMED, k_libm, k_sin, &into) == SYM_RESOLVED);
    CHECK(into.module == 3 && into.start == 0x40);
    SymModule proc_b[3] = { m, 4, cache };
    CHECK(s->ops->resolve_import(s, proc_b, 3, m, SYM_LIB_NAMED, k_libm, k_sin, &into) == SYM_RESOLVED);
    CHECK(into.module == 4 && into.start == 0x80);
    /* a process without libm mapped keeps the stub's own identity */
    CHECK(s->ops->resolve_import(s, proc, 1, m, SYM_LIB_NAMED, k_libm, k_sin, &into) == SYM_NO_FUNC);

    /* a self-bound stub, a main-executable bind and a flat lookup */
    SymLookup self;
    CHECK(s->ops->lookup(s, m, 0x2014, 0, &self) == SYM_RESOLVED);
    const SymFrame *ff = &self.frames[0];
    CHECK(ff->stub_library_kind == SYM_LIB_SELF && ff->stub_library && !*ff->stub_library);
    CHECK(s->ops->resolve_import(s, proc, 3, self.module, ff->stub_library_kind, ff->stub_library,
                                 ff->stub_target, &into) == SYM_RESOLVED);
    CHECK(into.module == m && into.start == 0x1000);
    CHECK(s->ops->resolve_import(s, proc_b, 3, 4, SYM_LIB_MAIN, "", "main", &into) == SYM_RESOLVED);
    CHECK(into.module == m && into.start == 0x1000);
    CHECK(s->ops->resolve_import(s, proc_b, 3, m, SYM_LIB_FLAT, "", k_sin, &into) == SYM_RESOLVED);
    CHECK(into.module == 4); /* flat: first exporter in load order */
    CHECK(s->ops->resolve_import(s, proc, 3, m, SYM_LIB_FLAT, "", "nothing", &into) == SYM_NO_FUNC);

    /* SYM_INVALID only for caller errors */
    CHECK(s->ops->resolve_import(s, proc, 2, m, SYM_LIB_NAMED, NULL, k_sin, &into) == SYM_INVALID);
    CHECK(s->ops->resolve_import(s, proc, 2, m, SYM_LIB_NAMED, "", k_sin, &into) == SYM_INVALID);
    CHECK(s->ops->resolve_import(s, proc, 2, m, 99, "", k_sin, &into) == SYM_INVALID);

    /* a cache lookup answers for the image inside it */
    CHECK(target.asked == cache && target.module == 3 && target.image_offset == 0x50);
    CHECK(target.frames[0].func_start == 0x40);

    SymRange r;
    CHECK(s->ops->function_range(s, m, 0x10ff, 0, &r) == SYM_RESOLVED);
    CHECK(r.module == m && r.start == 0x1000 && r.size == 0x100);
    CHECK(s->ops->function_range(s, cache, 0x10080, SYM_LOOKUP_RETURN_ADDRESS, &r) == SYM_RESOLVED);
    CHECK(r.module == 3 && r.start == 0x40);

    SymModuleInfo info;
    CHECK(s->ops->module_count(s) == 4 && s->ops->module_info(s, 3, &info));
    CHECK(info.container == cache && (info.flags & SYM_MODULE_SYSTEM));
    CHECK(info.source == SYM_SOURCE_SHARED_CACHE && !s->ops->module_info(s, 5, &info));
    CHECK(info.id_kind == MODULE_ID_NONE && info.id_len == 0 && !(info.flags & SYM_MODULE_ID_KNOWN));
    CHECK(sizeof info.id == MODULE_ID_MAX);
    CHECK(s->ops->generation(s) == 7);
    CHECK(s->ops->add_search_path(s, "/tmp") == 0 && s->ops->remove_search_path(s, "/tmp") == 0);
    s->ops->trim(s, &m, 1);

    CHECK(SYM_TEXT_MAX >= sizeof "+0x" + 16 + 8);
    CHECK(SYM_PENDING != SYM_RESOLVED && SYM_NO_FUNC != SYM_PENDING);
    s->ops->destroy(s);
    return failures;
}
