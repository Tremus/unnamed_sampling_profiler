#ifndef TOOLS_PROF_REPORT_H
#define TOOLS_PROF_REPORT_H

#include <stdbool.h>
#include <stdio.h>

#include "capture/events.h"

/* prof-dump's report state (one per process) fed with stream events (events.h), and
 * the printed report. Split from prof_dump.c so tests can replay a recorded
 * trace into it. */
void prof_report_event(const RecordHeader *h);
void prof_report_print(FILE *out, double seconds);
bool prof_report_stopped(void);
void prof_report_reset(void);

#endif
