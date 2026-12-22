/* Spike: a from-scratch PDB reader, enough to list procedures, inline sites and line rows, and to
 * compare them with DbgHelp (tests/dbghelp_oracle.c). Throwaway, Windows only, not product code.
 *
 *   pdb_probe <file.pdb> [file.exe]     dump; with the exe also check against the oracle
 *
 * Build (from the repo root, output under build/):
 *   clang-cl /nologo /O1 /Zi /I tests tools/spike/pdb_probe.c tests/dbghelp_oracle.c
 *            /Fobuild\spike_ /Febuild\pdb_probe.exe /link dbghelp.lib
 * Layout references are in docs/research/pdb-format.md. Every read is bounds-checked (die on error). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dbghelp_oracle.h"

typedef struct { uint8_t *p; size_t n; } Buf;

static void die(const char *m, size_t a)
{
    fprintf(stderr, "pdb_probe: %s (%zu)\n", m, a);
    exit(2);
}
static uint32_t u8(Buf b, size_t o) { if (o + 1 > b.n) die("oob u8", o); return b.p[o]; }
static uint32_t u16(Buf b, size_t o) { if (o + 2 > b.n) die("oob u16", o); return b.p[o] | b.p[o + 1] << 8; }
static uint32_t u32(Buf b, size_t o)
{
    if (o + 4 > b.n) die("oob u32", o);
    return b.p[o] | b.p[o + 1] << 8 | b.p[o + 2] << 16 | (uint32_t)b.p[o + 3] << 24;
}
static const char *cstr(Buf b, size_t o)
{
    if (o >= b.n) die("oob cstr", o);
    if (!memchr(b.p + o, 0, b.n - o)) die("unterminated cstr", o);
    return (const char *)b.p + o;
}
static Buf sub(Buf b, size_t o, size_t n)
{
    if (o > b.n || n > b.n - o) die("oob sub", o);
    Buf r = { b.p + o, n };
    return r;
}

/* ---- MSF ---- */
static Buf g_file;
static uint32_t g_bs, g_nstreams;
static uint32_t *g_ssize;
static uint32_t **g_sblocks;

static Buf read_stream(uint32_t i)
{
    Buf r = { NULL, 0 };
    if (i >= g_nstreams || g_ssize[i] == 0xFFFFFFFFu) return r;
    r.n = g_ssize[i];
    r.p = malloc(r.n + 1);
    uint32_t nb = (uint32_t)((r.n + g_bs - 1) / g_bs);
    for (uint32_t k = 0; k < nb; k++) {
        size_t off = (size_t)g_sblocks[i][k] * g_bs;
        size_t want = r.n - (size_t)k * g_bs < g_bs ? r.n - (size_t)k * g_bs : g_bs;
        if (off + want > g_file.n) die("block past end of file", off);
        memcpy(r.p + (size_t)k * g_bs, g_file.p + off, want);
    }
    return r;
}

static void msf_open(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) die("cannot open", 0);
    fseek(f, 0, SEEK_END);
    g_file.n = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    g_file.p = malloc(g_file.n);
    if (fread(g_file.p, 1, g_file.n, f) != g_file.n) die("read", 0);
    fclose(f);
    static const char magic[32] = "Microsoft C/C++ MSF 7.00\r\n\x1a" "DS\0\0\0";
    if (g_file.n < 56 || memcmp(g_file.p, magic, 32) != 0) die("not an MSF 7.00 file", 0);
    g_bs = u32(g_file, 32);
    uint32_t nblocks = u32(g_file, 40), dirbytes = u32(g_file, 44), mapaddr = u32(g_file, 52);
    if (g_bs != 512 && g_bs != 1024 && g_bs != 2048 && g_bs != 4096 && g_bs != 8192 && g_bs != 16384 && g_bs != 32768)
        die("bad block size", g_bs);
    if ((size_t)nblocks * g_bs != g_file.n) die("NumBlocks*BlockSize != file size", nblocks);
    uint32_t ndir = (dirbytes + g_bs - 1) / g_bs;
    if (ndir * 4 > g_bs) die("block map larger than one block", ndir);
    Buf dir = { malloc(dirbytes + 4), dirbytes };
    for (uint32_t k = 0; k < ndir; k++) {
        uint32_t blk = u32(g_file, (size_t)mapaddr * g_bs + k * 4);
        size_t want = dirbytes - (size_t)k * g_bs < g_bs ? dirbytes - (size_t)k * g_bs : g_bs;
        if ((size_t)blk * g_bs + want > g_file.n) die("dir block oob", blk);
        memcpy(dir.p + (size_t)k * g_bs, g_file.p + (size_t)blk * g_bs, want);
    }
    g_nstreams = u32(dir, 0);
    g_ssize = malloc(g_nstreams * 4);
    g_sblocks = calloc(g_nstreams, sizeof *g_sblocks);
    size_t o = 4;
    for (uint32_t i = 0; i < g_nstreams; i++, o += 4) g_ssize[i] = u32(dir, o);
    for (uint32_t i = 0; i < g_nstreams; i++) {
        uint32_t nb = g_ssize[i] == 0xFFFFFFFFu ? 0 : (g_ssize[i] + g_bs - 1) / g_bs;
        g_sblocks[i] = malloc((nb + 1) * 4);
        for (uint32_t k = 0; k < nb; k++, o += 4) {
            g_sblocks[i][k] = u32(dir, o);
            if (g_sblocks[i][k] >= nblocks) die("stream block index oob", g_sblocks[i][k]);
        }
    }
    printf("MSF: block size %u, %u blocks, %u streams, directory %u bytes\n", g_bs, nblocks, g_nstreams, dirbytes);
}

/* ---- decoded data ---- */
typedef struct { uint32_t va, vsize; char name[9]; } Sect;
static Sect g_sect[64];
static int g_nsect;

static int g_badseg;
static int g_opcount[16], g_kindcount[0x1200 / 16], g_inl_sig[2], g_colflag, g_ipikind[0x1700 - 0x1600];
static uint32_t rva_of(uint32_t seg, uint32_t off)
{
    if (seg == 0 || seg > (uint32_t)g_nsect) { g_badseg++; return 0xFFFFFFFFu; }   /* absolute or bogus */
    return g_sect[seg - 1].va + off;
}

static Buf g_names;       /* the /names string buffer */
static Buf g_ipi;         /* IPI stream */
static uint32_t *g_ipi_off, g_ipi_begin, g_ipi_end;

typedef struct { char name[200]; uint32_t rva, size; int mod; uint32_t kind, symoff, first_site, nsites; } Proc;
typedef struct { uint32_t lo, hi, line; const char *file; } Rng;
typedef struct { int proc, parent, depth; uint32_t inlinee, decl_line, first_rng, nrng; char name[200]; const char *decl_file; } Site;
typedef struct { uint32_t rva, line; const char *file; uint32_t blk_lo, blk_hi; int mod; } Row;
static Proc *g_proc; static int g_nproc;
static Site *g_site; static int g_nsite;
static Rng *g_rng; static int g_nrng;
static Row *g_row; static int g_nrow;

#define PUSH(arr, n) (arr = realloc(arr, ((size_t)(n) + 1) * sizeof *(arr)), &(arr)[(n)++])

static void ipi_name(uint32_t id, char *out, size_t cap)
{
    out[0] = 0;
    if (id < g_ipi_begin || id >= g_ipi_end) { snprintf(out, cap, "<id 0x%x>", id); return; }
    size_t o = g_ipi_off[id - g_ipi_begin];
    uint32_t kind = u16(g_ipi, o + 2);
    if (kind == 0x1601) snprintf(out, cap, "%s", cstr(g_ipi, o + 4 + 8));        /* LF_FUNC_ID: scope, type, name */
    else if (kind == 0x1602) snprintf(out, cap, "%s", cstr(g_ipi, o + 4 + 8));   /* LF_MFUNC_ID: class, type, name */
    else snprintf(out, cap, "<kind 0x%x>", kind);
}

/* Compressed unsigned (CVInfo.h CVUncompressData). */
static uint32_t cuint(Buf b, size_t *o)
{
    uint32_t x = u8(b, *o);
    if ((x & 0x80) == 0) { *o += 1; return x; }
    if ((x & 0xC0) == 0x80) { uint32_t r = (x & 0x3F) << 8 | u8(b, *o + 1); *o += 2; return r; }
    if ((x & 0xE0) == 0xC0) {
        uint32_t r = (x & 0x1F) << 24 | u8(b, *o + 1) << 16 | u8(b, *o + 2) << 8 | u8(b, *o + 3);
        *o += 4;
        return r;
    }
    die("bad compressed annotation", *o);
    return 0;
}
static int32_t csigned(uint32_t v) { return (v & 1) ? -(int32_t)(v >> 1) : (int32_t)(v >> 1); }

static const char *file_name(Buf chk, uint32_t cs_off)
{
    uint32_t noff = u32(chk, cs_off);
    return cstr(g_names, noff);
}

/* Evaluate an inline site's annotations. Offsets are relative to the enclosing procedure's start. */
static void eval_annot(Buf rec, size_t o, Site *s, uint32_t proc_rva, Buf chk)
{
    uint32_t off = 0, line = s->decl_line;
    const char *file = s->decl_file;
    int open = 0;
    size_t cur_idx = 0;
    s->first_rng = (uint32_t)g_nrng;
    for (;;) {
        if (o >= rec.n) break;
        uint32_t op = cuint(rec, &o);
        if (op == 0) break;
        uint32_t a = 0, b2 = 0;
        int emit = 0;
        if (op < 16) g_opcount[op]++;
        switch (op) {
        case 1: a = cuint(rec, &o); off = a; break;                      /* CodeOffset */
        case 2: a = cuint(rec, &o); break;                               /* ChangeCodeOffsetBase: not seen */
        case 3: a = cuint(rec, &o); off += a; emit = 1; break;          /* ChangeCodeOffset */
        case 4:                                                          /* ChangeCodeLength */
            a = cuint(rec, &o);
            if (open) { g_rng[cur_idx].hi = g_rng[cur_idx].lo + a; open = 0; off = g_rng[cur_idx].hi - proc_rva; }
            break;
        case 5: a = cuint(rec, &o); file = file_name(chk, a); break;     /* ChangeFile */
        case 6: a = cuint(rec, &o); line += csigned(a); break;           /* ChangeLineOffset */
        case 7: case 8: case 9: case 13: a = cuint(rec, &o); break;      /* line end delta, kind, columns */
        case 10: a = cuint(rec, &o); break;
        case 11: a = cuint(rec, &o); off += a & 0xF; line += csigned(a >> 4); emit = 1; break;
        case 12: a = cuint(rec, &o); b2 = cuint(rec, &o); off += b2; emit = 2; break; /* length, then offset delta */
        default: die("unknown annotation opcode", op);
        }
        if (emit) {
            /* A new range closes the previous open one at its own start. */
            if (open) { g_rng[cur_idx].hi = proc_rva + off; open = 0; }
            Rng *r = PUSH(g_rng, g_nrng);
            cur_idx = (size_t)g_nrng - 1;
            r->lo = proc_rva + off; r->hi = 0; r->line = line; r->file = file;
            open = 1;
            if (emit == 2) { r->hi = r->lo + a; open = 0; }   /* op 12 leaves the offset at the range start */
        }
    }
    /* A range left open has no end: take the end of the previous one's coverage as unknown. */
    if (open) g_rng[cur_idx].hi = g_rng[cur_idx].lo;
    s->nrng = (uint32_t)g_nrng - s->first_rng;
}

static int is_proc_kind(uint32_t k)
{
    return k == 0x110F || k == 0x1110 || k == 0x1146 || k == 0x1147 || k == 0x1155 || k == 0x1156;
}

static void read_module(int mi, Buf ms, uint32_t symbytes, uint32_t c11, uint32_t c13)
{
    if (symbytes < 4 || symbytes > ms.n) return;
    if (u32(ms, 0) != 4) return;                         /* CV_SIGNATURE_C13 */
    Buf syms = sub(ms, 0, symbytes);
    /* C13 subsections follow the symbols (and the C11 bytes, always 0 in practice). */
    Buf c13b = sub(ms, symbytes + c11, c13);
    Buf chk = { NULL, 0 }, inl = { NULL, 0 };
    for (size_t o = 0; o + 8 <= c13b.n;) {
        uint32_t kind = u32(c13b, o) & 0x7FFFFFFF, len = u32(c13b, o + 4);
        Buf d = sub(c13b, o + 8, len);
        if (kind == 0xF4) chk = d;
        else if (kind == 0xF6) inl = d;
        o += 8 + ((len + 3) & ~3u);
    }
    /* Lines. */
    for (size_t o = 0; o + 8 <= c13b.n;) {
        uint32_t kind = u32(c13b, o) & 0x7FFFFFFF, len = u32(c13b, o + 4);
        Buf d = sub(c13b, o + 8, len);
        if (kind == 0xF2) {
            uint32_t roff = u32(d, 0), rseg = u16(d, 4), flags = u16(d, 6), csize = u32(d, 8);
            uint32_t lo = rva_of(rseg, roff);
            size_t p = 12;
            while (p + 12 <= d.n) {
                uint32_t fo = u32(d, p), nl = u32(d, p + 4), bsz = u32(d, p + 8);
                const char *fname = chk.p ? file_name(chk, fo) : "?";
                for (uint32_t k = 0; k < nl; k++) {
                    uint32_t lo_off = u32(d, p + 12 + k * 8), lw = u32(d, p + 16 + k * 8);
                    Row *r = PUSH(g_row, g_nrow);
                    r->rva = lo + lo_off; r->line = lw & 0xFFFFFF; r->file = fname;
                    r->blk_lo = lo; r->blk_hi = lo + csize; r->mod = mi;
                }
                if (bsz < 12) die("bad line block size", p);
                p += bsz;
                if (flags & 1) g_colflag++;
            }
        }
        o += 8 + ((len + 3) & ~3u);
    }
    /* Symbols. */
    struct { uint32_t end; int proc; int site; } stk[64];
    int sp = 0;
    int cur_proc = -1;
    for (size_t o = 4; o + 4 <= syms.n;) {
        uint32_t rl = u16(syms, o), kind = u16(syms, o + 2);
        if (rl < 2 || o + 2 + rl > syms.n) die("bad symbol record length", o);
        Buf rec = sub(syms, o + 4, rl - 2);   /* record body after the kind */
        while (sp > 0 && stk[sp - 1].end == (uint32_t)o) { sp--; }
        if (is_proc_kind(kind)) {
            Proc *p = PUSH(g_proc, g_nproc);
            memset(p, 0, sizeof *p);
            uint32_t end = u32(rec, 4), csize = u32(rec, 12), coff = u32(rec, 28), seg = u16(rec, 32);
            snprintf(p->name, sizeof p->name, "%s", cstr(rec, 35));
            p->rva = rva_of(seg, coff); p->size = csize; p->mod = mi; p->kind = kind; p->symoff = (uint32_t)o;
            p->first_site = (uint32_t)g_nsite;
            cur_proc = g_nproc - 1;
            stk[sp].end = end; stk[sp].proc = cur_proc; stk[sp].site = -1; sp++;
        } else if (kind == 0x114D || kind == 0x115D) {
            uint32_t parent = u32(rec, 0), end = u32(rec, 4), inlinee = u32(rec, 8);
            size_t ao = kind == 0x115D ? 16 : 12;
            Site *s = PUSH(g_site, g_nsite);
            memset(s, 0, sizeof *s);
            s->proc = cur_proc; s->inlinee = inlinee; s->parent = -1;
            for (int k = sp - 1; k >= 0; k--) if (stk[k].site >= 0) { s->parent = stk[k].site; break; }
            s->depth = 1;
            if (s->parent >= 0) s->depth = g_site[s->parent].depth + 1;
            ipi_name(inlinee, s->name, sizeof s->name);
            /* declaration line and file from DEBUG_S_INLINEELINES */
            s->decl_line = 0; s->decl_file = "?";
            if (inl.p) {
                uint32_t sig = u32(inl, 0);
                if (sig < 2) g_inl_sig[sig]++;
                for (size_t q = 4; q + 12 <= inl.n;) {
                    uint32_t id = u32(inl, q);
                    if (id == inlinee) { s->decl_file = file_name(chk, u32(inl, q + 4)); s->decl_line = u32(inl, q + 8); break; }
                    q += 12 + (sig == 1 ? 4 + 4 * (size_t)u32(inl, q + 12) : 0);
                }
            }
            (void)parent;
            uint32_t prva = g_proc[cur_proc].rva;
            eval_annot(rec, ao, s, prva, chk);
            g_proc[cur_proc].nsites++;
            stk[sp].end = end; stk[sp].proc = cur_proc; stk[sp].site = g_nsite - 1; sp++;
        } else if (kind == 0x1103 || kind == 0x1102 || kind == 0x1104 || kind == 0x1132) {
            stk[sp].end = u32(rec, 4); stk[sp].proc = cur_proc; stk[sp].site = -1; sp++;
        }
        o += 2 + rl;
    }
}

/* ---- queries ---- */
static int rng_at(const Site *s, uint32_t rva, Rng *out)
{
    for (uint32_t k = 0; k < s->nrng; k++) {
        Rng *r = &g_rng[s->first_rng + k];
        if (rva >= r->lo && rva < r->hi) { *out = *r; return 1; }
    }
    return 0;
}
/* The row covering rva. Rows sharing one offset (MSVC emits the "{" line and the first statement at a
 * function start): DbgHelp answers the first at an exact hit and the last for an address inside the
 * run, so do the same; the oracle then agrees on every byte. */
static const Row *row_at(uint32_t rva)
{
    const Row *best = NULL;
    for (int i = 0; i < g_nrow; i++) {
        const Row *r = &g_row[i];
        if (rva < r->blk_lo || rva >= r->blk_hi || r->rva > rva) continue;
        if (!best || r->rva > best->rva || (r->rva == best->rva && rva != r->rva)) best = r;
    }
    return best;
}
static const char *base(const char *p)
{
    const char *b = p;
    for (; *p; p++) if (*p == '\\' || *p == '/') b = p + 1;
    return b;
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: pdb_probe file.pdb [file.exe]\n"); return 1; }
    msf_open(argv[1]);

    /* PDB info stream (1) */
    Buf info = read_stream(1);
    printf("PDB: version %u signature %u age %u guid ", u32(info, 0), u32(info, 4), u32(info, 8));
    printf("%08X-%04X-%04X-", u32(info, 12), u16(info, 16), u16(info, 18));
    for (int i = 0; i < 8; i++) printf("%02X%s", u8(info, 20 + i), i == 1 ? "-" : "");
    printf("\n");
    uint32_t names_stream = 0xFFFFFFFFu;
    {
        size_t o = 28;
        uint32_t slen = u32(info, o); o += 4;
        Buf strs = sub(info, o, slen); o += slen;
        uint32_t cnt = u32(info, o), cap = u32(info, o + 4); o += 8;
        uint32_t pw = u32(info, o); o += 4 + pw * 4;
        uint32_t dw = u32(info, o); o += 4 + dw * 4;
        for (uint32_t i = 0; i < cnt; i++, o += 8) {
            const char *nm = cstr(strs, u32(info, o));
            uint32_t si = u32(info, o + 4);
            printf("  named stream %-12s -> %u\n", nm, si);
            if (!strcmp(nm, "/names")) names_stream = si;
        }
        printf("  hash capacity %u, features:", cap);
        for (; o + 4 <= info.n; o += 4) printf(" %u", u32(info, o));
        printf("\n");
    }
    g_names = read_stream(names_stream);
    {
        if (u32(g_names, 0) != 0xEFFEEFFEu) die("names stream signature", u32(g_names, 0));
        uint32_t bytes = u32(g_names, 8);
        Buf strs = sub(g_names, 12, bytes);
        printf("names: hash version %u, %u string bytes\n", u32(g_names, 4), bytes);
        g_names = strs;   /* offsets are relative to the string buffer */
    }

    /* DBI (3) */
    Buf dbi = read_stream(3);
    if ((int32_t)u32(dbi, 0) != -1 || u32(dbi, 4) != 19990903u) die("dbi version", u32(dbi, 4));
    uint32_t dbi_age = u32(dbi, 8), pubs_idx = u16(dbi, 16), sym_idx = u16(dbi, 20);
    uint32_t modsz = u32(dbi, 24), scsz = u32(dbi, 28), smsz = u32(dbi, 32), fisz = u32(dbi, 36);
    /* TypeServerMapSize@40 MFCTypeServerIndex@44 OptionalDbgHeaderSize@48 ECSubstreamSize@52 */
    uint32_t tssz = u32(dbi, 40), dbgsz = u32(dbi, 48), ecsz = u32(dbi, 52);
    printf("DBI: age %u, publics stream %u, symbol records stream %u, flags 0x%x machine 0x%x\n", dbi_age, pubs_idx,
           sym_idx, u16(dbi, 56), u16(dbi, 58));
    printf("  substreams: modi %u, contrib %u, secmap %u, fileinfo %u, tsmap %u, ec %u, dbghdr %u (sum+64 = %u, stream %zu)\n",
           modsz, scsz, smsz, fisz, tssz, ecsz, dbgsz, 64 + modsz + scsz + smsz + fisz + tssz + ecsz + dbgsz, dbi.n);
    size_t o_mod = 64, o_sc = o_mod + modsz, o_sm = o_sc + scsz, o_fi = o_sm + smsz, o_ts = o_fi + fisz,
           o_ec = o_ts + tssz, o_dbg = o_ec + ecsz;
    /* optional debug header: stream numbers; [5] = section headers */
    uint32_t sechdr_stream = 0xFFFF;
    for (uint32_t i = 0; i < dbgsz / 2; i++) if (i == 5) sechdr_stream = u16(dbi, o_dbg + i * 2);
    Buf sh = read_stream(sechdr_stream);
    g_nsect = (int)(sh.n / 40);
    for (int i = 0; i < g_nsect; i++) {
        memcpy(g_sect[i].name, sh.p + i * 40, 8); g_sect[i].name[8] = 0;
        g_sect[i].vsize = u32(sh, i * 40 + 8); g_sect[i].va = u32(sh, i * 40 + 12);
        printf("  section %d %-8s va 0x%x vsize 0x%x\n", i + 1, g_sect[i].name, g_sect[i].va, g_sect[i].vsize);
    }
    {   /* section contributions */
        uint32_t ver = u32(dbi, o_sc);
        size_t esz = ver == 0xF13151E4u ? 32 : 28;   /* V2 has an extra ISectCoff */
        printf("  section contributions: version 0x%08x, %zu entries of %zu bytes\n", ver, (scsz - 4) / esz, esz);
        /* the first non-empty entry */
        for (size_t o = o_sc + 4; o + esz <= o_sc + scsz; o += esz)
            if (u32(dbi, o + 8)) {
                printf("    e.g. seg %u off 0x%x size 0x%x chars 0x%08x mod %u\n", u16(dbi, o), u32(dbi, o + 4), u32(dbi, o + 8),
                       u32(dbi, o + 12), u16(dbi, o + 16));
                break;
            }
        printf("  section map: %u entries (%u logical)\n", u16(dbi, o_sm), u16(dbi, o_sm + 2));
    }
    /* IPI (4) */
    g_ipi = read_stream(4);
    {
        g_ipi_begin = u32(g_ipi, 8); g_ipi_end = u32(g_ipi, 12);
        uint32_t hs = u32(g_ipi, 4), rb = u32(g_ipi, 16);
        g_ipi_off = malloc((g_ipi_end - g_ipi_begin + 1) * sizeof *g_ipi_off);
        size_t o = hs;
        for (uint32_t i = g_ipi_begin; i < g_ipi_end; i++) {
            g_ipi_off[i - g_ipi_begin] = (uint32_t)o;
            o += 2 + u16(g_ipi, o);
        }
        if (o != hs + rb) die("IPI record bytes mismatch", o);
        printf("IPI: version %u, header %u, ids 0x%x..0x%x, %u record bytes\n", u32(g_ipi, 0), hs, g_ipi_begin, g_ipi_end, rb);
    }
    /* modules */
    int nmod = 0;
    for (size_t o = o_mod; o + 64 <= o_mod + modsz; nmod++) {
        uint32_t stream = u16(dbi, o + 34), symb = u32(dbi, o + 36), c11 = u32(dbi, o + 40), c13 = u32(dbi, o + 44);
        const char *mn = cstr(dbi, o + 64), *on = cstr(dbi, o + 64 + strlen(mn) + 1);
        size_t end = o + 64 + strlen(mn) + 1 + strlen(on) + 1;
        end = (end + 3) & ~(size_t)3;
        if (nmod < 3) printf("  module %d stream %u syms %u c11 %u c13 %u %s\n", nmod, stream, symb, c11, c13, base(mn));
        if (stream != 0xFFFF) { Buf ms = read_stream(stream); read_module(nmod, ms, symb, c11, c13); }
        o = end;
    }
    printf("segments outside the section table: %d" "\n", g_badseg);
    printf("annotation opcodes seen:");
    for (int i = 0; i < 14; i++) if (g_opcount[i]) printf(" %d:%d", i, g_opcount[i]);
    printf("; inlinee-lines signatures 0:%d 1:%d; line subsections with columns %d" "\n", g_inl_sig[0], g_inl_sig[1], g_colflag);
    {
        int c[8] = {0};
        for (uint32_t i = g_ipi_begin; i < g_ipi_end; i++) {
            uint32_t k = u16(g_ipi, g_ipi_off[i - g_ipi_begin] + 2);
            if (k == 0x1601) c[0]++; else if (k == 0x1602) c[1]++; else if (k == 0x1605) c[2]++; else if (k == 0x1603) c[3]++; else c[4]++;
        }
        printf("IPI records: LF_FUNC_ID %d, LF_MFUNC_ID %d, LF_STRING_ID %d, LF_BUILDINFO %d, other %d" "\n", c[0], c[1], c[2], c[3], c[4]);
    }
    printf("modules: %d; procedures %d, inline sites %d, line rows %d\n", nmod, g_nproc, g_nsite, g_nrow);

    /* publics */
    Buf pub = read_stream(pubs_idx), symrec = read_stream(sym_idx);
    uint32_t pub_hash = u32(pub, 0), pub_addr = u32(pub, 4);
    printf("publics: stream %zu bytes, hash %u, addrmap %u bytes (%u entries), thunks %u, sections %u; symrec %zu bytes\n",
           pub.n, pub_hash, pub_addr, pub_addr / 4, u32(pub, 8), u32(pub, 24), symrec.n);
    size_t addr_off = 28 + pub_hash;
    for (uint32_t i = 0; i < pub_addr / 4; i++) {
        uint32_t ro = u32(pub, addr_off + i * 4);
        uint32_t kind = u16(symrec, ro + 2);
        if (kind != 0x110E) die("addrmap entry is not S_PUB32", kind);
    }

    printf("\nprocedures (fixture):\n");
    for (int i = 0; i < g_nproc; i++) {
        Proc *p = &g_proc[i];
        if (strncmp(p->name, "fx_", 3) && strcmp(p->name, "main")) continue;
        /* publics by address */
        const char *pn = "-";
        for (uint32_t k = 0; k < pub_addr / 4; k++) {
            size_t ro = u32(pub, addr_off + k * 4);
            uint32_t seg = u16(symrec, ro + 4 + 8), off = u32(symrec, ro + 4 + 4);
            if (rva_of(seg, off) == p->rva) { pn = cstr(symrec, ro + 4 + 10); break; }
        }
        printf("  %-18s kind 0x%04x rva 0x%05x size 0x%03x mod %d sites %u public=%s\n", p->name, p->kind, p->rva, p->size,
               p->mod, p->nsites, pn);
    }
    printf("inline sites:\n");
    for (int i = 0; i < g_nsite; i++) {
        Site *s = &g_site[i];
        printf("  %-8s in %-14s depth %d decl %s:%u\n", s->name, g_proc[s->proc].name, s->depth, base(s->decl_file), s->decl_line);
        for (uint32_t k = 0; k < s->nrng; k++) {
            Rng *r = &g_rng[s->first_rng + k];
            printf("      [0x%05x,0x%05x) line %u\n", r->lo, r->hi, r->line);
        }
    }

    if (argc < 3) return 0;
    Oracle orc;
    if (!oracle_open(&orc, argv[2])) die("oracle_open failed", 0);
    int bad = 0, checked = 0, nfun = 0;
    for (int i = 0; i < g_nproc; i++) {
        Proc *p = &g_proc[i];
        if (!getenv("PROBE_ALL") ? (strncmp(p->name, "fx_", 3) && strcmp(p->name, "main")) : p->nsites == 0) continue;
        uint32_t fr[ORACLE_MAX_FOUND], fs[ORACLE_MAX_FOUND];
        int n = oracle_find(&orc, p->name, fr, fs), hit = 0;
        for (int k = 0; k < n; k++) if (fr[k] == p->rva && fs[k] == p->size) hit = 1;
        nfun++;
        if (!hit && !getenv("PROBE_ALL")) { bad++; printf("MISMATCH function %s rva 0x%x size 0x%x not in oracle (%d found)\n", p->name, p->rva, p->size, n); }
        for (uint32_t rva = p->rva; rva < p->rva + p->size; rva++) {
            OracleChain oc;
            if (!oracle_at(&orc, rva, &oc)) { bad++; printf("MISMATCH oracle has nothing at 0x%x\n", rva); continue; }
            /* our chain: innermost first */
            const char *nm[16]; uint32_t ln[16]; int nn = 0;
            int idx[16], ni = 0;
            for (int s = 0; s < g_nsite; s++) {
                Rng r;
                if (g_site[s].proc == i && rng_at(&g_site[s], rva, &r)) idx[ni++] = s;
            }
            for (int a = 0; a < ni; a++)        /* sort by depth, deepest first */
                for (int b = a + 1; b < ni; b++)
                    if (g_site[idx[b]].depth > g_site[idx[a]].depth) { int t = idx[a]; idx[a] = idx[b]; idx[b] = t; }
            for (int a = 0; a < ni; a++) { Rng r; rng_at(&g_site[idx[a]], rva, &r); nm[nn] = g_site[idx[a]].name; ln[nn++] = r.line; }
            const Row *row = row_at(rva);
            nm[nn] = p->name; ln[nn++] = row ? row->line : 0;
            int same = nn == oc.n;
            for (int a = 0; same && a < nn; a++) {
                /* LF_MFUNC_ID names are the bare method name; DbgHelp prefixes the class (from the TPI). */
                size_t ln_ = strlen(nm[a]), lo_ = strlen(oc.f[a].name);
                int name_ok = getenv("PROBE_ALL") || !strcmp(nm[a], oc.f[a].name) || (lo_ > ln_ + 2 && !strcmp(oc.f[a].name + lo_ - ln_, nm[a]) && oc.f[a].name[lo_ - ln_ - 1] == ':');
                if (!name_ok || ln[a] != oc.f[a].line) same = 0;
            }
            checked++;
            if (!same) {
                bad++;
                if (bad < 20) {
                    printf("MISMATCH at 0x%x:\n   ours:  ", rva);
                    for (int a = 0; a < nn; a++) printf("%s:%u ", nm[a], ln[a]);
                    printf("\n   oracle:");
                    for (int a = 0; a < oc.n; a++) printf(" %s:%u", oc.f[a].name, oc.f[a].line);
                    printf("\n");
                }
            }
        }
    }
    printf("oracle check: %d functions, %d addresses compared, %d mismatches\n", nfun, checked, bad);
    oracle_close(&orc);
    return bad ? 1 : 0;
}
