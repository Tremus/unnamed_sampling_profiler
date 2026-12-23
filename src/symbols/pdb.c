#include "symbols/pdb.h"

#include <string.h>

#include "base/os_file.h"

/* Layouts used are in docs/research/pdb-format.md (sections 1 to 6 and 8). All little-endian.
 *   MSF superblock (56 bytes): magic[32], BlockSize, FreeBlockMap, NumBlocks, NumDirectoryBytes, Unknown,
 *         BlockMapAddr.
 *   Info stream (1): Version, Signature, Age, GUID[16], then the named-stream map.
 *   DBI stream (3): 64-byte header, then ModInfo, SectionContribution, SectionMap, SourceInfo,
 *         TypeServerMap, EC and the optional debug header (stream numbers; [5] = section headers).
 *   Module stream: u32 4, symbol records, C11 bytes, C13 subsections {kind, length, data, pad to 4}.
 *   Symbol record: u16 length (after itself), u16 kind, body. Procedure body: Parent, End, Next, CodeSize,
 *         DbgStart, DbgEnd, FunctionType, CodeOffset (u32 each), Segment u16, Flags u8, name at 35.
 *   Inline site (pdb-format.md 5): S_INLINESITE body Parent, End, Inlinee (u32 each), annotations at 12;
 *         S_INLINESITE2 has a u32 invocation count at 12 and annotations at 16.
 *   DEBUG_S_INLINEELINES (6): u32 signature (0, or 1 for EX), entries {Inlinee, FileId, SourceLine}, EX
 *         adds u32 ExtraFileCount and that many u32 file ids.
 *   IPI stream (4, section 7): 56-byte header (Version, HeaderSize, TypeIndexBegin, TypeIndexEnd,
 *         TypeRecordBytes, ...), records {u16 length, u16 kind, body} from HeaderSize. LF_FUNC_ID 0x1601
 *         {ParentScope, FunctionType, name}, LF_MFUNC_ID 0x1602 {ClassType, FunctionType, name},
 *         LF_STRING_ID 0x1605 {SubstringList, string}. The same layouts are in LLVM's
 *         llvm/DebugInfo/CodeView/{SymbolRecord.h,TypeRecord.h,DebugInlineeLinesSubsection.h}. */

#define MAX_STREAM     0x40000000u     /* the most one stream is read at */
#define MAX_SECTIONS   256u            /* the loader's limit is 96 */
#define MAX_FUNCS      (1u << 23)
#define MAX_LINES      (1u << 26)
#define PDB_MAX_FILES      (1u << 22)
#define NO_FILE        UINT32_MAX
#define NO_STREAM      0xFFFFu
#define BACK_WALK      8u              /* entries looked at behind the bisect hit (folded or overlapping) */

#define MAX_SITES      (1u << 22)
#define MAX_RANGES     (1u << 24)
#define MAX_NAME       4096u           /* a "scope::name" built from the IPI is cut at this many bytes */
#define NO_SITE        UINT32_MAX
#define DEAD_SITE      (UINT32_MAX - 1)    /* a dropped site: what nests in it is dropped too */
#define NO_IPROC       UINT32_MAX

#define S_PUB32        0x110Eu
#define S_INLINESITE   0x114Du
#define S_INLINESITE2  0x115Du
#define LF_FUNC_ID     0x1601u
#define LF_MFUNC_ID    0x1602u
#define LF_STRING_ID   0x1605u
#define LINE_MARK_LO   0xF00F00u       /* compiler "no line" markers 0xF00F00 and 0xFEEFEE */

/* The sites and ranges of one procedure, keyed by its module and record offset: Pdb.funcs is sorted
 * after the module pass, so an index into it would not last. */
struct PdbInlProc {
    uint32_t module, sym_off;
    uint32_t first_site, nsites;
    uint32_t first_range, nranges;
};

/* Tables grow one arena push at a time and pushes are 8-byte aligned: each element must be a
 * multiple of 8 bytes, or the table is not a flat array. */
typedef char pdb_check_func_size[sizeof(PdbFunc) % 8 == 0 ? 1 : -1];
typedef char pdb_check_line_size[sizeof(PdbLine) % 8 == 0 ? 1 : -1];
typedef char pdb_check_site_size[sizeof(PdbSite) % 8 == 0 ? 1 : -1];
typedef char pdb_check_range_size[sizeof(PdbRange) % 8 == 0 ? 1 : -1];
typedef char pdb_check_iproc_size[sizeof(PdbInlProc) % 8 == 0 ? 1 : -1];

static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return rd16(p) | rd16(p + 2) << 16; }

/* [off, off + len) inside size bytes, without overflow. */
static bool in_range(uint64_t size, uint64_t off, uint64_t len) {
    return off <= size && len <= size - off;
}

typedef struct {
    const uint8_t *p;
    size_t         n;
} Buf;

const char *pdb_error_string(PdbError e) {
    switch (e) {
    case PDB_OK:            return "ok";
    case PDB_ERR_IO:        return "cannot read the file";
    case PDB_ERR_TRUNCATED: return "the file is truncated";
    case PDB_ERR_FORMAT:    return "not a valid PDB";
    case PDB_ERR_TOO_BIG:   return "a stream is too big";
    case PDB_ERR_OMAP:      return "the PDB uses OMAP address translation";
    case PDB_ERR_MEMORY:    return "out of memory";
    }
    return "unknown error";
}

/* ---- MSF container --------------------------------------------------------------------------- */

typedef struct {
    OsFile         f;
    const uint8_t *mem;         /* the source: mem, or f */
    uint64_t       size;
    uint32_t       bs, nblocks, nstreams;
    uint32_t      *ssize;       /* per stream, nil = 0 */
    uint32_t      *soff;        /* per stream: byte offset of its block list in dir */
    const uint8_t *dir;
    uint64_t       dirbytes;
    uint64_t       budget;      /* stream bytes still allowed: every stream is read once, so the file's size */
    Arena          tmp;         /* lives for the whole open: directory, info, names, DBI, file map */
    Arena          sb;          /* one stream at a time (a module, the symbol records) */
    Arena          isites, iranges, iprocs;     /* inline tables while they grow; copied to Pdb._misc */
} Msf;

static PdbError pdb_src_read(const Msf *m, uint64_t off, void *dst, size_t n) {
    if (n == 0) return PDB_OK;
    if (!in_range(m->size, off, n)) return PDB_ERR_TRUNCATED;
    if (m->mem) {
        memcpy(dst, m->mem + off, n);
        return PDB_OK;
    }
    size_t got = 0;
    if (os_file_read_at(m->f, dst, n, off, &got) != OS_OK) return PDB_ERR_IO;
    return got == n ? PDB_OK : PDB_ERR_TRUNCATED;
}

/* The first nbytes of the blocks listed in bl (nb little-endian u32 numbers, each already checked
 * against NumBlocks), into dst. Runs of consecutive blocks are one read. */
static PdbError read_blocks(const Msf *m, const uint8_t *bl, uint64_t nb, uint64_t nbytes, uint8_t *dst) {
    uint64_t done = 0;
    for (uint64_t k = 0; k < nb && done < nbytes;) {
        uint64_t b0 = rd32(bl + 4 * k), run = 1;
        while (k + run < nb && rd32(bl + 4 * (k + run)) == b0 + run) run++;
        uint64_t want = run * m->bs;
        if (want > nbytes - done) want = nbytes - done;
        PdbError e = pdb_src_read(m, b0 * m->bs, dst + done, (size_t)want);
        if (e != PDB_OK) return e;
        done += want;
        k += run;
    }
    return done == nbytes ? PDB_OK : PDB_ERR_FORMAT;
}

static PdbError msf_open(Msf *m) {
    static const uint8_t magic[32] = "Microsoft C/C++ MSF 7.00\r\n\x1a" "DS\0\0\0";
    uint8_t h[56];
    size_t want = m->size < sizeof h ? (size_t)m->size : sizeof h;
    PdbError e = pdb_src_read(m, 0, h, want);
    if (e != PDB_OK) return e;
    if (memcmp(h, magic, want < 32 ? want : 32) != 0) return PDB_ERR_FORMAT;
    if (want < sizeof h) return PDB_ERR_TRUNCATED;

    uint32_t bs = rd32(h + 32), nblocks = rd32(h + 40), dirbytes = rd32(h + 44), mapaddr = rd32(h + 52);
    if (bs < 512 || bs > 32768 || (bs & (bs - 1)) != 0) return PDB_ERR_FORMAT;
    if (nblocks == 0 || mapaddr == 0 || mapaddr >= nblocks) return PDB_ERR_FORMAT;
    if (m->size < (uint64_t)nblocks * bs) return PDB_ERR_TRUNCATED;
    if (m->size != (uint64_t)nblocks * bs) return PDB_ERR_FORMAT;
    if (dirbytes < 4) return PDB_ERR_FORMAT;
    uint64_t ndir = ((uint64_t)dirbytes + bs - 1) / bs;
    if (ndir * 4 > bs) return PDB_ERR_FORMAT;        /* the block map is one block */
    m->bs = bs;
    m->nblocks = nblocks;
    m->dirbytes = dirbytes;
    m->budget = m->size;

    uint8_t map[32768];
    e = pdb_src_read(m, (uint64_t)mapaddr * bs, map, (size_t)(ndir * 4));
    if (e != PDB_OK) return e;
    for (uint64_t k = 0; k < ndir; k++)
        if (rd32(map + 4 * k) >= nblocks) return PDB_ERR_FORMAT;
    uint8_t *dir = arena_push(&m->tmp, dirbytes);
    if (!dir) return PDB_ERR_MEMORY;
    e = read_blocks(m, map, ndir, dirbytes, dir);
    if (e != PDB_OK) return e;
    m->dir = dir;

    /* NumStreams, sizes, then each stream's block numbers. */
    uint32_t ns = rd32(dir);
    if (4 + 4 * (uint64_t)ns > dirbytes) return PDB_ERR_FORMAT;
    m->nstreams = ns;
    m->ssize = arena_push(&m->tmp, (size_t)(ns + 1) * 4);
    m->soff = arena_push(&m->tmp, (size_t)(ns + 1) * 4);
    if (!m->ssize || !m->soff) return PDB_ERR_MEMORY;
    uint64_t pos = 4 + 4 * (uint64_t)ns;
    for (uint32_t i = 0; i < ns; i++) {
        uint32_t sz = rd32(dir + 4 + 4 * (uint64_t)i);
        if (sz == 0xFFFFFFFFu) sz = 0;
        uint64_t nb = ((uint64_t)sz + bs - 1) / bs;
        if (!in_range(dirbytes, pos, nb * 4)) return PDB_ERR_FORMAT;
        for (uint64_t k = 0; k < nb; k++)
            if (rd32(dir + pos + 4 * k) >= nblocks) return PDB_ERR_FORMAT;
        m->ssize[i] = sz;
        m->soff[i] = (uint32_t)pos;
        pos += nb * 4;
    }
    return PDB_OK;
}

/* Stream idx, assembled in dst. */
static PdbError stream_load(Msf *m, uint32_t idx, Arena *dst, Buf *out) {
    out->p = NULL;
    out->n = 0;
    if (idx >= m->nstreams) return PDB_ERR_FORMAT;
    uint32_t n = m->ssize[idx];
    if (n > MAX_STREAM) return PDB_ERR_TOO_BIG;
    if (n > m->budget) return PDB_ERR_FORMAT;     /* streams share blocks */
    m->budget -= n;
    if (n == 0) return PDB_OK;
    uint8_t *buf = arena_push(dst, n);
    if (!buf) return PDB_ERR_MEMORY;
    uint64_t nb = ((uint64_t)n + m->bs - 1) / m->bs;
    PdbError e = read_blocks(m, m->dir + m->soff[idx], nb, n, buf);
    if (e != PDB_OK) return e;
    out->p = buf;
    out->n = n;
    return PDB_OK;
}

/* ---- sorting --------------------------------------------------------------------------------- */

static uint32_t key_of(const uint8_t *e) {
    uint32_t k;
    memcpy(&k, e, sizeof k);
    return k;
}

/* Stable bottom-up merge sort of n elements of esz bytes by the u32 at their start. The buffer for
 * the merge comes from tmp. Rows are mostly in order already, so that is checked first. */
static bool sort_by_key(void *base, uint32_t n, size_t esz, Arena *tmp) {
    uint8_t *a = base;
    uint32_t i = 1;
    while (i < n && key_of(a + (size_t)(i - 1) * esz) <= key_of(a + (size_t)i * esz)) i++;
    if (i >= n) return true;
    if ((size_t)n > SIZE_MAX / esz) return false;
    uint8_t *b = arena_push(tmp, (size_t)n * esz);
    if (!b) return false;
    uint8_t *src = a, *dst = b;
    for (uint64_t w = 1; w < n; w *= 2) {
        for (uint64_t lo = 0; lo < n; lo += 2 * w) {
            uint64_t mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n;
            uint64_t l = lo, r = mid, o = lo;
            while (l < mid && r < hi) {
                if (key_of(src + r * esz) < key_of(src + l * esz)) memcpy(dst + o++ * esz, src + r++ * esz, esz);
                else memcpy(dst + o++ * esz, src + l++ * esz, esz);
            }
            if (l < mid) memcpy(dst + o * esz, src + l * esz, (size_t)(mid - l) * esz);
            else if (r < hi) memcpy(dst + o * esz, src + r * esz, (size_t)(hi - r) * esz);
        }
        uint8_t *t = src;
        src = dst;
        dst = t;
    }
    if (src != a) memcpy(a, src, (size_t)n * esz);
    return true;
}

/* ---- pdb_build state ----------------------------------------------------------------------------- */

typedef struct {
    uint32_t *key;      /* name offset + 1; 0 empty */
    uint32_t *val;
    uint32_t  cap, count;
} FileMap;

/* A type stream (TPI or IPI): a record offset per id. */
typedef struct {
    Buf       b;
    uint32_t  begin, n;     /* ids [begin, begin + n) have a record */
    uint32_t *off;
} TypeStream;

/* The IPI, and the inlinee names copied out of it on first use. */
typedef struct {
    TypeStream   s;
    const char **name;      /* per id: the copy in Pdb._misc; NULL not looked at yet, ipi_none if none */
} Ipi;

typedef struct {
    Pdb        *p;
    Msf        *m;
    Buf         names;      /* the /names string buffer */
    FileMap     fm;
    Ipi         ipi;
    TypeStream  tpi;        /* only read when an inlinee is a method */
    PdbSite    *sites;      /* the inline tables, flat in Msf's scratch arenas */
    PdbRange   *ranges;
    PdbInlProc *iprocs;
    uint32_t    nsites, nranges, niprocs;
    PdbError    err;        /* a fatal error met inside a module or publics pass: only memory */
} Ctx;

/* One DEBUG_S_INLINEELINES entry, resolved. */
typedef struct {
    uint32_t id;            /* must stay first: the sort key */
    uint32_t file;          /* index into Pdb.files, NO_FILE */
    uint32_t line;
} InlLine;

/* What a module's symbol and line passes share. */
typedef struct {
    Buf       chk;      /* DEBUG_S_FILECHKSMS data */
    Buf       inl;      /* DEBUG_S_INLINEELINES data: the inlinee declaration file and line */
    uint32_t *chk_off;  /* byte offset of each checksum entry: the "file id" other tables use */
    uint32_t *chk_file; /* its index in Pdb.files, NO_FILE if the name was bad */
    uint32_t  nchk;
    InlLine  *il;       /* the inlinee lines, sorted by id */
    uint32_t  nil;
} ModCtx;

static bool rva_of(const Pdb *p, uint32_t seg, uint32_t off, uint32_t *rva) {
    if (seg == 0 || seg > p->nsects) return false;      /* absolute symbols carry a segment outside the table */
    uint64_t r = (uint64_t)p->sects[seg - 1].rva + off;
    if (r > 0xFFFFFFFFu) return false;
    *rva = (uint32_t)r;
    return true;
}

static uint32_t hash32(uint32_t x) {
    x *= 2654435761u;
    return x ^ (x >> 15);
}

static bool fm_grow(Ctx *c) {
    FileMap *f = &c->fm;
    uint32_t cap = f->cap ? f->cap * 2 : 1024;
    uint32_t *key = arena_push(&c->m->tmp, (size_t)cap * 8);
    if (!key) return false;
    memset(key, 0, (size_t)cap * 8);
    uint32_t *val = key + cap;
    for (uint32_t i = 0; i < f->cap; i++) {
        if (!f->key[i]) continue;
        uint32_t j = hash32(f->key[i]) & (cap - 1);
        while (key[j]) j = (j + 1) & (cap - 1);
        key[j] = f->key[i];
        val[j] = f->val[i];
    }
    f->key = key;
    f->val = val;
    f->cap = cap;
    return true;
}

/* The index in Pdb.files of the path at a /names offset, adding it the first time. NO_FILE when the
 * offset is bad. */
static uint32_t file_index(Ctx *c, uint32_t nameoff) {
    Pdb *p = c->p;
    FileMap *f = &c->fm;
    if (nameoff >= c->names.n) return NO_FILE;
    if (f->count * 2 >= f->cap && !fm_grow(c)) { c->err = PDB_ERR_MEMORY; return NO_FILE; }
    uint32_t j = hash32(nameoff + 1) & (f->cap - 1);
    while (f->key[j]) {
        if (f->key[j] == nameoff + 1) return f->val[j];
        j = (j + 1) & (f->cap - 1);
    }
    const uint8_t *s = c->names.p + nameoff;
    const uint8_t *z = memchr(s, 0, c->names.n - nameoff);
    if (!z) return NO_FILE;
    if (p->nfiles >= PDB_MAX_FILES) { p->truncated = true; return NO_FILE; }
    size_t len = (size_t)(z - s);
    char *copy = arena_push(&p->_misc, len + 1);
    const char **slot = arena_push(&p->_files, sizeof *slot);
    if (!copy || !slot || p->_files.blocks != 1) { c->err = PDB_ERR_MEMORY; return NO_FILE; }
    memcpy(copy, s, len + 1);
    *slot = copy;
    if (!p->files) p->files = slot;
    f->key[j] = nameoff + 1;
    f->val[j] = p->nfiles;
    f->count++;
    return p->nfiles++;
}

static bool add_func(Ctx *c, uint32_t rva, uint32_t size, const uint8_t *name, size_t len, uint32_t module,
                     uint32_t sym_off, uint32_t flags) {
    Pdb *p = c->p;
    if (p->nfuncs >= MAX_FUNCS) { p->truncated = true; return true; }
    char *copy = arena_push(&p->_misc, len + 1);
    PdbFunc *f = arena_push(&p->_funcs, sizeof *f);
    if (!copy || !f || p->_funcs.blocks != 1) { c->err = PDB_ERR_MEMORY; return false; }
    memcpy(copy, name, len);
    copy[len] = 0;
    f->rva = rva;
    f->size = size;
    f->name = copy;
    f->module = module;
    f->sym_off = sym_off;
    f->flags = flags;
    f->pad = 0;
    if (!p->funcs) p->funcs = f;
    p->nfuncs++;
    return true;
}

static bool add_line(Ctx *c, uint32_t rva, uint32_t end, uint32_t line, uint32_t file) {
    Pdb *p = c->p;
    if (p->nlines >= MAX_LINES) { p->truncated = true; return true; }
    PdbLine *l = arena_push(&p->_lines, sizeof *l);
    if (!l || p->_lines.blocks != 1) { c->err = PDB_ERR_MEMORY; return false; }
    l->rva = rva;
    l->end = end;
    l->line = line;
    l->file = file;
    if (!p->lines) p->lines = l;
    p->nlines++;
    return true;
}

/* ---- info, names, DBI ------------------------------------------------------------------------ */

/* Info stream: GUID, age, and the stream number of "/names". */
static PdbError read_info(Pdb *p, Msf *m, uint32_t *names_stream) {
    Buf b;
    PdbError e = stream_load(m, 1, &m->tmp, &b);
    if (e != PDB_OK) return e;
    if (b.n < 32 || rd32(b.p) != 20000404u) return PDB_ERR_FORMAT;
    p->signature = rd32(b.p + 4);
    p->age = rd32(b.p + 8);
    memcpy(p->guid, b.p + 12, 16);

    uint64_t o = 28;
    uint32_t slen = rd32(b.p + o);
    o += 4;
    if (!in_range(b.n, o, slen)) return PDB_ERR_FORMAT;
    const uint8_t *strs = b.p + o;
    o += slen;
    if (!in_range(b.n, o, 12)) return PDB_ERR_FORMAT;
    uint32_t cnt = rd32(b.p + o);
    o += 8;                                           /* count, capacity */
    for (int v = 0; v < 2; v++) {                     /* present and deleted bit vectors */
        if (!in_range(b.n, o, 4)) return PDB_ERR_FORMAT;
        uint32_t words = rd32(b.p + o);
        if (!in_range(b.n, o + 4, (uint64_t)words * 4)) return PDB_ERR_FORMAT;
        o += 4 + (uint64_t)words * 4;
    }
    if (cnt > (b.n - o) / 8) return PDB_ERR_FORMAT;
    *names_stream = NO_STREAM + 1;
    for (uint32_t i = 0; i < cnt; i++, o += 8) {
        uint32_t no = rd32(b.p + o);
        if (no >= slen) return PDB_ERR_FORMAT;
        size_t room = slen - no;
        const uint8_t *z = memchr(strs + no, 0, room);
        if (!z) return PDB_ERR_FORMAT;
        if ((size_t)(z - (strs + no)) == 6 && memcmp(strs + no, "/names", 6) == 0) *names_stream = rd32(b.p + o + 4);
    }
    return *names_stream == NO_STREAM + 1 ? PDB_ERR_FORMAT : PDB_OK;
}

static PdbError read_names(Ctx *c, uint32_t stream) {
    Buf b;
    PdbError e = stream_load(c->m, stream, &c->m->tmp, &b);
    if (e != PDB_OK) return e;
    if (b.n < 12 || rd32(b.p) != 0xEFFEEFFEu) return PDB_ERR_FORMAT;
    uint32_t bytes = rd32(b.p + 8);
    if (!in_range(b.n, 12, bytes)) return PDB_ERR_FORMAT;
    c->names.p = b.p + 12;
    c->names.n = bytes;
    return PDB_OK;
}

static bool is_proc_kind(uint32_t k) {
    return k == 0x110F || k == 0x1110 || k == 0x1146 || k == 0x1147 || k == 0x1155 || k == 0x1156;
}

/* Is the C string at o inside [0, n) of p, and where does it end. */
static const uint8_t *cstr_in(const uint8_t *p, uint64_t n, uint64_t o, size_t *len) {
    if (o >= n) return NULL;
    const uint8_t *z = memchr(p + o, 0, (size_t)(n - o));
    if (!z) return NULL;
    *len = (size_t)(z - (p + o));
    return p + o;
}

/* DBI header, section headers and module list. */
static PdbError read_dbi(Ctx *c, Buf *dbi, uint32_t *symrec_stream) {
    Pdb *p = c->p;
    Msf *m = c->m;
    PdbError e = stream_load(m, 3, &m->tmp, dbi);
    if (e != PDB_OK) return e;
    if (dbi->n < 64 || rd32(dbi->p) != 0xFFFFFFFFu || rd32(dbi->p + 4) != 19990903u) return PDB_ERR_FORMAT;
    p->dbi_age = rd32(dbi->p + 8);
    p->machine = rd16(dbi->p + 58);
    *symrec_stream = rd16(dbi->p + 20);

    /* ModInfo@24, SectionContribution@28, SectionMap@32, SourceInfo@36, TypeServerMap@40,
     * OptionalDbgHeader@48, ECSubstream@52, in that order after the header. */
    uint64_t sz[7] = { rd32(dbi->p + 24), rd32(dbi->p + 28), rd32(dbi->p + 32), rd32(dbi->p + 36),
                       rd32(dbi->p + 40), rd32(dbi->p + 52), rd32(dbi->p + 48) };
    uint64_t off[7], at = 64;
    for (int i = 0; i < 7; i++) {
        if (sz[i] > 0x7FFFFFFFu) return PDB_ERR_FORMAT;     /* a negative i32 */
        off[i] = at;
        at += sz[i];
    }
    if (at > dbi->n) return PDB_ERR_FORMAT;

    /* Section headers: stream number 5 of the optional debug header. */
    if (sz[6] < 12) return PDB_ERR_FORMAT;
    for (uint32_t i = 3; i <= 4; i++) {         /* OmapToSrc, OmapFromSrc */
        if (sz[6] < 2 * (i + 1)) continue;
        uint32_t os = rd16(dbi->p + off[6] + 2 * i);
        if (os != NO_STREAM && os < m->nstreams && m->ssize[os] > 0) return PDB_ERR_OMAP;
    }
    uint32_t sh_stream = rd16(dbi->p + off[6] + 10);
    if (sh_stream == NO_STREAM) return PDB_ERR_FORMAT;
    Buf sh;
    e = stream_load(m, sh_stream, &m->tmp, &sh);
    if (e != PDB_OK) return e;
    uint32_t ns = (uint32_t)(sh.n / 40);
    if (ns == 0 || ns > MAX_SECTIONS) return PDB_ERR_FORMAT;
    p->sects = arena_push(&p->_misc, (size_t)ns * sizeof *p->sects);
    if (!p->sects) return PDB_ERR_MEMORY;
    for (uint32_t i = 0; i < ns; i++) {
        const uint8_t *s = sh.p + (size_t)i * 40;
        memcpy(p->sects[i].name, s, 8);
        p->sects[i].name[8] = 0;
        p->sects[i].vsize = rd32(s + 8);
        p->sects[i].rva = rd32(s + 12);
    }
    p->nsects = ns;

    /* Modules: entries of 64 bytes and two strings, padded to 4. Counted first, then kept. */
    const uint8_t *mb = dbi->p + off[0];
    uint64_t mn = sz[0];
    uint32_t nm = 0;
    for (int pass = 0; pass < 2; pass++) {
        uint32_t k = 0;
        for (uint64_t o = 0; o < mn;) {
            if (!in_range(mn, o, 64)) return PDB_ERR_FORMAT;
            size_t l1, l2;
            const uint8_t *s1 = cstr_in(mb, mn, o + 64, &l1);
            if (!s1) return PDB_ERR_FORMAT;
            if (!cstr_in(mb, mn, o + 64 + l1 + 1, &l2)) return PDB_ERR_FORMAT;
            if (pass == 1) {
                PdbModule *d = &p->mods[k];
                char *copy = arena_push(&p->_misc, l1 + 1);
                if (!copy) return PDB_ERR_MEMORY;
                memcpy(copy, s1, l1 + 1);
                d->name = copy;
                d->stream = rd16(mb + o + 34);
                d->sym_bytes = rd32(mb + o + 36);
                d->c11_bytes = rd32(mb + o + 40);
                d->c13_bytes = rd32(mb + o + 44);
            }
            k++;
            o += (64 + l1 + 1 + l2 + 1 + 3) & ~(uint64_t)3;
        }
        if (pass == 0) {
            nm = k;
            if (nm) {
                p->mods = arena_push(&p->_misc, (size_t)nm * sizeof *p->mods);
                if (!p->mods) return PDB_ERR_MEMORY;
            }
        }
    }
    p->nmods = nm;
    return PDB_OK;
}

/* A type stream, TPI (2) or IPI (4): the offset of every record. A missing or damaged stream is not
 * fatal: the sites then have no names (IPI) or bare method names (TPI). Only memory is an error. */
#define MAX_TYPE_IDS (1u << 24)
static PdbError read_type_stream(Ctx *c, uint32_t idx, TypeStream *t) {
    Pdb *p = c->p;
    Msf *m = c->m;
    if (m->nstreams <= idx || m->ssize[idx] == 0) return PDB_OK;
    Buf b;
    PdbError e = stream_load(m, idx, &m->tmp, &b);
    if (e == PDB_ERR_MEMORY) return e;
    if (e != PDB_OK || b.n < 56 || rd32(b.p) != 20040203u) { p->bad_inline++; return PDB_OK; }
    uint32_t hs = rd32(b.p + 4), begin = rd32(b.p + 8), end = rd32(b.p + 12), rb = rd32(b.p + 16);
    if (hs < 56 || !in_range(b.n, hs, rb) || end < begin) { p->bad_inline++; return PDB_OK; }
    uint64_t want = (uint64_t)end - begin;
    if (want > rb / 4) { p->bad_inline++; want = rb / 4; }     /* a record is 4 bytes at least */
    if (want > MAX_TYPE_IDS) { p->truncated = true; want = MAX_TYPE_IDS; }
    if (want == 0) return PDB_OK;
    t->off = arena_push(&m->tmp, (size_t)want * sizeof *t->off);
    if (!t->off) return PDB_ERR_MEMORY;
    uint64_t o = hs, lim = (uint64_t)hs + rb;
    uint32_t k = 0;
    for (; k < want; k++) {
        if (!in_range(lim, o, 4)) break;
        uint32_t rl = rd16(b.p + o);
        if (rl < 2 || !in_range(lim, o + 2, rl)) break;
        t->off[k] = (uint32_t)o;
        o += 2 + (uint64_t)rl;
    }
    if (k < want) p->bad_inline++;
    t->b = b;
    t->begin = begin;
    t->n = k;
    return PDB_OK;
}

/* Record id of a type stream: its kind, body and body length; false when there is no such id. */
static bool type_rec(const TypeStream *t, uint32_t id, uint32_t *kind, const uint8_t **body, uint64_t *blen) {
    if (id < t->begin || id - t->begin >= t->n) return false;
    const uint8_t *r = t->b.p + t->off[id - t->begin];     /* read_type_stream checked it */
    *kind = rd16(r + 2);
    *body = r + 4;
    *blen = rd16(r) - 2u;
    return true;
}

/* The IPI, and the TPI only when some inlinee is a method (LF_MFUNC_ID), whose class name it holds. */
static PdbError read_ipi(Ctx *c) {
    Ipi *ip = &c->ipi;
    PdbError e = read_type_stream(c, 4, &ip->s);
    if (e != PDB_OK || ip->s.n == 0) return e;
    ip->name = arena_push(&c->m->tmp, (size_t)ip->s.n * sizeof *ip->name);
    if (!ip->name) return PDB_ERR_MEMORY;
    memset((void *)ip->name, 0, (size_t)ip->s.n * sizeof *ip->name);
    for (uint32_t k = 0; k < ip->s.n; k++)
        if (rd16(ip->s.b.p + ip->s.off[k] + 2) == LF_MFUNC_ID) return read_type_stream(c, 2, &c->tpi);
    return PDB_OK;
}

/* The name of a class, structure, interface or union type record (TPI). Layouts (LLVM
 * llvm/DebugInfo/CodeView/TypeRecordMapping.cpp, ClassRecord, UnionRecord): u16 member count, u16
 * options, u32 field list, then for a class u32 derivation list and u32 vtable shape; a numeric leaf
 * (the size); the name, already qualified ("ns::K"). */
static const uint8_t *class_name(const TypeStream *t, uint32_t id, size_t *len) {
    uint32_t kind;
    const uint8_t *b;
    uint64_t blen, o;
    if (!type_rec(t, id, &kind, &b, &blen)) return NULL;
    if (kind == 0x1504 || kind == 0x1505 || kind == 0x1519) o = 16;     /* LF_CLASS, STRUCTURE, INTERFACE */
    else if (kind == 0x1506) o = 8;                                     /* LF_UNION */
    else return NULL;
    if (!in_range(blen, o, 2)) return NULL;
    uint32_t leaf = rd16(b + o);
    o += 2;
    if (leaf >= 0x8000) {               /* LF_CHAR, SHORT, USHORT, LONG, ULONG; QUADWORD, UQUADWORD */
        if (leaf == 0x8000) o += 1;
        else if (leaf <= 0x8002) o += 2;
        else if (leaf <= 0x8004) o += 4;
        else if (leaf == 0x8009 || leaf == 0x800A) o += 8;
        else return NULL;
    }
    return cstr_in(b, blen, o, len);
}

static const char ipi_none[1] = "";     /* Ipi.name: looked at, nothing usable */

/* The name of an inlinee id, copied into Pdb._misc the first time; NULL when there is none. An
 * LF_FUNC_ID whose parent scope is an LF_STRING_ID reads "scope::name" (clang writes a namespace so);
 * an LF_MFUNC_ID reads "Class::name" with the class from the TPI, or the bare name without it. That is
 * the form the procedure records and DbgHelp use. */
static const char *ipi_name(Ctx *c, uint32_t id) {
    Ipi *ip = &c->ipi;
    uint32_t kind, sk;
    const uint8_t *body, *sb;
    uint64_t blen, sblen;
    if (!type_rec(&ip->s, id, &kind, &body, &blen)) return NULL;
    uint32_t k = id - ip->s.begin;
    if (ip->name[k]) return ip->name[k] == ipi_none ? NULL : ip->name[k];
    ip->name[k] = ipi_none;
    size_t nlen, slen = 0;
    const uint8_t *nm = (kind == LF_FUNC_ID || kind == LF_MFUNC_ID) ? cstr_in(body, blen, 8, &nlen) : NULL;
    if (!nm || nlen == 0) return NULL;
    const uint8_t *sc = NULL;
    if (kind == LF_MFUNC_ID) sc = class_name(&c->tpi, rd32(body), &slen);
    else if (type_rec(&ip->s, rd32(body), &sk, &sb, &sblen) && sk == LF_STRING_ID) sc = cstr_in(sb, sblen, 4, &slen);
    if (slen == 0) sc = NULL;
    size_t total = (sc ? slen + 2 : 0) + nlen;
    if (total > MAX_NAME) total = MAX_NAME;
    char *copy = arena_push(&c->p->_misc, total + 1);
    if (!copy) { c->err = PDB_ERR_MEMORY; return NULL; }
    size_t at = 0;
    if (sc) {
        size_t a = slen < total ? slen : total;
        memcpy(copy, sc, a);
        at = a;
        for (int i = 0; i < 2 && at < total; i++) copy[at++] = ':';
    }
    memcpy(copy + at, nm, total - at);
    copy[total] = 0;
    ip->name[k] = copy;
    return copy;
}

/* ---- modules --------------------------------------------------------------------------------- */

/* The next C13 subsection: 1 and *d (the data, of the kind with the ignore bit cleared) or 0 at the
 * end, -1 when it runs past the data. */
static int sub_next(Buf c13, uint64_t *o, uint32_t *kind, bool *ignore, Buf *d) {
    if (*o >= c13.n || c13.n - *o < 8) return 0;
    uint32_t k = rd32(c13.p + *o), len = rd32(c13.p + *o + 4);
    if (!in_range(c13.n, *o + 8, len)) return -1;
    *kind = k & 0x7FFFFFFFu;
    *ignore = (k & 0x80000000u) != 0;
    d->p = c13.p + *o + 8;
    d->n = len;
    *o += 8 + (((uint64_t)len + 3) & ~(uint64_t)3);
    return 1;
}

/* The files index of a checksum-entry offset ("file id"), NO_FILE if there is no such entry. */
static uint32_t file_of_id(const ModCtx *mc, uint32_t id) {
    uint32_t lo = 0, hi = mc->nchk;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (mc->chk_off[mid] < id) lo = mid + 1;
        else hi = mid;
    }
    return lo < mc->nchk && mc->chk_off[lo] == id ? mc->chk_file[lo] : NO_FILE;
}

/* Entries {u32 name offset, u8 checksum size, u8 kind, bytes}, padded to 4. */
static void read_checksums(Ctx *c, ModCtx *mc) {
    Buf d = mc->chk;
    uint64_t max = d.n / 8 + 1;
    mc->chk_off = arena_push(&c->m->sb, (size_t)max * 8);
    if (!mc->chk_off) { c->err = PDB_ERR_MEMORY; return; }
    mc->chk_file = mc->chk_off + max;
    for (uint64_t o = 0; in_range(d.n, o, 6) && mc->nchk < max;) {
        uint32_t cs = d.p[o + 4];
        if (!in_range(d.n, o + 6, cs)) { c->p->bad_lines++; break; }
        mc->chk_off[mc->nchk] = (uint32_t)o;
        mc->chk_file[mc->nchk] = file_index(c, rd32(d.p + o));
        if (c->err) return;
        mc->nchk++;
        o += (6 + (uint64_t)cs + 3) & ~(uint64_t)3;
    }
}

/* DEBUG_S_LINES: {u32 offset, u16 segment, u16 flags, u32 code size}, then file blocks
 * {u32 file id, u32 count, u32 block size} and count rows {u32 offset, u32 line:24 end:7 statement:1},
 * then count column pairs when flags bit 0 is set. */
static void read_lines(Ctx *c, const ModCtx *mc, Buf d) {
    Pdb *p = c->p;
    if (d.n < 12) { p->bad_lines++; return; }
    uint32_t seg = rd16(d.p + 4), flags = rd16(d.p + 6), csize = rd32(d.p + 8), lo;
    if (!rva_of(p, seg, rd32(d.p), &lo)) { p->bad_lines++; return; }
    uint64_t end64 = (uint64_t)lo + csize;
    uint32_t end = end64 > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)end64;
    uint64_t per = (flags & 1) ? 12 : 8;
    for (uint64_t pos = 12; pos < d.n;) {
        if (!in_range(d.n, pos, 12)) { p->bad_lines++; return; }
        uint32_t fid = rd32(d.p + pos), nl = rd32(d.p + pos + 4), bsz = rd32(d.p + pos + 8);
        if (bsz < 12 || !in_range(d.n, pos, bsz) || (uint64_t)nl * per > bsz - 12u) { p->bad_lines++; return; }
        uint32_t file = file_of_id(mc, fid);
        const uint8_t *r = d.p + pos + 12;
        for (uint32_t k = 0; k < nl; k++, r += 8) {
            uint64_t rva = (uint64_t)lo + rd32(r);
            if (rva >= end) { p->bad_lines++; continue; }
            uint32_t line = rd32(r + 4) & 0x00FFFFFFu;
            if (line >= LINE_MARK_LO) line = 0;
            if (!add_line(c, (uint32_t)rva, end, line, file)) return;
        }
        pos += bsz;
    }
}

/* DEBUG_S_INLINEELINES into mc->il, sorted by inlinee id (in the scratch arena of the module). */
static void read_inlinee_lines(Ctx *c, ModCtx *mc) {
    Pdb *p = c->p;
    Buf d = mc->inl;
    if (d.n < 4 || rd32(d.p) > 1) { p->bad_inline++; return; }
    bool ex = rd32(d.p) == 1;
    uint64_t max = (d.n - 4) / 12;
    if (max == 0) return;
    mc->il = arena_push(&c->m->sb, (size_t)max * sizeof *mc->il);
    if (!mc->il) { c->err = PDB_ERR_MEMORY; return; }
    uint64_t o = 4;
    while (in_range(d.n, o, 12) && mc->nil < max) {
        uint64_t next = o + 12;
        if (ex) {
            if (!in_range(d.n, next, 4)) break;
            uint64_t extra = rd32(d.p + next);
            if (!in_range(d.n, next + 4, extra * 4)) break;
            next += 4 + extra * 4;
        }
        InlLine *l = &mc->il[mc->nil++];
        uint32_t line = rd32(d.p + o + 8);
        l->id = rd32(d.p + o);
        l->file = file_of_id(mc, rd32(d.p + o + 4));
        l->line = line >= LINE_MARK_LO ? 0 : line;
        o = next;
    }
    if (o != d.n) p->bad_inline++;
    if (!sort_by_key(mc->il, mc->nil, sizeof *mc->il, &c->m->sb)) c->err = PDB_ERR_MEMORY;
}

static const InlLine *inlinee_line(const ModCtx *mc, uint32_t id) {
    uint32_t lo = 0, hi = mc->nil;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (mc->il[mid].id < id) lo = mid + 1;
        else hi = mid;
    }
    return lo < mc->nil && mc->il[lo].id == id ? &mc->il[lo] : NULL;
}

/* The procedure the walk is in. */
typedef struct {
    bool     ok;        /* it was added to Pdb.funcs: its sites are kept */
    uint32_t rva, size; /* rva + size fits in 32 bits */
    uint32_t sym_off;
    uint32_t iproc;     /* its PdbInlProc, NO_IPROC until its first site */
} ProcState;

/* A compressed unsigned (CVInfo.h CVUncompressData): 1, 2 or 4 bytes. False at the end or on a bad
 * first byte. */
static bool cv_uint(const uint8_t *a, uint64_t n, uint64_t *o, uint32_t *v) {
    if (*o >= n) return false;
    uint32_t x = a[*o];
    if ((x & 0x80) == 0) {
        *v = x;
        *o += 1;
        return true;
    }
    if ((x & 0xC0) == 0x80) {
        if (n - *o < 2) return false;
        *v = (x & 0x3F) << 8 | a[*o + 1];
        *o += 2;
        return true;
    }
    if ((x & 0xE0) == 0xC0) {
        if (n - *o < 4) return false;
        *v = (x & 0x1F) << 24 | (uint32_t)a[*o + 1] << 16 | (uint32_t)a[*o + 2] << 8 | a[*o + 3];
        *o += 4;
        return true;
    }
    return false;
}

static int64_t cv_signed(uint32_t v) { return (v & 1) ? -(int64_t)(v >> 1) : (int64_t)(v >> 1); }

/* The range [lo, hi) of the procedure (offsets from its start), cut at its end; empty is dropped. */
static void add_range(Ctx *c, const ProcState *ps, uint32_t site, uint64_t lo, uint64_t hi, int64_t line, uint32_t file) {
    Pdb *p = c->p;
    if (hi > ps->size) hi = ps->size;
    if (lo >= hi) return;
    if (c->nranges >= MAX_RANGES) { p->truncated = true; return; }
    PdbRange *r = arena_push(&c->m->iranges, sizeof *r);
    if (!r || c->m->iranges.blocks != 1) { c->err = PDB_ERR_MEMORY; return; }
    if (!c->ranges) c->ranges = r;
    r->lo = ps->rva + (uint32_t)lo;
    r->hi = ps->rva + (uint32_t)hi;
    r->line = line > 0 && line < LINE_MARK_LO ? (uint32_t)line : 0;
    r->file = file;
    r->site = site;
    r->pad = 0;
    c->nranges++;
}

/* A site's binary annotations (pdb-format.md 5, as tools/spike/pdb_probe.c evaluates them; LLVM's
 * llvm/DebugInfo/CodeView/SymbolRecord.h BinaryAnnotationsOpCode). The state starts at offset 0 from
 * the procedure's start with the declaration line and file. ChangeCodeOffset (3) and
 * ChangeCodeOffsetAndLineOffset (11) move the offset and open a range there with the current line,
 * closing the open one; ChangeCodeLength (4) closes the open one at its start + length and moves the
 * offset there; ChangeCodeLengthAndCodeOffset (12) is a closed range that leaves the offset at its
 * start. ChangeLineOffset (6) and ChangeFile (5) apply to the next range. The others carry one value
 * that changes neither. An unknown opcode or a value cut short ends the list (counted). Without a
 * declaration line (has_line false) the line deltas have nothing to count from: every range gets line 0. */
static void eval_annotations(Ctx *c, const ModCtx *mc, const ProcState *ps, uint32_t site, const uint8_t *a,
                             uint64_t n, bool has_line, uint32_t line0, uint32_t file0) {
    uint64_t o = 0, off = 0, open_lo = 0;
    int64_t line = has_line ? line0 : 0, open_line = 0;
    uint32_t file = file0, open_file = NO_FILE;
    bool open = false, bad = false;
    while (o < n) {
        uint32_t op, x = 0, y = 0;
        if (!cv_uint(a, n, &o, &op)) { bad = true; break; }
        if (op == 0) break;                         /* the end, or the padding after it */
        if (op > 13 || !cv_uint(a, n, &o, &x) || (op == 12 && !cv_uint(a, n, &o, &y))) { bad = true; break; }
        bool emit = false, closed = false;
        switch (op) {
        case 1:  off = x; break;                                            /* CodeOffset */
        case 3:  off += x; emit = true; break;                              /* ChangeCodeOffset */
        case 4:                                                             /* ChangeCodeLength */
            if (open) {
                add_range(c, ps, site, open_lo, open_lo + x, open_line, open_file);
                off = open_lo + x;
                open = false;
            }
            break;
        case 5:  file = file_of_id(mc, x); break;                           /* ChangeFile */
        case 6:  if (has_line) line += cv_signed(x); break;                 /* ChangeLineOffset */
        case 11: off += x & 0xF; if (has_line) line += cv_signed(x >> 4); emit = true; break;
        case 12: off += y; emit = true; closed = true; break;               /* length x, then delta y */
        default: break;             /* 2 code offset base, 7 line end, 8 range kind, 9 10 13 columns */
        }
        if (emit) {
            if (open) add_range(c, ps, site, open_lo, off, open_line, open_file);
            open = !closed;
            if (closed) add_range(c, ps, site, off, off + x, line, file);
            open_lo = off;
            open_line = line;
            open_file = file;
        }
        if (c->err) return;
    }
    if (bad) c->p->bad_inline++;    /* a range still open has no length: dropped */
}

/* The inline site record b (blen bytes, kind) whose enclosing site is parent (NO_SITE: the procedure)
 * at depth. Returns its index in the site table, or DEAD_SITE when it is dropped. */
static uint32_t add_site(Ctx *c, const ModCtx *mc, uint32_t mi, ProcState *ps, uint32_t parent, uint32_t depth,
                         uint32_t kind, const uint8_t *b, uint64_t blen) {
    Pdb *p = c->p;
    uint64_t ao = kind == S_INLINESITE2 ? 16 : 12;
    if (!ps->ok || parent == DEAD_SITE || blen < ao) { p->bad_inline++; return DEAD_SITE; }
    if (c->nsites >= MAX_SITES) { p->truncated = true; return DEAD_SITE; }
    if (ps->iproc == NO_IPROC) {
        PdbInlProc *ip = arena_push(&c->m->iprocs, sizeof *ip);
        if (!ip || c->m->iprocs.blocks != 1) { c->err = PDB_ERR_MEMORY; return DEAD_SITE; }
        if (!c->iprocs) c->iprocs = ip;
        ip->module = mi;
        ip->sym_off = ps->sym_off;
        ip->first_site = c->nsites;
        ip->nsites = 0;
        ip->first_range = c->nranges;
        ip->nranges = 0;
        ps->iproc = c->niprocs++;
    }
    PdbSite *s = arena_push(&c->m->isites, sizeof *s);
    if (!s || c->m->isites.blocks != 1) { c->err = PDB_ERR_MEMORY; return DEAD_SITE; }
    if (!c->sites) c->sites = s;
    uint32_t idx = c->nsites++;
    uint32_t inlinee = rd32(b + 8);
    const InlLine *il = inlinee_line(mc, inlinee);
    s->name = ipi_name(c, inlinee);
    s->inlinee = inlinee;
    s->parent = parent;
    s->depth = depth;
    s->decl_file = il ? il->file : NO_FILE;
    s->decl_line = il ? il->line : 0;
    s->first_range = c->nranges;
    if (c->err) return DEAD_SITE;
    if (!il) p->bad_inline++;       /* no inlinee lines in this module: its ranges have no line */
    eval_annotations(c, mc, ps, idx, b + ao, blen - ao, il != NULL, s->decl_line, s->decl_file);
    s->nranges = c->nranges - s->first_range;
    PdbInlProc *ip = &c->iprocs[ps->iproc];
    ip->nsites++;
    ip->nranges = c->nranges - ip->first_range;
    return idx;
}

/* An open scope of the walk: a procedure (site NO_SITE) or an inline site, closed by the record at
 * end. Other scopes (blocks, thunks) are not tracked: a site's parent is the nearest site around it. */
typedef struct {
    uint32_t end;
    uint32_t site;
} Scope;

/* One module's symbol records: procedures, and the inline sites nested in them. Module streams are
 * freed when pdb_open returns, so the sites are read here; they are keyed by (module, sym_off) of their
 * procedure, since Pdb.funcs is re-sorted later. A scope ends at the record its End field (body offset
 * 4) names, or at the first record past it when End is bad. */
static void walk_symbols(Ctx *c, uint32_t mi, const ModCtx *mc, Buf syms) {
    Pdb *p = c->p;
    Scope stk[PDB_MAX_DEPTH + 1];
    uint32_t sp = 0;
    ProcState ps;
    memset(&ps, 0, sizeof ps);
    for (uint64_t o = 4; in_range(syms.n, o, 4);) {
        uint32_t rl = rd16(syms.p + o), kind = rd16(syms.p + o + 2);
        if (rl < 2 || !in_range(syms.n, o + 2, rl)) { p->bad_modules++; return; }
        const uint8_t *b = syms.p + o + 4;
        uint64_t blen = rl - 2u;
        uint32_t end = blen >= 8 ? rd32(b + 4) : 0;
        while (sp > 0 && o >= stk[sp - 1].end) sp--;
        if (sp == 0) ps.ok = false;
        if (is_proc_kind(kind)) {
            size_t nlen;
            uint32_t rva;
            ps.ok = false;
            ps.iproc = NO_IPROC;
            if (blen < 36 || !cstr_in(b, blen, 35, &nlen) || !rva_of(p, rd16(b + 32), rd32(b + 28), &rva)) {
                p->bad_records++;
            } else {
                uint32_t fl = 0, size = rd32(b + 12), before = p->nfuncs;
                if (kind == 0x110F || kind == 0x1146 || kind == 0x1155 || kind == 0x1156) fl |= PDB_FUNC_STATIC;
                if (kind == 0x1146 || kind == 0x1147 || kind == 0x1156) fl |= PDB_FUNC_ID;
                if (!add_func(c, rva, size, b + 35, nlen, mi, (uint32_t)o, fl)) return;
                ps.ok = p->nfuncs > before;
                ps.rva = rva;
                ps.size = size < 0xFFFFFFFFu - rva ? size : 0xFFFFFFFFu - rva;
                ps.sym_off = (uint32_t)o;
            }
            sp = 0;                                     /* procedures do not nest */
            stk[sp].end = end;
            stk[sp++].site = NO_SITE;
        } else if (kind == S_INLINESITE || kind == S_INLINESITE2) {
            if (sp == 0) {
                p->bad_inline++;                        /* outside every procedure */
            } else if (sp > PDB_MAX_DEPTH) {
                p->truncated = true;
                if (end > o && end <= syms.n) {         /* skip the subtree */
                    o = end;
                    continue;
                }
                stk[sp - 1].site = DEAD_SITE;           /* no end to skip to: drop what nests here */
            } else {
                uint32_t idx = add_site(c, mc, mi, &ps, stk[sp - 1].site, sp, kind, b, blen);
                if (c->err) return;
                stk[sp].end = end;
                stk[sp++].site = idx;
            }
        }
        o += 2 + (uint64_t)rl;
    }
}

static void process_module(Ctx *c, uint32_t mi) {
    Pdb *p = c->p;
    const PdbModule *md = &p->mods[mi];
    if (md->stream == NO_STREAM) return;
    arena_reset(&c->m->sb);
    Buf ms;
    PdbError e = stream_load(c->m, md->stream, &c->m->sb, &ms);
    if (e == PDB_ERR_MEMORY) { c->err = e; return; }
    uint64_t need = (uint64_t)md->sym_bytes + md->c11_bytes + md->c13_bytes;
    if (e != PDB_OK || need > ms.n) { p->bad_modules++; return; }
    if (need == 0) return;

    ModCtx mc;
    memset(&mc, 0, sizeof mc);
    Buf c13 = { ms.p + md->sym_bytes + (size_t)md->c11_bytes, md->c13_bytes };
    uint64_t o = 0;
    uint32_t kind;
    bool ign;
    Buf d;
    int r;
    while ((r = sub_next(c13, &o, &kind, &ign, &d)) > 0) {
        if (ign) continue;
        if (kind == 0xF4 && !mc.chk.p) mc.chk = d;
        else if (kind == 0xF6 && !mc.inl.p) mc.inl = d;
    }
    if (r < 0) p->bad_lines++;
    if (mc.chk.p) read_checksums(c, &mc);
    if (c->err) return;
    if (mc.inl.p) read_inlinee_lines(c, &mc);
    if (c->err) return;
    o = 0;
    while ((r = sub_next(c13, &o, &kind, &ign, &d)) > 0) {
        if (ign || kind != 0xF2) continue;
        read_lines(c, &mc, d);
        if (c->err) return;
    }

    if (md->sym_bytes) {
        if (md->sym_bytes < 4 || rd32(ms.p) != 4) p->bad_modules++;    /* CV_SIGNATURE_C13 */
        else walk_symbols(c, mi, &mc, (Buf){ ms.p, md->sym_bytes });
    }
}

/* ---- lookup ---------------------------------------------------------------------------------- */

/* The entry of f[0..n) holding rva. Entries are sorted by start; the last start at or before rva is
 * the answer, and a few before it are tried when that one ends too early (folded functions). */
static const PdbFunc *cover(const PdbFunc *f, uint32_t n, uint32_t rva) {
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (f[mid].rva <= rva) lo = mid + 1;
        else hi = mid;
    }
    for (uint32_t k = 0; k < BACK_WALK && k < lo; k++) {
        const PdbFunc *e = &f[lo - 1 - k];
        if (rva - e->rva < e->size) return e;
    }
    return NULL;
}

const PdbFunc *pdb_func_find(const Pdb *p, uint32_t rva) {
    return cover(p->funcs, p->nfuncs, rva);
}

bool pdb_line_find(const Pdb *p, uint32_t rva, PdbLoc *out) {
    uint32_t lo = 0, hi = p->nlines;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (p->lines[mid].rva <= rva) lo = mid + 1;
        else hi = mid;
    }
    for (uint32_t k = 0; k < BACK_WALK && k < lo; k++) {
        const PdbLine *l = &p->lines[lo - 1 - k];
        if (rva < l->end) {
            out->line = l->line;
            out->file = l->file < p->nfiles ? p->files[l->file] : NULL;
            return true;
        }
    }
    return false;
}

static const PdbInlProc *iproc_of(const Pdb *p, const PdbFunc *f) {
    if (f->module == UINT32_MAX) return NULL;
    uint64_t key = (uint64_t)f->module << 32 | f->sym_off;
    uint32_t lo = 0, hi = p->_niprocs;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const PdbInlProc *ip = &p->_iprocs[mid];
        if (((uint64_t)ip->module << 32 | ip->sym_off) < key) lo = mid + 1;
        else hi = mid;
    }
    if (lo < p->_niprocs && p->_iprocs[lo].module == f->module && p->_iprocs[lo].sym_off == f->sym_off)
        return &p->_iprocs[lo];
    return NULL;
}

static const PdbRange *site_range(const Pdb *p, const PdbSite *s, uint32_t rva) {
    for (uint32_t k = 0; k < s->nranges; k++) {
        const PdbRange *r = &p->ranges[s->first_range + k];
        if (rva >= r->lo && rva < r->hi) return r;
    }
    return NULL;
}

static const char *file_name(const Pdb *p, uint32_t f) {
    return f < p->nfiles ? p->files[f] : NULL;
}

int pdb_lookup(const Pdb *p, uint32_t rva, PdbFrame *out, int cap, bool *truncated) {
    if (truncated) *truncated = false;
    if (cap < 1) return 0;
    const PdbFunc *f = pdb_func_find(p, rva);
    if (!f) return 0;

    /* The deepest site with a range holding rva (the first of equal depth), then its parents. */
    uint32_t chain[PDB_MAX_DEPTH];
    int nc = 0;
    const PdbInlProc *ip = iproc_of(p, f);
    if (ip) {
        uint32_t best = NO_SITE, depth = 0;
        for (uint32_t k = 0; k < ip->nranges; k++) {
            const PdbRange *r = &p->ranges[ip->first_range + k];
            if (rva >= r->lo && rva < r->hi && p->sites[r->site].depth > depth) {
                depth = p->sites[r->site].depth;
                best = r->site;
            }
        }
        for (uint32_t s = best; s < p->nsites && nc < PDB_MAX_DEPTH; s = p->sites[s].parent) chain[nc++] = s;
    }
    int keep = nc;
    if (keep > cap - 1) {
        keep = cap - 1;
        if (truncated) *truncated = true;
    }
    int n = 0;
    for (int i = 0; i < keep; i++) {
        const PdbSite *s = &p->sites[chain[i]];
        const PdbRange *r = site_range(p, s, rva);
        PdbFrame *o = &out[n++];
        o->name = s->name;
        o->file = r ? file_name(p, r->file) : NULL;
        o->line = r ? r->line : 0;
        o->decl_file = file_name(p, s->decl_file);
        o->decl_line = s->decl_line;
        o->func_rva = 0;
        o->inlinee = s->inlinee;
        o->inlined = true;
    }
    PdbLoc loc;
    PdbFrame *o = &out[n++];
    if (!pdb_line_find(p, rva, &loc)) {
        loc.file = NULL;
        loc.line = 0;
    }
    o->name = f->name;
    o->file = loc.file;
    o->line = loc.line;
    o->decl_file = NULL;
    o->decl_line = 0;
    o->func_rva = f->rva;
    o->inlinee = 0;
    o->inlined = false;
    return n;
}

bool pdb_matches(const Pdb *p, const uint8_t guid[16], uint32_t age) {
    return p->_open && memcmp(p->guid, guid, 16) == 0 && p->age == age;
}

/* ---- publics --------------------------------------------------------------------------------- */

/* Code publics (S_PUB32: flags, offset, segment, name) at addresses no procedure covers. The record
 * stream holds them among other records; the address map of the publics stream only orders them. */
static void read_publics(Ctx *c, uint32_t stream) {
    Pdb *p = c->p;
    if (stream == NO_STREAM) return;
    arena_reset(&c->m->sb);
    Buf s;
    PdbError e = stream_load(c->m, stream, &c->m->sb, &s);
    if (e == PDB_ERR_MEMORY) { c->err = e; return; }
    if (e != PDB_OK) { p->bad_records++; return; }
    uint32_t nprocs = p->nfuncs;
    for (uint64_t o = 0; in_range(s.n, o, 4);) {
        uint32_t rl = rd16(s.p + o), kind = rd16(s.p + o + 2);
        if (rl < 2 || !in_range(s.n, o + 2, rl)) { p->bad_records++; return; }
        const uint8_t *b = s.p + o + 4;
        uint64_t blen = rl - 2u;
        if (kind == S_PUB32 && blen >= 11 && (rd32(b) & 3u) != 0) {
            size_t nlen;
            uint32_t rva;
            if (!cstr_in(b, blen, 10, &nlen) || !rva_of(p, rd16(b + 8), rd32(b + 4), &rva)) {
                p->bad_records++;
            } else if (!cover(p->funcs, nprocs, rva)) {
                uint32_t before = p->nfuncs;
                if (!add_func(c, rva, 0, b + 10, nlen, UINT32_MAX, (uint32_t)o, PDB_FUNC_PUBLIC)) return;
                p->publics_added += p->nfuncs - before;
            }
        }
        o += 2 + (uint64_t)rl;
    }
}

/* Sizes of the publics: up to the next entry that starts later, or the end of the section. */
static void size_publics(Pdb *p) {
    uint64_t nxt = 0xFFFFFFFFu;
    for (uint32_t i = p->nfuncs; i-- > 0;) {
        PdbFunc *f = &p->funcs[i];
        if (i + 1 < p->nfuncs && p->funcs[i + 1].rva > f->rva) nxt = p->funcs[i + 1].rva;
        if (!(f->flags & PDB_FUNC_PUBLIC)) continue;
        uint64_t end = f->rva;      /* an address outside every section has no known extent */
        for (uint32_t s = 0; s < p->nsects; s++) {
            const PdbSection *sc = &p->sects[s];
            if (f->rva >= sc->rva && f->rva - sc->rva < sc->vsize) {
                uint64_t se = (uint64_t)sc->rva + sc->vsize;
                end = nxt < se ? nxt : se;
                break;
            }
        }
        f->size = end > f->rva ? (uint32_t)(end - f->rva) : 0;
    }
}

/* ---- open ------------------------------------------------------------------------------------ */

static void release(Pdb *p) {
    if (p->_funcs.first) arena_release(&p->_funcs);
    if (p->_lines.first) arena_release(&p->_lines);
    if (p->_files.first) arena_release(&p->_files);
    if (p->_misc.first) arena_release(&p->_misc);
    memset(p, 0, sizeof *p);
}

static void *keep_table(Pdb *p, const void *src, uint32_t n, size_t esz) {
    if (n == 0) return NULL;
    void *d = arena_push(&p->_misc, (size_t)n * esz);
    if (d) memcpy(d, src, (size_t)n * esz);
    return d;
}

static PdbError pdb_build(Pdb *p, Msf *m) {
    Ctx c;
    memset(&c, 0, sizeof c);
    c.p = p;
    c.m = m;
    if (!arena_init(&p->_funcs, (size_t)MAX_FUNCS * sizeof(PdbFunc) + 4096) ||
        !arena_init(&p->_lines, (size_t)MAX_LINES * sizeof(PdbLine) + 4096) ||
        !arena_init(&p->_files, (size_t)PDB_MAX_FILES * sizeof(char *) + 4096) ||
        !arena_init(&p->_misc, (size_t)1 << 32))
        return PDB_ERR_MEMORY;

    PdbError e = msf_open(m);
    if (e != PDB_OK) return e;
    uint32_t names_stream = 0, symrec_stream = NO_STREAM;
    Buf dbi;
    if ((e = read_info(p, m, &names_stream)) != PDB_OK) return e;
    if ((e = read_names(&c, names_stream)) != PDB_OK) return e;
    if ((e = read_dbi(&c, &dbi, &symrec_stream)) != PDB_OK) return e;
    if ((e = read_ipi(&c)) != PDB_OK) return e;

    for (uint32_t i = 0; i < p->nmods && !c.err; i++) process_module(&c, i);
    if (c.err) return c.err;

    /* The inline tables, out of the scratch arenas. Modules and their records were walked in order, so
     * the procedures are already sorted by (module, sym_off). */
    p->sites = keep_table(p, c.sites, c.nsites, sizeof *c.sites);
    p->ranges = keep_table(p, c.ranges, c.nranges, sizeof *c.ranges);
    p->_iprocs = keep_table(p, c.iprocs, c.niprocs, sizeof *c.iprocs);
    if ((c.nsites && !p->sites) || (c.nranges && !p->ranges) || (c.niprocs && !p->_iprocs)) return PDB_ERR_MEMORY;
    p->nsites = c.nsites;
    p->nranges = c.nranges;
    p->_niprocs = c.niprocs;

    if (!sort_by_key(p->funcs, p->nfuncs, sizeof(PdbFunc), &m->tmp)) return PDB_ERR_MEMORY;
    read_publics(&c, symrec_stream);
    if (c.err) return c.err;
    /* the rva order is relied on by pdb_func_find (cover) and by fmt_pe.c's pdb_starts_at */
    if (!sort_by_key(p->funcs, p->nfuncs, sizeof(PdbFunc), &m->tmp)) return PDB_ERR_MEMORY;
    size_publics(p);
    if (!sort_by_key(p->lines, p->nlines, sizeof(PdbLine), &m->tmp)) return PDB_ERR_MEMORY;
    p->_open = true;
    return PDB_OK;
}

static PdbError open_msf(Pdb *p, Msf *m) {
    PdbError e = PDB_ERR_MEMORY;
    if (arena_init(&m->tmp, (size_t)1 << 32) && arena_init(&m->sb, (size_t)1 << 31) &&
        arena_init(&m->isites, (size_t)MAX_SITES * sizeof(PdbSite) + 4096) &&
        arena_init(&m->iranges, (size_t)MAX_RANGES * sizeof(PdbRange) + 4096) &&
        arena_init(&m->iprocs, (size_t)MAX_SITES * sizeof(PdbInlProc) + 4096))
        e = pdb_build(p, m);
    Arena *scratch[5] = { &m->tmp, &m->sb, &m->isites, &m->iranges, &m->iprocs };
    for (int i = 0; i < 5; i++)
        if (scratch[i]->first) arena_release(scratch[i]);
    if (e != PDB_OK) release(p);
    return e;
}

PdbError pdb_open_mem(Pdb *p, const void *data, size_t size) {
    memset(p, 0, sizeof *p);
    Msf m;
    memset(&m, 0, sizeof m);
    m.f.h = -1;
    m.mem = data ? data : (const uint8_t *)"";
    m.size = size;
    return open_msf(p, &m);
}

PdbError pdb_open(Pdb *p, const char *path) {
    memset(p, 0, sizeof *p);
    Msf m;
    memset(&m, 0, sizeof m);
    m.f.h = -1;
    if (os_file_open_read(path, OS_OPEN_REGULAR, &m.f) != OS_OK) return PDB_ERR_IO;
    uint64_t size = 0;
    if (os_file_size(m.f, &size) != OS_OK) {
        os_file_close(&m.f);
        return PDB_ERR_IO;
    }
    m.size = size;
    PdbError e = open_msf(p, &m);
    os_file_close(&m.f);
    return e;
}

/* The key of a PDB from its info stream's first 28 bytes only: no tables, a few small reads. */
PdbError pdb_read_key(const char *path, uint8_t guid[16], uint32_t *age) {
    Msf m;
    memset(&m, 0, sizeof m);
    m.f.h = -1;
    if (os_file_open_read(path, OS_OPEN_REGULAR, &m.f) != OS_OK) return PDB_ERR_IO;
    uint64_t size = 0;
    PdbError e = PDB_ERR_IO;
    if (os_file_size(m.f, &size) == OS_OK && arena_init(&m.tmp, (size_t)1 << 30)) {
        m.size = size;
        e = msf_open(&m);
        if (e == PDB_OK && (m.nstreams < 2 || m.ssize[1] < 28)) e = PDB_ERR_FORMAT;
        if (e == PDB_OK) {
            uint8_t b[28];
            uint64_t nb = ((uint64_t)m.ssize[1] + m.bs - 1) / m.bs;
            e = read_blocks(&m, m.dir + m.soff[1], nb, sizeof b, b);
            if (e == PDB_OK && rd32(b) != 20000404u) e = PDB_ERR_FORMAT;
            if (e == PDB_OK) {
                *age = rd32(b + 8);
                memcpy(guid, b + 12, 16);
            }
        }
        arena_release(&m.tmp);
    }
    os_file_close(&m.f);
    return e;
}

void pdb_close(Pdb *p) {
    if (!p->_open && !p->_funcs.first && !p->_misc.first) return;
    release(p);
}
