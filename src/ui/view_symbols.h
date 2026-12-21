#ifndef UI_VIEW_SYMBOLS_H
#define UI_VIEW_SYMBOLS_H

#include <stdbool.h>

struct Symbols;

/* Called once by the app after the symbols instance exists: loads the saved
 * search paths (unless screenshot) and registers them with it. */
void view_symbols_init(struct Symbols *symbols, bool screenshot);

#endif
