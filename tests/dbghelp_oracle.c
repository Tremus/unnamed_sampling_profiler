/* DbgHelp as the oracle for PE and PDB readers. See dbghelp_oracle.h. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#include <stdio.h>
#include <string.h>

#include "dbghelp_oracle.h"

#define ORACLE_FAKE_BASE 0x10000000ull

typedef struct {
    uint64_t base;
    int n;
    uint32_t *rva;
    uint32_t *size;
} FindState;

/* SYMBOL_INFO with room for a name. */
typedef struct {
    SYMBOL_INFO si;
    char pad[255];
} SymBuf;

static void sym_buf_init(SymBuf *b)
{
    memset(b, 0, sizeof *b);
    b->si.SizeOfStruct = sizeof(SYMBOL_INFO);
    b->si.MaxNameLen = sizeof b->pad;
}

static void frame_set(OracleFrame *f, const SYMBOL_INFO *si)
{
    snprintf(f->name, sizeof f->name, "%s", si->Name);
}

static void frame_set_line(OracleFrame *f, const IMAGEHLP_LINE64 *ln)
{
    snprintf(f->file, sizeof f->file, "%s", ln->FileName ? ln->FileName : "");
    f->line = ln->LineNumber;
}

bool oracle_open(Oracle *o, const char *exe_path)
{
    memset(o, 0, sizeof *o);
    o->proc = (void *)(uintptr_t)0x7001;   /* any unique value works as a fake process handle */
    o->base = ORACLE_FAKE_BASE;
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_LOAD_LINES | SYMOPT_DEFERRED_LOADS | SYMOPT_NO_PROMPTS | SYMOPT_FAIL_CRITICAL_ERRORS);
    if (!SymInitialize((HANDLE)o->proc, NULL, FALSE)) return false;
    DWORD64 got = SymLoadModuleEx((HANDLE)o->proc, NULL, exe_path, NULL, o->base, 0, NULL, 0);
    if (!got) {
        SymCleanup((HANDLE)o->proc);
        return false;
    }
    return true;
}

void oracle_close(Oracle *o)
{
    if (o->proc) SymCleanup((HANDLE)o->proc);
    o->proc = NULL;
}

static BOOL CALLBACK find_cb(PSYMBOL_INFO si, ULONG size, PVOID ctx)
{
    FindState *fs = (FindState *)ctx;
    (void)size;
    if (fs->n < ORACLE_MAX_FOUND && si->Address >= fs->base) {
        fs->rva[fs->n] = (uint32_t)(si->Address - fs->base);
        fs->size[fs->n] = si->Size;
        fs->n++;
    }
    return TRUE;
}

int oracle_find(Oracle *o, const char *name, uint32_t rva[ORACLE_MAX_FOUND], uint32_t size[ORACLE_MAX_FOUND])
{
    FindState fs = { o->base, 0, rva, size };
    SymEnumSymbols((HANDLE)o->proc, o->base, name, find_cb, &fs);
    return fs.n;
}

bool oracle_at(Oracle *o, uint32_t rva, OracleChain *out)
{
    HANDLE h = (HANDLE)o->proc;
    DWORD64 addr = o->base + rva;
    DWORD64 disp = 0;
    SymBuf b;
    memset(out, 0, sizeof *out);

    /* The real function, which owns every inlined frame at this address. */
    sym_buf_init(&b);
    if (!SymFromAddr(h, addr, &disp, &b.si)) return false;
    OracleFrame outer;
    memset(&outer, 0, sizeof outer);
    frame_set(&outer, &b.si);

    DWORD count = SymAddrIncludeInlineTrace(h, addr);
    if (count >= ORACLE_MAX_FRAMES) return false;   /* a truncated chain is not an answer */
    if (count > 0) {
        DWORD ctx = 0, index = 0;
        if (SymQueryInlineTrace(h, addr, INLINE_FRAME_CONTEXT_INIT, addr, addr, &ctx, &index)) {
            for (DWORD i = 0; i < count; i++) {
                OracleFrame *f = &out->f[out->n];
                DWORD c = ctx + i;
                memset(f, 0, sizeof *f);
                sym_buf_init(&b);
                if (!SymFromInlineContext(h, addr, c, &disp, &b.si)) break;
                frame_set(f, &b.si);
                IMAGEHLP_LINE64 ln;
                DWORD ldisp = 0;
                memset(&ln, 0, sizeof ln);
                ln.SizeOfStruct = sizeof ln;
                if (SymGetLineFromInlineContext(h, addr, c, 0, &ldisp, &ln)) frame_set_line(f, &ln);
                out->n++;
            }
        }
        if ((DWORD)out->n != count) return false;
    }

    /* The outer frame's line is the function's own line-table row at this address: for code that was
     * inlined, the call site of the outermost inlined frame (what clang-cl emits). */
    IMAGEHLP_LINE64 ln;
    DWORD ldisp = 0;
    memset(&ln, 0, sizeof ln);
    ln.SizeOfStruct = sizeof ln;
    if (SymGetLineFromAddr64(h, addr, &ldisp, &ln)) frame_set_line(&outer, &ln);
    out->f[out->n++] = outer;
    return true;
}

typedef struct {
    uint64_t base;
    int n;
    OracleFuncFn fn;
    void *user;
} EnumState;

static BOOL CALLBACK enum_cb(PSYMBOL_INFO si, ULONG size, PVOID ctx)
{
    EnumState *es = (EnumState *)ctx;
    (void)size;
    /* SymTagFunction 5, SymTagPublicSymbol 10; a data public is not code (SYMFLAG_FUNCTION or an export
     * with a size is) */
    bool code = si->Tag == 5 || (si->Flags & SYMFLAG_FUNCTION) || (si->Flags & SYMFLAG_EXPORT);
    if (!code || si->Address < es->base || si->Address - es->base > UINT32_MAX) return TRUE;
    es->fn(es->user, si->Name, (uint32_t)(si->Address - es->base), si->Size);
    es->n++;
    return TRUE;
}

int oracle_enum_functions(Oracle *o, OracleFuncFn fn, void *user)
{
    EnumState es = { o->base, 0, fn, user };
    SymEnumSymbols((HANDLE)o->proc, o->base, "*", enum_cb, &es);
    return es.n;
}

bool oracle_has_pdb(Oracle *o)
{
    IMAGEHLP_MODULE64 mi;
    memset(&mi, 0, sizeof mi);
    mi.SizeOfStruct = sizeof mi;
    return SymGetModuleInfo64((HANDLE)o->proc, o->base, &mi) && mi.SymType == SymPdb;
}

bool oracle_line_disp(Oracle *o, uint32_t rva, uint32_t *disp)
{
    IMAGEHLP_LINE64 ln;
    DWORD d = 0;
    memset(&ln, 0, sizeof ln);
    ln.SizeOfStruct = sizeof ln;
    if (!SymGetLineFromAddr64((HANDLE)o->proc, o->base + rva, &d, &ln)) return false;
    *disp = d;
    return true;
}
