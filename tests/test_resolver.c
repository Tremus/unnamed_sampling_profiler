/* The background resolver (src/symbols/resolver.c) behind symbols.h.
 * Checks that a lookup answers "module+0x..." at once and the name later, that
 * adding a dSYM search path re-resolves a module (and removing it goes back),
 * that a missing or rebuilt file degrades to offsets, the shared cache region
 * and its images, an import stub folded through libSystem's re-exports to
 * libsystem_m, trim, and lookups from several threads while the worker
 * publishes. Built a second time as `resolver_tsan` under ThreadSanitizer
 * (RESOLVER_TEST_MAIN). No hardcoded addresses: offsets come from our own
 * Mach-O reader and from dlsym. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/arena.h"
#include "symbols/macho.h"
#include "symbols/resolver_test.h"
#include "symbols/symbols.h"

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static int failures;

#if defined(__APPLE__) && defined(SPIKE_INLINE_PATH) && defined(SPIKE_TARGET_PATH)

#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
#include <uuid/uuid.h>
#if defined(__has_include)
#if __has_include(<ptrauth.h>)
#include <ptrauth.h>
#endif
#endif
/* In libdyld, not in the SDK headers. */
extern const void *_dyld_get_shared_cache_range(size_t *length);
extern bool _dyld_get_shared_cache_uuid(uuid_t uuid);

#define TIMEOUT "perl -e 'alarm 30; exec @ARGV' "

static const void *strip_ptr(const void *p)
{
#if defined(__has_feature)
#if __has_feature(ptrauth_calls)
    return ptrauth_strip(p, ptrauth_key_function_pointer);
#endif
#endif
    return p;
}

static int g_notified;
static void on_notify(void *user) { (void)user; __atomic_add_fetch(&g_notified, 1, __ATOMIC_RELAXED); }

static bool copy_file(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb"), *out = in ? fopen(dst, "wb") : NULL;
    bool ok = in && out;
    char buf[65536];
    size_t n;
    while (ok && (n = fread(buf, 1, sizeof buf, in)) > 0) ok = fwrite(buf, 1, n, out) == n;
    if (in) fclose(in);
    if (out && fclose(out) != 0) ok = false;
    return ok;
}

typedef struct {
    uint8_t  uuid[16];
    uint64_t burn_sin, burn_sqrt, callback, main_off; /* offsets of symbols, 0 when absent */
    uint64_t callback_end;
    uint64_t stub_sin;                                 /* the stub for _sin */
} BinInfo;

static bool bin_info(const char *path, BinInfo *bi)
{
    memset(bi, 0, sizeof *bi);
    Arena a;
    if (!arena_init(&a, (size_t)64 << 20)) return false;
    MachO m;
    bool ok = macho_open(&m, path, NULL, &a) == MACHO_OK && m.has_uuid;
    if (ok) {
        memcpy(bi->uuid, m.uuid, 16);
        for (uint32_t i = 0; i < m.nsyms; i++) {
            const MachOSymbol *s = &m.syms[i];
            if (strcmp(s->name, "_burn_sin") == 0) bi->burn_sin = s->offset;
            if (strcmp(s->name, "_burn_sqrt") == 0) bi->burn_sqrt = s->offset;
            if (strcmp(s->name, "_main") == 0) bi->main_off = s->offset;
            if (strcmp(s->name, "_callback_thread") == 0) {
                bi->callback = s->offset;
                bi->callback_end = i + 1 < m.nsyms ? m.syms[i + 1].offset : s->offset + 0x40;
            }
        }
        for (uint32_t i = 0; i < m.nstubs; i++)
            if (strcmp(m.stubs[i].symbol, "_sin") == 0) bi->stub_sin = m.stubs[i].offset;
        macho_close(&m);
    }
    arena_release(&a);
    return ok;
}

static SymModule add(Symbols *s, const char *path, const uint8_t *uuid, uint32_t epoch)
{
    SymModuleDesc d;
    memset(&d, 0, sizeof d);
    d.path = path;
    d.path_len = path ? (uint32_t)strlen(path) : 0;
    if (uuid) { d.id_kind = MODULE_ID_MACHO_UUID; d.id_len = 16; memcpy(d.id, uuid, 16); }
    d.epoch = epoch;
    return s->ops->add_module(s, &d);
}

/* Look up until the answer is no longer pending (10 s at most). */
static SymStatus wait_lookup(Symbols *s, SymModule m, uint64_t off, uint32_t fl, SymLookup *lk)
{
    SymStatus st = SYM_PENDING;
    for (int i = 0; i < 10000 && (st = s->ops->lookup(s, m, off, fl, lk)) == SYM_PENDING; i++) usleep(1000);
    return st;
}

static SymModuleInfo wait_source(Symbols *s, SymModule m, uint32_t source)
{
    SymModuleInfo mi;
    memset(&mi, 0, sizeof mi);
    for (int i = 0; i < 10000; i++) {
        s->ops->module_info(s, m, &mi);
        if (mi.state == SYM_STATE_DONE && mi.source == source) break;
        usleep(1000);
    }
    return mi;
}

static bool ends_with(const char *s, const char *suf)
{
    size_t n = strlen(s), m = strlen(suf);
    return n >= m && strcmp(s + n - m, suf) == 0;
}

/* ---------------------------------------------------------- the tests */

static void test_pending_then_name(Symbols *s, const char *bin, const BinInfo *bi)
{
    SymModule m = add(s, bin, bi->uuid, 1);
    CHECK(m != 0);
    CHECK(add(s, bin, bi->uuid, 2) == m); /* same UUID, same id */
    uint64_t g0 = s->ops->generation(s);
    int n0 = __atomic_load_n(&g_notified, __ATOMIC_RELAXED);
    SymLookup lk;
    SymStatus st = s->ops->lookup(s, m, bi->burn_sin + 4, 0, &lk);
    CHECK(st == SYM_PENDING);
    char want[64];
    snprintf(want, sizeof want, "spike_target+0x%llx", (unsigned long long)(bi->burn_sin + 4));
    CHECK(strcmp(lk.fallback, want) == 0);
    CHECK(lk.count == 0 && lk.module == m && lk.asked == m && strcmp(lk.module_name, "spike_target") == 0);

    st = wait_lookup(s, m, bi->burn_sin + 4, 0, &lk);
    CHECK(st == SYM_RESOLVED);
    CHECK(lk.count == 1 && strcmp(lk.frames[0].name, "burn_sin") == 0 && lk.frames[0].name_len == 8);
    CHECK(lk.frames[0].func_start == bi->burn_sin && lk.frames[0].func_size > 4);
    CHECK(!(lk.frames[0].flags & (SYM_FRAME_HAS_LINE | SYM_FRAME_SYNTHETIC | SYM_FRAME_INLINED)));
    CHECK(strcmp(lk.fallback, want) == 0);
    CHECK(s->ops->generation(s) > g0);
    CHECK(__atomic_load_n(&g_notified, __ATOMIC_RELAXED) > n0);
    const char *first = lk.frames[0].name;
    CHECK(s->ops->lookup(s, m, bi->burn_sin, 0, &lk) == SYM_RESOLVED && lk.frames[0].name == first); /* interned */

    SymModuleInfo mi;
    CHECK(s->ops->module_info(s, m, &mi));
    CHECK(mi.state == SYM_STATE_DONE && mi.source == SYM_SOURCE_SYMBOL_TABLE);
    CHECK((mi.flags & SYM_MODULE_ID_KNOWN) && !(mi.flags & (SYM_MODULE_SYSTEM | SYM_MODULE_HAS_LINES)));
    CHECK(mi.function_count >= 8 && strcmp(mi.path, bin) == 0 && *mi.install_name == 0);
    CHECK(strstr(mi.error, "dSYM") != NULL);

    /* return addresses: the start of burn_sin belongs to the function before it */
    CHECK(s->ops->lookup(s, m, bi->burn_sin, SYM_LOOKUP_RETURN_ADDRESS, &lk) == SYM_RESOLVED);
    CHECK(lk.count == 1 && lk.frames[0].func_start < bi->burn_sin);
    CHECK(s->ops->lookup(s, m, 0, SYM_LOOKUP_RETURN_ADDRESS, &lk) == SYM_NO_FUNC);
    SymRange rg;
    CHECK(s->ops->function_range(s, m, bi->burn_sin + 8, 0, &rg) == SYM_RESOLVED);
    CHECK(rg.module == m && rg.start == bi->burn_sin && rg.size > 8);

    /* the import stub for sin */
    CHECK(bi->stub_sin != 0);
    CHECK(s->ops->lookup(s, m, bi->stub_sin, 0, &lk) == SYM_RESOLVED);
    CHECK(lk.count == 1 && (lk.frames[0].flags & SYM_FRAME_STUB));
    CHECK(strcmp(lk.frames[0].name, "DYLD-STUB$$sin") == 0 && strcmp(lk.frames[0].stub_target, "sin") == 0);
    CHECK(lk.frames[0].stub_library_kind == SYM_LIB_NAMED &&
          strcmp(lk.frames[0].stub_library, "/usr/lib/libSystem.B.dylib") == 0);
    CHECK(s->ops->lookup(s, 9999, 0, 0, &lk) == SYM_INVALID);
}

/* A dSYM found only through a search path; then the path removed again. */
static void test_search_path(Symbols *s, const char *dir, const BinInfo *ii)
{
    char bin[1024], syms[1024], bundle[1100], cmd[2600];
    snprintf(bin, sizeof bin, "%s/spike_inline", dir);
    snprintf(syms, sizeof syms, "%s/syms", dir);
    snprintf(bundle, sizeof bundle, "%s/spike_inline.dSYM", syms);
    CHECK(copy_file(SPIKE_INLINE_PATH, bin));
    snprintf(cmd, sizeof cmd, "mkdir -p '%s' && " TIMEOUT "dsymutil '%s' -o '%s' >/dev/null 2>&1", syms,
             SPIKE_INLINE_PATH, bundle);
    if (system(cmd) != 0) { fprintf(stderr, "resolver: *** SKIPPED the search path test: dsymutil failed ***\n"); return; }

    SymModule m = add(s, bin, ii->uuid, 1);
    SymLookup lk;
    CHECK(wait_lookup(s, m, ii->callback, 0, &lk) == SYM_RESOLVED);
    CHECK(lk.count == 1 && strcmp(lk.frames[0].name, "callback_thread") == 0);
    SymModuleInfo mi = wait_source(s, m, SYM_SOURCE_SYMBOL_TABLE);
    CHECK(mi.source == SYM_SOURCE_SYMBOL_TABLE && !(mi.flags & SYM_MODULE_HAS_LINES));

    uint64_t g0 = s->ops->generation(s);
    CHECK(s->ops->add_search_path(s, syms) == 1);
    CHECK(s->ops->add_search_path(s, syms) == 0);
    CHECK(s->ops->generation(s) > g0);
    mi = wait_source(s, m, SYM_SOURCE_DSYM);
    CHECK(mi.source == SYM_SOURCE_DSYM && (mi.flags & SYM_MODULE_HAS_LINES) && (mi.flags & SYM_MODULE_HAS_INLINE));
    CHECK(strstr(mi.debug_path, "/syms/spike_inline.dSYM/") != NULL && *mi.error == 0);

    /* every instruction of callback_thread: lines everywhere, inlined frames somewhere */
    int inlined = 0, lines = 0, n = 0;
    for (uint64_t off = ii->callback; off < ii->callback_end; off += 4, n++) {
        if (s->ops->lookup(s, m, off, 0, &lk) != SYM_RESOLVED) { CHECK(0); break; }
        const SymFrame *real = &lk.frames[lk.count - 1];
        CHECK(strcmp(real->name, "callback_thread") == 0 && real->func_start == ii->callback);
        CHECK(!(real->flags & SYM_FRAME_INLINED));
        if (real->flags & SYM_FRAME_HAS_LINE) { lines++; CHECK(ends_with(real->file, "target.c")); }
        if (lk.count > 1) {
            inlined++;
            CHECK(lk.frames[0].flags & SYM_FRAME_INLINED);
            CHECK(lk.frames[0].decl_file && ends_with(lk.frames[0].decl_file, "target.c") && lk.frames[0].decl_line);
            for (uint32_t i = 0; i < lk.count; i++) CHECK(lk.frames[i].func_start == ii->callback);
        }
    }
    CHECK(n > 4 && lines == n && inlined > 0);

    g0 = s->ops->generation(s);
    CHECK(s->ops->remove_search_path(s, syms) == 1);
    CHECK(s->ops->remove_search_path(s, syms) == 0);
    mi = wait_source(s, m, SYM_SOURCE_SYMBOL_TABLE);
    CHECK(mi.source == SYM_SOURCE_SYMBOL_TABLE && !(mi.flags & SYM_MODULE_HAS_LINES) && *mi.debug_path == 0);
    CHECK(s->ops->lookup(s, m, ii->callback, 0, &lk) == SYM_RESOLVED && lk.count == 1 &&
          !(lk.frames[0].flags & SYM_FRAME_HAS_LINE));

    /* the .dSYM bundle itself as a path */
    CHECK(s->ops->add_search_path(s, bundle) == 1);
    mi = wait_source(s, m, SYM_SOURCE_DSYM);
    CHECK(mi.source == SYM_SOURCE_DSYM);
    CHECK(s->ops->remove_search_path(s, bundle) == 1);
    mi = wait_source(s, m, SYM_SOURCE_SYMBOL_TABLE);
    CHECK(mi.source == SYM_SOURCE_SYMBOL_TABLE);
}

/* A dSYM beside the binary, the binary stripped: names from the dSYM's
 * symbol table, not DWARF (symbols.h "Names"). */
static void test_stripped_with_dsym(const char *dir, const BinInfo *ii)
{
    /* its own instance: the same UUID as the copy above would find that module */
    Symbols *s = symbols_create(NULL, NULL);
    CHECK(s != NULL);
    if (!s) return;
    char bin[1024], cmd[3000];
    snprintf(bin, sizeof bin, "%s/stripped", dir);
    snprintf(cmd, sizeof cmd, TIMEOUT "dsymutil '%s' -o '%s.dSYM' >/dev/null 2>&1 && cp '%s' '%s' && "
             TIMEOUT "strip '%s' 2>/dev/null", SPIKE_INLINE_PATH, bin, SPIKE_INLINE_PATH, bin, bin);
    if (system(cmd) != 0) { fprintf(stderr, "resolver: *** SKIPPED the stripped test ***\n"); s->ops->destroy(s); return; }
    BinInfo si;
    CHECK(bin_info(bin, &si) && memcmp(si.uuid, ii->uuid, 16) == 0 && si.callback == 0);
    SymModule m = add(s, bin, si.uuid, 1);
    SymLookup lk;
    CHECK(wait_lookup(s, m, ii->callback + 4, 0, &lk) == SYM_RESOLVED);
    CHECK(strcmp(lk.frames[lk.count - 1].name, "callback_thread") == 0);
    CHECK(!(lk.frames[lk.count - 1].flags & SYM_FRAME_SYNTHETIC));
    SymModuleInfo mi;
    CHECK(s->ops->module_info(s, m, &mi) && mi.source == SYM_SOURCE_DSYM);
    CHECK(ends_with(mi.debug_path, "stripped.dSYM/Contents/Resources/DWARF/spike_inline"));
    s->ops->destroy(s);
}

static void test_degrade(Symbols *s, const char *dir, const char *bin, const BinInfo *bi)
{
    uint8_t u[16];
    memset(u, 0x5A, 16);
    SymModule m = add(s, "/nonexistent/dir/libfoo.dylib", u, 1);
    SymLookup lk;
    CHECK(s->ops->lookup(s, m, 0x10, 0, &lk) == SYM_PENDING);
    CHECK(strcmp(lk.fallback, "libfoo.dylib+0x10") == 0);
    CHECK(wait_lookup(s, m, 0x10, 0, &lk) == SYM_NO_FUNC);
    CHECK(strcmp(lk.fallback, "libfoo.dylib+0x10") == 0 && lk.count == 0);
    SymModuleInfo mi;
    CHECK(s->ops->module_info(s, m, &mi));
    CHECK(mi.state == SYM_STATE_DONE && mi.source == SYM_SOURCE_NONE && mi.error_len > 0);

    /* a rebuilt file: the path's UUID is not the registered one */
    u[0] = 0x11;
    SymModule c = add(s, bin, u, 1);
    CHECK(wait_lookup(s, c, bi->burn_sin, 0, &lk) == SYM_NO_FUNC);
    CHECK(s->ops->module_info(s, c, &mi) && (mi.flags & SYM_MODULE_FILE_CHANGED) && mi.source == SYM_SOURCE_NONE);

    /* neither path nor UUID: a new id every time, never read */
    SymModule a = add(s, NULL, NULL, 1), b = add(s, NULL, NULL, 1);
    CHECK(a && b && a != b);
    CHECK(s->ops->lookup(s, a, 0x20, 0, &lk) == SYM_NO_FUNC && strcmp(lk.fallback, "?+0x20") == 0);
    CHECK(s->ops->module_info(s, a, &mi) && mi.state == SYM_STATE_DONE);

    /* path only: one id per (path, epoch); the UUID found is pinned */
    char p2[1024];
    snprintf(p2, sizeof p2, "%s/pathonly", dir);
    CHECK(copy_file(SPIKE_TARGET_PATH, p2));
    SymModule p = add(s, p2, NULL, 7);
    CHECK(add(s, p2, NULL, 7) == p && add(s, p2, NULL, 8) != p);
    CHECK(wait_lookup(s, p, bi->burn_sqrt, 0, &lk) == SYM_RESOLVED && strcmp(lk.frames[0].name, "burn_sqrt") == 0);
    CHECK(s->ops->module_info(s, p, &mi) && !(mi.flags & SYM_MODULE_ID_KNOWN) && strcmp(mi.name, "pathonly") == 0);

    /* UUID only, the path learned later */
    uint8_t v[16];
    memset(v, 0x77, 16);
    SymModule q = add(s, NULL, v, 1);
    CHECK(s->ops->module_info(s, q, &mi) && strcmp(mi.name, "77777777") == 0 && mi.path_len == 0);
    CHECK(wait_lookup(s, q, 0x30, 0, &lk) == SYM_NO_FUNC && strcmp(lk.fallback, "77777777+0x30") == 0);
    uint64_t g0 = s->ops->generation(s);
    CHECK(add(s, "/nonexistent/libbar.dylib", v, 1) == q);
    CHECK(s->ops->generation(s) > g0);
    CHECK(s->ops->module_info(s, q, &mi) && strcmp(mi.name, "libbar.dylib") == 0);
}

/* The shared cache as one region, and an import stub resolved through it. */
static void test_shared_cache(Symbols *s, SymModule target, const BinInfo *bi)
{
    size_t len = 0;
    const uint8_t *base = _dyld_get_shared_cache_range(&len);
    uuid_t uuid;
    if (!base || !_dyld_get_shared_cache_uuid(uuid)) {
        fprintf(stderr, "resolver: SKIPPED the shared cache (this process has none)\n");
        return;
    }
    SymModuleDesc d;
    memset(&d, 0, sizeof d);
    d.flags = SYM_DESC_SHARED_CACHE;
    d.id_kind = MODULE_ID_MACHO_UUID;
    d.id_len = 16;
    memcpy(d.id, uuid, 16);
    d.size = len;
    SymModule region = s->ops->add_module(s, &d);
    CHECK(region != 0);
    const uint8_t *fn = strip_ptr(dlsym(RTLD_DEFAULT, "sin"));
    Dl_info di;
    CHECK(fn && dladdr(fn, &di));
    uint64_t off = (uint64_t)(fn - base), img_off = (uint64_t)(fn - (const uint8_t *)di.dli_fbase);

    SymLookup lk;
    CHECK(s->ops->lookup(s, region, off, 0, &lk) == SYM_PENDING);
    CHECK(lk.module == region && lk.image_offset == off);
    SymStatus st = wait_lookup(s, region, off, 0, &lk);
    SymModuleInfo mi;
    if (st == SYM_NO_FUNC && s->ops->module_info(s, region, &mi) && mi.source == SYM_SOURCE_NONE) {
        fprintf(stderr, "resolver: SKIPPED the shared cache (%s)\n", mi.error);
        return;
    }
    CHECK(st == SYM_RESOLVED);
    CHECK(lk.asked == region && lk.module != region && lk.image_offset == img_off);
    CHECK(strcmp(lk.module_name, "libsystem_m.dylib") == 0);
    CHECK(lk.count == 1 && lk.frames[0].func_start == img_off && *lk.frames[0].name);
    char want[64];
    snprintf(want, sizeof want, "libsystem_m.dylib+0x%llx", (unsigned long long)img_off);
    CHECK(strcmp(lk.fallback, want) == 0);
    SymModule libm = lk.module;
    CHECK(s->ops->module_info(s, libm, &mi));
    CHECK(mi.container == region && (mi.flags & SYM_MODULE_SHARED_CACHE) && (mi.flags & SYM_MODULE_SYSTEM));
    CHECK(mi.source == SYM_SOURCE_SHARED_CACHE && strcmp(mi.install_name, "/usr/lib/system/libsystem_m.dylib") == 0);
    CHECK(s->ops->module_info(s, region, &mi) && (mi.flags & SYM_MODULE_CACHE_REGION) && mi.path_len > 0);
    CHECK(s->ops->module_count(s) > 1000);
    /* the image looked up by itself gives the same function */
    SymLookup l2;
    CHECK(s->ops->lookup(s, libm, img_off, 0, &l2) == SYM_RESOLVED && l2.frames[0].name == lk.frames[0].name);

    /* the stub for sin in spike_target lands on libsystem_m's sin, through
     * libSystem.B's re-exports */
    SymModule images[2] = { target, region };
    SymRange rg;
    memset(&rg, 0, sizeof rg);
    st = SYM_PENDING;
    for (int i = 0; i < 10000 && st == SYM_PENDING; i++) {
        st = s->ops->resolve_import(s, images, 2, target, SYM_LIB_NAMED, "/usr/lib/libSystem.B.dylib", "sin", &rg);
        if (st == SYM_PENDING) usleep(1000);
    }
    CHECK(st == SYM_RESOLVED && rg.module == libm && rg.start == img_off);
    st = SYM_PENDING;
    for (int i = 0; i < 10000 && st == SYM_PENDING; i++) {
        st = s->ops->resolve_import(s, images, 2, target, SYM_LIB_FLAT, "", "sin", &rg);
        if (st == SYM_PENDING) usleep(1000);
    }
    CHECK(st == SYM_RESOLVED && rg.module == libm && rg.start == img_off);
    CHECK(s->ops->resolve_import(s, images, 1, target, SYM_LIB_NAMED, "/usr/lib/libSystem.B.dylib", "sin", &rg) ==
          SYM_NO_FUNC); /* not mapped in that "process" */
    CHECK(s->ops->resolve_import(s, images, 2, target, SYM_LIB_NAMED, "", "sin", &rg) == SYM_INVALID);
    CHECK(s->ops->resolve_import(s, images, 2, target, 7, "x", "sin", &rg) == SYM_INVALID);
    CHECK(s->ops->resolve_import(s, images, 2, target, SYM_LIB_SELF, "", "sin", &rg) == SYM_NO_FUNC);
    CHECK(s->ops->resolve_import(s, images, 2, target, SYM_LIB_MAIN, "", "main", &rg) == SYM_RESOLVED &&
          rg.module == target && rg.start == bi->main_off);
}

/* Lookups from several threads while the worker reads and search paths change. */
typedef struct {
    Symbols        *s;
    const SymModule *mods;
    const uint64_t *offs;
    int             n;
    int             stop;
    int             resolved;
} Hammer;

static void *hammer_main(void *arg)
{
    Hammer *h = arg;
    SymLookup lk;
    SymModuleInfo mi;
    int k = 0;
    while (!__atomic_load_n(&h->stop, __ATOMIC_ACQUIRE)) {
        for (int i = 0; i < h->n; i++) {
            uint64_t g = h->s->ops->generation(h->s);
            (void)g;
            SymStatus st = h->s->ops->lookup(h->s, h->mods[i], h->offs[i] + (uint64_t)(k & 15) * 4, 0, &lk);
            if (st == SYM_RESOLVED) {
                for (uint32_t f = 0; f < lk.count; f++)
                    if (!lk.frames[f].name || strlen(lk.frames[f].name) != lk.frames[f].name_len) __atomic_add_fetch(&failures, 1, __ATOMIC_RELAXED);
                __atomic_add_fetch(&h->resolved, 1, __ATOMIC_RELAXED);
            }
            h->s->ops->module_info(h->s, h->mods[i], &mi);
        }
        k++;
    }
    return NULL;
}

static void test_threads(const char *dir, const BinInfo *bi, const BinInfo *ii)
{
    Symbols *s = symbols_create(on_notify, NULL);
    CHECK(s != NULL);
    if (!s) return;
    char bin[1024], syms[1024];
    snprintf(bin, sizeof bin, "%s/spike_inline", dir);
    snprintf(syms, sizeof syms, "%s/syms", dir);
    SymModule mods[4];
    uint64_t offs[4];
    mods[0] = add(s, SPIKE_TARGET_PATH, bi->uuid, 1); offs[0] = bi->burn_sin;
    mods[1] = add(s, bin, ii->uuid, 1);               offs[1] = ii->callback;
    mods[2] = add(s, "/nonexistent/x", NULL, 1);      offs[2] = 0x10;
    size_t len = 0;
    const uint8_t *base = _dyld_get_shared_cache_range(&len);
    uuid_t uuid;
    int n = 3;
    if (base && _dyld_get_shared_cache_uuid(uuid)) {
        SymModuleDesc d;
        memset(&d, 0, sizeof d);
        d.flags = SYM_DESC_SHARED_CACHE;
        d.id_kind = MODULE_ID_MACHO_UUID;
        d.id_len = 16;
        memcpy(d.id, uuid, 16);
        mods[3] = s->ops->add_module(s, &d);
        offs[3] = (uint64_t)((const uint8_t *)strip_ptr(dlsym(RTLD_DEFAULT, "sqrt")) - base);
        n = 4;
    }
    Hammer h = { s, mods, offs, n, 0, 0 };
    pthread_t th[3];
    for (int i = 0; i < 3; i++) CHECK(pthread_create(&th[i], NULL, hammer_main, &h) == 0);
    for (int round = 0; round < 3; round++) {
        s->ops->add_search_path(s, syms);
        usleep(150000);
        s->ops->remove_search_path(s, syms);
        usleep(150000);
    }
    __atomic_store_n(&h.stop, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 3; i++) pthread_join(th[i], NULL);
    CHECK(h.resolved > 0);

    /* trim keeps one module; the others go back to unread and read again */
    SymModuleInfo mi;
    SymLookup lk;
    CHECK(wait_lookup(s, mods[1], ii->callback, 0, &lk) == SYM_RESOLVED);
    const char *name_before = lk.frames[lk.count - 1].name;
    s->ops->trim(s, &mods[0], 1);
    CHECK(s->ops->module_info(s, mods[1], &mi) && mi.state != SYM_STATE_DONE);
    CHECK(s->ops->module_info(s, mods[0], &mi) && mi.state == SYM_STATE_DONE);
    CHECK(strcmp(name_before, "callback_thread") == 0); /* strings outlive trim */
    CHECK(s->ops->lookup(s, mods[0], bi->burn_sin, 0, &lk) == SYM_RESOLVED);
    CHECK(wait_lookup(s, mods[1], ii->callback, 0, &lk) == SYM_RESOLVED &&
          lk.frames[lk.count - 1].name == name_before);
    s->ops->destroy(s);
}

/* ------------------------------------------------- built fixtures */

static bool write_text(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (!f) return false;
    bool ok = fputs(text, f) >= 0;
    return fclose(f) == 0 && ok;
}

/* Offset of a raw symbol in the slice of cputype (0 = host), and that slice's UUID. */
static uint64_t sym_offset(const char *path, uint32_t cputype, const char *sym, uint8_t uuid[16])
{
    Arena a;
    if (!arena_init(&a, (size_t)64 << 20)) return 0;
    MachO m;
    MachOWant w = { cputype, false, 0, NULL };
    uint64_t off = 0;
    if (macho_open(&m, path, &w, &a) == MACHO_OK) {
        if (uuid) memcpy(uuid, m.uuid, 16);
        for (uint32_t i = 0; i < m.nsyms; i++)
            if (strcmp(m.syms[i].name, sym) == 0) { off = m.syms[i].offset; break; }
        macho_close(&m);
    }
    arena_release(&a);
    return off;
}

/* symbols.h "Names", each rule on its own: the binary's symbol table beats
 * DWARF (an asm label: DWARF's linkage name is "_renamed_sym"), an N_EXT
 * symbol beats a local one at the same offset (the local comes first in the
 * table), and a stripped binary takes names from the dSYM's symbol table,
 * also for code DWARF does not describe (asm). */
static const char g_names_src[] =
    "int renamed(int x) __asm__(\"_renamed_sym\");\n"
    "__attribute__((noinline)) int renamed(int x) { return x * 3 + 1; }\n"
    "__asm__(\".text\\n.globl _asm_func\\n.p2align 2\\n_asm_func:\\n nop\\n ret\\n\"\n"
    "        \".p2align 2\\n_alias_local:\\n.globl _alias_ext\\n_alias_ext:\\n nop\\n nop\\n ret\\n\");\n"
    "int asm_func(void);\n"
    "int alias_ext(void);\n"
    "int main(int argc, char **argv) { (void)argv; return renamed(argc) + asm_func() + alias_ext(); }\n";

static void check_names(const char *bin, const char *label, uint32_t source)
{
    Symbols *s = symbols_create(NULL, NULL);
    CHECK(s != NULL);
    if (!s) return;
    uint8_t uuid[16];
    uint64_t ren = sym_offset(bin, 0, "_renamed_sym", uuid);
    SymModule m = add(s, bin, uuid, 1);
    struct { const char *raw, *want; } cases[] = {
        { "_renamed_sym", "renamed_sym" }, { "_asm_func", "asm_func" }, { "_alias_ext", "alias_ext" },
    };
    /* the offsets come from the unstripped build (same UUID, same layout) */
    char full[1100];
    snprintf(full, sizeof full, "%s", bin);
    char *dot = strstr(full, "_stripped");
    if (dot) *dot = 0;
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint64_t off = sym_offset(full, 0, cases[i].raw, NULL);
        SymLookup lk;
        CHECK(off != 0 && wait_lookup(s, m, off, 0, &lk) == SYM_RESOLVED);
        const SymFrame *f = &lk.frames[lk.count - 1];
        if (strcmp(f->name, cases[i].want) != 0)
            fprintf(stderr, "resolver: %s: %s named '%s'\n", label, cases[i].want, f->name);
        CHECK(strcmp(f->name, cases[i].want) == 0 && !(f->flags & SYM_FRAME_SYNTHETIC) && f->func_start == off);
    }
    (void)ren;
    SymModuleInfo mi;
    CHECK(s->ops->module_info(s, m, &mi) && mi.source == source);
    s->ops->destroy(s);
}

static void test_name_order(const char *dir)
{
    char src[1024], bin[1024], cmd[4000];
    snprintf(src, sizeof src, "%s/names.c", dir);
    snprintf(bin, sizeof bin, "%s/names", dir);
    CHECK(write_text(src, g_names_src));
    snprintf(cmd, sizeof cmd,
             TIMEOUT "cc -g -O1 -c '%s' -o '%s.o' 2>&1 && " TIMEOUT "cc '%s.o' -o '%s' && "
             TIMEOUT "dsymutil '%s' -o '%s_stripped.dSYM' >/dev/null 2>&1 && cp '%s' '%s_stripped' && "
             TIMEOUT "strip '%s_stripped'",
             src, bin, bin, bin, bin, bin, bin, bin, bin);
    if (system(cmd) != 0) { CHECK(0); fprintf(stderr, "resolver: could not build the names fixture\n"); return; }
    check_names(bin, "symbol table", SYM_SOURCE_SYMBOL_TABLE); /* no dSYM beside it */
    char stripped[1100];
    snprintf(stripped, sizeof stripped, "%s_stripped", bin);
    CHECK(sym_offset(stripped, 0, "_asm_func", NULL) == 0); /* really stripped */
    check_names(stripped, "dSYM symbol table", SYM_SOURCE_DSYM);
}

/* More inlining levels than SYM_INLINE_MAX: the innermost 31 frames and the
 * real function, truncated set (symbols.h SymLookup). */
static void test_deep_inline(const char *dir)
{
    char src[1024], bin[1024], cmd[4000];
    snprintf(src, sizeof src, "%s/deep.c", dir);
    snprintf(bin, sizeof bin, "%s/deep", dir);
    static char text[8192];
    size_t w = 0;
    w += (size_t)snprintf(text + w, sizeof text - w, "static volatile int sink;\n"
                          "static inline __attribute__((always_inline)) int f1(int x) { sink = x; return x + 1; }\n");
    for (int i = 2; i <= 40; i++)
        w += (size_t)snprintf(text + w, sizeof text - w,
                              "static inline __attribute__((always_inline)) int f%d(int x) { sink = x; return f%d(x) * 3; }\n",
                              i, i - 1);
    /* line 41 */
    w += (size_t)snprintf(text + w, sizeof text - w, "__attribute__((noinline)) int deep_entry(int x) { return f40(x); }\n"
                          "int main(int c, char **v) { (void)v; return deep_entry(c); }\n");
    CHECK(write_text(src, text));
    /* compile and link apart: dsymutil reads the object file named in the debug map */
    snprintf(cmd, sizeof cmd, TIMEOUT "cc -g -O2 -c '%s' -o '%s.o' 2>&1 && " TIMEOUT "cc '%s.o' -o '%s' && "
             TIMEOUT "dsymutil '%s' >/dev/null 2>&1", src, bin, bin, bin, bin);
    if (system(cmd) != 0) { CHECK(0); fprintf(stderr, "resolver: could not build the deep fixture\n"); return; }
    uint8_t uuid[16];
    uint64_t start = sym_offset(bin, 0, "_deep_entry", uuid);
    CHECK(start != 0);
    Symbols *s = symbols_create(NULL, NULL);
    CHECK(s != NULL);
    if (!s || !start) { if (s) s->ops->destroy(s); return; }
    SymModule m = add(s, bin, uuid, 1);
    SymLookup lk;
    int deep = 0;
    bool seen_f1 = false;
    for (uint64_t off = start; off < start + 0x200; off += 4) {
        SymStatus st = wait_lookup(s, m, off, 0, &lk);
        if (st != SYM_RESOLVED || strcmp(lk.frames[lk.count - 1].name, "deep_entry") != 0) break;
        if (!lk.truncated) { CHECK(lk.count <= SYM_INLINE_MAX); continue; }
        /* fK is defined on line K + 1 and calls f(K-1) there; deep_entry
         * (line 42) calls f40. Innermost fk: frames[i] is f(k+i), line k+i+1. */
        deep++;
        int k = 0;
        CHECK(lk.count == SYM_INLINE_MAX && sscanf(lk.frames[0].name, "f%d", &k) == 1);
        if (k >= 1 && k + 30 < 40) seen_f1 |= k == 1;
        for (int i = 0; i < 31 && k; i++) {
            char want[8];
            snprintf(want, sizeof want, "f%d", k + i);
            CHECK(strcmp(lk.frames[i].name, want) == 0 && (lk.frames[i].flags & SYM_FRAME_INLINED));
            CHECK(lk.frames[i].line == (uint32_t)(k + i + 1));
        }
        CHECK(strcmp(lk.frames[31].name, "deep_entry") == 0 && !(lk.frames[31].flags & SYM_FRAME_INLINED));
        CHECK(lk.frames[31].line == 42); /* the call site of f40, which was dropped */
    }
    CHECK(deep > 0 && seen_f1);
    s->ops->destroy(s);
}

/* Rosetta: a universal arm64 + x86_64 file registered with its x86_64 UUID. */
static void test_universal(const char *dir)
{
    if (MACHO_CPU_HOST != MACHO_CPU_ARM64) return;
    char src[1024], bin[1024], cmd[3000];
    snprintf(src, sizeof src, "%s/uni.c", dir);
    snprintf(bin, sizeof bin, "%s/uni", dir);
    CHECK(write_text(src, "__attribute__((noinline)) int uni_func(int x) { return x * 5 + 2; }\n"
                          "int main(int c, char **v) { (void)v; return uni_func(c); }\n"));
    snprintf(cmd, sizeof cmd, TIMEOUT "cc -arch arm64 -arch x86_64 -O1 '%s' -o '%s' 2>&1", src, bin);
    if (system(cmd) != 0) { fprintf(stderr, "resolver: *** SKIPPED the universal test: no x86_64 build ***\n"); return; }
    uint8_t ux[16], ua[16];
    uint64_t ox = sym_offset(bin, MACHO_CPU_X86_64, "_uni_func", ux);
    uint64_t oa = sym_offset(bin, MACHO_CPU_ARM64, "_uni_func", ua);
    CHECK(ox && oa && memcmp(ux, ua, 16) != 0);
    Symbols *s = symbols_create(NULL, NULL);
    CHECK(s != NULL);
    if (!s) return;
    SymModule mx = add(s, bin, ux, 1), ma = add(s, bin, ua, 1);
    SymLookup lk;
    CHECK(wait_lookup(s, mx, ox, 0, &lk) == SYM_RESOLVED && strcmp(lk.frames[0].name, "uni_func") == 0 &&
          lk.frames[0].func_start == ox);
    CHECK(wait_lookup(s, ma, oa, 0, &lk) == SYM_RESOLVED && strcmp(lk.frames[0].name, "uni_func") == 0);
    SymModuleInfo mi;
    CHECK(s->ops->module_info(s, mx, &mi) && mi.source == SYM_SOURCE_SYMBOL_TABLE &&
          !(mi.flags & SYM_MODULE_FILE_CHANGED));
    s->ops->destroy(s);
}

/* ------------------------------------------- the worker, held by a hook */

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    SymModule       block;      /* hold the worker when it takes this module */
    bool            blocked, release;
    SymModule       order[64];
    int             n;
} HookCtl;

static void hook_fn(void *user, SymModule id)
{
    HookCtl *h = user;
    pthread_mutex_lock(&h->mu);
    if (h->n < 64) h->order[h->n++] = id;
    if (id == h->block) {
        h->blocked = true;
        pthread_cond_broadcast(&h->cv);
        while (!h->release) pthread_cond_wait(&h->cv, &h->mu);
        h->block = 0;
    }
    pthread_mutex_unlock(&h->mu);
}

static void hook_init(HookCtl *h, SymModule block)
{
    memset(h, 0, sizeof *h);
    pthread_mutex_init(&h->mu, NULL);
    pthread_cond_init(&h->cv, NULL);
    h->block = block;
}

static bool hook_wait_blocked(HookCtl *h)
{
    bool ok = false;
    for (int i = 0; i < 10000 && !ok; i++) {
        pthread_mutex_lock(&h->mu);
        ok = h->blocked;
        pthread_mutex_unlock(&h->mu);
        if (!ok) usleep(1000);
    }
    return ok;
}

static void hook_release(HookCtl *h)
{
    pthread_mutex_lock(&h->mu);
    h->release = true;
    pthread_cond_broadcast(&h->cv);
    pthread_mutex_unlock(&h->mu);
}

static uint32_t wait_not_state(Symbols *s, SymModule m, uint32_t state)
{
    SymModuleInfo mi;
    memset(&mi, 0, sizeof mi);
    for (int i = 0; i < 10000; i++) {
        if (s->ops->module_info(s, m, &mi) && mi.state != state) break;
        usleep(1000);
    }
    return mi.state;
}

/* A module trimmed while the worker reads it never appears. */
static void test_trim_during_read(const char *bin, const BinInfo *bi)
{
    Symbols *s = symbols_create(NULL, NULL);
    CHECK(s != NULL);
    if (!s) return;
    SymModule m = add(s, bin, bi->uuid, 1);
    HookCtl h;
    hook_init(&h, m);
    resolver_set_read_hook(s, hook_fn, &h);
    SymLookup lk;
    CHECK(s->ops->lookup(s, m, bi->burn_sin, 0, &lk) == SYM_PENDING);
    CHECK(hook_wait_blocked(&h));
    SymModuleInfo mi;
    CHECK(s->ops->module_info(s, m, &mi) && mi.state == SYM_STATE_READING);
    s->ops->trim(s, NULL, 0);
    hook_release(&h);
    CHECK(wait_not_state(s, m, SYM_STATE_READING) == SYM_STATE_UNREAD);
    CHECK(s->ops->lookup(s, m, bi->burn_sin, 0, &lk) == SYM_PENDING); /* nothing was published */
    CHECK(wait_lookup(s, m, bi->burn_sin, 0, &lk) == SYM_RESOLVED && strcmp(lk.frames[0].name, "burn_sin") == 0);
    resolver_set_read_hook(s, NULL, NULL);
    s->ops->destroy(s);
    pthread_mutex_destroy(&h.mu);
    pthread_cond_destroy(&h.cv);
}

/* Modules are read most recently asked first. */
static void test_demand_order(void)
{
    Symbols *s = symbols_create(NULL, NULL);
    CHECK(s != NULL);
    if (!s) return;
    SymModule ids[4];
    for (int i = 0; i < 4; i++) {
        uint8_t u[16];
        memset(u, 0xA0 + i, 16);
        char p[64];
        snprintf(p, sizeof p, "/nonexistent/order%d", i);
        ids[i] = add(s, p, u, 1);
    }
    SymModule x = ids[0], a = ids[1], b = ids[2], c = ids[3];
    HookCtl h;
    hook_init(&h, x);
    resolver_set_read_hook(s, hook_fn, &h);
    SymLookup lk;
    CHECK(s->ops->lookup(s, x, 0, 0, &lk) == SYM_PENDING);
    CHECK(hook_wait_blocked(&h));
    CHECK(s->ops->lookup(s, a, 0, 0, &lk) == SYM_PENDING);
    CHECK(s->ops->lookup(s, b, 0, 0, &lk) == SYM_PENDING);
    CHECK(s->ops->lookup(s, c, 0, 0, &lk) == SYM_PENDING);
    CHECK(s->ops->lookup(s, a, 0, 0, &lk) == SYM_PENDING); /* asked again: to the front */
    hook_release(&h);
    for (int i = 0; i < 4; i++) CHECK(wait_not_state(s, ids[i], SYM_STATE_QUEUED) != SYM_STATE_QUEUED);
    for (int i = 0; i < 4; i++) wait_not_state(s, ids[i], SYM_STATE_READING);
    pthread_mutex_lock(&h.mu);
    CHECK(h.n == 4 && h.order[0] == x && h.order[1] == a && h.order[2] == c && h.order[3] == b);
    pthread_mutex_unlock(&h.mu);
    resolver_set_read_hook(s, NULL, NULL);
    s->ops->destroy(s);
    pthread_mutex_destroy(&h.mu);
    pthread_cond_destroy(&h.cv);
}

/* The path of a UUID-only module arrives while the worker reads it. */
static void test_path_during_read(const char *bin, const BinInfo *bi)
{
    Symbols *s = symbols_create(NULL, NULL);
    CHECK(s != NULL);
    if (!s) return;
    SymModule m = add(s, NULL, bi->uuid, 1);
    HookCtl h;
    hook_init(&h, m);
    resolver_set_read_hook(s, hook_fn, &h);
    SymLookup lk;
    CHECK(s->ops->lookup(s, m, bi->burn_sin, 0, &lk) == SYM_PENDING);
    CHECK(hook_wait_blocked(&h));
    CHECK(add(s, bin, bi->uuid, 1) == m);
    hook_release(&h);
    SymStatus st = SYM_PENDING;
    for (int i = 0; i < 10000; i++) {
        st = s->ops->lookup(s, m, bi->burn_sin, 0, &lk);
        if (st == SYM_RESOLVED) break;
        usleep(1000);
    }
    CHECK(st == SYM_RESOLVED && strcmp(lk.frames[0].name, "burn_sin") == 0);
    resolver_set_read_hook(s, NULL, NULL);
    s->ops->destroy(s);
    pthread_mutex_destroy(&h.mu);
    pthread_cond_destroy(&h.cv);
}

int test_resolver(void)
{
    failures = 0;
    char dir[] = "/tmp/prof_resolver_XXXXXX";
    if (!mkdtemp(dir)) { CHECK(0); return failures; }
    char bin[1024];
    snprintf(bin, sizeof bin, "%s/spike_target", dir); /* no dSYM beside it */
    CHECK(copy_file(SPIKE_TARGET_PATH, bin));
    BinInfo bi, ii;
    CHECK(bin_info(bin, &bi) && bi.burn_sin && bi.burn_sqrt && bi.main_off);
    CHECK(bin_info(SPIKE_INLINE_PATH, &ii) && ii.callback);

    Symbols *s = symbols_create(on_notify, NULL);
    CHECK(s != NULL);
    if (s) {
        test_pending_then_name(s, bin, &bi);
        test_search_path(s, dir, &ii);
        test_stripped_with_dsym(dir, &ii);
        test_degrade(s, dir, bin, &bi);
        test_shared_cache(s, add(s, bin, bi.uuid, 1), &bi);
        s->ops->destroy(s);
    }
    test_threads(dir, &bi, &ii);
    test_name_order(dir);
    test_deep_inline(dir);
    test_universal(dir);
    test_trim_during_read(bin, &bi);
    test_demand_order();
    test_path_during_read(bin, &bi);

    char cmd[1200];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    if (system(cmd) != 0) fprintf(stderr, "resolver: could not remove %s\n", dir);
    printf("resolver: %s\n", failures ? "FAILED" : "ok");
    return failures;
}

#else

int test_resolver(void)
{
    fprintf(stderr, "resolver: *** SKIPPED: needs macOS, spike_target and spike_inline ***\n");
    return 0;
}

#endif

#ifdef RESOLVER_TEST_MAIN
int main(void)
{
    int f = test_resolver();
    if (f) fprintf(stderr, "%d check(s) failed\n", f);
    return f != 0;
}
#endif
