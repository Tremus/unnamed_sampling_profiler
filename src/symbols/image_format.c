/* The image-format registry and the function-table finish every format shares
 * (image_format.h). */
#include "symbols/image_format.h"

#include <stdlib.h>
#include <string.h>

#include "base/os_file.h"

/* Mach-O is the native format everywhere but Windows, where it is PE. PE is registered on
 * Windows only: the other builds do not compile fmt_pe.c, pe.c and pdb.c into the resolver. */
#ifdef _WIN32
static const ImgFormat *const g_formats[] = { &img_fmt_pe, &img_fmt_macho };
#else
static const ImgFormat *const g_formats[] = { &img_fmt_macho };
#endif
#define NFORMATS ((uint32_t)(sizeof g_formats / sizeof g_formats[0]))
typedef char img_formats_fit[NFORMATS <= IMG_FORMAT_MAX ? 1 : -1]; /* Res.fmt_st */

uint32_t img_format_count(void) { return NFORMATS; }

const ImgFormat *img_format_at(uint32_t i) { return i < NFORMATS ? g_formats[i] : NULL; }

const ImgFormat *img_format_for_kind(uint32_t kind)
{
    if (kind == IMG_ID_NONE) return NULL;
    for (uint32_t i = 0; i < NFORMATS; i++) if (g_formats[i]->id_kind == kind) return g_formats[i];
    return NULL;
}

const ImgFormat *img_format_probe_file(const char *path)
{
    if (!path || !*path) return NULL;
    OsFile f = OS_FILE_INIT;
    if (os_file_open_read(path, OS_OPEN_REGULAR, &f) != OS_OK) return NULL;
    uint8_t head[IMG_PROBE_BYTES];
    size_t got = 0;
    OsError e = os_file_read_at(f, head, sizeof head, 0, &got);
    os_file_close(&f);
    if (e != OS_OK || got == 0) return NULL;
    for (uint32_t i = 0; i < NFORMATS; i++) if (g_formats[i]->probe(head, got)) return g_formats[i];
    return NULL;
}

const ImgFormat *img_format_native(void)
{
#ifdef _WIN32
    return &img_fmt_pe;
#else
    return &img_fmt_macho;
#endif
}

static int func_cmp(const void *x, const void *y)
{
    const ImgFunc *a = x, *b = y;
    if (a->start != b->start) return a->start < b->start ? -1 : 1;
    /* a stub wins over a plain start at the same offset */
    int d = (int)(b->flags & SYM_FRAME_STUB) - (int)(a->flags & SYM_FRAME_STUB);
    if (d) return d;
    /* then the larger size (a known one over 0), then the name: qsort is not stable */
    if (a->size != b->size) return a->size > b->size ? -1 : 1;
    if (a->name && b->name) return strcmp(a->name, b->name);
    return (a->name != NULL) - (b->name != NULL);
}

void img_funcs_finish(ImgTables *t, uint32_t n, ImgSectionEndFn section_end, void *user)
{
    if (n) qsort(t->funcs, n, sizeof *t->funcs, func_cmp);
    /* drop a plain start that a stub (sorted first) already covers; sizes */
    uint32_t k = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (k && t->funcs[k - 1].start == t->funcs[i].start) continue;
        if (k && (t->funcs[k - 1].flags & SYM_FRAME_STUB) && t->funcs[i].start < t->funcs[k - 1].start + t->funcs[k - 1].size)
            continue;
        t->funcs[k++] = t->funcs[i];
    }
    for (uint32_t i = 0; i < k; i++) {
        ImgFunc *f = &t->funcs[i];
        if ((f->flags & SYM_FRAME_STUB) || f->size) continue;
        uint64_t end = i + 1 < k ? t->funcs[i + 1].start : 0;
        if (section_end) {
            uint64_t se = section_end(user, f->start);
            if (se && (!end || se < end)) end = se;
        }
        f->size = end > f->start ? end - f->start : 0;
    }
    t->nfuncs = k;
    t->function_count = k;
}
