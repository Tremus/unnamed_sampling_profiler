/* The attach picker's process list on macOS (plan 3.1). libproc only; no root,
 * no task ports. */
#include <libproc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/proc_info.h>
#include <unistd.h>

#include "capture/proclist.h"

int proclist_compare(const void *pa, const void *pb); /* proclist.c */

uint32_t proclist_read(ProcEntry *out, uint32_t cap)
{
    if (cap == 0) return 0;
    /* proc_listallpids counts pids, not bytes, in both its result and (for the
     * query with no buffer) its estimate; grow until the list fits with room over. */
    int room = proc_listallpids(NULL, 0);
    if (room <= 0) return 0;
    room += 64;
    int *pids = NULL;
    int got = 0;
    for (int tries = 0; tries < 8; tries++) {
        free(pids);
        pids = malloc((size_t)room * sizeof *pids);
        if (!pids) return 0;
        got = proc_listallpids(pids, room * (int)sizeof *pids);
        if (got < room) break; /* it all fit */
        room *= 2;
    }
    uint32_t n = 0;
    uid_t me = getuid();
    pid_t self = getpid();
    for (int i = 0; i < got && n < cap; i++) {
        int pid = pids[i];
        struct proc_bsdshortinfo si;
        if (pid <= 0 || pid == self) continue;
        if (proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 0, &si, (int)sizeof si) != (int)sizeof si) continue;
        if (si.pbsi_uid != me || si.pbsi_ruid != me || si.pbsi_svuid != me) continue; /* not attachable */
        if (si.pbsi_status == 5) continue; /* SZOMB (sys/proc.h, kernel only) */
        char name[PROCLIST_NAME_MAX];
        name[0] = 0;
        char path[PROC_PIDPATHINFO_MAXSIZE];
        if (proc_pidpath(pid, path, sizeof path) > 0) {
            const char *slash = strrchr(path, '/');
            snprintf(name, sizeof name, "%s", slash ? slash + 1 : path);
        }
        if (!name[0]) snprintf(name, sizeof name, "%s", si.pbsi_comm);
        if (!name[0]) continue;
        out[n].pid = (uint32_t)pid;
        memcpy(out[n].name, name, sizeof name);
        n++;
    }
    free(pids);
    qsort(out, n, sizeof out[0], proclist_compare);
    return n;
}
