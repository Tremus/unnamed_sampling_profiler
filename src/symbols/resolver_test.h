#ifndef SYMBOLS_RESOLVER_TEST_H
#define SYMBOLS_RESOLVER_TEST_H

#include "symbols/symbols.h"

/* Tests only (tests/test_resolver.c): fn runs on the resolver's worker for
 * each module it reads, after the files are read and before the result is
 * published (the module is still SYM_STATE_READING). A test can record the
 * order of reads, or block in fn to hold a module between its read and its
 * publish (a trim or a path arriving then). NULL removes the hook. s must
 * come from symbols_create. */
void resolver_set_read_hook(Symbols *s, void (*fn)(void *user, SymModule id), void *user);

#endif
