/* Source view logic (T4i): path checks, bounded and sanitised reads, the line
 * heat, mapping hits to lines, and the background file cache. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "base/arena.h"
#include "session/session.h"
#include "ui/source_cache.h"
#include "ui/source_file.h"
#include "ui/source_heat.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "test_source: %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static void put_file(const char *path, const void *data, size_t n)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) { if (n) (void)!write(fd, data, n); close(fd); }
}

static bool line_is(const SourceFile *f, uint32_t n, const char *want)
{
    const char *t; uint32_t l;
    return source_file_line(f, n, &t, &l) && l == strlen(want) && memcmp(t, want, l) == 0;
}

/* ---- stub symbols for source_heat_collect ---- */

static uint32_t g_last_flags[8];

static SymStatus stub_lookup(Symbols *s, SymModule m, uint64_t off, uint32_t flags, SymLookup *out)
{
    (void)s; (void)m;
    memset(out, 0, sizeof *out);
    g_last_flags[(off >> 4) & 7] = flags;
    switch (off) {
    case 0x10:   /* plain: a.c:5 */
        out->count = 1;
        out->frames[0] = (SymFrame){ .name = "f", .file = "/src/a.c", .file_len = 8, .line = 5, .flags = SYM_FRAME_HAS_LINE };
        return SYM_RESOLVED;
    case 0x20:   /* inlined from a header into a.c:9 */
        out->count = 2;
        out->frames[0] = (SymFrame){ .name = "g", .file = "/src/inl.h", .file_len = 10, .line = 3, .flags = SYM_FRAME_HAS_LINE | SYM_FRAME_INLINED };
        out->frames[1] = (SymFrame){ .name = "f", .file = "/src/a.c", .file_len = 8, .line = 9, .flags = SYM_FRAME_HAS_LINE };
        return SYM_RESOLVED;
    case 0x30:
        return SYM_PENDING;
    case 0x40:   /* only in another file */
        out->count = 1;
        out->frames[0] = (SymFrame){ .name = "h", .file = "/src/b.c", .file_len = 8, .line = 2, .flags = SYM_FRAME_HAS_LINE };
        return SYM_RESOLVED;
    case 0x50:   /* a second hit on a.c:5 */
        out->count = 1;
        out->frames[0] = (SymFrame){ .name = "f", .file = "/src/a.c", .file_len = 8, .line = 5, .flags = SYM_FRAME_HAS_LINE };
        return SYM_RESOLVED;
    default:
        return SYM_NO_FUNC;
    }
}

static const SymbolsOps k_stub_ops = { .lookup = stub_lookup };
static Symbols g_stub = { &k_stub_ops };

static void push_hit(AggSource *src, Arena *a, uint64_t off, uint64_t self, uint64_t total)
{
    AggAddrHit *h = seg_push(&src->hits, a);
    h->offset = off;
    h->self_ns = self;
    h->total_ns = total;
    h->self_samples = (uint32_t)(self / 1000000u);
    h->total_samples = (uint32_t)(total / 1000000u);
}

int test_source(void)
{
    fails = 0;

    /* ---- paths ---- */
    CHECK(source_path_check("/a/b/c.c") == SRC_OK);
    CHECK(source_path_check("/a/b/c.CPP") == SRC_OK);
    CHECK(source_path_check("/a/b/c.h") == SRC_OK);
    CHECK(source_path_check("a/b.c") == SRC_BAD_PATH);
    CHECK(source_path_check("") == SRC_BAD_PATH);
    CHECK(source_path_check(NULL) == SRC_BAD_PATH);
    CHECK(source_path_check("/a/../etc/x.c") == SRC_BAD_PATH);
    CHECK(source_path_check("/a/./x.c") == SRC_BAD_PATH);
    CHECK(source_path_check("/etc/passwd") == SRC_BAD_PATH);      /* no source extension */
    CHECK(source_path_check("/a/b/") == SRC_BAD_PATH);
    CHECK(source_path_check("/a/b\n.c") == SRC_BAD_PATH);
    {
        char longp[SRC_MAX_PATH + 8];
        memset(longp, 'a', sizeof longp);
        longp[0] = '/';
        memcpy(longp + sizeof longp - 4, ".c", 3);
        CHECK(source_path_check(longp) == SRC_BAD_PATH);
    }

    /* ---- memory: lines, endings, sanitising ---- */
    SourceFile f;
    CHECK(source_file_from_memory("a\nbb\r\nccc", 9, &f) == SRC_OK);
    CHECK(f.lines == 3 && line_is(&f, 1, "a") && line_is(&f, 2, "bb") && line_is(&f, 3, "ccc"));
    CHECK(!line_is(&f, 0, "") && !line_is(&f, 4, ""));
    source_file_free(&f);
    CHECK(source_file_from_memory("x\n", 2, &f) == SRC_OK && f.lines == 1);
    source_file_free(&f);
    CHECK(source_file_from_memory("", 0, &f) == SRC_OK && f.lines == 0 && !source_file_line(&f, 1, &(const char *){0}, &(uint32_t){0}));
    source_file_free(&f);
    CHECK(source_file_from_memory("\n\n", 2, &f) == SRC_OK && f.lines == 2 && line_is(&f, 2, ""));
    source_file_free(&f);
    {
        /* NUL, ESC, lone continuation, overlong, surrogate, bidi override, line separator, valid 2-byte */
        const char bad[] = "\xc2\x85" "a\0b\x1b" "c\x80" "d\xc0\xaf" "e\xed\xa0\x80" "f\xe2\x80\xae" "g\xe2\x80\xa8" "h\xc3\xa9" "i";
        CHECK(source_file_from_memory(bad, sizeof bad - 1, &f) == SRC_OK);
        bool clean = true;
        for (uint32_t i = 0; i < f.len; i++) {
            unsigned char c = (unsigned char)f.text[i];
            if (c < 0x20 && c != '\n' && c != '\t' && c != '\r') clean = false;
        }
        CHECK(clean);
        CHECK(f.len == sizeof bad - 1);
        CHECK(memcmp(f.text, "??a?b?c?d??e???f???g???h\xc3\xa9" "i", f.len) == 0);
        source_file_free(&f);
    }
    {   /* line cap */
        size_t n = (size_t)SRC_MAX_LINES * 2 + 20;
        char *big = malloc(n);
        for (size_t i = 0; i + 1 < n; i += 2) { big[i] = 'x'; big[i + 1] = '\n'; }
        CHECK(source_file_from_memory(big, n - (n % 2), &f) == SRC_OK);
        CHECK(f.lines == SRC_MAX_LINES && f.truncated);
        CHECK(line_is(&f, SRC_MAX_LINES, "x"));
        source_file_free(&f);
        free(big);
    }

    /* ---- files ---- */
    char dir[] = "/tmp/t4i_XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    char p1[256], p2[256], p3[256], pl[256], pd[256], pf[256], sub[256], pin[256];
    snprintf(p1, sizeof p1, "%s/a.c", dir);
    put_file(p1, "int main(void)\n{\n\treturn 0;\n}\n", 30);
    CHECK(source_file_read(p1, &f) == SRC_OK && f.lines == 4 && line_is(&f, 3, "\treturn 0;"));
    source_file_free(&f);
    snprintf(p2, sizeof p2, "%s/missing.c", dir);
    CHECK(source_file_read(p2, &f) == SRC_NOT_FOUND && f.text == NULL);
    snprintf(pl, sizeof pl, "%s/link.c", dir);
    CHECK(symlink(p1, pl) == 0);
    CHECK(source_file_read(pl, &f) == SRC_DENIED);                  /* a link as the last component */
    snprintf(sub, sizeof sub, "%s/sub", dir);
    CHECK(mkdir(sub, 0700) == 0);
    snprintf(pin, sizeof pin, "%s/sub/in.c", dir);
    put_file(pin, "x\n", 2);
    snprintf(pd, sizeof pd, "%s/dlink", dir);
    CHECK(symlink(sub, pd) == 0);
    snprintf(p3, sizeof p3, "%s/dlink/in.c", dir);
    CHECK(source_file_read(p3, &f) == SRC_DENIED);                  /* a link in the middle */
    {
        char p4[300];
        snprintf(p4, sizeof p4, "/%s", p3);
        CHECK(source_file_read(p4, &f) == SRC_DENIED);              /* the same with a doubled root slash */
        snprintf(p4, sizeof p4, "/%s", pin);
        CHECK(source_file_read(p4, &f) == SRC_OK);
        source_file_free(&f);
    }
    CHECK(source_file_read(pin, &f) == SRC_OK);
    source_file_free(&f);
    snprintf(pf, sizeof pf, "%s/fifo.c", dir);
    if (mkfifo(pf, 0600) == 0) CHECK(source_file_read(pf, &f) == SRC_DENIED);   /* must not block */
    CHECK(source_file_read(sub, &f) != SRC_OK);                     /* a directory (no extension) */
    {
        char dd[256];
        snprintf(dd, sizeof dd, "%s/sub/d.c", dir);
        CHECK(mkdir(dd, 0700) == 0);
        CHECK(source_file_read(dd, &f) != SRC_OK);                  /* a directory named like a source file */
        rmdir(dd);
    }
    {   /* bigger than the cap: cut, flagged, still bounded */
        char pb[256];
        snprintf(pb, sizeof pb, "%s/big.c", dir);
        size_t n = (size_t)SRC_MAX_BYTES + 12345;
        char *big = malloc(n);
        memset(big, 'y', n);
        for (size_t i = 79; i < n; i += 80) big[i] = '\n';
        put_file(pb, big, n);
        free(big);
        CHECK(source_file_read(pb, &f) == SRC_OK);
        CHECK(f.truncated && f.len == SRC_MAX_BYTES && f.lines > 1000);
        source_file_free(&f);
        unlink(pb);
    }

    /* ---- cache: loads in the background, finds the file, retries a failure ---- */
    {
        const SourceFile *cf = NULL;
        SourceStatus cst;
        SourceCacheState cs = source_cache_get(p1, &cf, &cst);
        for (int i = 0; i < 400 && cs == SRC_CACHE_LOADING; i++) {
            struct timespec ts = { 0, 5 * 1000 * 1000 };
            nanosleep(&ts, NULL);
            cs = source_cache_get(p1, &cf, &cst);
        }
        CHECK(cs == SRC_CACHE_READY && cf && cf->lines == 4);
        cs = source_cache_get(p1, &cf, &cst);
        CHECK(cs == SRC_CACHE_READY);                               /* kept */
        cs = source_cache_get("relative.c", &cf, &cst);
        CHECK(cs == SRC_CACHE_FAILED && cst == SRC_BAD_PATH);       /* refused without a read */
        cs = source_cache_get(p2, &cf, &cst);
        for (int i = 0; i < 400 && cs == SRC_CACHE_LOADING; i++) {
            struct timespec ts = { 0, 5 * 1000 * 1000 };
            nanosleep(&ts, NULL);
            cs = source_cache_get(p2, &cf, &cst);
        }
        CHECK(cs == SRC_CACHE_FAILED && cst == SRC_NOT_FOUND);
        source_cache_clear();
    }
    unlink(p1); unlink(pl); unlink(pin); unlink(pf); unlink(pd); rmdir(sub); rmdir(dir);

    /* ---- scroll and column clamps ---- */
    CHECK(source_scroll_clamp(-5.0f, 1000, 100) == 0.0f);
    CHECK(source_scroll_clamp(0.0f / 0.0f, 1000, 100) == 0.0f);
    CHECK(source_scroll_clamp(500, 1000, 100) == 500.0f);
    CHECK(source_scroll_clamp(5000, 1000, 100) == 900.0f);
    CHECK(source_scroll_clamp(50, 80, 100) == 0.0f);                 /* content shorter than the view */
    CHECK(source_scroll_clamp(1e30f, 1000, 100) == 900.0f);
    CHECK(source_cols_fit(-20.0f, 7.5f, 400) == 0 && source_cols_fit(3.0f, 7.5f, 400) == 0);
    CHECK(source_cols_fit(75.0f, 7.5f, 400) == 10 && source_cols_fit(1e9f, 7.5f, 400) == 400);
    CHECK(source_cols_fit(100.0f, 0.0f, 400) == 0 && source_cols_fit(0.0f / 0.0f, 7.5f, 400) == 0);

    /* ---- heat ---- */
    SourceHeat h;
    memset(&h, 0, sizeof h);
    source_heat_finish(&h);
    CHECK(h.n == 0 && h.first_line == 0 && source_heat_find(&h, 1) == NULL);
    CHECK(!source_heat_add(&h, 0, 1, 1, 1, 1));                      /* line 0 is no line */
    source_heat_add(&h, 30, 5, 5, 1, 1);
    source_heat_add(&h, 10, 7, 9, 2, 3);
    source_heat_add(&h, 30, 6, 6, 1, 1);
    source_heat_add(&h, 20, 0, 4, 0, 1);
    source_heat_finish(&h);
    CHECK(h.n == 3 && h.first_line == 10 && h.last_line == 30);
    CHECK(h.lines[0].line == 10 && h.lines[1].line == 20 && h.lines[2].line == 30);
    CHECK(source_heat_find(&h, 30) && source_heat_find(&h, 30)->self_ns == 11 && source_heat_find(&h, 30)->self_samples == 2);
    CHECK(source_heat_find(&h, 15) == NULL && source_heat_find(&h, 0) == NULL && source_heat_find(&h, 99) == NULL);
    CHECK(h.max_self_ns == 11 && h.max_total_ns == 11 && h.sum_self_ns == 18);
    source_heat_add(&h, UINT32_MAX, UINT64_MAX, UINT64_MAX, UINT32_MAX, UINT32_MAX);
    source_heat_add(&h, UINT32_MAX, 5, 5, 5, 5);
    source_heat_finish(&h);
    CHECK(source_heat_find(&h, UINT32_MAX)->self_ns == UINT64_MAX);  /* saturates */
    CHECK(source_heat_level(0, 100) == 0.0f && source_heat_level(5, 0) == 0.0f);
    CHECK(source_heat_level(100, 100) == 1.0f && source_heat_level(200, 100) == 1.0f);
    CHECK(source_heat_level(25, 100) > 0.49f && source_heat_level(25, 100) < 0.51f);
    CHECK(source_heat_level(1, 1000000) >= 0.05f && source_heat_level(1, 1000000) < 0.06f);
    source_heat_free(&h);

    /* ---- collect through symbols ---- */
    {
        Arena a;
        CHECK(arena_init(&a, (size_t)1 << 24));
        AggSource src;
        memset(&src, 0, sizeof src);
        seg_init(&src.hits, sizeof(AggAddrHit), 4);
        push_hit(&src, &a, 0x10, 3000000, 3000000);   /* a.c:5 */
        push_hit(&src, &a, 0x20, 2000000, 2000000);   /* inlined: lands on a.c:9 */
        push_hit(&src, &a, 0x30, 1000000, 1000000);   /* pending */
        push_hit(&src, &a, 0x40, 1000000, 1000000);   /* other file */
        push_hit(&src, &a, 0x50, 0, 4000000);         /* a return address (stored minus 1) on a.c:5 */
        push_hit(&src, &a, 0x60, 1000000, 1000000);   /* no function */
        seg_publish(&src.hits);
        memset(&h, 0, sizeof h);
        source_heat_collect(&h, &g_stub, &src, "/src/a.c");
        CHECK(h.n == 2);
        CHECK(h.pending == 1 && h.other_file == 2);
        const SourceLine *l5 = source_heat_find(&h, 5), *l9 = source_heat_find(&h, 9);
        CHECK(l5 && l5->self_ns == 3000000 && l5->total_ns == 7000000 && l5->self_samples == 3);
        CHECK(l9 && l9->self_ns == 2000000);
        CHECK(g_last_flags[5] == 0);   /* 0x50: no self time, still looked up as a pc (T4l: offsets are pc-like) */
        CHECK(g_last_flags[1] == 0);   /* 0x10: a sampled pc */
        source_heat_collect(&h, &g_stub, &src, "/src/b.c");
        CHECK(h.n == 1 && source_heat_find(&h, 2) != NULL);
        source_heat_collect(&h, &g_stub, &src, "/nowhere.c");
        CHECK(h.n == 0);
        source_heat_collect(&h, NULL, &src, "/src/a.c");
        CHECK(h.n == 0);
        source_heat_free(&h);
        arena_release(&a);
    }
    return fails;
}
