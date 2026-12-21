/* Throwaway: print the lifecycle event ids from the SDK's <sys/kdebug.h>.
 * Compare with xnu bsd/kern/trace_codes. cc -o /tmp/kdebug_ids tools/spike/kdebug_ids.c */
#include <stdio.h>
#include <sys/kdebug.h>
#define P(x) printf("%-34s 0x%08x\n", #x, (unsigned)(x))
int main(void)
{
    P(TRACE_DATA_NEWTHREAD); P(TRACE_DATA_EXEC); P(TRACE_DATA_THREAD_TERMINATE);
    P(TRACE_DATA_THREAD_TERMINATE_PID); P(TRACE_STRING_NEWTHREAD); P(TRACE_STRING_EXEC);
    P(TRACE_STRING_PROC_EXIT); P(TRACE_STRING_THREADNAME); P(TRACE_STRING_THREADNAME_PREV);
    P(TRACE_LOST_EVENTS); P(TRACE_PAST_EVENTS); P(TRACE_RETROGRADE_EVENTS);
    P(BSDDBG_CODE(DBG_BSD_PROC, BSD_PROC_EXIT)); P(BSDDBG_CODE(DBG_BSD_PROC, BSD_PROC_EXEC));
    P(BSDDBG_CODE(DBG_BSD_EXCP_SC, 2)); P(BSDDBG_CODE(DBG_BSD_EXCP_SC, 59));
    P(BSDDBG_CODE(DBG_BSD_EXCP_SC, 66)); P(BSDDBG_CODE(DBG_BSD_EXCP_SC, 244));
    return 0;
}
