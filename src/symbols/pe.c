#include "symbols/pe.h"

#include <stdlib.h>
#include <string.h>

#include "base/os_file.h"

/* Layouts used (PE/COFF specification), all little-endian:
 *   DOS header: "MZ", e_lfanew at 0x3C.
 *   at e_lfanew: "PE\0\0", COFF header (20 bytes) at +4, optional header at +24.
 *   COFF: Machine u16, NumberOfSections u16 @2, TimeDateStamp u32 @4, SizeOfOptionalHeader u16 @16,
 *         Characteristics u16 @18.
 *   Optional header: Magic u16 (0x10B PE32, 0x20B PE32+), AddressOfEntryPoint @16, ImageBase (u32 @28 or
 *         u64 @24), SizeOfImage @56, SizeOfHeaders @60, NumberOfRvaAndSizes (@92, or @108), directories
 *         (RVA u32, size u32) after it.
 *   Section header: 40 bytes, Name[8], VirtualSize @8, VirtualAddress @12, SizeOfRawData @16,
 *         PointerToRawData @20, Characteristics @36. */

#define PE_MAX_SECTIONS   96u            /* the limit Windows' loader enforces */
#define MAX_READ       0x7FFFFFFFu    /* pe_open refuses larger files */
#define DIR_EXPORT     0u
#define DIR_EXCEPTION  3u
#define DIR_DEBUG      6u
#define CHAIN_LIMIT    16u
#define MAX_PATH_BYTES 32768u         /* longest PDB path taken */

static uint32_t pe_rd16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t pe_rd32(const uint8_t *p) { return pe_rd16(p) | pe_rd16(p + 2) << 16; }
static uint64_t pe_rd64(const uint8_t *p) { return (uint64_t)pe_rd32(p) | (uint64_t)pe_rd32(p + 4) << 32; }

/* [off, off + len) inside a buffer of size bytes, without overflow. */
static bool pe_in_range(size_t size, uint64_t off, uint64_t len) {
    return off <= size && len <= size - off;
}

const char *pe_error_string(PeError e) {
    switch (e) {
    case PE_OK:            return "ok";
    case PE_ERR_IO:        return "cannot read the file";
    case PE_ERR_TRUNCATED: return "the file is truncated";
    case PE_ERR_FORMAT:    return "not a valid PE image";
    case PE_ERR_MEMORY:    return "out of memory";
    }
    return "unknown error";
}

const PeSection *pe_section_for_rva(const Pe *p, uint32_t rva) {
    for (uint32_t i = 0; i < p->nsects; i++) {
        const PeSection *s = &p->sects[i];
        uint32_t span = s->vsize ? s->vsize : s->raw_size;
        if (rva >= s->rva && rva - s->rva < span) return s;
    }
    return NULL;
}

const uint8_t *pe_rva_ptr(const Pe *p, uint32_t rva, uint64_t len) {
    for (uint32_t i = 0; i < p->nsects; i++) {
        const PeSection *s = &p->sects[i];
        if (rva < s->rva) continue;
        uint64_t d = (uint64_t)rva - s->rva;
        if (d < s->raw_size && len <= s->raw_size - d) {
            if (!pe_in_range(p->file_size, (uint64_t)s->raw_offset + d, len)) return NULL;
            return p->file + s->raw_offset + d;
        }
    }
    uint64_t hdr = p->size_of_headers < p->file_size ? p->size_of_headers : p->file_size;
    if (pe_in_range((size_t)hdr, rva, len)) return p->file + rva;
    return NULL;
}

/* NUL-terminated string at rva; NULL when it does not end inside the file data of its section. */
static const char *str_at(const Pe *p, uint32_t rva, uint32_t *len, size_t max) {
    const uint8_t *s = pe_rva_ptr(p, rva, 1);
    if (!s) return NULL;
    /* the readable bytes from s to the end of its backing */
    size_t avail = (size_t)(p->file + p->file_size - s);
    for (uint32_t i = 0; i < p->nsects; i++) {
        const PeSection *sc = &p->sects[i];
        if (rva >= sc->rva && rva - sc->rva < sc->raw_size) {
            size_t left = sc->raw_size - (rva - sc->rva);
            if (left < avail) avail = left;
            break;
        }
    }
    if (avail > max) avail = max;
    const void *z = memchr(s, 0, avail);
    if (!z) return NULL;
    *len = (uint32_t)((const uint8_t *)z - s);
    return (const char *)s;
}

static void *pe_apush(Arena *a, uint32_t count, size_t elem) {
    if (count == 0 || count > SIZE_MAX / elem) return NULL;
    return arena_push(a, (size_t)count * elem);
}

/* ---- headers ------------------------------------------------------------------------------- */

typedef struct {
    uint32_t rva, size;
} DataDir;

static PeError read_headers(Pe *p, DataDir dirs[16], uint32_t *ndirs, Arena *arena) {
    const uint8_t *f = p->file;
    size_t n = p->file_size;
    if (n < 0x40) return n >= 2 && f[0] == 'M' && f[1] == 'Z' ? PE_ERR_TRUNCATED : PE_ERR_FORMAT;
    if (f[0] != 'M' || f[1] != 'Z') return PE_ERR_FORMAT;
    uint32_t pe = pe_rd32(f + 0x3C);
    if (!pe_in_range(n, pe, 24)) return PE_ERR_TRUNCATED;
    if (memcmp(f + pe, "PE\0\0", 4) != 0) return PE_ERR_FORMAT;

    const uint8_t *coff = f + pe + 4;
    p->machine = pe_rd16(coff);
    uint32_t nsec = pe_rd16(coff + 2);
    p->timestamp = pe_rd32(coff + 4);
    uint32_t optsz = pe_rd16(coff + 16);
    p->characteristics = pe_rd16(coff + 18);
    if (nsec == 0 || nsec > PE_MAX_SECTIONS) return PE_ERR_FORMAT;
    if (optsz < 96) return PE_ERR_FORMAT;
    uint64_t opt = (uint64_t)pe + 24;
    if (!pe_in_range(n, opt, optsz)) return PE_ERR_TRUNCATED;
    const uint8_t *o = f + opt;

    uint32_t magic = pe_rd16(o);
    uint32_t dir_off, cnt_off;
    if (magic == 0x20B) {
        p->is_pe32plus = true;
        if (optsz < 112) return PE_ERR_FORMAT;
        p->image_base = pe_rd64(o + 24);
        cnt_off = 108;
        dir_off = 112;
    } else if (magic == 0x10B) {
        p->image_base = pe_rd32(o + 28);
        cnt_off = 92;
        dir_off = 96;
    } else {
        return PE_ERR_FORMAT;
    }
    p->entry_rva = pe_rd32(o + 16);
    p->size_of_image = pe_rd32(o + 56);
    p->size_of_headers = pe_rd32(o + 60);
    if (p->size_of_image == 0 || p->size_of_headers > p->size_of_image) return PE_ERR_FORMAT;

    uint32_t nd = pe_rd32(o + cnt_off);
    uint32_t room = (optsz - dir_off) / 8;
    if (nd > 16) nd = 16;
    if (nd > room) nd = room;
    for (uint32_t i = 0; i < 16; i++) {
        dirs[i].rva = dirs[i].size = 0;
        if (i < nd) {
            dirs[i].rva = pe_rd32(o + dir_off + 8 * i);
            dirs[i].size = pe_rd32(o + dir_off + 8 * i + 4);
        }
    }
    *ndirs = nd;

    uint64_t sec = opt + optsz;
    if (!pe_in_range(n, sec, (uint64_t)nsec * 40)) return PE_ERR_TRUNCATED;
    p->sects = pe_apush(arena, nsec, sizeof *p->sects);
    if (!p->sects) return PE_ERR_MEMORY;
    p->nsects = nsec;
    for (uint32_t i = 0; i < nsec; i++) {
        const uint8_t *s = f + sec + 40 * (uint64_t)i;
        PeSection *d = &p->sects[i];
        memcpy(d->name, s, 8);
        d->name[8] = 0;
        d->vsize = pe_rd32(s + 8);
        d->rva = pe_rd32(s + 12);
        d->raw_size = pe_rd32(s + 16);
        d->raw_offset = pe_rd32(s + 20);
        d->characteristics = pe_rd32(s + 36);
        if (d->rva >= p->size_of_image) return PE_ERR_FORMAT;
        if (d->raw_size == 0) continue;
        if (!pe_in_range(n, d->raw_offset, d->raw_size)) return PE_ERR_TRUNCATED;
    }
    return PE_OK;
}

/* ---- exports ------------------------------------------------------------------------------- */

static PeError read_exports(Pe *p, const DataDir *d, Arena *arena) {
    if (d->rva == 0 || d->size == 0) return PE_OK;
    const uint8_t *e = pe_rva_ptr(p, d->rva, 40);
    if (!e || d->size < 40) { p->damaged |= PE_DAMAGED_EXPORTS; return PE_OK; }
    p->export_dir_rva = d->rva;
    p->export_dir_size = d->size;
    uint32_t base = pe_rd32(e + 16);
    uint32_t nfuncs = pe_rd32(e + 20);
    uint32_t nnames = pe_rd32(e + 24);
    uint32_t aof = pe_rd32(e + 28), aon = pe_rd32(e + 32), aoo = pe_rd32(e + 36);
    if (nfuncs == 0) return PE_OK;
    if (base > UINT32_MAX - nfuncs) { p->damaged |= PE_DAMAGED_EXPORTS; return PE_OK; }   /* ordinals would wrap */
    /* the tables must lie in the file; that also bounds the counts by the file size */
    const uint8_t *funcs = pe_rva_ptr(p, aof, (uint64_t)nfuncs * 4);
    const uint8_t *names = nnames ? pe_rva_ptr(p, aon, (uint64_t)nnames * 4) : NULL;
    const uint8_t *ords = nnames ? pe_rva_ptr(p, aoo, (uint64_t)nnames * 2) : NULL;
    if (!funcs || (nnames && (!names || !ords))) { p->damaged |= PE_DAMAGED_EXPORTS; return PE_OK; }

    /* the table may be large and mostly empty: size the result by the slots in use */
    uint32_t used = 0;
    for (uint32_t i = 0; i < nfuncs; i++)
        if (pe_rd32(funcs + 4 * (size_t)i) != 0) used++;
    if (used == 0) return PE_OK;
    PeExport *out = pe_apush(arena, used, sizeof *out);
    if (!out) return PE_ERR_MEMORY;
    memset(out, 0, (size_t)used * sizeof *out);
    uint32_t count = 0;
    for (uint32_t i = 0; i < nfuncs; i++) {
        uint32_t rva = pe_rd32(funcs + 4 * (size_t)i);
        if (rva == 0) continue;
        PeExport *x = &out[count++];
        x->ordinal = base + i;
        if (rva >= d->rva && rva - d->rva < d->size) {
            uint32_t len;
            const char *s = str_at(p, rva, &len, 4096);
            if (!s) { p->damaged |= PE_DAMAGED_EXPORTS; count--; continue; }
            x->forwarder = s;
            x->forwarder_len = len;
        } else {
            x->rva = rva;
        }
    }
    for (uint32_t k = 0; k < nnames; k++) {
        uint32_t ord = base + pe_rd16(ords + 2 * (size_t)k);
        /* entries ascend by ordinal: binary search */
        uint32_t lo = 0, hi = count;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (out[mid].ordinal < ord) lo = mid + 1;
            else hi = mid;
        }
        if (lo >= count || out[lo].ordinal != ord || out[lo].name) continue;
        uint32_t len;
        const char *s = str_at(p, pe_rd32(names + 4 * (size_t)k), &len, 4096);
        if (!s) { p->damaged |= PE_DAMAGED_EXPORTS; continue; }
        out[lo].name = s;
        out[lo].name_len = len;
    }
    p->exports = out;
    p->nexports = count;
    return PE_OK;
}

/* ---- .pdata -------------------------------------------------------------------------------- */

/* The UNWIND_INFO at `unwind` chains to a parent RUNTIME_FUNCTION (UNW_FLAG_CHAININFO), or the
 * unwind word itself is the RVA of another entry (low bit set). On true, *parent holds the 12 bytes. */
static bool chain_parent(const Pe *p, uint32_t unwind, const uint8_t **parent, bool *bad) {
    *bad = false;
    if (unwind & 1u) {
        *parent = pe_rva_ptr(p, unwind & ~3u, 12);
        if (!*parent) *bad = true;
        return *parent != NULL;
    }
    const uint8_t *u = pe_rva_ptr(p, unwind, 4);
    if (!u) { *bad = true; return false; }
    if (!((u[0] >> 3) & 4u)) return false;
    uint32_t codes = u[2];
    uint32_t off = 4 + ((codes + 1u) & ~1u) * 2u;
    *parent = unwind > UINT32_MAX - off ? NULL : pe_rva_ptr(p, unwind + off, 12);
    if (!*parent) { *bad = true; return false; }
    return true;
}

static int cmp_func(const void *a, const void *b) {
    const PeFunc *x = a, *y = b;
    if (x->begin != y->begin) return x->begin < y->begin ? -1 : 1;
    if (x->end != y->end) return x->end < y->end ? -1 : 1;
    return 0;
}

static PeError read_pdata(Pe *p, const DataDir *d, Arena *arena) {
    if (p->machine != PE_MACHINE_AMD64 || d->rva == 0 || d->size < 12) return PE_OK;
    uint32_t n = d->size / 12;
    const uint8_t *t = pe_rva_ptr(p, d->rva, (uint64_t)n * 12);
    if (!t) { p->damaged |= PE_DAMAGED_PDATA; return PE_OK; }
    PeFunc *out = pe_apush(arena, n, sizeof *out);
    if (!out) return PE_ERR_MEMORY;
    uint32_t count = 0;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *e = t + 12 * (size_t)i;
        uint32_t begin = pe_rd32(e), end = pe_rd32(e + 4), unwind = pe_rd32(e + 8);
        if (begin == 0 && end == 0 && unwind == 0) continue;   /* padding */
        if (begin >= end || end > p->size_of_image) { p->damaged |= PE_DAMAGED_PDATA; continue; }
        PeFunc *f = &out[count++];
        f->begin = begin;
        f->end = end;
        f->unwind = unwind;
        f->owner = begin;
        /* follow the chain to its primary entry; a chain that loops, ends outside the image or in
         * unreadable data leaves the entry its own owner */
        uint32_t cur_unwind = unwind, owner = begin;
        bool ok = false;
        for (uint32_t depth = 0; depth < CHAIN_LIMIT; depth++) {
            const uint8_t *par;
            bool bad;
            if (!chain_parent(p, cur_unwind, &par, &bad)) { ok = !bad; break; }
            uint32_t pb = pe_rd32(par), pe = pe_rd32(par + 4);
            if (pb == 0 || pb >= pe || pe > p->size_of_image) break;
            owner = pb;
            cur_unwind = pe_rd32(par + 8);
        }
        if (ok) f->owner = owner;
        else p->damaged |= PE_DAMAGED_PDATA;
    }
    qsort(out, count, sizeof *out, cmp_func);
    /* drop exact duplicates (same begin and end) */
    uint32_t w = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (w && out[w - 1].begin == out[i].begin && out[w - 1].end == out[i].end) continue;
        out[w++] = out[i];
    }
    p->funcs = out;
    p->nfuncs = w;
    for (uint32_t i = 0; i < w; i++) {
        if (out[i].owner == out[i].begin) continue;
        const PeFunc *o = pe_func_find(p, out[i].owner);
        if (!o || o->begin != out[i].owner) {
            out[i].owner = out[i].begin;
            p->damaged |= PE_DAMAGED_PDATA;
        }
    }
    return PE_OK;
}

const PeFunc *pe_func_find(const Pe *p, uint32_t rva) {
    uint32_t lo = 0, hi = p->nfuncs;   /* first entry with begin > rva */
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (p->funcs[mid].begin <= rva) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0) return NULL;
    const PeFunc *f = &p->funcs[lo - 1];
    return rva < f->end ? f : NULL;
}

/* ---- CodeView ------------------------------------------------------------------------------ */

/* IMAGE_DEBUG_DIRECTORY: 28 bytes; Type u32 @12, SizeOfData @16, AddressOfRawData @20,
 * PointerToRawData @24. Type 2 is CodeView; the record "RSDS" + GUID[16] + Age u32 + path. */
static void read_codeview(Pe *p, const DataDir *d) {
    if (d->rva == 0 || d->size < 28) return;
    uint32_t n = d->size / 28;
    const uint8_t *t = pe_rva_ptr(p, d->rva, (uint64_t)n * 28);
    if (!t) { p->damaged |= PE_DAMAGED_DEBUG; return; }
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *e = t + 28 * (size_t)i;
        if (pe_rd32(e + 12) != 2) continue;
        uint32_t size = pe_rd32(e + 16), off = pe_rd32(e + 24);
        if (size < 25 || !pe_in_range(p->file_size, off, size)) { p->damaged |= PE_DAMAGED_DEBUG; continue; }
        const uint8_t *r = p->file + off;
        if (memcmp(r, "RSDS", 4) != 0) continue;
        size_t room = size - 24;
        if (room > MAX_PATH_BYTES) room = MAX_PATH_BYTES;
        const void *z = memchr(r + 24, 0, room);
        if (!z) { p->damaged |= PE_DAMAGED_DEBUG; continue; }
        memcpy(p->guid, r + 4, 16);
        p->age = pe_rd32(r + 20);
        p->pdb_path = (const char *)(r + 24);
        p->pdb_path_len = (uint32_t)((const uint8_t *)z - (r + 24));
        p->has_codeview = true;
        return;
    }
}

const PeExport *pe_export_find(const Pe *p, const char *name) {
    size_t len = strlen(name);
    for (uint32_t i = 0; i < p->nexports; i++) {
        const PeExport *x = &p->exports[i];
        if (x->name && x->name_len == len && memcmp(x->name, name, len) == 0) return x;
    }
    return NULL;
}

/* ---- open ---------------------------------------------------------------------------------- */

static PeError parse(Pe *p, Arena *arena) {
    DataDir dirs[16];
    uint32_t nd = 0;
    PeError e = read_headers(p, dirs, &nd, arena);
    if (e) return e;
    if ((e = read_exports(p, &dirs[DIR_EXPORT], arena))) return e;
    if ((e = read_pdata(p, &dirs[DIR_EXCEPTION], arena))) return e;
    read_codeview(p, &dirs[DIR_DEBUG]);
    return PE_OK;
}

PeError pe_open_mem(Pe *p, const void *data, size_t size, Arena *arena) {
    memset(p, 0, sizeof *p);
    p->file = data;
    p->file_size = size;
    PeError e = parse(p, arena);
    if (e) memset(p, 0, sizeof *p);
    return e;
}

PeError pe_open(Pe *p, const char *path, Arena *arena) {
    char *buf = NULL;
    size_t len = 0;
    memset(p, 0, sizeof *p);
    if (os_file_read_all(path, 0, MAX_READ, &buf, &len) != OS_OK) return PE_ERR_IO;
    PeError e = pe_open_mem(p, buf, len, arena);
    if (e) {
        free(buf);
        return e;
    }
    p->_owned = (uint8_t *)buf;
    return PE_OK;
}

void pe_close(Pe *p) {
    free(p->_owned);
    memset(p, 0, sizeof *p);
}
