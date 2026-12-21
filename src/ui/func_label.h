#ifndef UI_FUNC_LABEL_H
#define UI_FUNC_LABEL_H

#include <stddef.h>

#include "ui/fmt_ns.h"
#include "ui/view.h"

/* Display text for an aggregate function key, shared by the views that list
 * functions. Never blocks: a module that is not read yet, or an address no
 * function covers, gives "module+0x1234" (plan 3.5). Process keys give
 * "name (pid N)". The text is cut to fit cap and NUL ended. */
void view_func_name(const ViewCtx *vc, const AggFuncKey *key, char *buf, size_t cap);

/* The key's module's display name, "" for a process, a truncated marker or a key
 * with no module. */
void view_func_module(const ViewCtx *vc, const AggFuncKey *key, char *buf, size_t cap);

#endif
