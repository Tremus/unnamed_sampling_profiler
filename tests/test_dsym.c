/* T3c: dSYM lookup and inlined functions. Resolves every instruction address
 * of an -O2 -g build of the spike target (DWARF 5 and DWARF 4) and compares
 * names, files, lines and inlined frames with `atos -i -o`; checks that a dSYM
 * from another build is refused; feeds damaged copies of the DWARF file to the
 * reader (run under ASan/UBSan to see the bounds checks work). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/arena.h"
#include "symbols/dsym.h"
#include "symbols/macho.h"

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static int failures;

#if defined(__APPLE__) && defined(SPIKE_INLINE_PATH)

#include <unistd.h>

#define TIMEOUT "perl -e 'alarm 30; exec @ARGV' "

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

static const char *base_name(const char *p)
{
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

/* One frame of atos output: "name (in image) (file.c:12)". */
typedef struct { char name[256]; char file[128]; uint32_t line; bool has_src; } AtosFrame;

static void parse_atos_line(const char *line, AtosFrame *f)
{
    memset(f, 0, sizeof *f);
    const char *in = strstr(line, " (in ");
    size_t nl = in ? (size_t)(in - line) : strlen(line);
    if (nl >= sizeof f->name) nl = sizeof f->name - 1;
    memcpy(f->name, line, nl);
    const char *open = strrchr(line, '(');
    if (!in || !open || open == in + 1) return;
    const char *colon = strrchr(open, ':');
    if (!colon || colon < open + 2) return;
    size_t fl = (size_t)(colon - open - 1);
    if (fl >= sizeof f->file) return;
    memcpy(f->file, open + 1, fl);
    f->line = (uint32_t)strtoul(colon + 1, NULL, 10);
    f->has_src = f->line != 0;
}

/* Compare dsym_lookup with atos for every 4-byte address of [lo, hi). */
static void compare_atos(const char *bin, const Dsym *d, uint64_t base, uint64_t lo, uint64_t hi, const char *label)
{
    size_t naddr = (size_t)((hi - lo) / 4);
    char *cmd = malloc(naddr * 20 + 1024);
    CHECK(cmd != NULL);
    if (!cmd) return;
    int len = snprintf(cmd, 1024, TIMEOUT "atos -i -o '%s' -l 0x%llx", bin, (unsigned long long)base);
    for (size_t i = 0; i < naddr; i++)
        len += snprintf(cmd + len, 20, " 0x%llx", (unsigned long long)(lo + i * 4));
    FILE *p = popen(cmd, "r");
    CHECK(p != NULL);
    free(cmd);
    if (!p) return;

    size_t checked = 0, nested = 0, nosrc = 0, bad = 0, block = 0;
    AtosFrame fr[DSYM_MAX_FRAMES + 8];
    int nfr = 0;
    char line[1024];
    for (;;) {
        bool eof = fgets(line, sizeof line, p) == NULL;
        size_t l = eof ? 0 : strlen(line);
        while (l && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = 0;
        if (!eof && l) {
            if (nfr < (int)(sizeof fr / sizeof fr[0])) parse_atos_line(line, &fr[nfr++]);
            continue;
        }
        if (nfr == 0) { if (eof) break; continue; }
        /* one block = one address */
        uint64_t addr = lo + block * 4;
        block++;
        bool src = true;
        for (int i = 0; i < nfr; i++) src = src && fr[i].has_src;
        if (!src || addr >= hi) { nosrc++; nfr = 0; if (eof) break; continue; }
        DsymFrame got[DSYM_MAX_FRAMES];
        int n = dsym_lookup(d, addr - base, got, DSYM_MAX_FRAMES);
        bool ok = n == nfr;
        for (int i = 0; ok && i < nfr; i++) {
            ok = got[i].name && strcmp(got[i].name, fr[i].name) == 0 && got[i].file &&
                 strcmp(base_name(got[i].file), fr[i].file) == 0 && got[i].line == fr[i].line;
            if (ok && i == nfr - 1) ok = !got[i].inlined;
            if (ok && i < nfr - 1) ok = got[i].inlined;
        }
        if (!ok && bad++ < 5) {
            fprintf(stderr, "%s: 0x%llx: atos %d frames, ours %d\n", label, (unsigned long long)addr, nfr, n);
            for (int i = 0; i < nfr; i++) fprintf(stderr, "    atos %s %s:%u\n", fr[i].name, fr[i].file, fr[i].line);
            for (int i = 0; i < n; i++)
                fprintf(stderr, "    ours %s %s:%u%s\n", got[i].name ? got[i].name : "(null)",
                        got[i].file ? base_name(got[i].file) : "(null)", got[i].line, got[i].inlined ? " inlined" : "");
        }
        checked++;
        if (nfr > 1) nested++;
        nfr = 0;
        if (eof) break;
    }
    int rc = pclose(p);
    CHECK(rc == 0);
    CHECK(bad == 0);
    CHECK(checked > 40);
    CHECK(nested > 5);
    CHECK(block == naddr);
    printf("dsym: %s: %zu addresses compared with atos -i (%zu with inlined frames, %zu without source skipped)\n",
           label, checked, nested, nosrc);
}

/* Offsets of the sections of the DWARF file that the fuzz loop damages. */
static void fuzz(const uint8_t *file, size_t size, const MachOWant *want)
{
    Arena a;
    CHECK(arena_init(&a, (size_t)64 << 20));
    MachO m;
    if (macho_open_mem(&m, file, size, NULL, &a) != MACHO_OK) { CHECK(0); arena_release(&a); return; }
    size_t lo[16], hi[16];
    int ns = 0;
    for (uint32_t i = 0; i < m.nsects && ns < 16; i++)
        if (strcmp(m.sects[i].segment, "__DWARF") == 0 && m.sects[i].size) {
            lo[ns] = m.sects[i].offset;
            hi[ns] = m.sects[i].offset + (size_t)m.sects[i].size;
            ns++;
        }
    macho_close(&m);
    arena_release(&a);
    CHECK(ns >= 4);
    if (ns < 4) return;

    uint8_t *buf = malloc(size);
    uint64_t rng = 0x9E3779B97F4A7C15ull;
    int opened = 0, refused = 0;
    for (int it = 0; it < 600; it++) {
        memcpy(buf, file, size);
        size_t sz = size;
        int kind = it % 4;
        if (kind == 3) {
            rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
            sz = (size_t)(rng % size);
        } else {
            int nmut = 1 + it % 6;
            for (int k = 0; k < nmut; k++) {
                rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
                int s = (int)((rng >> 40) % (uint64_t)ns);
                size_t pos = lo[s] + (size_t)(rng % (hi[s] - lo[s]));
                /* kind 0: random byte; 1: all ones (huge lengths); 2: zero */
                buf[pos] = kind == 0 ? (uint8_t)(rng >> 24) : kind == 1 ? 0xff : 0;
            }
        }
        Dsym d;
        DsymError e = dsym_open_mem(&d, buf, sz, want);
        if (e == DSYM_OK) {
            opened++;
            DsymFrame fr[DSYM_MAX_FRAMES];
            for (uint64_t off = 0; off < 0x600; off += 4) dsym_lookup(&d, off, fr, DSYM_MAX_FRAMES);
            dsym_close(&d);
        } else {
            refused++;
        }
    }
    free(buf);
    CHECK(opened > 0);
    printf("dsym: %d damaged files opened (skipped what was bad), %d refused\n", opened, refused);
}

static void dsymutil_to(const char *bin, const char *dsym)
{
    char cmd[4200];
    snprintf(cmd, sizeof cmd, TIMEOUT "dsymutil '%s' -o '%s' >/dev/null 2>&1", bin, dsym);
    CHECK(system(cmd) == 0);
}

static bool macho_info(const char *path, uint8_t uuid[16], uint64_t *text_lo, uint64_t *text_hi, uint64_t *base)
{
    Arena a;
    if (!arena_init(&a, (size_t)64 << 20)) return false;
    MachO m;
    bool ok = macho_open(&m, path, NULL, &a) == MACHO_OK;
    if (ok) {
        ok = m.has_uuid;
        if (ok) memcpy(uuid, m.uuid, 16);
        *base = m.image_base;
        *text_lo = *text_hi = 0;
        for (uint32_t i = 0; i < m.nsects; i++)
            if (strcmp(m.sects[i].segment, "__TEXT") == 0 && strcmp(m.sects[i].name, "__text") == 0) {
                *text_lo = m.sects[i].addr;
                *text_hi = m.sects[i].addr + m.sects[i].size;
            }
        macho_close(&m);
    }
    arena_release(&a);
    return ok && *text_hi > *text_lo;
}

/* Full check of one binary: find its dSYM next to it, open, compare with atos. */
static void check_binary(const char *bin, const char *label, bool run_fuzz, uint32_t units, bool need_text_off)
{
    char dsym[4200], dwarf[4300];
    snprintf(dsym, sizeof dsym, "%s.dSYM", bin);
    dsymutil_to(bin, dsym);
    uint8_t uuid[16];
    uint64_t lo, hi, base;
    CHECK(macho_info(bin, uuid, &lo, &hi, &base));
    if (!macho_info(bin, uuid, &lo, &hi, &base)) return;

    char found[4300];
    DsymError e = dsym_find(bin, uuid, NULL, 0, found, sizeof found);
    CHECK(e == DSYM_OK);
    snprintf(dwarf, sizeof dwarf, "%s/Contents/Resources/DWARF/%s", dsym, base_name(bin));
    CHECK(strcmp(found, dwarf) == 0);
    if (e != DSYM_OK) return;

    if (need_text_off) {
        /* the case this test exists for: a dSYM whose __TEXT starts past offset 0 */
        Arena ta;
        CHECK(arena_init(&ta, (size_t)64 << 20));
        MachO tm;
        bool seen = false;
        if (macho_open(&tm, found, NULL, &ta) == MACHO_OK) {
            for (uint32_t i = 0; i < tm.nsegs; i++)
                if (strcmp(tm.segs[i].name, "__TEXT") == 0) { seen = true; CHECK(tm.segs[i].fileoff != 0); }
            macho_close(&tm);
        }
        CHECK(seen);
        arena_release(&ta);
    }
    MachOWant want = { 0, false, 0, uuid };
    Dsym d;
    e = dsym_open(&d, found, &want);
    CHECK(e == DSYM_OK);
    if (e != DSYM_OK) { fprintf(stderr, "dsym_open: %s\n", dsym_error_string(e)); return; }
    CHECK(d.image_base == base);
    CHECK(d.units == units && d.bad_units == 0 && d.bad_lines == 0 && !d.truncated);
    CHECK(d.functions >= 3 && d.inlined >= 3 && d.line_rows > 20);
    compare_atos(bin, &d, base, lo, hi, label);
    dsym_close(&d);

    if (run_fuzz) {
        size_t size;
        uint8_t *f = read_file(found, &size);
        CHECK(f != NULL);
        if (f) { fuzz(f, size, &want); free(f); }
    }
}

static void check_refused(const char *bin_inline)
{
    char dir[] = "/tmp/prof_dsym_XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    uint8_t uuid[16];
    uint64_t lo, hi, base;
    CHECK(macho_info(bin_inline, uuid, &lo, &hi, &base));

    /* a dSYM of another build (spike_target: -O1, no inlining) in a search directory */
    char other[4200], dsym[4300];
    snprintf(other, sizeof other, "%s", SPIKE_TARGET_PATH);
    snprintf(dsym, sizeof dsym, "%s/spike_inline.dSYM", dir); /* even under the right name */
    dsymutil_to(other, dsym);
    char dwarf[4400];
    snprintf(dwarf, sizeof dwarf, "%s/Contents/Resources/DWARF/spike_target", dsym);

    char found[4300];
    const char *sp[1] = { dir };
    DsymError e = dsym_find("/nonexistent/spike_inline", uuid, sp, 1, found, sizeof found);
    CHECK(e == DSYM_ERR_MISMATCH);
    e = dsym_find("/nonexistent/spike_inline", uuid, NULL, 0, found, sizeof found);
    CHECK(e == DSYM_ERR_NOT_FOUND);
    sp[0] = dsym;
    e = dsym_find("/nonexistent/spike_inline", uuid, sp, 1, found, sizeof found);
    CHECK(e == DSYM_ERR_MISMATCH);

    MachOWant want = { 0, false, 0, uuid };
    Dsym d;
    e = dsym_open(&d, dwarf, &want);
    CHECK(e == DSYM_ERR_MISMATCH);
    CHECK(!d._open);
    uint8_t u2[16];
    CHECK(dsym_file_uuid(dwarf, u2) == DSYM_OK && memcmp(u2, uuid, 16) != 0);
    /* the same file opened with its own UUID is fine */
    MachOWant own = { 0, false, 0, u2 };
    e = dsym_open(&d, dwarf, &own);
    CHECK(e == DSYM_OK);
    if (e == DSYM_OK) dsym_close(&d);
    /* not a dSYM at all: the executable */
    e = dsym_open(&d, bin_inline, &want);
    CHECK(e == DSYM_ERR_FORMAT);
    CHECK(dsym_open(&d, "/nonexistent/file", &want) == DSYM_ERR_IO);

    /* the right dSYM, in the search directory: found, by bundle path and by directory */
    char cmd[9000];
    char own_bundle[4300];
    snprintf(own_bundle, sizeof own_bundle, "%s/other_name.dSYM", dir);
    snprintf(cmd, sizeof cmd, "rm -rf '%s' && cp -R '%s.dSYM' '%s'", dsym, bin_inline, own_bundle);
    CHECK(system(cmd) == 0);
    sp[0] = dir;
    e = dsym_find("/nonexistent/spike_inline", uuid, sp, 1, found, sizeof found);
    CHECK(e == DSYM_OK && strstr(found, "other_name.dSYM/Contents/Resources/DWARF/spike_inline") != NULL);
    sp[0] = own_bundle;
    e = dsym_find(NULL, uuid, sp, 1, found, sizeof found);
    CHECK(e == DSYM_OK);

    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    CHECK(system(cmd) == 0);
}

/* Three translation units with static inline functions: several compile
 * units, and a dSYM that carries __TEXT,__eh_frame (nonzero __TEXT offset). */
static const char *k_units[4] = {
    "static inline int sq(int x) { return x * x + 1; }\n"
    "static inline int cube(int x) { return sq(x) * x + 3; }\n"
    "volatile int sink_a;\n"
    "int work_a(int n) { int s = 0; for (int i = 0; i < n; i++) { s += cube(i); s ^= sq(s); sink_a = s; } return s; }\n",
    "static inline int tw(int x) { return x * 2 + 7; }\n"
    "static inline int th(int x) { return tw(x) + tw(x + 1); }\n"
    "volatile int sink_b;\n"
    "int work_b(int n) { int s = 0; for (int i = 0; i < n; i++) { s += th(i); s ^= tw(s); sink_b = s; } return s; }\n",
    "int work_a(int); int work_b(int);\n"
    "static inline int mix(int a, int b) { return work_a(a) + work_b(b); }\n"
    "static inline int mix2(int a) { return mix(a, a + 1) * 3; }\n"
    "volatile int sink_c;\n"
    "int main(int argc, char **argv) { (void)argv; for (int i = 0; i < argc; i++) sink_c = mix2(i) + mix(i, 2); return sink_c; }\n",
    /* a function that needs an __eh_frame entry: dsymutil then copies __eh_frame into the dSYM and its
     * __TEXT segment starts at a nonzero file offset */
    "__asm__(\".text\\n.globl _eh_odd\\n.p2align 2\\n_eh_odd:\\n.cfi_startproc\\n.cfi_escape 0x2e, 0x00\\nret\\n.cfi_endproc\\n\");\n"
    "int eh_odd(void);\n"
    "int call_odd(void) { return eh_odd(); }\n"
};

static void check_multi(const char *dwarf_flag, const char *label)
{
    char dir[] = "/tmp/prof_dsymm_XXXXXX";
    if (!mkdtemp(dir)) { CHECK(0); return; }
    char cmd[9000], objs[1500] = "";
    bool ok = true;
    for (int i = 0; i < 4 && ok; i++) {
        char src[300];
        snprintf(src, sizeof src, "%s/u%d.c", dir, i);
        FILE *f = fopen(src, "w");
        ok = f != NULL;
        if (!ok) break;
        fputs(k_units[i], f);
        fclose(f);
        snprintf(cmd, sizeof cmd, TIMEOUT "cc -O2 -g %s -c -o '%s/u%d.o' '%s' 2>&1", dwarf_flag, dir, i, src);
        ok = system(cmd) == 0;
        snprintf(objs + strlen(objs), sizeof objs - strlen(objs), " '%s/u%d.o'", dir, i);
    }
    char bin[300];
    snprintf(bin, sizeof bin, "%s/multi", dir);
    if (ok) {
        snprintf(cmd, sizeof cmd, TIMEOUT "cc -o '%s' %s 2>&1", bin, objs);
        ok = system(cmd) == 0;
    }
    if (ok) check_binary(bin, label, false, 4, true);
    else fprintf(stderr, "dsym: *** SKIPPED %s: cc failed ***\n", label);
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    CHECK(system(cmd) == 0);
}

/* Many units, each with its own abbreviation table (dsymutil --linker parallel
 * writes one per unit): none may be rejected. */
static void check_parallel(void)
{
    enum { N = 201 };
    char dir[] = "/tmp/prof_dsymp_XXXXXX";
    if (!mkdtemp(dir)) { CHECK(0); return; }
    char *cmd = malloc(40000), *srcs = malloc(20000), *objs = malloc(20000);
    srcs[0] = objs[0] = 0;
    bool ok = true;
    for (int i = 0; i <= N && ok; i++) {
        char path[300];
        snprintf(path, sizeof path, "%s/p%d.c", dir, i);
        FILE *f = fopen(path, "w");
        ok = f != NULL;
        if (!ok) break;
        if (i == N)
            fprintf(f, "int main(void) { return 0; }\n");
        else
            fprintf(f, "static inline int f%d(int x) { return x * %d + 1; }\nvolatile int s%d;\n"
                       "int w%d(int n) { int a = 0; for (int i = 0; i < n; i++) { a += f%d(i); s%d = a; } return a; }\n",
                    i, i + 2, i, i, i, i);
        fclose(f);
        snprintf(srcs + strlen(srcs), 20000 - strlen(srcs), " '%s'", path);
        snprintf(objs + strlen(objs), 20000 - strlen(objs), " '%s/p%d.o'", dir, i);
    }
    char bin[300], dsym[400];
    snprintf(bin, sizeof bin, "%s/many", dir);
    snprintf(dsym, sizeof dsym, "%s.dSYM", bin);
    if (ok) {
        snprintf(cmd, 40000, "cd '%s' && " TIMEOUT "cc -O2 -g -c %s 2>&1 && " TIMEOUT "cc -o '%s' %s 2>&1", dir, srcs, bin, objs);
        ok = system(cmd) == 0;
    }
    if (ok) {
        snprintf(cmd, 40000, TIMEOUT "dsymutil --linker parallel '%s' -o '%s' >/dev/null 2>&1", bin, dsym);
        ok = system(cmd) == 0;
    }
    if (ok) {
        uint8_t uuid[16];
        uint64_t lo, hi, base;
        CHECK(macho_info(bin, uuid, &lo, &hi, &base));
        char found[500];
        CHECK(dsym_find(bin, uuid, NULL, 0, found, sizeof found) == DSYM_OK);
        MachOWant want = { 0, false, 0, uuid };
        Dsym d;
        DsymError e = dsym_open(&d, found, &want);
        CHECK(e == DSYM_OK);
        if (e == DSYM_OK) {
            printf("dsym: parallel linker: %u units, %u bad, %u functions\n", d.units, d.bad_units, d.functions);
            CHECK(d.units == N + 1 && d.bad_units == 0 && d.functions >= N);
            dsym_close(&d);
        }
    } else {
        fprintf(stderr, "dsym: *** SKIPPED the parallel linker test: cc or dsymutil --linker parallel failed ***\n");
    }
    snprintf(cmd, 40000, "rm -rf '%s'", dir);
    CHECK(system(cmd) == 0);
    free(cmd); free(srcs); free(objs);
}

int test_dsym(void)
{
    failures = 0;
    check_parallel();
    check_multi("", "4 units dwarf5 -O2");
    check_multi("-gdwarf-4", "4 units dwarf4 -O2");
    check_binary(SPIKE_INLINE_PATH, "dwarf5 -O2", true, 1, false);
    check_refused(SPIKE_INLINE_PATH);

    /* the same program in DWARF 4: .debug_ranges, no strx/addrx */
    const char *file = __FILE__;
    const char *tail = "tests/test_dsym.c";
    size_t fl = strlen(file), tl = strlen(tail);
    char dir[] = "/tmp/prof_dsym4_XXXXXX";
    if (fl > tl && strcmp(file + fl - tl, tail) == 0 && mkdtemp(dir)) {
        char cmd[9000], bin[200];
        snprintf(bin, sizeof bin, "%s/spike_dw4", dir);
        /* compile and link apart: dsymutil needs the object file named in the debug map */
        snprintf(cmd, sizeof cmd, TIMEOUT "cc -O2 -g -gdwarf-4 -c -o '%s.o' '%.*stools/spike/target.c' && " TIMEOUT
                 "cc -o '%s' '%s.o' -lm -lpthread 2>&1", bin, (int)(fl - tl), file, bin, bin);
        if (system(cmd) == 0) check_binary(bin, "dwarf4 -O2", true, 1, false);
        else fprintf(stderr, "dsym: *** SKIPPED the DWARF 4 comparison: cc failed ***\n");
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
        CHECK(system(cmd) == 0);
    }
    return failures;
}

#else

int test_dsym(void)
{
    fprintf(stderr, "dsym: *** SKIPPED: needs macOS tools (atos, dsymutil) and spike_inline ***\n");
    return 0;
}

#endif
