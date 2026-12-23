/* The Mach-O image format (image_format.h): macho.c for the binary, dsym.c
 * for its dSYM, shared_cache.c for the dyld shared cache, unwind.c for the
 * leaf table, behind the resolver's format interface. Moved out of
 * resolver.c unchanged in behaviour.
 *
 * State. The open shared caches (MachoState), used by the reads on the
 * resolver's worker only. A module's own data (MachoData: the export trie and
 * the leaf runs) lives in its tables' arena as fmt_data. */
#include "symbols/image_format.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_file.h"
#include "symbols/dsym.h"
#include "symbols/macho.h"
#include "symbols/shared_cache.h"
#include "symbols/unwind.h"

#define MAX_CACHES 16u
#define FMACHO_PATH_CAP   4096

typedef struct {
    uint8_t      uuid[16];
    SharedCache *c;
} CacheEnt;

typedef struct {
    CacheEnt caches[MAX_CACHES];
    uint32_t ncaches;
} MachoState;

typedef struct {
    const uint8_t *exports;  size_t exports_size;   /* export trie, copied into the tables */
    UnwindTable    leaf;                            /* leaf_state; empty when unknown */
} MachoData;

static ImgId uuid_id(const uint8_t uuid[16])
{
    ImgId id;
    memset(&id, 0, sizeof id);
    id.kind = IMG_ID_MACHO_UUID;
    id.len = 16;
    memcpy(id.b, uuid, 16);
    return id;
}

static const uint8_t *id_uuid(const ImgId *id)
{
    return id && id->kind == IMG_ID_MACHO_UUID && id->len == 16 ? id->b : NULL;
}

/* ---------------------------------------------------------------- strings */

static const char *intern(const ImgCtx *c, const char *s, size_t len) { return c->intern(c->user, s, len); }

static const char *intern_cb(void *user, const char *s)
{
    const ImgCtx *c = user;
    return c->intern(c->user, s, strlen(s));
}

/* a followed by b */
static const char *intern_cat(const ImgCtx *c, const char *a, size_t al, const char *b, size_t bl)
{
    char buf[1024];
    char *p = al + bl <= sizeof buf ? buf : malloc(al + bl + 1);
    if (!p) return NULL;
    memcpy(p, a, al);
    memcpy(p + al, b, bl);
    const char *s = intern(c, p, al + bl);
    if (p != buf) free(p);
    return s;
}

/* The linker's name without the Mach-O underscore (symbols.h "Names"). */
static const char *strip_us(const char *s, uint32_t *len)
{
    if (*len && s[0] == '_') { (*len)--; return s + 1; }
    return s;
}

static const char *fmacho_set_error(const ImgCtx *c, const char *a, const char *b)
{
    char buf[512];
    if (a && b) snprintf(buf, sizeof buf, "%s; %s", a, b);
    else snprintf(buf, sizeof buf, "%s", a ? a : b ? b : "");
    return intern(c, buf, strlen(buf));
}

static MachoData *data_new(ImgTables *t)
{
    MachoData *md = arena_push(&t->arena, sizeof *md);
    if (md) memset(md, 0, sizeof *md);
    t->fmt_data = md;
    return md;
}

/* ------------------------------------------------------------- identity */

static bool m_probe(const uint8_t *h, size_t n)
{
    if (n < 4) return false;
    uint32_t be = (uint32_t)h[0] << 24 | (uint32_t)h[1] << 16 | (uint32_t)h[2] << 8 | h[3];
    uint32_t le = (uint32_t)h[3] << 24 | (uint32_t)h[2] << 16 | (uint32_t)h[1] << 8 | h[0];
    /* MH_MAGIC_64, MH_MAGIC (either byte order), FAT_MAGIC, FAT_MAGIC_64 (big-endian) */
    return le == 0xFEEDFACFu || le == 0xFEEDFACEu || be == 0xFEEDFACFu || be == 0xFEEDFACEu ||
           be == 0xCAFEBABEu || be == 0xCAFEBABFu;
}

static bool m_read_identity(void *st, const char *path, ImgId *id, ImgId *debug_key)
{
    (void)st;
    Arena a;
    if (!arena_init(&a, (size_t)64 << 20)) return false;
    MachO bin;
    MachOError e = macho_open(&bin, path, NULL, &a);
    if (e == MACHO_ERR_ARCH && MACHO_CPU_HOST == MACHO_CPU_ARM64) {
        MachOWant w = { MACHO_CPU_X86_64, false, 0, NULL };
        e = macho_open(&bin, path, &w, &a);
    }
    if (e == MACHO_OK) {
        memset(id, 0, sizeof *id);
        if (bin.has_uuid) *id = uuid_id(bin.uuid);
        *debug_key = *id;
        macho_close(&bin);
    }
    arena_release(&a);
    return e == MACHO_OK;
}

/* ------------------------------------------------------------- debug info */

static int dsym_lookup_cb(const void *dbg, uint64_t offset, ImgFrame *out, int cap, bool *truncated)
{
    DsymFrame f[DSYM_MAX_FRAMES];
    if (cap > DSYM_MAX_FRAMES) cap = DSYM_MAX_FRAMES;
    int n = dsym_lookup_ex(dbg, offset, f, cap, truncated);
    for (int i = 0; i < n; i++) {
        out[i].name = f[i].name;
        out[i].file = f[i].file;
        out[i].line = f[i].line;
        out[i].column = f[i].column;
        out[i].decl_file = f[i].decl_file;
        out[i].decl_line = f[i].decl_line;
        out[i].func_start = f[i].func_start;
        out[i].inlined = f[i].inlined;
    }
    return n;
}

static void dsym_close_cb(void *dbg) { dsym_close(dbg); }

static const ImgDebugOps g_dsym_ops = { dsym_lookup_cb, dsym_close_cb };

/* Beside the binary (binary_path NULL: skip, so no file is touched), then the
 * search-path index. */
static DsymError find_dsym(const ImgCtx *ctx, const char *binary_path, const uint8_t uuid[16], char *out,
                           size_t cap, const char **sp)
{
    DsymError fe = binary_path ? dsym_find(binary_path, uuid, NULL, 0, out, cap) : DSYM_ERR_NOT_FOUND;
    if (fe != DSYM_OK) {
        ImgId key = uuid_id(uuid);
        const char *isp = NULL;
        const char *ip = ctx->index_find(ctx->user, &key, &isp);
        if (ip && snprintf(out, cap, "%s", ip) < (int)cap) {
            fe = DSYM_OK;
            *sp = isp;
        }
    }
    return fe;
}

static bool m_find_debug(void *st, const ImgCtx *ctx, const char *binary_path, const ImgId *debug_key,
                         const char *debug_name, char *out, size_t cap, const char **sp)
{
    (void)st;
    (void)debug_name;
    const uint8_t *u = id_uuid(debug_key);
    *sp = NULL;
    return u && find_dsym(ctx, binary_path && *binary_path ? binary_path : NULL, u, out, cap, sp) == DSYM_OK;
}

static bool fmacho_has_suffix(const char *s, const char *suf)
{
    size_t n = strlen(s), m = strlen(suf);
    return n >= m && strcmp(s + n - m, suf) == 0;
}

/* false when the index is full */
static bool idx_bundle(const ImgCtx *ctx, const char *bundle, const char *sp)
{
    char dir[FMACHO_PATH_CAP], path[FMACHO_PATH_CAP];
    if (snprintf(dir, sizeof dir, "%s/Contents/Resources/DWARF", bundle) >= (int)sizeof dir) return true;
    OsDir *dp = NULL;
    if (os_dir_open(dir, &dp) != OS_OK) return true;
    const char *name;
    int seen = 0;
    bool room = true;
    while (seen < 64 && room && (name = os_dir_next(dp, NULL)) != NULL) {
        if (name[0] == '.') continue;
        if (snprintf(path, sizeof path, "%s/%s", dir, name) >= (int)sizeof path) continue;
        OsFileInfo fi;
        if (os_stat(path, true, &fi) != OS_OK || fi.kind != OS_KIND_FILE) continue;
        seen++;
        uint8_t u[32][16];
        int n = dsym_file_uuids(path, u, 32);
        for (int i = 0; i < n && room; i++) {
            ImgId key = uuid_id(u[i]);
            room = ctx->index_add(ctx->user, &key, path, sp);
        }
    }
    os_dir_close(&dp);
    return room;
}

/* Index every dSYM under one search path (worker). */
static void m_index_search_path(void *st, const ImgCtx *ctx, const char *sp)
{
    (void)st;
    char p[FMACHO_PATH_CAP];
    size_t n = strlen(sp);
    while (n > 1 && sp[n - 1] == '/') n--;
    if (n >= sizeof p) return;
    memcpy(p, sp, n);
    p[n] = 0;
    if (fmacho_has_suffix(p, ".dSYM")) { idx_bundle(ctx, p, sp); return; }
    OsDir *dp = NULL;
    if (os_dir_open(p, &dp) != OS_OK) return;
    const char *name;
    int entries = 0;
    while (entries < 65536 && (name = os_dir_next(dp, NULL)) != NULL) {
        entries++;
        char b[FMACHO_PATH_CAP];
        if (!fmacho_has_suffix(name, ".dSYM")) continue;
        if (snprintf(b, sizeof b, "%s/%s", p, name) >= (int)sizeof b) continue;
        if (!idx_bundle(ctx, b, sp)) break;
    }
    os_dir_close(&dp);
}

/* ------------------------------------------------------ reading a file */

typedef struct { uint64_t offset; const char *name; uint32_t len; uint32_t ext; } NameCand;

/* Name at an exact offset from a sorted list: N_EXT first, then table order. */
static const NameCand *pick_name(const NameCand *c, uint32_t n, uint32_t *cur, uint64_t off)
{
    while (*cur < n && c[*cur].offset < off) (*cur)++;
    const NameCand *best = NULL;
    for (uint32_t i = *cur; i < n && c[i].offset == off; i++)
        if (!best || (c[i].ext && !best->ext)) best = &c[i];
    return best;
}

static int u64_cmp(const void *x, const void *y)
{
    uint64_t a = *(const uint64_t *)x, b = *(const uint64_t *)y;
    return a < b ? -1 : a > b;
}

/* The leaf unwind table (unwind.h) of a file image: its __TEXT from the slice
 * (header at offset 0) and LC_FUNCTION_STARTS only, so an image without
 * function starts answers SYM_LEAF_UNKNOWN everywhere. */
static bool build_leaf_file(ImgTables *t, UnwindTable *leaf, const MachO *bin)
{
    for (uint32_t i = 0; i < bin->nsegs; i++) {
        const MachOSegment *sg = &bin->segs[i];
        if (strcmp(sg->name, "__TEXT") != 0) continue;
        if (sg->fileoff != 0 || !bin->size) return true;
        UnwindImage im;
        uint64_t size = sg->filesize < bin->size ? sg->filesize : bin->size;
        if (!unwind_image_from_header(&im, bin->data, size)) return true;
        im.starts = bin->func_starts;
        im.nstarts = bin->nfunc_starts;
        return unwind_build(&im, &t->arena, leaf);
    }
    return true;
}

/* A function ends at the latest at the end of the section holding it. */
static uint64_t section_end(void *user, uint64_t start)
{
    const MachO *bin = user;
    const MachOSection *s = macho_section_for_addr(bin, bin->image_base + start);
    return s ? s->addr - bin->image_base + s->size : 0;
}

static bool read_binary_tables(const ImgCtx *ctx, ImgTables *t, const Dsym *d, const MachO *bin, bool bin_ok,
                               const char *mname)
{
    Arena *sa = ctx->scratch;
    /* candidate starts: function starts, code symbols, the dSYM's code symbols */
    size_t ncand = (bin_ok ? (size_t)bin->nfunc_starts + bin->nsyms : 0) + (d ? d->nsyms : 0);
    uint64_t *starts = ncand ? arena_push(sa, ncand * sizeof *starts) : NULL;
    NameCand *bn = bin_ok && bin->nsyms ? arena_push(sa, (size_t)bin->nsyms * sizeof *bn) : NULL;
    if ((ncand && !starts) || (bin_ok && bin->nsyms && !bn)) return false;
    size_t ns = 0;
    uint32_t nbn = 0;
    if (bin_ok) {
        for (uint32_t i = 0; i < bin->nfunc_starts; i++) starts[ns++] = bin->func_starts[i];
        for (uint32_t i = 0; i < bin->nsyms; i++) {
            const MachOSymbol *s = &bin->syms[i];
            if (!s->is_code) continue;
            starts[ns++] = s->offset;
            bn[nbn].offset = s->offset; bn[nbn].name = s->name; bn[nbn].len = s->name_len;
            bn[nbn].ext = (s->type & 0x01u) != 0;
            nbn++;
        }
    }
    if (d) for (uint32_t i = 0; i < d->nsyms; i++) starts[ns++] = d->syms[i].offset;
    if (ns) qsort(starts, ns, sizeof *starts, u64_cmp);
    size_t nu = 0;
    for (size_t i = 0; i < ns; i++) if (nu == 0 || starts[nu - 1] != starts[i]) starts[nu++] = starts[i];

    uint32_t nstubs = bin_ok ? bin->nstubs : 0;
    size_t nf = nu + nstubs;
    if (nf > UINT32_MAX) return false;
    t->funcs = nf ? arena_push(&t->arena, nf * sizeof *t->funcs) : NULL;
    if (nf && !t->funcs) return false;
    uint32_t w = 0, cb = 0, cd = 0, named = 0;
    for (size_t i = 0; i < nu; i++) {
        ImgFunc *f = &t->funcs[w];
        memset(f, 0, sizeof *f);
        f->start = starts[i];
        /* Names (symbols.h): the dSYM's symbol table, then the binary's */
        const char *nm = NULL;
        uint32_t nl = 0;
        if (d) {
            while (cd < d->nsyms && d->syms[cd].offset < f->start) cd++;
            const DsymSymbol *best = NULL;
            for (uint32_t k = cd; k < d->nsyms && d->syms[k].offset == f->start; k++)
                if (!best || (d->syms[k].ext && !best->ext)) best = &d->syms[k];
            if (best) { nm = best->name; nl = best->name_len; }
        }
        const NameCand *bc = pick_name(bn, nbn, &cb, f->start);
        if (!nm && bc) { nm = bc->name; nl = bc->len; }
        if (nm) {
            nm = strip_us(nm, &nl);
            f->name = intern(ctx, nm, nl);
            named++;
        } else {
            f->name = ctx->intern_synthetic(ctx->user, mname, f->start);
            f->flags = SYM_FRAME_SYNTHETIC;
        }
        if (!f->name) return false;
        w++;
    }
    for (uint32_t i = 0; i < nstubs; i++) {
        const MachOStub *st = &bin->stubs[i];
        ImgFunc *f = &t->funcs[w];
        memset(f, 0, sizeof *f);
        f->start = st->offset;
        f->size = st->size;
        f->flags = SYM_FRAME_STUB;
        uint32_t tl = st->symbol_len;
        const char *tg = strip_us(st->symbol, &tl);
        f->stub_target = intern(ctx, tg, tl);
        f->name = intern_cat(ctx, "DYLD-STUB$$", 11, tg, tl);
        int32_t ord = st->ordinal;
        /* a weak lookup shows only in the chained-fixups imports (macho.h) */
        for (uint32_t k = 0; k < bin->nimports; k++)
            if (bin->imports[k].ordinal == MACHO_ORDINAL_WEAK && bin->imports[k].name_len == st->symbol_len &&
                memcmp(bin->imports[k].name, st->symbol, st->symbol_len) == 0) { ord = MACHO_ORDINAL_WEAK; break; }
        f->stub_library = ctx->empty;
        if (ord > 0 && (uint32_t)ord <= bin->nlibs) {
            f->stub_kind = SYM_LIB_NAMED;
            f->stub_library = intern(ctx, bin->libs[ord - 1].name, bin->libs[ord - 1].name_len);
        } else if (ord == MACHO_ORDINAL_SELF) {
            f->stub_kind = SYM_LIB_SELF;
        } else if (ord == MACHO_ORDINAL_MAIN) {
            f->stub_kind = SYM_LIB_MAIN;
        } else {
            f->stub_kind = SYM_LIB_FLAT;
        }
        if (!f->stub_target || !f->name || !f->stub_library) return false;
        w++;
    }
    img_funcs_finish(t, w, bin_ok ? section_end : NULL, (void *)bin);
    uint32_t k = t->nfuncs;

    if (bin_ok) {
        MachoData *md = data_new(t);
        if (!md) return false;
        if (bin->filetype == MACHO_FILE_EXECUTE) t->flags |= IMG_TABLES_EXECUTABLE;
        t->install_name = bin->install_name ? intern(ctx, bin->install_name, bin->install_name_len) : ctx->empty;
        if (!t->install_name) return false;
        t->libs = bin->nlibs ? arena_push(&t->arena, (size_t)bin->nlibs * sizeof *t->libs) : NULL;
        if (bin->nlibs && !t->libs) return false;
        for (uint32_t i = 0; i < bin->nlibs; i++) {
            t->libs[i].name = intern(ctx, bin->libs[i].name, bin->libs[i].name_len);
            t->libs[i].reexport = bin->libs[i].reexport;
            if (!t->libs[i].name) return false;
        }
        t->nlibs = bin->nlibs;
        if (bin->exports_size) {
            uint8_t *e = arena_push(&t->arena, bin->exports_size);
            if (!e) return false;
            memcpy(e, bin->exports, bin->exports_size);
            md->exports = e;
            md->exports_size = bin->exports_size;
        }
        if (!build_leaf_file(t, &md->leaf, bin)) return false;
    }
    t->source = d ? SYM_SOURCE_DSYM : named ? SYM_SOURCE_SYMBOL_TABLE : k ? SYM_SOURCE_FUNCTION_STARTS : SYM_SOURCE_NONE;
    return true;
}

/* An image outside the shared cache: binary, then dSYM (worker). */
static bool m_read_file(void *st, const ImgCtx *ctx, const ImgFileIn *in, ImgTables *t)
{
    (void)st;
    const char *path = in->path;
    const char *mname = in->name;
    const uint8_t *expect = id_uuid(in->expect);
    bool have_uuid = expect != NULL;
    uint8_t uuid[16];
    if (have_uuid) memcpy(uuid, expect, 16);

    const char *bin_err = NULL, *dsym_err = NULL;
    MachO bin;
    bool bin_ok = false;
    uint32_t cputype = 0;
    if (*path) {
        MachOWant w = { MACHO_CPU_HOST, false, 0, have_uuid ? uuid : NULL };
        MachOError e = macho_open(&bin, path, &w, ctx->scratch);
        /* Rosetta: an x86_64-only file, or a universal file whose host slice
         * is not the image the process loaded (its UUID differs) */
        bool host_mismatch = e == MACHO_OK && have_uuid && (!bin.has_uuid || memcmp(bin.uuid, uuid, 16) != 0);
        if ((e == MACHO_ERR_ARCH || host_mismatch) && MACHO_CPU_HOST == MACHO_CPU_ARM64) {
            MachO alt;
            w.cputype = MACHO_CPU_X86_64;
            MachOError e2 = macho_open(&alt, path, &w, ctx->scratch);
            if (e2 == MACHO_OK && (!host_mismatch || (alt.has_uuid && memcmp(alt.uuid, uuid, 16) == 0))) {
                if (e == MACHO_OK) macho_close(&bin);
                bin = alt;
                e = MACHO_OK;
            } else if (e2 == MACHO_OK) {
                macho_close(&alt);
            } else if (e == MACHO_ERR_ARCH) {
                e = e2;
            }
        }
        if (e == MACHO_OK) {
            if (have_uuid && (!bin.has_uuid || memcmp(bin.uuid, uuid, 16) != 0)) {
                t->mflags |= SYM_MODULE_FILE_CHANGED;
                bin_err = "the file is from a different build (UUID mismatch)";
                macho_close(&bin);
            } else {
                bin_ok = true;
                cputype = bin.cputype;
                if (bin.has_uuid) t->found_id = uuid_id(bin.uuid); /* the resolver pins it */
                if (!have_uuid && bin.has_uuid) {
                    memcpy(uuid, bin.uuid, 16);
                    have_uuid = true;
                }
            }
        } else {
            bin_err = macho_error_string(e);
        }
    } else {
        bin_err = "path unknown";
    }

    Dsym *d = NULL;
    if (have_uuid) {
        t->debug_key = uuid_id(uuid);
        char found[FMACHO_PATH_CAP];
        const char *sp = NULL;
        DsymError fe = find_dsym(ctx, path, uuid, found, sizeof found, &sp);
        if (fe == DSYM_OK) {
            t->debug_sp = sp;
            Dsym *nd = arena_push(&t->arena, sizeof *nd);
            if (!nd) {
                if (bin_ok) macho_close(&bin);
                return false;
            }
            MachOWant dw = { cputype ? cputype : MACHO_CPU_HOST, false, 0, uuid };
            DsymError oe = dsym_open(nd, found, &dw);
            if (oe == DSYM_ERR_MISMATCH && !cputype && MACHO_CPU_HOST == MACHO_CPU_ARM64) {
                dw.cputype = MACHO_CPU_X86_64;
                oe = dsym_open(nd, found, &dw);
            }
            if (oe == DSYM_OK) {
                if (dsym_map_strings(nd, intern_cb, (void *)ctx)) {
                    d = nd;
                    t->debug_ops = &g_dsym_ops;
                    t->debug = nd;
                    t->debug_path = intern(ctx, found, strlen(found));
                } else {
                    dsym_close(nd);
                    oe = DSYM_ERR_MEMORY;
                }
            }
            if (oe != DSYM_OK) { dsym_err = dsym_error_string(oe); t->debug_sp = NULL; }
        } else {
            dsym_err = dsym_error_string(fe);
        }
    }
    bool ok = read_binary_tables(ctx, t, d, bin_ok ? &bin : NULL, bin_ok, mname);
    if (bin_ok) macho_close(&bin);
    if (!ok) return false;
    if (d) {
        if (d->line_rows) t->mflags |= SYM_MODULE_HAS_LINES;
        if (d->inlined) t->mflags |= SYM_MODULE_HAS_INLINE;
    }
    t->error = d ? ctx->empty : fmacho_set_error(ctx, bin_err, dsym_err);
    return t->error != NULL;
}

/* ----------------------------------------------------- the shared cache */

static SharedCache *cache_get(MachoState *s, const ImgCtx *ctx, const uint8_t uuid[16], const char *path,
                              const char **learned)
{
    for (uint32_t i = 0; i < s->ncaches; i++)
        if (memcmp(s->caches[i].uuid, uuid, 16) == 0) return s->caches[i].c;
    if (s->ncaches == MAX_CACHES) return NULL;
    SharedCache *c = NULL;
    if (path && *path) shared_cache_open(&c, path, uuid);
    if (!c) {
        char p[FMACHO_PATH_CAP];
        if (shared_cache_find(NULL, uuid, p, sizeof p) && shared_cache_open(&c, p, uuid) == SHARED_CACHE_OK &&
            learned)
            *learned = intern(ctx, p, strlen(p));
    }
    if (!c) return NULL;
    memcpy(s->caches[s->ncaches].uuid, uuid, 16);
    s->caches[s->ncaches++].c = c;
    return c;
}

static bool m_read_region(void *st, const ImgCtx *ctx, const ImgRegionIn *in, ImgTables *t)
{
    t->source = SYM_SOURCE_SHARED_CACHE;
    t->error = ctx->empty;
    t->install_name = ctx->empty;
    const uint8_t *uuid = id_uuid(in->id);
    if (!uuid) { t->source = SYM_SOURCE_NONE; t->error = intern(ctx, "shared cache without a UUID", 27); return t->error != NULL; }
    const char *learned = NULL;
    SharedCache *c = cache_get(st, ctx, uuid, in->path, &learned);
    if (!c) {
        t->source = SYM_SOURCE_NONE;
        t->error = intern(ctx, "no shared cache file with this UUID", 35);
        return t->error != NULL;
    }
    if (!*in->path) t->learned_path = learned;
    uint32_t n = shared_cache_image_count(c);
    t->rimgs = n ? arena_push(&t->arena, (size_t)n * sizeof *t->rimgs) : NULL;
    if (n && !t->rimgs) return false;
    uint32_t w = 0;
    for (uint32_t i = 0; i < n; i++) {
        SharedCacheImage img;
        if (!shared_cache_image(c, i, &img)) continue;
        ImgId iid = uuid_id(img.uuid);
        SymModule im = ctx->add_region_image(ctx->user, in->region, i, img.path, img.path_len,
                                             img.has_uuid ? &iid : NULL, img.text_size);
        const char *nm = intern(ctx, img.path, img.path_len);
        if (!im || !nm) return false;
        ImgRegionImage *ri = &t->rimgs[w];
        ri->start = img.offset;
        ri->size = img.text_size;
        ri->id = im;
        ri->pad = 0;
        ri->install_name = nm;
        w++;
    }
    t->nrimgs = w;
    t->function_count = 0;
    return true;
}

typedef struct { const ImgCtx *ctx; ImgTables *t; const char *mname; uint32_t cap; bool oom; } CacheFuncCtx;

static bool cache_func_cb(void *user, uint64_t start, uint64_t size, const char *name, uint32_t len)
{
    CacheFuncCtx *x = user;
    if (x->t->nfuncs == x->cap) return false;
    ImgFunc *f = &x->t->funcs[x->t->nfuncs];
    memset(f, 0, sizeof *f);
    f->start = start;
    f->size = size;
    if (name) {
        name = strip_us(name, &len);
        f->name = intern(x->ctx, name, len);
    } else {
        /* Module+0x<start>, never the preceding symbol */
        f->name = x->ctx->intern_synthetic(x->ctx->user, x->mname, start);
        f->flags = SYM_FRAME_SYNTHETIC;
    }
    if (!f->name) { x->oom = true; return false; }
    x->t->nfuncs++;
    return true;
}

static bool m_read_region_image(void *st, const ImgCtx *ctx, const ImgRegionIn *in, ImgTables *t)
{
    t->source = SYM_SOURCE_NONE;
    t->install_name = ctx->empty;
    uint32_t index = in->index;
    const uint8_t *ruuid = id_uuid(in->id);
    SharedCache *c = ruuid ? cache_get(st, ctx, ruuid, in->path, NULL) : NULL;
    SharedCacheImageInfo info;
    if (!c || !shared_cache_image_info(c, index, &info)) {
        t->error = intern(ctx, c ? "image in the shared cache is unreadable" : "shared cache not found", c ? 39 : 22);
        return t->error != NULL;
    }
    if (info.filetype == MACHO_FILE_EXECUTE) t->flags |= IMG_TABLES_EXECUTABLE;
    t->install_name = info.install_name ? intern(ctx, info.install_name, info.install_name_len) : ctx->empty;
    t->funcs = info.function_count ? arena_push(&t->arena, (size_t)info.function_count * sizeof *t->funcs) : NULL;
    if (!t->install_name || (info.function_count && !t->funcs)) return false;
    /* the cache gives them sorted, with sizes: no img_funcs_finish */
    CacheFuncCtx x = { ctx, t, in->name, info.function_count, false };
    shared_cache_image_functions(c, index, cache_func_cb, &x);
    if (x.oom) return false;
    t->function_count = t->nfuncs;
    t->libs = info.lib_count ? arena_push(&t->arena, (size_t)info.lib_count * sizeof *t->libs) : NULL;
    if (info.lib_count && !t->libs) return false;
    for (uint32_t i = 0; i < info.lib_count; i++) {
        const char *ln;
        uint32_t ll;
        bool re;
        if (!shared_cache_image_lib(c, index, i, &ln, &ll, &re)) break;
        if (!(t->libs[i].name = intern(ctx, ln, ll))) return false;
        t->libs[i].reexport = re;
        t->nlibs = i + 1;
    }
    MachoData *md = data_new(t);
    if (!md) return false;
    const uint8_t *trie;
    size_t tsz;
    if (shared_cache_image_exports(c, index, &trie, &tsz) && tsz) {
        uint8_t *e = arena_push(&t->arena, tsz);
        if (!e) return false;
        memcpy(e, trie, tsz);
        md->exports = e;
        md->exports_size = tsz;
    }
    const uint8_t *tx;
    uint64_t txsz;
    const uint64_t *sst;
    uint32_t nst;
    UnwindImage ui;
    if (shared_cache_image_text(c, index, &tx, &txsz, &sst, &nst) && unwind_image_from_header(&ui, tx, txsz)) {
        ui.starts = sst;
        ui.nstarts = nst;
        if (!unwind_build(&ui, &t->arena, &md->leaf)) return false;
    }
    t->source = SYM_SOURCE_SHARED_CACHE;
    t->error = ctx->empty;
    return true;
}

/* ------------------------------------------------- any-thread queries */

static bool m_is_system_path(const char *p)
{
    return strncmp(p, "/System/", 8) == 0 || strncmp(p, "/usr/lib/", 9) == 0;
}

static uint32_t m_leaf_state(const ImgTables *t, uint64_t offset)
{
    const MachoData *md = t->fmt_data;
    if (!md) return SYM_LEAF_UNKNOWN;
    switch (unwind_state(&md->leaf, offset)) {
    case UNWIND_FRAME: return SYM_LEAF_FRAME;
    case UNWIND_LINK:  return SYM_LEAF_LINK;
    default:           return SYM_LEAF_UNKNOWN;
    }
}

static bool m_export_find(const ImgTables *t, const char *sym, size_t len, ImgExport *out)
{
    const MachoData *md = t->fmt_data;
    if (!md || !md->exports) return false;
    MachO shim;
    memset(&shim, 0, sizeof shim);
    shim.exports = md->exports;
    shim.exports_size = md->exports_size;
    MachOExport e;
    if (!macho_export_find(&shim, sym, len, &e)) return false;
    memset(out, 0, sizeof *out);
    if (!e.reexport) {
        out->kind = e.kind == MACHO_EXPORT_ABSOLUTE ? IMG_EXPORT_ABSOLUTE : IMG_EXPORT_CODE;
        out->offset = e.offset;
        return true;
    }
    /* a re-export from a library this image does not list: no function here,
     * and no search of the re-exported libraries either */
    if (e.reexport_ordinal == 0 || e.reexport_ordinal > t->nlibs) { out->kind = IMG_EXPORT_ABSOLUTE; return true; }
    const char *ln = t->libs[e.reexport_ordinal - 1].name;
    out->kind = IMG_EXPORT_REEXPORT;
    out->reexport_library = ln;
    out->reexport_library_len = (uint32_t)strlen(ln);
    if (e.reexport_name_len) {
        out->reexport_name = e.reexport_name;
        out->reexport_name_len = e.reexport_name_len;
    }
    return true;
}

/* ------------------------------------------------------------- lifetime */

static void *m_create(void) { return calloc(1, sizeof(MachoState)); /* fixed header, not session data */ }

static void m_destroy(void *st)
{
    MachoState *s = st;
    if (!s) return;
    for (uint32_t i = 0; i < s->ncaches; i++) shared_cache_close(s->caches[i].c);
    free(s);
}

const ImgFormat img_fmt_macho = {
    "Mach-O",
    IMG_ID_MACHO_UUID,
    "_",
    m_create,
    m_destroy,
    m_probe,
    m_read_identity,
    m_read_file,
    m_find_debug,
    m_index_search_path,
    m_is_system_path,
    m_leaf_state,
    m_export_find,
    NULL,                   /* library_match: byte-exact */
    m_read_region,
    m_read_region_image,
};
