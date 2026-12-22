#include "ui/rate_label.h"

#include <stdio.h>

const uint32_t ui_rates[UI_RATE_COUNT] = { 100, 500, 1000, 2000, 5000, 10000 };
const char *const ui_rate_names[UI_RATE_COUNT] = { "100Hz", "500Hz", "1kHz", "2kHz", "5kHz", "10kHz" };

int ui_rate_index(uint32_t hz)
{
    for (int i = 0; i < UI_RATE_COUNT; i++)
        if (ui_rates[i] == hz) return i;
    return -1;
}

void ui_rate_short_label(uint32_t hz, char *buf, size_t cap)
{
    if (hz < 1000) snprintf(buf, cap, "%uHz", (unsigned)hz);
    else if (hz % 1000 == 0) snprintf(buf, cap, "%ukHz", (unsigned)(hz / 1000));
    else {
        unsigned t = (unsigned)((hz + 50) / 100); /* tenths of a kHz, rounded */
        snprintf(buf, cap, "%u.%uk", t / 10, t % 10);
    }
}

int ui_rate_is_clamped(uint32_t asked, uint32_t in_effect, int set_rate_outstanding)
{
    return in_effect != 0 && in_effect != asked && !set_rate_outstanding;
}

void ui_rate_tooltip(uint32_t asked, uint32_t in_effect, char *buf, size_t cap)
{
    if (in_effect < asked)
        snprintf(buf, cap, "Asked for %uHz; the system's top rate, %uHz, was applied", (unsigned)asked, (unsigned)in_effect);
    else
        snprintf(buf, cap, "Asked for %uHz; the system applied %uHz", (unsigned)asked, (unsigned)in_effect);
}
