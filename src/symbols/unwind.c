/* Leaf unwind rule: see unwind.h and
 * docs/research/leaf-unwind.md.
 *
 * Layouts: compact unwind from mach-o/compact_unwind_encoding.h (Apple
 * libunwind / ld64); Mach-O headers from mach-o/loader.h; DWARF CFI (.eh_frame
 * CIE, FDE and CFA instructions) from the DWARF 4 standard section 6.4 and the
 * LSB "Exception Frames" chapter. Everything read is untrusted and
 * bounds-checked. */
#include "symbols/unwind.h"

#include <string.h>

#define MH_MAGIC_64        0xFEEDFACFu
#define LC_SEGMENT_64      0x19u
#define SECT_CODE_FLAGS    0x80000400u /* S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS */
#define S_SYMBOL_STUBS     0x08u
#define CPU_ARM64          0x0100000Cu
#define CPU_X86_64         0x01000007u

#define MODE_MASK          0x0F000000u
#define ARM64_FRAMELESS    0x02u
#define ARM64_DWARF        0x03u
#define ARM64_FRAME        0x04u
#define X86_STACK_IMMD     0x02u
#define X86_STACK_SIZE(e)  (((e) >> 16) & 0xFFu)
#define X86_REG_COUNT(e)   (((e) >> 10) & 0x7u)

#define PROLOGUE_INSNS     16u
#define EPILOGUE_WINDOW    8u
#define CFA_STACK          16u

static uint16_t uw_rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t uw_rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t uw_rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

/* ------------------------------------------------------- Mach-O header */

bool unwind_image_from_header(UnwindImage *img, const uint8_t *text, uint64_t text_size)
{
    memset(img, 0, sizeof *img);
    img->text = text;
    img->text_size = text_size;
    if (!text || text_size < 32 || uw_rd32(text) != MH_MAGIC_64) return false;
    img->cputype = uw_rd32(text + 4);
    uint32_t ncmds = uw_rd32(text + 16), szcmds = uw_rd32(text + 20);
    if (szcmds > text_size - 32) return false;
    const uint8_t *p = text + 32, *end = p + szcmds;
    for (uint32_t i = 0; i < ncmds; i++) {
        if ((size_t)(end - p) < 8) return false;
        uint32_t cmd = uw_rd32(p), sz = uw_rd32(p + 4);
        if (sz < 8 || sz > (size_t)(end - p)) return false;
        if (cmd == LC_SEGMENT_64 && sz >= 72 && memcmp(p + 8, "__TEXT\0", 7) == 0) {
            uint64_t vm = uw_rd64(p + 24);
            uint32_t ns = uw_rd32(p + 64);
            if (ns > (sz - 72) / 80) return false;
            img->vmaddr = vm;
            for (uint32_t s = 0; s < ns; s++) {
                const uint8_t *sp = p + 72 + (size_t)s * 80;
                uint64_t a = uw_rd64(sp + 32), size = uw_rd64(sp + 40);
                uint32_t flags = uw_rd32(sp + 64);
                if (a < vm || a - vm >= text_size) continue;
                uint64_t off = a - vm;
                if (size > text_size - off) size = text_size - off;
                if (memcmp(sp, "__unwind_info\0", 14) == 0) {
                    img->unwind_off = off;
                    img->unwind_size = size;
                } else if (memcmp(sp, "__eh_frame\0", 11) == 0) {
                    img->eh_off = off;
                    img->eh_size = size;
                } else if (((flags & 0xFFu) == S_SYMBOL_STUBS || (flags & SECT_CODE_FLAGS)) &&
                           img->ncode < UNWIND_CODE_MAX && size) {
                    UnwindCode *c = &img->code[img->ncode++];
                    c->offset = off;
                    c->size = size;
                    c->kind = (flags & 0xFFu) == S_SYMBOL_STUBS ? UNWIND_STUBS : UNWIND_CODE;
                    c->reserved = 0;
                }
            }
            return true;
        }
        p += sz;
    }
    return false;
}

/* ------------------------------------------------------- compact unwind */

bool unwind_compact_find(const uint8_t *ui, uint64_t size, uint64_t offset, uint32_t *func,
                         uint32_t *encoding)
{
    if (!ui || size < 28 || offset > UINT32_MAX || uw_rd32(ui) != 1) return false;
    uint64_t ceo = uw_rd32(ui + 4), cec = uw_rd32(ui + 8), ieo = uw_rd32(ui + 20), ic = uw_rd32(ui + 24);
    if (ic < 2 || ieo > size || ic > (size - ieo) / 12) return false;
    if (ceo > size || cec > (size - ceo) / 4) return false;
    const uint8_t *idx = ui + ieo;
    if (offset >= uw_rd32(idx + (ic - 1) * 12)) return false; /* the sentinel ends the range */
    uint64_t lo = 0, hi = ic - 1;
    while (lo < hi) {
        uint64_t mid = lo + (hi - lo) / 2;
        if (uw_rd32(idx + mid * 12) <= offset) lo = mid + 1; else hi = mid;
    }
    if (lo == 0) return false;
    const uint8_t *e = idx + (lo - 1) * 12;
    uint32_t base = uw_rd32(e);
    uint64_t slo = uw_rd32(e + 4);
    if (slo == 0 || slo > size || size - slo < 8) return false;
    const uint8_t *pg = ui + slo;
    uint32_t kind = uw_rd32(pg);
    if (kind == 2) { /* UNWIND_SECOND_LEVEL_REGULAR: {functionOffset, encoding} */
        uint64_t eo = uw_rd16(pg + 4), ec = uw_rd16(pg + 6);
        if (ec == 0 || eo > size - slo || ec > (size - slo - eo) / 8) return false;
        const uint8_t *en = pg + eo;
        uint64_t l = 0, h = ec;
        while (l < h) {
            uint64_t m = l + (h - l) / 2;
            if (uw_rd32(en + m * 8) <= offset) l = m + 1; else h = m;
        }
        if (l == 0) return false;
        *func = uw_rd32(en + (l - 1) * 8);
        *encoding = uw_rd32(en + (l - 1) * 8 + 4);
        return true;
    }
    if (kind == 3) { /* UNWIND_SECOND_LEVEL_COMPRESSED: offset 24 bits, encoding index 8 bits */
        if (size - slo < 12) return false;
        uint64_t eo = uw_rd16(pg + 4), ec = uw_rd16(pg + 6), leo = uw_rd16(pg + 8), lec = uw_rd16(pg + 10);
        if (ec == 0 || eo > size - slo || ec > (size - slo - eo) / 4) return false;
        if (leo > size - slo || lec > (size - slo - leo) / 4) return false;
        const uint8_t *en = pg + eo;
        uint64_t l = 0, h = ec;
        while (l < h) {
            uint64_t m = l + (h - l) / 2;
            if ((uint64_t)base + (uw_rd32(en + m * 4) & 0xFFFFFFu) <= offset) l = m + 1; else h = m;
        }
        if (l == 0) return false;
        uint32_t w = uw_rd32(en + (l - 1) * 4);
        uint32_t ei = w >> 24;
        if (ei < cec) *encoding = uw_rd32(ui + ceo + (uint64_t)ei * 4);
        else if (ei - cec < lec) *encoding = uw_rd32(pg + leo + (uint64_t)(ei - cec) * 4);
        else return false;
        *func = base + (w & 0xFFFFFFu);
        return true;
    }
    return false;
}

/* ------------------------------------------------------------- emitting */

/* Runs are emitted in increasing offset order. The count pass (out NULL) and
 * the fill pass make the same decisions, so the counts agree. */
typedef struct {
    UnwindRun *out;
    uint32_t   n;
    uint64_t   last_off;
    uint32_t   last_state;
} Em;

static void emit(Em *e, uint64_t off, uint32_t state)
{
    if (off > UINT32_MAX) return;
    if (e->n && off < e->last_off) return;
    if (e->n == 0 ? state == UNWIND_NONE : state == e->last_state) return;
    if (e->n && off == e->last_off) {
        if (e->out) e->out[e->n - 1].state = state;
    } else {
        if (e->out) {
            e->out[e->n].offset = (uint32_t)off;
            e->out[e->n].state = state;
        }
        e->n++;
    }
    e->last_off = off;
    e->last_state = state;
}

/* ---------------------------------------------------------------- arm64 */

static bool insn(const UnwindImage *im, uint64_t off, uint32_t *i)
{
    if (off > im->text_size || im->text_size - off < 4) return false;
    *i = uw_rd32(im->text + off);
    return true;
}

static bool is_setup(uint32_t i) { return (i & 0xFFC003FFu) == 0x910003FDu; }      /* add x29, sp, #imm */
static bool is_ldp_fplr(uint32_t i) { return (i & 0xFE407FFFu) == 0xA8407BFDu; }   /* ldp x29, x30, [sp...] */

static bool is_epilogue(uint32_t i)
{
    if ((i & 0xFF8003FFu) == 0x910003FFu) return true;                          /* add sp, sp, #imm */
    /* ldp/ldnp, any size, any addressing form (post-index, signed offset,
     * pre-index, no-allocate: bits 24:23 free), Rn = sp. Bit 25 stays 0:
     * with it set this is data processing (orr...), not a load. */
    if ((i & 0x3A400000u) == 0x28400000u && ((i >> 5) & 31u) == 31u) return true;
    if ((i & 0xFFC003E0u) == 0xF94003E0u) return true;                          /* ldr xN, [sp, #imm] */
    if ((i & 0xFFE00FE0u) == 0xF84007E0u) return true;                          /* ldr xN, [sp], #imm */
    return i == 0xD50323BFu || i == 0xD50323FFu;                               /* autiasp, autibsp */
}

/* From `from` to e the frame is set (FRAME) except right after an
 * `ldp x29, x30` and the epilogue code that follows it. */
static void arm64_epilogues(const UnwindImage *im, Em *em, uint64_t from, uint64_t e)
{
    uint32_t i, j;
    for (uint64_t x = from; x + 4 <= e && insn(im, x, &i); x += 4) {
        if (!is_ldp_fplr(i)) continue;
        uint32_t n = 0;
        while (n + 1 < EPILOGUE_WINDOW && x + 8 + 4u * n <= e && insn(im, x + 4 + 4u * n, &j) && is_epilogue(j)) n++;
        uint64_t end = x + 4 + 4u * (n + 1);
        if (end > e) end = e;
        emit(em, x + 4, UNWIND_LINK);
        emit(em, end, UNWIND_FRAME);
        x = end - 4;
    }
}

/* --------------------------------------------------------------- DWARF */

typedef struct {
    const uint8_t *b;
    uint64_t       pos, end;
    bool           bad;
} UwRd;

static uint8_t r8(UwRd *r)
{
    if (r->pos >= r->end) { r->bad = true; return 0; }
    return r->b[r->pos++];
}

static uint64_t rn(UwRd *r, unsigned n)
{
    if (r->pos > r->end || r->end - r->pos < n) { r->bad = true; r->pos = r->end; return 0; }
    uint64_t v = n == 2 ? uw_rd16(r->b + r->pos) : n == 4 ? uw_rd32(r->b + r->pos) : uw_rd64(r->b + r->pos);
    r->pos += n;
    return v;
}

static uint64_t uleb(UwRd *r)
{
    uint64_t v = 0;
    for (unsigned sh = 0; sh < 64; sh += 7) {
        uint8_t x = r8(r);
        if (r->bad) return 0;
        v |= (uint64_t)(x & 0x7F) << sh;
        if (!(x & 0x80)) return v;
    }
    r->bad = true;
    return 0;
}

static int64_t sleb(UwRd *r)
{
    uint64_t v = 0;
    unsigned sh = 0;
    uint8_t x;
    do {
        if (sh >= 64) { r->bad = true; return 0; }
        x = r8(r);
        if (r->bad) return 0;
        v |= (uint64_t)(x & 0x7F) << sh;
        sh += 7;
    } while (x & 0x80);
    if (sh < 64 && (x & 0x40)) v |= ~(uint64_t)0 << sh;
    return (int64_t)v;
}

static void skip(UwRd *r, uint64_t n)
{
    if (n > r->end - r->pos) { r->bad = true; r->pos = r->end; return; }
    r->pos += n;
}

#define PE_OMIT   0xFFu
#define PE_PCREL  0x10u

/* A DW_EH_PE-encoded value. address: apply pcrel / absolute -> image offset. */
static uint64_t rptr(UwRd *r, uint8_t enc, bool address, uint64_t vmaddr)
{
    if (enc == PE_OMIT) { r->bad = true; return 0; }
    uint64_t field = r->pos, v;
    switch (enc & 0x0F) {
    case 0x00: v = rn(r, 8); break;
    case 0x01: v = uleb(r); break;
    case 0x02: v = rn(r, 2); break;
    case 0x03: v = rn(r, 4); break;
    case 0x04: v = rn(r, 8); break;
    case 0x09: v = (uint64_t)sleb(r); break;
    case 0x0A: v = (uint64_t)(int64_t)(int16_t)rn(r, 2); break;
    case 0x0B: v = (uint64_t)(int64_t)(int32_t)rn(r, 4); break;
    case 0x0C: v = rn(r, 8); break;
    default: r->bad = true; return 0;
    }
    if (!address) return v;
    if (enc & 0x80) { r->bad = true; return 0; } /* indirect: not for code addresses */
    switch (enc & 0x70) {
    case 0x00: return v - vmaddr;
    case PE_PCREL: return field + v; /* positions are image offsets already */
    default: r->bad = true; return 0;
    }
}

enum { RULE_SAME = 0, RULE_SAVED = 1, RULE_OTHER = 2 };

typedef struct {
    uint64_t cfa_reg;
    int64_t  cfa_off;
    uint8_t  cfa_expr;
    uint8_t  r30;     /* RULE_*: x30, the link register */
} Cfa;

typedef struct {
    uint64_t code_align;
    int64_t  data_align;
    uint8_t  fde_enc;
    bool     z;
    uint64_t init_pos, init_end;
} Cie;

/* arm64 DWARF numbers: x29 = 29, x30 = 30, sp = 31. */
static uint32_t cfa_state(const Cfa *c)
{
    if (c->r30 == RULE_SAME) return UNWIND_LINK;
    if (c->r30 == RULE_SAVED && !c->cfa_expr && c->cfa_reg == 29) return UNWIND_FRAME;
    return UNWIND_NONE;
}

static void set_rule(Cfa *c, uint64_t reg, uint8_t rule)
{
    if (reg == 30) c->r30 = rule;
}

/* Run CFA instructions [r->pos, r->end). With em, emits one run per row,
 * clipped to [s, e); *loc is the row's start. False on anything not
 * understood. */
static bool cfa_run(const UnwindImage *im, const Cie *cie, UwRd *r, Cfa *st, const Cfa *init, uint64_t *loc,
                    Em *em, uint64_t s, uint64_t e)
{
    Cfa stack[CFA_STACK];
    uint32_t depth = 0;
    while (r->pos < r->end && !r->bad) {
        uint8_t op = r8(r);
        uint8_t hi = op & 0xC0, lo = op & 0x3F;
        uint64_t adv = 0, reg;
        bool advance = false;
        if (hi == 0x40) { adv = lo; advance = true; }
        else if (hi == 0x80) { uleb(r); set_rule(st, lo, RULE_SAVED); }
        else if (hi == 0xC0) { set_rule(st, lo, lo == 30 ? init->r30 : RULE_SAME); }
        else switch (op) {
        case 0x00: break;                                               /* nop */
        case 0x01: {                                                    /* set_loc */
            uint64_t nl = rptr(r, cie->fde_enc, true, im->vmaddr);
            if (r->bad || nl < *loc) return false;
            adv = nl - *loc; advance = true;
            if (cie->code_align) adv /= cie->code_align;
            break;
        }
        case 0x02: adv = r8(r); advance = true; break;                  /* advance_loc1 */
        case 0x03: adv = rn(r, 2); advance = true; break;               /* advance_loc2 */
        case 0x04: adv = rn(r, 4); advance = true; break;               /* advance_loc4 */
        case 0x05: reg = uleb(r); uleb(r); set_rule(st, reg, RULE_SAVED); break;   /* offset_extended */
        case 0x06: reg = uleb(r); set_rule(st, reg, reg == 30 ? init->r30 : RULE_SAME); break; /* restore_extended */
        case 0x07: reg = uleb(r); set_rule(st, reg, RULE_OTHER); break; /* undefined */
        case 0x08: reg = uleb(r); set_rule(st, reg, RULE_SAME); break;  /* same_value */
        case 0x09: reg = uleb(r); uleb(r); set_rule(st, reg, RULE_OTHER); break;   /* register */
        case 0x0A: if (depth == CFA_STACK) return false; stack[depth++] = *st; break; /* remember_state */
        case 0x0B: {                                                    /* restore_state */
            if (depth == 0) return false;
            *st = stack[--depth];
            break;
        }
        case 0x0C: st->cfa_reg = uleb(r); st->cfa_off = (int64_t)uleb(r); st->cfa_expr = 0; break;
        case 0x0D: st->cfa_reg = uleb(r); st->cfa_expr = 0; break;
        case 0x0E: st->cfa_off = (int64_t)uleb(r); break;
        case 0x0F: skip(r, uleb(r)); st->cfa_expr = 1; break;          /* def_cfa_expression */
        case 0x10: reg = uleb(r); skip(r, uleb(r)); set_rule(st, reg, RULE_SAVED); break; /* expression */
        case 0x11: reg = uleb(r); sleb(r); set_rule(st, reg, RULE_SAVED); break;   /* offset_extended_sf */
        case 0x12: st->cfa_reg = uleb(r); st->cfa_off = sleb(r) * cie->data_align; st->cfa_expr = 0; break;
        case 0x13: st->cfa_off = sleb(r) * cie->data_align; break;
        case 0x14: reg = uleb(r); uleb(r); set_rule(st, reg, RULE_OTHER); break;   /* val_offset */
        case 0x15: reg = uleb(r); sleb(r); set_rule(st, reg, RULE_OTHER); break;   /* val_offset_sf */
        case 0x16: reg = uleb(r); skip(r, uleb(r)); set_rule(st, reg, RULE_OTHER); break; /* val_expression */
        case 0x2D: break;                                               /* AArch64 negate_ra_state */
        case 0x2E: uleb(r); break;                                      /* GNU_args_size */
        case 0x2F: reg = uleb(r); uleb(r); set_rule(st, reg, RULE_SAVED); break; /* GNU_negative_offset_extended */
        default: return false;
        }
        if (r->bad) return false;
        if (advance) {
            uint64_t d = adv * (cie->code_align ? cie->code_align : 1);
            /* the row just ended: emit what applied, then move on */
            if (em && *loc < e) emit(em, *loc < s ? s : *loc, cfa_state(st));
            if (d > UINT32_MAX || *loc + d < *loc) return false;
            *loc += d;
        }
    }
    return !r->bad;
}

/* The CIE at pos (an image offset inside __eh_frame). */
static bool cie_parse(const UnwindImage *im, uint64_t pos, Cie *c)
{
    uint64_t eh_end = im->eh_off + im->eh_size;
    UwRd r = { im->text, pos, eh_end, false };
    uint64_t len = rn(&r, 4);
    if (len == 0xFFFFFFFFu) len = rn(&r, 8);
    if (r.bad || len < 4 || len > eh_end - r.pos) return false;
    r.end = r.pos + len;
    if (rn(&r, 4) != 0) return false; /* CIE id is 0 in .eh_frame */
    uint8_t ver = r8(&r);
    if (ver != 1 && ver != 3) return false;
    char aug[16];
    uint32_t na = 0;
    for (;;) {
        uint8_t ch = r8(&r);
        if (r.bad) return false;
        if (!ch) break;
        if (na + 1 >= sizeof aug) return false;
        aug[na++] = (char)ch;
    }
    aug[na] = 0;
    uint32_t ai = 0;
    if (na >= 2 && aug[0] == 'e' && aug[1] == 'h') { skip(&r, 8); ai = 2; }
    c->code_align = uleb(&r);
    c->data_align = sleb(&r);
    if (ver == 1) r8(&r); else uleb(&r); /* return address register */
    c->fde_enc = 0;
    c->z = false;
    if (ai < na && aug[ai] == 'z') {
        c->z = true;
        uint64_t alen = uleb(&r);
        if (r.bad || alen > r.end - r.pos) return false;
        uint64_t aend = r.pos + alen;
        for (uint32_t k = ai + 1; k < na && !r.bad; k++) {
            switch (aug[k]) {
            case 'L': r8(&r); break;
            case 'R': c->fde_enc = r8(&r); break;
            case 'P': { uint8_t pe = r8(&r); rptr(&r, pe, false, 0); break; }
            case 'S': case 'B': case 'G': break;
            default: return false;
            }
        }
        if (r.bad || r.pos > aend) return false;
        r.pos = aend;
    } else if (ai < na) {
        return false;
    }
    if (r.bad) return false;
    c->init_pos = r.pos;
    c->init_end = r.end;
    return true;
}

/* Rows of the FDE at fde_off (from __eh_frame's start) over [s, e). Dry run
 * first: nothing is emitted unless the whole program is understood. */
static bool arm64_dwarf(const UnwindImage *im, Em *em, uint64_t s, uint64_t e, uint64_t fde_off)
{
    if (!im->eh_size || fde_off >= im->eh_size) return false;
    uint64_t eh_end = im->eh_off + im->eh_size;
    UwRd r = { im->text, im->eh_off + fde_off, eh_end, false };
    uint64_t len = rn(&r, 4);
    if (len == 0xFFFFFFFFu) len = rn(&r, 8);
    if (r.bad || len < 8 || len > eh_end - r.pos) return false;
    r.end = r.pos + len;
    uint64_t idpos = r.pos;
    uint64_t cie_ptr = rn(&r, 4);
    if (cie_ptr == 0 || cie_ptr > idpos - im->eh_off) return false;
    Cie cie;
    if (!cie_parse(im, idpos - cie_ptr, &cie)) return false;
    uint64_t begin = rptr(&r, cie.fde_enc, true, im->vmaddr);
    uint64_t range = rptr(&r, cie.fde_enc & 0x0Fu, false, 0);
    if (cie.z) skip(&r, uleb(&r));
    if (r.bad || begin != s || range == 0) return false;
    uint64_t pend = begin + range < begin ? e : begin + range;

    for (int pass = 0; pass < 2; pass++) {
        Em *out = pass ? em : NULL;
        Cfa init = { 31, 0, 0, RULE_SAME }, st;
        UwRd ci = { im->text, cie.init_pos, cie.init_end, false };
        uint64_t loc = begin;
        if (!cfa_run(im, &cie, &ci, &init, &init, &loc, NULL, s, e) || loc != begin) return false;
        st = init;
        UwRd fi = { im->text, r.pos, r.end, false };
        if (!cfa_run(im, &cie, &fi, &st, &init, &loc, out, s, e)) return false;
        if (out) {
            if (loc < e) emit(out, loc < s ? s : loc, cfa_state(&st));
            if (pend < e) emit(out, pend, UNWIND_NONE);
        }
    }
    return true;
}

static void arm64_function(const UnwindImage *im, Em *em, uint64_t s, uint64_t e)
{
    /* The covering entry applies even when it starts below s: the linker
     * merges adjacent functions with one encoding into one entry. */
    uint32_t mode = 0, enc = 0, ef = 0;
    if (im->unwind_size && unwind_compact_find(im->text + im->unwind_off, im->unwind_size, s, &ef, &enc))
        mode = (enc & MODE_MASK) >> 24;
    if (mode == ARM64_FRAMELESS) {
        emit(em, s, UNWIND_LINK);
        return;
    }
    if (mode == ARM64_DWARF) {
        if (arm64_dwarf(im, em, s, e, enc & 0x00FFFFFFu)) return;
        mode = 0;
    }
    uint64_t lim = s + 4u * PROLOGUE_INSNS < e ? s + 4u * PROLOGUE_INSNS : e;
    uint32_t i;
    for (uint64_t a = s; a + 4 <= lim && insn(im, a, &i); a += 4) {
        if (!is_setup(i)) continue;
        emit(em, s, UNWIND_LINK);
        emit(em, a + 4, UNWIND_FRAME);
        arm64_epilogues(im, em, a + 4, e);
        return;
    }
    if (mode == ARM64_FRAME) {
        emit(em, s, UNWIND_FRAME);
        arm64_epilogues(im, em, s, e);
        return;
    }
    emit(em, s, UNWIND_LINK); /* no entry, mode 0: frameless */
}

/* --------------------------------------------------------------- x86_64 */

static void x86_function(const UnwindImage *im, Em *em, uint64_t s, uint64_t e)
{
    uint32_t enc = 0, ef = 0;
    if (im->unwind_size && unwind_compact_find(im->text + im->unwind_off, im->unwind_size, s, &ef, &enc) &&
        ((enc & MODE_MASK) >> 24) == X86_STACK_IMMD && X86_STACK_SIZE(enc) <= 1 &&
        X86_REG_COUNT(enc) == 0) {
        emit(em, s, UNWIND_LINK);
        return;
    }
    emit(em, s, UNWIND_LINK);
    emit(em, s + 1, UNWIND_NONE);
    uint64_t end = e < im->text_size ? e : im->text_size;
    for (uint64_t x = s + 1; x < end; x++) {
        uint8_t b = im->text[x], p = im->text[x - 1];
        if (b == 0xC3 && (p == 0x5D || p == 0xC9)) {
            emit(em, x, UNWIND_LINK);
            emit(em, x + 1, UNWIND_NONE);
        }
    }
}

/* ---------------------------------------------------------------- build */

static void walk(const UnwindImage *im, Em *em)
{
    bool arm = im->cputype == CPU_ARM64, x86 = im->cputype == CPU_X86_64;
    if (!arm && !x86) return;
    /* sections in address order (insertion sort over at most UNWIND_CODE_MAX) */
    uint32_t order[UNWIND_CODE_MAX];
    for (uint32_t i = 0; i < im->ncode; i++) {
        uint32_t j = i;
        while (j > 0 && im->code[order[j - 1]].offset > im->code[i].offset) { order[j] = order[j - 1]; j--; }
        order[j] = i;
    }
    uint64_t prev_end = 0;
    for (uint32_t k = 0; k < im->ncode; k++) {
        const UnwindCode *c = &im->code[order[k]];
        uint64_t cs = c->offset, ce = c->offset + c->size;
        if (cs < prev_end || ce < cs || ce > im->text_size) continue;
        prev_end = ce;
        if (c->kind == UNWIND_STUBS) {
            emit(em, cs, UNWIND_LINK);
            emit(em, ce, UNWIND_NONE);
            continue;
        }
        emit(em, cs, UNWIND_NONE);
        uint32_t lo = 0, hi = im->nstarts;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (im->starts[mid] < cs) lo = mid + 1; else hi = mid;
        }
        for (uint32_t i = lo; i < im->nstarts && im->starts[i] < ce; i++) {
            uint64_t s = im->starts[i];
            if (i + 1 < im->nstarts && im->starts[i + 1] <= s) continue; /* duplicates, disorder */
            uint64_t e = i + 1 < im->nstarts && im->starts[i + 1] < ce ? im->starts[i + 1] : ce;
            if (arm && (s & 3u)) {
                emit(em, s, UNWIND_NONE);
                continue;
            }
            if (arm) arm64_function(im, em, s, e);
            else x86_function(im, em, s, e);
        }
        emit(em, ce, UNWIND_NONE);
    }
}

bool unwind_build(const UnwindImage *img, Arena *arena, UnwindTable *out)
{
    memset(out, 0, sizeof *out);
    out->cputype = img->cputype;
    if (!img->text || !img->nstarts) return true;
    Em count = { NULL, 0, 0, UNWIND_NONE };
    walk(img, &count);
    if (!count.n) return true;
    UnwindRun *runs = arena_push(arena, (size_t)count.n * sizeof *runs);
    if (!runs) return false;
    Em fill = { runs, 0, 0, UNWIND_NONE };
    walk(img, &fill);
    out->runs = runs;
    out->count = fill.n;
    return true;
}

uint32_t unwind_state(const UnwindTable *t, uint64_t offset)
{
    if (!t || !t->count || offset > UINT32_MAX) return UNWIND_NONE;
    uint32_t lo = 0, hi = t->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (t->runs[mid].offset <= offset) lo = mid + 1; else hi = mid;
    }
    return lo ? t->runs[lo - 1].state : UNWIND_NONE;
}
