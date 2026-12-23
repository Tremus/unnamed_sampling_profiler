#include "symbols/macho.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "base/os_file.h"

/* Constants of <mach-o/loader.h>, <mach-o/nlist.h>, <mach-o/fat.h>, written
 * out so this file builds on any host. Mach-O files are little-endian on every
 * architecture we read; fat headers are big-endian. The host is assumed
 * little-endian (arm64, x86_64). */
#define MH_MAGIC_64     0xFEEDFACFu
#define MH_MAGIC_32     0xFEEDFACEu
#define MH_CIGAM_64     0xCFFAEDFEu
#define MH_CIGAM_32     0xCEFAEDFEu
#define FAT_MAGIC       0xCAFEBABEu
#define FAT_MAGIC_64    0xCAFEBABFu
#define MH_TWOLEVEL     0x80u
#define MH_HEADER_SIZE  32u

#define LC_SYMTAB            0x02u
#define LC_DYSYMTAB          0x0Bu
#define LC_ID_DYLIB          0x0Du
#define LC_SEGMENT_64        0x19u
#define LC_UUID              0x1Bu
#define LC_DYLD_INFO         0x22u
#define LC_DYLD_INFO_ONLY    0x80000022u
#define LC_FUNCTION_STARTS   0x26u
#define LC_DYLD_EXPORTS_TRIE 0x80000033u
#define LC_DYLD_CHAINED_FIXUPS 0x80000034u

#define SEG_CMD_SIZE   72u
#define SECT_SIZE      80u
#define NLIST_SIZE     16u
#define S_TYPE_MASK    0xFFu
#define S_SYMBOL_STUBS 0x08u
#define S_ATTR_CODE    (0x80000000u | 0x00000400u)
#define N_STAB         0xE0u
#define N_TYPE         0x0Eu
#define N_SECT         0x0Eu
#define INDIRECT_LOCAL_OR_ABS 0xC0000000u

#define EXPORT_NAME_CAP   (1u << 20) /* longest export name the walk keeps */
#define FAT_ARCH_MAX      256u
#define UUID_CMDS_MAX     (1u << 20)
#define EXPORT_DEPTH_MAX  256u
#define EXPORT_VISIT_MAX  (1u << 22)

/* ------------------------------------------------------------- primitives */

static bool macho_in_range(uint64_t off, uint64_t len, uint64_t size) {
    return off <= size && len <= size - off;
}

static uint32_t macho_rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t macho_rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint16_t macho_rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t macho_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static uint64_t be64(const uint8_t *p) { return ((uint64_t)macho_be32(p) << 32) | macho_be32(p + 4); }

/* ULEB128 in [*p, end). False on a run past end or a value over 64 bits. */
static bool macho_uleb(const uint8_t **p, const uint8_t *end, uint64_t *out) {
    uint64_t v = 0;
    unsigned shift = 0;
    const uint8_t *q = *p;
    for (;;) {
        if (q >= end) return false;
        uint8_t b = *q++;
        uint64_t bits = b & 0x7Fu;
        if (shift >= 64) { if (bits) return false; }
        else {
            if (shift > 0 && (bits << shift) >> shift != bits) return false;
            v |= bits << shift;
        }
        shift += 7;
        if (!(b & 0x80u)) break;
        if (shift > 70) return false;
    }
    *p = q;
    *out = v;
    return true;
}

/* NUL-terminated string at p, inside [p, end). Returns its length, or -1. */
static int64_t cstr_len(const uint8_t *p, const uint8_t *end) {
    if (p >= end) return -1;
    const uint8_t *z = memchr(p, 0, (size_t)(end - p));
    return z ? (int64_t)(z - p) : -1;
}

static void *apush(Arena *a, uint64_t count, size_t elem) {
    if (count == 0) return NULL;
    if (count > (uint64_t)SIZE_MAX / elem) return NULL;
    void *p = arena_push(a, (size_t)count * elem);
    if (p) memset(p, 0, (size_t)count * elem);
    return p;
}

static int32_t ordinal_from_byte(uint32_t v, uint32_t bits) {
    if (bits == 8) return v > 0xF0u ? (int32_t)(int8_t)v : (int32_t)v;
    return v > 0xFFF0u ? (int32_t)(int16_t)v : (int32_t)v;
}

/* ------------------------------------------------------- load command scan */

typedef struct {
    const uint8_t *symtab_cmd;
    const uint8_t *dysymtab_cmd;
    const uint8_t *funcstarts_cmd;
    const uint8_t *exports_trie_cmd;
    const uint8_t *dyld_info_cmd;
    const uint8_t *chained_cmd;
    uint32_t nsegs, nsects, nlibs;
} Cmds;

static bool dylib_name(const uint8_t *cmd, uint32_t cs, const char **name, uint32_t *len) {
    *name = ""; *len = 0;
    if (cs < 24) return false;
    uint32_t off = macho_rd32(cmd + 8);
    if (off < 24 || off >= cs) return false;
    int64_t n = cstr_len(cmd + off, cmd + cs);
    if (n < 0) return false;
    *name = (const char *)(cmd + off);
    *len = (uint32_t)n;
    return true;
}

static bool is_lib_cmd(uint32_t c) {
    return c == MACHO_LC_LOAD_DYLIB || c == MACHO_LC_LOAD_WEAK_DYLIB || c == MACHO_LC_REEXPORT_DYLIB ||
           c == MACHO_LC_LAZY_LOAD_DYLIB || c == MACHO_LC_LOAD_UPWARD_DYLIB;
}

static void copy_name16(char dst[17], const uint8_t *src) {
    memcpy(dst, src, 16);
    dst[16] = 0;
}

/* One walk over the load commands. fill == 0 counts (and records the commands
 * to look at later); fill == 1 writes segments, sections and libraries. */
static MachOError scan_cmds(MachO *m, uint32_t ncmds, uint32_t sizeofcmds, Cmds *c, int fill) {
    /* pass 1 never writes past the pass-0 counts, even if the bytes changed */
    uint32_t max_segs = c->nsegs, max_sects = c->nsects, max_libs = c->nlibs;
    size_t off = MH_HEADER_SIZE;
    size_t end = (size_t)MH_HEADER_SIZE + sizeofcmds;
    uint32_t si = 0, ti = 0, li = 0;
    for (uint32_t i = 0; i < ncmds; i++) {
        if (end - off < 8) return MACHO_ERR_TRUNCATED;
        const uint8_t *p = m->data + off;
        uint32_t cmd = macho_rd32(p), cs = macho_rd32(p + 4);
        if (cs < 8 || cs > end - off) return MACHO_ERR_FORMAT;
        switch (cmd) {
        case LC_SEGMENT_64: {
            if (cs < SEG_CMD_SIZE) return MACHO_ERR_FORMAT;
            uint32_t ns = macho_rd32(p + 64);
            if (ns > (cs - SEG_CMD_SIZE) / SECT_SIZE) return MACHO_ERR_FORMAT;
            if (!fill) { c->nsegs++; c->nsects += ns; break; }
            if (si >= max_segs || ns > max_sects - ti) goto filled;
            MachOSegment *s = &m->segs[si++];
            copy_name16(s->name, p + 8);
            s->vmaddr = macho_rd64(p + 24); s->vmsize = macho_rd64(p + 32);
            s->fileoff = macho_rd64(p + 40); s->filesize = macho_rd64(p + 48);
            s->initprot = macho_rd32(p + 60);
            s->first_section = ti;
            s->section_count = ns;
            for (uint32_t k = 0; k < ns; k++) {
                const uint8_t *q = p + SEG_CMD_SIZE + (size_t)k * SECT_SIZE;
                MachOSection *t = &m->sects[ti++];
                copy_name16(t->name, q);
                copy_name16(t->segment, q + 16);
                t->addr = macho_rd64(q + 32); t->size = macho_rd64(q + 40);
                t->offset = macho_rd32(q + 48);
                t->flags = macho_rd32(q + 64);
                t->reserved1 = macho_rd32(q + 68); t->reserved2 = macho_rd32(q + 72);
            }
            if (strcmp(s->name, "__TEXT") == 0 && s->fileoff == 0 && m->image_base == 0)
                m->image_base = s->vmaddr;
            break;
        }
        case LC_UUID:
            if (!fill && cs >= 24) { m->has_uuid = true; memcpy(m->uuid, p + 8, 16); }
            break;
        case LC_SYMTAB:
            if (!fill && cs >= 24) c->symtab_cmd = p;
            break;
        case LC_DYSYMTAB:
            if (!fill && cs >= 80) c->dysymtab_cmd = p;
            break;
        case LC_FUNCTION_STARTS:
            if (!fill && cs >= 16) c->funcstarts_cmd = p;
            break;
        case LC_DYLD_EXPORTS_TRIE:
            if (!fill && cs >= 16) c->exports_trie_cmd = p;
            break;
        case LC_DYLD_INFO:
        case LC_DYLD_INFO_ONLY:
            if (!fill && cs >= 48) c->dyld_info_cmd = p;
            break;
        case LC_DYLD_CHAINED_FIXUPS:
            if (!fill && cs >= 16) c->chained_cmd = p;
            break;
        case LC_ID_DYLIB:
            if (!fill) {
                const char *n; uint32_t l;
                if (dylib_name(p, cs, &n, &l)) { m->install_name = n; m->install_name_len = l; }
            }
            break;
        default:
            if (is_lib_cmd(cmd)) {
                if (!fill) { c->nlibs++; break; }
                if (li >= max_libs) goto filled;
                MachOLib *lb = &m->libs[li++];
                dylib_name(p, cs, &lb->name, &lb->name_len);
                lb->cmd = cmd;
                lb->reexport = cmd == MACHO_LC_REEXPORT_DYLIB;
                lb->weak = cmd == MACHO_LC_LOAD_WEAK_DYLIB;
            }
            break;
        }
        off += cs;
    }
filled:
    if (fill) { m->nsegs = si; m->nsects = ti; m->nlibs = li; }
    return MACHO_OK;
}

/* ------------------------------------------------------------ symbol table */

/* Name of nlist entry n_strx; false when it leaves the string table. */
static bool nlist_name(const MachO *m, uint32_t strx, const char **name, uint32_t *len) {
    if (strx >= m->_strsize) return false;
    int64_t n = cstr_len((const uint8_t *)m->_strtab + strx, (const uint8_t *)m->_strtab + m->_strsize);
    if (n < 0) return false;
    *name = m->_strtab + strx;
    *len = (uint32_t)n;
    return true;
}

static int sym_cmp(const void *a, const void *b) {
    const MachOSymbol *x = a, *y = b;
    if (x->offset != y->offset) return x->offset < y->offset ? -1 : 1;
    if (x->nlist_index != y->nlist_index) return x->nlist_index < y->nlist_index ? -1 : 1;
    return 0;
}

static MachOError read_symbols(MachO *m, const Cmds *c, Arena *arena) {
    if (!c->symtab_cmd) return MACHO_OK;
    const uint8_t *p = c->symtab_cmd;
    uint32_t symoff = macho_rd32(p + 8), nsyms = macho_rd32(p + 12), stroff = macho_rd32(p + 16), strsize = macho_rd32(p + 20);
    if (!macho_in_range(symoff, (uint64_t)nsyms * NLIST_SIZE, m->size) || !macho_in_range(stroff, strsize, m->size))
        return MACHO_OK; /* damaged table: treat the image as stripped */
    m->_symtab = m->data + symoff;
    m->_nsymtab = nsyms;
    m->_strtab = (const char *)m->data + stroff;
    m->_strsize = strsize;

    uint32_t count = 0, k_written = 0;
    for (int pass = 0; pass < 2; pass++) {
        uint32_t k = 0;
        for (uint32_t i = 0; i < nsyms; i++) {
            const uint8_t *e = m->_symtab + (size_t)i * NLIST_SIZE;
            uint8_t type = e[4], sect = e[5];
            if ((type & N_STAB) || (type & N_TYPE) != N_SECT) continue;
            if (sect == 0 || sect > m->nsects) continue;
            uint64_t value = macho_rd64(e + 8);
            if (value < m->image_base) continue;
            const char *name; uint32_t nlen;
            if (!nlist_name(m, macho_rd32(e), &name, &nlen)) continue;
            if (pass == 1) {
                if (k >= count) break; /* the table changed under us */
                MachOSymbol *s = &m->syms[k];
                s->nlist_index = i;
                s->name = name; s->name_len = nlen;
                s->type = type; s->sect = sect; s->desc = macho_rd16(e + 6);
                s->is_code = (m->sects[sect - 1].flags & S_ATTR_CODE) != 0;
                s->offset = value - m->image_base;
            }
            k++;
        }
        if (pass == 0) {
            count = k;
            if (count == 0) return MACHO_OK;
            m->syms = apush(arena, count, sizeof *m->syms);
            if (!m->syms) return MACHO_ERR_MEMORY;
        } else {
            k_written = k;
        }
    }
    m->nsyms = k_written;
    qsort(m->syms, k_written, sizeof *m->syms, sym_cmp);
    return MACHO_OK;
}

static MachOError read_stubs(MachO *m, const Cmds *c, Arena *arena) {
    if (!c->dysymtab_cmd || !m->_symtab) return MACHO_OK;
    uint32_t indoff = macho_rd32(c->dysymtab_cmd + 56), nind = macho_rd32(c->dysymtab_cmd + 60);
    if (!macho_in_range(indoff, (uint64_t)nind * 4, m->size)) return MACHO_OK;
    const uint8_t *ind = m->data + indoff;
    bool twolevel = (m->flags & MH_TWOLEVEL) != 0;
    uint64_t total = 0;
    for (int pass = 0; pass < 2; pass++) {
        uint64_t k = 0;
        /* Every slot visited costs one unit, kept or not. Each stub names its
         * own indirect entry, so a sane image visits at most nind slots; sections
         * that overlap in the table cannot multiply the work. */
        uint64_t budget = nind;
        for (uint32_t si = 0; si < m->nsects && budget; si++) {
            const MachOSection *t = &m->sects[si];
            uint32_t ssz = t->reserved2;
            if ((t->flags & S_TYPE_MASK) != S_SYMBOL_STUBS || ssz == 0) continue;
            if (!macho_in_range(t->offset, t->size, m->size) || t->addr < m->image_base) continue;
            uint64_t n = t->size / ssz;
            for (uint64_t j = 0; j < n && budget; j++) {
                budget--;
                uint64_t idx = (uint64_t)t->reserved1 + j;
                if (idx >= nind) break;
                uint32_t sym = macho_rd32(ind + idx * 4);
                if ((sym & INDIRECT_LOCAL_OR_ABS) || sym >= m->_nsymtab) continue;
                const uint8_t *e = m->_symtab + (size_t)sym * NLIST_SIZE;
                const char *name; uint32_t nlen;
                if (!nlist_name(m, macho_rd32(e), &name, &nlen)) continue;
                if (pass == 1) {
                    if (k >= total) goto done;
                    MachOStub *s = &m->stubs[k];
                    s->symbol = name; s->symbol_len = nlen;
                    s->ordinal = twolevel ? ordinal_from_byte((uint32_t)(macho_rd16(e + 6) >> 8), 8)
                                          : MACHO_ORDINAL_FLAT;
                    s->offset = t->addr - m->image_base + j * ssz;
                    s->size = ssz;
                }
                k++;
            }
        }
    done:
        if (pass == 0) {
            total = k;
            if (total == 0) return MACHO_OK;
            m->stubs = apush(arena, total, sizeof *m->stubs);
            if (!m->stubs) return MACHO_ERR_MEMORY;
        } else {
            m->nstubs = (uint32_t)(k < total ? k : total);
        }
    }
    return MACHO_OK;
}

/* ------------------------------------------------------- function starts etc */

static MachOError read_func_starts(MachO *m, const Cmds *c, Arena *arena) {
    if (!c->funcstarts_cmd) return MACHO_OK;
    uint32_t off = macho_rd32(c->funcstarts_cmd + 8), sz = macho_rd32(c->funcstarts_cmd + 12);
    if (!macho_in_range(off, sz, m->size)) return MACHO_OK;
    const uint8_t *end = m->data + sz + off;
    uint32_t count = 0, written = 0;
    for (int pass = 0; pass < 2; pass++) {
        const uint8_t *p = m->data + off;
        uint64_t addr = 0;
        uint32_t k = 0;
        for (;;) {
            uint64_t d;
            if (!macho_uleb(&p, end, &d) || d == 0) break;
            if (addr + d < addr) break;
            addr += d;
            if (pass == 1) {
                if (k >= count) break;
                m->func_starts[k] = addr;
            }
            k++;
        }
        if (pass == 0) {
            count = k;
            if (count == 0) return MACHO_OK;
            m->func_starts = apush(arena, count, sizeof *m->func_starts);
            if (!m->func_starts) return MACHO_ERR_MEMORY;
        } else {
            written = k < count ? k : count;
        }
    }
    m->nfunc_starts = written;
    return MACHO_OK;
}

static MachOError read_imports(MachO *m, const Cmds *c, Arena *arena) {
    if (!c->chained_cmd) return MACHO_OK;
    uint32_t off = macho_rd32(c->chained_cmd + 8), sz = macho_rd32(c->chained_cmd + 12);
    if (!macho_in_range(off, sz, m->size) || sz < 28) return MACHO_OK;
    const uint8_t *h = m->data + off;
    uint32_t imports_off = macho_rd32(h + 8), syms_off = macho_rd32(h + 12), n = macho_rd32(h + 16);
    uint32_t ifmt = macho_rd32(h + 20), symfmt = macho_rd32(h + 24);
    uint32_t stride = ifmt == 1 ? 4 : ifmt == 2 ? 8 : ifmt == 3 ? 16 : 0;
    if (symfmt != 0) return MACHO_OK; /* zlib-compressed names: not supported */
    if (!stride || n == 0) return MACHO_OK;
    if (!macho_in_range(imports_off, (uint64_t)n * stride, sz) || syms_off > sz) return MACHO_OK;
    m->imports = apush(arena, n, sizeof *m->imports);
    if (!m->imports) return MACHO_ERR_MEMORY;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *e = h + imports_off + (size_t)i * stride;
        uint32_t name_off;
        MachOImport *im = &m->imports[i];
        if (ifmt == 3) {
            uint64_t v = macho_rd64(e);
            im->ordinal = ordinal_from_byte((uint32_t)(v & 0xFFFFu), 16);
            im->weak_import = (v >> 16) & 1;
            name_off = (uint32_t)(v >> 32);
        } else {
            uint32_t v = macho_rd32(e);
            im->ordinal = ordinal_from_byte(v & 0xFFu, 8);
            im->weak_import = (v >> 8) & 1;
            name_off = v >> 9;
        }
        /* The slot stays even when the name is bad: binds refer to the index. */
        im->name = "";
        im->name_len = 0;
        if (name_off >= sz - syms_off) continue;
        int64_t len = cstr_len(h + syms_off + name_off, h + sz);
        if (len < 0) continue;
        im->name = (const char *)(h + syms_off + name_off);
        im->name_len = (uint32_t)len;
    }
    m->nimports = n;
    return MACHO_OK;
}

static void find_exports(MachO *m, const Cmds *c) {
    uint32_t off = 0, sz = 0;
    if (c->exports_trie_cmd) { off = macho_rd32(c->exports_trie_cmd + 8); sz = macho_rd32(c->exports_trie_cmd + 12); }
    else if (c->dyld_info_cmd) { off = macho_rd32(c->dyld_info_cmd + 40); sz = macho_rd32(c->dyld_info_cmd + 44); }
    if (sz == 0 || !macho_in_range(off, sz, m->size)) return;
    m->exports = m->data + off;
    m->exports_size = sz;
}

/* -------------------------------------------------------- parse one slice */

static MachOError parse_slice(MachO *m, uint32_t want_cpu, Arena *arena) {
    if (m->size < MH_HEADER_SIZE) return MACHO_ERR_TRUNCATED;
    uint32_t magic = macho_rd32(m->data);
    if (magic == MH_MAGIC_32 || magic == MH_CIGAM_32 || magic == MH_CIGAM_64) return MACHO_ERR_ARCH;
    if (magic != MH_MAGIC_64) return MACHO_ERR_FORMAT;
    m->cputype = macho_rd32(m->data + 4);
    m->cpusubtype = macho_rd32(m->data + 8);
    m->filetype = macho_rd32(m->data + 12);
    uint32_t ncmds = macho_rd32(m->data + 16), sizeofcmds = macho_rd32(m->data + 20);
    m->flags = macho_rd32(m->data + 24);
    if (want_cpu && m->cputype != want_cpu) return MACHO_ERR_ARCH;
    if (!macho_in_range(MH_HEADER_SIZE, sizeofcmds, m->size)) return MACHO_ERR_TRUNCATED;
    if (ncmds > sizeofcmds / 8) return MACHO_ERR_FORMAT;

    Cmds c;
    memset(&c, 0, sizeof c);
    MachOError e = scan_cmds(m, ncmds, sizeofcmds, &c, 0);
    if (e) return e;
    m->segs = apush(arena, c.nsegs, sizeof *m->segs);
    m->sects = apush(arena, c.nsects, sizeof *m->sects);
    m->libs = apush(arena, c.nlibs, sizeof *m->libs);
    if ((c.nsegs && !m->segs) || (c.nsects && !m->sects) || (c.nlibs && !m->libs)) return MACHO_ERR_MEMORY;
    m->nsegs = c.nsegs; m->nsects = c.nsects; m->nlibs = c.nlibs;
    e = scan_cmds(m, ncmds, sizeofcmds, &c, 1);
    if (e) return e;

    if ((e = read_symbols(m, &c, arena))) return e;
    if ((e = read_stubs(m, &c, arena))) return e;
    if ((e = read_func_starts(m, &c, arena))) return e;
    if ((e = read_imports(m, &c, arena))) return e;
    find_exports(m, &c);
    return MACHO_OK;
}

/* A byte source: caller memory, or an open file read with os_file_read_at. */
typedef struct {
    const uint8_t *mem;
    OsFile         file;
    uint64_t       size;
} Src;

static bool src_read(const Src *s, uint64_t off, void *dst, size_t len) {
    if (!macho_in_range(off, len, s->size)) return false;
    if (s->mem) { memcpy(dst, s->mem + off, len); return true; }
    size_t got = 0;
    return os_file_read_at(s->file, dst, len, off, &got) == OS_OK && got == len;
}

/* LC_UUID of the thin Mach-O slice [off, off+sz) of src. */
static bool macho_slice_uuid(const Src *src, uint64_t off, uint64_t sz, uint8_t out[16]) {
    uint8_t h[MH_HEADER_SIZE];
    if (sz < MH_HEADER_SIZE || !src_read(src, off, h, sizeof h)) return false;
    if (macho_rd32(h) != MH_MAGIC_64) return false;
    uint32_t ncmds = macho_rd32(h + 16), soc = macho_rd32(h + 20);
    if (soc > sz - MH_HEADER_SIZE || soc > UUID_CMDS_MAX) return false;
    uint8_t *buf = malloc(soc ? soc : 1);
    if (!buf) return false;
    bool found = false;
    if (src_read(src, off + MH_HEADER_SIZE, buf, soc)) {
        size_t pos = 0;
        for (uint32_t i = 0; i < ncmds && soc - pos >= 8; i++) {
            uint32_t cmd = macho_rd32(buf + pos), cs = macho_rd32(buf + pos + 4);
            if (cs < 8 || cs > soc - pos) break;
            if (cmd == LC_UUID && cs >= 24) { memcpy(out, buf + pos + 8, 16); found = true; break; }
            pos += cs;
        }
    }
    free(buf);
    return found;
}

/* Pick the slice of a fat file by the rules of MachOWant, or take the file
 * whole. Sets the slice's offset and size in src. */
static MachOError pick_slice(const Src *src, const MachOWant *want, uint32_t cpu,
                             uint64_t *slice_off, uint64_t *slice_size) {
    *slice_off = 0;
    *slice_size = src->size;
    if (src->size < 8) return src->size < 4 ? MACHO_ERR_TRUNCATED : MACHO_ERR_FORMAT;
    uint8_t h[8];
    if (!src_read(src, 0, h, 8)) return MACHO_ERR_IO;
    uint32_t magic = macho_be32(h);
    if (magic != FAT_MAGIC && magic != FAT_MAGIC_64) return MACHO_OK;
    bool is64 = magic == FAT_MAGIC_64;
    size_t esz = is64 ? 32 : 20;
    uint32_t n = macho_be32(h + 4);
    if (n > (src->size - 8) / esz) return MACHO_ERR_TRUNCATED;
    if (n > FAT_ARCH_MAX) return MACHO_ERR_FORMAT;
    int best = -1;
    uint64_t best_off = 0, best_sz = 0;
    bool cpu_seen = false;
    for (uint32_t i = 0; i < n; i++) {
        uint8_t a[32];
        if (!src_read(src, 8 + (uint64_t)i * esz, a, esz)) return MACHO_ERR_IO;
        if (macho_be32(a) != cpu) continue;
        cpu_seen = true;
        uint64_t off = is64 ? be64(a + 8) : macho_be32(a + 8);
        uint64_t sz = is64 ? be64(a + 16) : macho_be32(a + 12);
        if (!macho_in_range(off, sz, src->size)) continue;
        int score = 0;
        if (want && want->use_subtype) {
            uint32_t sub = macho_be32(a + 4);
            if (sub == want->cpusubtype) score += 20;
            else if ((sub & 0x00FFFFFFu) == (want->cpusubtype & 0x00FFFFFFu)) score += 10;
        }
        if (want && want->uuid) {
            uint8_t u[16];
            if (macho_slice_uuid(src, off, sz, u) && memcmp(u, want->uuid, 16) == 0) score += 100;
        }
        if (score > best) { best = score; best_off = off; best_sz = sz; }
    }
    if (best < 0) return cpu_seen ? MACHO_ERR_TRUNCATED : MACHO_ERR_ARCH;
    *slice_off = best_off;
    *slice_size = best_sz;
    return MACHO_OK;
}

/* Common path: pick, make the slice addressable (a view of caller memory or a
 * private heap copy read from the file), parse. */
static MachOError open_src(MachO *m, const Src *src, const MachOWant *want, Arena *arena) {
    memset(m, 0, sizeof *m);
    uint32_t cpu = want && want->cputype ? want->cputype : MACHO_CPU_HOST;
    uint64_t off, sz;
    MachOError e = pick_slice(src, want, cpu, &off, &sz);
    if (e) return e;
    m->file_size = (size_t)src->size;
    m->slice_offset = off;
    m->size = (size_t)sz;
    if (src->mem) {
        m->file = src->mem;
        m->data = src->mem + off;
    } else {
        if (sz > (uint64_t)SIZE_MAX - 1) return MACHO_ERR_MEMORY;
        m->_owned = malloc(m->size ? m->size : 1);
        if (!m->_owned) { memset(m, 0, sizeof *m); return MACHO_ERR_MEMORY; }
        m->data = m->_owned;
        if (!src_read(src, off, m->_owned, m->size)) {
            free(m->_owned);
            memset(m, 0, sizeof *m);
            return MACHO_ERR_TRUNCATED; /* the file shrank, or a read failed */
        }
    }
    e = parse_slice(m, cpu, arena);
    if (e) { free(m->_owned); memset(m, 0, sizeof *m); }
    return e;
}

MachOError macho_open_mem(MachO *m, const void *data, size_t size, const MachOWant *want, Arena *arena) {
    Src src = { data, OS_FILE_INIT, size };
    return open_src(m, &src, want, arena);
}

MachOError macho_open(MachO *m, const char *path, const MachOWant *want, Arena *arena) {
    memset(m, 0, sizeof *m);
    OsFile f = OS_FILE_INIT;
    if (os_file_open_read(path, OS_OPEN_REGULAR, &f) != OS_OK) return MACHO_ERR_IO;
    uint64_t size = 0;
    if (os_file_size(f, &size) != OS_OK) { os_file_close(&f); return MACHO_ERR_IO; }
    if (size < 8) { os_file_close(&f); return MACHO_ERR_TRUNCATED; }
    Src src = { NULL, f, size };
    MachOError e = open_src(m, &src, want, arena);
    os_file_close(&f);
    return e;
}

void macho_close(MachO *m) {
    free(m->_owned);
    memset(m, 0, sizeof *m);
}

const char *macho_error_string(MachOError e) {
    switch (e) {
    case MACHO_OK:            return "ok";
    case MACHO_ERR_IO:        return "cannot open or map file";
    case MACHO_ERR_TRUNCATED: return "file truncated";
    case MACHO_ERR_FORMAT:    return "not a valid Mach-O file";
    case MACHO_ERR_ARCH:      return "no slice for this architecture";
    case MACHO_ERR_MEMORY:    return "out of memory";
    }
    return "?";
}

/* ----------------------------------------------------------------- queries */

const MachOSection *macho_section_for_addr(const MachO *m, uint64_t addr) {
    for (uint32_t i = 0; i < m->nsects; i++) {
        const MachOSection *s = &m->sects[i];
        if (addr >= s->addr && addr - s->addr < s->size) return s;
    }
    return NULL;
}

uint64_t macho_function_end(const MachO *m, uint32_t i) {
    if (i >= m->nfunc_starts) return 0;
    if (i + 1 < m->nfunc_starts) return m->func_starts[i + 1];
    const MachOSection *s = macho_section_for_addr(m, m->image_base + m->func_starts[i]);
    if (!s) return 0;
    return s->addr - m->image_base + s->size;
}

/* ------------------------------------------------------------ export trie */

/* Decode the terminal info of a node. [p, tend) is the terminal data. */
static bool read_terminal(const MachO *m, const uint8_t *p, const uint8_t *tend, MachOExport *e) {
    memset(e, 0, sizeof *e);
    if (!macho_uleb(&p, tend, &e->flags)) return false;
    e->kind = (uint32_t)(e->flags & 3u);
    if (e->flags & MACHO_EXPORT_FLAG_REEXPORT) {
        e->reexport = true;
        if (!macho_uleb(&p, tend, &e->reexport_ordinal)) return false;
        int64_t n = cstr_len(p, tend);
        if (n < 0) return false;
        e->reexport_name = (const char *)p;
        e->reexport_name_len = (uint32_t)n;
        return true;
    }
    if (!macho_uleb(&p, tend, &e->offset)) return false;
    if (e->flags & MACHO_EXPORT_FLAG_STUB_AND_RESOLVER) {
        e->has_resolver = true;
        if (!macho_uleb(&p, tend, &e->resolver_offset)) return false;
    }
    (void)m;
    return true;
}

/* A node: terminal size and data, then the child count at tend. */
typedef struct {
    const uint8_t *term;   /* terminal data, or NULL when terminalSize == 0 */
    const uint8_t *tend;
    const uint8_t *child;  /* first child edge */
    uint32_t       nchild;
} Node;

static bool node_at(const MachO *m, uint64_t off, Node *n) {
    if (off >= m->exports_size) return false;
    const uint8_t *p = m->exports + off, *end = m->exports + m->exports_size;
    uint64_t tsize;
    if (!macho_uleb(&p, end, &tsize) || tsize > (uint64_t)(end - p)) return false;
    n->term = tsize ? p : NULL;
    n->tend = p + tsize;
    p += tsize;
    if (p >= end) return false;
    n->nchild = *p++;
    n->child = p;
    return true;
}

/* Next child edge: label and target offset. Advances *p. */
static bool edge_next(const MachO *m, const uint8_t **p, const char **label, uint32_t *llen, uint64_t *next) {
    const uint8_t *end = m->exports + m->exports_size;
    int64_t n = cstr_len(*p, end);
    if (n < 0) return false;
    *label = (const char *)*p;
    *llen = (uint32_t)n;
    *p += n + 1;
    return macho_uleb(p, end, next);
}

bool macho_export_find(const MachO *m, const char *name, size_t name_len, MachOExport *out) {
    if (!m->exports) return false;
    uint64_t off = 0;
    size_t pos = 0;
    for (size_t step = 0; step <= name_len; step++) {
        Node n;
        if (!node_at(m, off, &n)) return false;
        if (pos == name_len) return n.term && read_terminal(m, n.term, n.tend, out);
        const uint8_t *p = n.child;
        bool matched = false;
        for (uint32_t i = 0; i < n.nchild; i++) {
            const char *label; uint32_t llen; uint64_t next;
            if (!edge_next(m, &p, &label, &llen, &next)) return false;
            if (llen > 0 && llen <= name_len - pos && memcmp(label, name + pos, llen) == 0) {
                off = next;
                pos += llen;
                matched = true;
                break;
            }
        }
        if (!matched) return false;
    }
    return false;
}

typedef struct {
    const MachO  *m;
    MachOExportFn fn;
    void         *user;
    uint32_t      visits;
    size_t        cap;      /* name buffer size */
    bool          stop;
    bool          skipped;  /* a subtree was left out: name too long */
    char         *name;
} WalkCtx;

static bool walk_node(WalkCtx *w, uint64_t off, uint32_t depth, size_t len) {
    if (depth > EXPORT_DEPTH_MAX || ++w->visits > EXPORT_VISIT_MAX) return false;
    Node n;
    if (!node_at(w->m, off, &n)) return false;
    if (n.term) {
        MachOExport e;
        if (!read_terminal(w->m, n.term, n.tend, &e)) return false;
        if (!w->fn(w->user, w->name, (uint32_t)len, &e)) { w->stop = true; return true; }
    }
    const uint8_t *p = n.child;
    for (uint32_t i = 0; i < n.nchild; i++) {
        const char *label; uint32_t llen; uint64_t next;
        if (!edge_next(w->m, &p, &label, &llen, &next)) return false;
        if (llen >= w->cap - len) { w->skipped = true; continue; }
        memcpy(w->name + len, label, llen);
        w->name[len + llen] = 0;
        if (!walk_node(w, next, depth + 1, len + llen)) return false;
        if (w->stop) return true;
    }
    return true;
}

bool macho_exports_walk(const MachO *m, MachOExportFn fn, void *user) {
    if (!m->exports) return true;
    /* A name in a tree-shaped trie is shorter than the trie; a cycle can only
     * make it longer, and the depth limit stops that. */
    size_t cap = m->exports_size < EXPORT_NAME_CAP ? m->exports_size : EXPORT_NAME_CAP;
    WalkCtx w;
    w.m = m; w.fn = fn; w.user = user; w.visits = 0; w.stop = false; w.skipped = false;
    w.cap = cap + 1;
    w.name = malloc(w.cap);
    if (!w.name) return false;
    w.name[0] = 0;
    bool ok = walk_node(&w, 0, 0, 0);
    free(w.name);
    return ok && !w.skipped;
}
