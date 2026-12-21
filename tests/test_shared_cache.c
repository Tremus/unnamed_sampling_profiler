/* Shared cache reader (T3d). On macOS it opens the running system's cache
 * (found by the UUID dyld reports for this process), resolves sin and sqrt as
 * dlsym gives them, and compares every function start of libsystem_m and the
 * local symbol ___findenv_locked with `dyld_info -function_starts`. Synthetic
 * cache files cover the old header layout, main-file local symbols and the
 * .symbols file, and are then damaged byte by byte to check the bounds checks
 * (run under AddressSanitizer). Nothing here hardcodes an address. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "symbols/shared_cache.h"

#include <unistd.h>
#ifdef __APPLE__
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <uuid/uuid.h>
#if defined(__has_include)
#if __has_include(<ptrauth.h>)
#include <ptrauth.h>
#endif
#endif
/* In libdyld, not in the SDK headers. */
extern const void *_dyld_get_shared_cache_range(size_t *length);
extern bool _dyld_get_shared_cache_uuid(uuid_t uuid);
#endif

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static int failures;

static bool name_is(const SharedCacheHit *h, const char *s) {
    return h->name && h->name_len == strlen(s) && memcmp(h->name, s, h->name_len) == 0;
}

/* ------------------------------------------------------------ synthetic */

#define FILE_SIZE 0x4000u
#define BASE      0x180000000ull
#define IMG       0x1000u   /* image header, file offset = address - BASE */

static void w32(uint8_t *b, size_t o, uint32_t v) { memcpy(b + o, &v, 4); }
static void w64(uint8_t *b, size_t o, uint64_t v) { memcpy(b + o, &v, 8); }

static void w_nlist(uint8_t *b, size_t o, uint32_t strx, uint8_t type, uint8_t sect, uint64_t value) {
    w32(b, o, strx); b[o + 4] = type; b[o + 5] = sect; b[o + 6] = 0; b[o + 7] = 0; w64(b, o + 8, value);
}

/* The one image: __TEXT with a __text section of 0x180 bytes from +0x100,
 * __LINKEDIT, an image symbol table (_foo exported, _aaa local, both at
 * +0x100), function starts +0x100 +0x140 +0x180, LC_ID_DYLIB. */
static void build_image(uint8_t *b) {
    uint8_t *h = b + IMG;
    w32(h, 0, 0xFEEDFACFu); w32(h, 4, 0x0100000Cu); w32(h, 12, 6);
    uint32_t off = 32, n = 0;
    /* __TEXT */
    w32(h, off, 0x19); w32(h, off + 4, 72 + 80);
    memcpy(h + off + 8, "__TEXT", 7);
    w64(h, off + 24, BASE + IMG); w64(h, off + 32, 0x1000); w64(h, off + 40, IMG); w64(h, off + 48, 0x1000);
    w32(h, off + 64, 1);
    memcpy(h + off + 72, "__text", 7); memcpy(h + off + 72 + 16, "__TEXT", 7);
    w64(h, off + 72 + 32, BASE + IMG + 0x100); w64(h, off + 72 + 40, 0x180);
    w32(h, off + 72 + 64, 0x80000400u);
    off += 152; n++;
    /* __LINKEDIT */
    w32(h, off, 0x19); w32(h, off + 4, 72);
    memcpy(h + off + 8, "__LINKEDIT", 11);
    w64(h, off + 24, BASE + 0x2000); w64(h, off + 32, 0x1000); w64(h, off + 40, 0x2000); w64(h, off + 48, 0x1000);
    off += 72; n++;
    /* LC_SYMTAB: symoff 0x2000, 2 symbols, strings at 0x2100 */
    w32(h, off, 2); w32(h, off + 4, 24);
    w32(h, off + 8, 0x2000); w32(h, off + 12, 2); w32(h, off + 16, 0x2100); w32(h, off + 20, 0x40);
    off += 24; n++;
    /* LC_FUNCTION_STARTS at 0x2200 */
    w32(h, off, 0x26); w32(h, off + 4, 16); w32(h, off + 8, 0x2200); w32(h, off + 12, 8);
    off += 16; n++;
    /* LC_ID_DYLIB */
    w32(h, off, 0x0D); w32(h, off + 4, 56); w32(h, off + 8, 24);
    memcpy(h + off + 24, "/usr/lib/synth.dylib", 21);
    off += 56; n++;
    w32(h, 16, n); w32(h, 20, off - 32);
    /* symbols: strings "\0_foo\0_aaa\0" */
    memcpy(b + 0x2100, "\0_foo\0_aaa", 11);
    w_nlist(b, 0x2000, 1, 0x0F, 1, BASE + IMG + 0x100);
    w_nlist(b, 0x2010, 6, 0x0E, 1, BASE + IMG + 0x100);
    b[0x2200] = 0x80; b[0x2201] = 0x02; b[0x2202] = 0x40; b[0x2203] = 0x40; b[0x2204] = 0;
}

/* Local symbols info at `at` in buffer b: _fnl and _fn at +0x140. */
static uint32_t build_locals(uint8_t *b, uint32_t at, bool entries64, uint64_t dylib_off) {
    const uint32_t nl = 24, str = nl + 32, strsize = 16, ent = str + strsize;
    w32(b, at, nl); w32(b, at + 4, 2); w32(b, at + 8, str); w32(b, at + 12, strsize);
    w32(b, at + 16, ent); w32(b, at + 20, 1);
    memcpy(b + at + str, "\0_fnl\0_fn\0", 10);
    w_nlist(b, at + nl, 1, 0x0E, 1, BASE + IMG + 0x140);
    w_nlist(b, at + nl + 16, 6, 0x0E, 1, BASE + IMG + 0x140);
    if (entries64) { w64(b, at + ent, dylib_off); w32(b, at + ent + 8, 0); w32(b, at + ent + 12, 2); }
    else { w32(b, at + ent, (uint32_t)dylib_off); w32(b, at + ent + 4, 0); w32(b, at + ent + 8, 2); }
    return ent + (entries64 ? 16 : 12);
}

static void build_main(uint8_t *b, uint32_t mo, const uint8_t uuid[16]) {
    memset(b, 0, FILE_SIZE);
    memcpy(b, "dyld_v1   arm64e", 16);
    w32(b, 0x10, mo); w32(b, 0x14, 1);
    memcpy(b + 0x58, uuid, 16);
    if (mo >= 0xE8) w64(b, 0xE0, BASE);
    /* mapping: whole file at BASE */
    w64(b, mo, BASE); w64(b, mo + 8, FILE_SIZE); w64(b, mo + 16, 0); w32(b, mo + 24, 5); w32(b, mo + 28, 5);
    /* images array right after the mapping, then the path */
    uint32_t io = mo + 32;
    w32(b, 0x18, io); w32(b, 0x1C, 1);
    w64(b, io, BASE + IMG); w32(b, io + 24, io + 32);
    memcpy(b + io + 32, "/usr/lib/synth.dylib", 21);
    build_image(b);
}

static void write_file(const char *path, const uint8_t *b, size_t n) {
    FILE *f = fopen(path, "wb");
    if (!f) { failures++; return; }
    fwrite(b, 1, n, f);
    fclose(f);
}

static void check_synthetic_lookups(SharedCache *c, bool with_locals) {
    SharedCacheHit h;
    uint64_t img = IMG; /* cache offset of the image == file offset */
    CHECK(shared_cache_image_count(c) == 1);
    CHECK(shared_cache_base(c) == BASE);
    CHECK(shared_cache_has_local_symbols(c) == with_locals);
    /* exported _foo beats local _aaa, which sorts first */
    CHECK(shared_cache_lookup(c, img + 0x100, &h) == SHARED_CACHE_NAMED && name_is(&h, "_foo"));
    CHECK(h.func_start == 0x100 && h.func_size == 0x40 && h.image == 0 && h.image_offset == 0x100);
    CHECK(shared_cache_lookup(c, img + 0x13F, &h) == SHARED_CACHE_NAMED && name_is(&h, "_foo"));
    if (with_locals) {
        /* _fn beats _fnl (same address, both local) */
        CHECK(shared_cache_lookup(c, img + 0x144, &h) == SHARED_CACHE_NAMED && name_is(&h, "_fn"));
        CHECK(h.func_start == 0x140);
    } else {
        CHECK(shared_cache_lookup(c, img + 0x144, &h) == SHARED_CACHE_UNNAMED && h.name == NULL && h.func_start == 0x140);
    }
    /* no symbol at +0x180: unnamed, never the preceding symbol plus an offset */
    CHECK(shared_cache_lookup(c, img + 0x188, &h) == SHARED_CACHE_UNNAMED && h.name == NULL);
    CHECK(h.func_start == 0x180 && h.func_size == 0x100);
    CHECK(shared_cache_lookup(c, img + 0x27F, &h) == SHARED_CACHE_UNNAMED);
    CHECK(shared_cache_lookup(c, img + 0x280, &h) == SHARED_CACHE_NO_FUNC); /* past the section */
    CHECK(shared_cache_lookup(c, img + 0x40, &h) == SHARED_CACHE_NO_FUNC);  /* header */
    CHECK(shared_cache_lookup(c, img + 0x10FF, &h) == SHARED_CACHE_OUTSIDE);
    CHECK(shared_cache_lookup(c, 0, &h) == SHARED_CACHE_OUTSIDE);
    CHECK(shared_cache_lookup(c, UINT64_MAX, &h) == SHARED_CACHE_OUTSIDE);
    SharedCacheImageInfo ii;
    CHECK(shared_cache_image_info(c, 0, &ii) && ii.filetype == 6 && ii.function_count == 3);
    CHECK(ii.install_name_len == 20 && memcmp(ii.install_name, "/usr/lib/synth.dylib", 20) == 0);
    uint32_t idx;
    CHECK(shared_cache_find_image(c, "/usr/lib/synth.dylib", 20, &idx) && idx == 0);
    CHECK(!shared_cache_find_image(c, "/usr/lib/other.dylib", 20, &idx));
    char fb[64];
    shared_cache_fallback(c, 0x1234, fb, sizeof fb);
    CHECK(strcmp(fb, "dyld_shared_cache_test+0x1234") == 0);
    shared_cache_fallback(c, 0x1234, fb, 12);
    CHECK(strlen(fb) == 11 && strcmp(fb, "dyld+0x1234") == 0);
}

static void exercise(SharedCache *c) {
    SharedCacheHit h;
    uint32_t n = shared_cache_image_count(c);
    for (uint64_t o = 0; o < 0x4400; o += 0x13) shared_cache_lookup(c, o, &h);
    for (uint32_t i = 0; i < n; i++) {
        SharedCacheImage im;
        SharedCacheImageInfo ii;
        shared_cache_image(c, i, &im);
        shared_cache_image_info(c, i, &ii);
        uint32_t kind, ll;
        const char *lib;
        shared_cache_import(c, i, "_x", 2, &kind, &lib, &ll);
        SharedCacheExport ex;
        shared_cache_export(c, i, "_foo", 4, &ex);
    }
    uint64_t o, s;
    bool x;
    for (uint32_t i = 0; i < shared_cache_mapping_count(c); i++) shared_cache_mapping(c, i, &o, &s, &x);
}

static void test_synthetic(const char *dir) {
    static uint8_t b[FILE_SIZE], sym[0x400];
    uint8_t uuid[16], other[16], suuid[16];
    for (int i = 0; i < 16; i++) { uuid[i] = (uint8_t)(0x10 + i); other[i] = (uint8_t)(0x50 + i); suuid[i] = (uint8_t)(0x90 + i); }
    char main_path[600], sym_path[620];
    snprintf(main_path, sizeof main_path, "%s/dyld_shared_cache_test", dir);
    snprintf(sym_path, sizeof sym_path, "%s.symbols", main_path);
    SharedCache *c;

    /* Old header (mappingOffset 0x98, no sharedRegionStart, 32-bit local entries), no locals. */
    build_main(b, 0x98, uuid);
    write_file(main_path, b, FILE_SIZE);
    CHECK(shared_cache_open(&c, main_path, uuid) == SHARED_CACHE_OK);
    if (c) { check_synthetic_lookups(c, false); shared_cache_close(c); }
    /* A cache with another UUID is refused. */
    CHECK(shared_cache_open(&c, main_path, other) == SHARED_CACHE_ERR_UUID && c == NULL);
    CHECK(shared_cache_open(&c, "/nonexistent/dyld_shared_cache_x", NULL) == SHARED_CACHE_ERR_IO);
    char found[700];
    CHECK(shared_cache_find((const char *const[]){dir, NULL}, uuid, found, sizeof found) && strcmp(found, main_path) == 0);
    CHECK(!shared_cache_find((const char *const[]){dir, NULL}, other, found, sizeof found));

    /* Old layout: local symbols info in the main file (offset 0x48/0x50), 32-bit entries. */
    build_main(b, 0x98, uuid);
    uint32_t sz = build_locals(b, 0x3000, false, IMG);
    w64(b, 0x48, 0x3000); w64(b, 0x50, sz);
    write_file(main_path, b, FILE_SIZE);
    CHECK(shared_cache_open(&c, main_path, uuid) == SHARED_CACHE_OK);
    if (c) { check_synthetic_lookups(c, true); shared_cache_close(c); }
    /* A damaged info (count past its size) is ignored, names fall back to unnamed. */
    w32(b, 0x3000 + 4, 0x7FFFFFFFu);
    write_file(main_path, b, FILE_SIZE);
    CHECK(shared_cache_open(&c, main_path, uuid) == SHARED_CACHE_OK);
    if (c) { check_synthetic_lookups(c, false); shared_cache_close(c); }

    /* A .symbols file: mappingOffset 0x1a0 (symbolFileUUID), 64-bit entries from the cache base. */
    build_main(b, 0x1A0, uuid);
    memcpy(b + 0x190, suuid, 16);
    write_file(main_path, b, FILE_SIZE);
    memset(sym, 0, sizeof sym);
    memcpy(sym, "dyld_v1   arm64e", 16);
    w32(sym, 0x10, 0x98);
    memcpy(sym + 0x58, suuid, 16);
    sz = build_locals(sym, 0x100, true, IMG);
    w64(sym, 0x48, 0x100); w64(sym, 0x50, sz);
    write_file(sym_path, sym, sizeof sym);
    CHECK(shared_cache_open(&c, main_path, uuid) == SHARED_CACHE_OK);
    if (c) { check_synthetic_lookups(c, true); CHECK(shared_cache_file_count(c) == 2); shared_cache_close(c); }
    /* A .symbols file of another cache is not used. */
    memcpy(sym + 0x58, other, 16);
    write_file(sym_path, sym, sizeof sym);
    CHECK(shared_cache_open(&c, main_path, uuid) == SHARED_CACHE_OK);
    if (c) { check_synthetic_lookups(c, false); shared_cache_close(c); }
    /* A missing one is fine. */
    remove(sym_path);
    CHECK(shared_cache_open(&c, main_path, uuid) == SHARED_CACHE_OK);
    if (c) { check_synthetic_lookups(c, false); shared_cache_close(c); }

    /* Damage: truncations and byte changes must never crash. */
    build_main(b, 0x98, uuid);
    sz = build_locals(b, 0x3000, false, IMG);
    w64(b, 0x48, 0x3000); w64(b, 0x50, sz);
    int opened = 0;
    for (size_t len = 0; len < FILE_SIZE; len += 0x71) {
        write_file(main_path, b, len);
        if (shared_cache_open(&c, main_path, NULL) == SHARED_CACHE_OK) { opened++; exercise(c); shared_cache_close(c); }
    }
    uint64_t rng = 0x9E3779B97F4A7C15ull;
    static uint8_t d[FILE_SIZE];
    for (int it = 0; it < 3000; it++) {
        memcpy(d, b, FILE_SIZE);
        for (int k = 0; k < 4; k++) {
            rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
            size_t pos = (rng >> 8) % 0x2300;
            if (pos >= 0x3000 + 0x100) pos = 0x3000 + (pos & 0xFF);
            if ((rng & 3) == 0) pos = 0x3000 + (rng >> 20) % 0x80;
            d[pos] = (uint8_t)(rng >> 40);
        }
        write_file(main_path, d, FILE_SIZE);
        if (shared_cache_open(&c, main_path, NULL) == SHARED_CACHE_OK) { opened++; exercise(c); shared_cache_close(c); }
    }
    CHECK(opened > 0);
    remove(main_path);
}

/* ------------------------------------------------------------ real cache */

#ifdef __APPLE__

static const void *strip_ptr(const void *p) {
#if defined(__has_feature)
#if __has_feature(ptrauth_calls)
    return ptrauth_strip(p, ptrauth_key_function_pointer);
#endif
#endif
    return p;
}

/* Run dyld_info with a time limit, calling fn for every "0xADDR rest" line. */
typedef void (*LineFn)(void *user, uint64_t addr, const char *rest);

static bool run_dyld_info(const char *flag, const char *image, LineFn fn, void *user) {
    char cmd[512];
    snprintf(cmd, sizeof cmd, "perl -e 'alarm 30; exec @ARGV' dyld_info %s '%s' 2>/dev/null", flag, image);
    FILE *p = popen(cmd, "r");
    if (!p) return false;
    char line[1024];
    bool any = false;
    while (fgets(line, sizeof line, p)) {
        const char *s = line;
        while (*s == ' ') s++;
        unsigned long long a;
        if (s[0] == '0' && s[1] == 'x' && sscanf(s, "%llx", &a) == 1) {
            const char *r = s;
            while (*r && *r != ' ') r++;
            while (*r == ' ') r++;
            char *nl = strchr(line, '\n');
            if (nl) *nl = 0;
            fn(user, a, r);
            any = true;
        }
    }
    pclose(p);
    return any;
}

typedef struct { uint64_t offset; char name[96]; } ExportRec;
static ExportRec g_exports[4096];
static int g_nexports;

static void collect_export(void *user, uint64_t off, const char *name) {
    (void)user;
    if (g_nexports < 4096) { g_exports[g_nexports].offset = off; snprintf(g_exports[g_nexports].name, 96, "%s", name); g_nexports++; }
}

typedef struct {
    SharedCache *c;
    uint64_t     base;
    uint64_t     image_addr; /* unslid header address of the image */
    int          lines, named, unnamed, bad;
    const char  *find_name;
    uint64_t     find_addr;
    bool         strict;     /* an alias dyld_info did not print must be an export at the same offset */
    int          aliases;
    bool         found;
} StartsCtx;

static void check_start(void *user, uint64_t addr, const char *rest) {
    StartsCtx *x = user;
    SharedCacheHit h;
    uint64_t off = addr - x->base;
    x->lines++;
    if (x->find_name && strcmp(rest, x->find_name) == 0) { x->found = true; x->find_addr = addr; }
    SharedCacheStatus st = shared_cache_lookup(x->c, off, &h);
    bool plus = strchr(rest, '+') != NULL; /* dyld_info: preceding symbol + offset = no name of its own */
    /* dyld_info prints one of the symbols at the address; ours is by the alias rule (_sin, not _sinl) */
    bool same = st == SHARED_CACHE_NAMED && (name_is(&h, rest)
        || (strlen(rest) == h.name_len + 1 && rest[h.name_len] == 'l' && memcmp(rest, h.name, h.name_len) == 0));
    if (st == SHARED_CACHE_NAMED && !plus && !same && x->strict) {
        for (int i = 0; i < g_nexports; i++)
            if (g_exports[i].offset == addr - x->image_addr && strlen(g_exports[i].name) == h.name_len
                && memcmp(g_exports[i].name, h.name, h.name_len) == 0) { same = true; x->aliases++; break; }
    }
    if (same && !plus && h.func_start == addr - x->image_addr) { x->named++; return; }
    if (st == SHARED_CACHE_UNNAMED && plus && h.name == NULL && h.func_start == addr - x->image_addr) {
        /* the middle of the function is the same function */
        SharedCacheHit h2;
        if (shared_cache_lookup(x->c, off + 2, &h2) == SHARED_CACHE_UNNAMED && h2.func_start == h.func_start) { x->unnamed++; return; }
    }
    if (x->bad++ < 5)
        fprintf(stderr, "shared_cache: start 0x%llx '%s': status %d name %.*s func_start 0x%llx\n",
                (unsigned long long)addr, rest, (int)st, h.name ? (int)h.name_len : 0, h.name ? h.name : "",
                (unsigned long long)h.func_start);
}

static void test_imports(SharedCache *c, uint32_t m_idx) {
    /* dyld_info -imports: "  name  (from libfoo)" */
    char cmd[512];
    snprintf(cmd, sizeof cmd, "perl -e 'alarm 30; exec @ARGV' dyld_info -imports /usr/lib/system/libsystem_m.dylib 2>/dev/null");
    FILE *p = popen(cmd, "r");
    CHECK(p != NULL);
    if (!p) return;
    char line[512];
    int n = 0, ok = 0;
    while (fgets(line, sizeof line, p)) {
        char sym[256], lib[256];
        if (sscanf(line, " %255s (from %255[^)])", sym, lib) != 2) continue;
        n++;
        uint32_t kind, ll;
        const char *l;
        if (!shared_cache_import(c, m_idx, sym, strlen(sym), &kind, &l, &ll)) continue;
        if (kind == 0) {
            const char *b = l;
            for (uint32_t k = 0; k < ll; k++) if (l[k] == '/') b = l + k + 1;
            size_t bl = (size_t)(l + ll - b);
            if (bl > 6 && memcmp(b + bl - 6, ".dylib", 6) == 0) bl -= 6;
            if (bl == strlen(lib) && memcmp(b, lib, bl) == 0) ok++;
        }
    }
    pclose(p);
    CHECK(n > 0 && ok == n);
    fprintf(stderr, "shared_cache: %d of %d libsystem_m imports match dyld_info -imports\n", ok, n);
    uint32_t kind, ll;
    const char *l;
    CHECK(!shared_cache_import(c, m_idx, "_sin", 4, &kind, &l, &ll)); /* defined, not imported */
}

static void test_real(void) {
    size_t len = 0;
    const uint8_t *start = _dyld_get_shared_cache_range(&len);
    uuid_t uuid;
    if (!start || !_dyld_get_shared_cache_uuid(uuid)) {
        fprintf(stderr, "shared_cache: SKIPPED the real cache (this process has none)\n");
        return;
    }
    char path[1024];
    if (!shared_cache_find(NULL, uuid, path, sizeof path)) {
        fprintf(stderr, "shared_cache: SKIPPED the real cache (no file with the running cache's UUID)\n");
        return;
    }
    SharedCache *c;
    CHECK(shared_cache_open(&c, path, uuid) == SHARED_CACHE_OK);
    if (!c) return;
    CHECK(memcmp(shared_cache_uuid(c), uuid, 16) == 0);
    CHECK(shared_cache_file_count(c) > 1);
    CHECK(shared_cache_image_count(c) > 1000);
    uint8_t bad[16];
    memcpy(bad, uuid, 16);
    bad[0] ^= 0xFF;
    SharedCache *c2;
    CHECK(shared_cache_open(&c2, path, bad) == SHARED_CACHE_ERR_UUID && c2 == NULL);
    char tmp[1024];
    CHECK(!shared_cache_find(NULL, bad, tmp, sizeof tmp));

    /* sin and sqrt as the process has them. */
    struct { const char *sym; const char *expect; } want[] = { {"sin", "_sin"}, {"sqrt", "_sqrt"}, {"cos", "_cos"} };
    uint32_t m_idx = 0;
    CHECK(shared_cache_find_image(c, "/usr/lib/system/libsystem_m.dylib", 33, &m_idx));
    for (unsigned i = 0; i < sizeof want / sizeof want[0]; i++) {
        const uint8_t *fn = strip_ptr(dlsym(RTLD_DEFAULT, want[i].sym));
        CHECK(fn != NULL);
        if (!fn) continue;
        Dl_info di;
        CHECK(dladdr(fn, &di) != 0);
        uint64_t off = (uint64_t)(fn - start);
        SharedCacheHit h;
        SharedCacheStatus st = shared_cache_lookup(c, off, &h);
        if (st != SHARED_CACHE_NAMED || !name_is(&h, want[i].expect))
            fprintf(stderr, "shared_cache: %s: status %d name %.*s\n", want[i].sym, (int)st, h.name ? (int)h.name_len : 0, h.name ? h.name : "");
        CHECK(st == SHARED_CACHE_NAMED && name_is(&h, want[i].expect));
        CHECK(h.image == m_idx);
        CHECK(h.image_offset == (uint64_t)(fn - (const uint8_t *)di.dli_fbase));
        CHECK(h.func_start == h.image_offset);
        SharedCacheImage im;
        CHECK(shared_cache_image(c, h.image, &im) && im.path_len == 33
              && memcmp(im.path, "/usr/lib/system/libsystem_m.dylib", 33) == 0);
        /* libSystem re-exports it: the export walk lands on the same function. */
        uint32_t sys;
        SharedCacheExport ex;
        CHECK(shared_cache_find_image(c, "/usr/lib/libSystem.B.dylib", 26, &sys));
        CHECK(shared_cache_export(c, sys, want[i].expect, strlen(want[i].expect), &ex) == SHARED_CACHE_EXPORT_OK);
        CHECK(ex.image == m_idx && ex.offset == h.image_offset);
    }
    SharedCacheExport ex;
    uint32_t sys;
    CHECK(shared_cache_find_image(c, "/usr/lib/libSystem.B.dylib", 26, &sys));
    CHECK(shared_cache_export(c, sys, "_no_such_symbol_x", 17, &ex) == SHARED_CACHE_EXPORT_NONE);

    /* Every function start of libsystem_m, and a local symbol of libsystem_c. */
    SharedCacheImage mi;
    CHECK(shared_cache_image(c, m_idx, &mi));
    StartsCtx x;
    memset(&x, 0, sizeof x);
    x.c = c; x.base = shared_cache_base(c); x.image_addr = x.base + mi.offset;
    CHECK(run_dyld_info("-exports", "/usr/lib/system/libsystem_m.dylib", collect_export, NULL) && g_nexports > 50);
    x.strict = true;
    CHECK(run_dyld_info("-function_starts", "/usr/lib/system/libsystem_m.dylib", check_start, &x));
    SharedCacheImageInfo mii;
    CHECK(shared_cache_image_info(c, m_idx, &mii));
    CHECK(x.lines > 100 && (uint32_t)x.lines == mii.function_count && x.bad == 0 && x.named + x.unnamed == x.lines);
    CHECK(x.unnamed > 0 && x.named > 0);
    fprintf(stderr, "shared_cache: libsystem_m %d function starts match dyld_info (%d named, %d unnamed; %d aliases differ from dyld_info's pick, all exports)\n",
            x.lines, x.named, x.unnamed, x.aliases);

    uint32_t c_idx;
    CHECK(shared_cache_find_image(c, "/usr/lib/system/libsystem_c.dylib", 33, &c_idx));
    SharedCacheImage ci;
    CHECK(shared_cache_image(c, c_idx, &ci));
    memset(&x, 0, sizeof x);
    x.c = c; x.base = shared_cache_base(c); x.image_addr = x.base + ci.offset;
    x.find_name = "___findenv_locked";
    CHECK(run_dyld_info("-function_starts", "/usr/lib/system/libsystem_c.dylib", check_start, &x));
    CHECK(x.found); /* other aliases of local symbols (.cold) are not checked here */
    SharedCacheHit h;
    CHECK(shared_cache_lookup(c, x.find_addr - x.base + 4, &h) == SHARED_CACHE_NAMED && name_is(&h, "___findenv_locked"));
    CHECK(h.image == c_idx);

    test_imports(c, m_idx);

    /* Executable mappings that hold no image (stub islands): an answer, no crash. */
    int islands = 0, answers = 0;
    for (uint32_t i = 0; i < shared_cache_mapping_count(c); i++) {
        uint64_t mo, ms;
        bool exec;
        if (!shared_cache_mapping(c, i, &mo, &ms, &exec) || !exec) continue;
        for (uint64_t o = mo; o < mo + ms; o += 0x1000) {
            SharedCacheHit g;
            SharedCacheStatus st = shared_cache_lookup(c, o, &g);
            if (st == SHARED_CACHE_OUTSIDE) {
                islands++;
                char fb[128];
                shared_cache_fallback(c, o, fb, sizeof fb);
                if (strncmp(fb, "dyld_shared_cache", 17) == 0 && strstr(fb, "+0x") != NULL) answers++;
            }
        }
    }
    CHECK(islands > 0 && answers == islands);
    fprintf(stderr, "shared_cache: %d pages of executable mappings outside any image answered with <cache>+0x...\n", islands);

    /* Walk every image: all headers parse, nothing crashes. */
    uint32_t unreadable = 0;
    for (uint32_t i = 0; i < shared_cache_image_count(c); i++) {
        SharedCacheImageInfo ii;
        if (!shared_cache_image_info(c, i, &ii)) unreadable++;
    }
    CHECK(unreadable == 0);
    shared_cache_close(c);
}
#endif

int test_shared_cache(void) {
    failures = 0;
    char dir[] = "/tmp/prof_sc_XXXXXX";
    if (mkdtemp(dir)) {
        test_synthetic(dir);
        rmdir(dir);
    } else {
        failures++;
    }
#ifdef __APPLE__
    test_real();
#endif
    return failures;
}
