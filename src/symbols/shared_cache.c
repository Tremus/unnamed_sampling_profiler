#include "symbols/shared_cache.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/arena.h"
#include "base/os_file.h"
#include "symbols/macho.h"

/* Layout facts: docs/research/shared-cache.md section 2. Header offsets are
 * those of dyld_cache_header in dyld's dyld_cache_format.h; every field is
 * used only when mappingOffset (the header's size) covers it. All values are
 * read with memcpy: the files are untrusted and the host is little endian
 * like the files (arm64, x86_64). */

#define H_MAPPING_OFF     0x10u
#define H_MAPPING_COUNT   0x14u
#define H_IMAGES_OLD_OFF  0x18u /* u32 offset, u32 count */
#define H_LOCAL_OFF       0x48u /* u64 offset, u64 size */
#define H_UUID            0x58u
#define H_IMAGES_TEXT_OFF 0x88u /* u64 offset, u64 count */
#define H_REGION_START    0xE0u
#define H_REGION_SIZE     0xE8u
#define H_SUBCACHE_OFF    0x188u /* u32 offset, u32 count */
#define H_SYMBOL_UUID     0x190u
#define H_IMAGES_OFF      0x1C0u /* u32 offset, u32 count */
#define H_CACHE_SUBTYPE   0x1C8u

#define MAX_FILES        520u
#define MAX_MAPPINGS     4096u
#define MAX_IMAGES       (1u << 20)
#define SC_MAX_NAME         (1u << 20)
#define MAX_GROUP        256u
#define MAX_CMDS_SIZE    (1u << 22)

#define MH_MAGIC_64      0xFEEDFACFu
#define MH_TWOLEVEL      0x80u
#define LC_SEGMENT_64    0x19u
#define LC_SYMTAB        0x02u
#define LC_DYSYMTAB      0x0Bu
#define LC_ID_DYLIB      0x0Du
#define LC_FUNCTION_STARTS 0x26u
#define LC_DYLD_INFO     0x22u
#define LC_DYLD_INFO_ONLY 0x80000022u
#define LC_DYLD_EXPORTS_TRIE 0x80000033u
#define SECT_CODE_FLAGS  0x80000400u

typedef struct { const uint8_t *data; size_t size; } File;
typedef struct { uint64_t addr, size, fileoff; uint32_t file; uint32_t pad; /* initProt */ } Map;

typedef struct {
    uint64_t    addr;       /* unslid header address */
    const char *path;
    uint32_t    path_len;
    uint32_t    text_size;
    uint8_t     uuid[16];
    bool        has_uuid;
} ImgRec;

typedef struct { uint64_t addr; uint32_t idx; uint32_t pad; } OrderEnt;
typedef struct { uint64_t start, end; } Range;
typedef struct { uint64_t offset; const char *name; uint32_t name_len; uint32_t ext; } Sym;
typedef struct { const char *name; uint32_t len; bool reexport; } Lib;

typedef struct {
    uint8_t        state;      /* 0 not loaded, 1 loaded, 2 failed */
    uint32_t       filetype, mhflags;
    const char    *install_name; uint32_t install_name_len;
    Lib           *libs;       uint32_t nlibs;
    const uint8_t *exports;    size_t exports_size;
    uint64_t      *starts;     uint32_t nstarts;
    Sym           *syms;       uint32_t nsyms;      /* sorted, one per offset */
    Range         *ranges;     uint32_t nranges;    /* code sections, from the header */
    const uint8_t *nlist;      uint32_t nnlist;     /* the image's own symbol table */
    uint32_t       iundef, nundef;
    const char    *strs;       size_t stravail;
} Img;

struct SharedCache {
    File     files[MAX_FILES];
    uint32_t nfiles;
    Map     *maps;      uint32_t nmaps;       /* sorted by address */
    ImgRec  *recs;      uint32_t nrecs;
    OrderEnt *order;                          /* recs sorted by address */
    Img     *imgs;
    uint8_t  uuid[16];
    uint64_t base, size;
    uint32_t mapping_offset;                  /* header size of the main file */
    char     path[1024];
    const char *name;
    /* local symbols info (old main-file layout or .symbols) */
    bool     has_local;
    bool     entries64;
    const uint8_t *l_nlist; uint32_t l_nnlist;
    const char    *l_str;   uint32_t l_strsize;
    const uint8_t *l_entries; uint32_t l_nentries;
    uint32_t export_visits;
    Arena    arena;
};

static uint32_t sc_rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

const char *shared_cache_error_string(SharedCacheError e) {
    switch (e) {
    case SHARED_CACHE_OK:         return "ok";
    case SHARED_CACHE_ERR_IO:     return "cannot open or map the cache file";
    case SHARED_CACHE_ERR_FORMAT: return "not a shared cache, or a damaged one";
    case SHARED_CACHE_ERR_UUID:   return "the cache file has another UUID";
    case SHARED_CACHE_ERR_MEMORY: return "out of memory";
    }
    return "?";
}

/* ----------------------------------------------------------------- files */

static bool map_file(const char *path, File *f) {
    const void *p = NULL;
    uint64_t size = 0;
    if (os_file_map(path, &p, &size) != OS_OK) return false;
    if (size < 0x70 || size > SIZE_MAX) { os_file_unmap(p, size); return false; }
    f->data = p;
    f->size = (size_t)size;
    return true;
}

/* Magic "dyld_v1"; the header must hold the UUID. */
static bool header_ok(const File *f) {
    if (f->size < 0x70 || memcmp(f->data, "dyld_v1", 7) != 0) return false;
    uint32_t mo = sc_rd32(f->data + H_MAPPING_OFF);
    return mo >= H_UUID + 16 && mo <= f->size;
}

static bool have(uint32_t mo, uint32_t end) { return mo >= end; }

const char *const *shared_cache_default_dirs(void) {
    static const char *const dirs[] = {
        "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld",
        "/System/Cryptexes/OS/System/Library/dyld",
        "/System/Library/dyld",
        "/System/DriverKit/System/Library/dyld",
        NULL
    };
    return dirs;
}

bool shared_cache_find(const char *const *dirs, const uint8_t uuid[16], char *path, size_t cap) {
    if (!dirs) dirs = shared_cache_default_dirs();
    static const char prefix[] = "dyld_shared_cache_";
    for (; *dirs; dirs++) {
        OsDir *d = NULL;
        if (os_dir_open(*dirs, &d) != OS_OK) continue;
        const char *name;
        while ((name = os_dir_next(d, NULL)) != NULL) {
            if (strncmp(name, prefix, sizeof prefix - 1) != 0) continue;
            if (strchr(name + sizeof prefix - 1, '.') != NULL) continue; /* subcache, .map, .atlas */
            char full[1024];
            int n = snprintf(full, sizeof full, "%s/%s", *dirs, name);
            if (n <= 0 || (size_t)n >= sizeof full || (size_t)n >= cap) continue;
            OsFile fd = OS_FILE_INIT;
            if (os_file_open_read(full, 0, &fd) != OS_OK) continue;
            uint8_t h[0x70];
            size_t got = 0;
            OsError re = os_file_read_at(fd, h, sizeof h, 0, &got);
            os_file_close(&fd);
            if (re != OS_OK || got != sizeof h || memcmp(h, "dyld_v1", 7) != 0) continue;
            if (sc_rd32(h + H_MAPPING_OFF) < H_UUID + 16) continue;
            if (memcmp(h + H_UUID, uuid, 16) != 0) continue;
            memcpy(path, full, (size_t)n + 1);
            os_dir_close(&d);
            return true;
        }
        os_dir_close(&d);
    }
    return false;
}

/* ------------------------------------------------------- address mapping */

/* The bytes at unslid address addr, and how many are contiguous in the file. */
static const uint8_t *vm_span(const SharedCache *c, uint64_t addr, size_t *avail) {
    uint32_t lo = 0, hi = c->nmaps;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (c->maps[mid].addr <= addr) lo = mid + 1; else hi = mid;
    }
    if (lo == 0) return NULL;
    const Map *m = &c->maps[lo - 1];
    uint64_t d = addr - m->addr;
    if (d >= m->size) return NULL;
    const File *f = &c->files[m->file];
    if (m->fileoff > f->size || d > f->size - m->fileoff) return NULL;
    uint64_t off = m->fileoff + d;
    if (off >= f->size) return NULL;
    uint64_t a = m->size - d;
    if (a > f->size - off) a = f->size - off;
    *avail = (size_t)a;
    return f->data + off;
}

static int cmp_map(const void *a, const void *b) {
    const Map *x = a, *y = b;
    return x->addr < y->addr ? -1 : x->addr > y->addr;
}

/* The file offset of a header address inside the main file, for the 32-bit
 * local-symbol entries. */
static bool main_file_offset(const SharedCache *c, uint64_t addr, uint64_t *off) {
    for (uint32_t i = 0; i < c->nmaps; i++) {
        const Map *m = &c->maps[i];
        if (m->file == 0 && addr >= m->addr && addr - m->addr < m->size) {
            *off = m->fileoff + (addr - m->addr);
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------------ open */

static bool uuid_zero(const uint8_t *u) {
    for (int i = 0; i < 16; i++) if (u[i]) return false;
    return true;
}

static const char *path_cstr(const File *f, uint64_t off, uint32_t *len) {
    if (off >= f->size) return NULL;
    size_t rem = f->size - (size_t)off;
    if (rem > 4096) rem = 4096;
    const uint8_t *p = memchr(f->data + off, 0, rem);
    if (!p) return NULL;
    *len = (uint32_t)(p - (f->data + off));
    return (const char *)(f->data + off);
}

static void free_files(SharedCache *c) {
    for (uint32_t i = 0; i < c->nfiles; i++)
        if (c->files[i].data) os_file_unmap(c->files[i].data, c->files[i].size);
    c->nfiles = 0;
}

void shared_cache_close(SharedCache *c) {
    if (!c) return;
    free_files(c);
    arena_release(&c->arena);
    free(c);
}

static bool read_mappings(SharedCache *c, uint32_t file, uint32_t *total_out, Map *out) {
    const File *f = &c->files[file];
    uint32_t mo = sc_rd32(f->data + H_MAPPING_OFF), n = sc_rd32(f->data + H_MAPPING_COUNT);
    if (n > MAX_MAPPINGS || (uint64_t)mo + (uint64_t)n * 32 > f->size) return false;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *p = f->data + mo + (size_t)i * 32;
        if (out) {
            Map *m = &out[*total_out];
            m->addr = rd64(p); m->size = rd64(p + 8); m->fileoff = rd64(p + 16);
            m->file = file; m->pad = sc_rd32(p + 28); /* initProt */
            if (m->size == 0 || m->addr + m->size < m->addr) continue; /* empty or wraps: drop */
        }
        if (out) (*total_out)++;
    }
    if (!out) *total_out += n;
    return true;
}

static bool load_image(SharedCache *c, uint32_t idx);

static int cmp_order(const void *a, const void *b) {
    const OrderEnt *x = a, *y = b;
    return x->addr < y->addr ? -1 : x->addr > y->addr;
}

static void setup_local_info(SharedCache *c, const File *src, uint64_t off, uint64_t size) {
    if (size < 24 || off > src->size || size > src->size - off) return;
    const uint8_t *info = src->data + off;
    uint32_t nloff = sc_rd32(info), nlcount = sc_rd32(info + 4), stroff = sc_rd32(info + 8);
    uint32_t strsize = sc_rd32(info + 12), entoff = sc_rd32(info + 16), entcount = sc_rd32(info + 20);
    size_t esz = c->entries64 ? 16 : 12;
    if ((uint64_t)nloff + (uint64_t)nlcount * 16 > size) return;
    if ((uint64_t)stroff + strsize > size) return;
    if ((uint64_t)entoff + (uint64_t)entcount * esz > size) return;
    c->l_nlist = info + nloff;   c->l_nnlist = nlcount;
    c->l_str = (const char *)info + stroff; c->l_strsize = strsize;
    c->l_entries = info + entoff; c->l_nentries = entcount;
    c->has_local = true;
}

SharedCacheError shared_cache_open(SharedCache **out, const char *path, const uint8_t *uuid) {
    *out = NULL;
    SharedCache *c = calloc(1, sizeof *c);
    if (!c) return SHARED_CACHE_ERR_MEMORY;
    if (!arena_init(&c->arena, (size_t)1 << 30)) { free(c); return SHARED_CACHE_ERR_MEMORY; }
    SharedCacheError err = SHARED_CACHE_ERR_FORMAT;
    size_t plen = strlen(path);
    if (plen == 0 || plen >= sizeof c->path - 40) { err = SHARED_CACHE_ERR_IO; goto fail; }
    memcpy(c->path, path, plen + 1);
    c->name = strrchr(c->path, '/') ? strrchr(c->path, '/') + 1 : c->path;

    if (!map_file(c->path, &c->files[0])) { err = SHARED_CACHE_ERR_IO; goto fail; }
    c->nfiles = 1;
    const File *mf = &c->files[0];
    if (!header_ok(mf)) goto fail;
    uint32_t mo = sc_rd32(mf->data + H_MAPPING_OFF);
    c->mapping_offset = mo;
    memcpy(c->uuid, mf->data + H_UUID, 16);
    if (uuid && memcmp(uuid, c->uuid, 16) != 0) { err = SHARED_CACHE_ERR_UUID; goto fail; }

    /* Subcaches. */
    if (have(mo, H_SUBCACHE_OFF + 8)) {
        uint32_t so = sc_rd32(mf->data + H_SUBCACHE_OFF), sn = sc_rd32(mf->data + H_SUBCACHE_OFF + 4);
        bool v2 = mo > H_CACHE_SUBTYPE;
        size_t esz = v2 ? 56 : 24;
        if (sn > MAX_FILES - 2 || (uint64_t)so + (uint64_t)sn * esz > mf->size) goto fail;
        for (uint32_t i = 0; i < sn; i++) {
            const uint8_t *e = mf->data + so + (size_t)i * esz;
            char sub[1100];
            if (v2) {
                size_t sl = strnlen((const char *)e + 24, 32);
                if (sl == 32) goto fail;
                snprintf(sub, sizeof sub, "%s%s", c->path, (const char *)e + 24);
            } else {
                snprintf(sub, sizeof sub, "%s.%u", c->path, i + 1);
            }
            File f;
            if (!map_file(sub, &f)) continue; /* tolerated: its addresses are OUTSIDE */
            if (!header_ok(&f) || memcmp(f.data + H_UUID, e, 16) != 0) {
                os_file_unmap(f.data, f.size);
                goto fail;
            }
            c->files[c->nfiles++] = f;
        }
    }

    /* Optional .symbols file. */
    const File *symfile = NULL;
    if (have(mo, H_SYMBOL_UUID + 16) && !uuid_zero(mf->data + H_SYMBOL_UUID) && c->nfiles < MAX_FILES) {
        char sp[1100];
        snprintf(sp, sizeof sp, "%s.symbols", c->path);
        File f;
        if (map_file(sp, &f)) {
            if (header_ok(&f) && memcmp(f.data + H_UUID, mf->data + H_SYMBOL_UUID, 16) == 0) {
                c->files[c->nfiles++] = f;
                symfile = &c->files[c->nfiles - 1];
            } else {
                os_file_unmap(f.data, f.size);
            }
        }
    }
    uint32_t nmapfiles = c->nfiles - (symfile ? 1u : 0u);

    /* Mappings of every cache file (not the .symbols file). */
    uint32_t total = 0;
    for (uint32_t i = 0; i < nmapfiles; i++)
        if (!read_mappings(c, i, &total, NULL)) goto fail;
    if (total == 0 || total > MAX_MAPPINGS * 4u) goto fail;
    c->maps = arena_push(&c->arena, (size_t)total * sizeof(Map));
    if (!c->maps) { err = SHARED_CACHE_ERR_MEMORY; goto fail; }
    uint32_t kept = 0;
    for (uint32_t i = 0; i < nmapfiles; i++) read_mappings(c, i, &kept, c->maps);
    c->nmaps = kept;
    if (kept == 0) goto fail;
    qsort(c->maps, c->nmaps, sizeof(Map), cmp_map);

    /* Base and size. */
    c->base = have(mo, H_REGION_START + 8) ? rd64(mf->data + H_REGION_START) : 0;
    if (c->base == 0) {
        c->base = UINT64_MAX;
        for (uint32_t i = 0; i < c->nmaps; i++)
            if (c->maps[i].file == 0 && c->maps[i].addr < c->base) c->base = c->maps[i].addr;
        if (c->base == UINT64_MAX) goto fail;
    }
    c->size = have(mo, H_REGION_SIZE + 8) ? rd64(mf->data + H_REGION_SIZE) : 0;

    /* Local symbols: the .symbols file's header, else the main file's. */
    c->entries64 = have(mo, H_SYMBOL_UUID);
    if (symfile) {
        uint32_t smo = sc_rd32(symfile->data + H_MAPPING_OFF);
        if (have(smo, H_LOCAL_OFF + 16))
            setup_local_info(c, symfile, rd64(symfile->data + H_LOCAL_OFF), rd64(symfile->data + H_LOCAL_OFF + 8));
    } else if (have(mo, H_LOCAL_OFF + 16)) {
        setup_local_info(c, mf, rd64(mf->data + H_LOCAL_OFF), rd64(mf->data + H_LOCAL_OFF + 8));
    }

    /* Images: imagesText when the header has it, else the images array. */
    bool from_text = false;
    uint64_t io = 0, in = 0;
    if (have(mo, H_IMAGES_TEXT_OFF + 16)) {
        io = rd64(mf->data + H_IMAGES_TEXT_OFF); in = rd64(mf->data + H_IMAGES_TEXT_OFF + 8);
        from_text = in != 0;
    }
    if (!from_text) {
        if (mo > H_IMAGES_OFF) { io = sc_rd32(mf->data + H_IMAGES_OFF); in = sc_rd32(mf->data + H_IMAGES_OFF + 4); }
        else if (have(mo, H_IMAGES_OLD_OFF + 8)) { io = sc_rd32(mf->data + H_IMAGES_OLD_OFF); in = sc_rd32(mf->data + H_IMAGES_OLD_OFF + 4); }
    }
    if (in > MAX_IMAGES || io > mf->size || in * 32 > mf->size - io) goto fail;
    c->nrecs = (uint32_t)in;
    if (in) {
        c->recs = arena_push(&c->arena, (size_t)in * sizeof(ImgRec));
        c->order = arena_push(&c->arena, (size_t)in * sizeof(OrderEnt));
        c->imgs = arena_push(&c->arena, (size_t)in * sizeof(Img));
        if (!c->recs || !c->order || !c->imgs) { err = SHARED_CACHE_ERR_MEMORY; goto fail; }
        memset(c->recs, 0, (size_t)in * sizeof(ImgRec));
        memset(c->imgs, 0, (size_t)in * sizeof(Img));
    }
    bool sorted = true;
    for (uint32_t i = 0; i < c->nrecs; i++) {
        const uint8_t *e = mf->data + io + (size_t)i * 32;
        ImgRec *r = &c->recs[i];
        uint64_t pathoff;
        if (from_text) {
            memcpy(r->uuid, e, 16); r->has_uuid = true;
            r->addr = rd64(e + 16); r->text_size = sc_rd32(e + 24); pathoff = sc_rd32(e + 28);
        } else {
            r->addr = rd64(e); pathoff = sc_rd32(e + 24);
        }
        r->path = path_cstr(mf, pathoff, &r->path_len);
        if (!r->path) { r->path = ""; r->path_len = 0; }
        c->order[i].addr = r->addr; c->order[i].idx = i;
        if (i && r->addr < c->recs[i - 1].addr) sorted = false;
    }
    if (!sorted) qsort(c->order, c->nrecs, sizeof(OrderEnt), cmp_order);
    if (!from_text) /* sizes from the headers' __TEXT */
        for (uint32_t i = 0; i < c->nrecs; i++)
            if (load_image(c, i)) { /* load_image stored the size */ }

    *out = c;
    return SHARED_CACHE_OK;
fail:
    shared_cache_close(c);
    return err;
}

const uint8_t *shared_cache_uuid(const SharedCache *c) { return c->uuid; }
const char    *shared_cache_name(const SharedCache *c) { return c->name; }
uint64_t       shared_cache_base(const SharedCache *c) { return c->base; }
uint32_t       shared_cache_file_count(const SharedCache *c) { return c->nfiles; }
bool           shared_cache_has_local_symbols(const SharedCache *c) { return c->has_local; }

uint64_t shared_cache_size(const SharedCache *c) {
    if (c->size) return c->size;
    uint64_t end = 0;
    for (uint32_t i = 0; i < c->nmaps; i++)
        if (c->maps[i].addr + c->maps[i].size > end) end = c->maps[i].addr + c->maps[i].size;
    return end > c->base ? end - c->base : 0;
}

uint32_t shared_cache_mapping_count(const SharedCache *c) { return c->nmaps; }

bool shared_cache_mapping(const SharedCache *c, uint32_t i, uint64_t *offset, uint64_t *size, bool *executable) {
    if (i >= c->nmaps || c->maps[i].addr < c->base) return false;
    *offset = c->maps[i].addr - c->base;
    *size = c->maps[i].size;
    *executable = (c->maps[i].pad & 4u) != 0;
    return true;
}

/* ---------------------------------------------------------------- images */

uint32_t shared_cache_image_count(const SharedCache *c) { return c->nrecs; }

bool shared_cache_image(const SharedCache *c, uint32_t i, SharedCacheImage *out) {
    if (i >= c->nrecs) return false;
    const ImgRec *r = &c->recs[i];
    memset(out, 0, sizeof *out);
    out->path = r->path; out->path_len = r->path_len; out->text_size = r->text_size;
    out->offset = r->addr - c->base;
    out->has_uuid = r->has_uuid;
    if (r->has_uuid) memcpy(out->uuid, r->uuid, 16);
    return true;
}

bool shared_cache_find_image(const SharedCache *c, const char *name, size_t len, uint32_t *index) {
    for (uint32_t i = 0; i < c->nrecs; i++) {
        if (c->recs[i].path_len == len && memcmp(c->recs[i].path, name, len) == 0) {
            *index = i;
            return true;
        }
    }
    return false;
}

/* Bytes of the shared __LINKEDIT at file offset off (as the image's load
 * commands count it), len bytes. */
typedef struct { uint64_t vmaddr, vmsize, fileoff; bool have; } Seg;

static const uint8_t *lk_span(const SharedCache *c, const Seg *lk, uint64_t off, uint64_t len,
                              size_t *avail) {
    if (!lk->have || off < lk->fileoff) return NULL;
    uint64_t d = off - lk->fileoff;
    if (d > lk->vmsize || len > lk->vmsize - d) return NULL;
    size_t a;
    const uint8_t *p = vm_span(c, lk->vmaddr + d, &a);
    if (!p || a < len) return NULL;
    if (avail) *avail = a;
    return p;
}

static bool sc_uleb(const uint8_t **p, const uint8_t *end, uint64_t *v) {
    uint64_t r = 0;
    unsigned shift = 0;
    while (*p < end) {
        uint8_t b = *(*p)++;
        if (shift < 64) r |= (uint64_t)(b & 0x7f) << shift;
        if (!(b & 0x80)) { *v = r; return true; }
        shift += 7;
        if (shift > 70) return false;
    }
    return false;
}

static const char *name_at(const char *strs, size_t avail, uint32_t strx, uint32_t *len) {
    if ((size_t)strx >= avail) return NULL;
    size_t rem = avail - strx;
    if (rem > SC_MAX_NAME) rem = SC_MAX_NAME;
    const char *e = memchr(strs + strx, 0, rem);
    if (!e) return NULL;
    *len = (uint32_t)(e - (strs + strx));
    return strs + strx;
}

typedef struct {
    const uint8_t *nlist; uint32_t n;
    const char *strs; size_t avail;
} ScSrc;

/* Defined code symbols of one nlist array; fills out when not NULL. */
static uint32_t scan_src(const ScSrc *s, const uint8_t *code, uint64_t text_vm, Sym *out) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < s->n; i++) {
        const uint8_t *e = s->nlist + (size_t)i * 16;
        uint8_t type = e[4], sect = e[5];
        if ((type & 0xE0) != 0 || (type & 0x0E) != 0x0E) continue;
        if (sect == 0 || !code[sect]) continue;
        uint64_t v = rd64(e + 8);
        if (v < text_vm) continue;
        uint32_t len;
        const char *nm = name_at(s->strs, s->avail, sc_rd32(e), &len);
        if (!nm || len == 0) continue;
        if (out) {
            out[count].offset = v - text_vm; out[count].name = nm;
            out[count].name_len = len; out[count].ext = type & 1u;
        }
        count++;
    }
    return count;
}

static int cmp_sym(const void *a, const void *b) {
    const Sym *x = a, *y = b;
    if (x->offset != y->offset) return x->offset < y->offset ? -1 : 1;
    size_t n = x->name_len < y->name_len ? x->name_len : y->name_len;
    int r = memcmp(x->name, y->name, n);
    if (r) return r;
    return x->name_len < y->name_len ? -1 : x->name_len > y->name_len;
}

static bool is_l_of(const Sym *a, const Sym *b) { /* a is b plus "l" */
    return a->name_len == b->name_len + 1 && a->name[a->name_len - 1] == 'l'
        && memcmp(a->name, b->name, b->name_len) == 0;
}

/* One symbol per offset: the alias rule. s is sorted by (offset, name). */
static uint32_t collapse(Sym *s, uint32_t n) {
    uint32_t w = 0;
    for (uint32_t i = 0; i < n;) {
        uint32_t j = i + 1;
        while (j < n && s[j].offset == s[i].offset) j++;
        uint32_t g = j - i < MAX_GROUP ? j - i : MAX_GROUP;
        uint32_t best = 0, best_key = 0xFFFFFFFFu;
        for (uint32_t k = 0; k < g; k++) {
            uint32_t marked = 0;
            for (uint32_t m = 0; m < g && !marked; m++) marked = is_l_of(&s[i + k], &s[i + m]);
            uint32_t key = (s[i + k].ext ? 0u : 2u) + marked;
            if (key < best_key) { best_key = key; best = k; }
        }
        s[w++] = s[i + best];
        i = j;
    }
    return w;
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static bool load_image(SharedCache *c, uint32_t idx) {
    Img *im = &c->imgs[idx];
    if (im->state) return im->state == 1;
    im->state = 2;
    ImgRec *r = &c->recs[idx];
    size_t avail;
    const uint8_t *h = vm_span(c, r->addr, &avail);
    if (!h || avail < 32 || sc_rd32(h) != MH_MAGIC_64) return false;
    uint32_t ncmds = sc_rd32(h + 16), szcmds = sc_rd32(h + 20);
    if (szcmds > avail - 32 || szcmds > MAX_CMDS_SIZE || ncmds > szcmds / 8) return false;
    im->filetype = sc_rd32(h + 12);
    im->mhflags = sc_rd32(h + 24);

    const uint8_t *lcs = h + 32, *lend = lcs + szcmds;
    Seg lk = {0, 0, 0, false};
    uint64_t text_vm = 0, text_vmsize = 0;
    bool have_text = false;
    uint8_t code[256];
    memset(code, 0, sizeof code);
    uint32_t nsect = 0, nlibs = 0, nranges = 0;
    uint32_t symoff = 0, nsyms = 0, stroff = 0, iundef = 0, nundef = 0;
    bool have_symtab = false;
    uint32_t fs_off = 0, fs_size = 0, ex_off = 0, ex_size = 0;
    bool have_ex = false;

    /* Pass 1 counts what needs an array; pass 2 stores. */
    for (int pass = 0; pass < 2; pass++) {
        const uint8_t *p = lcs;
        uint32_t li = 0, ri = 0;
        for (uint32_t i = 0; i < ncmds; i++) {
            if ((size_t)(lend - p) < 8) return false;
            uint32_t cmd = sc_rd32(p), sz = sc_rd32(p + 4);
            if (sz < 8 || sz > (size_t)(lend - p)) return false;
            if (cmd == LC_SEGMENT_64) {
                if (sz < 72) return false;
                uint32_t ns = sc_rd32(p + 64);
                if (ns > (sz - 72) / 80) return false;
                bool is_text = memcmp(p + 8, "__TEXT", 7) == 0;
                bool is_lk = memcmp(p + 8, "__LINKEDIT", 11) == 0;
                if (pass == 0) {
                    if (is_text && !have_text) { have_text = true; text_vm = rd64(p + 24); text_vmsize = rd64(p + 32); }
                    if (is_lk) { lk.vmaddr = rd64(p + 24); lk.vmsize = rd64(p + 32); lk.fileoff = rd64(p + 40); lk.have = true; }
                }
                for (uint32_t s = 0; s < ns; s++) {
                    const uint8_t *sp = p + 72 + (size_t)s * 80;
                    nsect++;
                    bool iscode = (sc_rd32(sp + 64) & SECT_CODE_FLAGS) != 0;
                    if (pass == 0 && nsect < 256) code[nsect] = iscode;
                    bool in_text = memcmp(sp + 16, "__TEXT", 7) == 0;
                    if (iscode && in_text) {
                        uint64_t a = rd64(sp + 32), sz2 = rd64(sp + 40);
                        if (pass == 0) nranges++;
                        else if (a >= text_vm && a - text_vm + sz2 >= a - text_vm) {
                            im->ranges[ri].start = a - text_vm;
                            im->ranges[ri].end = a - text_vm + sz2;
                            ri++;
                        }
                    }
                }
            } else if (cmd == LC_SYMTAB && pass == 0) {
                if (sz < 24) return false;
                symoff = sc_rd32(p + 8); nsyms = sc_rd32(p + 12); stroff = sc_rd32(p + 16);
                have_symtab = true;
            } else if (cmd == LC_DYSYMTAB && pass == 0) {
                if (sz < 32) return false;
                iundef = sc_rd32(p + 24); nundef = sc_rd32(p + 28);
            } else if (cmd == LC_FUNCTION_STARTS && pass == 0) {
                if (sz < 16) return false;
                fs_off = sc_rd32(p + 8); fs_size = sc_rd32(p + 12);
            } else if (cmd == LC_DYLD_EXPORTS_TRIE && pass == 0) {
                if (sz < 16) return false;
                ex_off = sc_rd32(p + 8); ex_size = sc_rd32(p + 12); have_ex = true;
            } else if ((cmd == LC_DYLD_INFO || cmd == LC_DYLD_INFO_ONLY) && pass == 0 && !have_ex) {
                if (sz < 48) return false;
                ex_off = sc_rd32(p + 40); ex_size = sc_rd32(p + 44); have_ex = ex_size != 0;
            } else if (cmd == LC_ID_DYLIB || cmd == 0x0C || cmd == 0x80000018u || cmd == 0x8000001Fu
                       || cmd == 0x20 || cmd == 0x80000023u) {
                if (sz < 24) return false;
                uint32_t no = sc_rd32(p + 8);
                const char *nm = NULL;
                uint32_t nl = 0;
                if (no >= 24 && no < sz) {
                    size_t rem = sz - no;
                    const uint8_t *e = memchr(p + no, 0, rem);
                    if (e) { nm = (const char *)p + no; nl = (uint32_t)(e - (p + no)); }
                }
                if (!nm) return false;
                if (cmd == LC_ID_DYLIB) {
                    if (pass == 0) { im->install_name = nm; im->install_name_len = nl; }
                } else if (pass == 0) {
                    nlibs++;
                } else {
                    im->libs[li].name = nm; im->libs[li].len = nl;
                    im->libs[li].reexport = cmd == 0x8000001Fu;
                    li++;
                }
            }
            p += sz;
        }
        if (pass == 0) {
            if (!have_text || text_vm != r->addr) return false;
            if (text_vmsize > 0xFFFFFFFFu) text_vmsize = 0xFFFFFFFFu;
            r->text_size = (uint32_t)text_vmsize;
            if (nlibs) {
                im->libs = arena_push(&c->arena, (size_t)nlibs * sizeof(Lib));
                if (!im->libs) return false;
            }
            if (nranges) {
                im->ranges = arena_push(&c->arena, (size_t)nranges * sizeof(Range));
                if (!im->ranges) return false;
            }
            im->nlibs = nlibs;
            nsect = 0;
        } else {
            im->nranges = ri;
            (void)li;
        }
    }
    /* Sort the code ranges (usually already in order). */
    for (uint32_t i = 1; i < im->nranges; i++) {
        Range t = im->ranges[i];
        uint32_t j = i;
        while (j > 0 && im->ranges[j - 1].start > t.start) { im->ranges[j] = im->ranges[j - 1]; j--; }
        im->ranges[j] = t;
    }

    /* Symbol table, in the shared linkedit. */
    ScSrc srcs[2];
    uint32_t nsrc = 0;
    if (have_symtab && nsyms <= (lk.vmsize / 16)) {
        size_t sa = 0;
        const uint8_t *nl = lk_span(c, &lk, symoff, (uint64_t)nsyms * 16, NULL);
        const uint8_t *st = lk_span(c, &lk, stroff, 1, &sa);
        if (nl && st) {
            im->nlist = nl; im->nnlist = nsyms; im->strs = (const char *)st; im->stravail = sa;
            if (iundef <= nsyms && nundef <= nsyms - iundef) { im->iundef = iundef; im->nundef = nundef; }
            srcs[nsrc].nlist = nl; srcs[nsrc].n = nsyms; srcs[nsrc].strs = (const char *)st; srcs[nsrc].avail = sa;
            nsrc++;
        }
    }
    /* Local symbols from the cache's info (main file or .symbols). */
    if (c->has_local) {
        uint64_t want;
        bool ok = true;
        if (c->entries64) want = r->addr - c->base;
        else ok = main_file_offset(c, r->addr, &want);
        for (uint32_t i = 0; ok && i < c->l_nentries; i++) {
            const uint8_t *e = c->l_entries + (size_t)i * (c->entries64 ? 16 : 12);
            uint64_t dof = c->entries64 ? rd64(e) : sc_rd32(e);
            uint32_t start = sc_rd32(e + (c->entries64 ? 8 : 4)), cnt = sc_rd32(e + (c->entries64 ? 12 : 8));
            if (dof != want) continue;
            if (start <= c->l_nnlist && cnt <= c->l_nnlist - start) {
                srcs[nsrc].nlist = c->l_nlist + (size_t)start * 16; srcs[nsrc].n = cnt;
                srcs[nsrc].strs = c->l_str; srcs[nsrc].avail = c->l_strsize;
                nsrc++;
            }
            break;
        }
    }
    uint32_t total = 0;
    for (uint32_t i = 0; i < nsrc; i++) total += scan_src(&srcs[i], code, text_vm, NULL);
    if (total) {
        im->syms = arena_push(&c->arena, (size_t)total * sizeof(Sym));
        if (!im->syms) return false;
        uint32_t w = 0;
        for (uint32_t i = 0; i < nsrc; i++) w += scan_src(&srcs[i], code, text_vm, im->syms + w);
        qsort(im->syms, w, sizeof(Sym), cmp_sym);
        im->nsyms = collapse(im->syms, w);
    }

    /* Function starts: deltas from the __TEXT address. */
    if (fs_size) {
        size_t fa;
        const uint8_t *fp = lk_span(c, &lk, fs_off, fs_size, &fa);
        if (fp) {
            uint64_t *st = arena_push(&c->arena, (size_t)fs_size * sizeof(uint64_t));
            if (!st) return false;
            const uint8_t *q = fp, *qe = fp + fs_size;
            uint32_t n = 0;
            uint64_t cur = 0;
            while (q < qe) {
                uint64_t d;
                if (!sc_uleb(&q, qe, &d) || d == 0) break;
                if (d > UINT64_MAX - cur) break;
                cur += d;
                st[n++] = cur;
            }
            im->starts = st; im->nstarts = n;
        }
    }
    if (im->nstarts == 0 && im->nsyms) {
        uint64_t *st = arena_push(&c->arena, (size_t)im->nsyms * sizeof(uint64_t));
        if (!st) return false;
        for (uint32_t i = 0; i < im->nsyms; i++) st[i] = im->syms[i].offset;
        im->starts = st; im->nstarts = im->nsyms;
    }
    /* A hostile list may be out of order. */
    for (uint32_t i = 1; i < im->nstarts; i++)
        if (im->starts[i] <= im->starts[i - 1]) { qsort(im->starts, im->nstarts, sizeof(uint64_t), cmp_u64); break; }

    if (have_ex && ex_size) {
        const uint8_t *ep = lk_span(c, &lk, ex_off, ex_size, NULL);
        if (ep) { im->exports = ep; im->exports_size = ex_size; }
    }
    im->state = 1;
    return true;
}

bool shared_cache_image_info(SharedCache *c, uint32_t index, SharedCacheImageInfo *out) {
    if (index >= c->nrecs || !load_image(c, index)) return false;
    const Img *im = &c->imgs[index];
    memset(out, 0, sizeof *out);
    out->filetype = im->filetype;
    out->install_name = im->install_name; out->install_name_len = im->install_name_len;
    out->function_count = im->nstarts; out->symbol_count = im->nsyms; out->lib_count = im->nlibs;
    return true;
}

bool shared_cache_image_functions(SharedCache *c, uint32_t index, SharedCacheFuncFn fn, void *user) {
    if (index >= c->nrecs || !load_image(c, index)) return false;
    const Img *im = &c->imgs[index];
    uint32_t a = 0;
    for (uint32_t i = 0; i < im->nstarts; i++) {
        uint64_t start = im->starts[i];
        if (i > 0 && start == im->starts[i - 1]) continue;
        const Range *rg = NULL;
        for (uint32_t r = 0; r < im->nranges; r++)
            if (start >= im->ranges[r].start && start < im->ranges[r].end) { rg = &im->ranges[r]; break; }
        if (!rg) continue;
        /* the same end as shared_cache_lookup: the next distinct start, cut at the code range */
        uint32_t j = i + 1;
        while (j < im->nstarts && im->starts[j] == start) j++;
        uint64_t end = j < im->nstarts ? im->starts[j] : UINT64_MAX;
        if (end > rg->end) end = rg->end;
        while (a < im->nsyms && im->syms[a].offset < start) a++;
        bool named = a < im->nsyms && im->syms[a].offset == start;
        if (!fn(user, start, end - start, named ? im->syms[a].name : NULL, named ? im->syms[a].name_len : 0))
            break;
    }
    return true;
}

bool shared_cache_image_lib(SharedCache *c, uint32_t index, uint32_t i, const char **name, uint32_t *len,
                            bool *reexport) {
    if (index >= c->nrecs || !load_image(c, index)) return false;
    const Img *im = &c->imgs[index];
    if (i >= im->nlibs) return false;
    *name = im->libs[i].name; *len = im->libs[i].len; *reexport = im->libs[i].reexport;
    return true;
}

bool shared_cache_image_text(SharedCache *c, uint32_t index, const uint8_t **text, uint64_t *size,
                             const uint64_t **starts, uint32_t *nstarts) {
    if (index >= c->nrecs || !load_image(c, index)) return false;
    size_t avail;
    const uint8_t *h = vm_span(c, c->recs[index].addr, &avail);
    if (!h) return false;
    *text = h;
    *size = avail < c->recs[index].text_size ? avail : c->recs[index].text_size;
    *starts = c->imgs[index].starts;
    *nstarts = c->imgs[index].nstarts;
    return true;
}

bool shared_cache_image_exports(SharedCache *c, uint32_t index, const uint8_t **trie, size_t *size) {
    if (index >= c->nrecs || !load_image(c, index)) return false;
    *trie = c->imgs[index].exports;
    *size = c->imgs[index].exports ? c->imgs[index].exports_size : 0;
    return true;
}

/* ---------------------------------------------------------------- lookup */

static bool find_image_for(const SharedCache *c, uint64_t addr, uint32_t *idx) {
    uint32_t lo = 0, hi = c->nrecs;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (c->order[mid].addr <= addr) lo = mid + 1; else hi = mid;
    }
    if (lo == 0) return false;
    uint32_t i = c->order[lo - 1].idx;
    const ImgRec *r = &c->recs[i];
    if (addr - r->addr >= r->text_size) return false;
    *idx = i;
    return true;
}

SharedCacheStatus shared_cache_lookup(SharedCache *c, uint64_t cache_offset, SharedCacheHit *hit) {
    memset(hit, 0, sizeof *hit);
    if (cache_offset > UINT64_MAX - c->base) return SHARED_CACHE_OUTSIDE;
    uint64_t addr = c->base + cache_offset;
    uint32_t idx;
    if (!find_image_for(c, addr, &idx)) return SHARED_CACHE_OUTSIDE;
    hit->image = idx;
    hit->image_offset = addr - c->recs[idx].addr;
    if (!load_image(c, idx)) return SHARED_CACHE_BAD;
    const Img *im = &c->imgs[idx];
    uint64_t off = hit->image_offset;

    const Range *rg = NULL;
    for (uint32_t i = 0; i < im->nranges; i++)
        if (off >= im->ranges[i].start && off < im->ranges[i].end) { rg = &im->ranges[i]; break; }
    if (!rg) return SHARED_CACHE_NO_FUNC;
    uint32_t lo = 0, hi = im->nstarts;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (im->starts[mid] <= off) lo = mid + 1; else hi = mid;
    }
    if (lo == 0) return SHARED_CACHE_NO_FUNC;
    uint64_t start = im->starts[lo - 1];
    uint64_t end = lo < im->nstarts ? im->starts[lo] : UINT64_MAX;
    if (end > rg->end) end = rg->end;
    if (start < rg->start || off >= end) return SHARED_CACHE_NO_FUNC;
    hit->func_start = start;
    hit->func_size = end - start;
    uint32_t a = 0, b = im->nsyms;
    while (a < b) {
        uint32_t mid = a + (b - a) / 2;
        if (im->syms[mid].offset < start) a = mid + 1; else b = mid;
    }
    if (a < im->nsyms && im->syms[a].offset == start) {
        hit->name = im->syms[a].name; hit->name_len = im->syms[a].name_len;
        return SHARED_CACHE_NAMED;
    }
    return SHARED_CACHE_UNNAMED;
}

void shared_cache_fallback(const SharedCache *c, uint64_t cache_offset, char *buf, size_t cap) {
    if (cap == 0) return;
    char suf[32];
    int sl = snprintf(suf, sizeof suf, "+0x%llx", (unsigned long long)cache_offset);
    if (sl < 0) sl = 0;
    size_t room = cap - 1 > (size_t)sl ? cap - 1 - (size_t)sl : 0;
    size_t nl = strlen(c->name);
    if (nl > room) nl = room;
    memcpy(buf, c->name, nl);
    size_t w = nl;
    for (int i = 0; i < sl && w + 1 < cap; i++) buf[w++] = suf[i];
    buf[w] = 0;
}

/* --------------------------------------------------------------- imports */

bool shared_cache_import(SharedCache *c, uint32_t image, const char *symbol, size_t len,
                         uint32_t *kind, const char **lib, uint32_t *lib_len) {
    if (image >= c->nrecs || !load_image(c, image)) return false;
    const Img *im = &c->imgs[image];
    for (uint32_t i = 0; i < im->nundef; i++) {
        const uint8_t *e = im->nlist + (size_t)(im->iundef + i) * 16;
        if ((e[4] & 0xE0) != 0 || (e[4] & 0x0E) != 0) continue; /* N_UNDF */
        uint32_t nl;
        const char *nm = name_at(im->strs, im->stravail, sc_rd32(e), &nl);
        if (!nm || nl != len || memcmp(nm, symbol, len) != 0) continue;
        uint32_t ord = e[7]; /* GET_LIBRARY_ORDINAL(n_desc) */
        *lib = ""; *lib_len = 0;
        if (!(im->mhflags & MH_TWOLEVEL)) { *kind = 3; return true; }
        if (ord == 0) { *kind = 1; return true; }
        if (ord == 0xFF) { *kind = 2; return true; }
        if (ord == 0xFE) { *kind = 3; return true; }
        if (ord > im->nlibs) return false;
        *kind = 0;
        *lib = im->libs[ord - 1].name; *lib_len = im->libs[ord - 1].len;
        return true;
    }
    return false;
}

static SharedCacheExportStatus export_walk(SharedCache *c, uint32_t image, const char *name,
                                           size_t len, uint32_t depth, SharedCacheExport *out) {
    if (depth > 8 || ++c->export_visits > 512) return SHARED_CACHE_EXPORT_NONE;
    if (image >= c->nrecs || !load_image(c, image)) return SHARED_CACHE_EXPORT_BAD;
    const Img *im = &c->imgs[image];
    MachO shim;
    memset(&shim, 0, sizeof shim);
    shim.exports = im->exports;
    shim.exports_size = im->exports_size;
    MachOExport e;
    if (im->exports && macho_export_find(&shim, name, len, &e)) {
        if (!e.reexport) {
            out->image = image; out->offset = e.offset; out->absolute = e.kind == MACHO_EXPORT_ABSOLUTE;
            return SHARED_CACHE_EXPORT_OK;
        }
        if (e.reexport_ordinal == 0 || e.reexport_ordinal > im->nlibs) return SHARED_CACHE_EXPORT_NONE;
        const Lib *l = &im->libs[e.reexport_ordinal - 1];
        uint32_t t;
        if (!shared_cache_find_image(c, l->name, l->len, &t)) return SHARED_CACHE_EXPORT_NONE;
        if (e.reexport_name_len) return export_walk(c, t, e.reexport_name, e.reexport_name_len, depth + 1, out);
        return export_walk(c, t, name, len, depth + 1, out);
    }
    SharedCacheExportStatus st = SHARED_CACHE_EXPORT_NONE;
    for (uint32_t i = 0; i < im->nlibs; i++) {
        if (!im->libs[i].reexport) continue;
        uint32_t t;
        if (!shared_cache_find_image(c, im->libs[i].name, im->libs[i].len, &t)) continue;
        SharedCacheExportStatus r = export_walk(c, t, name, len, depth + 1, out);
        if (r == SHARED_CACHE_EXPORT_OK) return r;
        if (r == SHARED_CACHE_EXPORT_BAD) st = r;
    }
    return st;
}

SharedCacheExportStatus shared_cache_export(SharedCache *c, uint32_t image, const char *symbol,
                                            size_t len, SharedCacheExport *out) {
    c->export_visits = 0;
    return export_walk(c, image, symbol, len, 0, out);
}
