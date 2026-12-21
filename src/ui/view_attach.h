#ifndef UI_VIEW_ATTACH_H
#define UI_VIEW_ATTACH_H

#include <stdbool.h>
#include <stdint.h>

/* The attach picker's channel to the app (plan 4.9: views do not hold the
 * helper connection). The app configures it once, sets each frame whether
 * attaching is possible, and takes the user's choice after the frame. */

/* fixed_list: use the synthetic process list (screenshots). filter: initial
 * text of the name filter, or NULL. */
void view_attach_configure(bool fixed_list, const char *filter);
/* Before the views draw: may the user attach now? When not, why is shown next to
 * the disabled button. */
void view_attach_set_enabled(bool enabled, const char *why);
/* After the views draw: true once per click on Attach, with the chosen pid. */
bool view_attach_take_request(uint32_t *pid);

#endif
