# PDB format: what the reader must parse

## Answer

A PDB is an MSF container of numbered streams. Everything the reader (`src/symbols/pdb.c`) needs comes from seven of them:
the PDB info stream (stream 1: GUID, age, named-stream map), the DBI stream (3: module list, section
headers' stream number, publics and symbol-record stream numbers), the IPI stream (4: inlinee names),
the `/names` stream (file names), one stream per module (symbols plus C13 line data), the symbol-record
stream and the publics stream (names only). Addresses are `section:offset`; the RVA is
`SectionHeader[section-1].VirtualAddress + offset`. `tools/spike/pdb_probe.c` (about 560 lines of C)
implements all of it from scratch. It agrees with the DbgHelp oracle at every byte of every function
it checked: 0 mismatches on `build/sym_fixture.pdb` (clang-cl and lld-link, 238 addresses, 8 functions,
3-deep inline chain) and on an MSVC `cl /Zi /O2` and `link /DEBUG` build of the same fixture (375
addresses, 11 functions) and on 1,534 CRT functions that contain inline sites (316,002 addresses).

Sources: LLVM PDB docs (llvm.org/docs/PDB/), LLVM 18.1.8 `CodeViewSymbols.def`, `DbiStream.cpp`,
`llvm-pdbutil/MinimalSymbolDumper.cpp` (`visitKnownRecord(InlineSiteSym)`), the Rust `pdb` crate's
`symbol/annotations.rs`, and the fixture dumped with `llvm-pdbutil`. All integers are little-endian.

## 1. MSF container
- Superblock at file offset 0, 56 bytes: 32-byte magic `"Microsoft C/C++ MSF 7.00\r\n\x1a" "DS\0\0\0"`;
  then `u32` BlockSize (512..32768, power of two; fixture 4096), FreeBlockMapBlock, NumBlocks,
  NumDirectoryBytes, Unknown, BlockMapAddr. Refuse unless NumBlocks*BlockSize == file size.
- Block BlockMapAddr holds `u32` block numbers of the directory's blocks, `ceil(NumDirectoryBytes/BlockSize)`
  of them (more than one block's worth: refuse). Concatenate those blocks.
- Directory: `u32 NumStreams`; `u32 size[NumStreams]` (0xFFFFFFFF = nil stream, treat as 0); then for each
  stream in order `ceil(size/BlockSize)` `u32` block numbers. Stream bytes = those blocks in order, the last
  one partial. Check every block number < NumBlocks. Stream 0 is the old directory; 1 PDB, 2 TPI, 3 DBI, 4 IPI.
- Fixture: 4096-byte blocks, 115 blocks, 51 streams (MSVC build: 419).

## 2. PDB info stream (1): GUID and age
`u32 Version` (20000404), `u32 Signature` (timestamp), `u32 Age`, `GUID` (16 bytes, offset 12). The GUID
bytes are the same bytes as the PE's CodeView `RSDS` GUID (checked: exe `08 06 32 D7 37 0C 99 C9 4C 4C 44 20
50 44 42 2E` is the fixture's `D7320608-0C37-C999-4C4C-44205044422E`), and `Age` equals the RSDS age (1 and 4
checked). Match on GUID and age. lld's GUID is `"LLD PDB."` in the tail; real MSVC GUIDs are random.
Then the named-stream map (offset 28): `u32 N` string bytes, the strings; `u32 count, u32 capacity`;
present bit vector (`u32 words`, words), deleted bit vector (same); then `count` pairs
`(u32 nameOffset, u32 streamIndex)`. Names that matter: `/names` (fixture stream 49). Then `u32` feature
codes to the end (`20140508` = VC140: IPI exists).

## 3. `/names` stream
`u32 0xEFFEEFFE`, `u32 HashVersion` (1), `u32 ByteSize`, then ByteSize bytes of NUL-terminated strings; a
hash table follows (unneeded). A file name offset anywhere in the module data is a byte offset into that
string buffer (after the 12-byte header).

## 4. DBI stream (3)
Header, 64 bytes: `i32 -1`, `u32 19990903`, `u32 Age`, `u16 GlobalStream`, `u16 Build`, `u16 PublicStream`@16,
`u16 PdbDll`, `u16 SymRecordStream`@20, `u16 Rbld`, then `i32` sizes: ModInfo@24, SectionContribution@28,
SectionMap@32, SourceInfo@36, TypeServerMap@40; `u32 MFC`@44; `i32` OptionalDbgHeader@48, ECSubstream@52;
`u16 Flags`@56 (bit 0 incremental), `u16 Machine`@58 (0x8664). Substreams follow in this order:
ModInfo, SectionContribution, SectionMap, SourceInfo, TypeServerMap, EC, OptionalDbgHeader; their sizes plus
64 must equal the stream size (verified, both PDBs).
- **ModInfo** entries (64 bytes fixed + two NUL strings, module name then object name, padded to 4):
  `u32`@0, `SectionContrib`@4 (28 bytes), `u16 Flags`@32, `u16 ModuleStream`@34 (0xFFFF = none), `u32
  SymByteSize`@36 (includes the 4-byte signature), `u32 C11ByteSize`@40, `u32 C13ByteSize`@44, `u16
  SourceFileCount`@48, `u32 SourceFileNameIdx`@56, `u32 PdbFilePathIdx`@60. Fixture: modules 0 and 1 are the
  two `.c.obj` files (streams 11, 12); 42 modules in all, 231 for the MSVC build.
- **Section contributions**: `u32 Version`, then entries. Ver60 = `0xF12EBA2D` gives 28-byte entries
  `{u16 Section, u16 pad, i32 Offset, i32 Size, u32 Characteristics, u16 Module, u16 pad, u32 DataCrc, u32
  RelocCrc}`; V2 = `0xF13151E4` adds a trailing `u32 ISectCoff` (32 bytes). Both PDBs here were Ver60.
  Use: map an address to a module (and so to a module stream) without scanning all modules; sort by
  (Section, Offset) and bisect. Entries of size 0 exist.
- **Section map**: `u16 Count, u16 LogCount`, then 20-byte entries `{u16 Flags, Ovl, Group, Frame, SecName,
  ClassName; u32 Offset, SecByteLength}`. It carries no RVAs. Use the section headers instead.
- **Optional debug header**: array of `u16` stream numbers (fixture 11 entries; MSVC 12): index 5 =
  section headers (`IMAGE_SECTION_HEADER` x N, 40 bytes each: VirtualSize@8, VirtualAddress@12), index 10 =
  original section headers. Use index 5, or the PE's own table (`src/symbols/pe.c`). The fixture's section 5 is `.fxsec`
  at RVA 0x7000.
- A segment number can fall outside the table (absolute symbols: MSVC section map has an extra entry
  with frame 0). Skip such records; never index with it unchecked.

## 5. Module stream
Layout: `u32 4` (C13 signature), symbol records (SymByteSize-4 bytes), C11 bytes (zero), C13 bytes (the
subsections), then global refs (ignore). Symbol record: `u16 length` (excludes itself), `u16 kind`, body.
Record offsets used by `parent` and `end` fields count from the start of the module stream, signature
included (first record at 4; fixture `fx_section_func` at 156, `end` 272).

Kinds (CodeViewSymbols.def): `S_END 0x0006`, `S_THUNK32 0x1102`, `S_BLOCK32 0x1103`, `S_LPROC32 0x110F`,
`S_GPROC32 0x1110`, `S_LPROC32_ID 0x1146`, `S_GPROC32_ID 0x1147`, `S_INLINESITE 0x114D`,
`S_INLINESITE_END 0x114E`, `S_PROC_ID_END 0x114F`, `S_INLINESITE2 0x115D`, `S_INLINEES 0x1168`, `S_PUB32
0x110E`. Seen: lld emits `S_GPROC32` and `S_LPROC32` (static) and `S_INLINESITE`; MSVC 14.44 the same
(no `_ID` or `INLINESITE2` kinds in either file: handle them, not verified).

**Procedures** (all six proc kinds share the layout; body after kind): `u32 Parent`@0, `u32 End`@4, `u32
Next`@8, `u32 CodeSize`@12, `u32 DbgStart`@16, `u32 DbgEnd`@20, `u32 FunctionType`@24, `u32 CodeOffset`@28,
`u16 Segment`@32, `u8 Flags`@34, name NUL string@35. Start RVA = section RVA + CodeOffset; size = CodeSize.
The `_ID` kinds' FunctionType is an IPI id, the others' a TPI id; the name is in the record either way.
`S_LPROC32` is a file-static (fixture: both `fx_twin`, at 0x1030 in module 0 and 0x11C0 in module 1). A
proc is closed by the record at offset `End` (`S_END`, or `S_PROC_ID_END` for the `_ID` kinds). Scopes
(`S_BLOCK32`, `S_THUNK32`, proc, inline site) nest; each has `End` at body offset 4, so a reader can skip a
subtree by jumping to `End`. Incremental-link thunks are `S_THUNK32` (92 in the MSVC build).

**Inline site** `S_INLINESITE`: `u32 Parent`@0 (offset of the enclosing proc or site), `u32 End`@4 (its
`S_INLINESITE_END`), `u32 Inlinee`@8 (an IPI id), annotations@12 to the end of the record (`S_INLINESITE2`
has a `u32` invocation count at 12, annotations at 16). Sites nest in the symbol stream exactly as the
chain does. Fixture `fx_chain_root`: in1 (parent proc), in2 (parent in1), in3 (parent in2).

**Binary annotations** (Rust `pdb` `annotations.rs`, LLVM dumper). Compressed `u32`: first byte `b`;
`b&0x80==0` one byte; `(b&0xC0)==0x80` two: `(b&0x3F)<<8|b1`; `(b&0xE0)==0xC0` four: `(b&0x1F)<<24|b1<<16|b2<<8|b3`;
else corrupt. Signed: `v&1 ? -(v>>1) : v>>1`. Opcodes: 0 end, 1 CodeOffset, 2 ChangeCodeOffsetBase, 3
ChangeCodeOffset(delta), 4 ChangeCodeLength(len), 5 ChangeFile(checksum offset), 6 ChangeLineOffset(signed),
7 ChangeLineEndDelta, 8 ChangeRangeKind, 9 ChangeColumnStart, 10 ChangeColumnEndDelta, 11
ChangeCodeOffsetAndLineOffset(packed: `v&0xF` code delta, `signed(v>>4)` line delta), 12
ChangeCodeLengthAndCodeOffset(len, then delta), 13 ChangeColumnEnd. Padding zero bytes end the list.
Evaluation (checked byte for byte against DbgHelp): state `off=0` (relative to the **enclosing proc's start**,
also for nested sites), `line` = the inlinee's declaration line (section 6), `file` = its file. An opcode
that emits (3, 11, 12) adds its offset delta, applies any line change, and opens a range at `off` with the
current `line`; the line applies **from that range on** (ChangeLineOffset applies to the next emitted
range). An open range ends at the next emit's `off`, or at op 4: end = range start + len, and `off` moves to
that end. Op 12: range = `[off+delta, off+delta+len)`, and `off` stays at the range **start**, not the end
(the next delta counts from that start; LLVM's dumper prints it this way and MSVC's output only decodes
right this way: 13,118 uses in the MSVC build, all matching). Example (fixture in3, proc start RVA 0x1050):
`0604` line+2; `031B` off=0x1B open; `0B26` off+=6, line+=1, open (closes first at 0x21); `0409` len 9 ends
at 0x2A. Result `[0x106B,0x1071)` line 32, `[0x1071,0x107A)` line 33. Ranges of a site need not be
contiguous (MSVC emits several per site) and an outer site's ranges include its children's.

## 6. C13 subsections (module stream, after the symbols)
Each: `u32 Kind` (bit 31 = ignore), `u32 Length`, data, padded to 4. Kinds: `0xF1` symbols, `0xF2`
LINES, `0xF3` string table (not used in a PDB: names are in `/names`), `0xF4` FILECHKSMS, `0xF5` frame
data, `0xF6` INLINEELINES.
- **FILECHKSMS** (`0xF4`): entries `{u32 NameOffset (into /names), u8 ChecksumSize, u8 Kind (0 none, 1 MD5, 2
  SHA1, 3 SHA256), bytes}` padded to 4. A "file id" elsewhere is the byte offset of the entry in this
  subsection. lld gives MD5, MSVC SHA-256.
- **LINES** (`0xF2`), one per function (contribution): header `u32 RelocOffset, u16 RelocSegment, u16 Flags
  (bit 0 = columns present), u32 CodeSize`. In a linked PDB the pair is the final `section:offset` (fixture
  `0001:00000050`, size 0x34). Then file blocks: `u32 FileId, u32 NumLines, u32 BlockSize` (includes these 12
  bytes), `NumLines` x `{u32 Offset (from the contribution start), u32 line:24 | deltaEnd:7 | isStatement:1}`,
  then NumLines x `{u16 colStart, u16 colEnd}` if columns. Rows ascend by offset. Fixture `fx_chain_root`:
  50@0x50, 51@0x56, 51@0x7A, 52@0x7D, 53@0x83 (inline code carries the call-site line 51: inlined lines are
  only in the annotations). **Two rows at one offset**: MSVC emits the `{` line then the first statement
  (49 and 50 at 0x7350). DbgHelp answers the first for the exact address and the last for any address
  inside the run (the probe does the same and then agrees on all bytes); for a profiler the last row is the
  better answer everywhere and the exact-entry difference is one byte.
- **INLINEELINES** (`0xF6`): `u32 Signature` (0 plain, 1 EX), entries `{u32 Inlinee (IPI id), u32 FileId,
  u32 SourceLine}` plus for EX `u32 ExtraFileCount, u32 files[]`. This is the **declaration** file and line of
  the inlinee (the start value for the annotation state machine). Fixture: 0x1000 (fx_in1) 42, 0x1001 36,
  0x1002 30. Each module has its own table; an inlinee's id is looked up in the table of the module that holds the site.
  Seen: signature 0 only in lld; both 0 (8,114) and 1 (830) in MSVC.

## 7. IPI stream (4) and names of inlinees
Header 56 bytes: `u32 Version` (20040203), `u32 HeaderSize`, `u32 TypeIndexBegin` (0x1000), `u32
TypeIndexEnd`, `u32 TypeRecordBytes`, hash-stream and hash-buffer fields. Records follow at HeaderSize, `u16
length, u16 kind, body`; id `TypeIndexBegin+i` is the i-th record. Build an offset table by one pass (record
bytes must sum to TypeRecordBytes: verified). `LF_FUNC_ID 0x1601`: `u32 ParentScope, u32 FunctionType, name`.
`LF_MFUNC_ID 0x1602`: `u32 ClassType (TPI id), u32 FunctionType, name`: the name is the bare method, so
"Class::method" needs the TPI record (DbgHelp prints it; 1,822 of these in the MSVC build, 32 in clang's).
`LF_STRING_ID 0x1605` holds strings (build info). Fixture: 0x1000 `fx_in1`, 0x1001 `fx_in2`, 0x1002 `fx_in3`.
Distinct inlinees keep distinct ids, so two same-named statics are told apart by id, not name.

## 8. Publics and symbol records
`DBI.PublicStream` (fixture 7): 28-byte header `u32 SymHashSize, u32 AddrMapSize, u32 NumThunks, u32 SizeOfThunk,
u16 ISectThunkTable, u16 pad, u32 OffThunkTable, u32 NumSections`; then the hash (SymHashSize bytes), then the
address map: `AddrMapSize/4` `u32` byte offsets into the symbol-record stream (`DBI.SymRecordStream`, fixture 8),
ordered by (segment, offset). Each target is an `S_PUB32`: `u32 Flags (1 code, 2 function)`, `u32 Offset`, `u16
Segment`, name (decorated: `?f@@YAHH@Z`). Verified: all 249 offsets in the fixture land on `S_PUB32`
records, and every global function's public name equals its proc name. Statics (`S_LPROC32`) have no public.

## 9. Verified here, and not
Verified (probe, DbgHelp as oracle): sections 1-8, procedure names, RVAs and sizes for all fixture functions
including both `fx_twin` and the `.fxsec` one; the full inline chain and per-frame lines at every address
of `fx_chain_root` (names `fx_in3 fx_in2 fx_in1 fx_chain_root`, lines 32 39 45 51 at 0x106B); the `S_PUB32`
names; GUID and age against the PE's RSDS (both builds); the MSVC build's incremental thunks; opcodes 3, 4,
5, 6, 11, 12 (counts above), with chain depth and every line value agreeing; C++ names with a class prefix
agree after allowing "Class::" on the oracle side.
Not verified: opcodes 1, 2, 7-10, 13 (never emitted by either producer); ChangeFile's effect (the oracle
comparison checks lines, not files, and the file of a range was not compared); `_ID` proc kinds and
`S_INLINESITE2`; Ver V2 contributions; PDBs over 2 GB or with block size other than 4096; a PDB from the
`/DEBUG:FASTLINK` or older type-server format. Files from a third producer (rustc, link /LTCG) not tried.

## 10. Recommended implementation
`pdb.c` part 1 (functions and lines) about 900 lines, part 2 (inlined frames) about 400. Read the whole file once (or map it); read streams on
demand through a block table, and copy only what is kept into arenas. Order: MSF; info (GUID, age, `/names`
offset); DBI header, section headers, modules; per module: stream, procs (name, RVA, size), C13 lines
and checksums; build the RVA-sorted function table and line table with a module id per row (bisect, ties:
last row); publics only for names not already covered; part 2 adds IPI offsets and the annotation walker
above with the decl line from INLINEELINES. Bounds-check every field (the probe `die`s, the product returns
an error); loop on `End` offsets only after checking `End > current` and `<=` stream size; cap nesting
depth; distrust `NumLines`/`BlockSize` against the subsection length. The walker needs no DbgHelp. Run the
probe's checks as the reader's tests: `pdb_probe` shows a way to compare every byte of `fx_chain_root`.

## Reproduce
From the repo root (the build tree is `build/`; fixture built by `cmake --build build --target sym_fixture`):
`clang-cl /nologo /O1 /Zi /D_CRT_SECURE_NO_WARNINGS /I tests tools\spike\pdb_probe.c tests\dbghelp_oracle.c
/Fobuild\spike_obj\ /Fe:build\pdb_probe.exe /link dbghelp.lib` then `build\pdb_probe.exe build\sym_fixture.pdb
build\sym_fixture.exe` (expect `oracle check: 8 functions, 238 addresses compared, 0 mismatches`). The MSVC
variant is `cl /Zi /O2` on the same two files under `build\spike_msvc\`; `PROBE_ALL=1` checks every
function with an inline site by address and chain depth and line (names loosely).
