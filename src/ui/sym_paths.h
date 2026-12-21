#ifndef UI_SYM_PATHS_H
#define UI_SYM_PATHS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The dSYM search paths the user chose (plan 3.5, 4.8, 4.9). No CUI types, so
 * tests can use it. A path is untrusted text (typed, or read from a file the
 * user may have edited): it is validated before it reaches the symbols layer
 * or the file, and never passed to a shell. */

#define SYM_PATH_LEN   1024u /* longest path, NUL included */
#define SYM_PATHS_MAX  32u
#define SYM_PATHS_FILE "symbol-paths.txt"

typedef struct SymPathList {
    char     items[SYM_PATHS_MAX][SYM_PATH_LEN];
    uint32_t count;
} SymPathList;

typedef enum {
    SYM_PATH_OK = 0,
    SYM_PATH_EMPTY,      /* nothing but blanks */
    SYM_PATH_TOO_LONG,
    SYM_PATH_RELATIVE,   /* must start with '/' */
    SYM_PATH_CONTROL,    /* control character (newline, tab, NUL, DEL) inside */
    SYM_PATH_DOTS,       /* a "." or ".." component */
    SYM_PATH_ROOT,       /* "/" alone: too broad to search */
    SYM_PATH_DUPLICATE,
    SYM_PATH_FULL        /* SYM_PATHS_MAX reached */
} SymPathStatus;

/* Sentence for a status, for the panel. */
const char *sym_path_status_text(SymPathStatus s);

/* Checks `in` and writes its normal form to out (cap >= SYM_PATH_LEN): outer
 * blanks trimmed, repeated slashes collapsed, trailing slash dropped. Nothing
 * is looked up on disk. Only SYM_PATH_OK writes a usable out. */
SymPathStatus sym_path_normalize(const char *in, char *out, size_t cap);

/* Normalises and appends. */
SymPathStatus sym_paths_add(SymPathList *l, const char *path, char *normalized, size_t cap);
/* Returns false when index is out of range. */
bool sym_paths_remove(SymPathList *l, uint32_t index);

/* Text form: a header line, then one path per line. format returns the length
 * it needs (excluding the NUL) and writes when it fits in cap. parse replaces
 * the list; a bad header gives false and an empty list; a line that fails
 * sym_path_normalize, repeats an earlier one or comes past the maximum is
 * skipped; a path in the file need not be normal (it is normalised). */
size_t sym_paths_format(const SymPathList *l, char *buf, size_t cap);
bool   sym_paths_parse(SymPathList *l, const char *text);

/* Where a module's names come from, for the module table: a SymSource value
 * (symbols.h) as words, or the state ("Queued", "Reading") while the module has
 * not been read. state is a SymModuleState. */
const char *sym_source_text(uint32_t source, uint32_t state);

bool sym_paths_load(SymPathList *l);       /* from the user's config directory */
bool sym_paths_save(const SymPathList *l); /* temporary file and rename there */

#endif
