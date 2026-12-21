#ifndef SESSION_AGG_RESOLVER_H
#define SESSION_AGG_RESOLVER_H

#include "session/session.h"

/* The AggResolver backed by symbols.h (plan 4.7, 4.8): frames through
 * SymbolsOps.lookup, leaf stubs folded through resolve_import with the images
 * the sample's process had mapped at the sample's time, is_system through
 * module_info, name_matches through lookup, leaf_caller through leaf_state
 * (plan 5.4.1).
 *
 * Stub answers are cached per (process, session_map_version(process, time),
 * stub image, func_start) and the cache is dropped when the symbol generation
 * changes. The map version is read before the module list is built, so a list
 * is never cached under a version older than its map.
 *
 * One AggSymResolver per thread that builds results (it keeps a private
 * cache and scratch space, no locks); the Symbols instance and the session
 * may be shared. Never blocks. */
typedef struct AggSymResolver AggSymResolver;

/* NULL when out of memory. sym and s must outlive it. */
AggSymResolver *agg_sym_resolver_create(Symbols *sym, const Session *s);
/* The resolver for agg_*_fold; valid until destroy. */
const AggResolver *agg_sym_resolver(const AggSymResolver *r);
void agg_sym_resolver_destroy(AggSymResolver *r);
/* Calls of SymbolsOps.resolve_import so far (tests: cache hits do not count). */
uint64_t agg_sym_resolver_import_calls(const AggSymResolver *r);

#endif
