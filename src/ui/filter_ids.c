#include "ui/filter_ids.h"

#include <stdlib.h>
#include <string.h>

#include "session/session.h"

bool filter_ids_has(const uint32_t *sorted, uint32_t n, uint32_t id)
{
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (sorted[mid] < id) lo = mid + 1;
        else hi = mid;
    }
    return lo < n && sorted[lo] == id;
}

uint32_t filter_ids_set(const uint32_t *sorted, uint32_t n, uint32_t id, bool on, uint32_t *out)
{
    uint32_t k = 0;
    bool put = !on;
    for (uint32_t i = 0; i < n; i++) {
        if (sorted[i] == id) continue;
        if (!put && sorted[i] > id) { out[k++] = id; put = true; }
        out[k++] = sorted[i];
    }
    if (!put) out[k++] = id;
    return k;
}

uint32_t filter_ids_prune(const uint32_t *sorted, uint32_t n, uint32_t limit, uint32_t *out)
{
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; i++)
        if (sorted[i] < limit) out[k++] = sorted[i];
    return k;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

uint32_t filter_ids_unique(uint32_t *ids, uint32_t n)
{
    if (n < 2) return n;
    qsort(ids, n, sizeof *ids, cmp_u32);
    uint32_t k = 1;
    for (uint32_t i = 1; i < n; i++)
        if (ids[i] != ids[k - 1]) ids[k++] = ids[i];
    return k;
}

static bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }

const char *filter_search_trim(const char *text, uint32_t *len)
{
    size_t n = strlen(text);
    while (n && is_space(text[n - 1])) n--;
    size_t s = 0;
    while (s < n && is_space(text[s])) s++;
    *len = (uint32_t)(n - s);
    return text + s;
}

int filter_system_mode(uint32_t flags)
{
    if (flags & QUERY_HIDE_SYSTEM) return FILTER_SYS_HIDE;
    if (flags & QUERY_COLLAPSE_SYSTEM) return FILTER_SYS_COLLAPSE;
    return FILTER_SYS_SHOW;
}

uint32_t filter_system_flags(uint32_t flags, int mode)
{
    flags &= ~(QUERY_HIDE_SYSTEM | QUERY_COLLAPSE_SYSTEM);
    if (mode == FILTER_SYS_HIDE) flags |= QUERY_HIDE_SYSTEM;
    else if (mode == FILTER_SYS_COLLAPSE) flags |= QUERY_COLLAPSE_SYSTEM;
    return flags;
}

bool filter_spec_parse(const char *spec, FilterSpec *out)
{
    memset(out, 0, sizeof *out);
    if (!spec || !*spec) return false;
    const char *p = spec;
    while (*p) {
        size_t n = strcspn(p, ",");
        if (n >= 7 && !strncmp(p, "search=", 7)) {
            size_t len = strlen(p + 7);
            if (len == 0 || len >= FILTER_SEARCH_MAX) return false;
            memcpy(out->search, p + 7, len);
            out->has_search = true;
            p += 7 + len;
            break;
        }
        if (n == 11 && !strncmp(p, "hide-system", n)) out->flags |= QUERY_HIDE_SYSTEM;
        else if (n == 15 && !strncmp(p, "collapse-system", n)) out->flags |= QUERY_COLLAPSE_SYSTEM;
        else if (n == 7 && !strncmp(p, "inlined", n)) out->flags |= QUERY_INLINED;
        else return false;
        p += n;
        if (*p == ',') {
            p++;
            if (!*p) return false; /* trailing comma */
        }
    }
    if ((out->flags & QUERY_HIDE_SYSTEM) && (out->flags & QUERY_COLLAPSE_SYSTEM)) return false;
    return true;
}
