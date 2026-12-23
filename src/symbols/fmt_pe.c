/* The PE image format (image_format.h): pe.c for the image, pdb.c for its PDB, behind
 * the resolver's format interface. No Windows API: it builds on any host, the resolver registers
 * it on Windows only.
 *
 * Identity. A module's id is (TimeDateStamp, SizeOfImage), IMG_ID_PE. Its debug key is the CodeView
 * record's GUID and age, IMG_ID_PDB; its debug name the PDB path as the linker wrote it. A PDB is used
 * only when both GUID and age equal the key: the info stream is read first (pdb_read_key), so a
 * candidate of another build or age costs a few small reads and is never opened whole.
 *
 * Where a PDB is looked for (find_debug), in order: the CodeView path when it is a drive-letter path
 * (a UNC path in an image must not make us open a network connection), the PDB's file name next to the
 * image, the search-path index (every .pdb directly under a search path), the symbol-store layout
 * <dir>\<name>.pdb\<GUID><age>\<name>.pdb under each search path, then the same under the local
 * directories of _NT_SYMBOL_PATH (srv*cache*url, cache*dir, plain directories; URLs are skipped). After
 * a search-path change (binary_path NULL) only the search paths are looked at.
 *
 * Names. With a PDB: its procedures (publics where none covers), then the image's exports and .pdata
 * starts that the PDB does not cover. Without: exports (names as written, no demangling), then .pdata
 * starts, named module+0x<start>. A function's size is its PDB size or its .pdata extent when it has
 * one; others get the distance to the next start, capped by the section end (img_funcs_finish). Only
 * the .pdata entry that owns a function gives a function; a chained piece elsewhere (a cold part) is
 * not a function of its own, so an address in it gets no function unless the PDB covers it.
 *
 * State. None: create returns an empty block (the interface wants a private state per format). A
 * module's own data (its exports, for export_find) is PeData in the tables' arena as fmt_data.
 * Threads follow image_format.h. */
#include "symbols/image_format.h"
#include "symbols/fmt_pe.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_file.h"
#include "base/os_path.h"
#include "base/os_proc.h"
#include "base/os_thread.h"
#include "symbols/pdb.h"
#include "symbols/pe.h"

#define PATH_CAP     4096
#define SEC_EXEC     0x20000000u    /* IMAGE_SCN_MEM_EXECUTE */
#define PE_DLL       0x2000u        /* COFF characteristics: a DLL */
#define MAX_PDB_DIR  65536          /* directory entries looked at per search path */
#define ENV_CAP      8192

typedef struct { uint32_t unused; } PeState;

/* One named export, in the tables' arena. */
typedef struct {
    const char *name;        uint32_t name_len;
    uint32_t    kind;        /* ImgExportKind */
    uint32_t    rva;
    const char *fwd_lib;     uint32_t fwd_lib_len;
    const char *fwd_name;    uint32_t fwd_name_len;
} PeExp;

typedef struct {
    PeExp   *e;              /* sorted by name */
    uint32_t n;
} PeData;

/* ------------------------------------------------------------- identity */

static uint32_t fpe_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static ImgId pe_id(const Pe *p)
{
    ImgId id;
    memset(&id, 0, sizeof id);
    id.kind = IMG_ID_PE;
    id.len = 8;
    wr32(id.b, p->timestamp);
    wr32(id.b + 4, p->size_of_image);
    return id;
}

static ImgId pdb_key(const uint8_t guid[16], uint32_t age)
{
    ImgId id;
    memset(&id, 0, sizeof id);
    id.kind = IMG_ID_PDB;
    id.len = 20;
    memcpy(id.b, guid, 16);
    wr32(id.b + 16, age);
    return id;
}

static const char *fpe_intern(const ImgCtx *c, const char *s, size_t len) { return c->intern(c->user, s, len); }

static const char *set_error(const ImgCtx *c, const char *a, const char *b)
{
    char buf[512];
    if (a && b) snprintf(buf, sizeof buf, "%s; %s", a, b);
    else snprintf(buf, sizeof buf, "%s", a ? a : b ? b : "");
    return fpe_intern(c, buf, strlen(buf));
}

static bool p_probe(const uint8_t *h, size_t n)
{
    return n >= 2 && h[0] == 'M' && h[1] == 'Z';
}

static bool p_read_identity(void *st, const char *path, ImgId *id, ImgId *debug_key)
{
    (void)st;
    Arena a;
    if (!arena_init(&a, (size_t)64 << 20)) return false;
    Pe pe;
    PeError e = pe_open(&pe, path, &a);
    if (e == PE_OK) {
        *id = pe_id(&pe);
        memset(debug_key, 0, sizeof *debug_key);
        if (pe.has_codeview) *debug_key = pdb_key(pe.guid, pe.age);
        pe_close(&pe);
    }
    arena_release(&a);
    return e == PE_OK;
}

/* ------------------------------------------------------------ debug info */

static int pdb_lookup_cb(const void *dbg, uint64_t offset, ImgFrame *out, int cap, bool *truncated)
{
    PdbFrame f[IMG_MAX_FRAMES];
    if (offset > UINT32_MAX) return 0;
    if (cap > (int)IMG_MAX_FRAMES) cap = (int)IMG_MAX_FRAMES;
    int n = pdb_lookup(dbg, (uint32_t)offset, f, cap, truncated);
    for (int i = 0; i < n; i++) {
        out[i].name = f[i].name;
        out[i].file = f[i].file;
        out[i].line = f[i].line;
        out[i].column = 0;
        out[i].decl_file = f[i].decl_file;
        out[i].decl_line = f[i].decl_line;
        out[i].func_start = f[i].func_rva;
        out[i].inlined = f[i].inlined;
    }
    return n;
}

static void pdb_close_cb(void *dbg) { pdb_close(dbg); }

static const ImgDebugOps g_pdb_ops = { pdb_lookup_cb, pdb_close_cb };

/* Every string a lookup returns must be interned (the resolver reads its length from the fpe_intern
 * header), so the Pdb's pointers are replaced by the interned copies. A site with no name gets
 * "<inlined 0x<ipi id>>": distinct inlinees stay distinct functions. False when out of memory. */
static bool intern_pdb(const ImgCtx *ctx, Pdb *p)
{
    for (uint32_t i = 0; i < p->nfuncs; i++) {
        const char *s = fpe_intern(ctx, p->funcs[i].name, strlen(p->funcs[i].name));
        if (!s) return false;
        p->funcs[i].name = s;
    }
    for (uint32_t i = 0; i < p->nfiles; i++) {
        if (!p->files[i]) continue;
        const char *s = fpe_intern(ctx, p->files[i], strlen(p->files[i]));
        if (!s) return false;
        p->files[i] = s;
    }
    for (uint32_t i = 0; i < p->nsites; i++) {
        PdbSite *s = &p->sites[i];
        char buf[32];
        const char *nm = s->name;
        size_t len;
        if (nm) {
            len = strlen(nm);
        } else {
            len = (size_t)snprintf(buf, sizeof buf, "<inlined 0x%x>", (unsigned)s->inlinee);
            nm = buf;
        }
        s->name = fpe_intern(ctx, nm, len);
        if (!s->name) return false;
    }
    return true;
}

/* ------------------------------------------------------- finding a PDB */

static bool ci_equal(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
    return true;
}

/* s (n bytes) equals the NUL-terminated lit, ignoring ASCII case. */
static bool ci_is(const char *s, size_t n, const char *lit)
{
    return strlen(lit) == n && ci_equal(s, lit, n);
}

static bool drive_absolute(const char *p)
{
    return isalpha((unsigned char)p[0]) && p[1] == ':' && (p[2] == '\\' || p[2] == '/');
}

/* The info stream's GUID and age equal key. */
static bool key_ok(const char *path, const ImgId *key)
{
    uint8_t g[16];
    uint32_t age;
    if (pdb_read_key(path, g, &age) != PDB_OK) return false;
    return age == fpe_rd32(key->b + 16) && memcmp(g, key->b, 16) == 0;
}

static bool try_path(const char *path, const ImgId *key, char *out, size_t cap)
{
    size_t n = strlen(path);
    if (n >= cap || !key_ok(path, key)) return false;
    memcpy(out, path, n + 1);
    return true;
}

/* "<GUID><age>" as a symbol store names the directory: the GUID in text order, upper case, the age in
 * hex without leading zeros. */
static void store_dir_name(const ImgId *key, char *out, size_t cap)
{
    static const char hx[] = "0123456789ABCDEF";
    static const int order[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
    char g[33];
    for (int i = 0; i < 16; i++) {
        g[2 * i] = hx[key->b[order[i]] >> 4];
        g[2 * i + 1] = hx[key->b[order[i]] & 15];
    }
    g[32] = 0;
    snprintf(out, cap, "%s%X", g, (unsigned)fpe_rd32(key->b + 16));
}

static bool join3(char *out, size_t cap, const char *dir, const char *a, const char *b, const char *c)
{
    size_t n = strlen(dir);
    while (n && os_path_is_sep(dir[n - 1])) n--;
    int w = snprintf(out, cap, "%.*s%s%s%s%s%s%s", (int)n, dir, OS_PATH_SEP_STR, a, b ? OS_PATH_SEP_STR : "", b ? b : "",
                     c ? OS_PATH_SEP_STR : "", c ? c : "");
    return w > 0 && (size_t)w < cap;
}

/* In one directory: the PDB by its file name, then the symbol-store layout. */
static bool try_dir(const char *dir, const char *base, const ImgId *key, char *out, size_t cap)
{
    char p[PATH_CAP], hex[48];
    if (join3(p, sizeof p, dir, base, NULL, NULL) && try_path(p, key, out, cap)) return true;
    store_dir_name(key, hex, sizeof hex);
    return join3(p, sizeof p, dir, base, hex, base) && try_path(p, key, out, cap);
}

static bool is_url(const char *s, size_t n)
{
    return (n >= 7 && ci_equal(s, "http://", 7)) || (n >= 8 && ci_equal(s, "https://", 8));
}

/* The local directories of _NT_SYMBOL_PATH. */
static bool try_nt_symbol_path(const ImgId *key, const char *base, char *out, size_t cap)
{
    char env[ENV_CAP];
    if (os_getenv("_NT_SYMBOL_PATH", env, sizeof env) != OS_OK) return false;
    for (char *ent = env, *next; ent && *ent; ent = next) {
        char *semi = strchr(ent, ';');
        next = semi ? semi + 1 : NULL;
        if (semi) *semi = 0;
        if (!strchr(ent, '*')) {
            if (drive_absolute(ent) && try_dir(ent, base, key, out, cap)) return true;
            continue;
        }
        int tok = 0;
        for (char *t = ent, *tn; t; t = tn, tok++) {
            char *star = strchr(t, '*');
            tn = star ? star + 1 : NULL;
            if (star) *star = 0;
            size_t tl = strlen(t);
            if (tok == 0 && (ci_is(t, tl, "srv") || ci_is(t, tl, "symsrv") || ci_is(t, tl, "cache"))) continue;
            if (ci_is(t, tl, "symsrv.dll") || is_url(t, tl) || !drive_absolute(t)) continue;
            if (try_dir(t, base, key, out, cap)) return true;
        }
    }
    return false;
}

static bool p_find_debug(void *st, const ImgCtx *ctx, const char *binary_path, const ImgId *key,
                         const char *debug_name, char *out, size_t cap, const char **sp)
{
    (void)st;
    *sp = NULL;
    if (!key || key->kind != IMG_ID_PDB || key->len != 20 || !debug_name || !*debug_name) return false;
    const char *base = os_path_basename(debug_name);
    if (!*base) return false;
    bool full = binary_path && *binary_path;
    if (full) {
        if (drive_absolute(debug_name) && try_path(debug_name, key, out, cap)) return true;
        char dir[PATH_CAP], p[PATH_CAP];
        size_t dl = os_path_dir_len(binary_path);
        if (dl && dl < sizeof dir) {
            memcpy(dir, binary_path, dl);
            dir[dl] = 0;
            if (os_path_join(p, sizeof p, dir, base) && try_path(p, key, out, cap)) return true;
        }
    }
    const char *isp = NULL;
    const char *ip = ctx->index_find(ctx->user, key, &isp);
    if (ip && strlen(ip) < cap) {
        memcpy(out, ip, strlen(ip) + 1);
        *sp = isp;
        return true;
    }
    for (uint32_t i = 0; i < ctx->npaths; i++) {
        char hex[48], p[PATH_CAP];
        store_dir_name(key, hex, sizeof hex);
        if (join3(p, sizeof p, ctx->paths[i], base, hex, base) && try_path(p, key, out, cap)) {
            *sp = ctx->paths[i];
            return true;
        }
    }
    return full && try_nt_symbol_path(key, base, out, cap);
}

static bool has_pdb_suffix(const char *s)
{
    size_t n = strlen(s);
    return n >= 4 && ci_equal(s + n - 4, ".pdb", 4);
}

static bool index_file(const ImgCtx *ctx, const char *path, const char *sp)
{
    uint8_t g[16];
    uint32_t age;
    if (pdb_read_key(path, g, &age) != PDB_OK) return true;
    ImgId key = pdb_key(g, age);
    return ctx->index_add(ctx->user, &key, path, sp);
}

/* Every .pdb directly under one search path, or the path itself when it is a .pdb file. A directory
 * named <name>.pdb is a symbol store's: find_debug reaches into it by name. */
static void p_index_search_path(void *st, const ImgCtx *ctx, const char *sp)
{
    (void)st;
    char dir[PATH_CAP];
    size_t n = strlen(sp);
    while (n > 1 && os_path_is_sep(sp[n - 1])) n--;
    if (n >= sizeof dir) return;
    memcpy(dir, sp, n);
    dir[n] = 0;
    if (has_pdb_suffix(dir)) {
        OsFileInfo fi;
        if (os_stat(dir, true, &fi) == OS_OK && fi.kind == OS_KIND_FILE) index_file(ctx, dir, sp);
        return;
    }
    OsDir *dp = NULL;
    if (os_dir_open(dir, &dp) != OS_OK) return;
    const char *name;
    int entries = 0;
    while (entries < MAX_PDB_DIR && (name = os_dir_next(dp, NULL)) != NULL) {
        entries++;
        if (!has_pdb_suffix(name)) continue;
        char path[PATH_CAP];
        OsFileInfo fi;
        if (!os_path_join(path, sizeof path, dir, name)) continue;
        if (os_stat(path, true, &fi) != OS_OK || fi.kind != OS_KIND_FILE) continue;
        if (!index_file(ctx, path, sp)) break;
    }
    os_dir_close(&dp);
}

/* --------------------------------------------------------- reading a file */

/* A function ends at the latest at the end of the section holding it. */
static uint64_t pe_section_end(void *user, uint64_t start)
{
    const Pe *pe = user;
    if (start > UINT32_MAX) return 0;
    const PeSection *s = pe_section_for_rva(pe, (uint32_t)start);
    if (!s) return 0;
    uint64_t size = s->vsize ? s->vsize : s->raw_size;
    return (uint64_t)s->rva + size;
}

typedef struct { uint32_t rva; uint32_t order; int32_t exp; uint32_t pad; } Cand;

static int cand_cmp(const void *x, const void *y)
{
    const Cand *a = x, *b = y;
    if (a->rva != b->rva) return a->rva < b->rva ? -1 : 1;
    return a->order < b->order ? -1 : a->order > b->order;
}

static bool exec_rva(const Pe *pe, uint32_t rva)
{
    const PeSection *s = pe_section_for_rva(pe, rva);
    return s && (s->characteristics & SEC_EXEC) != 0;
}

/* True when a PDB function starts exactly at rva, whatever its size (pdb_func_find misses a size 0 one). */
static bool pdb_starts_at(const Pdb *pdb, uint32_t rva)
{
    uint32_t lo = 0, hi = pdb->nfuncs;     /* funcs is sorted by rva (pdb.c, the sort_by_key calls) */
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (pdb->funcs[mid].rva < rva) lo = mid + 1;
        else hi = mid;
    }
    return lo < pdb->nfuncs && pdb->funcs[lo].rva == rva;
}

/* The tables' functions: the PDB's, then what the image adds. false when out of memory. */
bool pe_build_funcs(const ImgCtx *ctx, ImgTables *t, const Pe *pe, const Pdb *pdb, const char *mname,
                    uint32_t *named)
{
    uint32_t ncand = pe->nexports + pe->nfuncs;
    Cand *cand = ncand ? arena_push(ctx->scratch, (size_t)ncand * sizeof *cand) : NULL;
    if (ncand && !cand) return false;
    uint32_t nc = 0;
    for (uint32_t i = 0; i < pe->nexports; i++) {
        const PeExport *x = &pe->exports[i];
        if (x->forwarder || !x->rva || !exec_rva(pe, x->rva)) continue;
        cand[nc].rva = x->rva;
        cand[nc].order = i;                         /* aliases of one start: the first export, in ordinal order */
        cand[nc].exp = (int32_t)i;
        cand[nc].pad = 0;
        nc++;
    }
    for (uint32_t i = 0; i < pe->nfuncs; i++) {
        if (pe->funcs[i].owner != pe->funcs[i].begin) continue;
        cand[nc].rva = pe->funcs[i].begin;
        cand[nc].order = pe->nexports + i;
        cand[nc].exp = -1;
        cand[nc].pad = 0;
        nc++;
    }
    if (nc) qsort(cand, nc, sizeof *cand, cand_cmp);

    size_t cap = (size_t)(pdb ? pdb->nfuncs : 0) + nc;
    if (cap > UINT32_MAX) return false;
    t->funcs = cap ? arena_push(&t->arena, cap * sizeof *t->funcs) : NULL;
    if (cap && !t->funcs) return false;
    uint32_t w = 0;
    bool have_last = false;
    uint32_t last = 0;
    if (pdb) {
        for (uint32_t i = 0; i < pdb->nfuncs; i++) {
            const PdbFunc *f = &pdb->funcs[i];
            if (have_last && f->rva == last) continue;      /* folded copies: the first one */
            ImgFunc *o = &t->funcs[w++];
            memset(o, 0, sizeof *o);
            o->start = f->rva;
            o->size = f->size;
            o->name = f->name;
            have_last = true;
            last = f->rva;
        }
    }
    for (uint32_t i = 0; i < nc; i++) {
        if (i && cand[i].rva == cand[i - 1].rva) continue;  /* an alias or a .pdata entry of the same start */
        uint32_t rva = cand[i].rva;
        if (pdb && (pdb_func_find(pdb, rva) || pdb_starts_at(pdb, rva))) continue;   /* the PDB's name wins */
        ImgFunc *o = &t->funcs[w];
        memset(o, 0, sizeof *o);
        o->start = rva;
        const PeFunc *pf = pe_func_find(pe, rva);
        if (pf && pf->begin == rva && pf->owner == rva) o->size = pf->end - pf->begin;
        if (cand[i].exp >= 0 && pe->exports[cand[i].exp].name) {
            o->name = fpe_intern(ctx, pe->exports[cand[i].exp].name, pe->exports[cand[i].exp].name_len);
            (*named)++;
        } else {
            o->name = ctx->intern_synthetic(ctx->user, mname, rva);
            o->flags = SYM_FRAME_SYNTHETIC;
        }
        if (!o->name) return false;
        w++;
    }
    img_funcs_finish(t, w, pe_section_end, (void *)pe);
    return true;
}

static int exp_cmp(const void *x, const void *y)
{
    const PeExp *a = x, *b = y;
    uint32_t n = a->name_len < b->name_len ? a->name_len : b->name_len;
    int c = memcmp(a->name, b->name, n);
    if (c) return c;
    return a->name_len < b->name_len ? -1 : a->name_len > b->name_len;
}

static const char *fpe_copy_str(Arena *a, const char *s, uint32_t len)
{
    char *d = arena_push(a, (size_t)len + 1);
    if (!d) return NULL;
    memcpy(d, s, len);
    d[len] = 0;
    return d;
}

/* The named exports, copied into the tables (the file buffer goes away), sorted by name. */
static bool build_exports(ImgTables *t, const Pe *pe)
{
    PeData *pd = arena_push(&t->arena, sizeof *pd);
    if (!pd) return false;
    memset(pd, 0, sizeof *pd);
    t->fmt_data = pd;
    uint32_t nn = 0;
    for (uint32_t i = 0; i < pe->nexports; i++) if (pe->exports[i].name) nn++;
    if (!nn) return true;
    pd->e = arena_push(&t->arena, (size_t)nn * sizeof *pd->e);
    if (!pd->e) return false;
    for (uint32_t i = 0; i < pe->nexports; i++) {
        const PeExport *x = &pe->exports[i];
        if (!x->name) continue;
        PeExp *o = &pd->e[pd->n++];
        memset(o, 0, sizeof *o);
        o->name = fpe_copy_str(&t->arena, x->name, x->name_len);
        o->name_len = x->name_len;
        if (!o->name) return false;
        if (x->forwarder) {
            const char *dot = memchr(x->forwarder, '.', x->forwarder_len);
            if (!dot || dot == x->forwarder || dot + 1 >= x->forwarder + x->forwarder_len || dot[1] == '#') {
                o->kind = IMG_EXPORT_ABSOLUTE;      /* forwarded by ordinal, or unreadable: no function we can follow */
            } else {
                o->kind = IMG_EXPORT_REEXPORT;
                o->fwd_lib_len = (uint32_t)(dot - x->forwarder);
                o->fwd_name_len = x->forwarder_len - o->fwd_lib_len - 1;
                o->fwd_lib = fpe_copy_str(&t->arena, x->forwarder, o->fwd_lib_len);
                o->fwd_name = fpe_copy_str(&t->arena, dot + 1, o->fwd_name_len);
                if (!o->fwd_lib || !o->fwd_name) return false;
            }
        } else if (x->rva && exec_rva(pe, x->rva)) {
            o->kind = IMG_EXPORT_CODE;
            o->rva = x->rva;
        } else {
            o->kind = IMG_EXPORT_ABSOLUTE;          /* data, or not in the image */
        }
    }
    qsort(pd->e, pd->n, sizeof *pd->e, exp_cmp);
    return true;
}

static const char *base_of(const char *path) { return os_path_basename(path); }

static bool p_read_file(void *st, const ImgCtx *ctx, const ImgFileIn *in, ImgTables *t)
{
    const char *path = in->path;
    t->source = SYM_SOURCE_NONE;
    if (!*path) {
        t->error = fpe_intern(ctx, "path unknown", 12);
        return t->error != NULL;
    }
    Pe pe;
    PeError pe_err = pe_open(&pe, path, ctx->scratch);
    if (pe_err != PE_OK) {
        if (pe_err == PE_ERR_MEMORY) return false;
        t->error = set_error(ctx, pe_error_string(pe_err), NULL);
        return t->error != NULL;
    }
    ImgId id = pe_id(&pe);
    if (in->expect && in->expect->kind == IMG_ID_PE && !img_id_equal(in->expect, &id)) {
        /* rebuilt since it was registered; its PDB is not known from here, so nothing is read */
        t->mflags |= SYM_MODULE_FILE_CHANGED;
        t->error = fpe_intern(ctx, "the file is from a different build (time stamp or size mismatch)", 63);
        pe_close(&pe);
        return t->error != NULL;
    }
    t->found_id = id;

    ImgId key;
    memset(&key, 0, sizeof key);
    const char *dname = NULL;
    if (pe.has_codeview) {
        key = pdb_key(pe.guid, pe.age);
        if (pe.pdb_path_len) {
            dname = fpe_intern(ctx, pe.pdb_path, pe.pdb_path_len);
            if (!dname) { pe_close(&pe); return false; }
        }
    }
    t->debug_key = key;
    t->debug_name = dname;

    Pdb *pdb = NULL;
    const char *pdb_err = NULL;
    if (key.kind != IMG_ID_NONE && dname) {
        char found[PATH_CAP];
        const char *sp = NULL;
        if (p_find_debug(st, ctx, path, &key, dname, found, sizeof found, &sp)) {
            Pdb *np = arena_push(&t->arena, sizeof *np);
            if (!np) { pe_close(&pe); return false; }
            PdbError oe = pdb_open(np, found);
            if (oe == PDB_OK && !pdb_matches(np, pe.guid, pe.age)) {
                pdb_close(np);
                oe = PDB_ERR_FORMAT;
            }
            if (oe == PDB_OK) {
                if (!intern_pdb(ctx, np)) { pdb_close(np); pe_close(&pe); return false; }
                pdb = np;
                t->debug_ops = &g_pdb_ops;
                t->debug = np;
                t->debug_path = fpe_intern(ctx, found, strlen(found));
                t->debug_sp = sp;
                if (!t->debug_path) { pe_close(&pe); return false; }   /* tables_free closes the Pdb */
            } else {
                pdb_err = pdb_error_string(oe);
            }
        } else {
            pdb_err = "no PDB with this GUID and age found";
        }
    } else {
        pdb_err = "the image names no PDB";
    }

    uint32_t named = 0;
    bool ok = pe_build_funcs(ctx, t, &pe, pdb, in->name, &named);
    if (ok) {
        const char *bn = base_of(path);
        t->install_name = fpe_intern(ctx, bn, strlen(bn));
        ok = t->install_name != NULL && build_exports(t, &pe);
    }
    if (ok && !(pe.characteristics & PE_DLL)) t->flags |= IMG_TABLES_EXECUTABLE;
    pe_close(&pe);
    if (!ok) return false;

    if (pdb) {
        if (pdb->nlines) t->mflags |= SYM_MODULE_HAS_LINES;
        if (pdb->nsites) t->mflags |= SYM_MODULE_HAS_INLINE;
    }
    t->source = pdb ? SYM_SOURCE_PDB : named ? SYM_SOURCE_SYMBOL_TABLE : t->nfuncs ? SYM_SOURCE_FUNCTION_STARTS : SYM_SOURCE_NONE;
    t->error = pdb ? ctx->empty : set_error(ctx, pdb_err, NULL);
    return t->error != NULL;
}

/* ------------------------------------------------- any-thread queries */

static char g_root[512];
static OsOnce g_root_once;

static void root_init(void)
{
    if (os_getenv("SystemRoot", g_root, sizeof g_root) != OS_OK) snprintf(g_root, sizeof g_root, "C:\\Windows");
}

static bool p_is_system_path(const char *p)
{
    os_once(&g_root_once, root_init);
    return *p && os_path_has_prefix(p, g_root);
}

static bool p_export_find(const ImgTables *t, const char *sym, size_t len, ImgExport *out)
{
    const PeData *pd = t->fmt_data;
    if (!pd || !pd->n || len > UINT32_MAX) return false;
    PeExp key;
    key.name = sym;
    key.name_len = (uint32_t)len;
    const PeExp *e = bsearch(&key, pd->e, pd->n, sizeof *pd->e, exp_cmp);
    if (!e) return false;
    memset(out, 0, sizeof *out);
    out->kind = e->kind;
    if (e->kind == IMG_EXPORT_CODE) {
        out->offset = e->rva;
    } else if (e->kind == IMG_EXPORT_REEXPORT) {
        out->reexport_library = e->fwd_lib;
        out->reexport_library_len = e->fwd_lib_len;
        out->reexport_name = e->fwd_name;
        out->reexport_name_len = e->fwd_name_len;
    }
    return true;
}

/* "NTDLL" names "ntdll.dll": case-insensitive, ".dll" appended to a name without an extension. */
static bool p_library_match(const char *name, size_t len, const char *install_name)
{
    size_t il = strlen(install_name);
    if (memchr(name, '.', len)) return il == len && ci_equal(name, install_name, len);
    return il == len + 4 && ci_equal(name, install_name, len) && ci_equal(".dll", install_name + len, 4);
}

/* ------------------------------------------------------------- lifetime */

static void *p_create(void) { return calloc(1, sizeof(PeState)); /* fixed header, not session data */ }

static void p_destroy(void *st) { free(st); }

const ImgFormat img_fmt_pe = {
    "PE",
    IMG_ID_PE,
    "",
    p_create,
    p_destroy,
    p_probe,
    p_read_identity,
    p_read_file,
    p_find_debug,
    p_index_search_path,
    p_is_system_path,
    NULL,                   /* leaf_state: SYM_LEAF_UNKNOWN */
    p_export_find,
    p_library_match,
    NULL,                   /* read_region */
    NULL,                   /* read_region_image */
};
