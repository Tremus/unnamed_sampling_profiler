# Recovering a frameless leaf's caller

Probe: `tools/spike/r4_leaf/leaf_rule.py` (Python 3, no root; `python3 -I tools/spike/r4_leaf/leaf_rule.py build/trace_10k.kdraw`).
It parses the raw trace, maps the running shared cache (this boot, slide 0x1bbf4000, same as `shared-cache.md`) and `build/spike_target`,
and applies the rule below. Machine: macOS 27, arm64e. x86_64 is from xnu source only: not verified.

## 1. The answer

- The stored stack is `[pc, fp-chain return addresses...]` plus a separate `lr`. The caller of the leaf is missing exactly when
  the frame pointer does not yet (or no longer) point at the sampled function's own frame record. Then the walk's frame 1 is the
  caller's caller and the caller is only in `lr`. Compact unwind alone cannot decide this: it describes the steady state, not
  the prologue or epilogue, and in libsystem_m 105 entries have encoding 0 (including the hot `sin`) and 122 of 343 functions have no entry of their own (correction after review: they share a neighbour's entry, which the linker merged because the encodings are equal; in libsystem_m 84 sit under a FRAMELESS entry and 38 under a FRAME entry, none under encoding 0).
- Rule (arm64): splice `lr` between the pc and frame 1 iff (a) the function at pc has no frame record at pc, (b) `lr != frame 1`,
  (c) `lr` is not inside the pc's own function (stale after a returned call; never a caller unless recursion, whose prologue
  samples are accepted as lost). (a) is: compact mode FRAMELESS; or a decode of the function's first 16 instructions (start from
  `LC_FUNCTION_STARTS`): the pc is at or before the first `add x29, sp, #imm` (`mov x29, sp`), or an `ldp x29, x30` was executed within
  the 8 instructions before the pc. If no such instruction is in the window: mode FRAME means no splice (the compiler promised
  an fp frame and the setup is just late, e.g. after a shrink-wrapped early exit); mode none/absent or DWARF with no setup in the
  window means "frameless" and splices (the 9 + 58 `nosetup` samples, all hand-written asm). The own-function test changed no sample here.
- Applied to the saved traces the rule splices 414 of 2362 on-CPU samples (1k trace) and 3979 of 23493 (10k trace). The spike's own
  measure ("link register points somewhere else") is 416 (17.6%) and 3992 (17.0%): the 17% the spike reported. The difference is 2 and 13
  samples, in unmapped startup code (dyld in an anonymous region) that the probe cannot read (its `nomod` is 2 and 14; one of the 14 has lr == frame 1). After the splice none is left.
- Splice at aggregation (`fold`), not at ingest: the decision needs module bytes and unwind data (blocking), depends only on
  (module, pc offset), and the session already keeps `lr` per sample. Late-read modules are corrected by the existing
  symbol-generation rebuild.

## 2. Facts for the implementer

**What the kernel gives.** `osfmk/kperf/callstack.c` `callstack_fixup_user` appends one word after the walked frames
(`cs->kpuc_frames[cs->kpuc_nframes++] = fixup_val`): arm64 `get_saved_state_lr(state)`; x86_64 the word at `isf.rsp` (0 if the
read faults). `osfmk/kern/backtrace.c` `backtrace_user` stores the saved pc, then for each frame reads `{fp, ret}` at fp and
stores `ret` (stripped of PAC), ending on fp == 0 or misaligned. So frame 1 is the return address stored in whatever frame fp
points at. In a function with an established frame that is the function's own caller; in a frameless leaf, or in a
prologue/epilogue, it is one level too far out. (The `#if DEVELOPMENT || DEBUG` in that file concerns only interrupted-kernel
fixups, not this one.)

**Why `lr` is not always the caller.** After a call returns, `lr` is the address after that call, inside the sampled function
(686 of 2362 samples: `lr` is in the leaf's own function). Splicing then adds a bogus frame. A function with a frame never
needs the splice, and in the 10k trace `lr == frame 1` in 12665 samples (54%).

**Compact unwind** (`mach-o/compact_unwind_encoding.h`, my parser in `cache.py` `parse_unwind`): `__TEXT,__unwind_info`
header 7 u32 (version 1, commonEncodings off/count, personality off/count, index off/count); index entries
{funcOffset, secondLevelOff, lsdaOff} (12 bytes, last is a sentinel); second-level kind 2 regular (`{funcOffset, encoding}`
pairs) and kind 3 compressed (u32: bits 0-23 offset from page's first function, bits 24-31 index into common then page-local
encodings). Offsets are from the image's `__TEXT` base. arm64 `encoding & 0x0F000000`: 0 none, 0x02000000 FRAMELESS
(stack size in bits 12-23, x16 bytes; the caller is `lr`), 0x03000000 DWARF (bits 0-23 offset into `__eh_frame`), 0x04000000
FRAME (x29 chain; register pairs in low bits). **A function with no entry of its own is covered by the previous entry's range, and that encoding applies to it**:
the linker merges adjacent functions with equal encodings into one entry (correction after review; this report first said a function
start above the entry's address means "no info", which is wrong). The probe used the wrong reading; `unwind.c` uses the covering encoding.
Entry counts per mode (cache images): libsystem_kernel frame 453 / none 546 / frameless 123; libsystem_m 68 / 105 / 48;
libsystem_c 954 / 19 / 284; libdyld none 885 of 895; Foundation frame 19443, frameless 7789, dwarf 2740, none 246.

**Where the 414 come from (1k trace):** 306 FRAMELESS (the exe's `DYLD-STUB$$sin` stub, libsystem_kernel leaves); 99 pc in the
first instructions of a no-info function (the hand-written `sin`, prologue `pacibsp; stp; mov x29`); 9 no setup instruction found.
10k trace: 2900 / 1015 / 58, plus 6 in FRAME or FRAMELESS functions caught in a prologue. **Compact data alone gets 74%**;
the prologue decode is needed for the rest. Wait samples (action 2) need it too; the probe now runs them separately. 1k: of 669 with 2+ frames, 667 are spliced, 1 is in unreadable code and 1
(`lr` in the leaf's own function, frame mode) is correctly left alone; 10k: 659 of 660 (1 unreadable). The spike's measure gives 668 and 660 for them.
All but 2 per trace go through the `prologue` branch: the syscall stub's (`__psynch_cvwait+8`, `__semwait_signal+8`) `stp; mov x29` sits on the
error path after the `svc`, so the pc is address-wise before it. That is correct by accident of layout, not by design. The 17% is on-CPU only.

**arm64 decode used** (masks on the 32-bit word): `add x29,sp,#imm` `(i&0xFFC003FF)==0x910003FD`; `stp x29,x30,[sp..]`
`(i&0xFE407FFF)==0xA8007BFD`; `ldp x29,x30,[sp..]` `(i&0xFE407FFF)==0xA8407BFD`; epilogue-class between ldp and pc: `add sp,sp,#`,
`ldp ...[sp]`, `autibsp`. `ret`/`retab` need no decode. Frame state at pc: setup is executed iff its address < pc. After the
`ldp x29,x30` executes, fp is the caller's again and `lr` is the caller (both, so splice).

**The no-duplicate trap (the case found in `shared-cache.md`), confirmed.** `sin` (libsystem_m+0x970) sets its frame (`stp; mov x29`), then reaches the
kernels at +0xfe4 and +0x10fc by `b`. Those have compact encoding 0 and no setup instruction at their start, so the rule says
"splice", yet they run in `sin`'s frame: `lr == frame 1 (burn_sin+104)`. 557 of 2362 (1k) and 5812 (10k) samples. Without
the `lr != frame 1` test every one gains a duplicate `burn_sin`. With it none does. This test is part of the rule, not a guard.
Splicing `lr` at these kernels would still be one frame short of the truth (`sin` is invisible: nothing records it); accepted.

**Optional guard (not needed here, cheap with the bytes at hand):** the instruction at `lr - 4` is `bl` (`(i&0xFC000000)==0x94000000`)
or `blr`. It removed nothing in either trace; it would catch a stale `lr` in hand-written asm that clobbers x30 (`sin` does
`adr x30` on its slow path). Recommended as a cheap sanity check.

**Not exercised, specified only.** DWARF mode (no sample landed in one): read the FDE at the encoding's offset, run the CFA
program to pc. If CFA is x29-based with x30 saved, the fp chain is valid: no splice. If x30 is "same value" (not saved at pc),
splice. If x30 is saved on the stack and CFA is sp-based, the frame is not on the fp chain and the caller is not recoverable
from the stack words available (no sp in the event): do nothing. A pc mid-function in FRAME mode is trusted to have fp set, including when the setup instruction is beyond the 16-instruction window (no splice).

**x86_64 (from xnu source; not verified, no Intel data here).** The fixup is `*(uint64_t*)rsp`; it is the return address only if
rsp points at it: pc at function entry (offset 0, before `push rbp`), or at the `ret` after `pop rbp`/`leave`. After `push rbp`
and before `mov rbp,rsp` (offset 1..3) the word is the saved rbp, and frame 1 skips the caller with no way to recover it. For
FRAMELESS_IMMD compact encodings (`UNWIND_X86_64_MODE_STACK_IMMD` 0x02000000, size bits 16-23, x8) the word at rsp is the return
address only when size and saved-register count are 0, or at function entry. Rule: splice iff pc == function start, or the byte at
pc is `0xC3` with the preceding instruction `pop rbp`/`leave` (0x5D / 0xC9), or a frameless function with stack size 0 and no
saved registers; and `lr != frame 1`; and the byte before the word is a call (`E8` at -5, `FF /2` at -2/-3/-6/-7). Elsewhere the
caller is lost. This will undercount on Intel (a pc in a push-heavy prologue). Test by running the probe on an x86_64 trace.

## 3. Verified and not

Verified (probe, both traces, by an independent truth check): "truth" = the instruction at `lr-4` is a call whose target is the
pc's function, a stub, or another image (an island). Result: 1k: rule 414, truth 415, 0 false, 1 missed; 10k: rule 3979, truth
3976, 3 flagged (dyld: the `bl` target is a different function, which tail-calls into the pc's: the splice is right, the
truth check too strict), 0 missed. The 1 miss is `lr` stale inside the same function (truth check too loose). Reading the
cache from the files gives the same function starts and unwind entries as `dyld_info` for libsystem_m (221 entries,
`sin` at 0x970 encoding 0, kernels 0xfe4/0x10fc encoding 0; matches `dyld_info -section __TEXT __unwind_info` bytes).
Not verified: the epilogue branch (an executed `ldp x29,x30` before the pc): `why_epilogue` is 0 in every run, so the synthetic test in `tests/test_unwind.c` is its only check; DWARF mode, x86_64, Rosetta, the exe's own `__unwind_info` for FRAME-mode prologue samples beyond the 4 seen,
other macOS versions (cache slide hardcoded, same boot as the traces), and a rule that splices when the `bl` guard fails.
Limit: recompiling `spike_target` changes the probe's exe analysis (the trace's binary is `build/spike_target` of Dec 19).

## 4. Recommended implementation

1. `src/symbols/unwind.c/.h` (about 150 lines): `bool unwind_leaf_needs_caller(const UnwindModule*, uint64_t offset, int *state)`. Inputs
   the module's mapped `__unwind_info` (binary search the index, then the page; no table building), its function starts
   (already read by the Mach-O and shared-cache readers), and a byte reader for the text. Returns YES, NO, or UNKNOWN (module not read yet).
2. The resolver exposes it through `symbols.h` as a non-blocking per-(module, pc offset) answer, cached in a small hash; a
   result that was UNKNOWN advances the symbol generation when the module is read, like names do.
3. `agg_resolver`/`fold`: for each on-CPU and wait sample with `lr != 0`, `lr != frame 1 address`, and YES: fold the stack as
   `[pc, lr (RETURN bit), node.parent chain...]`. `lr` is looked up with `SYM_LOOKUP_RETURN_ADDRESS`. Samples with UNKNOWN fold unspliced
   and are redone when the generation advances. Never write the splice into the node tree: it stays as the walk gave it.
4. Tests: the kernels at libsystem_m+0xfe4 (`lr == frame 1`, no splice); a synthetic stub (FRAMELESS: splice); a sample in
   a prologue and one after `ldp x29,x30`; a 1-frame stack with a valid `lr`; DWARF mode as unknown (no splice).
5. Edge rules. A stack of 1 frame has no frame 1: splice iff the other conditions hold and `lr != 0` (2 on-CPU samples in the 10k trace
   have `lr != 0` and 3 wait samples per trace have `lr == 0`: the latter get nothing; the former were not checked one by one). A module with no
   `LC_FUNCTION_STARTS`, or a pc before its first function start, answers NO (never a guess from the unwind index alone). A module
   with no `__unwind_info` still uses the function starts and the decode. Never splice `lr == 0`.
6. Expected size: unwind reader and decode about 250 lines with tests, fold change about 60.

## Notes for the record

- The probe hardcodes this boot's cache slide (0x1bbf4000) and reads `build/spike_target` as built on Dec 19 (the traced binary); a rebuild or a reboot invalidates it.
- The backend already strips pointer-auth bits from `lr` (decode.c, around line 319), so the fold compares stripped values; the session keeps `lr` on both on-CPU and wait samples.

## Outcome

Built for arm64 (`src/symbols/unwind.c`, `SymbolsOps.leaf_state`; splice at aggregation in `agg_splice`,
`src/session/leaf_splice.c`). Differences from section 4:
- The leaf state comes from a per-image table built when the resolver reads the image, not a per-pc hash.
- Import stubs always splice, like FRAMELESS.
- DWARF mode is implemented: the FDE's CFA program decides (x30 not saved: splice; saved with an x29-based CFA: no;
  saved with an sp-based CFA: no, the caller is not recoverable).
- The epilogue window: after an `ldp x29, x30` followed only by epilogue code (`add sp`, loads from sp in any
  addressing form, `autiasp`/`autibsp`), 8 instructions at most.
- While a module is pending the answer is no, and results regroup when the symbol generation advances.
- Not built: the optional `bl`-before-`lr` check, and the x86_64 condition that the bytes before the word are a call.
  The x86_64 rule, the epilogue branch and the DWARF branch are tested on synthetic images only.

Measured on the recorded traces after the change (missing callers): 1 kHz 331 (16.31%) to 1 (0.05%); 10 kHz 4037
(17.15%) to 9 (0.04%); no duplicate frame. What remains is code dyld runs from an anonymous region before it maps
itself, which has no module.
