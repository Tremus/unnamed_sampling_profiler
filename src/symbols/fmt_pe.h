#ifndef FMT_PE_H
#define FMT_PE_H

#include <stdbool.h>
#include <stdint.h>

#include "symbols/image_format.h"
#include "symbols/pdb.h"
#include "symbols/pe.h"

/* For tests (tests/test_fmt_pe.c): the PE format's function list, the PDB's functions first, then the
 * exports and .pdata starts no PDB function starts at. false when out of memory. */
bool pe_build_funcs(const ImgCtx *ctx, ImgTables *t, const Pe *pe, const Pdb *pdb, const char *mname,
                    uint32_t *named);

#endif
