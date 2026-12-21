#ifndef SYMBOLS_UNWIND_H
#define SYMBOLS_UNWIND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/arena.h"

/* Where a frameless leaf's caller is (plan 5.4.1, docs/research/leaf-unwind.md).
 *
 * The kernel's stack walk gives [pc, return addresses from the frame-pointer
 * chain...] and, apart, the link register (lr on arm64, the word at rsp on
 * x86_64). Frame 1 is the return address in the frame record fp points at. In
 * a function whose own frame record is set, that is its caller. Where it is
 * not set (a frameless function, a prologue before `add x29, sp, #n`, an
 * epilogue after `ldp x29, x30`), fp is still the caller's, frame 1 is the
 * caller's caller, and the caller is only in the link register.
 *
 * This file decides that per address of one image, from the image's own
 * bytes: compact unwind (__TEXT,__unwind_info), DWARF CFI (__TEXT,__eh_frame)
 * for functions whose compact entry says so, and a decode of the code. The
 * answer is built once per image (on the resolver's worker, when the image is
 * read) into a sorted table of runs, so a lookup is one binary search and
 * never touches a file.
 *
 * The rule, arm64 (R4; layouts from mach-o/compact_unwind_encoding.h in
 * Apple's libunwind, DWARF CFI from the DWARF 4 standard section 6.4):
 *   - compact mode FRAMELESS (0x02000000): the whole function is LINK.
 *   - import stubs (sections of type S_SYMBOL_STUBS): LINK.
 *   - compact mode DWARF (0x03000000): run the FDE's CFA program. Where x30 is
 *     not saved: LINK. Where it is saved and the CFA is x29-based: FRAME. Where
 *     it is saved and the CFA is sp-based: NONE (the frame is not on the fp
 *     chain; the caller is not in any word the walk gave). An FDE that cannot
 *     be read falls back to the decode below as if there were no entry.
 *   - otherwise decode the first 16 instructions from the function start
 *     (LC_FUNCTION_STARTS) for the first `add x29, sp, #imm` (mov x29, sp).
 *     Found at a: [start, a + 4) is LINK, the rest FRAME, except epilogues: an
 *     `ldp x29, x30, [sp...]` at l followed by n epilogue-class instructions
 *     (add sp, ldp of any registers and addressing form from sp, ldr from sp,
 *     autiasp/autibsp) makes [l + 4, l + 4 +
 *     4 * min(n + 1, 8)) LINK (the ldp was executed at most 8 instructions
 *     before the pc and nothing but epilogue code since).
 *     Not found: compact mode FRAME (0x04000000) trusts that fp is set (FRAME,
 *     epilogues as above); mode 0 (an entry with encoding 0, or no entry at
 *     all) or an unreadable FDE means a frameless function (LINK), e.g.
 *     hand-written assembly.
 *   - a function start without a compact entry of its own takes the encoding
 *     of the entry that covers it: the linker merges adjacent functions with
 *     equal encodings into one entry (seen in ld output: two frameless
 *     functions under one FRAMELESS entry, two framed ones under one FRAME
 *     entry). A DWARF encoding names one function's FDE; for another function
 *     under it the FDE does not start at the function and the decode applies.
 *   - code before the first function start, outside code sections, or in an
 *     image without LC_FUNCTION_STARTS: NONE.
 * x86_64 (from xnu osfmk/kperf/callstack.c callstack_fixup_user, which gives
 * the word at rsp; not verified on Intel or Rosetta data):
 *   - the first byte of a function (before push rbp): LINK;
 *   - a `ret` (C3) right after `pop rbp` (5D) or `leave` (C9): LINK at the ret;
 *   - compact mode STACK_IMMD (0x02000000) with no saved registers and a
 *     stack size field of 0 or 1 (x 8 bytes; libunwind's
 *     CompactUnwinder_x86_64::stepWithCompactEncodingFrameless puts the return
 *     address at rsp + size - 8, so 1 is the return address alone): the whole
 *     function is LINK;
 *   - everything else NONE: the caller is lost there (R4 accepts that).
 * The table does not test the sample's own link register: the caller must
 * still require lr != 0, lr != frame 1 (the sin/cos kernels run in sin's frame
 * with lr == frame 1) and lr outside the leaf's own function. */

#define UNWIND_NONE  0u /* no rule here: use the walk as it is */
#define UNWIND_FRAME 1u /* the function's frame record is set: frame 1 is its caller */
#define UNWIND_LINK  2u /* not set: the caller is only in the link register */

/* From offset on (from the image header), up to the next run. */
typedef struct {
    uint32_t offset;
    uint32_t state; /* UNWIND_* */
} UnwindRun;

typedef struct {
    const UnwindRun *runs;
    uint32_t         count;
    uint32_t         cputype;
} UnwindTable;

/* Code ranges of the image, offsets from its header. */
#define UNWIND_CODE  0u
#define UNWIND_STUBS 1u /* S_SYMBOL_STUBS: import stubs */

typedef struct {
    uint64_t offset, size;
    uint32_t kind;
    uint32_t reserved;
} UnwindCode;

#define UNWIND_CODE_MAX 64u

/* One image as mapped: text[0] is its Mach-O header, text_size the bytes of
 * __TEXT that are readable. Everything in it is untrusted: every read is
 * bounds-checked. */
typedef struct {
    const uint8_t  *text;
    uint64_t        text_size;
    uint64_t        vmaddr;       /* __TEXT's vmaddr (unslid); for absolute DWARF pointers */
    uint32_t        cputype;      /* MACHO_CPU_ARM64 or MACHO_CPU_X86_64; else nothing is built */
    uint32_t        ncode;
    UnwindCode      code[UNWIND_CODE_MAX];
    const uint64_t *starts;       /* function starts (LC_FUNCTION_STARTS), ascending */
    uint32_t        nstarts;
    uint64_t        unwind_off, unwind_size; /* __TEXT,__unwind_info; size 0: none */
    uint64_t        eh_off, eh_size;         /* __TEXT,__eh_frame; size 0: none */
} UnwindImage;

/* Fill img's cputype, vmaddr, code sections, __unwind_info and __eh_frame
 * from the Mach-O header at text[0] (LC_SEGMENT_64 __TEXT). starts are left
 * to the caller. False when the header is not a readable 64-bit Mach-O with a
 * __TEXT segment. */
bool unwind_image_from_header(UnwindImage *img, const uint8_t *text, uint64_t text_size);

/* Build the run table into arena (one push). An image with nothing to say
 * gets an empty table. False only when the arena cannot grow. */
bool unwind_build(const UnwindImage *img, Arena *arena, UnwindTable *out);

/* UNWIND_* at offset. */
uint32_t unwind_state(const UnwindTable *t, uint64_t offset);

/* Compact unwind entry covering offset: the entry's function offset and its
 * encoding. False when __unwind_info has none (or is damaged). */
bool unwind_compact_find(const uint8_t *ui, uint64_t size, uint64_t offset, uint32_t *func,
                         uint32_t *encoding);

#endif
