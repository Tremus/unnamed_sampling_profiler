#ifndef UI_RATE_LABEL_H
#define UI_RATE_LABEL_H

#include <stddef.h>
#include <stdint.h>

/* The toolbar's sample-rate control: its choices, and the
 * text for a session whose rate in effect is not the one asked. No UI calls here. */

#define UI_RATE_COUNT 6
extern const uint32_t ui_rates[UI_RATE_COUNT];          /* Hz, ascending */
extern const char *const ui_rate_names[UI_RATE_COUNT];  /* "100Hz" ... "10kHz" */

/* The index of hz in ui_rates, or -1. */
int ui_rate_index(uint32_t hz);

/* A label of at most 5 characters (the cycle is no wider than "500Hz"): "8.2k" for 8192,
 * rounded to a tenth of a kHz with the carry ("2.0k" for 1950), "5kHz" for a whole kHz,
 * "750Hz" under 1000. */
void ui_rate_short_label(uint32_t hz, char *buf, size_t cap);

/* True when the rate in effect is to be shown as differing from the one asked: a
 * rate is in effect (nonzero), it differs, and no set-rate reply is outstanding. */
int ui_rate_is_clamped(uint32_t asked, uint32_t in_effect, int set_rate_outstanding);

/* "Asked for 10000Hz; the system's top rate, 8192Hz, was applied" (in effect below
 * asked), else "Asked for ...; the system applied ...". */
void ui_rate_tooltip(uint32_t asked, uint32_t in_effect, char *buf, size_t cap);

#endif
