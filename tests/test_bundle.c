/* Application bundle resolver (T4n): the fixture bundle tests/fixtures/Example.app, bundles made in a
 * temporary directory (name differing from CFBundleExecutable, missing parts, links, path caps), and the
 * Info.plist as untrusted input (XML tricks, binary property lists, truncation, size). */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ui/bundle.h"
#include "ui/recents.h"

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static int failures;
static char g_root[PATH_MAX];
static char *g_made[256];
static int g_nmade;

static char *path_of(const char *rel)
{
    char *p = malloc(strlen(g_root) + strlen(rel) + 2);
    sprintf(p, "%s/%s", g_root, rel);
    return p;
}

static void note(char *p) { if (g_nmade < 256) g_made[g_nmade++] = p; else free(p); }

static void mk(const char *rel) { char *p = path_of(rel); mkdir(p, 0755); note(p); }

static void wr(const char *rel, const void *data, size_t n, mode_t mode)
{
    char *p = path_of(rel);
    FILE *f = fopen(p, "wb");
    if (f) { fwrite(data, 1, n, f); fclose(f); }
    chmod(p, mode);
    note(p);
}

static void wr_s(const char *rel, const char *text, mode_t mode) { wr(rel, text, strlen(text), mode); }

static void link_to(const char *rel, const char *target)
{
    char *p = path_of(rel);
    symlink(target, p);
    note(p);
}

static char *plist_with(const char *exe_entry)
{
    char *s = malloc(strlen(exe_entry) + 400);
    sprintf(s, "<?xml version=\"1.0\"?>\n<plist version=\"1.0\"><dict><key>CFBundleName</key><string>x</string>%s</dict></plist>", exe_entry);
    return s;
}

/* A bundle B.app in the root whose plist is `plist` and whose executable (if any) is Contents/MacOS/<exe_name>. */
static void bundle(const char *name, const char *plist, const char *exe_name, mode_t exe_mode)
{
    char rel[300];
    snprintf(rel, sizeof rel, "%s", name); mk(rel);
    snprintf(rel, sizeof rel, "%s/Contents", name); mk(rel);
    snprintf(rel, sizeof rel, "%s/Contents/MacOS", name); mk(rel);
    if (plist) { snprintf(rel, sizeof rel, "%s/Contents/Info.plist", name); wr_s(rel, plist, 0644); }
    if (exe_name) { snprintf(rel, sizeof rel, "%s/Contents/MacOS/%s", name, exe_name); wr_s(rel, "#!/bin/sh\n", exe_mode); }
}

static bool plist_name(const char *text, char *out, size_t cap)
{
    return bundle_plist_executable((const unsigned char *)text, strlen(text), out, cap);
}

/* Binary property list: top dict {CFBundleName: "x", <key>: <value>} with ASCII strings. */
static size_t make_bplist(unsigned char *out, const char *key, const char *val)
{
    size_t n = 0;
    memcpy(out, "bplist00", 8); n = 8;
    size_t off[8];
    const char *strs[4] = { "CFBundleName", "x", key, val };
    off[0] = n; out[n++] = 0xD2; out[n++] = 1; out[n++] = 3; out[n++] = 2; out[n++] = 4; /* object 0: dict of 2 */
    for (int i = 0; i < 4; i++) {
        off[i + 1] = n;
        size_t l = strlen(strs[i]);
        if (l < 15) out[n++] = (unsigned char)(0x50 | l);
        else { out[n++] = 0x5F; out[n++] = 0x10; out[n++] = (unsigned char)l; } /* length in a following one byte int */
        memcpy(out + n, strs[i], l); n += l;
    }
    size_t table = n;
    for (int i = 0; i < 5; i++) out[n++] = (unsigned char)off[i];
    memset(out + n, 0, 32);
    out[n + 6] = 1; out[n + 7] = 1; out[n + 15] = 5; out[n + 23] = 0; out[n + 31] = (unsigned char)table;
    return n + 32;
}

int test_bundle(void)
{
    failures = 0;
    snprintf(g_root, sizeof g_root, "/tmp/prof_bundle_XXXXXX");
    if (!mkdtemp(g_root)) { fprintf(stderr, "test_bundle: no temp directory\n"); return 1; }
    char exe[PATH_MAX], dir[PATH_MAX], err[200];

    /* the fixture bundle, a stand-in app bundle */
    {
        char fx[PATH_MAX];
        snprintf(fx, sizeof fx, "%s/Example.app", BUNDLE_FIXTURE_DIR);
        char real[PATH_MAX], want[PATH_MAX], wantdir[PATH_MAX];
        CHECK(realpath(fx, real) != NULL);
        snprintf(want, sizeof want, "%s/Contents/MacOS/Example", real);
        CHECK(bundle_is_app(fx));
        CHECK(bundle_resolve(fx, exe, sizeof exe, dir, sizeof dir, err, sizeof err));
        CHECK(strcmp(exe, want) == 0);
        CHECK(strlen(exe) > 22 && strcmp(exe + strlen(exe) - 22, "Contents/MacOS/Example") == 0);
        snprintf(wantdir, sizeof wantdir, "%s", real);
        *strrchr(wantdir, '/') = 0;
        CHECK(strcmp(dir, wantdir) == 0);
        char slashed[PATH_MAX + 4];
        snprintf(slashed, sizeof slashed, "%s//", fx);
        CHECK(bundle_resolve(slashed, exe, sizeof exe, NULL, 0, err, sizeof err) && strcmp(exe, want) == 0);

        /* launch_resolve_exe: the executable, the default working directory, an explicit one kept */
        LaunchConfig c;
        memset(&c, 0, sizeof c);
        snprintf(c.exe, sizeof c.exe, "%s", fx);
        CHECK(launch_resolve_exe(&c, err, sizeof err));
        CHECK(strcmp(c.exe, want) == 0 && strcmp(c.cwd, wantdir) == 0);
        memset(&c, 0, sizeof c);
        snprintf(c.exe, sizeof c.exe, "%s", fx);
        snprintf(c.cwd, sizeof c.cwd, "/tmp");
        CHECK(launch_resolve_exe(&c, err, sizeof err) && strcmp(c.cwd, "/tmp") == 0);
    }

    /* executable name differs from the bundle name */
    bundle("Foo.app", "<?xml version=\"1.0\"?><plist><dict><key>CFBundleExecutable</key><string>Runner</string></dict></plist>", "Runner", 0755);
    {
        char *p = path_of("Foo.app");
        CHECK(bundle_resolve(p, exe, sizeof exe, dir, sizeof dir, err, sizeof err));
        CHECK(strstr(exe, "Foo.app/Contents/MacOS/Runner") != NULL);
        CHECK(strlen(dir) > 0 && strstr(dir, "prof_bundle_") != NULL && strstr(dir, "Foo.app") == NULL);
        free(p);
    }

    /* missing Info.plist, missing executable, not executable, a plain file or folder */
    bundle("NoPlist.app", NULL, "NoPlist", 0755);
    bundle("NoExe.app", "<plist><dict><key>CFBundleExecutable</key><string>Ghost</string></dict></plist>", NULL, 0755);
    bundle("NotX.app", "<plist><dict><key>CFBundleExecutable</key><string>Plain</string></dict></plist>", "Plain", 0644);
    mk("Dir.app");
    wr_s("file.app", "x", 0755);
    mk("Plain");
    const char *bad[] = { "NoPlist.app", "NoExe.app", "NotX.app", "Dir.app", "file.app", "Plain", "Missing.app" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char *p = path_of(bad[i]);
        exe[0] = 'k';
        err[0] = 0;
        CHECK(!bundle_resolve(p, exe, sizeof exe, dir, sizeof dir, err, sizeof err));
        CHECK(exe[0] == 'k' && err[0] != 0);
        free(p);
    }
    {
        char *p = path_of("NoPlist.app");
        CHECK(!bundle_resolve(p, exe, sizeof exe, NULL, 0, err, sizeof err) && strstr(err, "Info.plist"));
        free(p);
        p = path_of("Plain");
        CHECK(!bundle_is_app(p));
        free(p);
        p = path_of("file.app");
        CHECK(!bundle_is_app(p));
        free(p);
        CHECK(!bundle_is_app("") && !bundle_is_app(NULL));
    }

    /* symlinks: the bundle path, and the executable inside */
    link_to("Link.app", "Foo.app");
    {
        char *p = path_of("Link.app"), *q = path_of("Foo.app");
        char e1[PATH_MAX], e2[PATH_MAX];
        CHECK(bundle_is_app(p));
        CHECK(bundle_resolve(p, e1, sizeof e1, NULL, 0, err, sizeof err));
        CHECK(bundle_resolve(q, e2, sizeof e2, NULL, 0, err, sizeof err));
        CHECK(strcmp(e1, e2) == 0);
        free(p); free(q);
    }
    bundle("ExeLink.app", "<plist><dict><key>CFBundleExecutable</key><string>Lnk</string></dict></plist>", NULL, 0755);
    wr_s("real_tool", "#!/bin/sh\n", 0755);
    link_to("ExeLink.app/Contents/MacOS/Lnk", "../../../real_tool");
    {
        char *p = path_of("ExeLink.app");
        CHECK(bundle_resolve(p, exe, sizeof exe, NULL, 0, err, sizeof err) && strstr(exe, "/Contents/MacOS/Lnk"));
        free(p);
    }
    bundle("DeadLink.app", "<plist><dict><key>CFBundleExecutable</key><string>Dead</string></dict></plist>", NULL, 0755);
    link_to("DeadLink.app/Contents/MacOS/Dead", "/nonexistent/x");
    {
        char *p = path_of("DeadLink.app");
        CHECK(!bundle_resolve(p, exe, sizeof exe, NULL, 0, err, sizeof err));
        free(p);
    }

    /* path caps */
    {
        char *p = path_of("Foo.app");
        char tiny[8];
        CHECK(!bundle_resolve(p, tiny, sizeof tiny, NULL, 0, err, sizeof err));
        CHECK(!bundle_resolve(p, NULL, 0, tiny, sizeof tiny, err, sizeof err));
        CHECK(bundle_resolve(p, NULL, 0, NULL, 0, NULL, 0)); /* nothing asked for, NULL err */
        free(p);
        static char longp[PATH_MAX * 2];
        memset(longp, 'a', sizeof longp - 1);
        memcpy(longp + sizeof longp - 5, ".app", 5);
        CHECK(!bundle_resolve(longp, exe, sizeof exe, dir, sizeof dir, err, sizeof err));
        CHECK(!bundle_is_app(longp));
        static char deep[PATH_MAX + 64];
        snprintf(deep, sizeof deep, "%s/", g_root);
        size_t l = strlen(deep);
        memset(deep + l, 'd', 300);
        strcpy(deep + l + 300, ".app");
        CHECK(!bundle_resolve(deep, exe, sizeof exe, dir, sizeof dir, err, sizeof err));
    }

    /* the plist as untrusted input: names that would leave Contents/MacOS */
    {
        char name[300];
        const char *evil[] = { "../../evil", "a/b", "..", ".", "", "/bin/sh", "x\ny" };
        for (size_t i = 0; i < sizeof evil / sizeof evil[0]; i++) {
            char entry[200], *pl;
            snprintf(entry, sizeof entry, "<key>CFBundleExecutable</key><string>%s</string>", evil[i]);
            pl = plist_with(entry);
            CHECK(!plist_name(pl, name, sizeof name));
            free(pl);
        }
        char *pl = plist_with("<key>CFBundleExecutable</key><string>Good</string>");
        CHECK(plist_name(pl, name, sizeof name) && strcmp(name, "Good") == 0);
        CHECK(!plist_name(pl, name, 4)); /* does not fit */
        free(pl);
        /* the key only counts at the top level, not in a nested dict or an array, nor in a comment */
        CHECK(!plist_name("<plist><dict><key>Other</key><dict><key>CFBundleExecutable</key><string>Deep</string></dict></dict></plist>", name, sizeof name));
        CHECK(!plist_name("<plist><dict><key>L</key><array><string>CFBundleExecutable</string><string>x</string></array></dict></plist>", name, sizeof name));
        CHECK(!plist_name("<plist><dict><!-- <key>CFBundleExecutable</key><string>Hidden</string> --></dict></plist>", name, sizeof name));
        CHECK(plist_name("<plist><dict><!-- c --><key>A</key><dict><key>B</key><string>x</string></dict><key>CFBundleExecutable</key><string>After</string></dict></plist>", name, sizeof name) && !strcmp(name, "After"));
        CHECK(plist_name("<plist><dict><key>A</key><array><dict/></array><key>CFBundleExecutable</key><string>Arr</string></dict></plist>", name, sizeof name) && !strcmp(name, "Arr"));
        /* the value must be a string */
        CHECK(!plist_name("<plist><dict><key>CFBundleExecutable</key><integer>5</integer></dict></plist>", name, sizeof name));
        CHECK(!plist_name("<plist><dict><key>CFBundleExecutable</key><dict><key>x</key><string>Y</string></dict></dict></plist>", name, sizeof name));
        CHECK(!plist_name("<plist><dict><key>CFBundleExecutable</key><string/></dict></plist>", name, sizeof name));
        /* entities, and the first key wins its own value */
        CHECK(plist_name("<plist><dict><key>CFBundleExecutable</key><string>A&amp;B</string></dict></plist>", name, sizeof name) && !strcmp(name, "A&B"));
        /* truncated or broken XML */
        CHECK(!plist_name("<plist><dict><key>CFBundleExecutable</key><string>Cut", name, sizeof name));
        CHECK(!plist_name("<plist><dict><key>CFBundleExecutable", name, sizeof name));
        CHECK(!plist_name("<plist></dict></dict><key>CFBundleExecutable</key><string>X</string>", name, sizeof name));
        CHECK(!plist_name("", name, sizeof name));
        CHECK(!plist_name("not a plist at all", name, sizeof name));
        /* an over long name */
        char *big = malloc(2000 + 100);
        strcpy(big, "<plist><dict><key>CFBundleExecutable</key><string>");
        memset(big + strlen(big), 'n', 1000);
        strcpy(big + strlen(big), "</string></dict></plist>");
        CHECK(!plist_name(big, name, sizeof name));
        free(big);
    }

    /* binary property lists */
    {
        unsigned char b[256];
        char name[64];
        size_t n = make_bplist(b, "CFBundleExecutable", "Binary");
        CHECK(bundle_plist_executable(b, n, name, sizeof name) && !strcmp(name, "Binary"));
        n = make_bplist(b, "CFBundleExecutable", "../up");
        CHECK(!bundle_plist_executable(b, n, name, sizeof name));
        n = make_bplist(b, "CFBundleExecutabl", "Binary");
        CHECK(!bundle_plist_executable(b, n, name, sizeof name));
        n = make_bplist(b, "CFBundleExecutable", "Binary");
        /* every truncation and every single byte change must be survived (and the unchanged copy found) */
        for (size_t cut = 0; cut < n; cut++) {
            if (cut >= 8) { CHECK(!bundle_plist_executable(b, cut, name, sizeof name) || cut == n); }
            else (void)bundle_plist_executable(b, cut, name, sizeof name);
        }
        unsigned char m[256];
        for (size_t i = 0; i < n; i++)
            for (int v = 0; v < 256; v += 51) {
                memcpy(m, b, n);
                m[i] = (unsigned char)v;
                (void)bundle_plist_executable(m, n, name, sizeof name);
            }
        /* huge counts and offsets in the trailer */
        memcpy(m, b, n);
        memset(m + n - 32 + 8, 0xff, 24);
        CHECK(!bundle_plist_executable(m, n, name, sizeof name));
        /* a binary plist in a real bundle */
        bundle("Bin.app", NULL, "Binary", 0755);
        char *pp = path_of("Bin.app/Contents/Info.plist");
        FILE *f = fopen(pp, "wb");
        if (f) { fwrite(b, 1, n, f); fclose(f); }
        note(pp);
        char *bp = path_of("Bin.app");
        CHECK(bundle_resolve(bp, exe, sizeof exe, NULL, 0, err, sizeof err) && strstr(exe, "Contents/MacOS/Binary"));
        free(bp);
    }

    /* an Info.plist over the size cap, one that is a directory, one that is a fifo-like non-file */
    {
        bundle("Huge.app", NULL, "Huge", 0755);
        size_t big = ((size_t)1 << 20) + 1000;
        char *buf = malloc(big);
        memset(buf, ' ', big);
        const char *head = "<plist><dict><key>CFBundleExecutable</key><string>Huge</string></dict></plist>";
        memcpy(buf, head, strlen(head));
        wr("Huge.app/Contents/Info.plist", buf, big, 0644);
        free(buf);
        char *p = path_of("Huge.app");
        CHECK(!bundle_resolve(p, exe, sizeof exe, NULL, 0, err, sizeof err) && strstr(err, "large"));
        free(p);
        bundle("PlistDir.app", NULL, "x", 0755);
        mk("PlistDir.app/Contents/Info.plist");
        p = path_of("PlistDir.app");
        CHECK(!bundle_resolve(p, exe, sizeof exe, NULL, 0, err, sizeof err));
        free(p);
        bundle("Empty.app", "", "x", 0755);
        p = path_of("Empty.app");
        CHECK(!bundle_resolve(p, exe, sizeof exe, NULL, 0, err, sizeof err));
        free(p);
    }

    /* the temporary tree, deepest first */
    for (int i = g_nmade - 1; i >= 0; i--) {
        struct stat st;
        if (lstat(g_made[i], &st) == 0) { if (S_ISDIR(st.st_mode)) rmdir(g_made[i]); else unlink(g_made[i]); }
        free(g_made[i]);
    }
    rmdir(g_root);
    return failures;
}
