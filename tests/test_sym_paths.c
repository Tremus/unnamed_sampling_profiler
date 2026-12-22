/* dSYM search paths: validation and normalisation of untrusted paths,
 * list rules, the text form round trip, and tolerance of a hand-edited file. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_file.h"
#include "test_env.h"
#include "ui/config_dir.h"
#include "ui/recents.h"

#include "symbols/symbols.h"
#include "ui/sym_paths.h"

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* Paths of the host's kind, in their normal form. */
#ifdef _WIN32
#define P1 "C:\\one\\dsyms"
#define P2 "C:\\two\\My Build"
#define P3 "C:\\three"
#else
#define P1 "/one/dsyms"
#define P2 "/two/My Build"
#define P3 "/three"
#endif

static SymPathStatus norm(const char *in, char *out)
{
    out[0] = 0;
    return sym_path_normalize(in, out, SYM_PATH_LEN);
}

/* The file side: sym_paths_save/load and ui_config_read/write in a private
 * HOME, so nothing of the user's is touched. */
static int test_files(void)
{
    int failures = 0;
    char root[300];
    if (os_temp_dir("symp_test_", root, sizeof root) != OS_OK) { fprintf(stderr, "no temp directory\n"); return 1; }
    TestEnv saved;
    test_env_private(&saved, root);

    char file[1100], tmp[1120];
    CHECK(ui_config_path(file, sizeof file, SYM_PATHS_FILE));
    snprintf(tmp, sizeof tmp, "%s.tmp", file);
    CHECK(os_path_has_prefix(file, root));

    SymPathList *a = calloc(1, sizeof *a), *b = calloc(1, sizeof *b);
    sym_paths_add(a, P1, NULL, 0);
    sym_paths_add(a, P2, NULL, 0);
    CHECK(sym_paths_save(a));
    OsFileInfo fi;
    CHECK(os_stat(file, true, &fi) == OS_OK && fi.kind == OS_KIND_FILE);
#ifndef _WIN32
    CHECK(test_file_mode(file) == 0600);
#endif
    CHECK(sym_paths_load(b) && b->count == 2 && strcmp(b->items[0], P1) == 0 &&
          strcmp(b->items[1], P2) == 0);
    CHECK(os_stat(tmp, false, &fi) == OS_ERR_NOT_FOUND); /* the temporary was renamed away */

    /* a stale temporary, even a symlink to somewhere else, is replaced, not written through */
    char victim[1100];
    os_path_join(victim, sizeof victim, root, "victim.txt");
    FILE *f = fopen(victim, "wb");
    fputs("keep", f);
    fclose(f);
    bool links = os_symlink(victim, tmp, false) == OS_OK;   /* Windows: only with Developer Mode or the privilege */
    if (!links) fprintf(stderr, "test_sym_paths: no file symlinks here, the link checks are skipped\n");
    sym_paths_add(a, P3, NULL, 0);
    CHECK(sym_paths_save(a));
    char buf[16] = "";
    f = fopen(victim, "r");
    if (f) { size_t n = fread(buf, 1, sizeof buf - 1, f); buf[n] = 0; fclose(f); }
    CHECK(strcmp(buf, "keep") == 0);
    CHECK(sym_paths_load(b) && b->count == 3);
    f = fopen(tmp, "wb"); /* a plain stale temporary */
    fputs("junk", f);
    fclose(f);
    CHECK(sym_paths_save(a) && sym_paths_load(b) && b->count == 3);

    /* a symlinked settings file is not followed on read */
    os_remove_file(file);
    if (os_symlink(victim, file, false) == OS_OK) {
        CHECK(sym_paths_load(b) == false && b->count == 0);
        os_remove_file(file);
    }

#ifndef _WIN32
    /* a FIFO neither hangs nor loads */
    CHECK(test_mkfifo(file));
    CHECK(sym_paths_load(b) == false);
    os_remove_file(file);
#endif

    /* too big: FILE_MAX bytes or more is refused */
    size_t fmax = SYM_PATHS_MAX * (SYM_PATH_LEN + 1u) + 64u;
    char *big = malloc(fmax + 1);
    memset(big, '\n', fmax);
    memcpy(big, "profiler-symbol-paths 1\n", 24);
    f = fopen(file, "wb");
    fwrite(big, 1, fmax, f);
    fclose(f);
    CHECK(sym_paths_load(b) == false);
    f = fopen(file, "wb");
    fwrite(big, 1, fmax - 1, f);
    fclose(f);
    CHECK(sym_paths_load(b) == true && b->count == 0);
    free(big);

    /* a bad header loads empty, and the next save replaces it */
    f = fopen(file, "wb");
    fputs("garbage\n/a\n", f);
    fclose(f);
    CHECK(sym_paths_load(b) == false && b->count == 0);
    CHECK(sym_paths_save(a) && sym_paths_load(b) && b->count == 3);

    /* a symlinked file is replaced by a regular one on save */
    os_remove_file(file);
    if (os_symlink(victim, file, false) == OS_OK) {
        CHECK(sym_paths_save(a));
        CHECK(os_stat(file, false, &fi) == OS_OK && fi.kind == OS_KIND_FILE);
        CHECK(sym_paths_load(b) && b->count == 3);
    }

    /* the other config users share the code: recents */
    RecentList *rl = calloc(1, sizeof *rl), *rl2 = calloc(1, sizeof *rl2);
    LaunchConfig c;
    memset(&c, 0, sizeof c);
    snprintf(c.exe, sizeof c.exe, "/bin/ls");
    snprintf(c.args, sizeof c.args, "-la \"a b\"");
    CHECK(recents_add(rl, &c) && recents_save(rl));
    CHECK(recents_load(rl2) && rl2->count == 1 && strcmp(rl2->items[0].exe, "/bin/ls") == 0);
    CHECK(ui_config_write("layout.txt", "dock1 [*Timeline]"));
    char lb[64] = "";
    CHECK(ui_config_read("layout.txt", lb, sizeof lb) && strcmp(lb, "dock1 [*Timeline]") == 0);
    char lt[8];
    CHECK(ui_config_read("layout.txt", lt, sizeof lt) == false); /* too big for the buffer */
    free(rl);
    free(rl2);
    free(a);
    free(b);

    /* clean up */
    test_env_restore(&saved);
    test_rm_rf(root);
    return failures;
}

#ifdef _WIN32
/* Absolute is a drive or UNC, both separators accepted, stored with '\', compared without case. */
static int test_windows_paths(void)
{
    int failures = 0;
    char o[SYM_PATH_LEN];
    CHECK(norm("C:\\a\\b", o) == SYM_PATH_OK && strcmp(o, "C:\\a\\b") == 0);
    CHECK(norm("C:/a/b", o) == SYM_PATH_OK && strcmp(o, "C:\\a\\b") == 0);
    CHECK(norm("  c:\\\\a//b\\/\\ ", o) == SYM_PATH_OK && strcmp(o, "C:\\a\\b") == 0);
    CHECK(norm("C:\\dir with space\\x.pdb", o) == SYM_PATH_OK && strcmp(o, "C:\\dir with space\\x.pdb") == 0);
    CHECK(norm("C:\\a\\.hidden\\..b\\c.", o) == SYM_PATH_OK && strcmp(o, "C:\\a\\.hidden\\..b\\c.") == 0);
    CHECK(norm("\\\\srv\\share\\sym", o) == SYM_PATH_OK && strcmp(o, "\\\\srv\\share\\sym") == 0);
    CHECK(norm("//srv/share//sym/", o) == SYM_PATH_OK && strcmp(o, "\\\\srv\\share\\sym") == 0);
    CHECK(norm("\\\\?\\C:\\sym", o) == SYM_PATH_OK && strcmp(o, "\\\\?\\C:\\sym") == 0);
    /* \\?\ and \\.\ are looked through: the root rule applies to what follows */
    CHECK(norm("\\\\?\\UNC\\srv\\share", o) == SYM_PATH_ROOT);
    CHECK(norm("//?/unc/srv/share/", o) == SYM_PATH_ROOT);
    CHECK(norm("\\\\?\\UNC\\srv", o) == SYM_PATH_RELATIVE);
    CHECK(norm("\\\\?\\UNC\\srv\\share\\sym", o) == SYM_PATH_OK && strcmp(o, "\\\\?\\UNC\\srv\\share\\sym") == 0);
    CHECK(norm("\\\\?\\C:\\", o) == SYM_PATH_ROOT);
    CHECK(norm("\\\\.\\c:", o) == SYM_PATH_ROOT);
    CHECK(norm("\\\\.\\c:\\sym\\", o) == SYM_PATH_OK && strcmp(o, "\\\\.\\C:\\sym") == 0);
    CHECK(norm("\\\\?\\C:\\a\\..\\b", o) == SYM_PATH_DOTS);
    CHECK(norm("\\\\?\\", o) == SYM_PATH_RELATIVE);
    CHECK(norm("", o) == SYM_PATH_EMPTY);
    CHECK(norm("C:", o) == SYM_PATH_RELATIVE);     /* the current directory of drive C */
    CHECK(norm("C:x\\y", o) == SYM_PATH_RELATIVE);
    CHECK(norm("\\x\\y", o) == SYM_PATH_RELATIVE);   /* the current drive */
    CHECK(norm("/a/b", o) == SYM_PATH_RELATIVE);
    CHECK(norm("rel\\path", o) == SYM_PATH_RELATIVE);
    CHECK(norm("~\\sym", o) == SYM_PATH_RELATIVE);
    CHECK(norm("1:\\a", o) == SYM_PATH_RELATIVE);
    CHECK(norm("\\\\srv", o) == SYM_PATH_RELATIVE);  /* no share */
    CHECK(norm("\\\\srv\\share", o) == SYM_PATH_ROOT);
    CHECK(norm("C:\\", o) == SYM_PATH_ROOT);
    CHECK(norm("C:/", o) == SYM_PATH_ROOT);
    CHECK(norm("C:\\\\\\", o) == SYM_PATH_ROOT);
    CHECK(norm("C:\\a\\..\\b", o) == SYM_PATH_DOTS);
    CHECK(norm("C:\\a/./b", o) == SYM_PATH_DOTS);
    CHECK(norm("C:\\a\\b\\..", o) == SYM_PATH_DOTS);
    CHECK(norm("\\\\srv\\share\\..\\x", o) == SYM_PATH_DOTS);
    CHECK(norm("C:\\a\nb", o) == SYM_PATH_CONTROL);
    CHECK(norm("C:\\a\tb", o) == SYM_PATH_CONTROL);

    SymPathList *l = calloc(1, sizeof *l), *m = calloc(1, sizeof *m);
    char n[SYM_PATH_LEN];
    CHECK(sym_paths_add(l, "d:/Sym/Cache/", n, sizeof n) == SYM_PATH_OK && strcmp(n, "D:\\Sym\\Cache") == 0);
    CHECK(sym_paths_add(l, "D:\\sym\\CACHE", NULL, 0) == SYM_PATH_DUPLICATE);   /* case and separators do not matter */
    CHECK(sym_paths_add(l, "D:\\\\Sym//Cache", NULL, 0) == SYM_PATH_DUPLICATE);
    CHECK(sym_paths_add(l, "\\\\SRV\\Share\\Sym", NULL, 0) == SYM_PATH_OK);
    CHECK(sym_paths_add(l, "\\\\srv\\share\\sym", NULL, 0) == SYM_PATH_DUPLICATE);
    CHECK(sym_paths_add(l, "/rel", NULL, 0) == SYM_PATH_RELATIVE && l->count == 2);
    size_t need = sym_paths_format(l, NULL, 0);
    char *text = malloc(need + 1);
    CHECK(sym_paths_format(l, text, need + 1) == need);
    CHECK(sym_paths_parse(m, text) && m->count == 2 && strcmp(m->items[0], l->items[0]) == 0 &&
          strcmp(m->items[1], l->items[1]) == 0);
    free(text);
    /* a hand-edited file may use '/' and any case; repeats are dropped */
    CHECK(sym_paths_parse(m, "profiler-symbol-paths 1\r\nC:/a/b\r\nc:\\A\\B\r\n/x\r\nC:\\y\\..\\z\r\n\\\\h\\s\\p\r\n") && m->count == 2);
    CHECK(m->count == 2 && strcmp(m->items[0], "C:\\a\\b") == 0 && strcmp(m->items[1], "\\\\h\\s\\p") == 0);
    CHECK(strstr(sym_path_status_text(SYM_PATH_RELATIVE), "C:\\") != NULL);
    free(l);
    free(m);
    return failures;
}
#endif

int test_sym_paths(void)
{
    int failures = 0;

#ifdef _WIN32
    failures += test_windows_paths();
#else
    char o[SYM_PATH_LEN];
    CHECK(norm("/a/b", o) == SYM_PATH_OK && strcmp(o, "/a/b") == 0);
    CHECK(norm("  /a//b/// ", o) == SYM_PATH_OK && strcmp(o, "/a/b") == 0);
    CHECK(norm("/dir with space/x.dSYM", o) == SYM_PATH_OK && strcmp(o, "/dir with space/x.dSYM") == 0);
    CHECK(norm("/a/.hidden/..b/c.", o) == SYM_PATH_OK && strcmp(o, "/a/.hidden/..b/c.") == 0);
    CHECK(norm("", o) == SYM_PATH_EMPTY);
    CHECK(norm("   ", o) == SYM_PATH_EMPTY);
    CHECK(norm("rel/path", o) == SYM_PATH_RELATIVE);
    CHECK(norm("~/dsyms", o) == SYM_PATH_RELATIVE); /* no shell, no expansion */
    CHECK(norm("/", o) == SYM_PATH_ROOT);
    CHECK(norm("///", o) == SYM_PATH_ROOT);
    CHECK(norm("/a/../b", o) == SYM_PATH_DOTS);
    CHECK(norm("/a/./b", o) == SYM_PATH_DOTS);
    CHECK(norm("/a/b/..", o) == SYM_PATH_DOTS);
    CHECK(norm("/a\nb", o) == SYM_PATH_CONTROL);
    CHECK(norm("/a\tb", o) == SYM_PATH_CONTROL);
    CHECK(norm("/a\x1b[31mb", o) == SYM_PATH_CONTROL);
    CHECK(norm("/a\x7f", o) == SYM_PATH_CONTROL);
    CHECK(norm("/a\nb ", o) == SYM_PATH_CONTROL);
    CHECK(norm("/$(rm -rf x);`id`", o) == SYM_PATH_OK); /* text, never a shell */

    char *big = malloc(SYM_PATH_LEN + 8);
    memset(big, 'x', SYM_PATH_LEN + 7);
    big[0] = '/';
    big[SYM_PATH_LEN + 7] = 0;
    CHECK(norm(big, o) == SYM_PATH_TOO_LONG);
    big[SYM_PATH_LEN - 1] = 0; /* longest that fits: SYM_PATH_LEN - 1 bytes */
    CHECK(norm(big, o) == SYM_PATH_OK && strlen(o) == SYM_PATH_LEN - 1);
    free(big);
    CHECK(sym_path_normalize("/a", o, 16) == SYM_PATH_TOO_LONG); /* a small output buffer is refused */

    /* the list */
    SymPathList *l = calloc(1, sizeof *l), *m = calloc(1, sizeof *m);
    char n[SYM_PATH_LEN];
    CHECK(sym_paths_add(l, "/x/dsyms/", n, sizeof n) == SYM_PATH_OK && strcmp(n, "/x/dsyms") == 0);
    CHECK(sym_paths_add(l, "/x//dsyms", NULL, 0) == SYM_PATH_DUPLICATE);
    CHECK(sym_paths_add(l, "/y/My Build", NULL, 0) == SYM_PATH_OK);
    CHECK(sym_paths_add(l, "bad", NULL, 0) == SYM_PATH_RELATIVE && l->count == 2);
    CHECK(sym_paths_remove(l, 5) == false && l->count == 2);
    CHECK(sym_paths_remove(l, 0) && l->count == 1 && strcmp(l->items[0], "/y/My Build") == 0);
    CHECK(sym_paths_add(l, "/x/dsyms", NULL, 0) == SYM_PATH_OK && l->count == 2);
    for (uint32_t i = l->count; i < SYM_PATHS_MAX; i++) {
        snprintf(n, sizeof n, "/p/%u", (unsigned)i);
        CHECK(sym_paths_add(l, n, NULL, 0) == SYM_PATH_OK);
    }
    CHECK(l->count == SYM_PATHS_MAX && sym_paths_add(l, "/one/more", NULL, 0) == SYM_PATH_FULL);

    /* round trip */
    size_t need = sym_paths_format(l, NULL, 0);
    char *text = malloc(need + 1);
    CHECK(sym_paths_format(l, text, need + 1) == need && strlen(text) == need);
    CHECK(sym_paths_parse(m, text));
    CHECK(m->count == l->count);
    for (uint32_t i = 0; i < l->count && i < m->count; i++) CHECK(strcmp(l->items[i], m->items[i]) == 0);
    char tiny[8];
    CHECK(sym_paths_format(l, tiny, sizeof tiny) == need && strlen(tiny) < sizeof tiny); /* truncated, still terminated */
    free(text);

    /* a hand-edited file: bad header, bad lines, repeats and extras are skipped */
    CHECK(sym_paths_parse(m, "not a header\n/a\n") == false && m->count == 0);
    CHECK(sym_paths_parse(m, "") == false);
    CHECK(sym_paths_parse(m, "profiler-symbol-paths 1\n") && m->count == 0);
    CHECK(sym_paths_parse(m, "profiler-symbol-paths 1\r\n/a\r\n\r\nrelative\n/b/../c\n/a/\n  /d  \n/e\x01f\n/g") && m->count == 3);
    CHECK(m->count == 3 && strcmp(m->items[0], "/a") == 0 && strcmp(m->items[1], "/d") == 0 && strcmp(m->items[2], "/g") == 0);
    CHECK(sym_paths_parse(m, "profiler-symbol-paths 2\n/a\n") == false);
    CHECK(sym_paths_parse(m, "profiler-symbol-paths 1x\n/a\n") == false);
    {
        size_t cap = 40u * (SYM_PATH_LEN + 1) + 64;
        char *many = malloc(cap);
        size_t off = (size_t)snprintf(many, cap, "profiler-symbol-paths 1\n");
        for (int i = 0; i < 40; i++) off += (size_t)snprintf(many + off, cap - off, "/dir/%d\n", i);
        CHECK(sym_paths_parse(m, many) && m->count == SYM_PATHS_MAX);
        /* a line longer than a path is skipped, not truncated into another path */
        memset(many, 'y', cap - 1);
        memcpy(many, "profiler-symbol-paths 1\n/", 26);
        many[cap - 1] = 0;
        CHECK(sym_paths_parse(m, many) && m->count == 0);
        free(many);
    }
    free(l);
    free(m);
#endif

    /* module table words */
    CHECK(strcmp(sym_source_text(SYM_SOURCE_DSYM, SYM_STATE_DONE), "dSYM") == 0); /* a macOS source, only named when one is used */
    CHECK(strcmp(sym_source_text(SYM_SOURCE_SYMBOL_TABLE, SYM_STATE_DONE), "Symbol table") == 0);
    CHECK(strcmp(sym_source_text(SYM_SOURCE_FUNCTION_STARTS, SYM_STATE_DONE), "Function starts") == 0);
    CHECK(strcmp(sym_source_text(SYM_SOURCE_NONE, SYM_STATE_DONE), "None") == 0);
    CHECK(strcmp(sym_source_text(SYM_SOURCE_SHARED_CACHE, SYM_STATE_DONE), "Shared cache") == 0);
    CHECK(strcmp(sym_source_text(SYM_SOURCE_DSYM, SYM_STATE_QUEUED), "Queued") == 0);
    CHECK(strcmp(sym_source_text(SYM_SOURCE_DSYM, SYM_STATE_UNREAD), "Not read yet") == 0);
    CHECK(strcmp(sym_source_text(99, SYM_STATE_DONE), "None") == 0);
    failures += test_files();
    return failures;
}
