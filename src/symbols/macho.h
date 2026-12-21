#ifndef SYMBOLS_MACHO_H
#define SYMBOLS_MACHO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/arena.h"

/* Mach-O reader (plan 3.5 first bullet, 5.4 item 8). Our own parser; no dyld,
 * no CoreSymbolication, no <mach-o/...> headers, so it builds on any host.
 *
 * The file is untrusted input. Every offset and size read from it is checked
 * against the slice before it is used; a bad structure makes macho_open fail
 * (header, load commands) or is skipped (one symbol, one stub). Nothing here
 * writes to the file or the mapping.
 *
 * Memory. macho_open read()s the chosen slice into a private heap buffer owned
 * by the MachO (not mmap: a file that shrinks or is rewritten by another
 * process cannot SIGBUS us or change under the parser). macho_open_mem uses
 * the caller's bytes in place. The tables (segments, sections, symbols, stubs,
 * function starts, imports) are pushed into the arena the caller passes; they
 * live until that arena is reset or released. Every `const char *` in a result
 * points into that buffer (string table, load commands, export trie) and is
 * NUL-terminated within it, so it is valid until macho_close. After
 * macho_close the arena tables hold dangling name pointers: copy (intern) the
 * names you keep before closing. One arena may serve several MachO values.
 *
 * Offsets. "Offset" below means offset from the image's header, the value the
 * resolver looks up (symbols.h): address - image_base, where image_base is the
 * vmaddr of the __TEXT segment. Segments and sections keep the raw addresses
 * of the file. Names are the linker's raw strings, with the leading
 * underscore; the resolver strips it. */

/* File types (mach_header_64.filetype). */
#define MACHO_FILE_OBJECT  0x1u
#define MACHO_FILE_EXECUTE 0x2u
#define MACHO_FILE_DYLIB   0x6u
#define MACHO_FILE_BUNDLE  0x8u
#define MACHO_FILE_DSYM    0xAu

/* CPU types (both are 64-bit; 32-bit images are rejected). */
#define MACHO_CPU_X86_64 0x01000007u
#define MACHO_CPU_ARM64  0x0100000Cu
/* The architecture this program was compiled for; 0 on any other. */
#if defined(__aarch64__) || defined(__arm64__)
#define MACHO_CPU_HOST MACHO_CPU_ARM64
#elif defined(__x86_64__) || defined(_M_X64)
#define MACHO_CPU_HOST MACHO_CPU_X86_64
#else
#define MACHO_CPU_HOST 0u
#endif

/* Library ordinals, as the stub and import tables give them. > 0: the n-th
 * library load command (1-based; see MachOLib). */
#define MACHO_ORDINAL_SELF   0   /* this image */
#define MACHO_ORDINAL_MAIN   (-1) /* the main executable */
#define MACHO_ORDINAL_FLAT   (-2) /* flat lookup: every image in load order */
#define MACHO_ORDINAL_WEAK   (-3) /* weak lookup (C++ weak definitions) */

typedef enum {
    MACHO_OK = 0,
    MACHO_ERR_IO,        /* open, stat or read failed */
    MACHO_ERR_TRUNCATED, /* a structure runs past the end of the file */
    MACHO_ERR_FORMAT,    /* not Mach-O, or a field is inconsistent */
    MACHO_ERR_ARCH,      /* fat file without a slice for the architecture;
                            32-bit slices count here too */
    MACHO_ERR_MEMORY     /* the arena could not grow */
} MachOError;

typedef struct {
    char     name[17];  /* NUL-terminated copy of segname */
    uint32_t first_section; /* index into MachO.sects */
    uint32_t section_count;
    uint32_t initprot;
    uint64_t vmaddr, vmsize;
    uint64_t fileoff, filesize;
} MachOSegment;

typedef struct {
    char     name[17];     /* sectname */
    char     segment[17];  /* segname */
    uint32_t offset;       /* file offset in the slice */
    uint32_t flags;        /* type in the low 8 bits (S_SYMBOL_STUBS = 8) */
    uint32_t reserved1, reserved2;
    uint64_t addr, size;
} MachOSection;

/* A dependent library, from LC_LOAD_DYLIB, LC_LOAD_WEAK_DYLIB,
 * LC_REEXPORT_DYLIB, LC_LOAD_UPWARD_DYLIB or LC_LAZY_LOAD_DYLIB, in command
 * order. ordinal = index + 1. */
typedef struct {
    const char *name;     /* install name as written, may be @rpath/... */
    uint32_t    name_len;
    uint32_t    cmd;      /* the load command (MACHO_LC_*) */
    bool        reexport; /* LC_REEXPORT_DYLIB: its exports are ours too */
    bool        weak;
} MachOLib;

#define MACHO_LC_LOAD_DYLIB        0x0Cu
#define MACHO_LC_LOAD_WEAK_DYLIB   0x80000018u
#define MACHO_LC_REEXPORT_DYLIB    0x8000001Fu
#define MACHO_LC_LAZY_LOAD_DYLIB   0x20u
#define MACHO_LC_LOAD_UPWARD_DYLIB 0x80000023u

/* A defined symbol of the symbol table: N_SECT, not a debugging (N_STAB)
 * entry. Undefined imports are not here (see stubs and imports). Sorted by
 * offset, ties by nlist_index (file order). */
typedef struct {
    const char *name;     /* raw, with the leading underscore */
    uint64_t    offset;   /* from the header */
    uint32_t    name_len;
    uint32_t    nlist_index; /* position in the symbol table */
    uint16_t    desc;     /* n_desc */
    uint8_t     type;     /* n_type */
    uint8_t     sect;     /* n_sect, 1-based index into MachO.sects (all segments) */
    uint32_t    is_code;  /* 1 when the symbol's section holds instructions */
} MachOSymbol;

/* One import stub: a slot of a section of type S_SYMBOL_STUBS (__stubs,
 * __auth_stubs), named by the indirect symbol table. Its plan name is
 * "DYLD-STUB$$" + symbol with the underscore removed. Stubs the indirect
 * table does not name (local, absolute) are left out. */
typedef struct {
    const char *symbol;   /* the imported symbol, raw: "_sin" */
    uint32_t    symbol_len;
    int32_t     ordinal;  /* raw library ordinal of the symbol's bind: > 0 a
                             library, or MACHO_ORDINAL_*. From the undefined
                             symbol's n_desc, or FLAT when the image is not
                             two-level. A weak lookup shows only in the
                             chained-fixups imports, which the caller can
                             match by name. */
    uint64_t    offset;   /* of the stub, from the header */
    uint64_t    size;     /* bytes of this stub */
} MachOStub;

/* One entry of the bind information (LC_DYLD_CHAINED_FIXUPS imports table:
 * the binds of an image built for macOS 12 / iOS 15 or later). Images that
 * use the older LC_DYLD_INFO bind opcodes have no entries here; their stubs
 * still carry the ordinal from the symbol table. */
typedef struct {
    const char *name;     /* raw; "" (len 0) when the name offset is damaged:
                             the slot stays so indices match the bind chains */
    uint32_t    name_len;
    int32_t     ordinal;  /* as MachOStub.ordinal; WEAK for a weak lookup */
    bool        weak_import;
} MachOImport;

/* One export-trie terminal. */
#define MACHO_EXPORT_REGULAR     0u
#define MACHO_EXPORT_THREAD_LOCAL 1u
#define MACHO_EXPORT_ABSOLUTE    2u
#define MACHO_EXPORT_FLAG_REEXPORT           0x08u
#define MACHO_EXPORT_FLAG_STUB_AND_RESOLVER  0x10u
typedef struct {
    uint64_t    flags;           /* raw export flags */
    uint32_t    kind;            /* MACHO_EXPORT_* from flags & 3 */
    bool        reexport;        /* flags & REEXPORT: offset is not set */
    bool        has_resolver;    /* STUB_AND_RESOLVER: offset is the stub,
                                    resolver_offset the resolver function */
    uint64_t    offset;          /* from the header (absolute: the value itself) */
    uint64_t    resolver_offset;
    uint64_t    reexport_ordinal;/* library ordinal the symbol is re-exported
                                    from (1-based, MachOLib) */
    const char *reexport_name;   /* its name there; "" when the same name */
    uint32_t    reexport_name_len;
} MachOExport;

typedef struct {
    /* whole file: the caller's bytes for macho_open_mem, NULL for macho_open
     * (only the slice is read) */
    const uint8_t *file;
    size_t         file_size;
    uint8_t       *_owned;       /* heap buffer of the slice (macho_open), freed by macho_close */

    /* the slice picked: a view into file, or into _owned */
    const uint8_t *data;
    size_t         size;
    uint64_t       slice_offset; /* of the slice in the file; 0 when thin */

    uint32_t cputype, cpusubtype, filetype, flags;

    bool    has_uuid;
    uint8_t uuid[16];

    uint64_t image_base;         /* vmaddr of __TEXT; 0 if there is none */

    const char *install_name;    /* LC_ID_DYLIB; NULL for an executable */
    uint32_t    install_name_len;

    MachOSegment *segs;     uint32_t nsegs;
    MachOSection *sects;    uint32_t nsects;   /* all segments, file order */
    MachOLib     *libs;     uint32_t nlibs;
    MachOSymbol  *syms;     uint32_t nsyms;
    MachOStub    *stubs;    uint32_t nstubs;
    MachOImport  *imports;  uint32_t nimports;
    /* Offsets from the header of every function start (LC_FUNCTION_STARTS),
     * ascending. A function ends where the next starts; the last ends at the
     * end of the section that holds it (macho_function_end). */
    uint64_t *func_starts;  uint32_t nfunc_starts;

    /* export trie (LC_DYLD_EXPORTS_TRIE or LC_DYLD_INFO), a view into data */
    const uint8_t *exports; size_t exports_size;

    /* symbol table, for internal use */
    const uint8_t *_symtab; uint32_t _nsymtab;
    const char *_strtab;    uint32_t _strsize;
} MachO;

/* Which slice of a fat file to take, and what a thin file must match. A NULL
 * want means { cputype = MACHO_CPU_HOST, no subtype, no uuid }.
 *
 * cputype: 0 means MACHO_CPU_HOST. Only slices of this cputype are candidates.
 *   A Rosetta x86_64 target on an arm64 host is NOT found by the default:
 *   pass MACHO_CPU_X86_64 explicitly.
 * Among the candidates the best score wins, the first on a tie:
 *   uuid matches the slice's LC_UUID    100
 *   use_subtype and cpusubtype equal    20  (all 32 bits, capability bits too)
 *   use_subtype, low 24 bits equal      10  (e.g. arm64e vs arm64e.x1)
 *   otherwise                            0  (the first slice of the cputype)
 * so the UUID of the image the target loaded (from the capture's image event)
 * beats the subtype, which beats the cputype alone. Fat files carry arm64,
 * arm64e and arm64e.x1 slices side by side, so a caller that knows the UUID
 * or subtype should pass it. A thin file only has to match cputype. */
typedef struct {
    uint32_t       cputype;
    bool           use_subtype;
    uint32_t       cpusubtype;
    const uint8_t *uuid;       /* 16 bytes, or NULL */
} MachOWant;

/* Read path and parse it. On failure *m is zeroed and the error returned;
 * nothing stays allocated. */
MachOError macho_open(MachO *m, const char *path, const MachOWant *want, Arena *arena);

/* Parse bytes already in memory (the caller keeps them alive until
 * macho_close, which does not free them). Same rules as macho_open. */
MachOError macho_open_mem(MachO *m, const void *data, size_t size, const MachOWant *want,
                          Arena *arena);

/* Free the slice buffer. The arena tables are not touched, but their name pointers are dead. */
void macho_close(MachO *m);

const char *macho_error_string(MachOError e);

/* Section holding link address addr, or NULL. */
const MachOSection *macho_section_for_addr(const MachO *m, uint64_t addr);

/* End offset of the function that starts at the offset `start` of
 * func_starts[i], i.e. func_starts[i + 1], or for the last one the end of the
 * section holding it (0 if none). */
uint64_t macho_function_end(const MachO *m, uint32_t i);

/* Look a symbol up in the export trie by raw name ("_memcpy"). False when
 * absent, or when the trie is damaged (every read is bounds-checked and the
 * walk is bounded). */
bool macho_export_find(const MachO *m, const char *name, size_t name_len, MachOExport *out);

/* Visit every export, in trie order. Return false from fn to stop. The name
 * buffer is reused: copy what you keep. Returns false on a damaged trie
 * (entries before the damage were visited), or when a subtree was skipped
 * because a name outgrew the name buffer (1 MiB at most). Names of any
 * ordinary length work. */
typedef bool (*MachOExportFn)(void *user, const char *name, uint32_t name_len,
                              const MachOExport *e);
bool macho_exports_walk(const MachO *m, MachOExportFn fn, void *user);

#endif
