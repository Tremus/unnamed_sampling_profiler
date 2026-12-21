/* dSYM search paths (T4k): validation and normalisation of untrusted paths,
 * list rules, the text form round trip, and tolerance of a hand-edited file. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ui/config_dir.h"
#include "ui/recents.h"

#include "symbols/symbols.h"
#include "ui/sym_paths.h"

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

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
    char tmpl[] = "/tmp/symp_test_XXXXXX";
    char *root = mkdtemp(tmpl);
    if (!root) { fprintf(stderr, "mkdtemp failed\n"); return 1; }
    char *old_home = getenv("HOME") ? strdup(getenv("HOME")) : NULL;
    char *old_xdg = getenv("XDG_CONFIG_HOME") ? strdup(getenv("XDG_CONFIG_HOME")) : NULL;
    setenv("HOME", root, 1);
    unsetenv("XDG_CONFIG_HOME");

    char file[1100], tmp[1120];
    CHECK(ui_config_path(file, sizeof file, SYM_PATHS_FILE));
    snprintf(tmp, sizeof tmp, "%s.tmp", file);
    CHECK(strncmp(file, root, strlen(root)) == 0);

    SymPathList *a = calloc(1, sizeof *a), *b = calloc(1, sizeof *b);
    sym_paths_add(a, "/one/dsyms", NULL, 0);
    sym_paths_add(a, "/two/My Build", NULL, 0);
    CHECK(sym_paths_save(a));
    struct stat st;
    CHECK(stat(file, &st) == 0 && (st.st_mode & 0777) == 0600);
    CHECK(sym_paths_load(b) && b->count == 2 && strcmp(b->items[0], "/one/dsyms") == 0 &&
          strcmp(b->items[1], "/two/My Build") == 0);
    CHECK(access(tmp, F_OK) != 0); /* the temporary was renamed away */

    /* a stale temporary, even a symlink to somewhere else, is replaced, not written through */
    char victim[1100];
    snprintf(victim, sizeof victim, "%s/victim.txt", root);
    FILE *f = fopen(victim, "w");
    fputs("keep", f);
    fclose(f);
    CHECK(symlink(victim, tmp) == 0);
    sym_paths_add(a, "/three", NULL, 0);
    CHECK(sym_paths_save(a));
    char buf[16] = "";
    f = fopen(victim, "r");
    if (f) { size_t n = fread(buf, 1, sizeof buf - 1, f); buf[n] = 0; fclose(f); }
    CHECK(strcmp(buf, "keep") == 0);
    CHECK(sym_paths_load(b) && b->count == 3);
    f = fopen(tmp, "w"); /* a plain stale temporary */
    fputs("junk", f);
    fclose(f);
    CHECK(sym_paths_save(a) && sym_paths_load(b) && b->count == 3);

    /* a symlinked settings file is not followed on read */
    unlink(file);
    CHECK(symlink(victim, file) == 0);
    CHECK(sym_paths_load(b) == false && b->count == 0);
    unlink(file);

    /* a FIFO neither hangs nor loads */
    CHECK(mkfifo(file, 0600) == 0);
    CHECK(sym_paths_load(b) == false);
    unlink(file);

    /* too big: FILE_MAX bytes or more is refused */
    size_t fmax = SYM_PATHS_MAX * (SYM_PATH_LEN + 1u) + 64u;
    char *big = malloc(fmax + 1);
    memset(big, '\n', fmax);
    memcpy(big, "profiler-symbol-paths 1\n", 24);
    f = fopen(file, "w");
    fwrite(big, 1, fmax, f);
    fclose(f);
    CHECK(sym_paths_load(b) == false);
    f = fopen(file, "w");
    fwrite(big, 1, fmax - 1, f);
    fclose(f);
    CHECK(sym_paths_load(b) == true && b->count == 0);
    free(big);

    /* a bad header loads empty, and the next save replaces it */
    f = fopen(file, "w");
    fputs("garbage\n/a\n", f);
    fclose(f);
    CHECK(sym_paths_load(b) == false && b->count == 0);
    CHECK(sym_paths_save(a) && sym_paths_load(b) && b->count == 3);

    /* a symlinked file is replaced by a regular one on save */
    unlink(file);
    CHECK(symlink(victim, file) == 0);
    CHECK(sym_paths_save(a));
    CHECK(lstat(file, &st) == 0 && S_ISREG(st.st_mode));
    CHECK(sym_paths_load(b) && b->count == 3);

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
    char cmd[1200];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", root); /* root is our own mkdtemp name */
    if (system(cmd) != 0) fprintf(stderr, "cleanup of %s failed\n", root);
    if (old_home) setenv("HOME", old_home, 1); else unsetenv("HOME");
    if (old_xdg) setenv("XDG_CONFIG_HOME", old_xdg, 1);
    free(old_home);
    free(old_xdg);
    return failures;
}

int test_sym_paths(void)
{
    int failures = 0;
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

    /* module table words */
    CHECK(strcmp(sym_source_text(SYM_SOURCE_DSYM, SYM_STATE_DONE), "dSYM") == 0);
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
