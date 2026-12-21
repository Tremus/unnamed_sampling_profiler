#ifndef SYMBOLS_DSYM_H
#define SYMBOLS_DSYM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/arena.h"
#include "symbols/macho.h"

/* dSYM lookup and DWARF function/inlining tables (plan 3.5 bullets 1 and 4,
 * 4.8). Our own parser; no dwarf library, no <mach-o/...> headers.
 *
 * The file is untrusted input. Every offset, length and count read from it is
 * checked against the section it points into; a damaged unit is skipped and
 * counted, never trusted. Run under ASan/UBSan to see the bounds checks work.
 *
 * Finding. dsym_find looks for a dSYM whose UUID equals the module's, next to
 * the binary and in the user's search paths. A dSYM with another UUID is
 * never returned (DSYM_ERR_MISMATCH tells the caller one was seen). A
 * dsym_open on a file with another UUID fails the same way.
 *
 * Reading. dsym_open reads the DWARF file, builds tables of every function
 * (DW_TAG_subprogram with code) and the inlined subroutines inside them,
 * and the line table of every compile unit (dwarf_line.c), then drops the
 * file: the Dsym owns its tables (private arenas, reserve/commit) and every
 * string it returns, until dsym_close. Names are copied only for functions
 * and inlined subroutines. DWARF 2 to 5, 32 and 64-bit formats, are read.
 * Type units and skeleton/split units are skipped.
 *
 * Addresses. Lookups take an offset from the image's header (address minus
 * the vmaddr of __TEXT, as in symbols.h); the table works in link addresses
 * and adds Dsym.image_base itself. */

typedef enum {
    DSYM_OK = 0,
    DSYM_ERR_NOT_FOUND,  /* dsym_find: no dSYM for the binary */
    DSYM_ERR_MISMATCH,   /* dSYM files were found, none with this UUID */
    DSYM_ERR_IO,         /* open or read failed */
    DSYM_ERR_FORMAT,     /* not a Mach-O dSYM (MH_DSYM) */
    DSYM_ERR_NO_DEBUG,   /* a dSYM without __debug_info */
    DSYM_ERR_MEMORY      /* an arena could not grow, or the file is too big for the tables */
} DsymError;

const char *dsym_error_string(DsymError e);

/* Find the DWARF file of a dSYM for a binary with this UUID (16 bytes).
 * Candidates, in order: "<binary>.dSYM" beside the binary, "<bundle>.dSYM"
 * beside each enclosing bundle directory of the binary (Foo.app,
 * Foo.framework: up to 4 levels), then for each search path: the path itself
 * when it names a ".dSYM" bundle, "<path>/<binary name>.dSYM", and every
 * ".dSYM" bundle in the directory (at most 65536 entries looked at). In a
 * bundle the file named like the binary is tried first, then every other
 * regular file (at most 64). Only the Mach-O header is read to compare UUIDs
 * (thin or fat). On DSYM_OK the path of the DWARF file is in out (NUL
 * terminated). binary_path may be NULL or empty (search paths only). */
DsymError dsym_find(const char *binary_path, const uint8_t uuid[16],
                    const char *const *search_paths, size_t search_count,
                    char *out, size_t out_cap);

/* UUID of the Mach-O at path (thin, or the first slice that has one of a fat
 * file) without reading the whole file: for the resolver's search-path index.
 * DSYM_OK, DSYM_ERR_IO or DSYM_ERR_FORMAT. */
DsymError dsym_file_uuid(const char *path, uint8_t uuid[16]);

/* Every slice's UUID (at most cap, and 32 slices looked at); 0 when the file
 * is unreadable or not Mach-O. For the resolver's index of universal dSYMs. */
int dsym_file_uuids(const char *path, uint8_t (*out)[16], int cap);

#define DSYM_MAX_FRAMES 32

/* One frame of a lookup. */
typedef struct {
    const char *name;       /* DW_AT_linkage_name, else DW_AT_name (through
                               abstract_origin and specification); NULL when
                               DWARF has none. Mach-O linkage names carry no
                               extra underscore: "_Z3foov". C names are plain. */
    const char *file;       /* source file of `line`, joined with the compile
                               directory when relative; NULL when unknown */
    uint32_t    line;       /* 0 = unknown. Innermost frame: the line table's
                               row for the address. Each outer frame: the call
                               line of the frame inside it. */
    uint32_t    column;
    const char *decl_file;  /* where the function is declared, or NULL */
    uint32_t    decl_line;
    uint64_t    func_start; /* real function (inlined == false): offset from
                               the header of the first range of the
                               subprogram; 0 for an inlined frame */
    bool        inlined;
} DsymFrame;

typedef struct DsymNode DsymNode;
typedef struct DsymTop DsymTop;
typedef struct DsymLines DsymLines;

/* A code symbol of the dSYM's own symbol table (dsymutil copies the binary's
 * full table, so a stripped binary's names are here). */
typedef struct {
    uint64_t    offset;     /* from the header, by Dsym.image_base */
    const char *name;       /* raw, with the leading underscore; owned by the Dsym */
    uint32_t    name_len;
    uint32_t    ext;        /* 1 when N_EXT */
} DsymSymbol;

typedef struct {
    uint8_t  uuid[16];
    uint64_t image_base;    /* vmaddr of __TEXT of the dSYM file */

    /* defined symbols in code sections, sorted by offset, ties in table order */
    const DsymSymbol *syms;
    uint32_t          nsyms;

    /* what was read; check these: damaged input is skipped, not an error */
    uint32_t units;         /* compile units read */
    uint32_t bad_units;     /* units skipped or cut short as malformed */
    uint32_t line_tables;   /* distinct line tables parsed */
    uint32_t bad_lines;     /* line tables with bad_units, dropped_seqs or paths_dropped */
    uint32_t functions;     /* subprograms with code */
    uint32_t inlined;       /* inlined subroutines */
    uint64_t line_rows;
    bool     truncated;     /* a table hit its cap (ranges, depth): some data is missing */

    /* private */
    Arena      _nodes, _ranges, _misc;
    DsymNode  *_n;   uint32_t _nn;
    DsymTop   *_top; uint32_t _ntop;
    DsymLines *_lines;
    void      *_r;          /* the ranges, one array in _ranges */
    uint32_t  *_cu_lines;   /* per compile unit: index into _lines or UINT32_MAX */
    uint32_t   _ncu, _nlines;
    bool       _open;
} Dsym;

/* Notes for the resolver (T3f).
 * - want->cputype 0 means the host CPU: a Rosetta x86_64 module's dSYM then
 *   reports DSYM_ERR_MISMATCH. Pass the module's cputype.
 * - image_base is the vmaddr of the segment named __TEXT (a dSYM's __TEXT may
 *   have a nonzero file offset); a file without one is DSYM_ERR_FORMAT.
 * - func_start is the start of the first range of the subprogram, which for a
 *   DW_AT_ranges function need not be its entry point.
 * - A unit whose abbreviation codes do not increase is skipped (bad_units).
 * - C++ names stay mangled (linkage names).
 * - Abbreviation tables are cached across units (the last one); the bytes
 *   actually parsed, counted per pass, are capped at 16 times the section
 *   plus 1 MiB (units past it are bad). One table per unit costs 2x the section.
 * - MachO.image_base (macho.c: __TEXT with fileoff 0) is wrong for a dSYM,
 *   whose __TEXT may start at a nonzero file offset: T3d/T3f must not use it
 *   for dSYMs. Use Dsym.image_base.
 *
 * Open the DWARF file of a dSYM. want is passed to macho_open (fat slice
 * choice); want->uuid is the UUID the dSYM must have: DSYM_ERR_MISMATCH when
 * it differs (NULL want or NULL uuid: no check). On failure *d is zeroed. */
DsymError dsym_open(Dsym *d, const char *dwarf_path, const MachOWant *want);
DsymError dsym_open_mem(Dsym *d, const void *data, size_t size, const MachOWant *want);
void dsym_close(Dsym *d);

/* The frames at offset, innermost first, ending with the real function.
 * Returns the number written to out (at most cap); 0 when no function with
 * code covers the offset. The whole inlining chain is followed; when it is
 * deeper than cap, the innermost cap - 1 frames and the real function are
 * written (the real function's line is still the call site in its own body)
 * and *truncated is set (truncated may be NULL). */
int dsym_lookup_ex(const Dsym *d, uint64_t offset, DsymFrame *out, int cap, bool *truncated);
int dsym_lookup(const Dsym *d, uint64_t offset, DsymFrame *out, int cap);

/* Replace every string dsym_lookup and syms can return (names, source and
 * declaration paths, symbol names) by fn(user, s): the resolver (T3f) points
 * them at its interned copies, which outlive the Dsym. fn returns NULL when
 * out of memory; dsym_map_strings then returns false and the Dsym must be
 * closed. Not thread-safe: run it before the Dsym is shared. */
typedef const char *(*DsymStringFn)(void *user, const char *s);
bool dsym_map_strings(Dsym *d, DsymStringFn fn, void *user);

#endif
