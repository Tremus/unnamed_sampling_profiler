#ifndef SYMBOLS_PE_H
#define SYMBOLS_PE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/arena.h"

/* PE/COFF reader. Our own parser: no windows.h, no DbgHelp, so it
 * builds on any host. Reads PE32 and PE32+ images (exe, dll, sys).
 *
 * The file is untrusted input. Every offset, RVA and count read from it is checked against the file
 * before it is used. A damaged header or section table makes pe_open fail. A damaged export,
 * .pdata or debug directory does not: that table is left empty and its PE_DAMAGED_* bit is set, so a
 * caller can still use the rest. Nothing here writes to the file.
 *
 * Memory. pe_open reads the whole file into a private heap buffer owned by the Pe (not mmap: a file
 * rewritten by another process cannot fault us). pe_open_mem uses the caller's bytes in place. The
 * tables (sections, exports, functions) are pushed into the arena the caller passes and live until that
 * arena is reset or released. Every `const char *` and the GUID/path in a result point into the file
 * buffer and are NUL-terminated within it, valid until pe_close; copy (intern) what you keep before
 * closing. One arena may serve several Pe values.
 *
 * Limits and conventions. At most 96 sections (the loader's limit); more is PE_ERR_FORMAT. Section
 * names of the "/n" form (COFF string table) are not expanded. pe_open_mem expects the file layout
 * (sections at their raw offsets), not a loaded image. pe_rva_ptr maps through SizeOfRawData.
 * A .pdata chain that loops, leaves the image or is unreadable gives the entry owner == begin and sets
 * PE_DAMAGED_PDATA. Table sizes are computed in 64 bits and checked against the file before any
 * allocation, so the arena use is bounded by what a table really holds, not by its claimed count.
 *
 * An RVA is relative to the image base, as in the file and as DbgHelp and the PDB give them. */

#define PE_MACHINE_I386  0x014Cu
#define PE_MACHINE_AMD64 0x8664u
#define PE_MACHINE_ARM64 0xAA64u

/* Pe.damaged bits. */
#define PE_DAMAGED_EXPORTS 0x1u
#define PE_DAMAGED_PDATA   0x2u
#define PE_DAMAGED_DEBUG   0x4u

typedef enum {
    PE_OK = 0,
    PE_ERR_IO,        /* open or read failed */
    PE_ERR_TRUNCATED, /* a header, the section table or a section's data runs past the end of the file */
    PE_ERR_FORMAT,    /* not a PE image, or a field is inconsistent */
    PE_ERR_MEMORY     /* the arena could not grow */
} PeError;

typedef struct {
    char     name[9];       /* NUL-terminated copy of the 8-byte name ("/n" long names are not expanded) */
    uint32_t rva;           /* VirtualAddress */
    uint32_t vsize;         /* VirtualSize */
    uint32_t raw_offset;    /* PointerToRawData */
    uint32_t raw_size;      /* SizeOfRawData */
    uint32_t characteristics;
} PeSection;

/* One export. A symbol exported by ordinal only has name == NULL. A forwarder has no address: rva is 0
 * and forwarder holds the "DLL.Name" or "DLL.#ordinal" string. In ordinal order. */
typedef struct {
    const char *name;       /* NULL when none */
    uint32_t    name_len;
    uint32_t    ordinal;    /* biased: ExportDirectory.Base + index */
    uint32_t    rva;
    const char *forwarder;  /* NULL unless forwarded */
    uint32_t    forwarder_len;
} PeExport;

/* One .pdata RUNTIME_FUNCTION (x64). Sorted by begin. A function with chained unwind info is split in
 * several entries; each entry's owner is the begin of the primary entry the chain ends at, so
 * owner == begin marks a real function start and owner != begin a piece that belongs to the
 * function at owner. */
typedef struct {
    uint32_t begin, end;    /* RVAs, [begin, end) */
    uint32_t unwind;        /* RVA of UNWIND_INFO, as the file has it */
    uint32_t owner;
} PeFunc;

typedef struct {
    const uint8_t *file;    /* the whole file */
    size_t         file_size;
    uint8_t       *_owned;  /* heap buffer of pe_open, freed by pe_close */

    uint32_t machine;       /* PE_MACHINE_* */
    uint32_t characteristics; /* COFF; 0x2000 is a DLL */
    uint32_t timestamp;     /* TimeDateStamp: with size_of_image it names the image to a symbol server */
    uint32_t size_of_image;
    uint32_t size_of_headers;
    uint32_t entry_rva;
    uint64_t image_base;    /* preferred base from the header */
    bool     is_pe32plus;   /* 64-bit optional header */
    uint32_t damaged;       /* PE_DAMAGED_* */

    PeSection *sects;  uint32_t nsects;     /* file order */

    PeExport *exports; uint32_t nexports;
    uint32_t  export_dir_rva, export_dir_size;

    /* .pdata of an AMD64 image; empty for other machines (their tables are not read). */
    PeFunc *funcs;     uint32_t nfuncs;

    /* CodeView RSDS record of the debug directory (first one), if there is one */
    bool     has_codeview;
    uint8_t  guid[16];      /* as stored: the in-memory layout of a Windows GUID */
    uint32_t age;
    const char *pdb_path;   /* as the linker wrote it, often absolute; NUL-terminated in the file */
    uint32_t    pdb_path_len;
} Pe;

PeError pe_open(Pe *p, const char *path, Arena *arena);

/* Parse bytes in memory (the caller keeps them alive until pe_close, which does not free them). */
PeError pe_open_mem(Pe *p, const void *data, size_t size, Arena *arena);

/* Free the file buffer. The arena tables stay but their name pointers are dead. */
void pe_close(Pe *p);

const char *pe_error_string(PeError e);

/* The section holding rva (by its virtual range), or NULL. */
const PeSection *pe_section_for_rva(const Pe *p, uint32_t rva);

/* Pointer to len bytes of the file backing rva, or NULL when any of them lies outside one section's
 * file data (or in the header, below size_of_headers, which maps to the file start). The section's
 * extent is SizeOfRawData, not trimmed to VirtualSize (the bytes are in the file either way). */
const uint8_t *pe_rva_ptr(const Pe *p, uint32_t rva, uint64_t len);

/* The function entry holding rva (primary or chained piece), or NULL. */
const PeFunc *pe_func_find(const Pe *p, uint32_t rva);

/* Export by exact name, or NULL. Linear. */
const PeExport *pe_export_find(const Pe *p, const char *name);

#endif
