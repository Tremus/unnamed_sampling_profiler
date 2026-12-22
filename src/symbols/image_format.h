#ifndef SYMBOLS_IMAGE_FORMAT_H
#define SYMBOLS_IMAGE_FORMAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/arena.h"
#include "symbols/symbols.h"

/* Image formats behind the resolver.
 *
 * resolver.c keeps what does not depend on the file format: the module
 * registry, the queue and the worker, interning, publishing, trim, the lookups
 * over ImgTables and import resolution. Everything that opens a file or knows
 * a layout is a format: Mach-O (fmt_macho.c over macho.c, dsym.c,
 * dwarf_line.c, shared_cache.c, unwind.c) and PE (fmt_pe.c over pe.c, pdb.c).
 * Internal to src/symbols: nothing outside it includes this header.
 *
 * Threads. create runs in symbols_create before the worker starts, destroy in
 * the resolver's destroy after the worker is joined, each on that caller's
 * thread. Every other ImgFormat function except is_system_path, leaf_state,
 * export_find and library_match, and every ImgCtx service, runs on the
 * resolver's worker only. A format's private state is therefore touched by one
 * thread at a time and needs no lock. leaf_state, export_find, library_match
 * and ImgDebugOps.lookup run on any thread, concurrently, over tables that
 * were published: they only read, and allocate or intern nothing.
 *
 * Input. Every file is untrusted: a format bounds-checks what it reads and
 * turns damage into an error string or fewer functions, never a crash. */

/* ------------------------------------------------------------- identity */

/* The identity of an image or of its debug information. The kinds of a
 * module id are the MODULE_ID_* values (base/module_id.h), so
 * an ImgId and an EventModule / SymModuleDesc id convert field by field.
 * IMG_ID_PDB is internal: the key a PE's debug information is matched by,
 * never a module's id, and never on the wire. */
enum {
    IMG_ID_NONE           = MODULE_ID_NONE,
    IMG_ID_MACHO_UUID     = MODULE_ID_MACHO_UUID,   /* 16 bytes: LC_UUID */
    IMG_ID_PE             = MODULE_ID_PE,           /* 8 bytes: TimeDateStamp, SizeOfImage (little-endian) */
    IMG_ID_ELF_BUILD_ID   = MODULE_ID_ELF_BUILD_ID, /* up to 20 bytes; reserved for Linux */
    IMG_ID_PDB            = 16  /* 20 bytes: CodeView RSDS GUID (16), age (4) */
};

#define IMG_ID_MAX MODULE_ID_MAX

typedef struct {
    uint32_t kind;              /* IMG_ID_* */
    uint32_t len;               /* bytes used of b; 0 with IMG_ID_NONE */
    uint8_t  b[IMG_ID_MAX];
} ImgId;

static inline bool img_id_equal(const ImgId *a, const ImgId *b)
{
    if (a->kind != b->kind || a->len != b->len) return false;
    for (uint32_t i = 0; i < a->len; i++) if (a->b[i] != b->b[i]) return false;
    return true;
}

/* --------------------------------------------------------- debug info */

#define IMG_MAX_FRAMES 32u      /* frames ImgDebugOps.lookup is asked for, at most */

/* One frame of a debug-info lookup: the DsymFrame contract (dsym.h), in no
 * format's terms. Every string is interned through ImgCtx before the tables
 * are published, so it outlives the debug object. */
typedef struct {
    const char *name;           /* linkage name as the debug info stores it, or NULL */
    const char *file;           /* source file of line, or NULL */
    uint32_t    line;           /* 0 unknown. Innermost frame: the row at the
                                   address. Each outer frame: the call line of
                                   the frame inside it. */
    uint32_t    column;
    const char *decl_file;      /* where the function is declared, or NULL */
    uint32_t    decl_line;
    uint64_t    func_start;     /* real function only: offset from the image header */
    bool        inlined;        /* every frame but the last */
} ImgFrame;

/* A module's debug information (a dSYM, a PDB), opened on the worker when the
 * module is read and owned by its tables. It replaces Tables.dsym: the
 * resolver's lookup asks it first and falls back to ImgTables.funcs. */
typedef struct {
    /* The frames at offset (from the image header, already return-address
     * adjusted), innermost first, ending with the real function; at most cap.
     * 0 when no function with code covers offset. When the chain is deeper
     * than cap, the innermost cap - 1 frames and the real function are
     * written and *truncated is set. Any thread; takes no lock. */
    int  (*lookup)(const void *dbg, uint64_t offset, ImgFrame *out, int cap, bool *truncated);
    /* Release what the object owns (its own arenas). The object itself lives
     * in the tables' arena. Worker or the thread that frees tables. */
    void (*close)(void *dbg);
} ImgDebugOps;

/* ------------------------------------------------------------- tables */

typedef struct {
    uint64_t    start, size;    /* offset from the image header; size 0 = unknown */
    const char *name;           /* interned, never NULL */
    const char *stub_target;    /* SYM_FRAME_STUB only, interned */
    const char *stub_library;   /* SYM_FRAME_STUB only, interned ("" unless SYM_LIB_NAMED) */
    uint32_t    flags;          /* SYM_FRAME_SYNTHETIC, SYM_FRAME_STUB */
    uint32_t    stub_kind;      /* SymLibraryKind */
} ImgFunc;

typedef struct {
    const char *name;           /* interned library name as the image writes it */
    uint32_t    reexport;       /* its exports are re-exported by this image */
} ImgLib;

typedef struct {
    uint64_t    start, size;    /* from the region base; size 0 = unknown */
    SymModule   id;             /* from ImgCtx.add_region_image */
    uint32_t    pad;
    const char *install_name;   /* interned */
} ImgRegionImage;

#define IMG_TABLES_EXECUTABLE 0x0001u /* a main executable (SYM_LIB_MAIN matches it) */

typedef struct ImgFormat ImgFormat;
typedef struct ImgTables ImgTables;

/* A module's tables. The resolver makes them (an arena of its own, every
 * string field set to the interned ""), hands them to one read function of
 * the module's format, then publishes them whole; after that nothing writes
 * them. Fields marked (r) belong to the resolver; the rest the format fills. */
struct ImgTables {
    ImgTables         *next;        /* (r) retired list */
    Arena              arena;       /* (r) everything below is pushed here */
    const ImgFormat   *fmt;         /* (r) the format that read them */

    const ImgDebugOps *debug_ops;   /* NULL: no debug information */
    void              *debug;       /* in arena; debug_ops->close at free */

    ImgFunc           *funcs;    uint32_t nfuncs;   /* sorted by start, no two
                                                       with one start. read_file
                                                       ends with img_funcs_finish;
                                                       read_region_image may fill
                                                       them in order directly
                                                       when its source already
                                                       is (the shared cache) */
    ImgLib            *libs;     uint32_t nlibs;    /* in the image's order */
    const char        *install_name;    /* the name other images import it by; "" none */
    uint32_t           flags;           /* IMG_TABLES_* */
    void              *fmt_data;        /* the format's own, in arena: leaf runs,
                                           exports (read by leaf_state, export_find) */

    ImgRegionImage    *rimgs;    uint32_t nrimgs;   /* a region: its images in its order */
    ImgRegionImage    *rsorted;                     /* (r) the same, sorted by start */

    /* summary, copied into the module at publish */
    uint32_t           source;          /* SymSource */
    uint32_t           mflags;          /* SYM_MODULE_HAS_LINES, _HAS_INLINE, _FILE_CHANGED */
    uint32_t           function_count;
    const char        *debug_path;      /* the debug file used; "" none */
    const char        *error;           /* why a better source was not used; "" none */
    const char        *debug_sp;        /* the search path debug info came from, or NULL */
    const char        *learned_path;    /* a region's file, found when it had no path */
    bool               read_without_path; /* (r) */

    /* identity, kept per module by the resolver */
    ImgId              found_id;        /* the file's identity; the resolver pins it
                                           for a module known by path only */
    ImgId              debug_key;       /* what its debug info is matched by
                                           (Mach-O: the UUID; PE: IMG_ID_PDB);
                                           NONE when none can match */
    const char        *debug_name;      /* interned: the debug file the image
                                           names (PE: the CodeView PDB path as
                                           written), or NULL (Mach-O). Kept per
                                           module with debug_key and passed to
                                           find_debug after a search-path change */
};

/* ------------------------------------------------- resolver services */

/* What the resolver gives a format during a read. Worker only. */
typedef struct ImgCtx ImgCtx;
struct ImgCtx {
    void               *user;
    Arena              *scratch;        /* reset before and after each read; for
                                           whatever must not outlive it */
    const char         *empty;          /* the interned "" */
    const char *const  *paths;          /* the search paths in effect, in order */
    uint32_t            npaths;

    /* An interned copy (NUL-terminated, lives until the instance is
     * destroyed); NULL when out of memory: the read then fails. */
    const char *(*intern)(void *user, const char *s, size_t len);
    /* The interned "module+0x<start>" for a function with no name. */
    const char *(*intern_synthetic)(void *user, const char *module_name, uint64_t start);

    /* The search-path index (index_search_path fills it, find_debug reads
     * it): debug files by key, the first added for a key wins. add returns
     * false when the index is full. find returns the interned file path and
     * the search path it came from, or NULL. */
    bool        (*index_add)(void *user, const ImgId *key, const char *path, const char *sp);
    const char *(*index_find)(void *user, const ImgId *key, const char **sp);

    /* Register an image found inside a region (it becomes a module whose
     * container is the region). id may be NULL or IMG_ID_NONE (a cache image
     * without a UUID): the image is then registered by its path alone, never
     * found again by id. 0 when out of ids or memory. */
    SymModule   (*add_region_image)(void *user, SymModule region, uint32_t index, const char *path,
                                    size_t path_len, const ImgId *id, uint64_t size);
};

/* ---------------------------------------------------------- the format */

/* What read_file is given. */
typedef struct {
    const char  *path;          /* interned; "" unknown */
    const char  *name;          /* display name, for synthetic names */
    const ImgId *expect;        /* registered id, else the pinned found_id; NULL none */
} ImgFileIn;

/* What read_region and read_region_image are given. */
typedef struct {
    SymModule    region;        /* the region's module id */
    const char  *path;          /* the region's path; "" unknown */
    const char  *name;          /* display name of the module read */
    const ImgId *id;            /* the region's id; NULL none */
    uint32_t     index;         /* read_region_image: the image's index in the region */
} ImgRegionIn;

typedef enum {
    IMG_EXPORT_CODE     = 0,    /* offset is in the image */
    IMG_EXPORT_ABSOLUTE = 1,    /* not an address in the image: never a function */
    IMG_EXPORT_REEXPORT = 2     /* defined in another image (Mach-O re-export,
                                   PE forwarder) */
} ImgExportKind;

/* A REEXPORT names its target library directly (Mach-O: the install name of
 * the re-export's library ordinal in libs; PE: the module part of a forwarder
 * "NTDLL.RtlAllocateHeap", as written). The resolver finds that library
 * among the listed images with the format's library_match. Strings point into
 * the tables (interned or fmt_data) and are not NUL-terminated. */
typedef struct {
    uint32_t    kind;           /* ImgExportKind */
    uint32_t    reexport_library_len;
    uint64_t    offset;         /* CODE: from the image header */
    const char *reexport_library; /* REEXPORT: the target library's name */
    const char *reexport_name;  /* REEXPORT: the name there; NULL = the same name */
    uint32_t    reexport_name_len;
} ImgExport;

#define IMG_PROBE_BYTES 64u     /* the head of a file probe looks at */

struct ImgFormat {
    const char *name;           /* "Mach-O", "PE" */
    uint32_t    id_kind;        /* IMG_ID_* of the modules this format reads */
    const char *symbol_prefix;  /* what the export table puts before a C name
                                   ("_" Mach-O, "" PE); resolve_import tries the
                                   symbol with it, then as given */

    /* Private state (caches of open regions and the like), used by the reads
     * on the worker. create runs in symbols_create before the worker starts,
     * destroy after it is joined (see Threads). NULL when out of memory.
     * destroy closes everything create and the reads opened. */
    void *(*create)(void);
    void  (*destroy)(void *st);

    /* Whether this is the format's file, from its first n bytes (n may be
     * less than IMG_PROBE_BYTES for a short file). No I/O. */
    bool  (*probe)(const uint8_t *head, size_t n);

    /* The identity of the file at path and its debug key, from its headers
     * only, of the part read_file would read (Mach-O: the host slice). false
     * when unreadable or not this format. */
    bool  (*read_identity)(void *st, const char *path, ImgId *id, ImgId *debug_key);

    /* Build the tables of an image file: open it (checking its identity
     * against in->expect: on a mismatch set SYM_MODULE_FILE_CHANGED and use
     * only debug info that matches expect), find and open its debug info
     * (find_debug), fill funcs (img_funcs_finish), libs, install_name, flags,
     * fmt_data, debug_ops/debug, source, mflags, debug_path, debug_sp, error,
     * found_id, debug_key and debug_name. A missing or damaged file is not a failure: it
     * gives source SYM_SOURCE_NONE and an error string. false only when out
     * of memory; the resolver then frees the tables. */
    bool  (*read_file)(void *st, const ImgCtx *ctx, const ImgFileIn *in, ImgTables *t);

    /* Find the debug file for an image with this debug key and debug name
     * (ImgTables.debug_name; NULL when the format has none). First beside
     * the binary (binary_path; NULL or "" to skip that) and at debug_name
     * itself (PE: the CodeView path), then in ctx's search paths: index_find,
     * and paths built from a search path and debug_name (PE symbol store:
     * <sp>\<name>.pdb\<GUID><age>\<name>.pdb, name = debug_name's file
     * name). Only a file whose key equals debug_key is returned. On success
     * the path is in out (NUL-terminated) and *sp is the interned search path
     * it came from, or NULL when found outside the search paths. After a
     * search-path change the resolver calls it with binary_path NULL and the
     * module's kept debug_key and debug_name, to learn whether the module
     * would gain debug info; the format then looks only in the search
     * paths. */
    bool  (*find_debug)(void *st, const ImgCtx *ctx, const char *binary_path, const ImgId *debug_key,
                        const char *debug_name, char *out, size_t cap, const char **sp);

    /* Index the debug files under one search path (sp, interned) with
     * ctx->index_add: a directory, or a path that is itself a debug bundle. */
    void  (*index_search_path)(void *st, const ImgCtx *ctx, const char *sp);

    /* Under the platform's system directories (SYM_MODULE_SYSTEM). Any thread. */
    bool  (*is_system_path)(const char *path);

    /* Optional (NULL: SYM_LEAF_UNKNOWN everywhere). The SymLeafState at
     * offset, from t->fmt_data. Any thread. */
    uint32_t (*leaf_state)(const ImgTables *t, uint64_t offset);

    /* Optional (NULL: the format exports nothing resolve_import can find).
     * The export named sym (len bytes, raw: with symbol_prefix) of t. Any
     * thread. */
    bool  (*export_find)(const ImgTables *t, const char *sym, size_t len, ImgExport *out);

    /* Optional (NULL: byte-exact). Whether a library name as an image writes
     * it (a stub's library, a re-export target; len bytes) names the image
     * whose install_name is given. Mach-O: exact. PE: ASCII case-insensitive,
     * with ".dll" appended to a name that has no extension. The resolver uses
     * the format of the image the name was read from. Any thread. */
    bool  (*library_match)(const char *name, size_t len, const char *install_name);

    /* Optional (NULL: the format has no regions; SYM_DESC_SHARED_CACHE
     * modules of its kind get source none). A region is one mapping holding
     * many images (the dyld shared cache). read_region fills rimgs, each
     * registered with ctx->add_region_image, and learned_path; source and
     * error as read_file. read_region_image builds the tables of image
     * in->index of the region, as read_file does for a file. false only when
     * out of memory. */
    bool  (*read_region)(void *st, const ImgCtx *ctx, const ImgRegionIn *in, ImgTables *t);
    bool  (*read_region_image)(void *st, const ImgCtx *ctx, const ImgRegionIn *in, ImgTables *t);
};

/* ------------------------------------------------------- the registry */
/* image_format.c */

/* The formats (fmt_*.c). */
extern const ImgFormat img_fmt_macho;
extern const ImgFormat img_fmt_pe;     /* fmt_pe.c; registered on Windows only */

/* Every registered format, in a fixed order: the resolver keeps one private
 * state per format (create/destroy) and asks each to index a search path. */
#define IMG_FORMAT_MAX 4u
uint32_t         img_format_count(void);
const ImgFormat *img_format_at(uint32_t i);

/* The format of the modules with this id kind, or NULL. */
const ImgFormat *img_format_for_kind(uint32_t kind);

/* The format whose probe accepts the head of the file at path, or NULL (not
 * readable, or no format). Worker only: it reads the file. */
const ImgFormat *img_format_probe_file(const char *path);

/* The platform's own format (Mach-O on macOS, PE on Windows): for a module
 * not yet read whose kind is unknown (is_system_path). Never NULL. */
const ImgFormat *img_format_native(void);

/* Finish the first n funcs as every format needs them: sort by start (a stub
 * before a plain start at the same offset), drop a plain start equal to an
 * earlier one or inside a stub, then give each non-stub function whose size
 * is 0 (unknown) the distance to the next start, capped by
 * section_end(user, start) when given (0 from it: no cap). A size the format
 * set (PE .pdata or PDB, a symbol with a size) is kept. Sets nfuncs and
 * function_count. */
typedef uint64_t (*ImgSectionEndFn)(void *user, uint64_t start);
void img_funcs_finish(ImgTables *t, uint32_t n, ImgSectionEndFn section_end, void *user);

#endif
