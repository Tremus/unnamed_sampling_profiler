#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "ui/attach_list.h"

static bool contains_nocase(const char *hay, const char *needle)
{
    size_t m = strlen(needle);
    if (m == 0) return true;
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < m && hay[i] && tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == m) return true;
    }
    return false;
}

bool attach_entry_matches(const ProcEntry *e, const char *filter)
{
    if (!filter || !filter[0]) return true;
    char pid[16];
    snprintf(pid, sizeof pid, "%u", (unsigned)e->pid);
    return contains_nocase(e->name, filter) || strstr(pid, filter) != NULL;
}

uint32_t attach_filter(const ProcEntry *list, uint32_t n, const char *filter, uint32_t *out, uint32_t cap)
{
    uint32_t k = 0;
    for (uint32_t i = 0; i < n && k < cap; i++)
        if (attach_entry_matches(&list[i], filter)) out[k++] = i;
    return k;
}
