/* Platform independent part of the process list (plan 3.1): the sort and the
 * fixed synthetic list. proclist_read is in src/capture/<os>/. */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "capture/proclist.h"

int proclist_compare(const void *pa, const void *pb);
int proclist_compare(const void *pa, const void *pb)
{
    const ProcEntry *a = pa, *b = pb;
    const char *x = a->name, *y = b->name;
    for (; *x && *y; x++, y++) {
        int cx = tolower((unsigned char)*x), cy = tolower((unsigned char)*y);
        if (cx != cy) return cx < cy ? -1 : 1;
    }
    if (*x != *y) return *x ? 1 : -1;
    return a->pid < b->pid ? -1 : a->pid > b->pid;
}

uint32_t proclist_fixed(ProcEntry *out, uint32_t cap)
{
    static const struct { uint32_t pid; const char *name; } k[] = {
        { 312, "launchd" }, { 501, "Finder" }, { 644, "Safari" }, { 701, "Terminal" },
        { 733, "zsh" }, { 802, "Code Helper" }, { 803, "Code Helper (Renderer)" },
        { 804, "Code" }, { 951, "node" }, { 977, "python3" }, { 1024, "Console" },
        { 1130, "Xcode" }, { 1177, "cc1" }, { 1201, "ld" }, { 1344, "workbench" },
        { 1402, "Slack" }, { 1455, "Mail" }, { 1500, "Notes" },
    };
    uint32_t n = (uint32_t)(sizeof k / sizeof k[0]);
    if (n > cap) n = cap;
    for (uint32_t i = 0; i < n; i++) {
        out[i].pid = k[i].pid;
        strncpy(out[i].name, k[i].name, PROCLIST_NAME_MAX - 1);
        out[i].name[PROCLIST_NAME_MAX - 1] = 0;
    }
    qsort(out, n, sizeof out[0], proclist_compare);
    return n;
}
