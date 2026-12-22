/* The PE format in the resolver (fmt_pe.c), through the real resolver. Windows only.
 *   - sym_fixture.exe: names, lines and the inline chain from its PDB, the two same-named statics apart;
 *   - kernel32.dll: export names without a PDB, a system module;
 *   - a PDB with another age is not used; a PDB beside the image, in a search directory and in a
 *     symbol-store layout is found by GUID and age, and removing the search path takes it away. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/arena.h"
#include "base/os_file.h"
#include "base/os_path.h"
#include "base/os_proc.h"
#include "base/os_thread.h"
#include "dbghelp_oracle.h"
#include "symbols/fmt_pe.h"
#include "symbols/image_format.h"
#include "symbols/pdb.h"
#include "symbols/pe.h"
#include "symbols/symbols.h"
#include "test_env.h"

#define PATH 1100

static int failures;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static SymModule add(Symbols *s, const char *path, uint32_t epoch)
{
    SymModuleDesc d;
    memset(&d, 0, sizeof d);
    d.path = path;
    d.path_len = (uint32_t)strlen(path);
    d.epoch = epoch;
    return s->ops->add_module(s, &d);
}

/* Ask for a module and wait until it is read. */
static SymStatus lookup_wait(Symbols *s, SymModule m, uint64_t off, SymLookup *lk)
{
    SymStatus st = SYM_PENDING;
    for (int t = 0; t < 10000 && (st = s->ops->lookup(s, m, off, 0, lk)) == SYM_PENDING; t++) os_sleep_ms(1);
    return st;
}

static SymModuleInfo wait_source(Symbols *s, SymModule m, uint32_t source)
{
    SymModuleInfo mi;
    memset(&mi, 0, sizeof mi);
    for (int t = 0; t < 10000; t++) {
        if (s->ops->module_info(s, m, &mi) && mi.state == SYM_STATE_DONE && mi.source == source) break;
        os_sleep_ms(1);
    }
    return mi;
}

static int ends_with(const char *s, size_t n, const char *suf)
{
    size_t l = strlen(suf);
    return n >= l && os_path_equal(s + n - l, suf);
}

/* ---------------------------------------------------------------- the fixture */

static void test_fixture(void)
{
    Symbols *s = symbols_create(NULL, NULL);
    CHECK(s != NULL);
    if (!s) return;
    SymModule m = add(s, SYM_FIXTURE_EXE, 1);
    SymLookup lk;
    Oracle o;
    if (!oracle_open(&o, SYM_FIXTURE_EXE)) { fprintf(stderr, "test_fmt_pe: oracle_open failed\n"); failures++; s->ops->destroy(s); return; }
    uint32_t rva[ORACLE_MAX_FOUND], size[ORACLE_MAX_FOUND];

    CHECK(oracle_find(&o, "fx_known_add", rva, size) == 1);
    CHECK(lookup_wait(s, m, rva[0], &lk) == SYM_RESOLVED);
    CHECK(lk.count == 1 && lk.frames[0].name_len == 12 && memcmp(lk.frames[0].name, "fx_known_add", 12) == 0);
    CHECK(lk.frames[0].func_start == rva[0] && lk.frames[0].func_size == size[0]);
    CHECK((lk.frames[0].flags & SYM_FRAME_HAS_LINE) && lk.frames[0].line > 0);
    CHECK(lk.frames[0].decl_file == NULL && lk.frames[0].decl_line == 0);
    CHECK(strcmp(lk.module_name, "sym_fixture.exe") == 0);

    SymModuleInfo mi;
    CHECK(s->ops->module_info(s, m, &mi));
    CHECK(mi.state == SYM_STATE_DONE && mi.source == SYM_SOURCE_PDB);
    CHECK((mi.flags & SYM_MODULE_HAS_LINES) && (mi.flags & SYM_MODULE_HAS_INLINE) && !(mi.flags & SYM_MODULE_SYSTEM));
    CHECK(ends_with(mi.debug_path, mi.debug_path_len, "sym_fixture.pdb") && mi.error_len == 0);
    CHECK(mi.function_count >= 7);

    /* the inline chain: in3 in2 in1 root, as the oracle has it */
    CHECK(oracle_find(&o, "fx_chain_root", rva, size) == 1);
    uint32_t at = 0;
    for (uint32_t a = rva[0]; a < rva[0] + size[0] && !at; a++) {
        OracleChain c;
        if (oracle_at(&o, a, &c) && c.n == 4) at = a;
    }
    CHECK(at != 0);
    if (at) {
        CHECK(lookup_wait(s, m, at, &lk) == SYM_RESOLVED && lk.count == 4);
        static const char *const nm[4] = { "fx_in3", "fx_in2", "fx_in1", "fx_chain_root" };
        for (uint32_t k = 0; k < lk.count && k < 4; k++) {
            CHECK(strlen(nm[k]) == lk.frames[k].name_len && memcmp(lk.frames[k].name, nm[k], lk.frames[k].name_len) == 0);
            CHECK(((lk.frames[k].flags & SYM_FRAME_INLINED) != 0) == (k < 3));
            CHECK(lk.frames[k].func_start == rva[0]);
            if (k < 3) CHECK(lk.frames[k].decl_file != NULL && lk.frames[k].decl_line != 0);
        }
        SymRange r;
        CHECK(s->ops->function_range(s, m, at, 0, &r) == SYM_RESOLVED && r.start == rva[0] && r.size == size[0]);
    }

    /* two statics with one name stay two functions */
    CHECK(oracle_find(&o, "fx_twin", rva, size) == 2);
    SymLookup la, lb;
    CHECK(lookup_wait(s, m, rva[0], &la) == SYM_RESOLVED && lookup_wait(s, m, rva[1], &lb) == SYM_RESOLVED);
    CHECK(la.frames[0].func_start != lb.frames[0].func_start);
    CHECK(la.frames[0].file && lb.frames[0].file && strcmp(la.frames[0].file, lb.frames[0].file) != 0);

    /* the function in its own section */
    CHECK(oracle_find(&o, "fx_section_func", rva, size) == 1);
    CHECK(lookup_wait(s, m, rva[0], &lk) == SYM_RESOLVED && lk.frames[0].name_len == 15);
    /* a return address one past the end of a function is the next one's, minus one: the call */
    CHECK(s->ops->lookup(s, m, rva[0] + size[0], SYM_LOOKUP_RETURN_ADDRESS, &lk) == SYM_RESOLVED &&
          lk.frames[lk.count - 1].func_start == rva[0]);
    CHECK(s->ops->lookup(s, m, 1, 0, &lk) == SYM_NO_FUNC);   /* the headers */

    oracle_close(&o);
    s->ops->destroy(s);
}

/* ----------------------------------------------------------------- kernel32 */

static void test_kernel32(void)
{
    char root[PATH], path[PATH];
    if (os_getenv("SystemRoot", root, sizeof root) != OS_OK) snprintf(root, sizeof root, "C:\\Windows");
    snprintf(path, sizeof path, "%s\\System32\\kernel32.dll", root);
    char saved[4096];
    int had = os_getenv("_NT_SYMBOL_PATH", saved, sizeof saved) == OS_OK;
    test_env_put("_NT_SYMBOL_PATH", NULL);     /* no cache of Microsoft's PDBs may be found */

    Arena a;
    Pe pe;
    CHECK(arena_init(&a, (size_t)64 << 20));
    CHECK(pe_open(&pe, path, &a) == PE_OK);
    /* a code export that is not a forwarder, alone at its address */
    const PeExport *ex = NULL;
    for (uint32_t i = 0; i < pe.nexports && !ex; i++) {
        const PeExport *x = &pe.exports[i];
        if (!x->name || x->forwarder || !x->rva) continue;
        const PeSection *sec = pe_section_for_rva(&pe, x->rva);
        if (!sec || !(sec->characteristics & 0x20000000u)) continue;
        int alone = 1;
        for (uint32_t k = 0; k < pe.nexports; k++) if (k != i && pe.exports[k].rva == x->rva) alone = 0;
        if (alone) ex = x;
    }
    CHECK(ex != NULL);

    Symbols *s = symbols_create(NULL, NULL);
    CHECK(s != NULL);
    if (s && ex) {
        SymModule m = add(s, path, 1);
        SymLookup lk;
        CHECK(lookup_wait(s, m, ex->rva, &lk) == SYM_RESOLVED);
        CHECK(lk.count == 1 && lk.frames[0].name_len == ex->name_len && memcmp(lk.frames[0].name, ex->name, ex->name_len) == 0);
        CHECK(!(lk.frames[0].flags & SYM_FRAME_SYNTHETIC) && lk.frames[0].func_start == ex->rva);
        CHECK(!(lk.frames[0].flags & SYM_FRAME_HAS_LINE));
        /* inside the function, same answer */
        CHECK(s->ops->lookup(s, m, (uint64_t)ex->rva + 1, 0, &lk) == SYM_RESOLVED && lk.frames[0].func_start == ex->rva);
        SymModuleInfo mi;
        CHECK(s->ops->module_info(s, m, &mi));
        CHECK(mi.source == SYM_SOURCE_SYMBOL_TABLE && mi.debug_path_len == 0 && (mi.flags & SYM_MODULE_SYSTEM));
        CHECK(!(mi.flags & SYM_MODULE_HAS_LINES));
        CHECK(mi.install_name_len == 12 && os_path_equal(mi.install_name, "kernel32.dll"));
        CHECK(strcmp(mi.name, "kernel32.dll") == 0);
    }
    if (s) s->ops->destroy(s);
    pe_close(&pe);
    arena_release(&a);
    test_env_put("_NT_SYMBOL_PATH", had ? saved : NULL);
}

/* ---------------------------------------------- the PDB must match GUID and age */

/* Copy the fixture executable to dst, optionally with the age in its CodeView record raised by one and
 * the drive letter of its PDB path changed, so that the build directory's PDB is not found by the path. */
static int copy_exe(const char *dst, int bump_age)
{
    char *data = NULL;
    size_t n = 0;
    if (os_file_read_all(SYM_FIXTURE_EXE, 0, (size_t)1 << 28, &data, &n) != OS_OK) return 0;
    Arena a;
    Pe pe;
    int ok = 0;
    if (arena_init(&a, (size_t)64 << 20)) {
        if (pe_open_mem(&pe, data, n, &a) == PE_OK && pe.has_codeview && pe.pdb_path_len > 3) {
            char *path = (char *)(uintptr_t)pe.pdb_path;
            uint8_t *age = (uint8_t *)path - 4;
            path[0] = 'Q';
            if (bump_age) age[0] = (uint8_t)(age[0] + 1);
            ok = os_file_write_atomic(dst, data, n) == OS_OK;
            pe_close(&pe);
        }
        arena_release(&a);
    }
    free(data);
    return ok;
}

static int copy_file(const char *src, const char *dst)
{
    char *data = NULL;
    size_t n = 0;
    if (os_file_read_all(src, 0, (size_t)1 << 30, &data, &n) != OS_OK) return 0;
    int ok = os_file_write_atomic(dst, data, n) == OS_OK;
    free(data);
    return ok;
}

/* "<GUID><age>" as the symbol store names it, worked out here from the exe's own record. */
static int store_name(const char *exe, char *out, size_t cap)
{
    Arena a;
    Pe pe;
    int ok = 0;
    if (!arena_init(&a, (size_t)64 << 20)) return 0;
    if (pe_open(&pe, exe, &a) == PE_OK && pe.has_codeview) {
        const uint8_t *g = pe.guid;
        snprintf(out, cap, "%08X%04X%04X%02X%02X%02X%02X%02X%02X%02X%02X%X", (unsigned)(g[0] | g[1] << 8 | g[2] << 16 | (unsigned)g[3] << 24),
                 (unsigned)(g[4] | g[5] << 8), (unsigned)(g[6] | g[7] << 8), g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15],
                 (unsigned)pe.age);
        ok = 1;
        pe_close(&pe);
    }
    arena_release(&a);
    return ok;
}

static void test_age_and_search(void)
{
    char root[PATH], d_age[PATH], d_beside[PATH], d_store[PATH], d_flat[PATH], p[PATH], q[PATH];
    char saved[4096];
    int had = os_getenv("_NT_SYMBOL_PATH", saved, sizeof saved) == OS_OK;
    test_env_put("_NT_SYMBOL_PATH", NULL);
    CHECK(os_temp_dir("fmtpe", root, sizeof root) == OS_OK);
    if (!*root) return;
    os_path_join(d_age, sizeof d_age, root, "age");
    os_path_join(d_beside, sizeof d_beside, root, "beside");
    os_path_join(d_store, sizeof d_store, root, "store");
    os_path_join(d_flat, sizeof d_flat, root, "flat");
    CHECK(os_mkdir(d_age) == OS_OK && os_mkdir(d_beside) == OS_OK && os_mkdir(d_store) == OS_OK && os_mkdir(d_flat) == OS_OK);

    Symbols *s = symbols_create(NULL, NULL);
    CHECK(s != NULL);
    if (!s) { test_rm_rf(root); return; }

    /* another age: the PDB beside the image is not the one it names */
    char exe_age[PATH];
    os_path_join(exe_age, sizeof exe_age, d_age, "sym_fixture.exe");
    os_path_join(p, sizeof p, d_age, "sym_fixture.pdb");
    CHECK(copy_exe(exe_age, 1) && copy_file(SYM_FIXTURE_PDB, p));
    SymModule m1 = add(s, exe_age, 1);
    SymLookup lk;
    CHECK(lookup_wait(s, m1, 0x1000, &lk) != SYM_PENDING);
    SymModuleInfo mi;
    CHECK(s->ops->module_info(s, m1, &mi));
    CHECK(mi.state == SYM_STATE_DONE && mi.source != SYM_SOURCE_PDB && mi.debug_path_len == 0 && mi.error_len > 0);
    CHECK(mi.source == SYM_SOURCE_SYMBOL_TABLE || mi.source == SYM_SOURCE_FUNCTION_STARTS);
    CHECK(!(mi.flags & SYM_MODULE_HAS_LINES));

    /* the same age and a PDB beside it: used (the CodeView path points nowhere) */
    char exe_beside[PATH];
    os_path_join(exe_beside, sizeof exe_beside, d_beside, "sym_fixture.exe");
    os_path_join(p, sizeof p, d_beside, "sym_fixture.pdb");
    CHECK(copy_exe(exe_beside, 0) && copy_file(SYM_FIXTURE_PDB, p));
    SymModule m2 = add(s, exe_beside, 1);
    CHECK(lookup_wait(s, m2, 0x1000, &lk) != SYM_PENDING);
    mi = wait_source(s, m2, SYM_SOURCE_PDB);
    CHECK(mi.source == SYM_SOURCE_PDB && ends_with(mi.debug_path, mi.debug_path_len, "beside\\sym_fixture.pdb"));

    /* late loading: no PDB near the image; a search directory with a PDB in a symbol-store layout */
    char exe_late[PATH], hex[64], sub[PATH];
    os_path_join(exe_late, sizeof exe_late, d_flat, "late.exe");
    CHECK(copy_exe(exe_late, 0));
    CHECK(store_name(exe_late, hex, sizeof hex));
    SymModule m3 = add(s, exe_late, 1);
    CHECK(lookup_wait(s, m3, 0x1000, &lk) != SYM_PENDING);
    CHECK(s->ops->module_info(s, m3, &mi) && mi.source != SYM_SOURCE_PDB);
    /* the image names sym_fixture.pdb: <store>\sym_fixture.pdb\<GUID><age>\sym_fixture.pdb */
    os_path_join(p, sizeof p, d_store, "sym_fixture.pdb");
    CHECK(os_mkdir(p) == OS_OK);
    os_path_join(sub, sizeof sub, p, hex);
    CHECK(os_mkdir(sub) == OS_OK);
    os_path_join(q, sizeof q, sub, "sym_fixture.pdb");
    CHECK(copy_file(SYM_FIXTURE_PDB, q));
    uint64_t gen = s->ops->generation(s);
    CHECK(s->ops->add_search_path(s, d_store));
    CHECK(s->ops->generation(s) != gen);
    mi = wait_source(s, m3, SYM_SOURCE_PDB);
    CHECK(mi.source == SYM_SOURCE_PDB && mi.debug_path_len > 0 && ends_with(mi.debug_path, mi.debug_path_len, "sym_fixture.pdb"));
    CHECK((mi.flags & SYM_MODULE_HAS_LINES) && lookup_wait(s, m3, 0x1000, &lk) == SYM_RESOLVED);
    /* removing the path takes the PDB away again */
    CHECK(s->ops->remove_search_path(s, d_store));
    mi = wait_source(s, m3, SYM_SOURCE_SYMBOL_TABLE);
    CHECK(mi.source == SYM_SOURCE_SYMBOL_TABLE || mi.source == SYM_SOURCE_FUNCTION_STARTS);
    CHECK(mi.debug_path_len == 0);

    /* a flat directory of PDBs is indexed by GUID and age: it holds the original PDB, so the image that
     * names it finds it, and the one whose age was raised does not */
    CHECK(s->ops->add_search_path(s, d_age));
    mi = wait_source(s, m3, SYM_SOURCE_PDB);
    CHECK(mi.source == SYM_SOURCE_PDB && ends_with(mi.debug_path, mi.debug_path_len, "age\\sym_fixture.pdb"));
    CHECK(s->ops->module_info(s, m1, &mi) && mi.source != SYM_SOURCE_PDB && mi.debug_path_len == 0);

    s->ops->destroy(s);
    test_rm_rf(root);
    test_env_put("_NT_SYMBOL_PATH", had ? saved : NULL);
}

static const char *t_intern(void *user, const char *s, size_t len)
{
    (void)user; (void)len;
    return s;
}

static const char *t_synth(void *user, const char *m, uint64_t start)
{
    (void)user; (void)m; (void)start;
    return "synthetic";
}

/* A PDB procedure of size 0 plus an export at the same address: the PDB name is the one kept. */
static void test_pdb_size0_wins(void)
{
    PeSection sec;
    memset(&sec, 0, sizeof sec);
    sec.rva = 0x1000;
    sec.vsize = 0x1000;
    sec.characteristics = 0x20000000u;      /* IMAGE_SCN_MEM_EXECUTE */
    PeExport ex;
    memset(&ex, 0, sizeof ex);
    ex.name = "ExportName";
    ex.name_len = 10;
    ex.ordinal = 1;
    ex.rva = 0x1100;
    Pe pe;
    memset(&pe, 0, sizeof pe);
    pe.sects = &sec;
    pe.nsects = 1;
    pe.exports = &ex;
    pe.nexports = 1;
    PdbFunc pf;
    memset(&pf, 0, sizeof pf);
    pf.rva = 0x1100;
    pf.size = 0;
    pf.name = "PdbName";
    Pdb pdb;
    memset(&pdb, 0, sizeof pdb);
    pdb.funcs = &pf;
    pdb.nfuncs = 1;

    Arena scratch;
    ImgTables t;
    memset(&t, 0, sizeof t);
    CHECK(arena_init(&scratch, 1u << 16) && arena_init(&t.arena, 1u << 16));
    ImgCtx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.scratch = &scratch;
    ctx.intern = t_intern;
    ctx.intern_synthetic = t_synth;
    uint32_t named = 0;
    CHECK(pe_build_funcs(&ctx, &t, &pe, &pdb, "m", &named));
    CHECK(t.nfuncs == 1 && t.funcs[0].start == 0x1100);
    CHECK(t.nfuncs == 1 && strcmp(t.funcs[0].name, "PdbName") == 0);
    CHECK(named == 0);
    arena_release(&t.arena);
    arena_release(&scratch);
}

int test_fmt_pe(void)
{
    failures = 0;
    test_fixture();
    test_kernel32();
    test_age_and_search();
    test_pdb_size0_wins();
    return failures;
}
