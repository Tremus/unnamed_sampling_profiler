/* prof-symcheck: prints what the resolver returns for addresses in a binary.
 *
 *   prof-symcheck [-l LOAD] [-r] BINARY ADDR...
 *
 * ADDR is hex, an address as `nm` shows it (link-time, relative to BINARY's
 * __TEXT) unless -l gives the load address the addresses are relative to.
 * -r treats each address as a return address. Output is shaped like
 * `atos -o BINARY -l LOAD ADDR...`: one line per frame, innermost first,
 * "name (in module) (file:line)"; with no function, "module+0x<offset>".
 * Waits up to 10 s per address for the resolver to read the module. */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "base/arena.h"
#include "symbols/macho.h"
#include "symbols/symbols.h"

static int usage(void)
{
    fprintf(stderr, "usage: prof-symcheck [-l LOAD] [-r] BINARY ADDR...\n");
    return 2;
}

int main(int argc, char **argv)
{
    uint64_t load = 0;
    int have_load = 0;
    uint32_t flags = 0;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (strcmp(argv[i], "-l") == 0 && i + 1 < argc) { load = strtoull(argv[++i], NULL, 16); have_load = 1; }
        else if (strcmp(argv[i], "-r") == 0) flags |= SYM_LOOKUP_RETURN_ADDRESS;
        else return usage();
    }
    if (argc - i < 2) return usage();
    const char *path = argv[i++];

    /* The image base (vmaddr of __TEXT) so nm-style addresses become offsets. */
    uint64_t base = 0;
    Arena a;
    if (!arena_init(&a, (size_t)64 << 20)) { fprintf(stderr, "prof-symcheck: out of memory\n"); return 1; }
    MachO m;
    if (macho_open(&m, path, NULL, &a) != MACHO_OK) {
        fprintf(stderr, "prof-symcheck: cannot read %s\n", path);
        arena_release(&a);
        return 1;
    }
    base = m.image_base;
    macho_close(&m);
    arena_release(&a);
    if (!have_load) load = base;

    Symbols *s = symbols_create(NULL, NULL);
    if (!s) { fprintf(stderr, "prof-symcheck: no resolver\n"); return 1; }
    SymModuleDesc d;
    memset(&d, 0, sizeof d);
    d.path = path;
    d.path_len = (uint32_t)strlen(path);
    d.epoch = 1;
    SymModule mod = s->ops->add_module(s, &d);

    int bad = 0;
    for (; i < argc; i++) {
        uint64_t addr = strtoull(argv[i], NULL, 16);
        uint64_t off = addr - load;
        static SymLookup lk;
        SymStatus st = SYM_PENDING;
        for (int t = 0; t < 10000 && (st = s->ops->lookup(s, mod, off, flags, &lk)) == SYM_PENDING; t++) usleep(1000);
        if (st != SYM_RESOLVED) {
            printf("%s\n", lk.fallback);
            bad++;
            continue;
        }
        for (uint32_t f = 0; f < lk.count; f++) {
            const SymFrame *fr = &lk.frames[f];
            printf("%.*s (in %s)", (int)fr->name_len, fr->name, lk.module_name);
            if (fr->flags & SYM_FRAME_HAS_LINE) {
                const char *file = fr->file, *e = fr->file + fr->file_len, *b = e;
                while (b > file && b[-1] != '/') b--;
                printf(" (%.*s:%u)", (int)(e - b), b, fr->line);
            }
            printf("\n");
        }
    }
    s->ops->destroy(s);
    return bad ? 1 : 0;
}
