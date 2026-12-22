/* The DbgHelp oracle's answers about sym_fixture.exe are what the fixture's source says. Windows only.
 * The source marks the expected lines with "L:tag" comments; this test reads them back from the files
 * and compares them with what DbgHelp reports for the PDB. The printed lines are the oracle's answers,
 * for the later PE and PDB reader tests to compare with. */
#include <stdio.h>
#include <string.h>

#include "dbghelp_oracle.h"

static int failures;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* The 1-based line of the "L:tag" marker in one fixture source file, or 0. */
static uint32_t marker_line(const char *file, const char *tag)
{
    char path[600], line[512], want[80];
    snprintf(path, sizeof path, "%s/%s", SYM_FIXTURE_DIR, file);
    snprintf(want, sizeof want, "L:%s ", tag);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    uint32_t n = 0, found = 0;
    while (!found && fgets(line, sizeof line, f)) {
        n++;
        char *p = strstr(line, "/* L:");
        if (p && strncmp(p + 3, want, strlen(want)) == 0) found = n;
    }
    fclose(f);
    return found;
}

static int file_is(const char *path, const char *base)
{
    size_t lp = strlen(path), lb = strlen(base);
    return lp >= lb && _stricmp(path + lp - lb, base) == 0 && (lp == lb || path[lp - lb - 1] == '\\' || path[lp - lb - 1] == '/');
}

/* Scan every byte of the function for an address whose innermost frame is `line` of `file`; *at is
 * that address. */
static int scan_line(Oracle *o, uint32_t rva, uint32_t size, const char *file, uint32_t line, OracleChain *hit, uint32_t *at)
{
    for (uint32_t a = rva; a < rva + size; a++) {
        if (oracle_at(o, a, hit) && hit->f[0].line == line && file_is(hit->f[0].file, file)) {
            *at = a;
            return 1;
        }
    }
    return 0;
}

static uint32_t rd16(const unsigned char *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t rd32(const unsigned char *p) { return rd16(p) | rd16(p + 2) << 16; }

/* The name of the PE section holding `rva`, read from the exe's own section table. */
static int section_name_of(const char *exe, uint32_t rva, char name[9])
{
    unsigned char hdr[4096];
    FILE *f = fopen(exe, "rb");
    int ok = 0;
    if (!f) return 0;
    size_t got = fread(hdr, 1, sizeof hdr, f);
    fclose(f);
    if (got < 0x40 || hdr[0] != 'M' || hdr[1] != 'Z') return 0;
    uint32_t pe = rd32(hdr + 0x3c);
    if (pe + 24 > got || hdr[pe] != 'P' || hdr[pe + 1] != 'E' || hdr[pe + 2] != 0 || hdr[pe + 3] != 0) return 0;
    uint32_t nsec = rd16(hdr + pe + 6);
    uint32_t optsz = rd16(hdr + pe + 20);
    uint32_t sec = pe + 24 + optsz;
    for (uint32_t i = 0; i < nsec && sec + 40 * (i + 1) <= got; i++) {
        const unsigned char *s = hdr + sec + 40 * i;
        uint32_t vsize = rd32(s + 8);
        uint32_t va = rd32(s + 12);
        if (rva >= va && rva < va + vsize) {
            memcpy(name, s, 8);
            name[8] = 0;
            ok = 1;
        }
    }
    return ok;
}

typedef struct {
    const char *name;   /* the function's name */
    const char *tag;    /* marker of the line in its body */
    const char *file;
} Plain;

static const Plain k_plain[] = {
    { "fx_known_add",     "fx_known_add",     "sym_fixture_a.c" },
    { "fx_call_twin_a",   "fx_call_twin_a",   "sym_fixture_a.c" },
    { "fx_call_twin_b",   "fx_call_twin_b",   "sym_fixture_b.c" },
    { "fx_section_func",  "fx_section_func",  "sym_fixture_a.c" },
};

static void print_chain(const char *what, uint32_t rva, const OracleChain *c)
{
    printf("  %s rva=0x%x:", what, (unsigned)rva);
    for (int i = 0; i < c->n; i++) printf(" %s(%s:%u)", c->f[i].name, c->f[i].file[0] ? c->f[i].file : "-", (unsigned)c->f[i].line);
    printf("\n");
}

int test_sym_fixture(void)
{
    Oracle o;
    failures = 0;
    if (!oracle_open(&o, SYM_FIXTURE_EXE)) {
        fprintf(stderr, "test_sym_fixture: cannot open %s\n", SYM_FIXTURE_EXE);
        return 1;
    }

    for (size_t i = 0; i < sizeof k_plain / sizeof k_plain[0]; i++) {
        const Plain *p = &k_plain[i];
        uint32_t rva[ORACLE_MAX_FOUND], size[ORACLE_MAX_FOUND];
        int n = oracle_find(&o, p->name, rva, size);
        CHECK(n == 1);
        if (n < 1) continue;
        OracleChain c;
        CHECK(oracle_at(&o, rva[0], &c));
        CHECK(c.n >= 1 && strcmp(c.f[c.n - 1].name, p->name) == 0);
        uint32_t want = marker_line(p->file, p->tag);
        CHECK(want != 0);
        OracleChain hit;
        uint32_t at = 0;
        int ok = scan_line(&o, rva[0], size[0], p->file, want, &hit, &at);
        CHECK(ok);
        printf("%s: rva=0x%x size=%u marker %s:%u\n", p->name, (unsigned)rva[0], (unsigned)size[0], p->file, (unsigned)want);
        if (strcmp(p->name, "fx_section_func") == 0) {
            char sec[9] = "";
            CHECK(section_name_of(SYM_FIXTURE_EXE, rva[0], sec));
            CHECK(strcmp(sec, ".fxsec") == 0);
            printf("  section %s\n", sec);
        }
        if (ok) {
            CHECK(hit.n == 1 && strcmp(hit.f[0].name, p->name) == 0);
            print_chain("at marker", at, &hit);
        }
    }

    /* Two static functions named fx_twin, one per file. */
    {
        uint32_t rva[ORACLE_MAX_FOUND], size[ORACLE_MAX_FOUND];
        int n = oracle_find(&o, "fx_twin", rva, size);
        CHECK(n == 2);
        int seen_a = 0, seen_b = 0;
        for (int i = 0; i < n; i++) {
            static const char *const files[2] = { "sym_fixture_a.c", "sym_fixture_b.c" };
            static const char *const tags[2] = { "fx_twin_a", "fx_twin_b" };
            int hit_file = -1;
            for (int k = 0; k < 2 && hit_file < 0; k++) {
                OracleChain c;
                uint32_t at = 0;
                uint32_t want = marker_line(files[k], tags[k]);
                CHECK(want != 0);
                if (scan_line(&o, rva[i], size[i], files[k], want, &c, &at)) {
                    hit_file = k;
                    CHECK(c.n == 1 && strcmp(c.f[0].name, "fx_twin") == 0);
                    printf("fx_twin: rva=0x%x size=%u marker %s:%u\n", (unsigned)rva[i], (unsigned)size[i], files[k], (unsigned)want);
                    print_chain("at marker", at, &c);
                }
            }
            CHECK(hit_file >= 0);
            if (hit_file == 0) seen_a++;
            if (hit_file == 1) seen_b++;
        }
        CHECK(seen_a == 1 && seen_b == 1);
    }

    /* The inline chain: fx_in3 inside fx_in2 inside fx_in1 inside fx_chain_root. */
    {
        static const char *const names[4] = { "fx_in3", "fx_in2", "fx_in1", "fx_chain_root" };
        uint32_t rva[ORACLE_MAX_FOUND], size[ORACLE_MAX_FOUND];
        int n = oracle_find(&o, "fx_chain_root", rva, size);
        CHECK(n == 1);
        if (n == 1) {
            uint32_t want[4];
            for (int k = 0; k < 4; k++) {
                want[k] = marker_line("sym_fixture_a.c", names[k]);
                CHECK(want[k] != 0);
            }
            int found = 0;
            for (uint32_t a = rva[0]; a < rva[0] + size[0] && !found; a++) {
                OracleChain c;
                if (!oracle_at(&o, a, &c) || c.n != 4) continue;
                int match = 1;
                for (int k = 0; k < 4; k++) {
                    if (strcmp(c.f[k].name, names[k]) != 0 || c.f[k].line != want[k] || !file_is(c.f[k].file, "sym_fixture_a.c")) match = 0;
                }
                if (match) {
                    found = 1;
                    printf("fx_chain_root: rva=0x%x size=%u\n", (unsigned)rva[0], (unsigned)size[0]);
                    print_chain("inline chain", a, &c);
                }
            }
            CHECK(found);
        }
    }

    oracle_close(&o);
    printf("test_sym_fixture: %d failures\n", failures);
    return failures;
}
