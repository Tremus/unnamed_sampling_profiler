#ifndef SYMBOLS_PDB_H
#define SYMBOLS_PDB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/arena.h"

/* PDB reader (docs/research/pdb-format.md): the MSF container, the info stream
 * (GUID, age), the DBI stream (sections, modules), every module's procedures (start, size, name), the
 * publics as a fallback name source, and the C13 line tables with their file checksums, as a lookup
 * from RVA to function, file and line; and the inline sites with the IPI stream's inlinee names, as a
 * lookup of the inlined chain at an RVA (pdb_lookup).
 * Our own parser: no windows.h, no DbgHelp, no msdia; it builds and runs on any host.
 *
 * The file is untrusted input. Every field, offset, count and block number is checked against the
 * container before it is used, in 64-bit arithmetic. A damaged MSF, info stream, DBI stream, section
 * table or names stream makes pdb_open fail. A damaged module stream does not: that module is skipped
 * and counted in bad_modules, and what was read before the damage in its symbol records stays. A
 * stream may be read once: a file whose streams share blocks (more bytes than the file holds) is
 * refused, which also bounds the work a hostile directory can ask for. At most 1 GiB per stream is
 * read; larger is PDB_ERR_TOO_BIG.
 *
 * Memory. The file is not read whole: streams are read block by block into scratch arenas that are
 * released before pdb_open returns. The tables are private arenas (reserve/commit) owned by the Pdb:
 * functions, line rows, file names, module names, inline sites and ranges. Every string a lookup returns lives until pdb_close;
 * copy (intern) what you keep before closing. After pdb_open the Pdb is read-only and any thread may
 * look things up.
 *
 * Addresses are RVAs (from the image base), as the PE reader and DbgHelp give them: the PDB's
 * section:offset pairs are turned into RVAs with the PDB's own copy of the image's section headers.
 *
 * Which line. A line table row covers [row.rva, next row's rva) and never past the end of its
 * function's contribution. Where several rows start at one address (MSVC emits the "{" line and the
 * first statement at a function start; folded functions give one row per copy) the LAST one wins, not
 * DbgHelp's first at the exact address: for a profiler the statement is the better answer everywhere.
 * A row's file is the one its block names. Compiler markers 0xF00F00 and 0xFEEFEE ("no line") read as
 * line 0 (unknown). The is-statement bit and columns are not kept. A subsection with the ignore bit
 * (bit 31 of its kind) is skipped.
 *
 * Which function. S_GPROC32, S_LPROC32 and their _ID and DPC kinds; nesting is not followed (procedures
 * do not nest). Procedure names are undecorated, as the records store them (C++ methods read
 * "Class::method"); only PDB_FUNC_PUBLIC names are decorated ("?f@@YAHH@Z"). Publics (S_PUB32 of the
 * symbol record stream, code only) are added when no procedure covers their address; their size is the
 * distance to the next entry (or the section end) and PDB_FUNC_PUBLIC is set: it is an upper bound.
 * Linker thunks (S_THUNK32) are not functions here.
 *
 * Inlined frames (part 2). Every S_INLINESITE and S_INLINESITE2 inside a procedure is read: its inlinee
 * (an IPI id) gives the name, from LF_FUNC_ID (prefixed "scope::" when its parent scope is an
 * LF_STRING_ID, as clang writes namespaces) or LF_MFUNC_ID ("Class::method", the class from the TPI,
 * which is read only when some inlinee is a method; the name is bare only if the TPI is missing or
 * damaged); the module's DEBUG_S_INLINEELINES gives the declaration file and line; the binary
 * annotations give the code ranges and the line of each, evaluated from that declaration line with
 * offsets from the enclosing procedure's start (pdb-format.md section 5). An inlinee with no
 * DEBUG_S_INLINEELINES entry in its module keeps its ranges with line 0 (unknown) and counts in
 * bad_inline. A range
 * that runs past its procedure is cut at the procedure's end; a range left open when the annotations
 * end is dropped (it has no length). Sites nest at most PDB_MAX_DEPTH deep; a deeper subtree is
 * skipped and `truncated` set. A site with a bad record, or whose enclosing site was dropped, is
 * dropped with its subtree and counted in bad_inline; annotations cut short keep the ranges read
 * before the damage and count too. */

#define PDB_MAX_DEPTH 64

#define PDB_FUNC_STATIC 0x1u    /* S_LPROC32: file-local; two statics may share a name */
#define PDB_FUNC_PUBLIC 0x2u    /* from the publics; size is only an upper bound, module is UINT32_MAX */
#define PDB_FUNC_ID     0x4u    /* an _ID kind: its type index is an IPI id */

typedef enum {
    PDB_OK = 0,
    PDB_ERR_IO,         /* open or read failed */
    PDB_ERR_TRUNCATED,  /* the file is shorter than its own header says */
    PDB_ERR_FORMAT,     /* not an MSF 7.00 PDB, or a required stream is inconsistent */
    PDB_ERR_TOO_BIG,    /* a stream or table is over the reader's limit */
    PDB_ERR_OMAP,       /* the PDB maps addresses through OMAP (optimised and rearranged after link):
                           every RVA here would be wrong, so it is refused; treat as "no PDB" */
    PDB_ERR_MEMORY      /* an arena could not grow */
} PdbError;

typedef struct {
    char     name[9];       /* NUL-terminated copy of the 8-byte name */
    uint32_t rva;           /* VirtualAddress */
    uint32_t vsize;         /* VirtualSize */
} PdbSection;

typedef struct {
    const char *name;       /* module name (usually the object file) */
    uint32_t    stream;     /* module stream index, 0xFFFF none */
    uint32_t    sym_bytes;  /* SymByteSize: signature and symbol records */
    uint32_t    c11_bytes;
    uint32_t    c13_bytes;
} PdbModule;

/* One function. Sorted by rva in Pdb.funcs; entries may share a start (folded functions). */
typedef struct {
    uint32_t    rva;        /* must stay first: the sort key */
    uint32_t    size;       /* bytes; see PDB_FUNC_PUBLIC */
    const char *name;
    uint32_t    module;     /* index into Pdb.mods; UINT32_MAX for a public */
    uint32_t    sym_off;    /* offset of the record in its module stream (in the symbol record stream
                               for a public); the inline sites are found after it */
    uint32_t    flags;      /* PDB_FUNC_* */
    uint32_t    pad;
} PdbFunc;

/* One line row. Sorted by rva in Pdb.lines, rows with one rva in the order they were read. */
typedef struct {
    uint32_t rva;           /* must stay first: the sort key */
    uint32_t end;           /* end of the contribution the row is in */
    uint32_t line;          /* 0 unknown */
    uint32_t file;          /* index into Pdb.files, UINT32_MAX unknown */
} PdbLine;

typedef struct {
    const char *file;       /* path as the compiler wrote it, NULL when unknown */
    uint32_t    line;       /* 0 unknown */
} PdbLoc;

/* One code range of an inline site. The ranges of one procedure's sites are contiguous in
 * Pdb.ranges, in the order the sites were read; a site's own ranges are contiguous too. */
typedef struct {
    uint32_t lo, hi;        /* RVAs, [lo, hi), never empty, inside the procedure */
    uint32_t line;          /* line in the inlinee's body at these bytes; 0 unknown */
    uint32_t file;          /* index into Pdb.files, UINT32_MAX unknown */
    uint32_t site;          /* index into Pdb.sites */
    uint32_t pad;
} PdbRange;

/* One inline site: a call of `name` inlined into a procedure, possibly inside another site. */
typedef struct {
    const char *name;       /* from the IPI; NULL when the IPI has no usable record for the id */
    uint32_t    inlinee;    /* the IPI id: distinct inlinees have distinct ids within one PDB */
    uint32_t    parent;     /* index into Pdb.sites of the enclosing site, UINT32_MAX for the procedure */
    uint32_t    depth;      /* 1 directly in the procedure, parent's + 1 otherwise */
    uint32_t    decl_file;  /* index into Pdb.files, UINT32_MAX unknown */
    uint32_t    decl_line;  /* 0 unknown */
    uint32_t    first_range, nranges;   /* into Pdb.ranges */
} PdbSite;

typedef struct PdbInlProc PdbInlProc;   /* private: a procedure's sites and ranges */

/* One frame of pdb_lookup. */
typedef struct {
    const char *name;       /* inlined: PdbSite.name (may be NULL); real function: PdbFunc.name */
    const char *file;       /* file of `line`, NULL when unknown */
    uint32_t    line;       /* 0 unknown. Innermost frame: the line at the address. Each outer frame:
                               the line of the call of the frame inside it. */
    const char *decl_file;  /* inlined: where the inlinee is declared, NULL when unknown. NULL for the
                               real function (a PDB procedure carries no declaration line). */
    uint32_t    decl_line;  /* 0 unknown */
    uint32_t    func_rva;   /* real function: its start RVA; 0 for an inlined frame */
    uint32_t    inlinee;    /* inlined: the IPI id; 0 for the real function */
    bool        inlined;
} PdbFrame;

typedef struct {
    uint8_t  guid[16];      /* as stored: the bytes of the PE's CodeView RSDS GUID */
    uint32_t age;           /* of the info stream: the RSDS age to match */
    uint32_t signature;     /* info stream timestamp; not an identity */
    uint32_t dbi_age;
    uint32_t machine;       /* DBI machine, 0x8664 for x64 */

    PdbSection *sects;  uint32_t nsects;
    PdbModule  *mods;   uint32_t nmods;
    PdbFunc    *funcs;  uint32_t nfuncs;
    PdbLine    *lines;  uint32_t nlines;
    const char **files; uint32_t nfiles;    /* unique source paths, deduplicated by name */
    PdbSite    *sites;  uint32_t nsites;
    PdbRange   *ranges; uint32_t nranges;

    /* what was read; damaged input is skipped, not an error */
    uint32_t bad_modules;   /* module streams skipped or cut short */
    uint32_t bad_records;   /* procedures or publics dropped (bad segment, bad name) */
    uint32_t bad_lines;     /* line subsections or rows dropped */
    uint32_t bad_inline;    /* inline sites dropped, annotations or inlinee lines cut short, a bad IPI */
    uint32_t publics_added; /* functions that came from the publics */
    bool     truncated;     /* a table hit its cap: some data is missing */

    /* private */
    Arena       _funcs, _lines, _files, _misc;
    PdbInlProc *_iprocs;    /* sorted by (module, sym_off) */
    uint32_t    _niprocs;
    bool        _open;
} Pdb;

/* Open and read a PDB. On failure *p is zeroed and holds nothing. */
PdbError pdb_open(Pdb *p, const char *path);

/* The same over bytes in memory; the caller keeps them alive until this returns (nothing points into
 * them afterwards). */
PdbError pdb_open_mem(Pdb *p, const void *data, size_t size);

void pdb_close(Pdb *p);

/* The GUID and age of the PDB at path, read from its info stream alone (no tables are built): what a
 * search for the PDB an image names compares. PDB_OK, or why the file is not a PDB. */
PdbError pdb_read_key(const char *path, uint8_t guid[16], uint32_t *age);

const char *pdb_error_string(PdbError e);

/* True when the PDB is the one an image names: the GUID and age of its CodeView record. */
bool pdb_matches(const Pdb *p, const uint8_t guid[16], uint32_t age);

/* The function holding rva, or NULL. */
const PdbFunc *pdb_func_find(const Pdb *p, uint32_t rva);

/* The file and line of the row covering rva; false when no row does. */
bool pdb_line_find(const Pdb *p, uint32_t rva, PdbLoc *out);

/* The frames at rva, innermost first, ending with the real function (pdb_func_find's). Returns the
 * number written to out (at most cap); 0 when no function covers rva or cap < 1. The innermost inlined
 * frame is the deepest site with a range holding rva; the frames outside it follow its parent links,
 * each with the line of its own range holding rva (0 if none does). The real function's line is the
 * line table's (pdb_line_find), which in inlined code is the outermost call's line. When the chain is
 * deeper than cap, the innermost cap - 1 frames and the real function are written and *truncated is
 * set (truncated may be NULL). Like dsym_lookup_ex. */
int pdb_lookup(const Pdb *p, uint32_t rva, PdbFrame *out, int cap, bool *truncated);

#endif
