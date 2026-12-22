/* Shared-cache spike (docs/research/shared-cache.md): read the macOS dyld shared cache files directly, find an image, dump its segments,
 * symbol table and look for a symbol by name or address. Throwaway. No root needed.
 * Build: cc -O1 -o /tmp/dsc_spike tools/spike/dsc_spike.c
 * Usage: dsc_spike [-v] <install-name> [addr-hex | symbol-substring]
 * Layout sources: apple-oss-distributions/dyld include/mach-o/dyld_cache_format.h,
 * common/DyldSharedCache.cpp (hasLocalSymbolsInfo, forEachLocalSymbolEntry). Offsets below were
 * taken with offsetof() on that header. */
#include <fcntl.h>
#include <mach/mach.h>
#include <mach-o/dyld_images.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define DIR "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/"
#define BASE "dyld_shared_cache_arm64e"

typedef struct { uint64_t addr, size, foff; int file; } Map;
typedef struct { uint8_t *p; size_t len; } File;
static File files[128];
static int nfiles;
static Map maps[512];
static int nmaps;

static int map_file(const char *path)
{
  int fd = open(path, O_RDONLY);
  struct stat st;
  if (fd < 0 || fstat(fd, &st)) { perror(path); exit(1); }
  void *p = mmap(0, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
  if (p == MAP_FAILED) { perror("mmap"); exit(1); }
  close(fd);
  files[nfiles].p = p;
  files[nfiles].len = (size_t)st.st_size;
  return nfiles++;
}

static void add_file_maps(int f)
{
  uint8_t *h = files[f].p;
  uint32_t mo, mc;
  memcpy(&mo, h + 0x10, 4);
  memcpy(&mc, h + 0x14, 4);
  for (uint32_t i = 0; i < mc; i++) {
    uint64_t m[3];
    memcpy(m, h + mo + i * 32, 24); /* dyld_cache_mapping_info: address,size,fileOffset,maxProt,initProt */
    maps[nmaps++] = (Map){m[0], m[1], m[2], f};
  }
}

static const uint8_t *vm(uint64_t a)
{
  for (int i = 0; i < nmaps; i++)
    if (a >= maps[i].addr && a < maps[i].addr + maps[i].size)
      return files[maps[i].file].p + maps[i].foff + (a - maps[i].addr);
  return 0;
}

int main(int argc, char **argv)
{
  int verbose = argc > 1 && !strcmp(argv[1], "-v");
  if (verbose) { argc--; argv++; }
  if (argc < 2) { fprintf(stderr, "usage\n"); return 2; }
  int main_f = map_file(DIR BASE);
  uint8_t *h = files[main_f].p;
  uint32_t sao, sac, io, ic, mo;
  memcpy(&mo, h + 0x10, 4);
  memcpy(&sao, h + 0x188, 4);
  memcpy(&sac, h + 0x18c, 4);
  /* gate on mappingOffset: imagesOffset/Count at 0x1c0/0x1c4 only when the header is longer, else the old 0x18/0x1c */
  uint32_t io_at = mo > 0x1c0 ? 0x1c0 : 0x18;
  memcpy(&io, h + io_at, 4);
  memcpy(&ic, h + io_at + 4, 4);
  if (mo <= 0x188) sac = 0; /* no subcaches */
  uint64_t ls_off, ls_size;
  memcpy(&ls_off, h + 0x48, 8);
  memcpy(&ls_size, h + 0x50, 8);
  printf("mappingOffset %u (>=0x190 64-bit entries, >0x190 symbolFileUUID) subcaches %u images %u\n", mo, sac, ic);
  printf("localSymbolsOffset 0x%llx size 0x%llx symbolFileUUID %s\n", ls_off, ls_size,
         mo > 0x190 && memcmp(h + 0x190, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 16) ? "set" : "null");
  add_file_maps(main_f);
  for (uint32_t i = 0; i < sac; i++) { /* dyld_subcache_entry: uuid[16], cacheVMOffset, fileSuffix[32] = 56 bytes */
    char path[256];
    snprintf(path, sizeof path, DIR BASE "%s", (char *)h + sao + i * 56 + 24);
    add_file_maps(map_file(path));
  }
  size_t total = 0;
  for (int i = 0; i < nfiles; i++) total += files[i].len;
  printf("%d files, %zu bytes, %d mappings\n", nfiles, total, nmaps);

  if (!strcmp(argv[1], "-uuid")) { /* compare this process's cache identity (dyld_all_image_infos) with the file */
    struct task_dyld_info di; mach_msg_type_number_t n = TASK_DYLD_INFO_COUNT;
    task_info(mach_task_self(), TASK_DYLD_INFO, (task_info_t)&di, &n);
    const struct dyld_all_image_infos *ai = (void *)di.all_image_info_addr;
    printf("running: base 0x%lx slide 0x%lx uuid ", ai->sharedCacheBaseAddress, ai->sharedCacheSlide);
    for (int i = 0; i < 16; i++) printf("%02x", ai->sharedCacheUUID[i]);
    printf("\nfile:    base 0x%llx uuid ", *(uint64_t *)(h + 0xe0));
    for (int i = 0; i < 16; i++) printf("%02x", h[0x58 + i]);
    printf("\n");
    return 0;
  }
  if (!strcmp(argv[1], "-all")) { /* count images whose own LC_DYSYMTAB has local symbols */
    int withlocals = 0; uint64_t nl_total = 0;
    for (uint32_t i = 0; i < ic; i++) {
      uint64_t a; memcpy(&a, h + io + i * 32, 8);
      const uint8_t *m = vm(a), *l = m + 32; uint32_t n; memcpy(&n, m + 16, 4);
      for (uint32_t k = 0; k < n; k++) {
        uint32_t cmd, sz; memcpy(&cmd, l, 4); memcpy(&sz, l + 4, 4);
        if (cmd == LC_DYSYMTAB) { uint32_t nloc; memcpy(&nloc, l + 12, 4); if (nloc) { withlocals++; nl_total += nloc; } }
        l += sz;
      }
    }
    printf("images with local symbols in their own symtab: %d of %u (%llu symbols)\n", withlocals, ic, nl_total);
    return 0;
  }
  /* image lookup by install name (dyld_cache_image_info: address, modTime, inode, pathFileOffset, pad) */
  uint64_t img = 0;
  for (uint32_t i = 0; i < ic; i++) {
    uint8_t *e = h + io + i * 32;
    uint64_t a; uint32_t po;
    memcpy(&a, e, 8);
    memcpy(&po, e + 24, 4);
    if (!strcmp((char *)h + po, argv[1])) { img = a; break; }
  }
  if (!img) { printf("image not found\n"); return 1; }
  const uint8_t *mh = vm(img);
  struct mach_header_64 hdr;
  memcpy(&hdr, mh, sizeof hdr);
  printf("image %s header at 0x%llx ncmds %u\n", argv[1], img, hdr.ncmds);
  const uint8_t *lc = mh + sizeof hdr;
  struct symtab_command st = {0};
  struct linkedit_data_command fs = {0};
  uint64_t text_vm = 0;
  uint64_t le_vm = 0, le_fileoff = 0;
  for (uint32_t i = 0; i < hdr.ncmds; i++) {
    struct load_command c;
    memcpy(&c, lc, sizeof c);
    if (c.cmd == LC_ID_DYLIB) printf("LC_ID_DYLIB %s\n", (char *)lc + 24);
    if (c.cmd == LC_SEGMENT_64) {
      struct segment_command_64 s;
      memcpy(&s, lc, sizeof s);
      printf("  seg %-16.16s vm 0x%llx size 0x%llx fileoff 0x%llx\n", s.segname, s.vmaddr, s.vmsize, s.fileoff);
      if (!strncmp(s.segname, "__LINKEDIT", 16)) { le_vm = s.vmaddr; le_fileoff = s.fileoff; }
    }
    if (c.cmd == LC_SYMTAB) memcpy(&st, lc, sizeof st);
    if (c.cmd == LC_FUNCTION_STARTS) memcpy(&fs, lc, sizeof fs);
    if (c.cmd == LC_SEGMENT_64 && !strncmp((char *)lc + 8, "__TEXT", 16)) text_vm = *(uint64_t *)(lc + 24);
    if (c.cmd == LC_DYSYMTAB && verbose) {
      struct dysymtab_command d;
      memcpy(&d, lc, sizeof d);
      printf("  dysymtab ilocal %u nlocal %u iext %u next %u iundef %u\n", d.ilocalsym, d.nlocalsym, d.iextdefsym, d.nextdefsym, d.iundefsym);
    }
    lc += c.cmdsize;
  }
  printf("LC_SYMTAB symoff 0x%x nsyms %u stroff 0x%x strsize %u (linkedit vm 0x%llx fileoff 0x%llx)\n", st.symoff, st.nsyms,
         st.stroff, st.strsize, le_vm, le_fileoff);
  const struct nlist_64 *nl = (const void *)vm(le_vm + (st.symoff - le_fileoff));
  const char *str = (const char *)vm(le_vm + (st.stroff - le_fileoff));
  if (!nl || !str) { printf("symtab not mapped\n"); return 1; }
  int ext = 0, loc = 0;
  for (uint32_t i = 0; i < st.nsyms; i++) {
    int e = nl[i].n_type & N_EXT;
    if ((nl[i].n_type & N_TYPE) != N_SECT) continue;
    e ? ext++ : loc++;
    if (argc > 2 && (e || 1)) {
      char *end;
      uint64_t want = strtoull(argv[2], &end, 16);
      if (*end == 0 && want && want == nl[i].n_value) printf("addr match: %s%s\n", str + nl[i].n_un.n_strx, e ? "" : " (local)");
      else if (*end && strstr(str + nl[i].n_un.n_strx, argv[2]))
        printf("  %s 0x%llx %s\n", e ? "ext  " : "LOCAL", nl[i].n_value, str + nl[i].n_un.n_strx);
    }
  }
  /* functions from LC_FUNCTION_STARTS (ULEB deltas from __TEXT) that no defined symbol covers exactly */
  if (fs.datasize) {
    const uint8_t *p = vm(le_vm + (fs.dataoff - le_fileoff)), *end = p + fs.datasize;
    uint64_t a = text_vm;
    int n = 0, unnamed = 0;
    while (p < end && *p) {
      uint64_t d = 0; int sh = 0;
      do { d |= (uint64_t)(*p & 0x7f) << sh; sh += 7; } while (*p++ & 0x80);
      a += d; n++;
      int found = 0;
      for (uint32_t i = 0; i < st.nsyms && !found; i++)
        found = (nl[i].n_type & N_TYPE) == N_SECT && (nl[i].n_value & ~1ull) == a;
      if (!found) { unnamed++; printf("  function start 0x%llx (+0x%llx) has no symbol\n", a, a - text_vm); }
    }
    printf("function starts %d, without a symbol %d\n", n, unnamed);
  }
  printf("in-image symtab: %d external, %d local defined symbols\n", ext, loc);
  return 0;
}
