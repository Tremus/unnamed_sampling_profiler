# dyld shared cache, address to symbol, local symbols

Probe: `tools/spike/dsc_spike.c` (plain C, `cc -O1 -o /tmp/dsc_spike tools/spike/dsc_spike.c`, no root).
Machine: macOS 27.0.1 (26A434), arm64e cache, uuid `c284a291b68b3d0da1a03f866f87efdc`.

## 1. The answer

- The cache is 80 files in `/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/` (main
  `dyld_shared_cache_arm64e` plus 79 subcaches named by the main header). mmap them all `PROT_READ,
  MAP_PRIVATE`; nothing is read until touched. The probe maps all 7.04 GB in 18 ms with 3 MB RSS.
- Address to image: unslide, find the image whose segment contains it (`imagesText` is sorted and covers
  `__TEXT`), read its `mach_header_64` through the mapping table, take `LC_ID_DYLIB`, `LC_SYMTAB`, `LC_FUNCTION_STARTS`.
- Local symbols: on this cache there is no local-symbols file. `symbolFileUUID` is null, `localSymbolsOffset/Size`
  are 0 in all 79 headers, and 3548 of 4088 images carry their locals in their own symtab (15,999,143
  symbols). The old `.symbols` path is still in dyld's code and must stay supported.
- **The expected local-symbols file does not exist, and does not hold the missing names.** `libsystem_m` has `nlocal 0`; 25 of its 343 function
  starts have no name anywhere. The two hot ones (`libsystem_m+0xfe4` and `+0x10fc` on 26A434) are the sin and cos
  polynomial kernels that `sin`/`cos` reach by a plain branch: no prologue, they end with the caller's epilogue. They have a
  function start and no symbol. `dyld_info` labels them `_tanl+548` / `_tanl+828` (preceding symbol + offset), which
  mislabels sine code as tanl. **Never name by preceding symbol + offset.** Names are `module+0x<function start offset>`. `atos -p <own pid>` works here and prints `(in libsystem_m.dylib) + 0`: the system symbolicator has no
  name either. The probe names a local-only symbol in `libsystem_c` instead (`0x180715f74 ___findenv_locked`, N_SECT, not
  N_EXT, agrees with `dyld_info -function_starts`). Test case for the leaf-caller splice (`leaf-unwind.md`, no-duplicate-frame check): these kernels have no
  prologue and run in sin's frame, so a link-register splice there would add `burn_sin` twice.

## 2. Facts for the implementer

Source for all structs: apple-oss-distributions/dyld, `include/mach-o/dyld_cache_format.h`
(copy fetched; `main` branch); logic in `common/DyldSharedCache.cpp` and `common/ProcessAtlas.cpp`.
Offsets below were computed with `offsetof` on that header and spot-checked on the file.

**Finding the files.** dyld picks the dir in `dyld/DyldProcessConfig.cpp` (`getSystemCacheDir`, `CacheFinder`):
`MACOSX_MRM_DYLD_SHARED_CACHE_DIR`, `DYLD_SHARED_CACHE_DIR` env override, or a libignition cryptex fd. File name is
`dyld_shared_cache_<arch>` (arch from `uname -m`: `arm64e` on Apple silicon; `x86_64`/`x86_64h` on Intel, same dir
on older systems, `/System/Library/dyld/` before cryptexes; absent on this OS). Do not use `uname -m` to pick the file, and do not
use `dyld_all_image_infos` via `task_info` (needs a task port, which we do not have for a process that refuses debuggers). Take UUID and base
from the SHARED_CACHE module event (MODULE_SHARED_CACHE, `SymModuleDesc` UUID; the event path when present). Pick the file
by matching the header `uuid` (+0x58) across candidate dirs (cryptex OS dir, `/System/Library/dyld`, DriverKit) and refuse
any file with another UUID. (The probe `-uuid` mode used `task_info` on itself only to confirm: running uuid equals header
uuid, base `0x19bbf4000`, slide `0x1bbf4000`, same in separate processes; per-boot slide, not re-checked after reboot.)
Unslid address = header `sharedRegionStart` (+0xe0) + (runtime address - registered base). Do not hardcode `0x180000000`.

**Header (`dyld_cache_header`).** Fields used (offset): magic[16] "dyld_v1  arm64e" (0), mappingOffset u32 (0x10; here 568),
mappingCount u32 (0x14), localSymbolsOffset u64 (0x48), localSymbolsSize u64 (0x50), uuid (0x58), cacheType (0x68; 2 =
multi-cache), imagesTextOffset/Count u64 (0x88/0x90), sharedRegionStart (0xe0), sharedRegionSize (0xe8; 0x1b9b14000 = 7.4 GB VM),
maxSlide (0xf0), subCacheArrayOffset/Count u32 (0x188/0x18c), symbolFileUUID (0x190), imagesOffset/Count u32 (0x1c0/0x1c4).
The file's header is 568 bytes but the public struct is 552: the header grows, so gate every field on
`mappingOffset > offsetof(field)` as dyld does (`hasLocalSymbolsInfo`, `hasLocalSymbolsInfoFile`).

**Mappings.** `dyld_cache_mapping_info` {address, size, fileOffset u64; maxProt, initProt u32} = 32 bytes, array at
`mappingOffset` in every file (each subcache has its own header and its own mappings; the main file has 1). Address to bytes:
find the mapping containing the address in any file, then `file + fileOffset + (addr - address)`. 101 mappings in total here.
Gate: `mappingOffset > 0x1c0` needed for `imagesOffset/Count` (0x1c0/0x1c4); when `mappingOffset <= 0x1c0` use the old
`imagesOffsetOld/imagesCountOld` (0x18/0x1c). `mappingOffset <= 0x188`: no subcaches. Use the plain array; `mappingWithSlideOffset` (0x138) adds flags and slide info (not needed for reading names).
Regions are not in address order across files and the `__TEXT` of an image is not next to its `__DATA`.

**Subcaches.** `dyld_subcache_entry` {uuid[16], cacheVMOffset u64, fileSuffix[32]} = 56 bytes at `subCacheArrayOffset`; path =
main path + `fileSuffix` (`.01` ... `.24`, `.25.dylddata`, `.26.dyldreadonly`, `.79.dyldlinkedit`). Older caches use
the 24-byte `dyld_subcache_entry_v1` (no suffix; path `.N`): choose by `mappingOffset <= offsetof(cacheSubType)`
(`DyldSharedCache::getSubCacheVmOffset`; `ProcessAtlas.cpp` `SharedCache::forEachSubcache`). Plus `<main>.symbols` if
`symbolFileUUID` is non-null. Sizes: 80 files, 7,043,809,280 bytes of file (`du` shows 2.3 GB, APFS compression); the one linkedit
file is 1.67 GB. Extra files `.atlas` (2.7 MB, an embedded process atlas) and `.map` (text) are not needed.

**Outside any image (stubs).** `imagesText` covers image `__TEXT` only. 37 whole executable mappings (80-480 KB, the
second mapping of each even-numbered subcache, plus the main file's 720 KB at `0x180000000`) hold no image, likely
shared-stub islands; each code subcache also has 0.3-2 MB outside any image (subcache `.75`: 33 MB). What lives there is
not decoded (unverified). The reader returns for such an address at least `<cache name>+0x<offset>`, never a crash or null
deref. Decoding cache stubs (branch islands to the real target) is unverified and not required.

**Images.** `dyld_cache_image_info` {address u64, modTime u64, inode u64, pathFileOffset u32, pad} = 32 bytes at
`imagesOffset`, path is a C string in the main file. `dyld_cache_image_text_info` {uuid[16], loadAddress u64,
textSegmentSize u32, pathOffset u32} = 32 bytes at `imagesTextOffset` (4088, sorted by address on this cache,
binary-search it; give it a sort-check at load). That gives the image for any `__TEXT` address with its UUID, with no header read.
`address` of an image is its `mach_header_64`; read `LC_ID_DYLIB` (`dylib_command` name offset, usually 24) from there.
For `resolve_import`: the install name equals the `imagesText` path for 4087 images (no header read needed); `/usr/lib/dyld` has no `LC_ID_DYLIB`, so the reader must handle a missing install name; file type
is `mach_header_64.filetype` at the image address (4087 dylibs plus dyld); every image has `LC_DYLD_EXPORTS_TRIE`; 360
`LC_REEXPORT_DYLIB` commands exist (follow them). None of the 4088 images has `LC_DYLD_INFO`, `LC_DYLD_INFO_ONLY` or
`LC_DYLD_CHAINED_FIXUPS`, so `resolve_import` takes imports from the undefined symbols of the image's own symbol table
(`LC_DYSYMTAB` undefined range `iundefsym`, `nundefsym`). `/usr/lib/system/libsystem_m.dylib` is found by path (probe).

**Mach-O inside the cache.** Segments are discontiguous (`__TEXT` 0x1913fa000, `__AUTH_CONST` 0x1e8fd5428,
`__DATA_DIRTY` 0x1e64ac630, `__LINKEDIT` 0x2d60fc000). `__LINKEDIT` is one shared segment (size 0x63a14000) for the
whole cache; `LC_SYMTAB.symoff/stroff` and `LC_FUNCTION_STARTS.dataoff` are file offsets as if the linkedit
were laid out at `linkedit.fileoff`: bytes = `vm(linkedit.vmaddr + (symoff - linkedit.fileoff))`. The string pool is
shared too (`strsize` 968,590,633) so never copy or bound-check against a small `strsize`. nlist is `nlist_64`, `n_value` unslid.
`LC_DYSYMTAB` {ilocalsym, nlocalsym, iextdefsym, nextdefsym, iundefsym...} separates locals; arm64e thumb bit not used.
Aliases: `_sin`/`_sinl` and `_sqrt`/`_sqrtl` share addresses. Fixed rule: among symbols at one address prefer an
exported (N_EXT) name, then the name without an `l` suffix when the other is that name plus `l`, then the lexically
smaller name; never depend on table order. Name lookup by address: sort defined N_SECT symbols plus function starts by address, binary search; the
function-start ULEB list (deltas from `__TEXT` vmaddr) names unsymbolicated functions `module+0x...`.

**Local symbols (old layout; not present here, not verified on this machine).** Older single-file caches keep local symbols
in the main file (`localSymbolsSize != 0`, no `symbolFileUUID`); newer split caches use `<main>.symbols`. The procedure
must read both that and `.symbols`, plus each image's own symtab.
`dyld_cache_local_symbols_info` {nlistOffset, nlistCount, stringsOffset, stringsSize, entriesOffset, entriesCount} all u32,
offsets relative to the info start, located at `localSymbolsOffset` in the main file (old single-file layout) or in the `.symbols` file (whose own header has the
`dyld_v1` magic; `ProcessAtlas.cpp` `SharedCache::localSymbols`, `SharedCacheLocals`). Entries: if `mappingOffset >=
offsetof(symbolFileUUID)` use `dyld_cache_local_symbols_entry_64` {dylibOffset u64, nlistStartIndex u32, nlistCount u32}
where dylibOffset is a VM offset from the cache base (add `sharedRegionStart` to get the image header address);
older caches use the 32-bit entry {dylibOffset u32 file offset, nlistStartIndex, nlistCount}
(`forEachLocalSymbolEntry`). Names: nlist_64 array from `nlistOffset`, `n_strx` is an offset into the strings chunk.
Per image: find the entry whose header address equals the image's, then use `[nlistStartIndex, +nlistCount)`.
Reading it is the same mmap, no root. Merge with the in-image symbols and look up as above.

## 3. Verified and not verified

Verified here: file list and sizes; header fields above against hexdump and `offsetof`; subcache stride 56 and suffix
paths (79 files opened); mapping translation (header, LC_ID_DYLIB, symtab of `libsystem_m` read and parsed); unnamed
function-start count vs `dyld_info`; local symbols in `libsystem_c` (997, `___findenv_locked`); running cache uuid, base and slide vs file;
mmap of everything is cheap.
Not verified: the stub ranges' contents and decoding; x86_64/Rosetta cache selection (no PAC, different
`sharedRegionStart`); the DriverKit cache; any `.symbols` file (none exists here; layout is from dyld source only); the Intel layout; that the
slide is the same for every boot (only that it is the same for every process this boot); an extra source of names for the
25 unnamed `libsystem_m` functions (not found: `lldb` printed nothing, atos prints only `(in libsystem_m.dylib) + 0`, `dyld_info` shows only offsets).
To check on another machine/OS: `ls <dir>/*.symbols`; `/tmp/dsc_spike -all` (count of images with in-image locals).

## 4. Recommended approach

`src/symbols/shared_cache.c`, about 450 lines of C99, read-only, no root:
1. Open `<dir>/dyld_shared_cache_<arch>`, check `uuid` against the SHARED_CACHE module event's UUID; if different
   (cache replaced by an update) report no names, never use the wrong file.
2. mmap each subcache listed (`PROT_READ`, `MAP_PRIVATE`; or `MAP_SHARED`) and the optional `.symbols`; for old single-file caches the local symbols info is in the main file at `localSymbolsOffset` (`localSymbolsSize != 0`); tolerate missing
   optional files. Do not read; do not hold file descriptors after mmap.
3. Build a sorted mapping table (101 entries) and use the sorted imagesText array. Register the whole region once
   (`0x180000000` + `sharedRegionSize`, with slide) and answer lookups with the image inside it (`SYM_DESC_SHARED_CACHE` in `symbols.h`).
4. Per image lazily: parse the header once, cache `{symtab, strtab, function-starts, local entry}` and a sorted array of
   (unslid address, name pointer) built on first lookup (about 1300 to 2300 symbols per hot library; up to 16 M for all).
5. Treat missing names as normal: report `module+0xoff` from function starts, and show "no names in this cache" in the
   symbol-settings panel for images like `libsystem_m`.
