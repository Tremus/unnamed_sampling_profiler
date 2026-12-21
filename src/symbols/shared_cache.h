#ifndef SYMBOLS_SHARED_CACHE_H
#define SYMBOLS_SHARED_CACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* dyld shared cache reader (plan 5.4 item 6, docs/research/shared-cache.md).
 * Our own parser, read-only, no root, no task port, no dyld calls. It sits
 * behind symbols.h: the resolver (T3f) owns one SharedCache per cache UUID,
 * registers each image it finds as a SymModule of its own and answers
 * lookups and resolve_import from the functions below.
 *
 * Files. The cache is a main file and its subcaches (names from the main
 * header), plus an optional <main>.symbols. Every file is mmapped PROT_READ,
 * MAP_PRIVATE and the descriptor closed; nothing is read until used. A file
 * that is truncated while mapped can raise SIGBUS (the cache is not rewritten
 * in place by the OS; a replaced cache is a new file, found by UUID).
 * Everything read from the files is untrusted: each offset is checked against
 * its mapping and file before it is followed.
 *
 * Identity. The cache is chosen by the UUID of the module event, never by
 * architecture: shared_cache_find scans candidate directories for a main file
 * whose header UUID matches, and shared_cache_open refuses a file whose UUID
 * differs.
 *
 * Offsets. A lookup takes the offset from the cache base, which is the
 * runtime address minus the base the module event registered (the cache's
 * first mapping at run time); the file's own (unslid) base is
 * shared_cache_base. Image offsets are from the image's header.
 *
 * Names. No local-symbols file exists on current macOS and some images (for
 * example libsystem_m) have no local symbols at all. A function is a function
 * start (LC_FUNCTION_STARTS), or, for an image without any, a code symbol.
 * It is named only by a symbol at exactly its start; otherwise the answer is
 * SHARED_CACHE_UNNAMED and the caller writes "module+0x<func_start>". Never
 * the preceding symbol plus an offset. Among symbols at one address the
 * choice is: exported (N_EXT) first, then a name that is not another one of
 * them plus "l" (sin over sinl), then the lexically smaller; table order never
 * matters. Names are raw (leading underscore kept), NUL-terminated, pointing
 * into the mappings, valid until shared_cache_close.
 *
 * Threads. One thread at a time per SharedCache (the resolver's worker). The
 * tables an image needs are built on first use and live in the cache's own
 * arena until close. */

typedef struct SharedCache SharedCache;

typedef enum {
    SHARED_CACHE_OK = 0,
    SHARED_CACHE_ERR_IO,       /* the main file cannot be opened or mapped */
    SHARED_CACHE_ERR_FORMAT,   /* not a cache, a damaged header, or a subcache
                                  that does not belong to this main file */
    SHARED_CACHE_ERR_UUID,     /* the header UUID is not the one asked for */
    SHARED_CACHE_ERR_MEMORY
} SharedCacheError;

const char *shared_cache_error_string(SharedCacheError e);

/* Candidate directories, NULL-terminated (cryptex OS directory, the older
 * /System/Library/dyld, DriverKit). */
const char *const *shared_cache_default_dirs(void);

/* Find, in dirs (NULL: the defaults), a main cache file (dyld_shared_cache_*,
 * no suffix) whose header UUID is uuid. Writes its path to path (NUL-ended).
 * False when none matches or path is too small. */
bool shared_cache_find(const char *const *dirs, const uint8_t uuid[16], char *path, size_t cap);

/* Map the cache whose main file is path. uuid (16 bytes) or NULL for any.
 * On failure *out is NULL. Missing subcaches are tolerated (their addresses
 * answer SHARED_CACHE_OUTSIDE); a subcache with a UUID other than the main
 * file's entry for it is an error. */
SharedCacheError shared_cache_open(SharedCache **out, const char *path, const uint8_t *uuid);
void shared_cache_close(SharedCache *c);

const uint8_t *shared_cache_uuid(const SharedCache *c); /* 16 bytes */
const char    *shared_cache_name(const SharedCache *c); /* file name of the main file */
uint64_t       shared_cache_base(const SharedCache *c); /* unslid address of offset 0 */
uint64_t       shared_cache_size(const SharedCache *c); /* bytes of address space; 0 unknown */
uint32_t       shared_cache_file_count(const SharedCache *c);   /* files mapped */
bool           shared_cache_has_local_symbols(const SharedCache *c); /* a local-symbols
                                  info was found (main file or .symbols) */

/* The cache's mappings of all files, by address: offset from the cache base,
 * size, executable. Regions the images do not cover (shared stub islands)
 * show up here. False past the last (or for a mapping below the base). */
uint32_t shared_cache_mapping_count(const SharedCache *c);
bool     shared_cache_mapping(const SharedCache *c, uint32_t i, uint64_t *offset, uint64_t *size,
                              bool *executable);

/* ---------------------------------------------------------------- images */

typedef struct {
    const char *path;        /* the cache's path of the image (usually its install name) */
    uint32_t    path_len;
    uint32_t    text_size;   /* bytes of __TEXT; 0 unknown */
    uint64_t    offset;      /* of the image's header, from the cache base */
    uint8_t     uuid[16];
    bool        has_uuid;
} SharedCacheImage;

/* Images, in the cache's own order. */
uint32_t shared_cache_image_count(const SharedCache *c);
bool     shared_cache_image(const SharedCache *c, uint32_t index, SharedCacheImage *out);

/* Index of the image whose path equals name (an install name). The path of an
 * image is its install name on every image but /usr/lib/dyld, which has none. */
bool shared_cache_find_image(const SharedCache *c, const char *name, size_t len, uint32_t *index);

/* What reading an image's header gives (builds its tables on first use).
 * False when the header or load commands are damaged. install_name is NULL
 * when there is no LC_ID_DYLIB. */
typedef struct {
    uint32_t    filetype;       /* mach_header_64.filetype */
    const char *install_name;
    uint32_t    install_name_len;
    uint32_t    function_count;
    uint32_t    symbol_count;   /* named code symbols used (own table plus local info) */
    uint32_t    lib_count;
} SharedCacheImageInfo;
bool shared_cache_image_info(SharedCache *c, uint32_t index, SharedCacheImageInfo *out);

/* Every function of an image, by ascending start, with the start, size and
 * name shared_cache_lookup gives for it (name NULL: UNNAMED). Starts outside
 * the code ranges are left out. fn returns false to stop. False only when the
 * image is unreadable. For the resolver (T3f), which copies the table. */
typedef bool (*SharedCacheFuncFn)(void *user, uint64_t start, uint64_t size, const char *name,
                                  uint32_t name_len);
bool shared_cache_image_functions(SharedCache *c, uint32_t index, SharedCacheFuncFn fn, void *user);

/* Library load command i (0-based, the ordinal minus 1) of an image: install
 * name as written and whether it is LC_REEXPORT_DYLIB. False past the end. */
bool shared_cache_image_lib(SharedCache *c, uint32_t index, uint32_t i, const char **name, uint32_t *len,
                            bool *reexport);

/* The image's __TEXT as mapped (its header at *text, *size readable bytes)
 * and its function starts, offsets from the header, ascending (the same list
 * shared_cache_image_functions walks, before the code-range filter). For the
 * leaf unwind table (unwind.h, T3e). Pointers valid until close. */
bool shared_cache_image_text(SharedCache *c, uint32_t index, const uint8_t **text, uint64_t *size,
                             const uint64_t **starts, uint32_t *nstarts);

/* The image's export trie (in the mapping; *size 0 when it has none). */
bool shared_cache_image_exports(SharedCache *c, uint32_t index, const uint8_t **trie, size_t *size);

/* ---------------------------------------------------------------- lookup */

typedef enum {
    SHARED_CACHE_NAMED   = 0, /* hit.name is the function's symbol */
    SHARED_CACHE_UNNAMED = 1, /* a function, no symbol at its start: "module+0x<func_start>" */
    SHARED_CACHE_NO_FUNC = 2, /* inside an image but in no function (data, padding, before the first start) */
    SHARED_CACHE_OUTSIDE = 3, /* in no image: a stub island or unmapped; "<cache name>+0x<offset>" */
    SHARED_CACHE_BAD     = 4  /* the image's header or tables are unreadable */
} SharedCacheStatus;

typedef struct {
    uint32_t    image;        /* index; valid unless OUTSIDE */
    uint32_t    name_len;
    const char *name;         /* NAMED only, raw */
    uint64_t    image_offset; /* the address's offset from its image header */
    uint64_t    func_start;   /* NAMED and UNNAMED: from the image header */
    uint64_t    func_size;    /* 0 unknown */
} SharedCacheHit;

/* Function containing the cache offset. Fills *hit in every case. */
SharedCacheStatus shared_cache_lookup(SharedCache *c, uint64_t cache_offset, SharedCacheHit *hit);

/* "<cache name>+0x<offset>" (the cache name cut to fit). */
void shared_cache_fallback(const SharedCache *c, uint64_t cache_offset, char *buf, size_t cap);

/* ---------------------------------------------------------------- imports */

/* The library a symbol of an image is imported from, by the undefined
 * symbols of its symbol table (cache images carry no bind information).
 * kind: 0 a library (name, len set; may be @rpath), 1 the image itself,
 * 2 the main executable, 3 flat lookup (also an image that is not two-level).
 * False when the image does not import the symbol. */
bool shared_cache_import(SharedCache *c, uint32_t image, const char *symbol, size_t len,
                         uint32_t *kind, const char **lib, uint32_t *lib_len);

typedef struct {
    uint32_t image;     /* where the symbol is really defined (after re-exports) */
    uint64_t offset;    /* from that image's header */
    bool     absolute;  /* offset is the value itself */
} SharedCacheExport;

typedef enum {
    SHARED_CACHE_EXPORT_OK = 0,
    SHARED_CACHE_EXPORT_NONE,   /* not exported, or a chain that is broken or too deep */
    SHARED_CACHE_EXPORT_BAD     /* an image needed is unreadable */
} SharedCacheExportStatus;

/* Look a raw symbol ("_memcpy") up in image's export trie, following
 * re-exports (symbol re-exports and LC_REEXPORT_DYLIB) among cache images by
 * install name, at most 8 deep. */
SharedCacheExportStatus shared_cache_export(SharedCache *c, uint32_t image, const char *symbol,
                                            size_t len, SharedCacheExport *out);

#endif
