#ifndef BASE_MODULE_ID_H
#define BASE_MODULE_ID_H

#include <stdint.h>

/* The identity of a module (an image: a binary, a library, the dyld shared
 * cache): up to MODULE_ID_MAX bytes and a kind that says what they are
 * Shared by the event stream
 * (EventModule in capture/events.h), the symbols interface (SymModuleDesc,
 * SymModuleInfo in symbols/symbols.h) and the image formats (ImgId in
 * symbols/image_format.h, whose IMG_ID_* kinds are these values).
 *
 * Wherever an id travels it is three fields: id[MODULE_ID_MAX], id_len and
 * id_kind. Rules:
 *   - MODULE_ID_NONE: the id is unknown; id_len is 0.
 *   - any other kind: id_len is the kind's length below, bytes [id_len,
 *     MODULE_ID_MAX) are zero.
 *   - two ids are equal when kind, length and the id_len bytes are equal; ids
 *     of different kinds never match.
 * A reader treats a kind it does not know, or a length that does not fit the
 * kind, as MODULE_ID_NONE (an unknown id), never as an error.
 *
 * Values are part of the protocol (they cross the helper connection); never
 * renumber. */

#define MODULE_ID_MAX 20u

enum {
    MODULE_ID_NONE         = 0,
    MODULE_ID_MACHO_UUID   = 1, /* 16 bytes: LC_UUID as stored in the file; also a
                                   shared cache's UUID (MODULE_SHARED_CACHE) */
    MODULE_ID_PE           = 2, /* 8 bytes: the COFF header's TimeDateStamp, then the
                                   optional header's SizeOfImage, each a
                                   little-endian u32 (the symbol-server key of a
                                   binary, and what the ETW image event carries) */
    MODULE_ID_ELF_BUILD_ID = 3  /* 1..20 bytes: NT_GNU_BUILD_ID; reserved for Linux */
};

/* True when (kind, len) is a known kind with a length that fits it. */
static inline int module_id_valid(uint32_t kind, uint32_t len)
{
    switch (kind) {
    case MODULE_ID_MACHO_UUID:   return len == 16;
    case MODULE_ID_PE:           return len == 8;
    case MODULE_ID_ELF_BUILD_ID: return len >= 1 && len <= MODULE_ID_MAX;
    default:                     return 0;
    }
}

#endif
