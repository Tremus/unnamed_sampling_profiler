/* Module facts from the system for the macOS backend. See mac_images.h.
 * Layouts: the SDK's mach-o/dyld_images.h (dyld_all_image_infos,
 * dyld_image_info, dyld_uuid_info), mach/task_info.h (TASK_DYLD_INFO) and
 * mach-o/loader.h (mach_header_64, LC_UUID). */
#include "capture/macos/mac_images.h"

#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <mach-o/dyld_images.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>

/* Exported by libdyld, declared in dyld's private dyld_priv.h (see the probe
 * tools/spike/r2_cache_probe.c). Weak, so a libdyld without them leaves the
 * length unknown rather than failing to load. */
extern const void *_dyld_get_shared_cache_range(size_t *length) __attribute__((weak_import));
extern bool _dyld_get_shared_cache_uuid(uuid_t uuid) __attribute__((weak_import));
extern const char *dyld_shared_cache_file_path(void) __attribute__((weak_import));

#define IMAGES_MAX    65536u   /* infoArray and uuidArray entries believed */
#define CMDS_MAX      (64u << 10)
#define READ_TRIES    20       /* infoArray is NULL while dyld updates it */

int mac_own_shared_cache(uint8_t uuid[16], uint64_t *base, uint64_t *size, char *path, size_t path_cap)
{
    *base = *size = 0;
    memset(uuid, 0, 16);
    if (path_cap) path[0] = 0;
    if (!_dyld_get_shared_cache_range || !_dyld_get_shared_cache_uuid) return ENOENT;
    size_t len = 0;
    const void *b = _dyld_get_shared_cache_range(&len);
    uuid_t u;
    if (!b || !len || !_dyld_get_shared_cache_uuid(u)) return ENOENT;
    memcpy(uuid, u, 16);
    *base = (uint64_t)(uintptr_t)b;
    *size = len;
    const char *p = dyld_shared_cache_file_path ? dyld_shared_cache_file_path() : NULL;
    if (p && path_cap && strlen(p) < path_cap) memcpy(path, p, strlen(p) + 1);
    return 0;
}

/* ------------------------------------------------------- target memory */

static bool rd(task_t task, uint64_t addr, void *buf, size_t n)
{
    if (!addr || !n) return false;
    mach_vm_size_t got = 0;
    kern_return_t kr = mach_vm_read_overwrite(task, addr, n, (mach_vm_address_t)(uintptr_t)buf, &got);
    return kr == KERN_SUCCESS && got == n;
}

/* A NUL-terminated string of at most cap - 1 bytes; its length, 0 when it
 * cannot be read or is longer. Read in pieces that do not cross a page. */
static uint32_t rd_str(task_t task, uint64_t addr, char *out, size_t cap)
{
    size_t got = 0;
    while (addr && got + 1 < cap) {
        size_t piece = 256 - (size_t)(addr & 255);
        if (piece > cap - 1 - got) piece = cap - 1 - got;
        if (!rd(task, addr, out + got, piece)) break;
        for (size_t i = 0; i < piece; i++)
            if (out[got + i] == 0) return (uint32_t)(got + i);
        got += piece;
        addr += piece;
    }
    out[0] = 0;
    return 0;
}

/* LC_UUID of the image whose header is at addr; false when absent. */
static bool rd_uuid(task_t task, uint64_t addr, uint8_t uuid[16])
{
    struct mach_header_64 h;
    if (!rd(task, addr, &h, sizeof h) || h.magic != MH_MAGIC_64 || h.sizeofcmds > CMDS_MAX) return false;
    uint8_t *cmds = malloc(h.sizeofcmds ? h.sizeofcmds : 1); /* scratch, freed below */
    if (!cmds || !rd(task, addr + sizeof h, cmds, h.sizeofcmds)) {
        free(cmds);
        return false;
    }
    bool found = false;
    uint32_t off = 0;
    for (uint32_t i = 0; i < h.ncmds && off + sizeof(struct load_command) <= h.sizeofcmds; i++) {
        struct load_command lc;
        memcpy(&lc, cmds + off, sizeof lc);
        if (lc.cmdsize < sizeof lc || lc.cmdsize > h.sizeofcmds - off) break;
        if (lc.cmd == LC_UUID && lc.cmdsize >= sizeof(struct uuid_command)) {
            memcpy(uuid, cmds + off + offsetof(struct uuid_command, uuid), 16);
            found = true;
            break;
        }
        off += lc.cmdsize;
    }
    free(cmds);
    return found;
}

/* ------------------------------------------------------------- records */

typedef struct {
    int32_t    pid;
    uint64_t   time_ns;
    MacImageFn fn;
    void      *arg;
} Out;

static void images_send(const Out *o, uint64_t base, uint64_t size, const uint8_t *uuid, uint32_t flags, const char *path,
                 uint32_t path_len)
{
    uint64_t buf[(sizeof(EventModule) + PATH_LEN_MAX + 8) / 8];
    EventModule *e = (EventModule *)(void *)buf;
    if (path_len > PATH_LEN_MAX) path_len = PATH_LEN_MAX;
    size_t total = RECORD_PAD(sizeof *e + path_len);
    memset(buf, 0, total);
    e->h.size = (uint32_t)total;
    e->h.type = EVENT_MODULE_LOADED;
    e->time_ns = o->time_ns;
    e->base = base;
    e->size = size;
    e->pid = (uint32_t)o->pid;
    e->flags = flags | MODULE_AT_START;
    if (uuid) {
        static const uint8_t zero[16];
        if (memcmp(uuid, zero, 16) != 0) {
            memcpy(e->id, uuid, 16);
            e->id_kind = MODULE_ID_MACHO_UUID;
            e->id_len = 16;
        }
    }
    e->path_len = path_len;
    if (path_len) memcpy(e->path, path, path_len);
    o->fn(o->arg, &e->h);
}

static int cmp_uuid_info(const void *a, const void *b)
{
    uint64_t x = (uint64_t)(uintptr_t)((const struct dyld_uuid_info *)a)->imageLoadAddress;
    uint64_t y = (uint64_t)(uintptr_t)((const struct dyld_uuid_info *)b)->imageLoadAddress;
    return x < y ? -1 : x > y;
}

static const struct dyld_uuid_info *find_uuid(const struct dyld_uuid_info *u, size_t n, uint64_t addr)
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        uint64_t a = (uint64_t)(uintptr_t)u[mid].imageLoadAddress;
        if (a == addr) return &u[mid];
        if (a < addr) lo = mid + 1;
        else hi = mid;
    }
    return NULL;
}

#define HAS(field) (got >= offsetof(struct dyld_all_image_infos, field) + sizeof(((struct dyld_all_image_infos *)0)->field))

int mac_task_images(int32_t pid, uint64_t time_ns, MacImageFn fn, void *arg)
{
    task_t task = MACH_PORT_NULL;
    bool own = pid == getpid();
    if (own) {
        task = mach_task_self();
    } else {
        kern_return_t kr = task_for_pid(mach_task_self(), pid, &task);
        if (kr != KERN_SUCCESS) return kill(pid, 0) != 0 && errno == ESRCH ? ESRCH : EPERM;
    }
    int rc = EIO;
    struct dyld_image_info *infos = NULL;
    struct dyld_uuid_info *uuids = NULL;
    char *path = malloc(PATH_LEN_MAX + 1); /* scratch, freed below */
    if (!path) {
        rc = ENOMEM;
        goto out;
    }

    struct task_dyld_info di;
    mach_msg_type_number_t count = TASK_DYLD_INFO_COUNT;
    if (task_info(task, TASK_DYLD_INFO, (task_info_t)&di, &count) != KERN_SUCCESS) {
        rc = ESRCH;
        goto out;
    }
    if (di.all_image_info_format != TASK_DYLD_ALL_IMAGE_INFO_64 || !di.all_image_info_addr) goto out;

    struct dyld_all_image_infos all;
    size_t got = di.all_image_info_size < sizeof all ? (size_t)di.all_image_info_size : sizeof all;
    uint32_t n = 0;
    for (int tries = 0; tries < READ_TRIES; tries++) {
        memset(&all, 0, sizeof all);
        if (!rd(task, di.all_image_info_addr, &all, got)) goto out;
        n = all.infoArrayCount;
        if (n == 0 || all.infoArray) break;
        usleep(1000);
    }
    if (n > IMAGES_MAX || (n && !all.infoArray)) goto out;
    infos = calloc(n ? n : 1, sizeof *infos);
    if (!infos) {
        rc = ENOMEM;
        goto out;
    }
    if (n && !rd(task, (uint64_t)(uintptr_t)all.infoArray, infos, n * sizeof *infos)) goto out;

    size_t nu = HAS(uuidArray) && all.uuidArray ? (size_t)all.uuidArrayCount : 0;
    if (nu > IMAGES_MAX) nu = 0;
    uuids = calloc(nu ? nu : 1, sizeof *uuids);
    if (!uuids) {
        rc = ENOMEM;
        goto out;
    }
    if (nu && !rd(task, (uint64_t)(uintptr_t)all.uuidArray, uuids, nu * sizeof *uuids)) nu = 0;
    qsort(uuids, nu, sizeof *uuids, cmp_uuid_info);

    /* the process's own cache; its length only from ours with the same UUID */
    uint64_t cache_base = HAS(sharedCacheBaseAddress) ? (uint64_t)all.sharedCacheBaseAddress : 0;
    uint8_t cache_uuid[16] = { 0 };
    if (HAS(sharedCacheUUID)) memcpy(cache_uuid, all.sharedCacheUUID, 16);
    uint8_t own_uuid[16];
    uint64_t own_base, own_size;
    char own_path[1024];
    uint64_t cache_size = 0;
    const char *cache_path = "";
    if (cache_base && mac_own_shared_cache(own_uuid, &own_base, &own_size, own_path, sizeof own_path) == 0 &&
        memcmp(own_uuid, cache_uuid, 16) == 0) {
        cache_size = own_size;
        cache_path = own_path;
    }

    Out o = { pid, time_ns, fn, arg };
    uint64_t dyld = HAS(dyldImageLoadAddress) ? (uint64_t)(uintptr_t)all.dyldImageLoadAddress : 0;
    if (dyld) {
        uint8_t u[16] = { 0 };
        rd_uuid(task, dyld, u);
        uint32_t len = HAS(dyldPath) ? rd_str(task, (uint64_t)(uintptr_t)all.dyldPath, path, PATH_LEN_MAX + 1) : 0;
        images_send(&o, dyld, 0, u, 0, path, len);
    }
    bool region_sent = false;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t addr = (uint64_t)(uintptr_t)infos[i].imageLoadAddress;
        if (!addr || addr == dyld) continue;
        const struct dyld_uuid_info *u = find_uuid(uuids, nu, addr);
        bool in_cache = cache_base && addr >= cache_base &&
                        (cache_size ? addr - cache_base < cache_size : u == NULL);
        if (in_cache) {
            if (!region_sent)
                images_send(&o, cache_base, cache_size, cache_uuid, MODULE_SHARED_CACHE, cache_path,
                     (uint32_t)strlen(cache_path));
            region_sent = true;
            continue;
        }
        uint8_t uu[16] = { 0 };
        if (u) memcpy(uu, u->imageUUID, 16);
        else rd_uuid(task, addr, uu);
        uint32_t len = rd_str(task, (uint64_t)(uintptr_t)infos[i].imageFilePath, path, PATH_LEN_MAX + 1);
        images_send(&o, addr, 0, uu, 0, path, len);
    }
    rc = 0;
out:
    free(path);
    free(infos);
    free(uuids);
    if (!own && task != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), task);
    return rc;
}
