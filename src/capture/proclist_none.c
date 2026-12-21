/* Platforms with no process lister yet (plan 6): the picker shows an empty list. */
#include "capture/proclist.h"

uint32_t proclist_read(ProcEntry *out, uint32_t cap)
{
    (void)out;
    (void)cap;
    return 0;
}
