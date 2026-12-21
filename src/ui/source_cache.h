#ifndef UI_SOURCE_CACHE_H
#define UI_SOURCE_CACHE_H

#include "ui/source_file.h"

/* Source files for the Source view, read on a worker thread so the UI never
 * waits on the disk (a network mount can stall for seconds). A few files are
 * kept (the last four asked for); a failed read is tried again after two
 * seconds, so a file that appears later is found. Only the UI thread calls
 * these. */

typedef enum {
    SRC_CACHE_LOADING,  /* queued or being read: ask again next frame */
    SRC_CACHE_READY,    /* *file is valid until the next source_cache_get */
    SRC_CACHE_FAILED    /* *status says why */
} SourceCacheState;

SourceCacheState source_cache_get(const char *path, const SourceFile **file, SourceStatus *status);

/* Drops every kept file that is not being read (tests). */
void source_cache_clear(void);

#endif
