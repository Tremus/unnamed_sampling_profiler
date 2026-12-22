/* prof-symcheck: prints what the resolver returns for addresses in a binary.
 *
 *   prof-symcheck [-l LOAD] [-r] BINARY ADDR...
 *
 * ADDR is hex, an address as `nm` shows it (link-time, relative to BINARY's
 * __TEXT) unless -l gives the load address the addresses are relative to.
 * -r treats each address as a return address. Output is shaped like
 * `atos -o BINARY -l LOAD ADDR...`: one line per frame, innermost first,
 * "name (in module) (file:line)"; with no function, "module+0x<offset>".
 * Waits up to 10 s per address for the resolver to read the module.
 *
 * Windows: BINARY is a PE image. ADDR is link-time (image base + RVA)
 * unless -l is given, and the output has the same shape. With no ADDR, every
 * function DbgHelp lists in BINARY is compared with the resolver at every byte
 * (a long function every few bytes): name, and for each frame of the inline
 * chain its line and file name. The differences are printed and the exit
 * status is 1 if there are any. DbgHelp finds the PDB by its own search, the
 * resolver by its own; both want the GUID and age. */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/arena.h"
#include "base/os_thread.h"
#include "symbols/symbols.h"
#ifdef _WIN32
#include "dbghelp_oracle.h"
#include "symbols/pdb.h"
#include "symbols/pe.h"
#else
#include "symbols/macho.h"
#endif

static int is_sep(char c)
{
#ifdef _WIN32
    return c == '\\' || c == '/';
#else
    return c == '/';
#endif
}

static int usage(void)
{
    fprintf(stderr, "usage: prof-symcheck [-l LOAD] [-r] BINARY ADDR...\n");
#ifdef _WIN32
    fprintf(stderr, "       prof-symcheck BINARY      (compare every function with DbgHelp)\n");
#endif
    return 2;
}

/* Up to 10 s for the resolver to read the module. */
static SymStatus lookup_wait(Symbols *s, SymModule mod, uint64_t off, uint32_t flags, SymLookup *lk)
{
    SymStatus st = SYM_PENDING;
    for (int t = 0; t < 10000 && (st = s->ops->lookup(s, mod, off, flags, lk)) == SYM_PENDING; t++) os_sleep_ms(1);
    return st;
}

#ifdef _WIN32

typedef struct {
    uint32_t rva, size;
    char     name[120];
} Fn;

typedef struct {
    Arena    arena;     /* Fn records, pushed one after another in one block */
    Fn      *fns;
    uint32_t n;
    int      bad;
} FnList;

static void fn_add(void *user, const char *name, uint32_t rva, uint32_t size)
{
    FnList *l = user;
    if (l->bad) return;
    Fn *f = arena_push(&l->arena, sizeof *f);
    if (!f || l->arena.blocks != 1) { l->bad = 1; return; }   /* the list must be one flat array */
    if (!l->fns) l->fns = f;
    f->rva = rva;
    f->size = size;
    snprintf(f->name, sizeof f->name, "%s", name);
    l->n++;
}

static int fn_cmp(const void *x, const void *y)
{
    const Fn *a = x, *b = y;
    return a->rva < b->rva ? -1 : a->rva > b->rva;
}

static const char *base_name(const char *s)
{
    const char *b = s;
    for (; *s; s++) if (is_sep(*s)) b = s + 1;
    return b;
}

static int same_name(const char *a, const char *b)
{
    for (;; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a;
        char y = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (x != y) return 0;
        if (!x) return 1;
    }
}

#define MAX_REPORT 25u

/* Line rows of the PDB that start exactly at rva. */
static uint32_t rows_at(const Pdb *p, uint32_t rva)
{
    uint32_t lo = 0, hi = p->nlines, n = 0;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (p->lines[mid].rva < rva) lo = mid + 1; else hi = mid;
    }
    for (; lo < p->nlines && p->lines[lo].rva == rva; lo++) n++;
    return n;
}

/* One address: ours against DbgHelp's chain. 1 when they differ (and printed). */
static int compare_at(Symbols *s, SymModule mod, Oracle *o, uint32_t rva, const Fn *fn, uint32_t *shown, uint64_t *ties,
                      uint64_t *gaps, uint64_t *aliases, int exports_only, const Pdb *pdb)
{
    OracleChain oc;
    int have_o = oracle_at(o, rva, &oc);
    static SymLookup lk;
    SymStatus st = lookup_wait(s, mod, rva, 0, &lk);
    int have_u = st == SYM_RESOLVED;
    int diff = 0;
    if (have_o && exports_only && (st == SYM_NO_FUNC || (have_u && (lk.frames[lk.count - 1].flags & SYM_FRAME_SYNTHETIC)))) {
        /* Without a PDB DbgHelp extends an export to the next symbol (or 256 bytes). The image says where
         * a function ends only through .pdata, and names it only by an export: past a function's end we
         * know no function, and a .pdata function with no export is module+0x<start>, not the export
         * before it. */
        (*gaps)++;
    } else if (have_o != have_u) {
        diff = 1;
    } else if (have_o) {
        if ((int)lk.count != oc.n) diff = 1;
        for (int k = 0; !diff && k < oc.n; k++) {
            const SymFrame *fr = &lk.frames[k];
            const OracleFrame *of = &oc.f[k];
            if (strlen(of->name) != fr->name_len || memcmp(of->name, fr->name, fr->name_len) != 0) {
                /* Without a PDB, exports at one address are aliases and DbgHelp names the address by one of
                 * them: ours is fine when DbgHelp knows our name at the same start. */
                char ours[256];
                uint32_t rv[ORACLE_MAX_FOUND], sz[ORACLE_MAX_FOUND];
                snprintf(ours, sizeof ours, "%.*s", (int)fr->name_len, fr->name);
                int nf = exports_only && k == oc.n - 1 ? oracle_find(o, ours, rv, sz) : 0;
                int alias = 0;
                for (int q = 0; q < nf; q++) if (rv[q] == (uint32_t)fr->func_start) alias = 1;
                if (exports_only && ours[0] == '_' && strcmp(ours + 1, of->name) == 0) alias = 1;   /* DbgHelp drops one underscore */
                if (alias) (*aliases)++; else diff = 1;
            } else if (fr->line != of->line) {
                /* Two line rows at one address (MSVC's "{" line and the first statement): DbgHelp answers the
                 * first at the exact address, we the last (pdb.h "Which line"). It is that only when a DbgHelp
                 * row starts exactly here (displacement 0), the PDB has two rows at this address, and the
                 * row after the address, which both answer alike, has our line. */
                OracleChain next;
                uint32_t disp = 1;
                if (k == oc.n - 1 && pdb && oracle_line_disp(o, rva, &disp) && disp == 0 && rows_at(pdb, rva) >= 2 &&
                    oracle_at(o, rva + 1, &next) && next.n == oc.n && next.f[next.n - 1].line == fr->line) {
                    (*ties)++;
                } else {
                    diff = 1;
                }
            } else if (of->line && !(fr->file && same_name(base_name(of->file), base_name(fr->file)))) {
                diff = 1;
            }
        }
    }
    if (diff && (*shown)++ < MAX_REPORT) {
        printf("DIFF 0x%x in %s (0x%x+%u)\n  ours:   ", (unsigned)rva, fn->name, (unsigned)fn->rva, (unsigned)fn->size);
        if (!have_u) printf("(%s)", lk.fallback);
        for (uint32_t k = 0; have_u && k < lk.count; k++) {
            const SymFrame *fr = &lk.frames[k];
            printf(" %.*s %s:%u", (int)fr->name_len, fr->name, fr->file ? base_name(fr->file) : "-", fr->line);
        }
        printf("\n  dbghelp:");
        if (!have_o) printf(" (none)");
        for (int k = 0; have_o && k < oc.n; k++)
            printf(" %s %s:%u", oc.f[k].name, *oc.f[k].file ? base_name(oc.f[k].file) : "-", oc.f[k].line);
        printf("\n");
    }
    return diff;
}

static int compare_all(Symbols *s, SymModule mod, const char *path)
{
    Oracle o;
    if (!oracle_open(&o, path)) { fprintf(stderr, "prof-symcheck: DbgHelp cannot load %s\n", path); return 1; }
    FnList l;
    memset(&l, 0, sizeof l);
    if (!arena_init(&l.arena, (size_t)1 << 30)) { oracle_close(&o); return 1; }
    oracle_enum_functions(&o, fn_add, &l);
    if (l.bad) {
        fprintf(stderr, "prof-symcheck: too many functions for one block in %s\n", path);
        arena_release(&l.arena);
        oracle_close(&o);
        return 1;
    }
    if (l.n == 0) {
        fprintf(stderr, "prof-symcheck: DbgHelp lists no function in %s\n", path);
        arena_release(&l.arena);
        oracle_close(&o);
        return 1;
    }
    qsort(l.fns, l.n, sizeof *l.fns, fn_cmp);
    uint32_t nfn = 0, shown = 0;
    uint64_t addrs = 0, diffs = 0, ties = 0, gaps = 0, aliases = 0;
    SymModuleInfo mi;
    static SymLookup first;
    lookup_wait(s, mod, 0, 0, &first);      /* read the module, so its source is known */
    /* "has a PDB" is DbgHelp's word, so a PDB the resolver failed to load is a difference, not exports-only */
    int dbg_pdb = oracle_has_pdb(&o);
    int have_info = s->ops->module_info(s, mod, &mi);
    int exports_only = !dbg_pdb;
    int diffs_extra = 0;
    Pdb pdb;
    const Pdb *pdbp = NULL;
    if (dbg_pdb && (!have_info || mi.source != SYM_SOURCE_PDB)) {
        printf("DIFF: DbgHelp loaded a PDB but the resolver has none (source %u)\n", have_info ? (unsigned)mi.source : 0u);
        diffs_extra = 1;
    } else if (dbg_pdb && have_info) {
        char pp[1100];
        snprintf(pp, sizeof pp, "%.*s", (int)mi.debug_path_len, mi.debug_path);
        if (pdb_open(&pdb, pp) == PDB_OK) pdbp = &pdb;
    }
    for (uint32_t i = 0; i < l.n; i++) {
        const Fn *f = &l.fns[i];
        if (i && f->rva == l.fns[i - 1].rva) continue;      /* an alias: DbgHelp answers one name per address */
        nfn++;
        uint32_t size = f->size ? f->size : 1, stride = size > 8192 ? size / 8192 : 1;
        for (uint32_t d = 0; d < size; d += stride) {
            addrs++;
            diffs += (uint64_t)compare_at(s, mod, &o, f->rva + d, f, &shown, &ties, &gaps, &aliases, exports_only, pdbp);
        }
        if (size > 1 && (size - 1) % stride) {
            addrs++;
            diffs += (uint64_t)compare_at(s, mod, &o, f->rva + size - 1, f, &shown, &ties, &gaps, &aliases, exports_only, pdbp);
        }
    }
    if (s->ops->module_info(s, mod, &mi))
        printf("source %u, debug file \"%.*s\", %.*s\n", (unsigned)mi.source, (int)mi.debug_path_len, mi.debug_path,
               (int)mi.error_len, mi.error);
    diffs += (uint64_t)diffs_extra;
    printf("prof-symcheck: %u functions, %llu addresses compared, %llu differences (%llu tied line rows, %llu not named or "
           "sized by the image, %llu export aliases)\n",
           (unsigned)nfn, (unsigned long long)addrs, (unsigned long long)diffs, (unsigned long long)ties,
           (unsigned long long)gaps, (unsigned long long)aliases);
    if (pdbp) pdb_close(&pdb);
    arena_release(&l.arena);
    oracle_close(&o);
    return diffs ? 1 : 0;
}

#endif

int main(int argc, char **argv)
{
    uint64_t load = 0;
    int have_load = 0;
    uint32_t flags = 0;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (strcmp(argv[i], "-l") == 0 && i + 1 < argc) { load = strtoull(argv[++i], NULL, 16); have_load = 1; }
        else if (strcmp(argv[i], "-r") == 0) flags |= SYM_LOOKUP_RETURN_ADDRESS;
        else return usage();
    }
#ifdef _WIN32
    if (argc - i < 1) return usage();
#else
    if (argc - i < 2) return usage();
#endif
    const char *path = argv[i++];

    /* The image base (vmaddr of __TEXT) so nm-style addresses become offsets. */
    uint64_t base = 0;
    Arena a;
    if (!arena_init(&a, (size_t)64 << 20)) { fprintf(stderr, "prof-symcheck: out of memory\n"); return 1; }
#ifdef _WIN32
    Pe m;
    if (pe_open(&m, path, &a) != PE_OK) {
#else
    MachO m;
    if (macho_open(&m, path, NULL, &a) != MACHO_OK) {
#endif
        fprintf(stderr, "prof-symcheck: cannot read %s\n", path);
        arena_release(&a);
        return 1;
    }
    base = m.image_base;
#ifdef _WIN32
    pe_close(&m);
#else
    macho_close(&m);
#endif
    arena_release(&a);
    if (!have_load) load = base;

    Symbols *s = symbols_create(NULL, NULL);
    if (!s) { fprintf(stderr, "prof-symcheck: no resolver\n"); return 1; }
    SymModuleDesc d;
    memset(&d, 0, sizeof d);
    d.path = path;
    d.path_len = (uint32_t)strlen(path);
    d.epoch = 1;
    SymModule mod = s->ops->add_module(s, &d);

#ifdef _WIN32
    if (i == argc) {
        int rc = compare_all(s, mod, path);
        s->ops->destroy(s);
        return rc;
    }
#endif
    int bad = 0;
    for (; i < argc; i++) {
        uint64_t addr = strtoull(argv[i], NULL, 16);
        uint64_t off = addr - load;
        static SymLookup lk;
        SymStatus st = lookup_wait(s, mod, off, flags, &lk);
        if (st != SYM_RESOLVED) {
            printf("%s\n", lk.fallback);
            bad++;
            continue;
        }
        for (uint32_t f = 0; f < lk.count; f++) {
            const SymFrame *fr = &lk.frames[f];
            printf("%.*s (in %s)", (int)fr->name_len, fr->name, lk.module_name);
            if (fr->flags & SYM_FRAME_HAS_LINE) {
                const char *file = fr->file, *e = fr->file + fr->file_len, *b = e;
                while (b > file && !is_sep(b[-1])) b--;
                printf(" (%.*s:%u)", (int)(e - b), b, fr->line);
            }
            printf("\n");
        }
    }
    s->ops->destroy(s);
    return bad ? 1 : 0;
}
