/* Leaf unwind table (src/symbols/unwind.c, docs/research/leaf-unwind.md) on synthetic
 * images: compact modes (regular and compressed pages), the prologue decode,
 * epilogues, DWARF CFI, stubs and x86_64; then the resolver's leaf_state on
 * build/spike_target (its sin stub and a function's prologue) and on the
 * running shared cache (sin's prologue), with no hardcoded addresses. Damaged
 * input must not crash. */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "symbols/macho.h"
#include "symbols/symbols.h"
#include "symbols/unwind.h"

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static int failures;

#define IMG_SIZE   0x5000u
#define VMADDR     0x100000000ull
#define TEXT_OFF   0x1000u
#define TEXT_SIZE  0x700u
#define STUBS_OFF  0x2000u
#define STUBS_SIZE 0x18u
#define UI_OFF     0x3000u
#define EH_OFF     0x4000u

static void w32(uint8_t *b, uint64_t off, uint32_t v) { memcpy(b + off, &v, 4); }
static void w64(uint8_t *b, uint64_t off, uint64_t v) { memcpy(b + off, &v, 8); }
static void w16(uint8_t *b, uint64_t off, uint16_t v) { memcpy(b + off, &v, 2); }

static void section(uint8_t *b, uint64_t at, const char *name, uint64_t off, uint64_t size, uint32_t flags)
{
    memset(b + at, 0, 80);
    memcpy(b + at, name, strlen(name));
    memcpy(b + at + 16, "__TEXT", 6);
    w64(b, at + 32, VMADDR + off);
    w64(b, at + 40, size);
    w32(b, at + 48, (uint32_t)off);
    w32(b, at + 64, flags);
}

/* Mach-O header with one __TEXT segment of four sections. */
static void header(uint8_t *b, uint32_t cputype, uint64_t ui_size, uint64_t eh_size)
{
    w32(b, 0, 0xFEEDFACFu);
    w32(b, 4, cputype);
    w32(b, 12, 2);
    w32(b, 16, 1);
    w32(b, 20, 72 + 4 * 80);
    w32(b, 32, 0x19);
    w32(b, 36, 72 + 4 * 80);
    memcpy(b + 40, "__TEXT", 6);
    w64(b, 56, VMADDR);
    w64(b, 64, IMG_SIZE);
    w64(b, 72, 0);
    w64(b, 80, IMG_SIZE);
    w32(b, 96, 4);
    section(b, 104, "__text", TEXT_OFF, TEXT_SIZE, 0x80000400u);
    section(b, 184, "__stubs", STUBS_OFF, STUBS_SIZE, 0x80000408u);
    section(b, 264, "__unwind_info", UI_OFF, ui_size, 0);
    section(b, 344, "__eh_frame", EH_OFF, eh_size, 0);
}

static void fill_nops(uint8_t *b, uint64_t from, uint64_t to)
{
    for (uint64_t o = from; o < to; o += 4) w32(b, o, 0xD503201Fu);
}

/* Regular second-level page: {func, encoding} pairs; sentinel at end. */
static uint64_t unwind_regular(uint8_t *b, uint64_t at, const uint32_t (*e)[2], uint32_t n, uint32_t end)
{
    w32(b, at, 1);
    w32(b, at + 4, 28); w32(b, at + 8, 0);
    w32(b, at + 12, 28); w32(b, at + 16, 0);
    w32(b, at + 20, 28); w32(b, at + 24, 2);
    w32(b, at + 28, e[0][0]); w32(b, at + 32, 52); w32(b, at + 36, 0);
    w32(b, at + 40, end); w32(b, at + 44, 0); w32(b, at + 48, 0);
    w32(b, at + 52, 2);
    w16(b, at + 56, 8);
    w16(b, at + 58, (uint16_t)n);
    for (uint32_t i = 0; i < n; i++) {
        w32(b, at + 60 + i * 8, e[i][0]);
        w32(b, at + 64 + i * 8, e[i][1]);
    }
    return 60 + n * 8;
}

#define F_FRAMELESS 0x1000u
#define F_MERGED    0x1080u /* no entry of its own: under F_FRAMELESS's (ld merges equal ones) */
#define F_FRAME     0x1100u
#define F_NOENTRY   0x1200u
#define F_LATESETUP 0x1300u
#define F_FARSETUP  0x1400u
#define F_DWARF     0x1500u
#define F_BADDWARF  0x1600u

/* The __eh_frame: one CIE (zR, pcrel) and the FDE of F_DWARF. Returns its
 * size; *fde is the FDE's offset in the section. */
static uint64_t eh_frame(uint8_t *b, uint64_t *fde)
{
    uint64_t p = EH_OFF;
    static const uint8_t cie[] = {
        0, 0, 0, 0,        /* id */
        1,                 /* version */
        'z', 'R', 0,
        4,                 /* code align: advance_loc counts instructions */
        0x78,              /* data align -8 */
        30,                /* return address register */
        1, 0x10,           /* aug data: R = pcrel absptr */
        0x0C, 31, 0,       /* def_cfa sp, 0 */
    };
    w32(b, p, sizeof cie);
    memcpy(b + p + 4, cie, sizeof cie);
    uint64_t cie_at = p;
    p += 4 + sizeof cie;
    *fde = p - EH_OFF;
    static const uint8_t prog[] = {
        0x41,              /* advance 1 instruction */
        0x0E, 16,          /* def_cfa_offset 16 */
        0x9D, 2,           /* x29 at cfa-16 */
        0x9E, 1,           /* x30 at cfa-8 */
        0x41,
        0x0D, 29,          /* def_cfa_register x29 */
        0x0A,              /* remember_state */
        0x44,              /* advance 4 instructions */
        0x0C, 31, 16,      /* def_cfa sp, 16 */
        0xDE, 0xDD,        /* restore x30, x29 */
        0x41,
        0x0B,              /* restore_state: frame again */
        0x41,
        0x0E, 0,           /* def_cfa_offset 0, x30 still saved: CFA is x29-based */
    };
    uint32_t len = 4 + 8 + 8 + 1 + sizeof prog;
    w32(b, p, len);
    w32(b, p + 4, (uint32_t)(p + 4 - cie_at));
    w64(b, p + 8, (uint64_t)F_DWARF - (p + 8)); /* pcrel: relative to the field */
    w64(b, p + 16, 0x100);
    b[p + 24] = 0;
    memcpy(b + p + 25, prog, sizeof prog);
    p += 4 + len;
    w32(b, p, 0); /* terminator */
    return p + 4 - EH_OFF;
}

static void build_arm64(uint8_t *b, UnwindImage *im, uint64_t *starts, uint32_t *nstarts)
{
    memset(b, 0, IMG_SIZE);
    fill_nops(b, TEXT_OFF, TEXT_OFF + TEXT_SIZE);
    /* F_FRAME: stp; mov x29, sp; body; ldp x29, x30, [sp], #16; ret; more body;
     * ldp x29, x30, [sp, #16]; add sp, sp, #32; autibsp; retab */
    w32(b, F_FRAME + 0x00, 0xA9BF7BFDu);
    w32(b, F_FRAME + 0x04, 0x910003FDu);
    w32(b, F_FRAME + 0x20, 0xA8C17BFDu);
    w32(b, F_FRAME + 0x24, 0xD65F03C0u);
    w32(b, F_FRAME + 0x40, 0xA9417BFDu);
    w32(b, F_FRAME + 0x44, 0x910083FFu);
    w32(b, F_FRAME + 0x48, 0xD50323FFu);
    w32(b, F_FRAME + 0x4C, 0xD65F0FFFu);
    /* clang -O2 shape: ldp x29, x30, [sp, #0x20]; ldp x20, x19, [sp, #0x10];
     * ldp x22, x21, [sp], #0x30; ret */
    w32(b, F_FRAME + 0x60, 0xA9427BFDu);
    w32(b, F_FRAME + 0x64, 0xA9414FF4u);
    w32(b, F_FRAME + 0x68, 0xA8C357F6u);
    w32(b, F_FRAME + 0x6C, 0xD65F03C0u);
    /* F_LATESETUP, like libsystem_m's sin: pacibsp; stp; mov x29, sp */
    w32(b, F_LATESETUP + 0x0, 0xD503237Fu);
    w32(b, F_LATESETUP + 0x4, 0xA9BF7BFDu);
    w32(b, F_LATESETUP + 0x8, 0x910003FDu);
    /* F_FARSETUP: FRAME mode, its setup past the 16-instruction window */
    w32(b, F_FARSETUP + 0x60, 0x910003FDu);
    static const uint32_t ents[][2] = {
        { F_FRAMELESS, 0x02001000u }, { F_FRAME, 0x04000000u }, { F_LATESETUP, 0 },
        { F_FARSETUP, 0x04000000u }, { F_DWARF, 0x03000000u }, { F_BADDWARF, 0x03000000u | 0xFFFFu },
    };
    uint64_t ui = unwind_regular(b, UI_OFF, ents, 6, TEXT_OFF + TEXT_SIZE);
    uint64_t fde = 0;
    uint64_t eh = eh_frame(b, &fde);
    /* point F_DWARF's entry at its FDE */
    w32(b, UI_OFF + 60 + 4 * 8 + 4, 0x03000000u | (uint32_t)fde);
    header(b, 0x0100000Cu, ui, eh);
    static const uint64_t st[] = { F_FRAMELESS, F_MERGED, F_FRAME, F_NOENTRY, F_LATESETUP, F_FARSETUP, F_DWARF,
                                   F_BADDWARF };
    memcpy(starts, st, sizeof st);
    *nstarts = 8;
    CHECK(unwind_image_from_header(im, b, IMG_SIZE));
    im->starts = starts;
    im->nstarts = *nstarts;
}

static void test_compact_compressed(void)
{
    uint8_t b[256];
    memset(b, 0, sizeof b);
    /* header: one common encoding (FRAME) at 28; index at 32 */
    w32(b, 0, 1);
    w32(b, 4, 28); w32(b, 8, 1);
    w32(b, 12, 32); w32(b, 16, 0);
    w32(b, 20, 32); w32(b, 24, 2);
    w32(b, 28, 0x04000000u);
    w32(b, 32, 0x1000); w32(b, 36, 56); w32(b, 40, 0);
    w32(b, 44, 0x2000); w32(b, 48, 0); w32(b, 52, 0);
    /* compressed page at 56: entries at +12 (2), page encodings at +20 (1) */
    w32(b, 56, 3);
    w16(b, 60, 12); w16(b, 62, 2); w16(b, 64, 20); w16(b, 66, 1);
    w32(b, 68, 0x000u | (0u << 24));
    w32(b, 72, 0x100u | (1u << 24));
    w32(b, 76, 0x02000000u);
    uint32_t f = 0, e = 0;
    CHECK(unwind_compact_find(b, sizeof b, 0x1050, &f, &e) && f == 0x1000 && e == 0x04000000u);
    CHECK(unwind_compact_find(b, sizeof b, 0x1100, &f, &e) && f == 0x1100 && e == 0x02000000u);
    CHECK(unwind_compact_find(b, sizeof b, 0x1fff, &f, &e) && f == 0x1100);
    CHECK(!unwind_compact_find(b, sizeof b, 0x2000, &f, &e)); /* the sentinel ends it */
    CHECK(!unwind_compact_find(b, sizeof b, 0xfff, &f, &e));
    /* an index into nowhere */
    w32(b, 72, 0x100u | (7u << 24));
    CHECK(!unwind_compact_find(b, sizeof b, 0x1100, &f, &e));
    /* truncated: every prefix is refused or answered, never read past */
    for (uint64_t n = 0; n < 80; n++) unwind_compact_find(b, n, 0x1050, &f, &e);
}

static void test_arm64(void)
{
    static uint8_t b[IMG_SIZE];
    UnwindImage im;
    uint64_t starts[16];
    uint32_t ns;
    build_arm64(b, &im, starts, &ns);
    CHECK(im.cputype == 0x0100000Cu && im.ncode == 2 && im.unwind_size && im.eh_size);
    Arena a;
    CHECK(arena_init(&a, (size_t)1 << 20));
    UnwindTable t;
    CHECK(unwind_build(&im, &a, &t) && t.count > 0);

    CHECK(unwind_state(&t, 0x800) == UNWIND_NONE);                  /* header: no function */
    /* FRAMELESS: the whole function */
    CHECK(unwind_state(&t, F_FRAMELESS) == UNWIND_LINK);
    CHECK(unwind_state(&t, F_FRAMELESS + 0xFC) == UNWIND_LINK);
    /* FRAME: prologue up to and including mov x29, sp */
    CHECK(unwind_state(&t, F_FRAME) == UNWIND_LINK);
    CHECK(unwind_state(&t, F_FRAME + 4) == UNWIND_LINK);
    CHECK(unwind_state(&t, F_FRAME + 8) == UNWIND_FRAME);
    CHECK(unwind_state(&t, F_FRAME + 0x20) == UNWIND_FRAME);        /* the ldp itself: not yet run */
    CHECK(unwind_state(&t, F_FRAME + 0x24) == UNWIND_LINK);         /* ret after ldp */
    CHECK(unwind_state(&t, F_FRAME + 0x28) == UNWIND_FRAME);        /* code after the ret */
    CHECK(unwind_state(&t, F_FRAME + 0x40) == UNWIND_FRAME);
    CHECK(unwind_state(&t, F_FRAME + 0x44) == UNWIND_LINK);         /* add sp */
    CHECK(unwind_state(&t, F_FRAME + 0x48) == UNWIND_LINK);         /* autibsp */
    CHECK(unwind_state(&t, F_FRAME + 0x4C) == UNWIND_LINK);         /* retab */
    CHECK(unwind_state(&t, F_FRAME + 0x50) == UNWIND_FRAME);
    /* signed-offset and pre/post-index ldp of other registers after ldp x29, x30 */
    CHECK(unwind_state(&t, F_FRAME + 0x60) == UNWIND_FRAME);
    CHECK(unwind_state(&t, F_FRAME + 0x64) == UNWIND_LINK);
    CHECK(unwind_state(&t, F_FRAME + 0x68) == UNWIND_LINK);
    CHECK(unwind_state(&t, F_FRAME + 0x6C) == UNWIND_LINK);         /* ret */
    CHECK(unwind_state(&t, F_FRAME + 0x70) == UNWIND_FRAME);
    /* functions without an entry of their own take the covering entry's mode */
    CHECK(unwind_state(&t, F_MERGED) == UNWIND_LINK);               /* under FRAMELESS */
    CHECK(unwind_state(&t, F_MERGED + 0x7C) == UNWIND_LINK);
    CHECK(unwind_state(&t, F_NOENTRY) == UNWIND_FRAME);             /* under FRAME, setup not in the window */
    CHECK(unwind_state(&t, F_NOENTRY + 0x80) == UNWIND_FRAME);
    /* encoding 0, setup as the third instruction */
    CHECK(unwind_state(&t, F_LATESETUP + 8) == UNWIND_LINK);
    CHECK(unwind_state(&t, F_LATESETUP + 12) == UNWIND_FRAME);
    /* FRAME mode, setup beyond the window: trusted */
    CHECK(unwind_state(&t, F_FARSETUP) == UNWIND_FRAME);
    CHECK(unwind_state(&t, F_FARSETUP + 0x40) == UNWIND_FRAME);
    /* DWARF rows */
    CHECK(unwind_state(&t, F_DWARF) == UNWIND_LINK);                /* x30 not saved yet */
    CHECK(unwind_state(&t, F_DWARF + 4) == UNWIND_NONE);            /* saved, CFA on sp */
    CHECK(unwind_state(&t, F_DWARF + 8) == UNWIND_FRAME);           /* CFA on x29 */
    CHECK(unwind_state(&t, F_DWARF + 0x14) == UNWIND_FRAME);
    CHECK(unwind_state(&t, F_DWARF + 0x18) == UNWIND_LINK);         /* x30 restored */
    CHECK(unwind_state(&t, F_DWARF + 0x1C) == UNWIND_FRAME);        /* restore_state */
    CHECK(unwind_state(&t, F_DWARF + 0x20) == UNWIND_FRAME);
    CHECK(unwind_state(&t, F_DWARF + 0xFC) == UNWIND_FRAME);
    /* DWARF entry with no readable FDE: the decode, as with no entry */
    CHECK(unwind_state(&t, F_BADDWARF) == UNWIND_LINK);
    /* past the code section, and the stubs */
    CHECK(unwind_state(&t, TEXT_OFF + TEXT_SIZE) == UNWIND_NONE);
    CHECK(unwind_state(&t, STUBS_OFF) == UNWIND_LINK);
    CHECK(unwind_state(&t, STUBS_OFF + STUBS_SIZE - 4) == UNWIND_LINK);
    CHECK(unwind_state(&t, STUBS_OFF + STUBS_SIZE) == UNWIND_NONE);
    CHECK(unwind_state(&t, 0x100000000ull) == UNWIND_NONE);

    /* no function starts: nothing (never a guess from the unwind index alone) */
    UnwindImage none = im;
    none.nstarts = 0;
    UnwindTable tn;
    CHECK(unwind_build(&none, &a, &tn) && tn.count == 0 && unwind_state(&tn, F_FRAMELESS) == UNWIND_NONE);
    /* no __unwind_info: the decode alone */
    UnwindImage nui = im;
    nui.unwind_size = 0;
    UnwindTable tu;
    CHECK(unwind_build(&nui, &a, &tu));
    CHECK(unwind_state(&tu, F_FRAMELESS) == UNWIND_LINK);           /* no setup found */
    CHECK(unwind_state(&tu, F_NOENTRY) == UNWIND_LINK);
    CHECK(unwind_state(&tu, F_FRAME + 8) == UNWIND_FRAME);
    CHECK(unwind_state(&tu, F_FARSETUP) == UNWIND_LINK);            /* no mode to trust */

    /* damaged input: truncated images and random bytes in the tables */
    uint64_t seed = 0x9E3779B97F4A7C15ull;
    for (int round = 0; round < 3000; round++) {
        static uint8_t c[IMG_SIZE];
        memcpy(c, b, IMG_SIZE);
        for (int k = 0; k < 8; k++) {
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            uint64_t at = (round & 1) ? UI_OFF + (seed >> 33) % 0x100 : EH_OFF + (seed >> 33) % 0x80;
            c[at] = (uint8_t)(seed >> 17);
        }
        UnwindImage d;
        uint64_t sz = round % 7 == 0 ? (seed >> 40) % IMG_SIZE : IMG_SIZE;
        if (!unwind_image_from_header(&d, c, sz)) continue;
        d.starts = starts;
        d.nstarts = ns;
        UnwindTable td;
        arena_reset(&a);
        CHECK(unwind_build(&d, &a, &td));
        for (uint32_t i = 1; i < td.count; i++) CHECK(td.runs[i].offset > td.runs[i - 1].offset);
    }
    arena_release(&a);
}

static void test_x86(void)
{
    static uint8_t b[IMG_SIZE];
    memset(b, 0x90, IMG_SIZE);
    memset(b, 0, TEXT_OFF); /* header area */
    /* f1 at 0x1000: push rbp; mov rbp, rsp; ...; pop rbp; ret */
    static const uint8_t f1[] = { 0x55, 0x48, 0x89, 0xE5, 0x90, 0x90, 0x5D, 0xC3 };
    memcpy(b + 0x1000, f1, sizeof f1);
    /* f2 at 0x1010: frameless, stack size 1 (the return address), no registers */
    static const uint32_t ents[][2] = { { 0x1000, 0x01000000u }, { 0x1010, 0x02010000u }, { 0x1020, 0x02020000u } };
    uint64_t ui = unwind_regular(b, UI_OFF, ents, 3, TEXT_OFF + TEXT_SIZE);
    header(b, 0x01000007u, ui, 0);
    memset(b + EH_OFF, 0, 16);
    UnwindImage im;
    CHECK(unwind_image_from_header(&im, b, IMG_SIZE));
    static const uint64_t st[] = { 0x1000, 0x1010, 0x1020 };
    im.starts = st;
    im.nstarts = 3;
    Arena a;
    CHECK(arena_init(&a, (size_t)1 << 20));
    UnwindTable t;
    CHECK(unwind_build(&im, &a, &t));
    CHECK(unwind_state(&t, 0x1000) == UNWIND_LINK);
    CHECK(unwind_state(&t, 0x1001) == UNWIND_NONE);
    CHECK(unwind_state(&t, 0x1006) == UNWIND_NONE);                 /* pop rbp: the word at rsp is rbp */
    CHECK(unwind_state(&t, 0x1007) == UNWIND_LINK);                 /* ret */
    CHECK(unwind_state(&t, 0x1008) == UNWIND_NONE);
    CHECK(unwind_state(&t, 0x1010) == UNWIND_LINK && unwind_state(&t, 0x101F) == UNWIND_LINK);
    CHECK(unwind_state(&t, 0x1020) == UNWIND_LINK && unwind_state(&t, 0x1021) == UNWIND_NONE); /* size 2 */
    CHECK(unwind_state(&t, STUBS_OFF) == UNWIND_LINK);
    arena_release(&a);
}

/* ------------------------------------------------------- real images */

static SymStatus wait_leaf(Symbols *s, SymModule m, uint64_t off, uint32_t *state)
{
    SymStatus st = SYM_PENDING;
    for (int i = 0; i < 20000 && (st = s->ops->leaf_state(s, m, off, state)) == SYM_PENDING; i++) usleep(1000);
    return st;
}

#ifdef SPIKE_TARGET_PATH
static void test_spike_target(void)
{
    MachO bin;
    Arena a;
    CHECK(arena_init(&a, (size_t)64 << 20));
    if (macho_open(&bin, SPIKE_TARGET_PATH, NULL, &a) != MACHO_OK) {
        printf("unwind test: %s unreadable: skipped\n", SPIKE_TARGET_PATH);
        arena_release(&a);
        return;
    }
    uint64_t stub = 0, burn = 0;
    for (uint32_t i = 0; i < bin.nstubs; i++)
        if (bin.stubs[i].symbol_len == 4 && memcmp(bin.stubs[i].symbol, "_sin", 4) == 0) stub = bin.stubs[i].offset;
    for (uint32_t i = 0; i < bin.nsyms; i++)
        if (bin.syms[i].name_len == 9 && memcmp(bin.syms[i].name, "_burn_sin", 9) == 0) burn = bin.syms[i].offset;
    SymModuleDesc d;
    memset(&d, 0, sizeof d);
    d.path = SPIKE_TARGET_PATH;
    d.path_len = (uint32_t)strlen(SPIKE_TARGET_PATH);
    d.id_kind = MODULE_ID_MACHO_UUID;
    d.id_len = 16;
    memcpy(d.id, bin.uuid, 16);
    macho_close(&bin);
    arena_release(&a);
    CHECK(stub && burn);
    Symbols *s = symbols_create(NULL, NULL);
    CHECK(s != NULL);
    if (!s) return;
    SymModule m = s->ops->add_module(s, &d);
    uint32_t st = 99;
    CHECK(wait_leaf(s, m, stub, &st) == SYM_RESOLVED && st == SYM_LEAF_LINK);  /* the stub has no frame */
    CHECK(wait_leaf(s, m, burn, &st) == SYM_RESOLVED && st == SYM_LEAF_LINK);  /* its entry */
    bool framed = false;
    for (uint64_t o = burn; o < burn + 64; o += 4)
        if (s->ops->leaf_state(s, m, o, &st) == SYM_RESOLVED && st == SYM_LEAF_FRAME) framed = true;
    CHECK(framed);
    CHECK(s->ops->leaf_state(s, m + 100, 0, &st) == SYM_INVALID && st == SYM_LEAF_UNKNOWN);
    s->ops->destroy(s);
}
#endif

#if defined(__APPLE__) && defined(__aarch64__)
#include <uuid/uuid.h>
extern const void *_dyld_get_shared_cache_range(size_t *length);
extern bool _dyld_get_shared_cache_uuid(uuid_t uuid);
#include <math.h>

static void test_cache_sin(void)
{
    size_t len = 0;
    const void *base = _dyld_get_shared_cache_range(&len);
    uuid_t u;
    void *h = dlopen("/usr/lib/libSystem.B.dylib", RTLD_NOW);
    void *sinp = h ? dlsym(h, "sin") : NULL;
    if (!base || !_dyld_get_shared_cache_uuid(u) || !sinp) {
        printf("unwind test: no shared cache: skipped\n");
        return;
    }
    uint64_t off = (uint64_t)(uintptr_t)sinp - (uint64_t)(uintptr_t)base;
    Symbols *s = symbols_create(NULL, NULL);
    CHECK(s != NULL);
    if (!s) return;
    SymModuleDesc d;
    memset(&d, 0, sizeof d);
    d.flags = SYM_DESC_SHARED_CACHE;
    d.id_kind = MODULE_ID_MACHO_UUID;
    d.id_len = 16;
    memcpy(d.id, u, 16);
    SymModule m = s->ops->add_module(s, &d);
    uint32_t st = 99;
    /* sin: no compact entry, pacibsp; stp; mov x29: its entry has no frame yet */
    CHECK(wait_leaf(s, m, off, &st) == SYM_RESOLVED && st == SYM_LEAF_LINK);
    bool framed = false;
    for (uint64_t o = off; o < off + 64; o += 4)
        if (s->ops->leaf_state(s, m, o, &st) == SYM_RESOLVED && st == SYM_LEAF_FRAME) framed = true;
    CHECK(framed);
    s->ops->destroy(s);
    dlclose(h);
}
#endif

int test_unwind(void)
{
    failures = 0;
    test_compact_compressed();
    test_arm64();
    test_x86();
#ifdef SPIKE_TARGET_PATH
    test_spike_target();
#endif
#if defined(__APPLE__) && defined(__aarch64__)
    test_cache_sin();
#endif
    return failures;
}
