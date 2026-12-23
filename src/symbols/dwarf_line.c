#include "symbols/dwarf_line.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------- reader */

typedef struct {
    const uint8_t *p;
    const uint8_t *end;
    bool           err; /* sticky: a read ran past end or was malformed */
} Rd;

static size_t rd_left(const Rd *r) { return (size_t)(r->end - r->p); }

static uint8_t rd_u8(Rd *r)
{
    if (r->p >= r->end) { r->err = true; return 0; }
    return *r->p++;
}

static uint64_t rd_uint(Rd *r, unsigned n)
{
    uint64_t v = 0;
    if (rd_left(r) < n) { r->err = true; r->p = r->end; return 0; }
    for (unsigned i = 0; i < n; i++) v |= (uint64_t)r->p[i] << (8 * i);
    r->p += n;
    return v;
}

static void rd_skip(Rd *r, uint64_t n)
{
    if (n > rd_left(r)) { r->err = true; r->p = r->end; return; }
    r->p += n;
}

static uint64_t rd_uleb(Rd *r)
{
    uint64_t v = 0;
    unsigned shift = 0;
    for (;;) {
        uint8_t b = rd_u8(r);
        if (r->err) return 0;
        if (shift < 64) v |= (uint64_t)(b & 0x7f) << shift;
        shift += 7;
        if (!(b & 0x80)) return v;
    }
}

static int64_t rd_sleb(Rd *r)
{
    uint64_t v = 0;
    unsigned shift = 0;
    uint8_t b;
    do {
        b = rd_u8(r);
        if (r->err) return 0;
        if (shift < 64) v |= (uint64_t)(b & 0x7f) << shift;
        shift += 7;
    } while (b & 0x80);
    if (shift < 64 && (b & 0x40)) v |= ~(uint64_t)0 << shift;
    return (int64_t)v;
}

/* A NUL-terminated string inside the reader's bounds. */
static const uint8_t *rd_cstr(Rd *r, size_t *len)
{
    const uint8_t *s = r->p;
    const uint8_t *z = s < r->end ? memchr(s, 0, rd_left(r)) : NULL;
    if (!z) { r->err = true; r->p = r->end; *len = 0; return (const uint8_t *)""; }
    *len = (size_t)(z - s);
    r->p = z + 1;
    return s;
}

/* ------------------------------------------------------------ context */

typedef struct {
    const uint8_t *line;     size_t line_size;
    const uint8_t *line_str; size_t line_str_size;
    const uint8_t *str;      size_t str_size;
    Arena *out;
    Arena *scratch;
    size_t *path_left; /* bytes of path text still allowed in out */
    uint32_t *paths_dropped;
} DwlCtx;

typedef struct { const uint8_t *s; size_t len; } Str;

typedef struct {
    size_t         unit_end;     /* offset in section */
    unsigned       version;
    unsigned       offset_size;  /* 4 or 8 */
    uint8_t        min_inst, max_ops, default_is_stmt, line_range, opcode_base;
    int8_t         line_base;
    uint8_t        std_len[256];
    Rd             tables;       /* directory and file tables, up to the program */
    Rd             program;
    size_t         ndirs;
    size_t         nslots;       /* file slots, see header */
} Hdr;

enum { U_OK, U_BAD, U_END };

/* ------------------------------------------------------------- tables */

typedef struct { uint64_t u; Str s; } Val;

static const Str k_empty = { (const uint8_t *)"", 0 };

static Str section_str(const uint8_t *sec, size_t size, uint64_t off)
{
    if (!sec || off >= size) return k_empty;
    const uint8_t *z = memchr(sec + off, 0, size - (size_t)off);
    if (!z) return k_empty;
    Str s = { sec + off, (size_t)(z - (sec + off)) };
    return s;
}

static bool dwl_read_form(const DwlCtx *c, const Hdr *h, Rd *r, uint64_t form, Val *v)
{
    v->u = 0;
    v->s = k_empty;
    switch (form) {
    case 0x08: v->s.s = rd_cstr(r, &v->s.len); break;                              /* string */
    case 0x0e: v->s = section_str(c->str, c->str_size, rd_uint(r, h->offset_size)); break;
    case 0x1f: v->s = section_str(c->line_str, c->line_str_size, rd_uint(r, h->offset_size)); break;
    case 0x0b: v->u = rd_uint(r, 1); break;                                        /* data1 */
    case 0x05: v->u = rd_uint(r, 2); break;
    case 0x06: v->u = rd_uint(r, 4); break;
    case 0x07: v->u = rd_uint(r, 8); break;
    case 0x1e: rd_skip(r, 16); break;                                              /* data16 (MD5) */
    case 0x0f: v->u = rd_uleb(r); break;                                           /* udata */
    case 0x09: rd_skip(r, rd_uleb(r)); break;                                      /* block */
    default: return false;
    }
    return !r->err;
}

/* NULL with *oom set: the arena is out of memory. NULL without: the path
 * budget is spent (a few tiny entries naming one huge directory), the entry
 * stays "no such file". */
static const char *make_path(const DwlCtx *c, Str dir, bool has_dir, Str name, bool *oom)
{
    bool join = has_dir && dir.len > 0 && name.len > 0 && name.s[0] != '/';
    size_t sep = join && dir.s[dir.len - 1] != '/';
    size_t n = name.len + (join ? dir.len + sep : 0);
    if (n + 1 > *c->path_left) { (*c->paths_dropped)++; return NULL; }
    char *p = arena_push(c->out, n + 1);
    if (!p) { *oom = true; return NULL; }
    *c->path_left -= n + 1;
    char *q = p;
    if (join) {
        memcpy(q, dir.s, dir.len); q += dir.len;
        if (sep) *q++ = '/';
    }
    memcpy(q, name.s, name.len);
    q[name.len] = 0;
    return p;
}

/* Reads the v5 entry-format list: up to 8 (type, form) pairs. */
typedef struct { uint8_t n; uint64_t type[8]; uint64_t form[8]; } Fmt;

static bool read_fmt(Rd *r, Fmt *f)
{
    f->n = rd_u8(r);
    if (f->n > 8) return false;
    for (unsigned i = 0; i < f->n; i++) { f->type[i] = rd_uleb(r); f->form[i] = rd_uleb(r); }
    return !r->err;
}

/* Count mode (store false): sets h->ndirs and h->nslots only. Store mode:
 * dirs[h->ndirs] and files[h->nslots] (zeroed) are filled. Same control flow
 * in both, so the counts always match. False: malformed (or out of memory when
 * *oom is set). */
static bool parse_tables(const DwlCtx *c, Hdr *h, bool store, Str *dirs, const char **files, bool *oom)
{
    Rd rd = h->tables; /* a copy: the header can be parsed again */
    Rd *r = &rd;
    if (h->version >= 5) {
        for (int pass = 0; pass < 2; pass++) { /* 0: directories, 1: files */
            Fmt f;
            if (!read_fmt(r, &f)) return false;
            uint64_t count = rd_uleb(r);
            if (r->err) return false;
            /* Every entry takes at least one byte, so the bytes left bound the
             * count; a format without fields cannot describe any entry. */
            if (f.n == 0 ? count > 0 : count > rd_left(r)) return false;
            if (!store) { if (pass == 0) h->ndirs = (size_t)count; else h->nslots = (size_t)count; }
            for (uint64_t i = 0; i < count; i++) {
                Str path = k_empty;
                uint64_t dir = 0;
                for (unsigned k = 0; k < f.n; k++) {
                    Val v;
                    if (!dwl_read_form(c, h, r, f.form[k], &v)) return false;
                    if (f.type[k] == 1) path = v.s;
                    else if (f.type[k] == 2) dir = v.u;
                }
                if (!store) continue;
                if (pass == 0) { dirs[i] = path; continue; }
                bool has = dir < h->ndirs;
                files[i] = make_path(c, has ? dirs[dir] : k_empty, has, path, oom);
                if (!files[i] && *oom) return false;
            }
        }
        return true;
    }
    size_t nd = 0, nf = 0;
    for (;;) {
        size_t len;
        const uint8_t *s = rd_cstr(r, &len);
        if (r->err) return false;
        if (len == 0) break;
        if (store && nd < h->ndirs) { dirs[nd].s = s; dirs[nd].len = len; }
        nd++;
    }
    for (;;) {
        size_t len;
        const uint8_t *s = rd_cstr(r, &len);
        if (r->err) return false;
        if (len == 0) break;
        uint64_t dir = rd_uleb(r);
        rd_uleb(r); rd_uleb(r); /* mtime, length */
        if (r->err) return false;
        if (store && nf + 1 < h->nslots) {
            Str name = { s, len };
            bool has = dir > 0 && dir <= h->ndirs;
            files[nf + 1] = make_path(c, has ? dirs[dir - 1] : k_empty, has, name, oom);
            if (!files[nf + 1] && *oom) return false;
        }
        nf++;
    }
    if (!store) { h->ndirs = nd; h->nslots = nf + 1; }
    return true;
}

/* ------------------------------------------------------------- header */

static int next_unit(const DwlCtx *c, size_t *pos, Hdr *h)
{
    if (*pos >= c->line_size) return U_END;
    Rd r = { c->line + *pos, c->line + c->line_size, false };
    uint64_t len = rd_uint(&r, 4);
    h->offset_size = 4;
    if (len == 0xffffffffu) { len = rd_uint(&r, 8); h->offset_size = 8; }
    if (r.err || (h->offset_size == 4 && len >= 0xfffffff0u) || len > rd_left(&r)) {
        *pos = c->line_size; /* cannot find the next unit */
        return U_BAD;
    }
    size_t body = (size_t)(r.p - c->line);
    h->unit_end = body + (size_t)len;
    *pos = h->unit_end;
    Rd u = { r.p, c->line + h->unit_end, false };

    h->version = (unsigned)rd_uint(&u, 2);
    if (u.err || h->version < 2 || h->version > 5) return U_BAD;
    if (h->version >= 5) { rd_uint(&u, 1); rd_uint(&u, 1); } /* address_size, seg_selector_size */
    uint64_t hlen = rd_uint(&u, h->offset_size);
    if (u.err || hlen > rd_left(&u)) return U_BAD;
    h->program = (Rd){ u.p + hlen, u.end, false };
    u.end = u.p + hlen;
    h->min_inst = rd_u8(&u);
    h->max_ops = h->version >= 4 ? rd_u8(&u) : 1;
    h->default_is_stmt = rd_u8(&u);
    h->line_base = (int8_t)rd_u8(&u);
    h->line_range = rd_u8(&u);
    h->opcode_base = rd_u8(&u);
    if (u.err || h->line_range == 0 || h->opcode_base == 0 || h->max_ops == 0) return U_BAD;
    memset(h->std_len, 0, sizeof h->std_len);
    for (unsigned i = 1; i < h->opcode_base; i++) h->std_len[i] = rd_u8(&u);
    if (u.err) return U_BAD;
    h->tables = u;
    h->ndirs = h->nslots = 0;
    return U_OK;
}

/* ------------------------------------------------------------ program */

typedef struct { uint64_t addr, end; size_t first; size_t count; } Seq; /* end: addr of the last row */

typedef struct {
    DwarfLineRow *rows; size_t row_cap; /* NULL rows: count only */
    Seq          *seqs; size_t seq_cap;
    size_t        nrows, nseqs;         /* committed (whole sequences) */
} Sink;

/* Runs one unit's program. Rows of a sequence are kept only when its
 * end_sequence is reached; false when the program was cut short or malformed
 * (what was committed stays). Control flow does not depend on sink->rows. */
static bool run_program(const Hdr *h, Sink *k, uint32_t unit_base)
{
    Rd r = h->program;
    size_t pend = k->nrows;      /* rows written, committed or not */
    bool seq_open = false;
    uint64_t addr = 0, op_index = 0;
    uint64_t file = 1, column = 0;
    uint32_t line = 1;
    uint32_t flags = h->default_is_stmt ? DWARF_LINE_IS_STMT : 0;
    uint64_t seq_addr = 0;

#define RESET() do { addr = 0; op_index = 0; file = 1; line = 1; column = 0; \
                     flags = h->default_is_stmt ? DWARF_LINE_IS_STMT : 0; } while (0)
#define ADVANCE(n) do { uint64_t n_ = (n); \
    if (h->max_ops == 1) addr += (uint64_t)h->min_inst * n_; \
    else { addr += (uint64_t)h->min_inst * ((op_index + n_) / h->max_ops); \
           op_index = (op_index + n_) % h->max_ops; } } while (0)

    while (r.p < r.end && !r.err) {
        bool emit = false, end_seq = false;
        uint8_t op = rd_u8(&r);
        if (op >= h->opcode_base) {
            unsigned adj = op - h->opcode_base;
            ADVANCE(adj / h->line_range);
            line = (uint32_t)((uint64_t)line + (uint64_t)(int64_t)(h->line_base + (int)(adj % h->line_range)));
            emit = true;
        } else switch (op) {
        case 0: {
            uint64_t len = rd_uleb(&r);
            if (r.err) break;
            if (len == 0) break;
            if (len > rd_left(&r)) { r.err = true; break; }
            const uint8_t *ext_end = r.p + len;
            uint8_t sub = rd_u8(&r);
            if (sub == 1) { end_seq = true; emit = true; }
            else if (sub == 2) {
                size_t n = (size_t)len - 1;
                addr = rd_uint(&r, (unsigned)(n > 8 ? 8 : n));
                op_index = 0;
            }
            r.p = ext_end;
            break;
        }
        case 1: emit = true; break;
        case 2: ADVANCE(rd_uleb(&r)); break;
        case 3: line = (uint32_t)((uint64_t)line + (uint64_t)rd_sleb(&r)); break;
        case 4: file = rd_uleb(&r); break;
        case 5: column = rd_uleb(&r); break;
        case 6: flags ^= DWARF_LINE_IS_STMT; break;
        case 7: flags |= DWARF_LINE_BASIC_BLOCK; break;
        case 8: ADVANCE((255u - h->opcode_base) / h->line_range); break;
        case 9: addr += rd_uint(&r, 2); op_index = 0; break;
        case 10: flags |= DWARF_LINE_PROLOGUE_END; break;
        case 11: flags |= DWARF_LINE_EPILOGUE_BEGIN; break;
        default:
            for (unsigned i = 0; i < h->std_len[op]; i++) rd_uleb(&r);
            break;
        }
        if (r.err || !emit) continue;

        if (k->rows) {
            if (pend >= k->row_cap) { r.err = true; break; }
            DwarfLineRow *row = &k->rows[pend];
            row->addr = addr;
            row->file = file < h->nslots ? unit_base + (uint32_t)file : DWARF_LINE_NO_FILE;
            row->line = line;
            row->column = column > UINT32_MAX ? UINT32_MAX : (uint32_t)column;
            row->flags = flags | (end_seq ? DWARF_LINE_END_SEQUENCE : 0);
        }
        if (!seq_open) { seq_open = true; seq_addr = addr; }
        pend++;
        flags &= DWARF_LINE_IS_STMT;
        if (end_seq) {
            if (k->seqs) {
                if (k->nseqs >= k->seq_cap) { r.err = true; break; }
                k->seqs[k->nseqs] = (Seq){ seq_addr, addr, k->nrows, pend - k->nrows };
            }
            k->nseqs++;
            k->nrows = pend;
            seq_open = false;
            RESET();
        }
    }
#undef RESET
#undef ADVANCE
    return !r.err && !seq_open;
}

/* ------------------------------------------------------------- driver */

static int seq_cmp(const void *a, const void *b)
{
    const Seq *x = a, *y = b;
    if (x->addr != y->addr) return x->addr < y->addr ? -1 : 1;
    if (x->end != y->end) return x->end < y->end ? -1 : 1;
    return x->first < y->first ? -1 : x->first > y->first;
}

static void *push_array(Arena *a, size_t n, size_t each)
{
    if (n == 0) return NULL;
    if (n > SIZE_MAX / each) return NULL;
    return arena_push(a, n * each);
}

/* File slots of all units must fit a uint32_t row index (DWARF_LINE_NO_FILE
 * is the top value). Pass 1 and 2 apply it to the same running sum. */
static bool slots_fit(size_t used, size_t add)
{
    return used <= UINT32_MAX - 1 && add <= (size_t)UINT32_MAX - 1 - used;
}

bool dwarf_line_parse(DwarfLineTable *t, Arena *out, Arena *scratch,
                      const uint8_t *line, size_t line_size,
                      const uint8_t *line_str, size_t line_str_size,
                      const uint8_t *str, size_t str_size)
{
    memset(t, 0, sizeof *t);
    size_t path_left = 0;
    uint32_t paths_dropped = 0, seqs_dropped = 0;
    DwlCtx c = { line, line_size, line_str, line_str_size, str, str_size, out, scratch, &path_left,
              &paths_dropped };
    /* Path text in out is capped well above any real table. */
    size_t in = line_size + line_str_size;
    size_t budget = in > (SIZE_MAX - ((size_t)1 << 20)) / 64 ? SIZE_MAX : in * 64 + ((size_t)1 << 20);
    Hdr *h = arena_push(scratch, sizeof *h);
    if (!h) return false;

    /* Pass 1: count rows, sequences and file slots. */
    Sink cnt = { 0 };
    size_t slots = 0, max_dirs = 0;
    uint32_t units = 0, bad = 0;
    size_t pos = 0;
    for (;;) {
        int st = next_unit(&c, &pos, h);
        if (st == U_END) break;
        if (st == U_BAD) { bad++; continue; }
        bool oom = false;
        if (!parse_tables(&c, h, false, NULL, NULL, &oom) || !slots_fit(slots, h->nslots)) { bad++; continue; }
        units++;
        slots += h->nslots;
        if (h->ndirs > max_dirs) max_dirs = h->ndirs;
        if (!run_program(h, &cnt, 0)) bad++;
    }

    DwarfLineRow *rows = push_array(out, cnt.nrows, sizeof *rows);
    const char **files = push_array(out, slots, sizeof *files);
    DwarfLineRow *tmp = push_array(scratch, cnt.nrows, sizeof *tmp);
    Seq *seqs = push_array(scratch, cnt.nseqs, sizeof *seqs);
    Str *dirs = push_array(scratch, max_dirs, sizeof *dirs); /* reused by every unit */
    if ((cnt.nrows && (!rows || !tmp)) || (slots && !files) || (cnt.nseqs && !seqs) ||
        (max_dirs && !dirs))
        return false;
    if (files) memset(files, 0, slots * sizeof *files);

    /* Pass 2: store. Same units, same results as pass 1. */
    path_left = budget;
    Sink sk = { tmp, cnt.nrows, seqs, cnt.nseqs, 0, 0 };
    size_t unit_base = 0;
    pos = 0;
    for (;;) {
        int st = next_unit(&c, &pos, h);
        if (st == U_END) break;
        if (st == U_BAD) continue;
        bool oom = false;
        if (!parse_tables(&c, h, false, NULL, NULL, &oom) || !slots_fit(unit_base, h->nslots)) continue;
        if (!parse_tables(&c, h, true, dirs, files + unit_base, &oom)) {
            if (oom) return false;
            continue;
        }
        run_program(h, &sk, (uint32_t)unit_base);
        unit_base += h->nslots;
    }

    /* Sequences in address order, each copied whole. A sequence whose
     * addresses decrease is dropped; so is one that starts before the end of
     * the previous kept sequence (see the header). */
    size_t ns = 0;
    for (size_t i = 0; i < sk.nseqs; i++) {
        bool ok = true;
        for (size_t k = seqs[i].first + 1; k < seqs[i].first + seqs[i].count; k++)
            if (tmp[k].addr < tmp[k - 1].addr) { ok = false; break; }
        if (ok) seqs[ns++] = seqs[i]; else seqs_dropped++;
    }
    qsort(seqs, ns, sizeof *seqs, seq_cmp);
    size_t n = 0;
    uint64_t prev_end = 0;
    for (size_t i = 0; i < ns; i++) {
        if (seqs[i].addr < prev_end) { seqs_dropped++; continue; }
        prev_end = seqs[i].end;
        memcpy(rows + n, tmp + seqs[i].first, seqs[i].count * sizeof *rows);
        n += seqs[i].count;
    }
    t->rows = rows;
    t->row_count = n;
    t->files = (const char *const *)files;
    t->file_count = slots;
    t->units = units;
    t->bad_units = bad;
    t->dropped_seqs = seqs_dropped;
    t->paths_dropped = paths_dropped;
    return true;
}

const DwarfLineRow *dwarf_line_lookup(const DwarfLineTable *t, uint64_t addr)
{
    size_t lo = 0, hi = t->row_count; /* first row with row.addr > addr */
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (t->rows[mid].addr <= addr) lo = mid + 1; else hi = mid;
    }
    if (lo == 0) return NULL;
    const DwarfLineRow *r = &t->rows[lo - 1];
    return (r->flags & DWARF_LINE_END_SEQUENCE) ? NULL : r;
}

const char *dwarf_line_file(const DwarfLineTable *t, uint32_t file)
{
    return file < t->file_count ? t->files[file] : NULL;
}
