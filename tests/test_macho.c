/* Mach-O reader (T3a). Compares against Apple's nm and dyld_info on
 * build/spike_target and a stripped copy, then feeds truncated and damaged
 * copies to the parser (run under AddressSanitizer to catch overreads).
 * Needs build/spike_target next to the test binary; skips with a message
 * otherwise. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/arena.h"
#include "symbols/macho.h"

#ifndef _WIN32
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static bool count_export(void *user, const char *name, uint32_t len, const MachOExport *e) {
    (void)name; (void)e;
    if (len == 0) return true;
    (*(int *)user)++;
    return true;
}

/* Touch every result so ASan sees any pointer that leaves the buffer. */
static uint64_t touch_all(const MachO *m) {
    uint64_t sum = 0;
    for (uint32_t i = 0; i < m->nsyms; i++) sum += (uint8_t)m->syms[i].name[m->syms[i].name_len];
    for (uint32_t i = 0; i < m->nstubs; i++) sum += (uint8_t)m->stubs[i].symbol[m->stubs[i].symbol_len];
    for (uint32_t i = 0; i < m->nlibs; i++) sum += (uint8_t)m->libs[i].name[m->libs[i].name_len];
    for (uint32_t i = 0; i < m->nimports; i++) sum += (uint8_t)m->imports[i].name[m->imports[i].name_len];
    for (uint32_t i = 0; i < m->nfunc_starts; i++) sum += macho_function_end(m, i);
    if (m->install_name) sum += (uint8_t)m->install_name[m->install_name_len];
    int n = 0;
    macho_exports_walk(m, count_export, &n);
    sum += (uint64_t)n;
    MachOExport e;
    if (macho_export_find(m, "_main", 5, &e)) sum += e.offset;
    sum += (uint64_t)(macho_section_for_addr(m, m->image_base + 0x928) != NULL);
    return sum;
}

static void try_parse(Arena *a, const uint8_t *data, size_t size, int *ok_count) {
    arena_reset(a);
    MachO m;
    MachOError e = macho_open_mem(&m, data, size, 0, a);
    if (e == MACHO_OK) {
        (*ok_count)++;
        volatile uint64_t s = touch_all(&m);
        (void)s;
    }
    macho_close(&m);
}


static void test_truncation(Arena *a, const uint8_t *file, size_t size, int *failures_p) {
    int failures = 0;
    int ok = 0;
    for (size_t len = 0; len < size; len += (len < 4096 ? 1 : 211)) {
        uint8_t *copy = malloc(len ? len : 1); /* exact size: ASan flags any read past it */
        memcpy(copy, file, len);
        try_parse(a, copy, len, &ok);
        free(copy);
    }
    CHECK(1); /* reaching here without a crash is the check */

    /* Damage: flip bytes in the header and load commands, and in the link-edit tail. */
    uint8_t *copy = malloc(size);
    uint32_t rng = 12345;
    for (int iter = 0; iter < 3000; iter++) {
        memcpy(copy, file, size);
        int flips = 1 + (int)(rng % 4);
        for (int k = 0; k < flips; k++) {
            rng = rng * 1664525u + 1013904223u;
            size_t pos = (rng >> 8) % (iter & 1 ? size : (size < 2048 ? size : 2048));
            rng = rng * 1664525u + 1013904223u;
            copy[pos] = (iter % 3 == 0) ? 0xFF : (uint8_t)(rng >> 16);
        }
        try_parse(a, copy, size, &ok);
    }
    free(copy);
    *failures_p += failures;
}

/* ---------------------------------------------------- synthetic images */

/* A small hand-made arm64 Mach-O: one __TEXT segment with __text and __stubs,
 * 4 nlist entries (foo, bar, undefined ext, baz at foo's address), two stubs
 * (one named, one local), an export trie, function starts, a chained-fixups
 * imports table and one dylib. Tests patch it at the offsets in Layout. */
typedef struct {
    const uint8_t *trie; size_t trie_size;
    uint32_t cputype, cpusubtype;
    uint8_t  uuid_fill;
    int      extra_stub_sects;
} Spec;

typedef struct {
    size_t size;
    size_t seg_cmd, symtab_cmd, dysymtab_cmd, uuid_cmd, trie_cmd, chained_cmd, fstarts_cmd;
    size_t stubs_sect;
    size_t text_off, sym_off, str_off, ind_off, trie_off, cf_off, fs_off;
} Layout;

#define SYN_BASE 0x100000000ull

static void w16(uint8_t *b, size_t o, uint16_t v) { memcpy(b + o, &v, 2); }
static void w32(uint8_t *b, size_t o, uint32_t v) { memcpy(b + o, &v, 4); }
static void w64(uint8_t *b, size_t o, uint64_t v) { memcpy(b + o, &v, 8); }
static size_t put_uleb(uint8_t *b, uint64_t v) {
    size_t n = 0;
    do { uint8_t x = v & 0x7F; v >>= 7; b[n++] = x | (v ? 0x80 : 0); } while (v);
    return n;
}

static const uint8_t k_trie[] = {
    0, 1, '_', 0, 5,
    0, 2, 'f', 'o', 'o', 0, 17, 'b', 'a', 'r', 0, 22,
    3, 0, 0x80, 0x04, 0,
    3, 0, 0x90, 0x04, 0 };

static size_t long_trie(uint8_t *b, size_t len) {
    size_t n = 0;
    b[n++] = 0; b[n++] = 1;
    memset(b + n, 'a', len); n += len;
    b[n++] = 0;
    size_t next = n + 2;
    n += put_uleb(b + n, next);
    uint8_t t[] = { 3, 0, 0x80, 0x04, 0 };
    memcpy(b + n, t, sizeof t);
    return n + sizeof t;
}

static void nlist(uint8_t *b, size_t o, uint32_t strx, uint8_t type, uint8_t sect, uint16_t desc, uint64_t v) {
    w32(b, o, strx); b[o + 4] = type; b[o + 5] = sect; w16(b, o + 6, desc); w64(b, o + 8, v);
}

static size_t build_image(uint8_t *b, size_t cap, const Spec *sp, Layout *L) {
    memset(b, 0, cap);
    memset(L, 0, sizeof *L);
    int nsect = 2 + sp->extra_stub_sects;
    size_t pos = 32;
    L->seg_cmd = pos;      pos += 72 + (size_t)nsect * 80;
    L->symtab_cmd = pos;   pos += 24;
    L->dysymtab_cmd = pos; pos += 80;
    L->uuid_cmd = pos;     pos += 24;
    L->trie_cmd = pos;     pos += 16;
    L->chained_cmd = pos;  pos += 16;
    L->fstarts_cmd = pos;  pos += 16;
    size_t dylib_cmd = pos; pos += 56;
    size_t soc = pos - 32;
    size_t text = (pos + 15) & ~(size_t)15;
    if (text < 0x200) text = 0x200;
    size_t stubs = text + 0x40;
    L->text_off = text;
    L->sym_off = (stubs + 24 + 15) & ~(size_t)15;
    L->str_off = L->sym_off + 64;
    L->ind_off = L->str_off + 24;
    L->trie_off = L->ind_off + 8;
    L->cf_off = (L->trie_off + sp->trie_size + 7) & ~(size_t)7;
    L->fs_off = L->cf_off + 47;
    uint8_t fs[16];
    size_t fsn = put_uleb(fs, text);
    fs[fsn++] = 0x10; fs[fsn++] = 0x10; fs[fsn++] = 0;
    L->size = (L->fs_off + fsn + 15) & ~(size_t)15;
    if (L->size > cap) abort();

    w32(b, 0, 0xFEEDFACFu); w32(b, 4, sp->cputype); w32(b, 8, sp->cpusubtype);
    w32(b, 12, MACHO_FILE_EXECUTE); w32(b, 16, 8); w32(b, 20, (uint32_t)soc); w32(b, 24, 0x80);
    /* segment */
    size_t c = L->seg_cmd;
    w32(b, c, 0x19); w32(b, c + 4, (uint32_t)(72 + (size_t)nsect * 80));
    memcpy(b + c + 8, "__TEXT", 6);
    w64(b, c + 24, SYN_BASE); w64(b, c + 32, L->size); w64(b, c + 40, 0); w64(b, c + 48, L->size);
    w32(b, c + 56, 5); w32(b, c + 60, 5); w32(b, c + 64, (uint32_t)nsect);
    for (int i = 0; i < nsect; i++) {
        size_t s = c + 72 + (size_t)i * 80;
        const char *nm = i == 0 ? "__text" : "__stubs";
        memcpy(b + s, nm, strlen(nm)); memcpy(b + s + 16, "__TEXT", 6);
        size_t o = i == 0 ? text : stubs;
        w64(b, s + 32, SYN_BASE + o); w64(b, s + 40, i == 0 ? 0x40 : 24); w32(b, s + 48, (uint32_t)o);
        w32(b, s + 64, i == 0 ? 0x80000400u : 0x80000408u);
        if (i) w32(b, s + 72, 12);
    }
    L->stubs_sect = c + 72 + 80;
    /* symtab */
    c = L->symtab_cmd;
    w32(b, c, 2); w32(b, c + 4, 24); w32(b, c + 8, (uint32_t)L->sym_off); w32(b, c + 12, 4);
    w32(b, c + 16, (uint32_t)L->str_off); w32(b, c + 20, 24);
    nlist(b, L->sym_off + 0, 7, 0x0F, 1, 0, SYN_BASE + text);
    nlist(b, L->sym_off + 16, 12, 0x0F, 1, 0, SYN_BASE + text + 0x10);
    nlist(b, L->sym_off + 32, 17, 0x01, 0, 0x0100, 0);
    nlist(b, L->sym_off + 48, 2, 0x0F, 1, 0, SYN_BASE + text);
    memcpy(b + L->str_off, " \0_baz\0_foo\0_bar\0_ext\0", 22);
    /* dysymtab */
    c = L->dysymtab_cmd;
    w32(b, c, 0x0B); w32(b, c + 4, 80); w32(b, c + 56, (uint32_t)L->ind_off); w32(b, c + 60, 2);
    w32(b, L->ind_off, 2); w32(b, L->ind_off + 4, 0x80000000u);
    /* uuid */
    c = L->uuid_cmd;
    w32(b, c, 0x1B); w32(b, c + 4, 24); memset(b + c + 8, sp->uuid_fill, 16);
    /* export trie */
    c = L->trie_cmd;
    w32(b, c, 0x80000033u); w32(b, c + 4, 16); w32(b, c + 8, (uint32_t)L->trie_off); w32(b, c + 12, (uint32_t)sp->trie_size);
    memcpy(b + L->trie_off, sp->trie, sp->trie_size);
    /* chained fixups: version, starts, imports, symbols, count, format, symbols_format */
    c = L->chained_cmd;
    w32(b, c, 0x80000034u); w32(b, c + 4, 16); w32(b, c + 8, (uint32_t)L->cf_off); w32(b, c + 12, 47);
    uint8_t *h = b + L->cf_off;
    w32(h, 4, 28); w32(h, 8, 28); w32(h, 12, 36); w32(h, 16, 2); w32(h, 20, 1); w32(h, 24, 0);
    w32(h, 28, 1u | (1u << 9));
    w32(h, 32, 0xFEu | (6u << 9));
    memcpy(h + 36, "\0_ext\0_two\0", 11);
    /* function starts */
    c = L->fstarts_cmd;
    w32(b, c, 0x26); w32(b, c + 4, 16); w32(b, c + 8, (uint32_t)L->fs_off); w32(b, c + 12, (uint32_t)fsn);
    memcpy(b + L->fs_off, fs, fsn);
    /* libSystem */
    c = dylib_cmd;
    w32(b, c, 0x0C); w32(b, c + 4, 56); w32(b, c + 8, 24);
    memcpy(b + c + 24, "/usr/lib/libSystem.B.dylib", 27);
    return L->size;
}

static uint8_t g_img[1 << 15], g_work[1 << 15];

static Spec spec_default(void) {
    Spec sp = { k_trie, sizeof k_trie, MACHO_CPU_ARM64, 0, 0xA1, 0 };
    return sp;
}

/* Open an exact-size heap copy (ASan sees any read past it). */
static MachOError open_copy(MachO *m, uint8_t **hold, const uint8_t *img, size_t n, const MachOWant *w, Arena *a) {
    arena_reset(a);
    *hold = malloc(n ? n : 1);
    memcpy(*hold, img, n);
    return macho_open_mem(m, *hold, n, w, a);
}

static void done_copy(MachO *m, uint8_t *hold) {
    volatile uint64_t x = touch_all(m);
    (void)x;
    macho_close(m);
    free(hold);
}

static bool name_is(const char *name, uint32_t len, const char *want) {
    return len == strlen(want) && memcmp(name, want, len) == 0;
}

static bool long_name_cb(void *user, const char *name, uint32_t len, const MachOExport *e) {
    (void)e;
    if (len == 1500) {
        int ok = 1;
        for (uint32_t i = 0; i < len; i++) if (name[i] != 'a') ok = 0;
        if (ok && name[len] == 0) (*(int *)user)++;
    }
    return true;
}

/* Open g_work (size n) and return error; macho left open for the caller to check. */
#define OPEN_WORK(e, m, hold) MachO m; uint8_t *hold; MachOError e = open_copy(&m, &hold, g_work, L.size, NULL, a)

static int test_synthetic(Arena *a) {
    int failures = 0;
    Spec sp = spec_default();
    Layout L;
    build_image(g_img, sizeof g_img, &sp, &L);
    MachO m; uint8_t *hold; MachOError e;

    /* intact image */
    e = open_copy(&m, &hold, g_img, L.size, NULL, a);
    CHECK(e == MACHO_OK);
    if (e == MACHO_OK) {
        CHECK(m.nsegs == 1 && m.nsects == 2 && m.nlibs == 1 && m.has_uuid && m.uuid[0] == 0xA1);
        CHECK(m.image_base == SYN_BASE);
        CHECK(m.nsyms == 3);
        /* tie at foo's address: nlist order (foo is entry 0, baz entry 3), not string address (baz is first in the table) */
        if (m.nsyms == 3) {
            CHECK(name_is(m.syms[0].name, m.syms[0].name_len, "_foo") && m.syms[0].nlist_index == 0);
            CHECK(name_is(m.syms[1].name, m.syms[1].name_len, "_baz") && m.syms[1].nlist_index == 3);
            CHECK(name_is(m.syms[2].name, m.syms[2].name_len, "_bar") && m.syms[2].offset == L.text_off + 0x10);
            CHECK(m.syms[0].is_code == 1);
        }
        CHECK(m.nstubs == 1 && name_is(m.stubs[0].symbol, m.stubs[0].symbol_len, "_ext") &&
              m.stubs[0].ordinal == 1 && m.stubs[0].size == 12);
        CHECK(m.nimports == 2 && name_is(m.imports[0].name, m.imports[0].name_len, "_ext") && m.imports[0].ordinal == 1 &&
              name_is(m.imports[1].name, m.imports[1].name_len, "_two") && m.imports[1].ordinal == MACHO_ORDINAL_FLAT);
        CHECK(m.nfunc_starts == 3 && m.func_starts[0] == 0x200 && m.func_starts[2] == 0x220);
        CHECK(macho_function_end(&m, 2) == 0x240);
        MachOExport ex;
        CHECK(macho_export_find(&m, "_foo", 4, &ex) && ex.offset == 0x200);
        CHECK(macho_export_find(&m, "_bar", 4, &ex) && ex.offset == 0x210);
        CHECK(!macho_export_find(&m, "_ba", 3, &ex) && !macho_export_find(&m, "_", 1, &ex));
        int n = 0;
        CHECK(macho_exports_walk(&m, count_export, &n) && n == 2);
    }
    done_copy(&m, hold);

    /* export trie: cycle, ULEB overflow */
    memcpy(g_work, g_img, L.size);
    g_work[L.trie_off + 11] = 5; /* foo points back at its parent */
    {
        OPEN_WORK(e2, m2, h2);
        CHECK(e2 == MACHO_OK);
        int n = 0;
        MachOExport ex;
        CHECK(!macho_exports_walk(&m2, count_export, &n));
        CHECK(!macho_export_find(&m2, "_foo", 4, &ex));
        CHECK(macho_export_find(&m2, "_bar", 4, &ex));
        done_copy(&m2, h2);
    }
    memcpy(g_work, g_img, L.size);
    memset(g_work + L.trie_off, 0xFF, 10); g_work[L.trie_off + 10] = 0x01; /* 71-bit value */
    {
        OPEN_WORK(e2, m2, h2);
        CHECK(e2 == MACHO_OK);
        int n = 0;
        MachOExport ex;
        CHECK(!macho_exports_walk(&m2, count_export, &n) && n == 0);
        CHECK(!macho_export_find(&m2, "_foo", 4, &ex));
        done_copy(&m2, h2);
    }
    memcpy(g_work, g_img, L.size);
    w32(g_work, L.trie_cmd + 12, 0xFFFFFFF0u); /* trie size past the file: no trie */
    { OPEN_WORK(e2, m2, h2); MachOExport ex; CHECK(e2 == MACHO_OK && !m2.exports && !macho_export_find(&m2, "_foo", 4, &ex)); done_copy(&m2, h2); }
    memcpy(g_work, g_img, L.size);
    g_work[L.trie_off + 2] = 'x'; g_work[L.trie_off + 12] = 0; /* label of bar loses its text: empty label */
    { OPEN_WORK(e2, m2, h2); int n = 0; CHECK(e2 == MACHO_OK); macho_exports_walk(&m2, count_export, &n); done_copy(&m2, h2); }

    /* a 1500-byte export name (the old buffer stopped at 1024) */
    {
        uint8_t lt[2048];
        Spec s2 = sp;
        s2.trie = lt; s2.trie_size = long_trie(lt, 1500);
        Layout L2;
        build_image(g_work, sizeof g_work, &s2, &L2);
        MachO m2; uint8_t *h2;
        CHECK(open_copy(&m2, &h2, g_work, L2.size, NULL, a) == MACHO_OK);
        int hits = 0;
        char key[1500];
        memset(key, 'a', sizeof key);
        MachOExport ex;
        CHECK(macho_exports_walk(&m2, long_name_cb, &hits) && hits == 1);
        CHECK(macho_export_find(&m2, key, sizeof key, &ex) && ex.offset == 0x200);
        done_copy(&m2, h2);
    }

    /* function starts */
    memcpy(g_work, g_img, L.size);
    memset(g_work + L.fs_off, 0xFF, 5); /* ULEB runs off the end */
    { OPEN_WORK(e2, m2, h2); CHECK(e2 == MACHO_OK && m2.nfunc_starts == 0); done_copy(&m2, h2); }
    memcpy(g_work, g_img, L.size);
    w32(g_work, L.fstarts_cmd + 8, 0xFFFFFFF0u);
    { OPEN_WORK(e2, m2, h2); CHECK(e2 == MACHO_OK && m2.nfunc_starts == 0); done_copy(&m2, h2); }

    /* chained fixups */
    {
        struct { size_t off; uint32_t v; } dmg[] = {
            { 16, 0xFFFFFFFFu },  /* imports_count */
            { 24, 1 },            /* symbols_format: zlib */
            { 20, 9 },            /* imports_format */
            { 8, 0xFFFFFFF0u },   /* imports_offset */
            { 12, 0xFFFFFFF0u },  /* symbols_offset */
        };
        for (size_t i = 0; i < sizeof dmg / sizeof *dmg; i++) {
            memcpy(g_work, g_img, L.size);
            w32(g_work, L.cf_off + dmg[i].off, dmg[i].v);
            OPEN_WORK(e2, m2, h2);
            CHECK(e2 == MACHO_OK && m2.nimports == 0);
            done_copy(&m2, h2);
        }
        memcpy(g_work, g_img, L.size);
        w32(g_work, L.chained_cmd + 12, 0xFFFFFFF0u);
        { OPEN_WORK(e2, m2, h2); CHECK(e2 == MACHO_OK && m2.nimports == 0); done_copy(&m2, h2); }
        /* a bad name offset keeps its slot, so import 1 keeps its index */
        memcpy(g_work, g_img, L.size);
        w32(g_work, L.cf_off + 28, 1u | (0x7FFFFFu << 9));
        OPEN_WORK(e3, m3, h3);
        CHECK(e3 == MACHO_OK && m3.nimports == 2);
        if (m3.nimports == 2) {
            CHECK(m3.imports[0].name_len == 0 && m3.imports[0].name[0] == 0);
            CHECK(name_is(m3.imports[1].name, m3.imports[1].name_len, "_two") && m3.imports[1].ordinal == MACHO_ORDINAL_FLAT);
        }
        done_copy(&m3, h3);
    }

    /* symtab */
    {
        struct { size_t off; uint32_t v; } dmg[] = {
            { 12, 0xFFFFFFFFu },  /* nsyms */
            { 8, 0xFFFFFFF0u },   /* symoff */
            { 16, 0xFFFFFFF0u },  /* stroff */
            { 20, 0xFFFFFFF0u },  /* strsize */
        };
        for (size_t i = 0; i < sizeof dmg / sizeof *dmg; i++) {
            memcpy(g_work, g_img, L.size);
            w32(g_work, L.symtab_cmd + dmg[i].off, dmg[i].v);
            OPEN_WORK(e2, m2, h2);
            CHECK(e2 == MACHO_OK && m2.nsyms == 0 && m2.nstubs == 0);
            done_copy(&m2, h2);
        }
        memcpy(g_work, g_img, L.size);
        w32(g_work, L.sym_off, 0xFFFF); /* foo's name offset leaves the string table */
        { OPEN_WORK(e2, m2, h2); CHECK(e2 == MACHO_OK && m2.nsyms == 2); done_copy(&m2, h2); }
        memcpy(g_work, g_img, L.size);
        memset(g_work + L.str_off, 'z', 24); /* no NUL in the string table: every name is rejected */
        { OPEN_WORK(e2, m2, h2); CHECK(e2 == MACHO_OK && m2.nsyms == 0 && m2.nstubs == 0); done_copy(&m2, h2); }
    }

    /* dysymtab and stubs */
    {
        struct { size_t off; uint32_t v; } dmg[] = {
            { 60, 0xFFFFFFFFu },  /* nindirectsyms */
            { 56, 0xFFFFFFF0u },  /* indirectsymoff */
        };
        for (size_t i = 0; i < sizeof dmg / sizeof *dmg; i++) {
            memcpy(g_work, g_img, L.size);
            w32(g_work, L.dysymtab_cmd + dmg[i].off, dmg[i].v);
            OPEN_WORK(e2, m2, h2);
            CHECK(e2 == MACHO_OK && m2.nstubs == 0 && m2.nsyms == 3);
            done_copy(&m2, h2);
        }
        memcpy(g_work, g_img, L.size);
        w32(g_work, L.ind_off, 1000); /* indirect entry past the symbol table */
        { OPEN_WORK(e2, m2, h2); CHECK(e2 == MACHO_OK && m2.nstubs == 0); done_copy(&m2, h2); }
        memcpy(g_work, g_img, L.size);
        w32(g_work, L.stubs_sect + 68, 5); /* reserved1 past the indirect table */
        { OPEN_WORK(e2, m2, h2); CHECK(e2 == MACHO_OK && m2.nstubs == 0); done_copy(&m2, h2); }
        memcpy(g_work, g_img, L.size);
        w32(g_work, L.stubs_sect + 72, 0); /* reserved2 == 0: stub size unknown */
        { OPEN_WORK(e2, m2, h2); CHECK(e2 == MACHO_OK && m2.nstubs == 0); done_copy(&m2, h2); }
        memcpy(g_work, g_img, L.size);
        w32(g_work, L.stubs_sect + 72, 0xFFFFFFFFu);
        { OPEN_WORK(e2, m2, h2); CHECK(e2 == MACHO_OK && m2.nstubs == 0); done_copy(&m2, h2); }
        memcpy(g_work, g_img, L.size);
        w64(g_work, L.stubs_sect + 40, ~(uint64_t)0); /* section size past the file */
        { OPEN_WORK(e2, m2, h2); CHECK(e2 == MACHO_OK && m2.nstubs == 0); done_copy(&m2, h2); }
        /* 100 stub sections over the same 2 indirect slots: the work stays bounded by nind */
        Spec s2 = sp;
        s2.extra_stub_sects = 100;
        Layout L2;
        build_image(g_work, sizeof g_work, &s2, &L2);
        MachO m2; uint8_t *h2;
        CHECK(open_copy(&m2, &h2, g_work, L2.size, NULL, a) == MACHO_OK);
        CHECK(m2.nsects == 102 && m2.nstubs >= 1 && m2.nstubs <= 2);
        done_copy(&m2, h2);
    }

    /* header and load commands */
    {
        struct { size_t off; uint32_t v; MachOError want; } dmg[] = {
            { 16, 0xFFFFFFFFu, MACHO_ERR_FORMAT },     /* ncmds */
            { 20, 0xFFFFFFF0u, MACHO_ERR_TRUNCATED },  /* sizeofcmds */
        };
        for (size_t i = 0; i < sizeof dmg / sizeof *dmg; i++) {
            memcpy(g_work, g_img, L.size);
            w32(g_work, dmg[i].off, dmg[i].v);
            OPEN_WORK(e2, m2, h2);
            CHECK(e2 == dmg[i].want);
            done_copy(&m2, h2);
        }
        memcpy(g_work, g_img, L.size);
        w32(g_work, L.seg_cmd + 64, 0xFFFFFFFFu); /* nsects */
        { OPEN_WORK(e2, m2, h2); CHECK(e2 == MACHO_ERR_FORMAT); done_copy(&m2, h2); }
        memcpy(g_work, g_img, L.size);
        w32(g_work, L.symtab_cmd + 4, 0); /* cmdsize 0 */
        { OPEN_WORK(e2, m2, h2); CHECK(e2 == MACHO_ERR_FORMAT); done_copy(&m2, h2); }
    }

    /* truncation and byte flips of the synthetic image */
    test_truncation(a, g_img, L.size, &failures);
    return failures;
}

/* ------------------------------------------------------ fat slice choice */

typedef struct { uint32_t cpu, sub; uint8_t uuid; } SliceSpec;

static void be32w(uint8_t *b, size_t o, uint32_t v) { b[o] = (uint8_t)(v >> 24); b[o+1] = (uint8_t)(v >> 16); b[o+2] = (uint8_t)(v >> 8); b[o+3] = (uint8_t)v; }

/* Slices at 0x1000 * (i + 1). Returns the file size. */
static size_t build_fat(uint8_t *out, bool is64, const SliceSpec *ss, uint32_t n) {
    memset(out, 0, 0x1000 * (n + 1));
    be32w(out, 0, is64 ? 0xCAFEBABFu : 0xCAFEBABEu);
    be32w(out, 4, n);
    for (uint32_t i = 0; i < n; i++) {
        Spec sp = { k_trie, sizeof k_trie, ss[i].cpu, ss[i].sub, ss[i].uuid, 0 };
        Layout L;
        build_image(out + 0x1000 * (i + 1), 0x1000, &sp, &L);
        size_t esz = is64 ? 32 : 20, o = 8 + i * esz;
        be32w(out, o, ss[i].cpu); be32w(out, o + 4, ss[i].sub);
        if (is64) { be32w(out, o + 8, 0); be32w(out, o + 12, 0x1000 * (i + 1)); be32w(out, o + 16, 0); be32w(out, o + 20, (uint32_t)L.size); }
        else { be32w(out, o + 8, 0x1000 * (i + 1)); be32w(out, o + 12, (uint32_t)L.size); }
    }
    return 0x1000 * (n + 1);
}

/* uuid byte of the slice picked, or -(error) */
static int pick(Arena *a, const uint8_t *fat, size_t size, const MachOWant *w) {
    MachO m; uint8_t *h;
    MachOError e = open_copy(&m, &h, fat, size, w, a);
    int r = e ? -(int)e : (int)m.uuid[0];
    done_copy(&m, h);
    return r;
}

static int test_fat_choice(Arena *a) {
    int failures = 0;
    static uint8_t fat[0x1000 * 8];
    const SliceSpec ss[] = {
        { MACHO_CPU_ARM64, 0, 0xA1 },
        { MACHO_CPU_ARM64, 2, 0xA2 },           /* arm64e */
        { MACHO_CPU_ARM64, 0x01000002u, 0xA3 }, /* arm64e.x1 */
        { MACHO_CPU_X86_64, 3, 0xB1 },
    };
    for (int is64 = 0; is64 < 2; is64++) {
        size_t size = build_fat(fat, is64, ss, 4);
        uint8_t u3[16], u2[16], un[16];
        memset(u3, 0xA3, 16); memset(u2, 0xA2, 16); memset(un, 0x55, 16);
        MachOWant w;
        w = (MachOWant){ MACHO_CPU_ARM64, false, 0, NULL };
        CHECK(pick(a, fat, size, &w) == 0xA1);
        w = (MachOWant){ MACHO_CPU_ARM64, false, 0, u3 };
        CHECK(pick(a, fat, size, &w) == 0xA3);
        w = (MachOWant){ MACHO_CPU_ARM64, true, 0, u2 };       /* uuid beats subtype */
        CHECK(pick(a, fat, size, &w) == 0xA2);
        w = (MachOWant){ MACHO_CPU_ARM64, true, 2, NULL };
        CHECK(pick(a, fat, size, &w) == 0xA2);
        w = (MachOWant){ MACHO_CPU_ARM64, true, 0x01000002u, NULL };
        CHECK(pick(a, fat, size, &w) == 0xA3);
        w = (MachOWant){ MACHO_CPU_ARM64, true, 0, NULL };
        CHECK(pick(a, fat, size, &w) == 0xA1);
        w = (MachOWant){ MACHO_CPU_ARM64, true, 0x02000002u, un }; /* nothing exact: low bits, then first */
        CHECK(pick(a, fat, size, &w) == 0xA2);
        w = (MachOWant){ MACHO_CPU_ARM64, true, 9, un };       /* nothing matches: first of the cputype */
        CHECK(pick(a, fat, size, &w) == 0xA1);
        w = (MachOWant){ MACHO_CPU_X86_64, false, 0, NULL };
        CHECK(pick(a, fat, size, &w) == 0xB1);
        w = (MachOWant){ MACHO_CPU_X86_64, false, 0, u3 };     /* uuid of another cputype does not count */
        CHECK(pick(a, fat, size, &w) == 0xB1);
        w = (MachOWant){ 0x0100000Eu, false, 0, NULL };
        CHECK(pick(a, fat, size, &w) == -(int)MACHO_ERR_ARCH);
        MachO m; uint8_t *h;
        w = (MachOWant){ MACHO_CPU_ARM64, false, 0, u3 };
        CHECK(open_copy(&m, &h, fat, size, &w, a) == MACHO_OK && m.slice_offset == 0x3000 && m.cpusubtype == 0x01000002u);
        done_copy(&m, h);
    }
    /* fat header damage */
    size_t size = build_fat(fat, false, ss, 4);
    be32w(fat, 4, 0xFFFFFFFFu);
    CHECK(pick(a, fat, size, NULL) == -(int)MACHO_ERR_TRUNCATED);
    be32w(fat, 4, 0);
    CHECK(pick(a, fat, size, NULL) == -(int)MACHO_ERR_ARCH);
    static uint8_t big[0x1000 * 8];
    memcpy(big, fat, size);
    be32w(big, 4, 300); /* fits the file, over the sanity limit */
    CHECK(pick(a, big, sizeof big, NULL) == -(int)MACHO_ERR_FORMAT || sizeof big < 8 + 300 * 20);
    size = build_fat(fat, false, ss, 4);
    be32w(fat, 8 + 8, 0xFFFFFFF0u); /* slice 0 offset past the end */
    MachOWant w0 = { MACHO_CPU_ARM64, false, 0, NULL };
    CHECK(pick(a, fat, size, &w0) == 0xA2); /* the damaged one is not a candidate; the next arm64 slice is */
    size = build_fat(fat, true, ss, 4);
    be32w(fat, 8 + 8, 0xFFFFFFFFu); be32w(fat, 8 + 12, 0xFFFFFFFFu); /* 64-bit offset ~0, size would wrap */
    be32w(fat, 8 + 32 + 8, 0xFFFFFFFFu); be32w(fat, 8 + 32 + 12, 0xFFFFFFFFu);
    be32w(fat, 8 + 64 + 8, 0xFFFFFFFFu); be32w(fat, 8 + 64 + 12, 0xFFFFFFFFu);
    CHECK(pick(a, fat, size, &w0) == -(int)MACHO_ERR_TRUNCATED);
    size = build_fat(fat, false, ss, 4);
    CHECK(pick(a, fat, 0x2000 + 100, &w0) == 0xA1); /* cut after slice 1 starts: slice 0 still whole */
    CHECK(pick(a, fat, 0x1000 + 100, &w0) == -(int)MACHO_ERR_TRUNCATED);
    CHECK(pick(a, fat, 6, &w0) == -(int)MACHO_ERR_FORMAT);

#ifndef _WIN32
    /* macho_open reads just the slice into its own buffer. */
    size = build_fat(fat, false, ss, 4);
    char tmp[] = "/tmp/prof_macho_fat_XXXXXX";
    int fd = mkstemp(tmp);
    CHECK(fd >= 0);
    if (fd >= 0) {
        CHECK(write(fd, fat, size) == (ssize_t)size);
        close(fd);
        uint8_t u3[16];
        memset(u3, 0xA3, 16);
        MachO m;
        MachOWant w = { MACHO_CPU_ARM64, false, 0, u3 };
        arena_reset(a);
        CHECK(macho_open(&m, tmp, &w, a) == MACHO_OK);
        CHECK(m.uuid[0] == 0xA3 && m.file == NULL && m.slice_offset == 0x3000 && m.nsyms == 3 && m.nimports == 2);
        CHECK(touch_all(&m) != 0);
        /* the file vanishing or shrinking after open does not matter */
        CHECK(truncate(tmp, 100) == 0);
        CHECK(touch_all(&m) != 0);
        macho_close(&m);
        /* shrunk before the slice read: error, not a signal */
        arena_reset(a);
        CHECK(macho_open(&m, tmp, &w, a) != MACHO_OK);
        remove(tmp);
    }
#endif
    return failures;
}



#ifdef __APPLE__

static uint8_t *read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc(n > 0 ? (size_t)n : 1);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    fclose(f);
    *size = (size_t)n;
    return buf;
}

static bool find_target(char *out, size_t cap) {
    char exe[2048];
    uint32_t n = sizeof exe;
    if (_NSGetExecutablePath(exe, &n) != 0) return false;
    char *slash = strrchr(exe, '/');
    if (!slash) return false;
    *slash = 0;
    snprintf(out, cap, "%s/spike_target", exe);
    return access(out, R_OK) == 0;
}

/* Each line of `nm -n`: "<hex> <type> <name>" for defined symbols. */
typedef struct { uint64_t addr; char name[128]; } NmSym;

static int run_nm(const char *path, NmSym *out, int cap, int *undef_count, char undef[][64], int undef_cap) {
    char cmd[2300];
    snprintf(cmd, sizeof cmd, "nm -n '%s'", path);
    FILE *p = popen(cmd, "r");
    if (!p) return -1;
    char line[256];
    int n = 0;
    *undef_count = 0;
    while (fgets(line, sizeof line, p)) {
        line[strcspn(line, "\n")] = 0;
        if (line[0] == ' ') {
            if (*undef_count < undef_cap && sscanf(line, " U %63s", undef[*undef_count]) == 1) (*undef_count)++;
            continue;
        }
        unsigned long long a; char t; char name[128];
        if (n < cap && sscanf(line, "%llx %c %127s", &a, &t, name) == 3) {
            out[n].addr = a;
            strcpy(out[n].name, name);
            n++;
        }
    }
    pclose(p);
    return n;
}

static int run_func_starts(const char *path, uint64_t *out, int cap) {
    char cmd[2300];
    snprintf(cmd, sizeof cmd, "dyld_info -function_starts '%s'", path);
    FILE *p = popen(cmd, "r");
    if (!p) return -1;
    char line[256];
    int n = 0;
    while (fgets(line, sizeof line, p)) {
        unsigned long long a;
        const char *s = line;
        while (*s == ' ') s++;
        if (s[0] == '0' && s[1] == 'x' && n < cap && sscanf(s, "%llx", &a) == 1) out[n++] = a;
    }
    pclose(p);
    return n;
}

static void check_symbols(MachO *m, const char *path, int *failures_p) {
    int failures = 0;
    static NmSym nm[256];
    static char undef[64][64];
    int nundef = 0;
    int nn = run_nm(path, nm, 256, &nundef, undef, 64);
    CHECK(nn > 0);
    CHECK((int)m->nsyms == nn);
    for (int i = 0; i < nn && i < (int)m->nsyms; i++) {
        CHECK(m->image_base + m->syms[i].offset == nm[i].addr);
        CHECK(strlen(nm[i].name) == m->syms[i].name_len && memcmp(nm[i].name, m->syms[i].name, m->syms[i].name_len) == 0);
        if (failures) break;
    }
    /* Every stub names an undefined symbol nm lists, and _sin binds to libSystem (ordinal 1). */
    CHECK(m->nstubs > 0 && m->nstubs <= (uint32_t)nundef);
    int found_sin = 0;
    for (uint32_t i = 0; i < m->nstubs; i++) {
        int ok = 0;
        for (int j = 0; j < nundef; j++)
            if (strlen(undef[j]) == m->stubs[i].symbol_len && memcmp(undef[j], m->stubs[i].symbol, m->stubs[i].symbol_len) == 0) ok = 1;
        CHECK(ok);
        CHECK(m->stubs[i].size == 12 || m->stubs[i].size == 16 || m->stubs[i].size == 6);
        if (m->stubs[i].symbol_len == 4 && memcmp(m->stubs[i].symbol, "_sin", 4) == 0) {
            found_sin = 1;
            CHECK(m->stubs[i].ordinal == 1);
            const MachOSection *s = macho_section_for_addr(m, m->image_base + m->stubs[i].offset);
            CHECK(s && s->flags % 256 == 8);
        }
    }
    CHECK(found_sin);
    *failures_p += failures;
}

static void check_basic(MachO *m, int *failures_p) {
    int failures = 0;
    CHECK(m->filetype == MACHO_FILE_EXECUTE);
    CHECK(m->cputype == MACHO_CPU_HOST);
    CHECK(m->has_uuid);
    CHECK(m->install_name == NULL);
    CHECK(m->image_base == 0x100000000ull);
    CHECK(m->nsegs >= 3);
    CHECK(strcmp(m->segs[0].name, "__PAGEZERO") == 0);
    CHECK(m->nlibs >= 1 && m->libs[0].name_len > 0 && strstr(m->libs[0].name, "libSystem") != NULL);
    CHECK(m->exports != NULL);
    MachOExport e;
    CHECK(macho_export_find(m, "_main", 5, &e) && !e.reexport);
    for (uint32_t i = 0; i < m->nsyms; i++)
        if (m->syms[i].name_len == 5 && memcmp(m->syms[i].name, "_main", 5) == 0) CHECK(m->syms[i].offset == e.offset);
    CHECK(!macho_export_find(m, "_nope", 5, &e));
    CHECK(!macho_export_find(m, "_mai", 4, &e));
    if (m->nimports) {
        int ok = 0;
        for (uint32_t i = 0; i < m->nimports; i++)
            if (m->imports[i].name_len == 4 && memcmp(m->imports[i].name, "_sin", 4) == 0) { ok = 1; CHECK(m->imports[i].ordinal == 1); }
        CHECK(ok);
    }
    *failures_p += failures;
}

static void test_fat(Arena *a, const uint8_t *file, size_t size, int *failures_p) {
    int failures = 0;
    /* fat with an x86_64 slice (a copy with the cputype changed) first, then the real one. */
    size_t off0 = 0x4000, off1 = 0x4000 + ((size + 0x3FFF) & ~(size_t)0x3FFF);
    size_t total = off1 + size;
    uint8_t *fat = calloc(1, total);
    uint32_t other = MACHO_CPU_HOST == MACHO_CPU_ARM64 ? MACHO_CPU_X86_64 : MACHO_CPU_ARM64;
    memcpy(fat + off0, file, size);
    memcpy(fat + off1, file, size);
    memcpy(fat + off0 + 4, &other, 4);
    uint32_t host = MACHO_CPU_HOST;
    uint32_t hdr[2 + 10] = {0};
    uint8_t *h = (uint8_t *)hdr;
#define BE(o, v) do { h[o] = (uint8_t)((v) >> 24); h[o+1] = (uint8_t)((v) >> 16); h[o+2] = (uint8_t)((v) >> 8); h[o+3] = (uint8_t)(v); } while (0)
    BE(0, 0xCAFEBABEu); BE(4, 2u);
    BE(8, other); BE(12, 0u); BE(16, (uint32_t)off0); BE(20, (uint32_t)size); BE(24, 14u);
    BE(28, host); BE(32, 0u); BE(36, (uint32_t)off1); BE(40, (uint32_t)size); BE(44, 14u);
#undef BE
    memcpy(fat, h, 48);
    arena_reset(a);
    MachO m;
    CHECK(macho_open_mem(&m, fat, total, 0, a) == MACHO_OK);
    CHECK(m.slice_offset == off1 && m.cputype == MACHO_CPU_HOST && m.nsyms > 0);
    macho_close(&m);
    arena_reset(a);
    CHECK(macho_open_mem(&m, fat, total, &(MachOWant){ .cputype = other }, a) == MACHO_OK && m.slice_offset == off0);
    macho_close(&m);
    /* A slice that points past the end of the file. */
    arena_reset(a);
    CHECK(macho_open_mem(&m, fat, off1 + size / 2, 0, a) == MACHO_ERR_TRUNCATED);
    free(fat);
    *failures_p += failures;
}

#endif /* __APPLE__ */

int test_macho(void) {
    int failures = 0;
    {
        Arena sa;
        CHECK(arena_init(&sa, (size_t)64 << 20));
        failures += test_synthetic(&sa);
        failures += test_fat_choice(&sa);
        arena_release(&sa);
    }
#ifndef __APPLE__
    fprintf(stderr, "test_macho: skipped (needs macOS tools and build/spike_target)\n");
#else
    char path[2300];
    if (!find_target(path, sizeof path)) {
        fprintf(stderr, "test_macho: skipped, spike_target not found next to the test binary\n");
        return 0;
    }
    Arena a;
    CHECK(arena_init(&a, (size_t)256 << 20));

    MachO m;
    MachOError e = macho_open(&m, path, 0, &a);
    CHECK(e == MACHO_OK);
    if (e == MACHO_OK) {
        check_basic(&m, &failures);
        check_symbols(&m, path, &failures);
        int n = 0;
        CHECK(macho_exports_walk(&m, count_export, &n) && n >= 2);
        /* function starts of the unstripped binary: one per function symbol, and
         * every function symbol is a start. */
        uint64_t ref[256];
        int nref = run_func_starts(path, ref, 256);
        CHECK(nref > 0 && (int)m.nfunc_starts == nref);
        for (int i = 0; i < nref && i < (int)m.nfunc_starts; i++) CHECK(m.image_base + m.func_starts[i] == ref[i]);
        CHECK(macho_function_end(&m, m.nfunc_starts - 1) > m.func_starts[m.nfunc_starts - 1]);
        fprintf(stderr, "macho: %u symbols, %u stubs, %d function starts compared with nm and dyld_info\n", m.nsyms, m.nstubs, nref);
        macho_close(&m);
    }

    /* Stripped copy: no function symbols, boundaries from function starts. */
    char tmp[] = "/tmp/prof_macho_XXXXXX";
    int fd = mkstemp(tmp);
    CHECK(fd >= 0);
    if (fd >= 0) {
        close(fd);
        char cmd[4700];
        snprintf(cmd, sizeof cmd, "strip -o '%s' '%s' 2>/dev/null", tmp, path);
        CHECK(system(cmd) == 0);
        arena_reset(&a);
        e = macho_open(&m, tmp, 0, &a);
        CHECK(e == MACHO_OK);
        if (e == MACHO_OK) {
            for (uint32_t i = 0; i < m.nsyms; i++) CHECK(!m.syms[i].is_code || m.syms[i].offset == 0);
            uint64_t ref[256];
            int nref = run_func_starts(tmp, ref, 256);
            CHECK(nref > 0 && (int)m.nfunc_starts == nref);
            for (int i = 0; i < nref && i < (int)m.nfunc_starts; i++) CHECK(m.image_base + m.func_starts[i] == ref[i]);
            CHECK(m.nstubs > 0);
            macho_close(&m);
        }
        size_t size;
        uint8_t *stripped = read_file(tmp, &size);
        CHECK(stripped != NULL);
        if (stripped) {
            test_truncation(&a, stripped, size, &failures);
            free(stripped);
        }
        remove(tmp);
    }

    size_t size;
    uint8_t *file = read_file(path, &size);
    CHECK(file != NULL);
    if (file) {
        test_truncation(&a, file, size, &failures);
        test_fat(&a, file, size, &failures);
        free(file);
    }

    /* Not Mach-O at all. */
    arena_reset(&a);
    static const char junk[] = "#!/bin/sh\necho hi\n and some more text to pass the minimum size";
    CHECK(macho_open_mem(&m, junk, sizeof junk, 0, &a) == MACHO_ERR_FORMAT);
    CHECK(macho_open(&m, "/nonexistent/file", 0, &a) == MACHO_ERR_IO);
    arena_release(&a);
#endif
    return failures;
}
