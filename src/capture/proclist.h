#ifndef CAPTURE_PROCLIST_H
#define CAPTURE_PROCLIST_H

#include <stdint.h>

/* The processes the attach picker offers (plan 3.1, Attach). The list comes
 * from the platform's backend directory (src/capture/<os>/proclist_<os>.c),
 * so nothing above the backend sees an OS type. Unprivileged: names and ids
 * of the invoking user's own processes only, which are the only ones the
 * helper will attach to (plan 4.6, "Belongs"). */

#define PROCLIST_NAME_MAX 64u

typedef struct {
    uint32_t pid;
    char     name[PROCLIST_NAME_MAX]; /* executable name, NUL-terminated, never empty */
} ProcEntry;

/* The invoking user's processes except this one, at most cap, sorted by name
 * (case-insensitive) then pid. Returns the count; 0 when the platform cannot
 * list them. One OS call per process: call it once a second at most. */
uint32_t proclist_read(ProcEntry *out, uint32_t cap);

/* A fixed synthetic list for screenshots and tests (the same on every run). */
uint32_t proclist_fixed(ProcEntry *out, uint32_t cap);

#endif
