/* DWARF line tables. Compares the table parsed from the dSYM of
 * spike_target with `dwarfdump --debug-line`, parses a hand-built DWARF 4
 * unit, and feeds damaged copies of the real section to the parser (it must
 * neither crash nor read out of bounds; run under ASan to see the latter).
 * The Mach-O reading here is a minimal test-only section extractor. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/arena.h"
#include "symbols/dwarf_line.h"

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static int failures;

#ifdef SPIKE_TARGET_PATH /* macOS only: needs dwarfdump (popen) */
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

/* Copy of a 64-bit Mach-O's section; NULL when absent. */
static uint8_t *macho_section(const uint8_t *f, size_t fsize, const char *name, size_t *size)
{
    if (fsize < 32 || le32(f) != 0xfeedfacfu) return NULL;
    uint32_t ncmds = le32(f + 16);
    size_t off = 32;
    for (uint32_t i = 0; i < ncmds; i++) {
        if (off + 8 > fsize) return NULL;
        uint32_t cmd = le32(f + off), sz = le32(f + off + 4);
        if (sz < 8 || off + sz > fsize) return NULL;
        if (cmd == 0x19 && sz >= 72) {
            uint32_t ns = le32(f + off + 64);
            for (uint32_t s = 0; s < ns; s++) {
                size_t so = off + 72 + (size_t)s * 80;
                if (so + 80 > off + sz) break;
                if (strncmp((const char *)f + so, name, 16) != 0) continue;
                uint64_t ssize = le64(f + so + 40), soff = le32(f + so + 48);
                if (soff + ssize > fsize) return NULL;
                uint8_t *copy = malloc(ssize ? ssize : 1);
                memcpy(copy, f + soff, ssize);
                *size = ssize;
                return copy;
            }
        }
        off += sz;
    }
    return NULL;
}

static uint8_t *read_file(const char *path, size_t *size)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END);
    long n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    uint8_t *b = malloc(n > 0 ? (size_t)n : 1);
    if (fread(b, 1, (size_t)n, fp) != (size_t)n) { free(b); fclose(fp); return NULL; }
    fclose(fp);
    *size = (size_t)n;
    return b;
}

/* ---------------------------------------------------- dwarfdump compare */

typedef struct { uint64_t addr; uint32_t line, col, file, flags; size_t seq, idx; } Ref;

/* dwarfdump lists rows in program order; we sort whole sequences by start
 * address, so rows get their sequence's rank and sort the same way. */
static int ref_cmp(const void *a, const void *b)
{
    const Ref *x = a, *y = b;
    if (x->seq != y->seq) return x->seq < y->seq ? -1 : 1;
    return x->idx < y->idx ? -1 : x->idx > y->idx;
}

static void compare_with_dwarfdump(const char *dwarf_file, const DwarfLineTable *t)
{
    char cmd[2048];
    snprintf(cmd, sizeof cmd, "dwarfdump --debug-line '%s' 2>/dev/null", dwarf_file);
    FILE *p = popen(cmd, "r");
    CHECK(p != NULL);
    if (!p) return;
    size_t cap = 1024, n = 0;
    Ref *refs = malloc(cap * sizeof *refs);
    uint64_t starts[4096];
    size_t nseq = 0;
    bool in_seq = false;
    char buf[512];
    while (fgets(buf, sizeof buf, p)) {
        if (strncmp(buf, "0x", 2) != 0) continue;
        unsigned long long addr;
        unsigned line, col, file, isa, disc, opi;
        int used = 0;
        if (sscanf(buf, "%llx %u %u %u %u %u %u%n", &addr, &line, &col, &file, &isa, &disc, &opi, &used) != 7)
            continue;
        if (n == cap) { cap *= 2; refs = realloc(refs, cap * sizeof *refs); }
        uint32_t fl = 0;
        if (strstr(buf + used, "is_stmt")) fl |= DWARF_LINE_IS_STMT;
        if (strstr(buf + used, "end_sequence")) fl |= DWARF_LINE_END_SEQUENCE;
        if (strstr(buf + used, "prologue_end")) fl |= DWARF_LINE_PROLOGUE_END;
        if (strstr(buf + used, "epilogue_begin")) fl |= DWARF_LINE_EPILOGUE_BEGIN;
        if (strstr(buf + used, "basic_block")) fl |= DWARF_LINE_BASIC_BLOCK;
        if (!in_seq) { in_seq = true; if (nseq < 4096) starts[nseq] = addr; nseq++; }
        refs[n] = (Ref){ addr, line, col, file, fl, nseq - 1, n };
        n++;
        if (fl & DWARF_LINE_END_SEQUENCE) in_seq = false;
    }
    int rc = pclose(p);
    CHECK(rc == 0);
    CHECK(n > 0 && nseq <= 4096);
    if (n == 0 || nseq > 4096) { free(refs); return; }
    /* Order sequences by (start address, appearance), as the parser does. */
    for (size_t i = 0; i < n; i++) {
        /* seq key: rank of its start among all starts */
        size_t rank = 0;
        for (size_t s = 0; s < nseq; s++)
            if (starts[s] < starts[refs[i].seq] || (starts[s] == starts[refs[i].seq] && s < refs[i].seq)) rank++;
        refs[i].seq = rank;
    }
    qsort(refs, n, sizeof *refs, ref_cmp);
    CHECK(t->row_count == n);
    size_t m = n < t->row_count ? n : t->row_count, bad = 0;
    for (size_t i = 0; i < m; i++) {
        const DwarfLineRow *r = &t->rows[i];
        const Ref *e = &refs[i];
        if (r->addr != e->addr || r->line != e->line || r->column != e->col || r->file != e->file ||
            r->flags != e->flags) {
            if (bad++ < 5)
                fprintf(stderr, "row %zu: got %llx %u %u %u %x, want %llx %u %u %u %x\n", i,
                        (unsigned long long)r->addr, r->line, r->column, r->file, r->flags,
                        (unsigned long long)e->addr, e->line, e->col, e->file, e->flags);
        }
    }
    CHECK(bad == 0);
    printf("dwarf_line: %zu rows compared with dwarfdump\n", n);
    free(refs);
}
#endif

/* ------------------------------------------------------------- tests */

static void test_dsym(void)
{
#ifdef SPIKE_TARGET_PATH
    char dwarf_file[1024];
    snprintf(dwarf_file, sizeof dwarf_file, "%s.dSYM/Contents/Resources/DWARF/spike_target", SPIKE_TARGET_PATH);
    size_t fsize;
    uint8_t *f = read_file(dwarf_file, &fsize);
    if (!f) {
        char cmd[2048];
        snprintf(cmd, sizeof cmd, "dsymutil '%s' -o '%s.dSYM' >/dev/null 2>&1", SPIKE_TARGET_PATH, SPIKE_TARGET_PATH);
        if (system(cmd) == 0) f = read_file(dwarf_file, &fsize);
    }
    if (!f) {
        fprintf(stderr, "dwarf_line: *** SKIPPED the dSYM/dwarfdump comparison: no %s and dsymutil failed ***\n",
                dwarf_file);
        return;
    }
    size_t ls = 0, lss = 0, ss = 0;
    uint8_t *line = macho_section(f, fsize, "__debug_line", &ls);
    uint8_t *line_str = macho_section(f, fsize, "__debug_line_str", &lss);
    uint8_t *str = macho_section(f, fsize, "__debug_str", &ss);
    free(f);
    CHECK(line != NULL);
    if (!line) { free(line_str); free(str); return; }

    Arena out, scratch;
    CHECK(arena_init(&out, (size_t)64 << 20));
    CHECK(arena_init(&scratch, (size_t)64 << 20));
    DwarfLineTable t;
    CHECK(dwarf_line_parse(&t, &out, &scratch, line, ls, line_str, lss, str, ss));
    CHECK(t.bad_units == 0 && t.units >= 1);
    CHECK(t.row_count > 0);
    for (size_t i = 1; i < t.row_count; i++) CHECK(t.rows[i - 1].addr <= t.rows[i].addr);
    compare_with_dwarfdump(dwarf_file, &t);

    /* Lookup: the first row's address finds it; past the last end_sequence finds none. */
    if (t.row_count > 2) {
        const DwarfLineRow *r = dwarf_line_lookup(&t, t.rows[0].addr);
        CHECK(r != NULL && r->line == t.rows[0].line);
        CHECK(dwarf_line_lookup(&t, t.rows[t.row_count - 1].addr + 1) == NULL);
        CHECK(dwarf_line_lookup(&t, 0) == NULL);
        const char *name = dwarf_line_file(&t, t.rows[0].file);
        CHECK(name != NULL && strstr(name, "target.c") != NULL);
    }

    /* Damaged copies: nothing may crash or overrun. */
    uint8_t *dmg = malloc(ls);
    unsigned seed = 12345;
    for (int iter = 0; iter < 400; iter++) {
        size_t len = ls;
        memcpy(dmg, line, ls);
        seed = seed * 1103515245u + 12345u;
        if (iter % 4 == 0) len = (seed >> 8) % (ls + 1);
        else for (int k = 0; k < 8; k++) {
            seed = seed * 1103515245u + 12345u;
            dmg[(seed >> 8) % ls] = (uint8_t)(seed >> 4);
        }
        /* exact-size copy so ASan sees an overrun */
        uint8_t *exact = malloc(len ? len : 1);
        memcpy(exact, dmg, len);
        arena_reset(&out);
        arena_reset(&scratch);
        DwarfLineTable d;
        CHECK(dwarf_line_parse(&d, &out, &scratch, exact, len, line_str, lss, str, ss));
        dwarf_line_lookup(&d, 0x100000900ull);
        free(exact);
    }
    free(dmg);
    arena_release(&out);
    arena_release(&scratch);
    free(line); free(line_str); free(str);
#else
    fprintf(stderr, "dwarf_line: *** SKIPPED the dSYM/dwarfdump comparison: no spike_target on this platform ***\n");
#endif
}

/* A DWARF 4 unit: one dir "d", file 1 "a.c" in dir 1, file 2 "/abs/b.c"; program:
 * set_address 0x1000, special opcode, advance_pc 4 + copy, set_file 2,
 * advance_line 9, const_add_pc, copy, fixed_advance_pc 6, end_sequence. */
static void test_v4(void)
{
    static const uint8_t prog[] = {
        0x00, 0x09, 0x02, 0x00, 0x10, 0, 0, 0, 0, 0, 0,   /* set_address 0x1000 */
        0x14,                                              /* special: adj 7 -> addr +0, line +2 */
        0x02, 0x04, 0x01,                                  /* advance_pc 4, copy */
        0x04, 0x02, 0x03, 0x09, 0x08, 0x01,                /* set_file 2, advance_line 9, const_add_pc, copy */
        0x09, 0x06, 0x00,                                  /* fixed_advance_pc 6 */
        0x00, 0x01, 0x01,                                  /* end_sequence */
    };
    uint8_t hdr_tail[] = {
        1, 1, 1, 0xfb, 14, 13,                             /* min_inst, max_ops, is_stmt, line_base -5, range 14, base 13 */
        0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1,                /* standard_opcode_lengths */
        'd', 0, 0,                                         /* include_directories */
        'a', '.', 'c', 0, 1, 0, 0,                         /* file 1 */
        '/', 'a', 'b', 's', '/', 'b', '.', 'c', 0, 0, 0, 0,/* file 2 */
        0,
    };
    uint8_t buf[256];
    size_t hl = sizeof hdr_tail, pl = sizeof prog;
    size_t total = 4 + 2 + 4 + hl + pl;
    memset(buf, 0, sizeof buf);
    uint32_t len = (uint32_t)(total - 4), hlen = (uint32_t)hl;
    memcpy(buf, &len, 4);                 /* host is little-endian here */
    buf[4] = 4;
    memcpy(buf + 6, &hlen, 4);
    memcpy(buf + 10, hdr_tail, hl);
    memcpy(buf + 10 + hl, prog, pl);

    Arena out, scratch;
    CHECK(arena_init(&out, (size_t)1 << 20));
    CHECK(arena_init(&scratch, (size_t)1 << 20));
    DwarfLineTable t;
    CHECK(dwarf_line_parse(&t, &out, &scratch, buf, total, NULL, 0, NULL, 0));
    CHECK(t.bad_units == 0 && t.units == 1);
    CHECK(t.file_count == 3 && t.files[0] == NULL);
    CHECK(t.file_count == 3 && strcmp(t.files[1], "d/a.c") == 0 && strcmp(t.files[2], "/abs/b.c") == 0);
    CHECK(t.row_count == 4);
    if (t.row_count == 4) {
        CHECK(t.rows[0].addr == 0x1000 && t.rows[0].line == 3 && t.rows[0].file == 1);
        CHECK(t.rows[1].addr == 0x1004 && t.rows[1].line == 3);
        CHECK(t.rows[2].addr == 0x1004 + 17 && t.rows[2].line == 12 && t.rows[2].file == 2);
        CHECK(t.rows[3].addr == 0x1004 + 17 + 6 && (t.rows[3].flags & DWARF_LINE_END_SEQUENCE));
        CHECK(dwarf_line_lookup(&t, 0x1005)->line == 3);
        CHECK(dwarf_line_lookup(&t, 0x1015)->line == 12);
        CHECK(dwarf_line_lookup(&t, 0x101b) == NULL);
    }
    /* Truncated mid-program: the open sequence is dropped, nothing else. */
    arena_reset(&out);
    CHECK(dwarf_line_parse(&t, &out, &scratch, buf, total - 5, NULL, 0, NULL, 0));
    CHECK(t.bad_units == 1 && t.row_count == 0);
    arena_release(&out);
    arena_release(&scratch);
}

/* ---------------------------------------------- two units, odd sequence order */

static size_t p_addr(uint8_t *b, uint64_t a)
{
    b[0] = 0; b[1] = 9; b[2] = 2;
    for (int i = 0; i < 8; i++) b[3 + i] = (uint8_t)(a >> (8 * i));
    return 11;
}

/* One sequence: set_address, set_file, advance_line, copy, advance_pc, end_sequence. */
static size_t p_seq(uint8_t *b, uint64_t start, unsigned file, unsigned line, unsigned len)
{
    size_t n = p_addr(b, start);
    b[n++] = 4; b[n++] = (uint8_t)file;
    b[n++] = 3; b[n++] = (uint8_t)(line - 1);
    b[n++] = 1;
    b[n++] = 2; b[n++] = (uint8_t)len;
    b[n++] = 0; b[n++] = 1; b[n++] = 1;
    return n;
}

/* A DWARF 4 unit with no directories; names is a list of file names ending in "". */
static size_t p_unit(uint8_t *b, const char *const *names, const uint8_t *prog, size_t plen)
{
    uint8_t tail[256];
    static const uint8_t fixed[] = { 1, 1, 1, 0xfb, 14, 13, 0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1, 0 };
    size_t hl = sizeof fixed;
    memcpy(tail, fixed, hl);
    for (; names[0][0]; names++) {
        size_t l = strlen(names[0]) + 1;
        memcpy(tail + hl, names[0], l); hl += l;
        tail[hl++] = 0; tail[hl++] = 0; tail[hl++] = 0;
    }
    tail[hl++] = 0;
    uint32_t len = (uint32_t)(2 + 4 + hl + plen), hlen = (uint32_t)hl;
    memcpy(b, &len, 4);
    b[4] = 4; b[5] = 0;
    memcpy(b + 6, &hlen, 4);
    memcpy(b + 10, tail, hl);
    memcpy(b + 10 + hl, prog, plen);
    return 4 + len;
}

static void test_two_units(void)
{
    uint8_t buf[1024], pa[256], pb[256];
    size_t na = 0, nb = 0, total;
    /* Unit A (file 1 = a.c, slots 0..1): out of order, equal starts, overlap. */
    na += p_seq(pa + na, 0x300, 1, 10, 0x10);
    na += p_seq(pa + na, 0x100, 1, 20, 0x7f);   /* [0x100,0x17f) overlaps the next one... */
    na += p_seq(pa + na, 0x100, 1, 30, 0x10);   /* ...which is shorter and wins */
    /* Unit B (1 = b.c, 2 = c.c, slots 2..4). */
    nb += p_seq(pb + nb, 0x200, 2, 40, 0x20);
    nb += p_seq(pb + nb, 0x200, 1, 50, 0);      /* zero length, same start: first */
    nb += p_addr(pb + nb, 0x500);               /* addresses decrease: dropped */
    pb[nb++] = 1;
    nb += p_addr(pb + nb, 0x400);
    pb[nb++] = 1; pb[nb++] = 0; pb[nb++] = 1; pb[nb++] = 1;
    static const char *const fa[] = { "a.c", "" };
    static const char *const fb[] = { "b.c", "c.c", "" };
    total = p_unit(buf, fa, pa, na);
    total += p_unit(buf + total, fb, pb, nb);

    Arena out, scratch;
    CHECK(arena_init(&out, (size_t)1 << 20));
    CHECK(arena_init(&scratch, (size_t)1 << 20));
    DwarfLineTable t;
    CHECK(dwarf_line_parse(&t, &out, &scratch, buf, total, NULL, 0, NULL, 0));
    CHECK(t.bad_units == 0 && t.units == 2);
    CHECK(t.dropped_seqs == 2 && t.paths_dropped == 0);
    CHECK(t.file_count == 5 && t.files[0] == NULL && t.files[2] == NULL);
    CHECK(t.file_count == 5 && strcmp(t.files[1], "a.c") == 0 && strcmp(t.files[3], "b.c") == 0 &&
          strcmp(t.files[4], "c.c") == 0);
    CHECK(t.row_count == 8);
    if (t.row_count == 8) {
        static const struct { uint64_t addr; uint32_t file, line, end; } want[8] = {
            { 0x100, 1, 30, 0 }, { 0x110, 1, 30, 1 },
            { 0x200, 3, 50, 0 }, { 0x200, 3, 50, 1 },   /* zero-length first */
            { 0x200, 4, 40, 0 }, { 0x220, 4, 40, 1 },
            { 0x300, 1, 10, 0 }, { 0x310, 1, 10, 1 },
        };
        for (int i = 0; i < 8; i++) {
            const DwarfLineRow *r = &t.rows[i];
            CHECK(r->addr == want[i].addr && r->file == want[i].file && r->line == want[i].line &&
                  !!(r->flags & DWARF_LINE_END_SEQUENCE) == (bool)want[i].end);
        }
        const DwarfLineRow *r;
        CHECK(dwarf_line_lookup(&t, 0xff) == NULL);
        r = dwarf_line_lookup(&t, 0x100);
        CHECK(r && r->line == 30 && r->file == 1);
        CHECK(dwarf_line_lookup(&t, 0x150) == NULL);       /* the dropped long sequence's range */
        r = dwarf_line_lookup(&t, 0x200);
        CHECK(r && r->line == 40 && r->file == 4);
        r = dwarf_line_lookup(&t, 0x21f);
        CHECK(r && r->line == 40);
        CHECK(dwarf_line_lookup(&t, 0x220) == NULL);
        r = dwarf_line_lookup(&t, 0x305);
        CHECK(r && r->line == 10 && r->file == 1);
        CHECK(dwarf_line_lookup(&t, 0x310) == NULL);
        CHECK(dwarf_line_lookup(&t, 0x450) == NULL);
    }
    arena_release(&out);
    arena_release(&scratch);
}

/* A v5 unit declaring many directories with an empty entry format must be
 * rejected, not allocated. */
static void test_v5_empty_format(void)
{
    uint8_t b[64];
    size_t n = 0;
    memset(b, 0, sizeof b);
    b[4] = 5; b[6] = 8; /* version 5, address_size 8, seg_selector_size 0 */
    n = 12;
    size_t hstart = n;
    b[n++] = 1; b[n++] = 1; b[n++] = 1; b[n++] = 0xfb; b[n++] = 14; b[n++] = 1; /* opcode_base 1 */
    b[n++] = 0;                    /* directory format count 0 */
    b[n++] = 0xff; b[n++] = 0xff; b[n++] = 0x03; /* 65535 directories */
    b[n++] = 0; b[n++] = 0;        /* file format count 0, 0 files */
    uint32_t hl = (uint32_t)(n - hstart), len = (uint32_t)(n - 4);
    memcpy(b, &len, 4);
    memcpy(b + 8, &hl, 4);
    Arena out, scratch;
    CHECK(arena_init(&out, (size_t)1 << 20));
    CHECK(arena_init(&scratch, (size_t)1 << 20));
    DwarfLineTable t;
    CHECK(dwarf_line_parse(&t, &out, &scratch, b, n, NULL, 0, NULL, 0));
    CHECK(t.units == 0 && t.bad_units == 1);
    CHECK(out.used < 4096 && scratch.used < 4096);
    arena_release(&out);
    arena_release(&scratch);
}

int test_dwarf_line(void)
{
    failures = 0;
    test_v4();
    test_two_units();
    test_v5_empty_format();
    test_dsym();
    return failures;
}
