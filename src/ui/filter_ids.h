#ifndef UI_FILTER_IDS_H
#define UI_FILTER_IDS_H

#include <stdbool.h>
#include <stdint.h>

/* The filter bar's pure parts (T4j): sorted id lists, the system-library
 * mode, the search text and the screenshot --filter spec. No CUI, no session. */

/* The query's search copy is limited (the AggLive copy fails over 1 MB), and a
 * name is short: the field holds this many bytes with its NUL. */
#define FILTER_SEARCH_MAX 128

/* Lists are sorted ascending without duplicates (the query's contract). */
bool     filter_ids_has(const uint32_t *sorted, uint32_t n, uint32_t id);
/* Copy sorted[0..n) to out with id present (on) or absent (!on); out holds n + 1.
 * Returns the new count. */
uint32_t filter_ids_set(const uint32_t *sorted, uint32_t n, uint32_t id, bool on, uint32_t *out);
/* Copy only the ids below limit; out holds n. Returns the new count. */
uint32_t filter_ids_prune(const uint32_t *sorted, uint32_t n, uint32_t limit, uint32_t *out);
/* Sort and drop duplicates in place; returns the new count. */
uint32_t filter_ids_unique(uint32_t *ids, uint32_t n);

/* Leading and trailing ASCII whitespace removed from the NUL ended text: the
 * returned pointer is the first kept byte, *len the kept length. */
const char *filter_search_trim(const char *text, uint32_t *len);

enum { FILTER_SYS_SHOW = 0, FILTER_SYS_COLLAPSE = 1, FILTER_SYS_HIDE = 2 };
/* Hide and collapse exclude each other; both bits set reads as hide. */
int      filter_system_mode(uint32_t flags);
uint32_t filter_system_flags(uint32_t flags, int mode);

/* A screenshot's --filter text: comma separated tokens "hide-system",
 * "collapse-system", "inlined", "search=<text>" (the text runs to the end,
 * commas included). */
typedef struct FilterSpec {
    uint32_t flags;                    /* QueryFlags to add */
    bool     has_search;
    char     search[FILTER_SEARCH_MAX];
} FilterSpec;
/* False for an unknown or empty token, both system modes, or a search text that
 * does not fit. *out is zeroed first. */
bool filter_spec_parse(const char *spec, FilterSpec *out);

#endif
