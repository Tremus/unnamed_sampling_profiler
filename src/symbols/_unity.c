#include "dsym.c"
#include "dwarf_line.c"
#include "image_format.c"
#include "fmt_macho.c"
#include "macho.c"
#include "pdb.c"
#include "pe.c"
#include "resolver.c"
#include "shared_cache.c"
#include "unwind.c"

// The PE format is the native one only on Windows (image_format.c).
#ifdef _WIN32
#include "fmt_pe.c"
#endif
