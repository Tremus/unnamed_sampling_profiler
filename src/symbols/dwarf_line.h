#ifndef SYMBOLS_DWARF_LINE_H
#define SYMBOLS_DWARF_LINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/arena.h"

/* DWARF .debug_line (versions 2 to 5, 32 and 64-bit formats) to a table sorted
 * by address (plan 3.3 row Source, 3.5). All input is untrusted: every read is
 * bounds-checked, counts are capped by the bytes left, and a malformed unit is
 * skipped, never trusted. The input is little-endian (every target we support).
 *
 * The section bytes are only read during the call; the table and its strings
 * are in the caller's arena and stay valid until it is reset or released. */

/* DwarfLineRow.flags */
#define DWARF_LINE_IS_STMT        0x01u
#define DWARF_LINE_END_SEQUENCE   0x02u /* addr is one past the last instruction;
                                           file, line and column are as at the end */
#define DWARF_LINE_PROLOGUE_END   0x04u
#define DWARF_LINE_EPILOGUE_BEGIN 0x08u
#define DWARF_LINE_BASIC_BLOCK    0x10u

#define DWARF_LINE_NO_FILE UINT32_MAX

typedef struct {
    uint64_t addr;   /* as in the program, unrelocated (Mach-O: the link-time address) */
    uint32_t file;   /* index into DwarfLineTable.files, or DWARF_LINE_NO_FILE */
    uint32_t line;   /* 0 = unknown */
    uint32_t column; /* 0 = unknown */
    uint32_t flags;
} DwarfLineRow;

typedef struct {
    const DwarfLineRow *rows;      /* sorted by addr; see Sequences */
    size_t              row_count;
    const char *const  *files;     /* NUL-terminated paths; NULL entry = no such file */
    size_t              file_count;
    uint32_t            units;     /* line programs read */
    uint32_t            bad_units; /* line programs skipped or cut short as malformed */
    uint32_t            dropped_seqs;  /* complete sequences dropped: decreasing addresses or overlap */
    uint32_t            paths_dropped; /* files left NULL because the path budget ran out */
} DwarfLineTable;

/* Sequences. Rows are kept per sequence (start to end_sequence). A sequence
 * with no end_sequence is dropped (bad_units counts it). A sequence whose row
 * addresses ever decrease is dropped. The rest are sorted by start address,
 * ties by end address (a zero-length sequence first), then program order; one
 * that starts below the end of the previous kept sequence (an overlap) is
 * dropped whole, so the earlier-sorted, shorter one wins. The table is then
 * non-decreasing in addr and sequences do not overlap. Rows within a sequence
 * and equal addresses keep program order. op_index (VLIW) and discriminator
 * are not stored.
 *
 * Files. Every unit's files are appended to one list, so a row's file is one
 * index for the whole table. Within a unit the index is the DWARF file number
 * (the register value) offset by the unit's first slot: DWARF 5 numbers from 0,
 * DWARF 2-4 from 1 (slot 0 of such a unit is a NULL entry). For the first unit
 * the index therefore equals the file number a line program (and dwarfdump)
 * shows. A path is "<dir>/<name>" unless name is absolute or has no directory;
 * a DWARF 2-4 directory 0 (the compilation directory, in .debug_info) is not
 * prefixed: a relative file there stays relative and the caller (T3c) must
 * apply DW_AT_comp_dir. DWARF 5 directory 0 is an entry like any other.
 * Path text is capped (about 64 times .debug_line plus .debug_line_str, not
 * counting .debug_str) beyond which entries read as NULL (paths_dropped). DW_LNE_define_file is not followed (its files read as
 * DWARF_LINE_NO_FILE).
 *
 * line_str and str are .debug_line_str and .debug_str, needed only for DWARF 5
 * tables whose paths use DW_FORM_line_strp or DW_FORM_strp; may be NULL/0
 * (such paths then become ""). Supported entry-format forms: string, strp,
 * line_strp, udata, data1, data2, data4, data8, data16, block; any other form
 * makes the unit bad and it is skipped.
 *
 * out holds the table (rows, files, strings). scratch is working memory the
 * caller may reset afterwards; it may be the same arena only if the caller does
 * not mind the waste. Returns false only when an arena cannot supply memory
 * (*t is then empty). Malformed input is not an error and returns true: the
 * caller must check bad_units. */
bool dwarf_line_parse(DwarfLineTable *t, Arena *out, Arena *scratch,
                      const uint8_t *line, size_t line_size,
                      const uint8_t *line_str, size_t line_str_size,
                      const uint8_t *str, size_t str_size);

/* The row covering addr: the last row with row.addr <= addr, unless that is
 * an end_sequence row (then addr is in no sequence). NULL when none. When
 * several rows share the row's address, the last of them is returned (so at
 * an address where one sequence ends and the next starts, the next's row).
 * Because sequences do not overlap, the row found belongs to the sequence
 * that contains addr. */
const DwarfLineRow *dwarf_line_lookup(const DwarfLineTable *t, uint64_t addr);

/* Path of a row's file, or NULL. */
const char *dwarf_line_file(const DwarfLineTable *t, uint32_t file);

#endif
