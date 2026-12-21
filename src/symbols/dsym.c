#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#include "symbols/dsym.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "symbols/dwarf_line.h"

#define NONE UINT32_MAX

/* ------------------------------------------------------------ constants */

#define DW_TAG_inlined_subroutine 0x1d
#define DW_TAG_compile_unit       0x11
#define DW_TAG_partial_unit       0x3c
#define DW_TAG_subprogram         0x2e

#define DW_AT_name              0x03
#define DW_AT_stmt_list         0x10
#define DW_AT_low_pc            0x11
#define DW_AT_high_pc           0x12
#define DW_AT_comp_dir          0x1b
#define DW_AT_abstract_origin   0x31
#define DW_AT_decl_file         0x3a
#define DW_AT_decl_line         0x3b
#define DW_AT_declaration       0x3c
#define DW_AT_specification     0x47
#define DW_AT_ranges            0x55
#define DW_AT_call_column       0x57
#define DW_AT_call_file         0x58
#define DW_AT_call_line         0x59
#define DW_AT_linkage_name      0x6e
#define DW_AT_str_offsets_base  0x72
#define DW_AT_addr_base         0x73
#define DW_AT_rnglists_base     0x74
#define DW_AT_MIPS_linkage_name 0x2007

#define MAX_RANGES      (1u << 24)  /* range records over all functions */
#define MAX_RANGE_LIST  65536u      /* entries read from one list */
#define MAX_DEPTH       512         /* DIE nesting */
#define MAX_CHAIN       8           /* abstract_origin / specification hops */
#define MAX_ABBREV      (1u << 22)  /* abbreviation entries of one table */

#define F_DECLARATION   1u
#define F_HAS_DECL_FILE 2u
#define F_HAS_CALL_FILE 4u

#define KIND_SUBPROGRAM 0
#define KIND_INLINED    1

/* ------------------------------------------------------------ tables */

struct DsymNode {
    uint64_t    die_off;      /* offset in .debug_info; nodes are sorted by it */
    uint64_t    origin, spec; /* DIE offsets, 0 = none */
    const char *name;         /* own DW_AT_name */
    const char *rname;        /* the resolved name */
    const char *link;         /* own DW_AT_linkage_name */
    const char *decl_path, *call_path;
    uint32_t    cu;
    uint32_t    parent;       /* enclosing subprogram or inlined node, NONE for a subprogram */
    uint32_t    first_child, last_child, next_sib;
    uint32_t    range_first, range_count;
    uint32_t    decl_file, decl_line, call_file, call_line, call_col;
    uint8_t     kind, flags;
};

typedef struct { uint64_t low, high; } DsymRange;

struct DsymTop {
    uint64_t low, high, maxhigh; /* maxhigh: largest high over entries 0..this */
    uint32_t node;
};

struct DsymLines {
    DwarfLineTable t;
    const char   **rfiles; /* t.files joined with the compile directory */
};

/* The ranges live in Dsym._ranges; kept as one array through this pointer. */
static DsymRange *ranges_of(const Dsym *d) { return (DsymRange *)d->_r; }

/* ------------------------------------------------------------ cursor */

typedef struct { const uint8_t *p, *end; bool bad; } Cur;
typedef struct { const uint8_t *p; size_t n; } Sec;

static uint64_t cur_rd(Cur *c, unsigned n)
{
    if (c->bad || (size_t)(c->end - c->p) < n) { c->bad = true; return 0; }
    uint64_t v = 0;
    for (unsigned i = 0; i < n; i++) v |= (uint64_t)c->p[i] << (8 * i);
    c->p += n;
    return v;
}

static uint64_t cur_uleb(Cur *c)
{
    uint64_t r = 0;
    unsigned sh = 0;
    for (;;) {
        if (c->bad || c->p >= c->end) { c->bad = true; return 0; }
        uint8_t b = *c->p++;
        if (sh < 64) r |= (uint64_t)(b & 0x7f) << sh;
        if (!(b & 0x80)) break;
        sh += 7;
        if (sh > 70) { c->bad = true; return 0; }
    }
    return r;
}

static int64_t cur_sleb(Cur *c)
{
    uint64_t r = 0;
    unsigned sh = 0;
    uint8_t b;
    for (;;) {
        if (c->bad || c->p >= c->end) { c->bad = true; return 0; }
        b = *c->p++;
        if (sh < 64) r |= (uint64_t)(b & 0x7f) << sh;
        sh += 7;
        if (!(b & 0x80)) break;
        if (sh > 70) { c->bad = true; return 0; }
    }
    if (sh < 64 && (b & 0x40)) r |= ~(uint64_t)0 << sh;
    return (int64_t)r;
}

static void cur_skip(Cur *c, uint64_t n)
{
    if (c->bad || n > (uint64_t)(c->end - c->p)) { c->bad = true; return; }
    c->p += n;
}

/* NUL-terminated string at off of a section, or NULL. */
static const char *sec_str(Sec s, uint64_t off)
{
    if (off >= s.n) return NULL;
    if (!memchr(s.p + off, 0, s.n - (size_t)off)) return NULL;
    return (const char *)s.p + off;
}

/* ------------------------------------------------------------ abbreviations */

typedef struct { uint16_t name, form; int64_t ic; } AAttr;
typedef struct { uint32_t code; uint16_t tag; uint8_t children; uint32_t first, count; } AEntry;
typedef struct { AEntry *e; uint32_t n; AAttr *attrs; } Abbrevs;

/* Two passes: count, then fill. False when malformed. */
static bool abbrev_pass(Cur c, Abbrevs *ab, bool fill, uint32_t *n_out, uint32_t *na_out, const uint8_t **end_out)
{
    uint32_t n = 0, na = 0;
    uint32_t prev = 0;
    for (;;) {
        uint64_t code = cur_uleb(&c);
        if (c.bad) return false;
        if (code == 0) break;
        if (code > UINT32_MAX || code <= prev || n >= MAX_ABBREV) return false;
        prev = (uint32_t)code;
        uint64_t tag = cur_uleb(&c);
        uint8_t children = (uint8_t)cur_rd(&c, 1);
        if (c.bad || tag > 0xffff) return false;
        if (fill) { ab->e[n].code = (uint32_t)code; ab->e[n].tag = (uint16_t)tag; ab->e[n].children = children; ab->e[n].first = na; }
        uint32_t start = na;
        for (;;) {
            uint64_t an = cur_uleb(&c), af = cur_uleb(&c);
            int64_t ic = 0;
            if (c.bad) return false;
            if (af == 0x21) ic = cur_sleb(&c);
            if (an == 0 && af == 0) break;
            if (an > 0xffff || af > 0xffff || c.bad) return false;
            if (fill) { ab->attrs[na].name = (uint16_t)an; ab->attrs[na].form = (uint16_t)af; ab->attrs[na].ic = ic; }
            na++;
            if (na == UINT32_MAX) return false;
        }
        if (fill) ab->e[n].count = na - start;
        n++;
    }
    *n_out = n;
    *na_out = na;
    *end_out = c.p;
    return true;
}

static bool abbrev_load(Sec sec, uint64_t off, Arena *a, Abbrevs *ab, bool *oom, uint64_t *used)
{
    memset(ab, 0, sizeof *ab);
    *used = 0;
    if (off >= sec.n) return false;
    Cur c = { sec.p + off, sec.p + sec.n, false };
    uint32_t n, na;
    const uint8_t *end;
    if (!abbrev_pass(c, ab, false, &n, &na, &end)) return false;
    *used = 2 * (uint64_t)(end - c.p); /* both passes */
    if (n) {
        ab->e = arena_push(a, (size_t)n * sizeof *ab->e);
        ab->attrs = arena_push(a, ((size_t)na + 1) * sizeof *ab->attrs);
        if (!ab->e || !ab->attrs) { *oom = true; return false; }
        if (!abbrev_pass(c, ab, true, &n, &na, &end)) return false;
    }
    ab->n = n;
    return true;
}

static const AEntry *abbrev_find(const Abbrevs *ab, uint64_t code)
{
    uint32_t lo = 0, hi = ab->n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (ab->e[mid].code < code) lo = mid + 1; else hi = mid;
    }
    return lo < ab->n && ab->e[lo].code == code ? &ab->e[lo] : NULL;
}

/* ------------------------------------------------------------ builder */

typedef struct {
    uint32_t version, osz, asz;
    uint64_t off;              /* unit start in .debug_info */
    uint64_t str_base, addr_base, rnglists_base;
    uint64_t base_pc;
    uint32_t index;            /* compile unit number */
} Cu;

typedef struct {
    Dsym *d;
    Sec info, abbrev, line, str, line_str, str_offs, addr, rnglists, ranges;
    Arena abbr;       /* abbreviations of the unit being read; also line scratch */
    Arena *tmp;       /* the MachO tables; scratch for the unit tables */
    uint32_t nranges;
    bool oom;
} B;

enum { FV_NONE, FV_UINT, FV_ADDR, FV_STR, FV_REF, FV_BLOCK, FV_RNGX, FV_SECOFF };
typedef struct { uint64_t u; const char *s; int cls; } FV;

static bool strx_resolve(const B *b, const Cu *c, uint64_t idx, const char **out)
{
    *out = NULL;
    if (c->osz == 0 || idx > b->str_offs.n / c->osz || c->str_base > b->str_offs.n) return true;
    uint64_t pos = c->str_base + idx * c->osz;
    if (pos > b->str_offs.n || b->str_offs.n - pos < c->osz) return true;
    Cur r = { b->str_offs.p + pos, b->str_offs.p + b->str_offs.n, false };
    *out = sec_str(b->str, cur_rd(&r, c->osz));
    return true;
}

static uint64_t addrx_resolve(const B *b, const Cu *c, uint64_t idx)
{
    if (c->asz == 0 || idx > b->addr.n / c->asz || c->addr_base > b->addr.n) return 0;
    uint64_t pos = c->addr_base + idx * c->asz;
    if (pos > b->addr.n || b->addr.n - pos < c->asz) return 0;
    Cur r = { b->addr.p + pos, b->addr.p + b->addr.n, false };
    return cur_rd(&r, c->asz);
}

/* Read one attribute value. False when the form is unknown or the unit ends. */
static bool read_form(const B *b, const Cu *c, Cur *cur, uint64_t form, FV *v)
{
    v->u = 0; v->s = NULL; v->cls = FV_UINT;
    for (int hop = 0; form == 0x16 && hop < 4; hop++) form = cur_uleb(cur); /* indirect */
    switch (form) {
    case 0x01: v->u = cur_rd(cur, c->asz); v->cls = FV_ADDR; break;
    case 0x03: cur_skip(cur, cur_rd(cur, 2)); v->cls = FV_BLOCK; break;
    case 0x04: cur_skip(cur, cur_rd(cur, 4)); v->cls = FV_BLOCK; break;
    case 0x09: case 0x18: cur_skip(cur, cur_uleb(cur)); v->cls = FV_BLOCK; break;
    case 0x0a: cur_skip(cur, cur_rd(cur, 1)); v->cls = FV_BLOCK; break;
    case 0x05: v->u = cur_rd(cur, 2); break;
    case 0x06: v->u = cur_rd(cur, 4); break;
    case 0x07: v->u = cur_rd(cur, 8); break;
    case 0x0b: case 0x0c: v->u = cur_rd(cur, 1); break;
    case 0x0d: v->u = (uint64_t)cur_sleb(cur); break;
    case 0x0f: v->u = cur_uleb(cur); break;
    case 0x19: v->u = 1; break;
    case 0x08: {
        size_t left = (size_t)(cur->end - cur->p);
        const uint8_t *z = cur->bad ? NULL : memchr(cur->p, 0, left);
        if (!z) { cur->bad = true; break; }
        v->s = (const char *)cur->p; v->cls = FV_STR;
        cur->p = z + 1;
        break;
    }
    case 0x0e: v->s = sec_str(b->str, cur_rd(cur, c->osz)); v->cls = FV_STR; break;
    case 0x1f: v->s = sec_str(b->line_str, cur_rd(cur, c->osz)); v->cls = FV_STR; break;
    case 0x1d: case 0x1f02: cur_rd(cur, c->osz); v->cls = FV_STR; break;
    case 0x10: v->u = cur_rd(cur, c->version == 2 ? c->asz : c->osz); v->cls = FV_REF; break;
    case 0x11: v->u = c->off + cur_rd(cur, 1); v->cls = FV_REF; break;
    case 0x12: v->u = c->off + cur_rd(cur, 2); v->cls = FV_REF; break;
    case 0x13: v->u = c->off + cur_rd(cur, 4); v->cls = FV_REF; break;
    case 0x14: v->u = c->off + cur_rd(cur, 8); v->cls = FV_REF; break;
    case 0x15: v->u = c->off + cur_uleb(cur); v->cls = FV_REF; break;
    case 0x1c: cur_rd(cur, 4); v->cls = FV_NONE; break;
    case 0x24: case 0x20: cur_rd(cur, 8); v->cls = FV_NONE; break;
    case 0x1f01: cur_rd(cur, c->osz); v->cls = FV_NONE; break;
    case 0x1e: cur_skip(cur, 16); v->cls = FV_BLOCK; break;
    case 0x17: v->u = cur_rd(cur, c->osz); v->cls = FV_SECOFF; break;
    case 0x1a: case 0x25: case 0x26: case 0x27: case 0x28: {
        uint64_t idx = form == 0x1a ? cur_uleb(cur) : cur_rd(cur, (unsigned)(form - 0x24));
        strx_resolve(b, c, idx, &v->s);
        v->cls = FV_STR;
        break;
    }
    case 0x1b: case 0x29: case 0x2a: case 0x2b: case 0x2c: {
        uint64_t idx = form == 0x1b ? cur_uleb(cur) : cur_rd(cur, (unsigned)(form - 0x28));
        v->u = addrx_resolve(b, c, idx);
        v->cls = FV_ADDR;
        break;
    }
    case 0x22: cur_uleb(cur); v->cls = FV_NONE; break;
    case 0x23: v->u = cur_uleb(cur); v->cls = FV_RNGX; break;
    default: return false;
    }
    return !cur->bad;
}

/* Attributes of one DIE, the ones we use. */
typedef struct {
    const char *name, *link, *comp_dir;
    uint64_t stmt_list, low, high, origin, spec;
    int high_cls;
    FV ranges;
    uint64_t decl_file, decl_line, call_file, call_line, call_col;
    uint64_t str_base, addr_base, rnglists_base;
    bool has_stmt, has_low, has_high, has_ranges, declaration;
    bool has_decl_file, has_call_file, has_str_base, has_addr_base, has_rng_base;
} DieAttrs;

static bool read_attrs(const B *b, const Cu *c, Cur *cur, const Abbrevs *ab, const AEntry *e,
                       bool interesting, DieAttrs *a)
{
    for (uint32_t i = 0; i < e->count; i++) {
        const AAttr *at = &ab->attrs[e->first + i];
        FV v;
        if (at->form == 0x21) { v.u = (uint64_t)at->ic; v.s = NULL; v.cls = FV_UINT; }
        else if (!read_form(b, c, cur, at->form, &v)) return false;
        if (!interesting) continue;
        switch (at->name) {
        case DW_AT_name: if (v.cls == FV_STR && v.s) a->name = v.s; break;
        case DW_AT_linkage_name: case DW_AT_MIPS_linkage_name:
            if (v.cls == FV_STR && v.s && !(a->link && at->name == DW_AT_MIPS_linkage_name)) a->link = v.s;
            break;
        case DW_AT_comp_dir: if (v.cls == FV_STR && v.s) a->comp_dir = v.s; break;
        case DW_AT_stmt_list: if (v.cls == FV_UINT || v.cls == FV_SECOFF) { a->stmt_list = v.u; a->has_stmt = true; } break;
        case DW_AT_low_pc: if (v.cls == FV_ADDR) { a->low = v.u; a->has_low = true; } break;
        case DW_AT_high_pc: a->high = v.u; a->high_cls = v.cls; a->has_high = true; break;
        case DW_AT_ranges: a->ranges = v; a->has_ranges = true; break;
        case DW_AT_abstract_origin: if (v.cls == FV_REF) a->origin = v.u; break;
        case DW_AT_specification: if (v.cls == FV_REF) a->spec = v.u; break;
        case DW_AT_decl_file: a->decl_file = v.u; a->has_decl_file = true; break;
        case DW_AT_decl_line: a->decl_line = v.u; break;
        case DW_AT_call_file: a->call_file = v.u; a->has_call_file = true; break;
        case DW_AT_call_line: a->call_line = v.u; break;
        case DW_AT_call_column: a->call_col = v.u; break;
        case DW_AT_declaration: a->declaration = v.u != 0; break;
        case DW_AT_str_offsets_base: a->str_base = v.u; a->has_str_base = true; break;
        case DW_AT_addr_base: a->addr_base = v.u; a->has_addr_base = true; break;
        case DW_AT_rnglists_base: a->rnglists_base = v.u; a->has_rng_base = true; break;
        default: break;
        }
    }
    return !cur->bad;
}

/* ------------------------------------------------------------ ranges */

static bool push_range(B *b, uint64_t lo, uint64_t hi, uint32_t *count)
{
    Dsym *d = b->d;
    if (hi <= lo) return true;
    if (b->nranges >= MAX_RANGES) { d->truncated = true; return true; }
    DsymRange *r = arena_push(&d->_ranges, sizeof *r);
    if (!r || d->_ranges.blocks != 1) { b->oom = true; return false; }
    if (!d->_r) d->_r = r;
    if (r != ranges_of(d) + b->nranges) { b->oom = true; return false; }
    r->low = lo; r->high = hi;
    b->nranges++;
    (*count)++;
    return true;
}

/* The ranges of a DW_AT_ranges attribute. False only on out-of-memory;
 * malformed lists just end early (the unit is not counted bad for it). */
static bool read_range_list(B *b, const Cu *c, const FV *f, uint32_t *count)
{
    if (c->version >= 5) {
        uint64_t off = f->u;
        if (f->cls == FV_RNGX) {
            if (c->rnglists_base > b->rnglists.n || c->osz > b->rnglists.n - c->rnglists_base) return true;
            if (f->u > (b->rnglists.n - c->rnglists_base) / c->osz) return true;
            uint64_t pos = c->rnglists_base + f->u * c->osz;
            if (pos > b->rnglists.n || b->rnglists.n - pos < c->osz) return true;
            Cur t = { b->rnglists.p + pos, b->rnglists.p + b->rnglists.n, false };
            uint64_t rel = cur_rd(&t, c->osz);
            if (t.bad || rel > b->rnglists.n - c->rnglists_base) return true;
            off = c->rnglists_base + rel;
        } else if (f->cls != FV_SECOFF && f->cls != FV_UINT) {
            return true;
        }
        if (off >= b->rnglists.n) return true;
        Cur r = { b->rnglists.p + off, b->rnglists.p + b->rnglists.n, false };
        uint64_t base = c->base_pc;
        for (uint32_t n = 0; n < MAX_RANGE_LIST; n++) {
            unsigned kind = (unsigned)cur_rd(&r, 1);
            if (r.bad || kind == 0) break;
            uint64_t lo, hi;
            switch (kind) {
            case 1: base = addrx_resolve(b, c, cur_uleb(&r)); continue;
            case 2: lo = addrx_resolve(b, c, cur_uleb(&r)); hi = addrx_resolve(b, c, cur_uleb(&r)); break;
            case 3: lo = addrx_resolve(b, c, cur_uleb(&r)); hi = lo + cur_uleb(&r); break;
            case 4: lo = base + cur_uleb(&r); hi = base + cur_uleb(&r); break;
            case 5: base = cur_rd(&r, c->asz); continue;
            case 6: lo = cur_rd(&r, c->asz); hi = cur_rd(&r, c->asz); break;
            case 7: lo = cur_rd(&r, c->asz); hi = lo + cur_uleb(&r); break;
            default: return true;
            }
            if (r.bad) break;
            if (!push_range(b, lo, hi, count)) return false;
        }
        return true;
    }
    if (f->cls != FV_SECOFF && f->cls != FV_UINT) return true;
    if (f->u >= b->ranges.n) return true;
    Cur r = { b->ranges.p + f->u, b->ranges.p + b->ranges.n, false };
    uint64_t base = c->base_pc;
    uint64_t allones = c->asz >= 8 ? ~(uint64_t)0 : (((uint64_t)1 << (8 * c->asz)) - 1);
    for (uint32_t n = 0; n < MAX_RANGE_LIST; n++) {
        uint64_t lo = cur_rd(&r, c->asz), hi = cur_rd(&r, c->asz);
        if (r.bad || (lo == 0 && hi == 0)) break;
        if (lo == allones) { base = hi; continue; }
        if (!push_range(b, base + lo, base + hi, count)) return false;
    }
    return true;
}

/* ------------------------------------------------------------ one unit */

typedef struct {
    const char *comp_dir;
    uint64_t    stmt_list;
    bool        has_stmt;
} CuInfo;

static DsymNode *node_new(B *b)
{
    Dsym *d = b->d;
    DsymNode *n = arena_push(&d->_nodes, sizeof *n);
    if (!n || d->_nodes.blocks != 1) { b->oom = true; return NULL; }
    if (!d->_n) d->_n = n;
    if (n != d->_n + d->_nn) { b->oom = true; return NULL; }
    memset(n, 0, sizeof *n);
    n->parent = n->first_child = n->last_child = n->next_sib = NONE;
    d->_nn++;
    return n;
}

/* Walk the DIEs of one unit. cur spans the DIEs (after the unit header). */
static bool walk_unit(B *b, Cu *c, Cur cur, const Abbrevs *ab, CuInfo *info)
{
    Dsym *d = b->d;
    uint32_t stack[MAX_DEPTH];
    int depth = 0;
    stack[0] = NONE;
    bool first = true;

    while (!cur.bad && cur.p < cur.end) {
        uint64_t die_off = (uint64_t)(cur.p - b->info.p);
        uint64_t code = cur_uleb(&cur);
        if (cur.bad) return false;
        if (code == 0) {
            if (depth == 0) return true;
            if (--depth == 0 && !first) return true;
            continue;
        }
        const AEntry *e = abbrev_find(ab, code);
        if (!e) return false;
        uint32_t anc = stack[depth];
        uint32_t newanc = anc;
        DieAttrs a;
        memset(&a, 0, sizeof a);

        if (first) {
            /* The unit DIE. Its bases are needed to read its own forms (strx,
             * addrx), so read it once to find them and once for real. */
            if (e->tag != DW_TAG_compile_unit && e->tag != DW_TAG_partial_unit) return false;
            Cur probe = cur;
            if (!read_attrs(b, c, &probe, ab, e, true, &a)) return false;
            if (a.has_str_base) c->str_base = a.str_base; else if (c->version >= 5) c->str_base = 8;
            if (a.has_addr_base) c->addr_base = a.addr_base; else if (c->version >= 5) c->addr_base = 8;
            if (a.has_rng_base) c->rnglists_base = a.rnglists_base; else c->rnglists_base = 12;
            memset(&a, 0, sizeof a);
            if (!read_attrs(b, c, &cur, ab, e, true, &a)) return false;
            c->base_pc = a.has_low ? a.low : 0;
            info->comp_dir = a.comp_dir;
            info->stmt_list = a.stmt_list;
            info->has_stmt = a.has_stmt;
            first = false;
            if (e->children) { depth = 1; stack[1] = NONE; } else return true;
            continue;
        }

        bool is_node = e->tag == DW_TAG_subprogram || e->tag == DW_TAG_inlined_subroutine;
        if (!read_attrs(b, c, &cur, ab, e, is_node, &a)) return false;
        if (is_node) {
            DsymNode *n = node_new(b);
            if (!n) return false;
            uint32_t idx = d->_nn - 1;
            n->die_off = die_off;
            n->cu = c->index;
            n->kind = e->tag == DW_TAG_subprogram ? KIND_SUBPROGRAM : KIND_INLINED;
            n->origin = a.origin; n->spec = a.spec;
            n->name = a.name; n->link = a.link;
            n->decl_file = (uint32_t)a.decl_file; n->decl_line = (uint32_t)a.decl_line;
            n->call_file = (uint32_t)a.call_file; n->call_line = (uint32_t)a.call_line;
            n->call_col = (uint32_t)a.call_col;
            if (a.declaration) n->flags |= F_DECLARATION;
            if (a.has_decl_file) n->flags |= F_HAS_DECL_FILE;
            if (a.has_call_file) n->flags |= F_HAS_CALL_FILE;
            n->range_first = b->nranges;
            uint32_t count = 0;
            if (a.has_ranges) {
                if (!read_range_list(b, c, &a.ranges, &count)) return false;
            } else if (a.has_low && a.has_high) {
                uint64_t hi = a.high_cls == FV_ADDR ? a.high : a.low + a.high;
                if (!push_range(b, a.low, hi, &count)) return false;
            }
            n->range_count = count;
            if (n->kind == KIND_INLINED) {
                n->parent = anc;
                if (anc != NONE) {
                    DsymNode *p = &d->_n[anc];
                    if (p->last_child == NONE) p->first_child = idx; else d->_n[p->last_child].next_sib = idx;
                    p->last_child = idx;
                }
                d->inlined++;
            } else if (count && !(n->flags & F_DECLARATION)) {
                d->functions++;
            }
            newanc = idx;
        }
        if (e->children) {
            if (depth + 1 >= MAX_DEPTH) { d->truncated = true; return false; }
            stack[++depth] = newanc;
        }
    }
    return false;
}

/* ------------------------------------------------------------ line tables */

typedef struct { uint64_t key; uint32_t val; } HashEnt; /* key is stmt_list + 1; 0 = empty */

static bool build_lines(B *b, const Sec *sec, const CuInfo *cus, uint32_t ncu)
{
    Dsym *d = b->d;
    if (ncu == 0 || sec->n == 0) return true;
    uint32_t hsize = 16;
    while (hsize < ncu * 2) hsize <<= 1;
    HashEnt *h = arena_push(b->tmp, (size_t)hsize * sizeof *h);
    d->_lines = arena_push(&d->_misc, (size_t)ncu * sizeof *d->_lines);
    if (!h || !d->_lines) return false;
    memset(h, 0, (size_t)hsize * sizeof *h);

    for (uint32_t i = 0; i < ncu; i++) {
        d->_cu_lines[i] = NONE;
        if (!cus[i].has_stmt || cus[i].stmt_list >= sec->n) continue;
        uint64_t key = cus[i].stmt_list + 1;
        uint32_t slot = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 40) & (hsize - 1);
        bool found = false;
        while (h[slot].key) {
            if (h[slot].key == key) { d->_cu_lines[i] = h[slot].val; found = true; break; }
            slot = (slot + 1) & (hsize - 1);
        }
        if (found) continue;

        /* the unit's bytes: its length field says where it ends */
        const uint8_t *p = sec->p + cus[i].stmt_list;
        size_t left = sec->n - (size_t)cus[i].stmt_list;
        size_t total = 0;
        if (left >= 4) {
            uint32_t len = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
            if (len == 0xffffffffu && left >= 12) {
                uint64_t l64 = 0;
                for (int k = 0; k < 8; k++) l64 |= (uint64_t)p[4 + k] << (8 * k);
                if (l64 <= left - 12) total = 12 + (size_t)l64;
            } else if (len < 0xfffffff0u && len <= left - 4) {
                total = 4 + (size_t)len;
            }
        }
        if (total == 0) { d->bad_lines++; continue; }

        DsymLines *L = &d->_lines[d->_nlines];
        arena_reset(&b->abbr);
        if (!dwarf_line_parse(&L->t, &d->_misc, &b->abbr, p, total, b->line_str.p, b->line_str.n,
                              b->str.p, b->str.n))
            return false;
        L->rfiles = arena_push(&d->_misc, (L->t.file_count + 1) * sizeof *L->rfiles);
        if (!L->rfiles) return false;
        const char *cd = cus[i].comp_dir;
        size_t cdl = cd ? strlen(cd) : 0;
        for (size_t f = 0; f < L->t.file_count; f++) {
            const char *s = L->t.files[f];
            if (s && s[0] != '/' && cdl) {
                size_t sl = strlen(s);
                char *j = arena_push(&d->_misc, cdl + sl + 2);
                if (!j) return false;
                memcpy(j, cd, cdl);
                j[cdl] = '/';
                memcpy(j + cdl + 1, s, sl + 1);
                s = j;
            }
            L->rfiles[f] = s;
        }
        d->line_rows += L->t.row_count;
        if (L->t.bad_units || L->t.dropped_seqs || L->t.paths_dropped) d->bad_lines++;
        d->_cu_lines[i] = d->_nlines;
        h[slot].key = key;
        h[slot].val = d->_nlines;
        d->_nlines++;
        d->line_tables = d->_nlines;
    }
    return true;
}

/* ------------------------------------------------------------ finishing */

static const DsymNode *node_at(const Dsym *d, uint64_t die_off)
{
    uint32_t lo = 0, hi = d->_nn;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (d->_n[mid].die_off < die_off) lo = mid + 1; else hi = mid;
    }
    return lo < d->_nn && d->_n[lo].die_off == die_off ? &d->_n[lo] : NULL;
}

/* Walk abstract_origin / specification from n, up to MAX_CHAIN nodes, to the
 * first one with the wanted thing: 0 linkage name, 1 name, 2 decl file. */
static const DsymNode *chain_find(const Dsym *d, const DsymNode *n, int what)
{
    for (int hop = 0; n && hop < MAX_CHAIN; hop++) {
        if (what == 0 && n->link) return n;
        if (what == 1 && n->name) return n;
        if (what == 2 && (n->flags & F_HAS_DECL_FILE)) return n;
        uint64_t next = n->origin ? n->origin : n->spec;
        n = next ? node_at(d, next) : NULL;
    }
    return NULL;
}

static const char *copy_str(Dsym *d, const char *s)
{
    size_t n = strlen(s);
    char *p = arena_push(&d->_misc, n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static const char *line_path(const Dsym *d, uint32_t cu, uint32_t file)
{
    if (cu >= d->_ncu || d->_cu_lines[cu] == NONE) return NULL;
    const DsymLines *L = &d->_lines[d->_cu_lines[cu]];
    return file < L->t.file_count ? L->rfiles[file] : NULL;
}

static int top_cmp(const void *x, const void *y)
{
    const DsymTop *a = x, *b = y;
    if (a->low != b->low) return a->low < b->low ? -1 : 1;
    if (a->high != b->high) return a->high < b->high ? -1 : 1;
    return a->node < b->node ? -1 : a->node > b->node;
}

static bool finish(B *b)
{
    Dsym *d = b->d;
    /* copy the strings that outlive the file: own names only */
    for (uint32_t i = 0; i < d->_nn; i++) {
        DsymNode *n = &d->_n[i];
        if (n->name && !(n->name = copy_str(d, n->name))) return false;
        if (n->link && !(n->link = copy_str(d, n->link))) return false;
    }
    /* resolved name, declaration and call paths */
    for (uint32_t i = 0; i < d->_nn; i++) {
        DsymNode *n = &d->_n[i];
        const DsymNode *h = chain_find(d, n, 0);
        if (h) n->rname = h->link;
        else if ((h = chain_find(d, n, 1)) != NULL) n->rname = h->name;
        else n->rname = NULL;
        if ((h = chain_find(d, n, 2)) != NULL) {
            n->decl_path = line_path(d, h->cu, h->decl_file);
            n->decl_line = h->decl_line;
        } else {
            n->decl_line = 0;
        }
        if (n->flags & F_HAS_CALL_FILE) n->call_path = line_path(d, n->cu, n->call_file);
    }
    /* functions by address */
    uint32_t ntop = 0;
    for (uint32_t i = 0; i < d->_nn; i++)
        if (d->_n[i].kind == KIND_SUBPROGRAM && !(d->_n[i].flags & F_DECLARATION)) ntop += d->_n[i].range_count;
    if (ntop) {
        d->_top = arena_push(&d->_misc, (size_t)ntop * sizeof *d->_top);
        if (!d->_top) return false;
        uint32_t k = 0;
        for (uint32_t i = 0; i < d->_nn; i++) {
            const DsymNode *n = &d->_n[i];
            if (n->kind != KIND_SUBPROGRAM || (n->flags & F_DECLARATION)) continue;
            for (uint32_t r = 0; r < n->range_count; r++) {
                const DsymRange *rg = &ranges_of(d)[n->range_first + r];
                d->_top[k].low = rg->low; d->_top[k].high = rg->high; d->_top[k].node = i;
                k++;
            }
        }
        qsort(d->_top, ntop, sizeof *d->_top, top_cmp);
        uint64_t mx = 0;
        for (uint32_t i = 0; i < ntop; i++) {
            if (d->_top[i].high > mx) mx = d->_top[i].high;
            d->_top[i].maxhigh = mx;
        }
    }
    d->_ntop = ntop;
    return true;
}

/* ------------------------------------------------------------ open */

static bool sect_get(const MachO *m, const char *name, Sec *out)
{
    out->p = NULL; out->n = 0;
    for (uint32_t i = 0; i < m->nsects; i++) {
        const MachOSection *s = &m->sects[i];
        if (strcmp(s->segment, "__DWARF") != 0 || strcmp(s->name, name) != 0) continue;
        if ((s->flags & 0xff) == 1) return true; /* zero fill: empty */
        if (s->offset > m->size || s->size > m->size - s->offset) return false;
        out->p = m->data + s->offset;
        out->n = (size_t)s->size;
        return true;
    }
    return true;
}

static void d_release(Dsym *d)
{
    if (d->_nodes.first) arena_release(&d->_nodes);
    if (d->_ranges.first) arena_release(&d->_ranges);
    if (d->_misc.first) arena_release(&d->_misc);
    memset(d, 0, sizeof *d);
}

/* The dSYM's code symbols. MachOSymbol.offset is from MachO.image_base, which
 * is wrong for a dSYM (see dsym.h), so go back to the raw value first. */
static bool copy_syms(Dsym *d, const MachO *m)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < m->nsyms; i++) n += m->syms[i].is_code != 0;
    if (!n) return true;
    DsymSymbol *s = arena_push(&d->_misc, (size_t)n * sizeof *s);
    if (!s) return false;
    uint32_t w = 0;
    for (uint32_t i = 0; i < m->nsyms; i++) {
        const MachOSymbol *ms = &m->syms[i];
        if (!ms->is_code) continue;
        uint64_t raw = ms->offset + m->image_base;
        if (raw < d->image_base) continue;
        if (!(s[w].name = copy_str(d, ms->name))) return false;
        s[w].name_len = ms->name_len;
        s[w].offset = raw - d->image_base;
        s[w].ext = (ms->type & 0x01u) != 0; /* N_EXT */
        w++;
    }
    d->syms = s;
    d->nsyms = w;
    return true;
}

bool dsym_map_strings(Dsym *d, DsymStringFn fn, void *user)
{
    if (!d->_open) return true;
#define MAP(p) do { if (p) { const char *q_ = fn(user, p); if (!q_) return false; (p) = q_; } } while (0)
    for (uint32_t i = 0; i < d->_nn; i++) {
        DsymNode *n = &d->_n[i];
        MAP(n->rname);
        MAP(n->decl_path);
        MAP(n->call_path);
    }
    for (uint32_t i = 0; i < d->_nlines; i++) {
        DsymLines *L = &d->_lines[i];
        for (size_t f = 0; f < L->t.file_count; f++) MAP(L->rfiles[f]);
    }
    DsymSymbol *s = (DsymSymbol *)d->syms;
    for (uint32_t i = 0; i < d->nsyms; i++) MAP(s[i].name);
#undef MAP
    return true;
}

static DsymError build(Dsym *d, MachO *m, const MachOWant *want, Arena *tmp)
{
    if (m->filetype != MACHO_FILE_DSYM) return DSYM_ERR_FORMAT;
    if (want && want->uuid && (!m->has_uuid || memcmp(m->uuid, want->uuid, 16) != 0))
        return DSYM_ERR_MISMATCH;
    if (m->has_uuid) memcpy(d->uuid, m->uuid, 16);
    bool has_text = false;
    for (uint32_t i = 0; i < m->nsegs; i++)
        if (strcmp(m->segs[i].name, "__TEXT") == 0) { d->image_base = m->segs[i].vmaddr; has_text = true; break; }
    if (!has_text) return DSYM_ERR_FORMAT;

    B b;
    memset(&b, 0, sizeof b);
    b.d = d;
    b.tmp = tmp;
    if (!sect_get(m, "__debug_info", &b.info) || !sect_get(m, "__debug_abbrev", &b.abbrev) ||
        !sect_get(m, "__debug_line", &b.line) || !sect_get(m, "__debug_str", &b.str) ||
        !sect_get(m, "__debug_line_str", &b.line_str) || !sect_get(m, "__debug_str_offs", &b.str_offs) ||
        !sect_get(m, "__debug_addr", &b.addr) || !sect_get(m, "__debug_rnglists", &b.rnglists) ||
        !sect_get(m, "__debug_ranges", &b.ranges))
        return DSYM_ERR_FORMAT;
    if (b.info.n == 0) return DSYM_ERR_NO_DEBUG;

    /* nodes: at most one per byte of .debug_info; ranges: capped */
    size_t nodes_res = ((size_t)b.info.n + 16) * sizeof(DsymNode);
    if (nodes_res / sizeof(DsymNode) < b.info.n) return DSYM_ERR_MEMORY;
    if (!arena_init(&d->_nodes, nodes_res) || !arena_init(&d->_ranges, (size_t)MAX_RANGES * sizeof(DsymRange) + 4096) ||
        !arena_init(&d->_misc, (size_t)1 << 34) || !arena_init(&b.abbr, (size_t)1 << 31))
        return DSYM_ERR_MEMORY;

    /* units: count them first, so the per-unit tables have their size */
    uint32_t ncu = 0;
    for (uint64_t off = 0; off + 4 <= b.info.n;) {
        uint64_t len = (uint64_t)b.info.p[off] | (uint64_t)b.info.p[off + 1] << 8 |
                       (uint64_t)b.info.p[off + 2] << 16 | (uint64_t)b.info.p[off + 3] << 24;
        uint64_t hdr = 4;
        if (len == 0xffffffffu) {
            if (off + 12 > b.info.n) break;
            len = 0;
            for (int k = 0; k < 8; k++) len |= (uint64_t)b.info.p[off + 4 + k] << (8 * k);
            hdr = 12;
        } else if (len >= 0xfffffff0u) {
            break;
        }
        if (len > b.info.n - off - hdr) break;
        ncu++;
        off += hdr + len;
        if (ncu == UINT32_MAX - 1) break;
    }
    CuInfo *cus = ncu ? arena_push(b.tmp, (size_t)ncu * sizeof *cus) : NULL;
    d->_cu_lines = ncu ? arena_push(&d->_misc, (size_t)ncu * sizeof *d->_cu_lines) : NULL;
    if (ncu && (!cus || !d->_cu_lines)) { arena_release(&b.abbr); return DSYM_ERR_MEMORY; }
    if (ncu) memset(cus, 0, (size_t)ncu * sizeof *cus);
    for (uint32_t i = 0; i < ncu; i++) d->_cu_lines[i] = NONE;
    d->_ncu = ncu;

    uint32_t cui = 0;
    Abbrevs ab;
    memset(&ab, 0, sizeof ab);
    uint64_t ab_off = 0, ab_budget = (uint64_t)b.abbrev.n * 16 + ((uint64_t)1 << 20);
    bool ab_valid = false, ab_ok = false;
    for (uint64_t off = 0; cui < ncu && off + 4 <= b.info.n; cui++) {
        Cur h = { b.info.p + off, b.info.p + b.info.n, false };
        Cu c;
        memset(&c, 0, sizeof c);
        c.off = off;
        c.index = cui;
        uint64_t len = cur_rd(&h, 4);
        c.osz = 4;
        if (len == 0xffffffffu) { len = cur_rd(&h, 8); c.osz = 8; }
        size_t hdr = (size_t)(h.p - (b.info.p + off));
        if (h.bad || len > b.info.n - off - hdr) break;
        Cur u = { h.p, h.p + len, false };
        off += hdr + len;
        d->units++;

        c.version = (uint32_t)cur_rd(&u, 2);
        uint64_t abbrev_off = 0, unit_type = 1;
        if (c.version >= 5) {
            unit_type = cur_rd(&u, 1);
            c.asz = (uint32_t)cur_rd(&u, 1);
            abbrev_off = cur_rd(&u, c.osz);
        } else {
            abbrev_off = cur_rd(&u, c.osz);
            c.asz = (uint32_t)cur_rd(&u, 1);
        }
        if (u.bad || c.version < 2 || c.version > 5 || (c.asz != 4 && c.asz != 8)) { d->bad_units++; continue; }
        if (unit_type != 1 && unit_type != 3) continue; /* type, skeleton, split: not ours */

        /* units usually share one table: keep the last one, and cap the work
         * a file can make by naming many different offsets */
        if (!ab_valid || ab_off != abbrev_off) {
            bool oom = false;
            arena_reset(&b.abbr);
            ab_off = abbrev_off;
            ab_valid = true;
            ab_ok = false;
            uint64_t used = 0;
            ab_ok = abbrev_load(b.abbrev, abbrev_off, &b.abbr, &ab, &oom, &used);
            if (!ab_ok && used == 0 && abbrev_off < b.abbrev.n) used = 2 * (b.abbrev.n - abbrev_off);
            /* charge the bytes actually read; a hostile file that names many
             * distinct offsets runs out of budget */
            if (used > ab_budget) { ab_budget = 0; ab_ok = false; } else ab_budget -= used;
            if (oom) { arena_release(&b.abbr); return DSYM_ERR_MEMORY; }
        }
        if (!ab_ok) { d->bad_units++; continue; }
        if (!walk_unit(&b, &c, u, &ab, &cus[cui])) {
            if (b.oom) { arena_release(&b.abbr); return DSYM_ERR_MEMORY; }
            d->bad_units++;
        }
    }
    DsymError err = DSYM_OK;
    if (!build_lines(&b, &b.line, cus, ncu) || !finish(&b) || !copy_syms(d, m)) err = DSYM_ERR_MEMORY;
    arena_release(&b.abbr);
    return err;
}

static DsymError open_macho(Dsym *d, MachO *m, MachOError me, const MachOWant *want, Arena *tmp)
{
    if (me != MACHO_OK) {
        arena_release(tmp);
        return me == MACHO_ERR_IO ? DSYM_ERR_IO : me == MACHO_ERR_MEMORY ? DSYM_ERR_MEMORY : DSYM_ERR_FORMAT;
    }
    DsymError e = build(d, m, want, tmp);
    macho_close(m);
    arena_release(tmp);
    if (e != DSYM_OK) { d_release(d); return e; }
    d->_open = true;
    return DSYM_OK;
}

DsymError dsym_open(Dsym *d, const char *dwarf_path, const MachOWant *want)
{
    memset(d, 0, sizeof *d);
    Arena tmp;
    if (!arena_init(&tmp, (size_t)1 << 32)) return DSYM_ERR_MEMORY;
    MachO m;
    MachOError me = macho_open(&m, dwarf_path, want, &tmp);
    return open_macho(d, &m, me, want, &tmp);
}

DsymError dsym_open_mem(Dsym *d, const void *data, size_t size, const MachOWant *want)
{
    memset(d, 0, sizeof *d);
    Arena tmp;
    if (!arena_init(&tmp, (size_t)1 << 32)) return DSYM_ERR_MEMORY;
    MachO m;
    MachOError me = macho_open_mem(&m, data, size, want, &tmp);
    return open_macho(d, &m, me, want, &tmp);
}

void dsym_close(Dsym *d)
{
    d_release(d);
}

const char *dsym_error_string(DsymError e)
{
    switch (e) {
    case DSYM_OK: return "ok";
    case DSYM_ERR_NOT_FOUND: return "no dSYM found";
    case DSYM_ERR_MISMATCH: return "dSYM is from a different build (UUID mismatch)";
    case DSYM_ERR_IO: return "cannot read the dSYM";
    case DSYM_ERR_FORMAT: return "not a dSYM file";
    case DSYM_ERR_NO_DEBUG: return "dSYM has no debug information";
    case DSYM_ERR_MEMORY: return "out of memory";
    }
    return "unknown error";
}

/* ------------------------------------------------------------ lookup */

static bool node_has(const Dsym *d, const DsymNode *n, uint64_t addr)
{
    const DsymRange *r = ranges_of(d) + n->range_first;
    for (uint32_t i = 0; i < n->range_count; i++)
        if (r[i].low <= addr && addr < r[i].high) return true;
    return false;
}

int dsym_lookup_ex(const Dsym *d, uint64_t offset, DsymFrame *out, int cap, bool *truncated)
{
    if (truncated) *truncated = false;
    if (!d->_open || cap <= 0 || !d->_ntop) return 0;
    uint64_t addr = offset + d->image_base;
    if (addr < offset) return 0;

    /* last entry with low <= addr, then back while something may still cover it */
    uint32_t lo = 0, hi = d->_ntop;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (d->_top[mid].low <= addr) lo = mid + 1; else hi = mid;
    }
    uint32_t top = NONE;
    for (uint32_t i = lo; i-- > 0;) {
        if (d->_top[i].maxhigh <= addr) break;
        if (addr < d->_top[i].high) { top = d->_top[i].node; break; }
    }
    if (top == NONE) return 0;

    /* the whole chain, outermost first: DIE nesting is capped at MAX_DEPTH */
    uint32_t chain[MAX_DEPTH + 1];
    int n = 0;
    chain[n++] = top;
    for (;;) {
        const DsymNode *cur = &d->_n[chain[n - 1]];
        uint32_t next = NONE;
        for (uint32_t ch = cur->first_child; ch != NONE; ch = d->_n[ch].next_sib)
            if (node_has(d, &d->_n[ch], addr)) { next = ch; break; }
        if (next == NONE || n == MAX_DEPTH + 1) break;
        chain[n++] = next;
    }

    const DsymNode *tn = &d->_n[top];
    const char *file = NULL;
    uint32_t line = 0, col = 0;
    if (tn->cu < d->_ncu && d->_cu_lines[tn->cu] != NONE) {
        const DsymLines *L = &d->_lines[d->_cu_lines[tn->cu]];
        const DwarfLineRow *row = dwarf_line_lookup(&L->t, addr);
        if (row && row->file < L->t.file_count) {
            file = L->rfiles[row->file];
            line = row->line;
            col = row->column;
        }
    }
    /* deeper than cap: the innermost cap - 1 frames and the real function */
    int keep_from = n > cap ? n - (cap - 1) : 0;
    if (n > cap && truncated) *truncated = true;
    int w = 0;
    for (int i = n - 1; i >= 0; i--) {
        const DsymNode *nd = &d->_n[chain[i]];
        if (i >= keep_from || i == 0) {
            DsymFrame *f = &out[w++];
            memset(f, 0, sizeof *f);
            f->name = nd->rname;
            f->file = file; f->line = line; f->column = col;
            f->decl_file = nd->decl_path; f->decl_line = nd->decl_line;
            f->inlined = nd->kind == KIND_INLINED;
            if (!f->inlined && nd->range_count) f->func_start = ranges_of(d)[nd->range_first].low - d->image_base;
        }
        /* the next frame out is called from here (even when this one was dropped) */
        file = nd->call_path; line = nd->call_line; col = nd->call_col;
    }
    return w;
}

int dsym_lookup(const Dsym *d, uint64_t offset, DsymFrame *out, int cap)
{
    return dsym_lookup_ex(d, offset, out, cap, NULL);
}

/* ------------------------------------------------------------ finding */

#define MH_MAGIC64   0xFEEDFACFu
#define LCMD_UUID    0x1Bu
#define MAX_CMDS     (1u << 20)

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static bool pread_all(int fd, void *buf, size_t n, uint64_t off)
{
    uint8_t *p = buf;
    while (n) {
        ssize_t r = pread(fd, p, n, (off_t)off);
        if (r <= 0) return false;
        p += r; n -= (size_t)r; off += (uint64_t)r;
    }
    return true;
}

/* UUID of the 64-bit Mach-O at off. 1 found, 0 none, -1 not Mach-O or damaged. */
static int slice_uuid(int fd, uint64_t off, uint8_t out[16])
{
    uint8_t h[32];
    if (!pread_all(fd, h, sizeof h, off) || le32(h) != MH_MAGIC64) return -1;
    uint32_t ncmds = le32(h + 16), size = le32(h + 20);
    if (size > MAX_CMDS || ncmds > size / 8) return ncmds == 0 ? 0 : -1;
    uint8_t *cmds = malloc(size ? size : 1);
    if (!cmds) return -1;
    int rc = 0;
    if (!pread_all(fd, cmds, size, off + 32)) { free(cmds); return -1; }
    uint32_t pos = 0;
    for (uint32_t i = 0; i < ncmds; i++) {
        if (size - pos < 8) { rc = -1; break; }
        uint32_t cmd = le32(cmds + pos), sz = le32(cmds + pos + 4);
        if (sz < 8 || sz > size - pos) { rc = -1; break; }
        if (cmd == LCMD_UUID && sz >= 24) { memcpy(out, cmds + pos + 8, 16); rc = 1; break; }
        pos += sz;
    }
    free(cmds);
    return rc;
}

/* Every slice's UUID is offered: *match is set if one equals want (when
 * given); first receives the first UUID found. */
static DsymError file_uuids(const char *path, const uint8_t *want, uint8_t first[16], bool *match)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return DSYM_ERR_IO;
    DsymError err = DSYM_ERR_FORMAT;
    uint8_t hdr[8], u[16];
    bool got = false;
    *match = false;
    if (pread_all(fd, hdr, 8, 0)) {
        uint32_t magic = be32(hdr);
        if (magic == 0xCAFEBABEu || magic == 0xCAFEBABFu) {
            uint32_t nfat = be32(hdr + 4);
            size_t esz = magic == 0xCAFEBABEu ? 20 : 32;
            for (uint32_t i = 0; i < nfat && i < 32; i++) {
                uint8_t e[32];
                if (!pread_all(fd, e, esz, 8 + (uint64_t)i * esz)) break;
                uint64_t so = 0;
                if (magic == 0xCAFEBABEu) so = be32(e + 8);
                else so = (uint64_t)be32(e + 8) << 32 | be32(e + 12);
                if (slice_uuid(fd, so, u) == 1) {
                    if (!got) { memcpy(first, u, 16); got = true; }
                    if (want && memcmp(u, want, 16) == 0) *match = true;
                }
            }
        } else if (slice_uuid(fd, 0, u) == 1) {
            memcpy(first, u, 16);
            got = true;
            if (want && memcmp(u, want, 16) == 0) *match = true;
        }
    }
    close(fd);
    if (got) err = DSYM_OK;
    return err;
}

int dsym_file_uuids(const char *path, uint8_t (*out)[16], int cap)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    int n = 0;
    uint8_t hdr[8], u[16];
    if (pread_all(fd, hdr, 8, 0)) {
        uint32_t magic = be32(hdr);
        if (magic == 0xCAFEBABEu || magic == 0xCAFEBABFu) {
            uint32_t nfat = be32(hdr + 4);
            size_t esz = magic == 0xCAFEBABEu ? 20 : 32;
            for (uint32_t i = 0; i < nfat && i < 32 && n < cap; i++) {
                uint8_t e[32];
                if (!pread_all(fd, e, esz, 8 + (uint64_t)i * esz)) break;
                uint64_t so = magic == 0xCAFEBABEu ? be32(e + 8) : (uint64_t)be32(e + 8) << 32 | be32(e + 12);
                if (slice_uuid(fd, so, u) == 1) memcpy(out[n++], u, 16);
            }
        } else if (cap > 0 && slice_uuid(fd, 0, u) == 1) {
            memcpy(out[n++], u, 16);
        }
    }
    close(fd);
    return n;
}

DsymError dsym_file_uuid(const char *path, uint8_t uuid[16])
{
    bool match;
    return file_uuids(path, NULL, uuid, &match);
}

static bool is_regular(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

/* Look in <bundle>/Contents/Resources/DWARF. 1 found (out set). *other is set
 * when a Mach-O with another UUID was seen. */
static int check_bundle(const char *bundle, const char *base, const uint8_t uuid[16],
                        char *out, size_t cap, bool *other)
{
    char dir[2048], path[2304];
    if (snprintf(dir, sizeof dir, "%s/Contents/Resources/DWARF", bundle) >= (int)sizeof dir) return 0;
    uint8_t first[16];
    bool match;
    if (base && *base) {
        if (snprintf(path, sizeof path, "%s/%s", dir, base) < (int)sizeof path && is_regular(path) &&
            file_uuids(path, uuid, first, &match) == DSYM_OK) {
            if (match) {
                if (snprintf(out, cap, "%s", path) >= (int)cap) return 0;
                return 1;
            }
            *other = true;
        }
    }
    DIR *dp = opendir(dir);
    if (!dp) return 0;
    struct dirent *de;
    int seen = 0, found = 0;
    while (!found && seen < 64 && (de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.' || (base && strcmp(de->d_name, base) == 0)) continue;
        if (snprintf(path, sizeof path, "%s/%s", dir, de->d_name) >= (int)sizeof path || !is_regular(path)) continue;
        seen++;
        if (file_uuids(path, uuid, first, &match) != DSYM_OK) continue;
        if (match) {
            if (snprintf(out, cap, "%s", path) < (int)cap) found = 1;
        } else {
            *other = true;
        }
    }
    closedir(dp);
    return found;
}

static bool has_suffix(const char *s, const char *suf)
{
    size_t n = strlen(s), m = strlen(suf);
    return n >= m && strcmp(s + n - m, suf) == 0;
}

DsymError dsym_find(const char *binary_path, const uint8_t uuid[16],
                    const char *const *search_paths, size_t search_count,
                    char *out, size_t out_cap)
{
    bool other = false;
    char bundle[2048], base[512];
    base[0] = 0;
    if (!out || out_cap == 0) return DSYM_ERR_NOT_FOUND;
    out[0] = 0;

    if (binary_path && *binary_path) {
        const char *slash = strrchr(binary_path, '/');
        const char *bn = slash ? slash + 1 : binary_path;
        if (snprintf(base, sizeof base, "%s", bn) >= (int)sizeof base) base[0] = 0;
        /* "<binary>.dSYM" beside the binary, then beside each enclosing bundle */
        if (snprintf(bundle, sizeof bundle, "%s.dSYM", binary_path) < (int)sizeof bundle &&
            check_bundle(bundle, base, uuid, out, out_cap, &other))
            return DSYM_OK;
        char dir[2048];
        if (snprintf(dir, sizeof dir, "%s", binary_path) < (int)sizeof dir) {
            for (int level = 0; level < 4; level++) {
                char *s = strrchr(dir, '/');
                if (!s || s == dir) break;
                *s = 0;
                const char *comp = strrchr(dir, '/');
                comp = comp ? comp + 1 : dir;
                if (strchr(comp, '.') && comp[0] != '.' &&
                    snprintf(bundle, sizeof bundle, "%s.dSYM", dir) < (int)sizeof bundle &&
                    check_bundle(bundle, base, uuid, out, out_cap, &other))
                    return DSYM_OK;
            }
        }
    }
    for (size_t i = 0; i < search_count; i++) {
        const char *sp = search_paths[i];
        if (!sp || !*sp) continue;
        size_t spl = strlen(sp);
        while (spl > 1 && sp[spl - 1] == '/') spl--;
        char trimmed[2048];
        if (spl >= sizeof trimmed) continue;
        memcpy(trimmed, sp, spl);
        trimmed[spl] = 0;
        if (has_suffix(trimmed, ".dSYM")) {
            if (check_bundle(trimmed, base, uuid, out, out_cap, &other)) return DSYM_OK;
            continue;
        }
        if (*base && snprintf(bundle, sizeof bundle, "%s/%s.dSYM", trimmed, base) < (int)sizeof bundle &&
            check_bundle(bundle, base, uuid, out, out_cap, &other))
            return DSYM_OK;
        DIR *dp = opendir(trimmed);
        if (!dp) continue;
        struct dirent *de;
        int entries = 0;
        bool found = false;
        while (!found && entries < 65536 && (de = readdir(dp)) != NULL) {
            entries++;
            if (!has_suffix(de->d_name, ".dSYM")) continue;
            if (snprintf(bundle, sizeof bundle, "%s/%s", trimmed, de->d_name) >= (int)sizeof bundle) continue;
            /* inside a scanned bundle the DWARF file is named like the binary, whatever the bundle */
            if (check_bundle(bundle, base, uuid, out, out_cap, &other)) found = true;
        }
        closedir(dp);
        if (found) return DSYM_OK;
    }
    return other ? DSYM_ERR_MISMATCH : DSYM_ERR_NOT_FOUND;
}
