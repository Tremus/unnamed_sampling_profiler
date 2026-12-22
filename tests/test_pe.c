/* The PE reader. On Windows the function starts and the PDB GUID of sym_fixture.exe are compared with
 * DbgHelp's (the oracle), and kernel32.dll's exports are checked. Everywhere: a synthetic image, then
 * truncated and corrupted copies, which must be refused or parsed without reading outside the buffer. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/arena.h"
#include "base/os_file.h"
#include "symbols/pe.h"

#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
#include "dbghelp_oracle.h"
#endif

static int failures;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* Touch every byte a parsed Pe points at, so a bad pointer faults (or trips ASan). */
static unsigned touch(const Pe *p)
{
    unsigned sum = 0;
    for (uint32_t i = 0; i < p->nexports; i++) {
        const PeExport *x = &p->exports[i];
        for (uint32_t k = 0; k < x->name_len; k++) sum += (unsigned char)x->name[k];
        for (uint32_t k = 0; k < x->forwarder_len; k++) sum += (unsigned char)x->forwarder[k];
        if (x->rva) sum += pe_rva_ptr(p, x->rva, 1) ? 1u : 0u;
    }
    for (uint32_t i = 0; i < p->nfuncs; i++) sum += pe_func_find(p, p->funcs[i].begin) ? 1u : 0u;
    for (uint32_t k = 0; k < p->pdb_path_len; k++) sum += (unsigned char)p->pdb_path[k];
    return sum;
}

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint32_t rng(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return (uint32_t)(rng_state >> 16);
}

/* A copy in an exactly sized heap block, so reads past the end are caught by ASan or the heap. */
static uint8_t *exact_copy(const uint8_t *src, size_t n)
{
    uint8_t *c = malloc(n ? n : 1);
    if (c && n) memcpy(c, src, n);
    return c;
}

static unsigned try_open(const uint8_t *img, size_t n, PeError *err)
{
    Arena a;
    Pe p;
    unsigned sum = 0;
    uint8_t *c = exact_copy(img, n);
    if (!c || !arena_init(&a, (size_t)64 << 20)) { CHECK(0); free(c); return 0; }
    *err = pe_open_mem(&p, c, n, &a);
    if (*err == PE_OK) {
        sum = touch(&p);
        pe_close(&p);
    }
    arena_release(&a);
    free(c);
    return sum;
}

/* Truncated and corrupt copies of one valid image. */
static void abuse(const uint8_t *img, size_t n)
{
    PeError e;
    size_t cuts[] = { 0, 1, 2, 0x3B, 0x40, 0x41, 0x80, 0x100, 0x1F0, 0x400, n / 2, n - 1 };
    for (size_t i = 0; i < sizeof cuts / sizeof cuts[0]; i++) {
        if (cuts[i] >= n) continue;
        try_open(img, cuts[i], &e);
        CHECK(e != PE_OK);
    }

    uint32_t lfanew = (uint32_t)img[0x3C] | (uint32_t)img[0x3D] << 8 | (uint32_t)img[0x3E] << 16 | (uint32_t)img[0x3F] << 24;
    struct { size_t off; uint8_t val; } bad[] = {
        { 0, 'X' },                 /* DOS magic */
        { lfanew, 'X' },            /* PE signature */
        { lfanew + 6, 0 },          /* NumberOfSections = 0 (low byte; high is 0) */
        { lfanew + 7, 0xFF },       /* NumberOfSections huge */
        { lfanew + 0x18, 0x55 },    /* optional header magic */
        { 0x3F, 0x7F },             /* e_lfanew far beyond the file */
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        uint8_t *c = exact_copy(img, n);
        if (bad[i].off >= n) { free(c); continue; }
        c[bad[i].off] = bad[i].val;
        try_open(c, n, &e);
        if (i < 6) CHECK(e != PE_OK);
        free(c);
    }

    /* Random damage anywhere: the result does not matter, only that nothing reads outside the copy. */
    uint8_t *c = exact_copy(img, n);
    size_t hdr = n < 0x400 ? n : 0x400;
    for (int it = 0; it < 3000; it++) {
        memcpy(c, img, n);
        int hits = 1 + (int)(rng() % 6);
        for (int h = 0; h < hits; h++) {
            size_t at = (it & 1) ? rng() % hdr : rng() % n;   /* half the rounds aim at the headers */
            c[at] = (uint8_t)rng();
        }
        try_open(c, n, &e);
    }
    free(c);
}

/* A small valid PE32+ built by hand, so the checks run on every host. One section holding .pdata (with a
 * chained entry), UNWIND_INFO, and an export directory with a name and a forwarder. */
static size_t build_image(uint8_t *b)
{
    memset(b, 0, 0x800);
#define W16(o, v) do { b[(o)] = (uint8_t)(v); b[(o) + 1] = (uint8_t)((v) >> 8); } while (0)
#define W32(o, v) do { W16(o, (v) & 0xFFFF); W16((o) + 2, ((uint32_t)(v)) >> 16); } while (0)
    b[0] = 'M'; b[1] = 'Z';
    W32(0x3C, 0x40);
    memcpy(b + 0x40, "PE\0\0", 4);
    W16(0x44, 0x8664);          /* machine */
    W16(0x46, 1);               /* sections */
    W32(0x48, 0x12345678);      /* timestamp */
    W16(0x54, 0xF0);            /* optional header size */
    W16(0x56, 0x2022);
    uint32_t o = 0x58;
    W16(o, 0x20B);
    W32(o + 56, 0x2000);        /* SizeOfImage */
    W32(o + 60, 0x200);         /* SizeOfHeaders */
    W32(o + 108, 16);
    /* directories at o+112: export (0), exception (3) */
    W32(o + 112 + 0, 0x1100);  W32(o + 112 + 4, 0x80);
    W32(o + 112 + 24, 0x1000); W32(o + 112 + 28, 36);
    uint32_t s = o + 0xF0;
    memcpy(b + s, ".text", 5);
    W32(s + 8, 0x1000);        /* vsize */
    W32(s + 12, 0x1000);       /* rva */
    W32(s + 16, 0x600);        /* raw size */
    W32(s + 20, 0x200);        /* raw offset */
    uint8_t *t = b + 0x200;    /* section data; rva 0x1000 */
    /* .pdata at 0x1000: f1 [0x1200,0x1240) unwind 0x1040; piece [0x1240,0x1260) chained to f1; f2 */
    W32(0x200 + 0x00, 0x1200); W32(0x200 + 0x04, 0x1240); W32(0x200 + 0x08, 0x1040);
    W32(0x200 + 0x0C, 0x1240); W32(0x200 + 0x10, 0x1260); W32(0x200 + 0x14, 0x1050);
    W32(0x200 + 0x18, 0x1300); W32(0x200 + 0x1C, 0x1310); W32(0x200 + 0x20, 0x1040);
    /* UNWIND_INFO at 0x1040: no flags, 0 codes. At 0x1050: CHAININFO, 1 code (padded to 2), parent entry */
    t[0x40] = 1;
    t[0x50] = (uint8_t)(1 | (4 << 3)); t[0x52] = 1;
    W32(0x200 + 0x50 + 4 + 4, 0x1200); W32(0x200 + 0x50 + 4 + 8, 0x1240); W32(0x200 + 0x50 + 4 + 12, 0x1040);
    /* export directory at 0x1100: 2 functions, 1 name. names/ordinals/functions tables after it */
    uint32_t e = 0x200 + 0x100;
    W32(e + 16, 5);             /* base */
    W32(e + 20, 2);
    W32(e + 24, 1);
    W32(e + 28, 0x1140);        /* functions */
    W32(e + 32, 0x1150);        /* names */
    W32(e + 36, 0x1158);        /* ordinals */
    W32(0x200 + 0x140, 0x1200);          /* export 0: code */
    W32(0x200 + 0x144, 0x1160);          /* export 1: forwarder string, inside the directory range */
    W32(0x200 + 0x150, 0x1170);          /* name of export 0 */
    W16(0x200 + 0x158, 0);
    memcpy(b + 0x200 + 0x160, "NTDLL.Foo", 10);
    memcpy(b + 0x200 + 0x170, "Alpha", 6);
    return 0x800;
#undef W16
#undef W32
}

static void test_synthetic(void)
{
    uint8_t img[0x800];
    size_t n = build_image(img);
    Arena a;
    Pe p;
    CHECK(arena_init(&a, (size_t)64 << 20));
    CHECK(pe_open_mem(&p, img, n, &a) == PE_OK);
    CHECK(p.machine == PE_MACHINE_AMD64 && p.is_pe32plus && p.timestamp == 0x12345678u && p.size_of_image == 0x2000u);
    CHECK(p.nsects == 1 && strcmp(p.sects[0].name, ".text") == 0);
    CHECK(p.damaged == 0);
    CHECK(p.nexports == 2);
    if (p.nexports == 2) {
        CHECK(p.exports[0].ordinal == 5 && p.exports[0].rva == 0x1200 && p.exports[0].name && strcmp(p.exports[0].name, "Alpha") == 0);
        CHECK(p.exports[1].ordinal == 6 && p.exports[1].rva == 0 && !p.exports[1].name);
        CHECK(p.exports[1].forwarder && strcmp(p.exports[1].forwarder, "NTDLL.Foo") == 0);
    }
    CHECK(pe_export_find(&p, "Alpha") == &p.exports[0]);
    CHECK(p.nfuncs == 3);
    if (p.nfuncs == 3) {
        CHECK(p.funcs[0].begin == 0x1200 && p.funcs[0].owner == 0x1200);
        CHECK(p.funcs[1].begin == 0x1240 && p.funcs[1].owner == 0x1200);   /* chained piece folded into f1 */
        CHECK(p.funcs[2].begin == 0x1300 && p.funcs[2].owner == 0x1300);
    }
    CHECK(pe_func_find(&p, 0x1250) && pe_func_find(&p, 0x1250)->owner == 0x1200);
    CHECK(!pe_func_find(&p, 0x1260) && !pe_func_find(&p, 0x11FF));
    CHECK(!p.has_codeview);
    pe_close(&p);
    arena_release(&a);
    abuse(img, n);
}

static void put32(uint8_t *b, size_t o, uint32_t v)
{
    b[o] = (uint8_t)v; b[o + 1] = (uint8_t)(v >> 8); b[o + 2] = (uint8_t)(v >> 16); b[o + 3] = (uint8_t)(v >> 24);
}

/* .pdata chains that loop or end outside the image leave the entry its own owner and flag the damage. */
static void test_bad_chains(void)
{
    uint8_t img[0x800];
    for (int variant = 0; variant < 3; variant++) {
        size_t n = build_image(img);
        Arena a;
        Pe p;
        /* the chained piece at 0x1240 has UNWIND_INFO at 0x1050 (file 0x250); its parent entry is at 0x258 */
        if (variant == 0) put32(img, 0x260, 0x1050);        /* parent's unwind is the same info: a loop */
        if (variant == 1) put32(img, 0x258, 0x9999);        /* parent begin outside the image */
        if (variant == 2) put32(img, 0x258, 0x1280);        /* parent begin that no table entry has */
        CHECK(arena_init(&a, (size_t)64 << 20));
        CHECK(pe_open_mem(&p, img, n, &a) == PE_OK);
        CHECK(p.damaged & PE_DAMAGED_PDATA);
        for (uint32_t i = 0; i < p.nfuncs; i++) {
            if (p.funcs[i].begin == 0x1240) CHECK(p.funcs[i].owner == 0x1240);
        }
        pe_close(&p);
        arena_release(&a);
    }
}

/* An export table claiming a million functions, nearly all empty: the arena use follows the entries in
 * use, not the claimed count, and the name lookup needs no scratch table. */
static void test_sparse_exports(void)
{
    enum { NF = 0x100000, TBL = 0x800, RAW = 0x1000 + NF * 4 };
    uint8_t *img = calloc(1, 0x200 + RAW);
    uint8_t tiny[0x800];
    size_t n = build_image(tiny);
    CHECK(img != NULL);
    if (!img) return;
    memcpy(img, tiny, n);
    memset(img + 0x200 + 0x600, 0, RAW - 0x600);
    put32(img, 0x58 + 0xF0 + 16, RAW);            /* SizeOfRawData */
    put32(img, 0x58 + 0xF0 + 8, RAW);             /* VirtualSize */
    put32(img, 0x58 + 56, 0x2000 + RAW);          /* SizeOfImage */
    put32(img, 0x200 + 0x100 + 20, NF);           /* NumberOfFunctions */
    put32(img, 0x200 + 0x100 + 28, 0x1000 + TBL); /* AddressOfFunctions, moved past everything */
    put32(img, 0x200 + TBL, 0x1200);              /* ordinal 5: code */
    put32(img, 0x200 + TBL + 4, 0x1160);          /* ordinal 6: forwarder */
    Arena a;
    Pe p;
    CHECK(arena_init(&a, (size_t)64 << 20));
    CHECK(pe_open_mem(&p, img, 0x200 + RAW, &a) == PE_OK);
    CHECK(p.nexports == 2 && p.damaged == 0);
    CHECK(p.nexports == 2 && p.exports[0].name && strcmp(p.exports[0].name, "Alpha") == 0);
    CHECK(a.used < 4096);
    printf("pe: sparse export table of %u slots used %u arena bytes\n", (unsigned)NF, (unsigned)a.used);
    pe_close(&p);
    arena_release(&a);
    /* a count that does not fit the file is damage, and allocates nothing */
    put32(img, 0x200 + 0x100 + 20, 0xFFFFFFF0u);
    CHECK(arena_init(&a, (size_t)64 << 20));
    CHECK(pe_open_mem(&p, img, 0x200 + RAW, &a) == PE_OK);
    CHECK(p.nexports == 0 && (p.damaged & PE_DAMAGED_EXPORTS) && a.used < 4096);
    pe_close(&p);
    arena_release(&a);
    free(img);
}

#ifdef _WIN32
static const char *const k_names[] = { "fx_known_add", "fx_call_twin_a", "fx_call_twin_b", "fx_section_func",
                                       "fx_twin", "fx_chain_root" };

static void test_fixture(void)
{
    Oracle o;
    Arena a;
    Pe p;
    if (!oracle_open(&o, SYM_FIXTURE_EXE)) { fprintf(stderr, "cannot open %s\n", SYM_FIXTURE_EXE); failures++; return; }
    CHECK(arena_init(&a, (size_t)256 << 20));
    PeError e = pe_open(&p, SYM_FIXTURE_EXE, &a);
    CHECK(e == PE_OK);
    if (e != PE_OK) { oracle_close(&o); arena_release(&a); return; }
    CHECK(p.damaged == 0 && p.is_pe32plus && p.machine == PE_MACHINE_AMD64);
    CHECK(p.nfuncs > 0);
    int with_entry = 0, saw_a = 0, saw_b = 0;
    for (size_t i = 0; i < sizeof k_names / sizeof k_names[0]; i++) {
        uint32_t rva[ORACLE_MAX_FOUND], size[ORACLE_MAX_FOUND];
        int n = oracle_find(&o, k_names[i], rva, size);
        CHECK(n >= 1);
        for (int k = 0; k < n; k++) {
            /* x64 leaf functions with no frame have no .pdata entry; where there is one it must agree */
            const PeFunc *f = pe_func_find(&p, rva[k]);
            if (f) {
                CHECK(f->begin == rva[k] && f->owner == f->begin);
                CHECK(f->end - f->begin == size[k]);
                with_entry++;
            }
            if (f && strcmp(k_names[i], "fx_call_twin_a") == 0) saw_a = 1;
            if (f && strcmp(k_names[i], "fx_call_twin_b") == 0) saw_b = 1;
            printf("pe: %s rva=0x%x oracle size=%u pdata size=%u\n", k_names[i], (unsigned)rva[k], (unsigned)size[k],
                   f ? (unsigned)(f->end - f->begin) : 0u);
        }
    }

    CHECK(saw_a && saw_b && with_entry >= 2);

    /* PDB identity against DbgHelp's module info */
    IMAGEHLP_MODULE64 mi;
    memset(&mi, 0, sizeof mi);
    mi.SizeOfStruct = sizeof mi;
    CHECK(SymGetModuleInfo64((HANDLE)o.proc, o.base, &mi));
    CHECK(p.has_codeview);
    if (p.has_codeview) {
        CHECK(sizeof(GUID) == 16 && memcmp(p.guid, &mi.PdbSig70, 16) == 0);
        CHECK(p.age == mi.PdbAge);
        CHECK(p.pdb_path_len > 4 && _stricmp(p.pdb_path + p.pdb_path_len - 4, ".pdb") == 0);
        printf("pe: pdb %s age=%u guid first dword=%08x\n", p.pdb_path, (unsigned)p.age, (unsigned)(p.guid[0] | p.guid[1] << 8 | p.guid[2] << 16 | (unsigned)p.guid[3] << 24));
    }
    CHECK(p.timestamp == (uint32_t)mi.TimeDateStamp);
    CHECK(p.size_of_image == mi.ImageSize);
    const PeSection *s = pe_section_for_rva(&p, 0x7000);
    CHECK(s && strcmp(s->name, ".fxsec") == 0);

    oracle_close(&o);
    pe_close(&p);
    arena_release(&a);

    /* damage to the real file */
    char *data = NULL;
    size_t len = 0;
    CHECK(os_file_read_all(SYM_FIXTURE_EXE, 0, (size_t)1 << 28, &data, &len) == OS_OK);
    if (data) {
        abuse((const uint8_t *)data, len);
        free(data);
    }
}

static void test_kernel32(void)
{
    char dir[MAX_PATH], path[MAX_PATH + 32];
    Arena a;
    Pe p;
    UINT n = GetSystemDirectoryA(dir, sizeof dir);
    CHECK(n > 0 && n < sizeof dir);
    snprintf(path, sizeof path, "%s\\kernel32.dll", dir);
    CHECK(arena_init(&a, (size_t)256 << 20));
    PeError e = pe_open(&p, path, &a);
    CHECK(e == PE_OK);
    if (e != PE_OK) { arena_release(&a); return; }
    CHECK(p.damaged == 0 && (p.characteristics & 0x2000));
    CHECK(p.nexports > 1000);
    const PeExport *x = pe_export_find(&p, "CreateFileW");
    CHECK(x && x->rva != 0 && !x->forwarder);
    x = pe_export_find(&p, "HeapAlloc");     /* a forwarder to NTDLL.RtlAllocateHeap */
    CHECK(x && x->forwarder && strncmp(x->forwarder, "NTDLL.", 6) == 0);
    /* every address export lies in a section; ordinals ascend */
    uint32_t bad = 0, fwd = 0, named = 0;
    for (uint32_t i = 0; i < p.nexports; i++) {
        const PeExport *y = &p.exports[i];
        if (y->forwarder) fwd++;
        else if (!pe_section_for_rva(&p, y->rva)) bad++;
        if (y->name) named++;
        if (i && y->ordinal <= p.exports[i - 1].ordinal) bad++;
    }
    CHECK(bad == 0 && fwd > 0 && named > 1000);
    /* the same names through the loader: GetProcAddress must be at module base + our rva */
    HMODULE m = LoadLibraryExA(path, NULL, DONT_RESOLVE_DLL_REFERENCES);
    CHECK(m != NULL);
    if (m) {
        uint32_t checked = 0, wrong = 0;
        for (uint32_t i = 0; i < p.nexports; i++) {
            const PeExport *y = &p.exports[i];
            if (!y->name || y->forwarder) continue;
            FARPROC f = GetProcAddress(m, y->name);
            if (f != (FARPROC)((const char *)m + y->rva)) wrong++;
            checked++;
        }
        CHECK(checked > 1000 && wrong == 0);
        FreeLibrary(m);
    }
    printf("pe: kernel32 exports=%u named=%u forwarders=%u pdata=%u\n", (unsigned)p.nexports, (unsigned)named, (unsigned)fwd, (unsigned)p.nfuncs);
    pe_close(&p);
    arena_release(&a);
}
#endif

int test_pe(void)
{
    failures = 0;
    test_synthetic();
    test_bad_chains();
    test_sparse_exports();
#ifdef _WIN32
    test_fixture();
    test_kernel32();
#endif
    printf("test_pe: %d failures\n", failures);
    return failures;
}
