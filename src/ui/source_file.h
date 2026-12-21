#ifndef UI_SOURCE_FILE_H
#define UI_SOURCE_FILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Reading a source file named by debug information (plan 4.9, Source view).
 * The path comes from a binary the user does not control, so it is untrusted:
 * the file is only read, never written; only regular files with a source-like
 * extension are opened; no component of the path may be a symbolic link (the
 * macOS root links /tmp, /var and /etc are mapped to /private first); and the
 * read is bounded in bytes, lines and line length. The text is sanitised so
 * that the drawing code never sees a control character, malformed UTF-8 or a
 * bidirectional override. */

enum {
    SRC_MAX_PATH  = 1024,
    SRC_MAX_BYTES = 4 << 20,    /* longer files are cut here (truncated is set) */
    SRC_MAX_LINES = 100000,     /* further lines are dropped (truncated is set) */
    SRC_MAX_LINE  = 4096        /* a longer line is cut when it is drawn, not here */
};

typedef enum {
    SRC_OK = 0,
    SRC_BAD_PATH,     /* empty, relative, too long, has "..", a control character, or no source extension */
    SRC_NOT_FOUND,
    SRC_DENIED,       /* a symbolic link, not a regular file, or no permission */
    SRC_IO,
    SRC_NO_MEMORY
} SourceStatus;

typedef struct {
    char     *text;      /* sanitised, NUL ended, len bytes */
    uint32_t *starts;    /* lines + 1 offsets; starts[lines] == len */
    uint32_t  len;
    uint32_t  lines;
    bool      truncated;
} SourceFile;

/* Cheap lexical checks only (no file system access). SRC_OK or SRC_BAD_PATH. */
SourceStatus source_path_check(const char *path);

/* Opens and reads; *out is zeroed on failure. */
SourceStatus source_file_read(const char *path, SourceFile *out);
/* Indexes text held in memory (a fixture). Same sanitising and caps. */
SourceStatus source_file_from_memory(const char *text, size_t len, SourceFile *out);
void         source_file_free(SourceFile *f);

/* Line n (1 based) without its line end; false when out of range. */
bool source_file_line(const SourceFile *f, uint32_t n, const char **text, uint32_t *len);

/* A readable sentence for a failed status. */
const char *source_status_text(SourceStatus st);

#endif
