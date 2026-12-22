#ifndef SYMBOLS_SYMBOLS_H
#define SYMBOLS_SYMBOLS_H

#include <stddef.h>
#include <stdint.h>

#include "base/module_id.h"

/* Symbolication. Turns (module, offset) into function names,
 * source lines and inlined frames, without ever making the caller wait for a
 * file to be read.
 *
 * Images, not mappings. A module here is one image: one binary or dylib,
 * identified by its id (base/module_id.h: a Mach-O UUID, a PE's
 * TimeDateStamp and SizeOfImage), or by its path when the id is unknown. Where it
 * was mapped, in which process and when, is the session's time-aware module
 * map; that map stores the SymModule id it got from
 * add_module. Lookups take the offset from the image's load address (the
 * address of its Mach-O header), offset = address - base, so one image loaded
 * at different bases (ASLR, followed children, later captures) shares one id
 * and one set of tables.
 *
 * The shared cache. A backend may report the dyld shared cache as one region
 * (its base and the cache's UUID, once per process). The session
 * registers that with SYM_DESC_SHARED_CACHE and looks up offsets from the
 * cache base. Once the cache is read, a lookup returns the image inside it
 * that the offset falls in: SymLookup.module is that image's own id, which the
 * resolver registered itself, and image_offset the offset from that image's
 * header. While the cache is pending, module is the cache's id and the
 * fallback reads "<cache name>+0x<offset>". Images of the cache can also be
 * registered and looked up one by one, like any module.
 *
 * Sources, in order of preference: a dSYM whose UUID matches (next to the
 * binary, then the search paths), the binary's own symbol table (for a system
 * library: the shared cache images' own symbol tables, plus a .symbols file or
 * main-file local symbols where the cache has them), then function starts of a stripped binary, named "module+0x<start>".
 * All parsing is our own (Mach-O, DWARF, shared cache).
 *
 * Never blocks. A lookup in a module that has not been read returns
 * SYM_PENDING with the "module+0x1234" text and asks the resolver worker for
 * that module. The worker reads modules in order of demand and publishes each
 * one whole; the generation counter then advances. Callers redraw or rebuild
 * when they see it change.
 *
 * Threads.
 *   create, destroy             : the owner (the UI thread). destroy only
 *                                 while no other thread can call in.
 *   trim                        : the owner, while no thread of any open
 *                                 session calls lookup, function_range or
 *                                 resolve_import (every session's aggregation workers idle
 *                                 or joined, the UI not drawing). add_module,
 *                                 generation, module_count and module_info
 *                                 may run alongside it (ingest threads of
 *                                 sessions still capturing need not pause).
 *   lookup, function_range,
 *   resolve_import,
 *   generation, module_count,
 *   module_info                 : any thread, concurrently (UI thread and
 *                                 aggregation workers). Never wait on I/O or
 *                                 on the worker. For a module already read
 *                                 they take no lock. For a pending one they
 *                                 test an atomic "requested" flag first and
 *                                 take the queue lock (O(1) work) only to
 *                                 queue it or move it to the front.
 *   add_module                  : any thread (the session's ingest); internally
 *                                 serialised, O(1) apart from hashing the key,
 *                                 no I/O.
 *   add_search_path,
 *   remove_search_path          : any thread (the UI thread in practice); no
 *                                 I/O on the caller, the re-reading happens on
 *                                 the worker.
 *   reading files and parsing   : only on the instance's own resolver worker
 *                                 thread(s), started by create. The notify
 *                                 callback runs there.
 *
 * Strings and lifetime. Every const char * returned (names, files, paths,
 * error texts) points into memory the instance owns and stays valid, unchanged,
 * until destroy, even after a re-resolve or a trim drops a module's tables.
 * Strings are NUL-terminated and also carry their length. Strings are
 * interned: within one instance two equal strings have the same pointer, so
 * pointers can be compared and used as keys. The fallback "module+0x1234" text
 * is the exception: it is copied into the caller's SymLookup and lives as long
 * as that struct.
 *
 * One instance lives for the GUI's lifetime and is shared by every session, so
 * a module seen again (same id) is not read again; ids and strings stay
 * valid across a session clear (and a trim). Memory: ids, module records and interned
 * strings are kept until destroy (strings are deduplicated, so rebuilds of the
 * same app add little); tables, the bulk, are dropped by trim for modules no
 * live session uses. Everything lives in arenas.
 *
 * The structs below are in-process only, never written to the socket or to a
 * file, so they have no fixed layout (they hold pointers). */

typedef struct Symbols Symbols;

/* 1..module_count, dense, in registration order; never reused. 0 = none. */
typedef uint32_t SymModule;

#define SYM_INLINE_MAX 32u  /* frames one lookup returns: inlined chain + function */
#define SYM_TEXT_MAX   128u /* fallback text buffer, NUL included */

typedef enum {
    SYM_RESOLVED = 0,  /* frames[] filled (count >= 1) */
    SYM_PENDING  = 1,  /* module not read yet; read requested; fallback filled */
    SYM_NO_FUNC  = 2,  /* module read (or unreadable, or never readable); no
                          function covers this offset. Final until the search
                          paths change or the module is trimmed. */
    SYM_INVALID  = -1  /* unknown module id */
} SymStatus;

/* ------------------------------------------------------------ registering */

/* SymModuleDescFlags. 0x0001 was SYM_DESC_UUID_KNOWN; an id is now known when
 * id_kind is not MODULE_ID_NONE. */
#define SYM_DESC_SHARED_CACHE 0x0002u /* the whole dyld shared cache: base is the
                                         cache's first mapping, id the cache's UUID */

/* One image (or the shared cache) as the event stream gives it (EventModule,
 * events.h). All pointers are only read during the call.
 *
 * Identity. id, id_len and id_kind follow base/module_id.h, copied from
 * EventModule: MODULE_ID_MACHO_UUID (LC_UUID) on macOS, MODULE_ID_PE
 * (TimeDateStamp, SizeOfImage) on Windows. An unknown kind, or a length that
 * does not fit the kind, counts as no id. The kind also picks the image format
 * that reads the module (image_format.h); without an id the file's first
 * bytes do.
 *
 * Keys. With an id: (kind, id) (a cache UUID and an image UUID never match
 * each other). Path only: (path, epoch). The session passes a number unique to the
 * capture as epoch, so a path-only module is shared within one capture but
 * read again in the next, and a rebuilt file is never answered from an older
 * build's tables. The id found on a path-only module's first read is
 * pinned: every later read of it (after a search-path change or a trim) checks
 * the file's id and, on a mismatch, does not read it, sets
 * SYM_MODULE_FILE_CHANGED; its source is then debug information (a dSYM)
 * matching the pinned id if one is found, else SYM_SOURCE_NONE.
 *
 * Neither id nor path: a new id every time, never read, state
 * SYM_STATE_DONE, source SYM_SOURCE_NONE (every lookup SYM_NO_FUNC). */
typedef struct {
    const char *path;     /* not NUL-terminated; path_len bytes */
    uint32_t    path_len; /* 0 when unknown */
    uint32_t    flags;    /* SymModuleDescFlags */
    uint8_t     id[MODULE_ID_MAX]; /* id_len bytes used */
    uint32_t    id_kind;  /* MODULE_ID_*; MODULE_ID_NONE when unknown */
    uint32_t    id_len;   /* 0..MODULE_ID_MAX */
    uint64_t    size;     /* bytes mapped from the header; 0 = unknown */
    uint32_t    epoch;    /* used only when the id is unknown */
    uint32_t    reserved;
} SymModuleDesc;

/* ------------------------------------------------------------- looking up */

/* SymLookupFlags */
#define SYM_LOOKUP_RETURN_ADDRESS 0x0001u /* offset is a return address (every
                                             frame but the leaf, and the link
                                             register): look up offset - 1 so
                                             the call, not the next instruction,
                                             is found. With offset 0 there is no
                                             call before it: SYM_NO_FUNC. */

/* SymFrameFlags */
#define SYM_FRAME_INLINED   0x0001u /* an inlined call; not the function the code is in */
#define SYM_FRAME_SYNTHETIC 0x0002u /* no name known: name is "module+0x<func_start>" */
#define SYM_FRAME_STUB      0x0004u /* an import stub; name is "DYLD-STUB$$<symbol>",
                                       stub_target is <symbol>, stub_library its
                                       library; see resolve_import */
#define SYM_FRAME_HAS_LINE  0x0008u /* file and line are set */

/* Names. Every name is in one form, the linker's: a real function's name is
 * its symbol-table name (the dSYM's when there is a dSYM) with the Mach-O
 * leading underscore removed, not demangled. An inlined frame takes
 * DW_AT_linkage_name, which is that same string, and DW_AT_name only when it
 * has no linkage name (C). So a C++ function has the same name inlined and
 * not, and name search finds both.
 *
 * Identity, for aggregation. A real function is (module, func_start); that
 * stays stable when a dSYM replaces a symbol table. An inlined function is
 * (module, name, decl_file, decl_line), so two static inline functions with
 * one name in different files stay apart.
 *
 * Stubs. A stub ends in a jump, never a call, so it only ever appears as the
 * leaf of a stack. A lookup gives only what the stub's own image says: the
 * imported symbol (stub_target) and the library it binds to (stub_library,
 * the install name as written in the image's load command). Which image that
 * is depends on the process and the time (two builds of one framework, two
 * shared caches, a child with its own copy), so the instance never decides it
 * alone: the caller passes the images mapped in the sample's own process at
 * the sample's time to resolve_import, which matches install names among
 * them only. See resolve_import for the folding rule.
 *
 * A bind does not always name a library. Its library number may instead mean
 * the image itself (0), the main executable (-1), a flat lookup (-2) or a weak
 * lookup (-3, C++ weak definitions); stub_library_kind says which, and
 * stub_library is then "" (never NULL for a stub). */
typedef enum {
    SYM_LIB_NAMED = 0, /* stub_library is an install name */
    SYM_LIB_SELF  = 1, /* the stub's own image (library number 0) */
    SYM_LIB_MAIN  = 2, /* the process's main executable (-1) */
    SYM_LIB_FLAT  = 3  /* flat (-2) or weak (-3) lookup: every image, in load order */
} SymLibraryKind;

typedef struct {
    const char *name;         /* never NULL when the lookup is SYM_RESOLVED */
    const char *stub_target;  /* SYM_FRAME_STUB only: the imported symbol, else NULL */
    const char *stub_library; /* SYM_FRAME_STUB only: its library's install name
                                 (may be @rpath/...) for SYM_LIB_NAMED, else "";
                                 NULL when not a stub */
    const char *file;         /* source file of line, or NULL */
    const char *decl_file;    /* file the function is declared in, or NULL */
    uint32_t    name_len;
    uint32_t    stub_target_len;
    uint32_t    stub_library_len;
    uint32_t    file_len;
    uint32_t    decl_file_len;
    uint32_t    line;        /* 0 = unknown */
    uint32_t    column;      /* 0 = unknown */
    uint32_t    decl_line;   /* 0 = unknown */
    uint32_t    flags;       /* SymFrameFlags */
    uint32_t    stub_library_kind; /* SymLibraryKind; SYM_FRAME_STUB only, else 0 */
    uint64_t    func_start;  /* offset, from SymLookup.module's header, of the
                                function the code is in (the same for every
                                frame of one lookup) */
    uint64_t    func_size;   /* 0 = unknown (last function of function starts) */
} SymFrame;

/* The result of one lookup, filled by the call; owned by the caller.
 *
 * frames[] is innermost first, like a stack: frames[0] is the code at the
 * address (an inlined function when there is inlining), each next frame is the
 * function that inlined the one before, and frames[count - 1] is the real
 * function, never SYM_FRAME_INLINED. With the inlined-frames toggle off a view
 * uses frames[count - 1] only.
 *
 * Lines: frames[0].line is the line at the address; frames[i].line for i > 0 is
 * the call site, in frames[i], of the inlined frames[i - 1]. So the real
 * function's line is always a line of its own body.
 *
 * Deeper inlining than SYM_INLINE_MAX keeps the innermost SYM_INLINE_MAX - 1
 * frames and the real function, and sets truncated. */
typedef struct {
    SymModule   asked;       /* the module asked for */
    SymModule   module;      /* the image answered for: asked, or for a shared
                                cache once read, the image inside it */
    uint32_t    count;       /* frames used; 0 unless SYM_RESOLVED */
    uint32_t    truncated;   /* 1 if inlined frames were dropped */
    uint64_t    offset;      /* as asked (before any return-address adjustment) */
    uint64_t    image_offset; /* offset from module's header; equals offset
                                 unless a shared cache resolved to an image */
    const char *module_name; /* display name of module, stable */
    char        fallback[SYM_TEXT_MAX]; /* always: "<module_name>+0x<image_offset>",
                                           NUL-ended; the name is cut to fit */
    SymFrame    frames[SYM_INLINE_MAX];
} SymLookup;

/* function_range's answer. */
typedef struct {
    SymModule module;   /* as SymLookup.module */
    uint32_t  reserved;
    uint64_t  start;    /* from module's header */
    uint64_t  size;     /* 0 = unknown */
} SymRange;

/* leaf_state's answer: where the caller of a sampled pc is. */
typedef enum {
    SYM_LEAF_UNKNOWN = 0, /* no rule for this address: keep the stack as walked */
    SYM_LEAF_FRAME   = 1, /* the function's frame record is set: the walk's
                             frame 1 is its caller */
    SYM_LEAF_LINK    = 2  /* not set (frameless function, stub, prologue,
                             epilogue): frame 1 is the caller's caller and the
                             caller is only in the link register */
} SymLeafState;

/* --------------------------------------------------------- module status */

typedef enum {
    SYM_STATE_UNREAD  = 0, /* registered, nobody asked yet (or trimmed) */
    SYM_STATE_QUEUED  = 1, /* asked for, waiting for the worker */
    SYM_STATE_READING = 2,
    SYM_STATE_DONE    = 3  /* tables published (possibly empty, see source) */
} SymModuleState;

/* Where a module's names come from. */
typedef enum {
    SYM_SOURCE_NONE            = 0, /* nothing usable: only module+offset */
    SYM_SOURCE_FUNCTION_STARTS = 1, /* stripped: boundaries, names synthetic */
    SYM_SOURCE_SYMBOL_TABLE    = 2, /* the binary's own symbol table */
    SYM_SOURCE_SHARED_CACHE    = 3, /* the shared cache's symbols and local symbols */
    SYM_SOURCE_DSYM            = 4, /* a matching dSYM: names, lines, inlining */
    SYM_SOURCE_PDB             = 5  /* a matching PDB (GUID and age): names, lines, inlining */
} SymSource;

/* SymModuleFlags */
#define SYM_MODULE_SYSTEM       0x0001u /* a system library: in the shared cache, or
                                           under /System or /usr/lib */
#define SYM_MODULE_SHARED_CACHE 0x0002u /* an image inside the dyld shared cache */
#define SYM_MODULE_HAS_LINES    0x0004u /* line information present */
#define SYM_MODULE_HAS_INLINE   0x0008u /* inlined-call information present */
#define SYM_MODULE_ID_KNOWN     0x0010u /* id_kind is not MODULE_ID_NONE */
#define SYM_MODULE_FILE_CHANGED 0x0020u /* file at path has another id than the one
                                           registered, or than the one pinned on a
                                           path-only module's first read (rebuilt
                                           since), so the file was not read; a
                                           dSYM may still match */
#define SYM_MODULE_CACHE_REGION 0x0040u /* the whole shared cache (SYM_DESC_SHARED_CACHE) */

typedef struct {
    const char *name;       /* display name: basename of path, else the first 8
                               hex digits of the id, else "?"; may change once
                               the worker learns the path (generation advances) */
    const char *path;       /* "" when unknown */
    const char *debug_path; /* dSYM file used, or "" */
    const char *error;      /* why the preferred source was not used, or "" */
    const char *install_name; /* LC_ID_DYLIB once read; "" for an executable,
                                 a cache region, or not read yet */
    uint32_t    name_len;
    uint32_t    path_len;
    uint32_t    debug_path_len;
    uint32_t    error_len;
    uint8_t     id[MODULE_ID_MAX]; /* as registered (a pinned id is the worker's) */
    uint32_t    id_kind;    /* MODULE_ID_*; MODULE_ID_NONE when unknown */
    uint32_t    id_len;
    uint64_t    size;       /* as registered (or from the cache); 0 = unknown */
    SymModule   container;  /* the cache region an image was found in, or 0 */
    uint32_t    state;      /* SymModuleState */
    uint32_t    source;     /* SymSource */
    uint32_t    flags;      /* SymModuleFlags */
    uint32_t    function_count;
    uint32_t    install_name_len;
} SymModuleInfo;

/* ------------------------------------------------------------ the instance */

/* Called on a resolver worker after each publish, so an idle UI can wake and
 * redraw. Must be quick, must not call back into the instance, and must never
 * wait on the thread that calls destroy (or on a lock it may hold): destroy
 * joins the worker, so such a wait deadlocks. Posting an event or writing to a
 * pipe is fine. */
typedef void (*SymNotifyFn)(void *user);

typedef struct {
    /* Register an image or a shared cache, or find the one already registered
     * under the same key (see SymModuleDesc). A known path given for an id
     * first registered without one is recorded. Does not start a read: the
     * first lookup does. Returns 0 only when out of memory. */
    SymModule (*add_module)(Symbols *s, const SymModuleDesc *desc);

    /* Name, line and inlined frames of module + offset. Fills *out in every
     * case (fallback text included). SYM_PENDING queues the module for the
     * worker, ahead of modules asked for less recently. flags: SymLookupFlags. */
    SymStatus (*lookup)(Symbols *s, SymModule m, uint64_t offset, uint32_t flags,
                        SymLookup *out);

    /* Start and size of the function containing offset, from whichever source
     * the module has (function starts for a stripped binary). Same flags,
     * status and queueing as lookup; *out is set only on SYM_RESOLVED. */
    SymStatus (*function_range)(Symbols *s, SymModule m, uint64_t offset, uint32_t flags,
                                SymRange *out);

    /* Where an imported symbol lands in one process. images[0..image_count)
     * are the modules mapped in the sample's own process at the sample's time
     * (from the session's module map; a shared cache region stands for every
     * image inside it, in the cache's own order). The list must be in load
     * order, as dyld's state.loaded holds them (main is not guaranteed first): flat lookups and
     * duplicates depend on it. from is the stub's image (SymLookup.module of
     * the stub's lookup); kind, library and symbol are the stub frame's
     * stub_library_kind, stub_library and stub_target. Where the symbol is
     * looked for first:
     *   SYM_LIB_NAMED  the image in the list whose install name (LC_ID_DYLIB)
     *                  equals library; if two do, the first in list order.
     *   SYM_LIB_SELF   from itself.
     *   SYM_LIB_MAIN   the first image in the list that is an executable
     *                  (MH_EXECUTE).
     *   SYM_LIB_FLAT   every image in list order; the first that exports the
     *                  symbol wins.
     * Then re-exports are followed (export information and LC_REEXPORT_DYLIB,
     * matched by install name the same way among the same images, at most 8
     * deep): memcpy may end in _platform_memmove of another library. *out is
     * the real function: its image's id and start, set only on SYM_RESOLVED.
     *   SYM_PENDING  an image needed to decide is not read yet; queued.
     *   SYM_NO_FUNC  no image matches, or the symbol is not exported, or the
     *                re-export chain is broken or too deep.
     *   SYM_INVALID  a caller error only: a bad id in images or from, an
     *                unknown kind, symbol NULL, library NULL, or library empty
     *                with SYM_LIB_NAMED.
     * Never chooses an image outside the list (SYM_LIB_SELF aside), so
     * sessions, processes and builds never mix. Same threads and queueing rules
     * as lookup.
     *
     * Folding a leaf stub: key it as (out->module, out->start), the
     * target function's own row. On anything but SYM_RESOLVED the stub keeps
     * its own identity (module, func_start) and its "DYLD-STUB$$<symbol>"
     * name; rows are never merged by name. The answer may change when the
     * generation advances (a needed image gets read), and callers rebuild on
     * that as for lookup.
     *
     * Cost: each call scans the list. Callers cache answers per
     * (process, module-map version, stub image and func_start) and drop the
     * cache when the generation advances, rather than call this per sample.
     * The resolver may read each image's LC_ID_DYLIB and file type
     * ahead of its full tables, since matching needs only those. */
    SymStatus (*resolve_import)(Symbols *s, const SymModule *images, uint32_t image_count,
                                SymModule from, uint32_t kind, const char *library,
                                const char *symbol, SymRange *out);

    /* Advances (never goes back, never wraps in practice) after each module
     * publish, display-name change, search-path change or trim. Reading it is
     * an acquire: lookups made after reading value g see every result
     * published before g. A caller that remembers g at the start of a rebuild
     * and sees a different value at the end knows some answers may have
     * changed. A module's tables change all at once: a lookup sees the old
     * tables or the new, never a mix. */
    uint64_t (*generation)(const Symbols *s);

    /* Grows as modules are registered, by the session or by the resolver
     * (images found in a shared cache). */
    uint32_t (*module_count)(const Symbols *s);

    /* Snapshot of one module; strings stable as above. False for a bad id. */
    int (*module_info)(const Symbols *s, SymModule m, SymModuleInfo *out);

    /* A directory (searched for *.dSYM bundles) or a .dSYM bundle itself.
     * Copied. Re-resolves, on the worker, every module without a dSYM that is
     * not in the shared cache (system images have no dSYMs; the cache is not
     * parsed again). The worker indexes the path's dSYMs by UUID and matches
     * them against modules' UUIDs, reading only modules that gain a dSYM; the
     * others keep their tables. A re-read module answers from its current
     * tables until the new ones are published. 1 if added, 0 if already
     * present or out of memory. There is no getter: the caller keeps and
     * persists its own list. */
    int (*add_search_path)(Symbols *s, const char *path);

    /* Removes an equal path. Modules whose dSYM came from it are re-resolved
     * the same way. 1 if removed, 0 if absent. */
    int (*remove_search_path)(Symbols *s, const char *path);

    /* Drop the tables of every module not in keep[0..keep_count) (the modules
     * of the sessions still open; a shared cache region keeps its images), and
     * tables superseded by a re-resolve. Ids, module records and strings stay;
     * dropped modules go back to SYM_STATE_UNREAD and are read again if asked.
     * Queued ones leave the queue. A module in SYM_STATE_READING that is not
     * kept is marked; the worker checks the mark before it publishes and drops
     * the result (strings interned meanwhile stay), so nothing of it appears.
     * Advances the generation, so every open session regroups after a clear.
     * Owner thread only; see "Threads" for what may run alongside. */
    void (*trim)(Symbols *s, const SymModule *keep, uint32_t keep_count);

    /* Stop the workers (a read in progress is abandoned at its next check),
     * free everything. Every pointer handed out becomes invalid. */
    void (*destroy)(Symbols *s);

    /* Whether the caller of a leaf (a sampled pc, not a return address) at
     * module + offset is only in the link register
     * (docs/research/leaf-unwind.md). *state is a SymLeafState, set in every
     * case (SYM_LEAF_UNKNOWN unless SYM_RESOLVED). Built from the image's own
     * unwind information and code when the module is read, so it answers
     * from memory like lookup: same threads, status and queueing rules
     * (SYM_PENDING queues the module; the generation advances when it is
     * read). A shared cache region answers for the image inside it. The
     * answer does not look at the sample's link register: the caller still
     * requires lr != 0, lr != the walk's frame 1 and lr outside the leaf's own
     * function. NULL in implementations without unwind information: never
     * splice. */
    SymStatus (*leaf_state)(Symbols *s, SymModule m, uint64_t offset, uint32_t *state);
} SymbolsOps;

/* Every implementation's state starts with this. Callers use s->ops->fn(s, ...).
 * Tests provide a fake one over a synthetic module table. */
struct Symbols {
    const SymbolsOps *ops;
};

/* The real resolver (src/symbols/resolver.c). notify may be NULL. NULL when
 * the worker thread or the first arena cannot be created. */
Symbols *symbols_create(SymNotifyFn notify, void *user);

#endif
