#include "ui/recents.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include "capture/events.h"
#include "ipc/protocol.h"
#include "ui/bundle.h"
#include "ui/config_dir.h"

#define HEADER "profiler-recents 1"

bool launch_config_equal(const LaunchConfig *a, const LaunchConfig *b)
{
    return strcmp(a->exe, b->exe) == 0 && strcmp(a->args, b->args) == 0 && strcmp(a->cwd, b->cwd) == 0 &&
           strcmp(a->env, b->env) == 0;
}

bool recents_add(RecentList *rl, const LaunchConfig *cfg)
{
    if (!cfg->exe[0]) return false;
    uint32_t at = rl->count;
    for (uint32_t i = 0; i < rl->count; i++)
        if (launch_config_equal(&rl->items[i], cfg)) { at = i; break; }
    if (at == rl->count) {
        if (rl->count < RECENTS_MAX) rl->count++;
        at = rl->count - 1;
    }
    memmove(&rl->items[1], &rl->items[0], at * sizeof rl->items[0]);
    rl->items[0] = *cfg;
    return true;
}

void recents_remove(RecentList *rl, uint32_t index)
{
    if (index >= rl->count) return;
    memmove(&rl->items[index], &rl->items[index + 1], (rl->count - index - 1) * sizeof rl->items[0]);
    rl->count--;
}

void recents_clear(RecentList *rl) { rl->count = 0; }

/* ------------------------------------------------------------------ text */

typedef struct Out {
    char  *buf;
    size_t cap, len;
} Out;

static void out_ch(Out *o, char c)
{
    if (o->len + 1 < o->cap) o->buf[o->len] = c;
    o->len++;
}

static void out_field(Out *o, const char *s)
{
    for (; *s; s++) {
        switch (*s) {
        case '\\': out_ch(o, '\\'); out_ch(o, '\\'); break;
        case '\t': out_ch(o, '\\'); out_ch(o, 't'); break;
        case '\n': out_ch(o, '\\'); out_ch(o, 'n'); break;
        case '\r': out_ch(o, '\\'); out_ch(o, 'r'); break;
        default: out_ch(o, *s);
        }
    }
}

size_t recents_format(const RecentList *rl, char *buf, size_t cap)
{
    Out o = { buf, cap, 0 };
    for (const char *h = HEADER "\n"; *h; h++) out_ch(&o, *h);
    for (uint32_t i = 0; i < rl->count; i++) {
        const LaunchConfig *c = &rl->items[i];
        out_field(&o, c->exe);  out_ch(&o, '\t');
        out_field(&o, c->args); out_ch(&o, '\t');
        out_field(&o, c->cwd);  out_ch(&o, '\t');
        out_field(&o, c->env);  out_ch(&o, '\n');
    }
    if (cap) buf[o.len < cap ? o.len : cap - 1] = 0;
    return o.len;
}

/* Unescape src[0..n) into dst (cap bytes). False when it does not fit. */
static bool unescape(char *dst, size_t cap, const char *src, size_t n)
{
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        char c = src[i];
        if (c == '\\' && i + 1 < n) {
            char d = src[++i];
            c = d == 't' ? '\t' : d == 'n' ? '\n' : d == 'r' ? '\r' : d;
        }
        if (k + 1 >= cap) return false;
        dst[k++] = c;
    }
    dst[k] = 0;
    return true;
}

bool recents_parse(RecentList *rl, const char *text)
{
    rl->count = 0;
    size_t hl = strlen(HEADER);
    if (strncmp(text, HEADER, hl) != 0 || text[hl] != '\n') return false;
    const char *p = text + hl + 1;
    while (*p && rl->count < RECENTS_MAX) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        const char *f[5];
        size_t fl[5];
        int nf = 0;
        const char *s = p;
        for (size_t i = 0; i <= len && nf < 5; i++) {
            if (i == len || p[i] == '\t') {
                f[nf] = s;
                fl[nf] = (size_t)(p + i - s);
                nf++;
                s = p + i + 1;
            }
        }
        LaunchConfig *c = &rl->items[rl->count];
        memset(c, 0, sizeof *c);
        if (nf == 4 && unescape(c->exe, sizeof c->exe, f[0], fl[0]) && c->exe[0] &&
            unescape(c->args, sizeof c->args, f[1], fl[1]) && unescape(c->cwd, sizeof c->cwd, f[2], fl[2]) &&
            unescape(c->env, sizeof c->env, f[3], fl[3]))
            rl->count++;
        p += len;
        if (*p == '\n') p++;
    }
    return true;
}

bool recents_load(RecentList *rl)
{
    rl->count = 0;
    size_t cap = (size_t)RECENTS_MAX * (sizeof(LaunchConfig) * 2 + 8) + 64;
    char *text = malloc(cap);
    if (!text) return false;
    bool ok = ui_config_read(RECENTS_FILE, text, cap) && recents_parse(rl, text);
    free(text);
    return ok;
}

bool recents_save(const RecentList *rl)
{
    size_t need = recents_format(rl, NULL, 0) + 1;
    char *text = malloc(need);
    if (!text) return false;
    recents_format(rl, text, need);
    bool ok = ui_config_write(RECENTS_FILE, text);
    free(text);
    return ok;
}

/* ------------------------------------------------------------- launching */

int launch_split_args(const char *line, char *out, size_t cap)
{
    size_t k = 0;
    int words = 0;
    const char *p = line;
#define PUT(ch) do { if (k + 1 >= cap) return -1; out[k++] = (ch); } while (0)
    for (;;) {
        while (*p == ' ' || *p == '\t' || *p == '\n') p++;
        if (!*p) break;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n') {
            if (*p == '\'') {
                p++;
                while (*p && *p != '\'') PUT(*p++);
                if (!*p) return -1;
                p++;
            } else if (*p == '"') {
                p++;
                while (*p && *p != '"') {
                    if (*p == '\\' && (p[1] == '"' || p[1] == '\\')) p++;
                    PUT(*p++);
                }
                if (!*p) return -1;
                p++;
            } else {
                if (*p == '\\' && p[1]) p++;
                PUT(*p++);
            }
        }
        PUT(0);
        words++;
    }
#undef PUT
    return words;
}

typedef struct Buf {
    char  *p;
    size_t len, cap;
    bool   bad;
} Buf;

static void buf_add(Buf *b, const char *s, size_t n)
{
    if (b->bad) return;
    if (b->len + n > b->cap) {
        size_t nc = b->cap ? b->cap : 256;
        while (nc < b->len + n) nc *= 2;
        char *np = realloc(b->p, nc);
        if (!np) { b->bad = true; return; }
        b->p = np;
        b->cap = nc;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
}

static void buf_str(Buf *b, const char *s) { buf_add(b, s, strlen(s) + 1); }

static void set_err(char *err, size_t cap, const char *msg)
{
    if (cap) snprintf(err, cap, "%s", msg);
}

/* True when a line of the config's env text sets `name`. */
static bool env_overridden(const char *text, const char *name, size_t nl)
{
    const char *e = text;
    while (*e) {
        const char *eol = strchr(e, '\n');
        size_t len = eol ? (size_t)(eol - e) : strlen(e);
        if (len > nl && e[nl] == '=' && strncmp(e, name, nl) == 0) return true;
        e += eol ? len + 1 : len;
    }
    return false;
}

bool launch_resolve_exe(LaunchConfig *cfg, char *err, size_t err_cap)
{
    if (!cfg->exe[0]) { set_err(err, err_cap, "Choose an executable first."); return false; }
    if (bundle_is_app(cfg->exe)) { /* an application bundle: its own executable, run from the bundle's directory */
        char exe[LAUNCH_EXE_MAX], dir[LAUNCH_EXE_MAX];
        if (!bundle_resolve(cfg->exe, exe, sizeof exe, dir, sizeof dir, err, err_cap)) return false;
        memcpy(cfg->exe, exe, strlen(exe) + 1);
        if (!cfg->cwd[0]) memcpy(cfg->cwd, dir, strlen(dir) + 1);
        return true;
    }
    char real[PATH_MAX];
    if (!realpath(cfg->exe, real)) { set_err(err, err_cap, "No such executable. Give a path (the helper does not search PATH)."); return false; }
    struct stat st;
    if (stat(real, &st) != 0 || !S_ISREG(st.st_mode) || access(real, X_OK) != 0) {
        set_err(err, err_cap, "That is not an executable file.");
        return false;
    }
    if (strlen(real) >= sizeof cfg->exe) { set_err(err, err_cap, "The executable path is too long."); return false; }
    memcpy(cfg->exe, real, strlen(real) + 1);
    return true;
}

void *launch_build_command(const LaunchConfig *cfg, uint32_t seq, uint32_t rate_hz, uint32_t flags,
                           char *const *environ_in, char *err, size_t err_cap)
{
    if (!cfg->exe[0]) { set_err(err, err_cap, "Choose an executable first."); return NULL; }
    if (cfg->exe[0] != '/') { set_err(err, err_cap, "The executable path must be absolute."); return NULL; }
    static char words[LAUNCH_ARGS_LEN + 8];
    int nargs = launch_split_args(cfg->args, words, sizeof words);
    if (nargs < 0) { set_err(err, err_cap, "The arguments have an unclosed quote."); return NULL; }

    char cwd[LAUNCH_EXE_MAX];
    if (cfg->cwd[0]) snprintf(cwd, sizeof cwd, "%s", cfg->cwd);
    else if (!getcwd(cwd, sizeof cwd)) { set_err(err, err_cap, "Cannot find a working directory."); return NULL; }

    Buf b = { 0 };
    buf_str(&b, cfg->exe);
    buf_str(&b, cwd);
    buf_str(&b, cfg->exe); /* argv[0] */
    const char *w = words;
    for (int i = 0; i < nargs; i++) { buf_str(&b, w); w += strlen(w) + 1; }
    uint32_t argc = 1 + (uint32_t)nargs;

    /* the user's lines first, then the inherited entries they do not override */
    uint32_t envc = 0;
    const char *e = cfg->env;
    while (*e) {
        const char *eol = strchr(e, '\n');
        size_t len = eol ? (size_t)(eol - e) : strlen(e);
        if (len && e[len - 1] == '\r') len--;
        if (len) {
            const char *eq = memchr(e, '=', len);
            if (!eq || eq == e) { free(b.p); set_err(err, err_cap, "Each environment line must be NAME=value."); return NULL; }
            buf_add(&b, e, len);
            buf_add(&b, "", 1);
            envc++;
        }
        e += eol ? (size_t)(eol - e) + 1 : strlen(e);
    }
    for (char *const *ie = environ_in; ie && *ie && envc < LAUNCH_ENV_MAX; ie++) {
        const char *eq = strchr(*ie, '=');
        if (!eq || eq == *ie) continue;
        if (env_overridden(cfg->env, *ie, (size_t)(eq - *ie))) continue;
        buf_str(&b, *ie);
        envc++;
    }
    if (b.bad || argc > LAUNCH_ARGS_MAX) { free(b.p); set_err(err, err_cap, "Out of memory or too many arguments."); return NULL; }

    size_t size = RECORD_PAD(sizeof(CmdLaunch) + b.len);
    if (size > RECORD_SIZE_MAX) { free(b.p); set_err(err, err_cap, "The launch configuration is too large."); return NULL; }
    CmdLaunch *m = calloc(1, size);
    if (!m) { free(b.p); set_err(err, err_cap, "Out of memory."); return NULL; }
    m->h.type = CMD_LAUNCH;
    m->h.size = (uint32_t)size;
    m->seq = seq;
    m->rate_hz = rate_hz;
    m->flags = flags;
    m->argc = argc;
    m->envc = envc;
    m->strings_len = (uint32_t)b.len;
    memcpy(m->strings, b.p, b.len);
    free(b.p);
    return m;
}
