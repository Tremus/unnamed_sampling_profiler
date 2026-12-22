/* The PDB reader (functions and lines). Everywhere: garbage and a damaged PDB are refused or parsed
 * without reading outside the buffers. On Windows, with the fixture PDB (sym_fixture.pdb): the identity
 * matches the exe's CodeView record, and every function and every line-table row equals DbgHelp's
 * answer (the DbgHelp oracle, dbghelp_oracle.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_file.h"
#include "symbols/pdb.h"
#include "symbols/pe.h"

#if defined(_WIN32) && defined(SYM_FIXTURE_PDB)
#define HAVE_FIXTURE 1
#include "dbghelp_oracle.h"
#endif

static int failures;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint32_t rng(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return (uint32_t)(rng_state >> 16);
}

#ifdef HAVE_FIXTURE

static unsigned touch_str(const char *s)
{
    unsigned sum = 0;
    if (s) for (; *s; s++) sum += (unsigned char)*s;
    return sum;
}

/* Every frame of a lookup at rva, with a full and with a short output array. */
static unsigned touch_lookup(const Pdb *p, uint32_t rva)
{
    PdbFrame fr[PDB_MAX_DEPTH + 1];
    unsigned sum = 0;
    static const int caps[3] = { PDB_MAX_DEPTH + 1, 2, 1 };
    for (int c = 0; c < 3; c++) {
        bool tr = false;
        int n = pdb_lookup(p, rva, fr, caps[c], &tr);
        if (n < 0 || n > caps[c]) { failures++; return sum; }
        if (n > 0 && (fr[n - 1].inlined || pdb_func_find(p, rva) == NULL)) failures++;
        if (c == 0 && tr) failures++;
        for (int i = 0; i < n; i++)
            sum += touch_str(fr[i].name) + touch_str(fr[i].file) + touch_str(fr[i].decl_file) + fr[i].line + fr[i].decl_line;
    }
    return sum;
}

/* Read everything a parsed Pdb points at, so a bad pointer faults (or trips ASan). */
static unsigned touch(const Pdb *p)
{
    unsigned sum = 0;
    for (uint32_t i = 0; i < p->nmods; i++) sum += p->mods[i].name[0];
    for (uint32_t i = 0; i < p->nfiles; i++) sum += (unsigned char)p->files[i][0];
    for (uint32_t i = 0; i < p->nfuncs; i++) {
        const PdbFunc *f = &p->funcs[i];
        for (const char *s = f->name; *s; s++) sum += (unsigned char)*s;
        const PdbFunc *g = pdb_func_find(p, f->rva);
        sum += g ? 1u : 0u;
        PdbLoc loc;
        if (pdb_line_find(p, f->rva, &loc)) {
            sum += loc.line;
            if (loc.file) sum += (unsigned char)loc.file[0];
        }
    }
    for (uint32_t i = 0; i < p->nlines; i++) {
        PdbLoc loc;
        if (pdb_line_find(p, p->lines[i].rva, &loc) && loc.file) sum += (unsigned char)loc.file[0];
    }
    for (uint32_t i = 0; i < p->nsites; i++) {
        const PdbSite *s = &p->sites[i];
        if (s->name) sum += (unsigned char)s->name[0];
        if (s->decl_file < p->nfiles) sum += (unsigned char)p->files[s->decl_file][0];
        sum += s->parent < i ? 1u : 0u;
    }
    for (uint32_t i = 0; i < p->nranges; i++) {
        const PdbRange *r = &p->ranges[i];
        sum += (r->lo < r->hi && r->site < p->nsites) ? 1u : 0u;
        uint32_t at[2] = { r->lo, r->hi - 1 };
        for (int k = 0; k < 2; k++) sum += touch_lookup(p, at[k]);
    }
    for (uint32_t i = 0; i < p->nfuncs; i++) {
        const PdbFunc *f = &p->funcs[i];
        sum += touch_lookup(p, f->rva);
        if (f->size) sum += touch_lookup(p, f->rva + f->size - 1);
    }
    return sum;
}

#endif /* HAVE_FIXTURE */

static void test_garbage(void)
{
    Pdb p;
    static const uint8_t magic[32] = "Microsoft C/C++ MSF 7.00\r\n\x1a" "DS\0\0\0";
    uint8_t buf[256];

    CHECK(pdb_open_mem(&p, NULL, 0) == PDB_ERR_TRUNCATED);
    CHECK(pdb_open_mem(&p, "abc", 3) == PDB_ERR_FORMAT);
    memset(buf, 0, sizeof buf);
    CHECK(pdb_open_mem(&p, buf, sizeof buf) == PDB_ERR_FORMAT);
    CHECK(pdb_open_mem(&p, magic, 20) == PDB_ERR_TRUNCATED);
    memcpy(buf, magic, 32);
    CHECK(pdb_open_mem(&p, buf, 40) == PDB_ERR_TRUNCATED);
    CHECK(pdb_open_mem(&p, buf, sizeof buf) == PDB_ERR_FORMAT);   /* block size 0 */
    CHECK(p.nfuncs == 0 && p.funcs == NULL);
    CHECK(pdb_open(&p, "this/file/does/not/exist.pdb") == PDB_ERR_IO);
    pdb_close(&p);
    for (int i = 0; i < 200; i++) {                                /* random bytes behind a good magic */
        memcpy(buf, magic, 32);
        for (size_t k = 32; k < sizeof buf; k++) buf[k] = (uint8_t)rng();
        PdbError e = pdb_open_mem(&p, buf, sizeof buf);
        CHECK(e != PDB_OK);
        pdb_close(&p);
    }
}

#ifdef HAVE_FIXTURE

static int same_path(const char *a, const char *b)
{
    if (!a || !b) return 0;
    for (;; a++, b++) {
        char x = *a == '/' ? '\\' : *a, y = *b == '/' ? '\\' : *b;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
        if (!x) return 1;
    }
}

/* Rows sharing the address rva (MSVC emits two at a function start): the first one's line, or false
 * when only one row starts there. DbgHelp answers that one at the exact address; we answer the last. */
static int tie_first(const Pdb *p, uint32_t rva, uint32_t *line)
{
    uint32_t lo = 0, hi = p->nlines;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (p->lines[mid].rva < rva) lo = mid + 1;
        else hi = mid;
    }
    if (lo + 1 < p->nlines && p->lines[lo].rva == rva && p->lines[lo + 1].rva == rva) {
        *line = p->lines[lo].line;
        return 1;
    }
    return 0;
}

static void test_oracle(const Pdb *p)
{
    Oracle o;
    if (!oracle_open(&o, SYM_FIXTURE_EXE)) { fprintf(stderr, "test_pdb: oracle_open failed\n"); failures++; return; }

    /* every function: name, start and size */
    uint32_t nproc = 0, bad_fn = 0;
    for (uint32_t i = 0; i < p->nfuncs; i++) {
        const PdbFunc *f = &p->funcs[i];
        if (f->flags & PDB_FUNC_PUBLIC) continue;
        nproc++;
        uint32_t rva[ORACLE_MAX_FOUND], size[ORACLE_MAX_FOUND];
        int n = oracle_find(&o, f->name, rva, size), hit = 0;
        for (int k = 0; k < n; k++) if (rva[k] == f->rva && size[k] == f->size) hit = 1;
        OracleChain c;
        int at = oracle_at(&o, f->rva, &c) && c.n >= 1 && strcmp(c.f[c.n - 1].name, f->name) == 0;
        if (!hit || !at) {
            bad_fn++;
            if (bad_fn < 10) fprintf(stderr, "function %s rva 0x%x size 0x%x: oracle find %d hit %d at %d\n", f->name, (unsigned)f->rva, (unsigned)f->size, n, hit, at);
        }
    }
    CHECK(bad_fn == 0);
    CHECK(nproc >= 7);

    /* every fixture function is found at the oracle's start, with its name */
    {
        static const char *const names[] = { "fx_known_add", "fx_call_twin_a", "fx_call_twin_b", "fx_chain_root",
                                             "fx_section_func", "fx_twin" };
        for (size_t k = 0; k < sizeof names / sizeof names[0]; k++) {
            uint32_t rva[ORACLE_MAX_FOUND], size[ORACLE_MAX_FOUND];
            int n = oracle_find(&o, names[k], rva, size);
            CHECK(n == (strcmp(names[k], "fx_twin") == 0 ? 2 : 1));
            for (int i = 0; i < n; i++) {
                const PdbFunc *f = pdb_func_find(p, rva[i]);
                CHECK(f != NULL);
                if (!f) continue;
                CHECK(f->rva == rva[i] && f->size == size[i]);
                CHECK(strcmp(f->name, names[k]) == 0);
                CHECK(!(f->flags & PDB_FUNC_PUBLIC));
            }
        }
    }

    /* every line row, and every byte of every procedure */
    uint32_t rows = 0, ties = 0, bad_row = 0, bad_byte = 0, bytes = 0;
    for (uint32_t i = 0; i < p->nlines; i++) {
        const PdbLine *l = &p->lines[i];
        int tie = (i + 1 < p->nlines && p->lines[i + 1].rva == l->rva);
        const PdbFunc *f = pdb_func_find(p, l->rva);
        PdbLoc loc;
        int found = pdb_line_find(p, l->rva, &loc);
        if (tie) continue;                 /* the last row of the run is the one that answers */
        if (!f || (f->flags & PDB_FUNC_PUBLIC)) continue;
        CHECK(found && loc.line == l->line);
        OracleChain c;
        if (!oracle_at(&o, l->rva, &c)) { bad_row++; continue; }
        const OracleFrame *of = &c.f[c.n - 1];
        uint32_t first_line = l->line;
        rows++;
        if (tie_first(p, l->rva, &first_line)) ties++;      /* DbgHelp's exact-address answer is the first row */
        if (strcmp(of->name, f->name) != 0 || of->line != first_line || (l->line && !same_path(of->file, loc.file))) {
            bad_row++;
            if (bad_row < 10)
                fprintf(stderr, "row rva 0x%x: ours %s %s:%u, oracle %s %s:%u\n", (unsigned)l->rva, f->name, loc.file ? loc.file : "-",
                        (unsigned)l->line, of->name, of->file, (unsigned)of->line);
        }
    }
    for (uint32_t i = 0; i < p->nfuncs; i++) {
        const PdbFunc *f = &p->funcs[i];
        if (f->flags & PDB_FUNC_PUBLIC) continue;
        for (uint32_t a = f->rva; a < f->rva + f->size; a++) {
            OracleChain c;
            PdbLoc loc;
            int found = pdb_line_find(p, a, &loc);
            if (!oracle_at(&o, a, &c)) { bad_byte++; continue; }
            const OracleFrame *of = &c.f[c.n - 1];
            bytes++;
            uint32_t want = found ? loc.line : 0;
            tie_first(p, a, &want);
            if (of->line != want || (of->line && !same_path(of->file, loc.file))) {
                bad_byte++;
                if (bad_byte < 10) fprintf(stderr, "byte 0x%x in %s: ours %u, oracle %u\n", (unsigned)a, f->name, found ? (unsigned)loc.line : 0u, (unsigned)of->line);
            }
        }
    }
    printf("test_pdb: %u functions, %u rows compared (%u tied), %u addresses compared, %u/%u mismatches\n", (unsigned)nproc,
           (unsigned)rows, (unsigned)ties, (unsigned)bytes, (unsigned)bad_row, (unsigned)bad_byte);
    CHECK(bad_row == 0);
    CHECK(bad_byte == 0);
    CHECK(rows > 20 && bytes > 100);
    oracle_close(&o);
}

static const char *base_name(const char *s)
{
    const char *b = s;
    if (!s) return "";
    for (; *s; s++) if (*s == '/' || *s == '\\') b = s + 1;
    return b;
}

/* The whole chain (names, lines, files) at every byte of every procedure equals DbgHelp's. The
 * real function's line is the line table's (clang-cl gives the outermost call's line
 * there); at a tied row DbgHelp answers the first row, we the last. */
static void test_inline_oracle(const Pdb *p)
{
    Oracle o;
    if (!oracle_open(&o, SYM_FIXTURE_EXE)) { fprintf(stderr, "test_pdb: oracle_open failed\n"); failures++; return; }
    /* DbgHelp loads the module (SYMOPT_DEFERRED_LOADS) on a name search; before one, oracle_at fails. */
    uint32_t rva[ORACLE_MAX_FOUND], size[ORACLE_MAX_FOUND];
    CHECK(oracle_find(&o, "fx_chain_root", rva, size) == 1);
    uint32_t bytes = 0, inl_bytes = 0, bad = 0, deepest = 0;
    for (uint32_t i = 0; i < p->nfuncs; i++) {
        const PdbFunc *f = &p->funcs[i];
        if (f->flags & PDB_FUNC_PUBLIC) continue;
        for (uint32_t a = f->rva; a < f->rva + f->size; a++) {
            OracleChain c;
            PdbFrame fr[PDB_MAX_DEPTH + 1];
            bool tr = true;
            int n = pdb_lookup(p, a, fr, PDB_MAX_DEPTH + 1, &tr);
            if (!oracle_at(&o, a, &c)) { bad++; continue; }
            bytes++;
            if (n > 1) inl_bytes++;
            if ((uint32_t)n > deepest) deepest = (uint32_t)n;
            int same = n == c.n && !tr && n >= 1 && fr[n - 1].func_rva == pdb_func_find(p, a)->rva;
            for (int k = 0; same && k < n; k++) {
                uint32_t want = fr[k].line;
                if (k == n - 1) tie_first(p, a, &want);
                if (!fr[k].name || strcmp(fr[k].name, c.f[k].name) != 0 || c.f[k].line != want ||
                    fr[k].inlined != (k < n - 1) || (c.f[k].line && !same_path(fr[k].file, c.f[k].file)))
                    same = 0;
            }
            if (!same) {
                bad++;
                if (bad < 10) {
                    fprintf(stderr, "chain at 0x%x:\n   ours:  ", (unsigned)a);
                    for (int k = 0; k < n; k++) fprintf(stderr, " %s %s:%u", fr[k].name ? fr[k].name : "-", base_name(fr[k].file), (unsigned)fr[k].line);
                    fprintf(stderr, "\n   oracle:");
                    for (int k = 0; k < c.n; k++) fprintf(stderr, " %s %s:%u", c.f[k].name, base_name(c.f[k].file), (unsigned)c.f[k].line);
                    fprintf(stderr, "\n");
                }
            }
        }
    }
    printf("test_pdb: inline chains at %u addresses (%u inside inlined code, deepest %u frames), %u mismatches\n",
           (unsigned)bytes, (unsigned)inl_bytes, (unsigned)deepest, (unsigned)bad);
    CHECK(bad == 0);
    CHECK(inl_bytes > 0 && deepest >= 4);

    /* The fixture's chain as the source says it: in3 (a:32) in2 (a:39) in1 (a:45) root (a:51), with the
     * declaration lines 30, 36, 42 of the inlinees; checked at the oracle's first chain address. */
    uint32_t at = 0;
    for (uint32_t a = rva[0]; a < rva[0] + size[0] && !at; a++) {
        OracleChain c;
        if (oracle_at(&o, a, &c) && c.n == 4) at = a;
    }
    CHECK(at != 0);
    if (at) {
        PdbFrame fr[8];
        bool tr = true;
        int n = pdb_lookup(p, at, fr, 8, &tr);
        static const char *const nm[4] = { "fx_in3", "fx_in2", "fx_in1", "fx_chain_root" };
        static const uint32_t line[4] = { 32, 39, 45, 51 }, decl[3] = { 30, 36, 42 };
        CHECK(n == 4 && !tr);
        for (int k = 0; k < n && k < 4; k++) {
            CHECK(fr[k].name && strcmp(fr[k].name, nm[k]) == 0);
            CHECK(fr[k].line == line[k]);
            CHECK(strcmp(base_name(fr[k].file), "sym_fixture_a.c") == 0);
            if (k < 3) {
                CHECK(fr[k].inlined && fr[k].func_rva == 0 && fr[k].inlinee != 0);
                CHECK(fr[k].decl_line == decl[k]);
                CHECK(strcmp(base_name(fr[k].decl_file), "sym_fixture_a.c") == 0);
            } else {
                CHECK(!fr[k].inlined && fr[k].func_rva == rva[0] && fr[k].decl_file == NULL);
            }
        }
        /* distinct inlinees, distinct identities (module, name, decl_file, decl_line) */
        CHECK(n == 4 && fr[0].inlinee != fr[1].inlinee && fr[1].inlinee != fr[2].inlinee);
        /* a short output array keeps the innermost frames and the real function */
        n = pdb_lookup(p, at, fr, 2, &tr);
        CHECK(n == 2 && tr && strcmp(fr[0].name, "fx_in3") == 0 && strcmp(fr[1].name, "fx_chain_root") == 0);
        CHECK(fr[1].line == 51);
        n = pdb_lookup(p, at, fr, 1, &tr);
        CHECK(n == 1 && tr && strcmp(fr[0].name, "fx_chain_root") == 0);
        CHECK(pdb_lookup(p, at, fr, 0, &tr) == 0);
        CHECK(pdb_lookup(p, at, fr, 4, NULL) == 4);
    }

    /* the two static fx_twin stay apart: different starts, files and lines, no inlined frames */
    int nt = oracle_find(&o, "fx_twin", rva, size);
    CHECK(nt == 2);
    if (nt == 2) {
        PdbFrame a[4], b[4];
        int na = pdb_lookup(p, rva[0], a, 4, NULL), nb = pdb_lookup(p, rva[1], b, 4, NULL);
        CHECK(na == 1 && nb == 1);
        if (na == 1 && nb == 1) {
            CHECK(strcmp(a[0].name, "fx_twin") == 0 && strcmp(b[0].name, "fx_twin") == 0);
            CHECK(a[0].func_rva == rva[0] && b[0].func_rva == rva[1] && a[0].func_rva != b[0].func_rva);
            CHECK(a[0].file && b[0].file && strcmp(a[0].file, b[0].file) != 0);
        }
    }
    {
        PdbFrame one[1];
        CHECK(pdb_lookup(p, 0, one, 1, NULL) == (pdb_func_find(p, 0) ? 1 : 0));
    }
    oracle_close(&o);
}

static void test_fixture_pdb(void)
{
    Pdb p;
    PdbError e = pdb_open(&p, SYM_FIXTURE_PDB);
    if (e != PDB_OK) { fprintf(stderr, "pdb_open: %s\n", pdb_error_string(e)); failures++; return; }

    /* identity against the exe's CodeView record */
    Arena a;
    CHECK(arena_init(&a, (size_t)64 << 20));
    Pe pe;
    CHECK(pe_open(&pe, SYM_FIXTURE_EXE, &a) == PE_OK);
    CHECK(pe.has_codeview);
    CHECK(pdb_matches(&p, pe.guid, pe.age));
    uint8_t other[16];
    memcpy(other, pe.guid, 16);
    other[3] ^= 1;
    CHECK(!pdb_matches(&p, other, pe.age));
    CHECK(!pdb_matches(&p, pe.guid, pe.age + 1));
    CHECK(p.machine == pe.machine);
    pe_close(&pe);
    arena_release(&a);

    CHECK(p.nsects >= 5 && p.nmods >= 2 && p.nfuncs >= 7 && p.nlines > 20 && p.nfiles >= 2);
    CHECK(p.bad_modules == 0 && p.bad_records == 0 && p.bad_lines == 0 && p.bad_inline == 0 && !p.truncated);
    CHECK(p.nsites >= 3 && p.nranges >= p.nsites);

    /* the two static fx_twin stay apart, in different files and at different addresses */
    int twins = 0;
    uint32_t twin_rva[2] = { 0, 0 };
    const char *twin_file[2] = { NULL, NULL };
    for (uint32_t i = 0; i < p.nfuncs; i++) {
        const PdbFunc *f = &p.funcs[i];
        if (strcmp(f->name, "fx_twin") != 0) continue;
        CHECK(f->flags & PDB_FUNC_STATIC);
        PdbLoc loc;
        CHECK(pdb_line_find(&p, f->rva, &loc));
        if (twins < 2) { twin_rva[twins] = f->rva; twin_file[twins] = loc.file; }
        twins++;
    }
    CHECK(twins == 2);
    CHECK(twin_rva[0] != twin_rva[1]);
    CHECK(twin_file[0] && twin_file[1] && strcmp(twin_file[0], twin_file[1]) != 0);

    /* the function in its own section */
    const PdbFunc *sec = NULL;
    for (uint32_t i = 0; i < p.nfuncs; i++) if (strcmp(p.funcs[i].name, "fx_section_func") == 0) sec = &p.funcs[i];
    CHECK(sec != NULL);
    if (sec) {
        const PdbSection *s = NULL;
        for (uint32_t i = 0; i < p.nsects; i++) if (sec->rva >= p.sects[i].rva && sec->rva - p.sects[i].rva < p.sects[i].vsize) s = &p.sects[i];
        CHECK(s && strcmp(s->name, ".fxsec") == 0);
        CHECK(pdb_func_find(&p, sec->rva) == sec);
        CHECK(pdb_func_find(&p, sec->rva + sec->size - 1) == sec);
    }
    CHECK(pdb_func_find(&p, 0) == NULL || p.funcs[0].rva == 0);

    test_oracle(&p);
    test_inline_oracle(&p);
    pdb_close(&p);
}

/* The file offset of byte `off` of MSF stream `idx` of a PDB image (4096-byte blocks as the fixture has),
 * or 0 when it cannot be found. */
static size_t stream_byte_at(const uint8_t *f, size_t n, uint32_t idx, uint32_t off)
{
    uint32_t bs = (uint32_t)f[32] | (uint32_t)f[33] << 8 | (uint32_t)f[34] << 16 | (uint32_t)f[35] << 24;
    uint32_t dirbytes = (uint32_t)f[44] | (uint32_t)f[45] << 8 | (uint32_t)f[46] << 16 | (uint32_t)f[47] << 24;
    uint32_t mapaddr = (uint32_t)f[52] | (uint32_t)f[53] << 8;
    if (bs != 4096 || dirbytes > bs || (size_t)(mapaddr + 1) * bs > n) return 0;
    uint32_t dirblk = (uint32_t)f[(size_t)mapaddr * bs] | (uint32_t)f[(size_t)mapaddr * bs + 1] << 8;
    const uint8_t *d = f + (size_t)dirblk * bs;     /* the fixture's directory is one block */
#define U32(p) ((uint32_t)(p)[0] | (uint32_t)(p)[1] << 8 | (uint32_t)(p)[2] << 16 | (uint32_t)(p)[3] << 24)
    uint32_t ns = U32(d), pos = 4 + 4 * ns;
    if (idx >= ns) return 0;
    for (uint32_t i = 0; i < idx; i++) pos += 4 * ((U32(d + 4 + 4 * i) + bs - 1) / bs);
    if (off >= U32(d + 4 + 4 * idx)) return 0;
    uint32_t blk = U32(d + pos + 4 * (off / bs));
#undef U32
    return (size_t)blk * bs + off % bs;
}

/* A PDB whose optional debug header names a non-empty OmapToSrc or OmapFromSrc stream is refused. */
static void test_omap(const uint8_t *src, size_t n)
{
    uint8_t *w = malloc(n);
    CHECK(w != NULL);
    if (!w) return;
    memcpy(w, src, n);
    /* DBI (stream 3): the optional debug header follows the other substreams; index 3 is OmapToSrc. */
    size_t h = stream_byte_at(w, n, 3, 0);
    CHECK(h != 0);
    if (h) {
        uint32_t sz[7] = { 0 }, off = 64;
        static const uint32_t at[7] = { 24, 28, 32, 36, 40, 52, 48 };
        for (int i = 0; i < 7; i++) {
            size_t q = stream_byte_at(w, n, 3, at[i]);
            sz[i] = q ? (uint32_t)w[q] | (uint32_t)w[q + 1] << 8 | (uint32_t)w[q + 2] << 16 | (uint32_t)w[q + 3] << 24 : 0;
            if (i < 6) off += sz[i];
        }
        for (uint32_t slot = 3; slot <= 4; slot++) {
            size_t q = stream_byte_at(w, n, 3, off + 2 * slot);
            CHECK(sz[6] >= 2 * (slot + 1) && q != 0);
            if (!q) continue;
            uint8_t save0 = w[q], save1 = w[q + 1];
            w[q] = 1;                          /* stream 1, the info stream: real and non-empty */
            w[q + 1] = 0;
            Pdb p;
            CHECK(pdb_open_mem(&p, w, n) == PDB_ERR_OMAP);
            pdb_close(&p);
            w[q] = save0;
            w[q + 1] = save1;
            CHECK(pdb_open_mem(&p, w, n) == PDB_OK);
            pdb_close(&p);
        }
    }
    free(w);
}

/* Truncated and corrupted copies of the fixture PDB. */
static void try_open(const uint8_t *src, size_t n, uint32_t *ok, uint32_t *refused)
{
    uint8_t *copy = malloc(n ? n : 1);
    Pdb p;
    CHECK(copy != NULL);
    if (!copy) return;
    memcpy(copy, src, n);
    PdbError e = pdb_open_mem(&p, copy, n);
    free(copy);                          /* nothing may point into the bytes after open */
    if (e == PDB_OK) {
        (*ok)++;
        volatile unsigned sink = touch(&p);
        (void)sink;
    } else {
        (*refused)++;
    }
    pdb_close(&p);
}

static uint32_t stream_size(const uint8_t *f, size_t n, uint32_t idx)
{
    uint32_t bs = 4096, mapaddr = (uint32_t)f[52] | (uint32_t)f[53] << 8;
    if (f[32] != 0 || f[33] != 0x10 || (size_t)(mapaddr + 1) * bs > n) return 0;     /* 4096-byte blocks */
    uint32_t dirblk = (uint32_t)f[(size_t)mapaddr * bs] | (uint32_t)f[(size_t)mapaddr * bs + 1] << 8;
    const uint8_t *d = f + (size_t)dirblk * bs;
    uint32_t ns = (uint32_t)d[0] | (uint32_t)d[1] << 8 | (uint32_t)d[2] << 16 | (uint32_t)d[3] << 24;
    if (idx >= ns) return 0;
    const uint8_t *s = d + 4 + 4 * idx;
    return (uint32_t)s[0] | (uint32_t)s[1] << 8 | (uint32_t)s[2] << 16 | (uint32_t)s[3] << 24;
}

/* Logical bytes [off, off + len) of stream idx, as file offsets appended to t (cap entries). */
static size_t add_targets(const uint8_t *f, size_t n, uint32_t idx, uint32_t off, uint32_t len, size_t *t, size_t nt, size_t cap)
{
    for (uint32_t k = 0; k < len && nt < cap; k++) {
        size_t q = stream_byte_at(f, n, idx, off + k);
        if (q) t[nt++] = q;
    }
    return nt;
}

/* Byte flips, extreme values and values cut short in the inline site records, the inlinee lines
 * (and the checksums they point into) and the IPI stream. None of it is fatal: the copies still open,
 * and every lookup stays inside the tables. */
static void test_damaged_inline(const uint8_t *src, size_t n)
{
    Pdb p;
    if (pdb_open_mem(&p, src, n) != PDB_OK) { CHECK(0); return; }
    const PdbFunc *root = NULL;
    for (uint32_t i = 0; i < p.nfuncs; i++) if (strcmp(p.funcs[i].name, "fx_chain_root") == 0) root = &p.funcs[i];
    CHECK(root != NULL);
    if (!root) { pdb_close(&p); return; }
    PdbModule md = p.mods[root->module];
    pdb_close(&p);

    /* The module stream, gathered: walk its records and C13 subsections. */
    uint32_t msz = stream_size(src, n, md.stream);
    uint8_t *ms = malloc(msz ? msz : 1);
    size_t cap = (size_t)msz + stream_size(src, n, 4) + 16;
    size_t *t = malloc(cap * sizeof *t);
    size_t *site_at = malloc(256 * sizeof *site_at), *site_len = malloc(256 * sizeof *site_len);
    CHECK(ms && t && site_at && site_len);
    if (!ms || !t || !site_at || !site_len) { free(ms); free(t); free(site_at); free(site_len); return; }
    for (uint32_t k = 0; k < msz; k++) {
        size_t q = stream_byte_at(src, n, md.stream, k);
        ms[k] = q ? src[q] : 0;
    }
#define RD16(p) ((uint32_t)(p)[0] | (uint32_t)(p)[1] << 8)
#define RD32(p) (RD16(p) | RD16((p) + 2) << 16)
    size_t nt = 0, nsites = 0;
    for (uint32_t o = 4; o + 4 <= md.sym_bytes && o + 4 <= msz;) {
        uint32_t rl = RD16(ms + o), kind = RD16(ms + o + 2);
        if (rl < 2) break;
        if ((kind == 0x114D || kind == 0x115D || kind == 0x114E) && nsites < 256) {
            site_at[nsites] = nt;
            nt = add_targets(src, n, md.stream, o, 2 + rl, t, nt, cap);
            site_len[nsites] = nt - site_at[nsites];
            if (site_len[nsites]) nsites++;
        }
        o += 2 + rl;
    }
    size_t sites_end = nt;
    for (uint32_t o = md.sym_bytes + md.c11_bytes; o + 8 <= md.sym_bytes + md.c11_bytes + md.c13_bytes && o + 8 <= msz;) {
        uint32_t kind = RD32(ms + o) & 0x7FFFFFFFu, len = RD32(ms + o + 4);
        if (kind == 0xF6 || kind == 0xF4) nt = add_targets(src, n, md.stream, o, 8 + len, t, nt, cap);
        o += 8 + ((len + 3) & ~3u);
    }
    size_t c13_end = nt;
    nt = add_targets(src, n, 4, 0, stream_size(src, n, 4), t, nt, cap);
#undef RD16
#undef RD32
    CHECK(nsites >= 6 && sites_end > 0 && c13_end > sites_end && nt > c13_end);

    uint8_t *w = malloc(n);
    CHECK(w != NULL);
    uint32_t ok = 0, refused = 0, noticed = 0;
    for (int it = 0; w && nt && it < 4000; it++) {
        memcpy(w, src, n);
        int flips = 1 + (int)(rng() % 4);
        for (int k = 0; k < flips; k++) {
            size_t lo = 0, hi = nt;
            switch (rng() % 4) {
            case 0:  hi = sites_end; break;
            case 1:  lo = sites_end; hi = c13_end; break;
            case 2:  lo = c13_end; break;
            default: break;
            }
            if (hi <= lo) continue;
            size_t i = lo + rng() % (hi - lo);
            uint32_t mode = rng() % 4;
            if (mode == 0 && i + 4 <= nt) {                  /* an extreme u32 */
                static const uint32_t ext[7] = { 0, 1, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu, 0xFFFFu, 0x1000u };
                uint32_t v = ext[rng() % 7];
                for (int b = 0; b < 4; b++) w[t[i + b]] = (uint8_t)(v >> (8 * b));
            } else if (mode == 1 && nsites) {                /* annotations cut short at a site's end */
                size_t s = rng() % nsites;
                static const uint8_t cut[4] = { 0xC0, 0x80, 0xFF, 0x0E };
                w[t[site_at[s] + site_len[s] - 1]] = cut[rng() % 4];
                if (site_len[s] > 1 && (rng() & 1)) w[t[site_at[s] + site_len[s] - 2]] = cut[rng() % 4];
            } else {
                w[t[i]] = (uint8_t)rng();
            }
        }
        Pdb q;
        PdbError e = pdb_open_mem(&q, w, n);
        if (e == PDB_OK) {
            ok++;
            if (q.bad_inline || q.bad_modules || q.truncated) noticed++;
            volatile unsigned sink = touch(&q);
            (void)sink;
        } else {
            refused++;
        }
        pdb_close(&q);
    }
    printf("test_pdb: %u copies with damaged inline data parsed (%u noticed the damage), %u refused\n", (unsigned)ok,
           (unsigned)noticed, (unsigned)refused);
    CHECK(ok > 3000 && noticed > 100);
    free(w);
    free(ms);
    free(t);
    free(site_at);
    free(site_len);
}

/* An inlinee with no DEBUG_S_INLINEELINES entry in its module (fx_in3's entry renamed to an id no
 * site uses) keeps its name and ranges, but every range line and the declaration line are 0 (unknown),
 * not deltas counted from 0; it counts in bad_inline. */
static void test_inline_no_lines(const uint8_t *src, size_t n)
{
    Pdb p;
    if (pdb_open_mem(&p, src, n) != PDB_OK) { CHECK(0); return; }
    uint32_t in3 = 0, nranges = p.nranges, mod = 0;
    for (uint32_t i = 0; i < p.nsites; i++)
        if (p.sites[i].name && strcmp(p.sites[i].name, "fx_in3") == 0) in3 = p.sites[i].inlinee;
    const PdbFunc *root = NULL;
    for (uint32_t i = 0; i < p.nfuncs; i++) if (strcmp(p.funcs[i].name, "fx_chain_root") == 0) root = &p.funcs[i];
    CHECK(in3 != 0 && root != NULL);
    if (!in3 || !root) { pdb_close(&p); return; }
    mod = root->module;
    PdbModule md = p.mods[mod];
    pdb_close(&p);

    uint8_t *w = malloc(n);
    CHECK(w != NULL);
    if (!w) return;
    memcpy(w, src, n);
#define RD32(q) ((uint32_t)w[q] | (uint32_t)w[(q) + 1] << 8 | (uint32_t)w[(q) + 2] << 16 | (uint32_t)w[(q) + 3] << 24)
    /* a u32 at logical offset o of the module stream (bytes may straddle blocks) */
    size_t at[4];
    uint32_t patched = 0;
    for (uint32_t o = md.sym_bytes + md.c11_bytes; o + 8 <= md.sym_bytes + md.c11_bytes + md.c13_bytes;) {
        size_t q0 = stream_byte_at(w, n, md.stream, o), q1 = stream_byte_at(w, n, md.stream, o + 4);
        if (!q0 || !q1) break;
        uint32_t kind = RD32(q0) & 0x7FFFFFFFu, len = RD32(q1);
        if (kind == 0xF6 && len >= 4) {
            size_t qs = stream_byte_at(w, n, md.stream, o + 8);
            uint32_t sig = qs ? RD32(qs) : 2;
            for (uint32_t e = 4; sig <= 1 && e + 12 <= len;) {
                uint32_t v = 0, extra = 0;
                for (int b = 0; b < 4; b++) {
                    at[b] = stream_byte_at(w, n, md.stream, o + 8 + e + (uint32_t)b);
                    v |= at[b] ? (uint32_t)w[at[b]] << (8 * b) : 0;
                }
                if (v == in3) {
                    for (int b = 0; b < 4; b++) if (at[b]) w[at[b]] = (uint8_t)(0x7FFFFFF0u >> (8 * b));
                    patched++;
                }
                if (sig == 1) {
                    size_t qx = stream_byte_at(w, n, md.stream, o + 8 + e + 12);
                    extra = qx ? RD32(qx) : 0;
                    if (extra > len) break;
                    e += 16 + 4 * extra;
                } else {
                    e += 12;
                }
            }
        }
        o += 8 + ((len + 3) & ~3u);
    }
#undef RD32
    CHECK(patched == 1);

    Pdb q;
    CHECK(pdb_open_mem(&q, w, n) == PDB_OK);
    free(w);
    CHECK(q.bad_inline >= 1 && q.nranges == nranges);
    uint32_t sites = 0, ranges = 0;
    for (uint32_t i = 0; i < q.nsites; i++) {
        const PdbSite *s = &q.sites[i];
        if (!s->name || strcmp(s->name, "fx_in3") != 0) continue;
        sites++;
        CHECK(s->decl_line == 0);
        for (uint32_t r = s->first_range; r < s->first_range + s->nranges && r < q.nranges; r++) {
            CHECK(q.ranges[r].site == i && q.ranges[r].line == 0);
            ranges++;
            PdbFrame fr[8];
            int nf = pdb_lookup(&q, q.ranges[r].lo, fr, 8, NULL);
            CHECK(nf == 4);
            if (nf == 4) {
                CHECK(fr[0].name && strcmp(fr[0].name, "fx_in3") == 0 && fr[0].line == 0 && fr[0].decl_line == 0);
                CHECK(fr[1].line != 0 && fr[2].line != 0);     /* the outer sites keep their lines */
            }
        }
    }
    CHECK(sites >= 1 && ranges >= 1);
    pdb_close(&q);
}

static void test_damaged(void)
{
    char *data = NULL;
    size_t n = 0;
    if (os_file_read_all(SYM_FIXTURE_PDB, 0, (size_t)1 << 28, &data, &n) != OS_OK) { CHECK(0); return; }
    const uint8_t *src = (const uint8_t *)data;
    uint32_t ok = 0, refused = 0;

    Pdb p;
    CHECK(pdb_open_mem(&p, src, n) == PDB_OK);
    pdb_close(&p);
    test_omap(src, n);

    for (size_t cut = 0; cut < n; cut += (cut < 256 ? 1 : 4096)) try_open(src, cut, &ok, &refused);
    for (size_t cut = 4095; cut < n; cut += 4096) try_open(src, cut, &ok, &refused);
    CHECK(ok == 0);                      /* NumBlocks * BlockSize no longer matches the size */

    uint8_t *w = malloc(n);
    CHECK(w != NULL);
    uint32_t okmut = 0, refmut = 0;
    for (int it = 0; w && it < 3000; it++) {
        memcpy(w, src, n);
        int flips = 1 + (int)(rng() % 6);
        for (int k = 0; k < flips; k++) {
            size_t pos;
            switch (rng() % 4) {
            case 0:  pos = (size_t)(rng() % (n / 4096)) * 4096 + rng() % 256; break;   /* a block head */
            case 1:  pos = n - 1 - rng() % 8192; break;                                /* the directory */
            case 2:  pos = rng() % 64; break;                                          /* the superblock */
            default: pos = rng() % n; break;
            }
            if (pos + 4 > n) pos = n - 4;
            if (rng() & 1) {
                static const uint32_t ext[6] = { 0, 1, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu, 0xFFFFu };
                uint32_t v = ext[rng() % 6];
                pos &= ~(size_t)3;
                memcpy(w + pos, &v, 4);
            } else {
                w[pos] = (uint8_t)rng();
            }
        }
        try_open(w, n, &okmut, &refmut);
    }
    printf("test_pdb: %u damaged copies refused, %u parsed (all reads checked)\n", (unsigned)(refused + refmut), (unsigned)okmut);
    CHECK(refmut > 100);
    free(w);
    test_damaged_inline(src, n);
    test_inline_no_lines(src, n);
    free(data);
}

#endif /* HAVE_FIXTURE */

int test_pdb(void)
{
    failures = 0;
    test_garbage();
#ifdef HAVE_FIXTURE
    test_fixture_pdb();
    test_damaged();
#endif
    printf("test_pdb: %d failures\n", failures);
    return failures;
}
