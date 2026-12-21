#ifndef UI_ATTACH_LIST_H
#define UI_ATTACH_LIST_H

#include <stdbool.h>
#include <stdint.h>

#include "capture/proclist.h"

/* The attach picker's name filter (plan 3.1), with no CUI types so tests can
 * use it. */

/* Does the entry pass the filter? Empty filter: yes. Otherwise the text, case
 * insensitive, appears in the name or in the decimal pid. */
bool attach_entry_matches(const ProcEntry *e, const char *filter);

/* Indices of the entries that pass, in order, at most cap. Returns how many. */
uint32_t attach_filter(const ProcEntry *list, uint32_t n, const char *filter, uint32_t *out, uint32_t cap);

#endif
