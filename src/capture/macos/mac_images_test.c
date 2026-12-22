/* Tests of mac_images.c on the test process itself, which needs no
 * root: its own task port, its own dyld image list and shared cache. macOS
 * only. */
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <mach-o/dyld.h>

#include "capture/macos/mac_images.h"

static int failures;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

#define RECS_MAX 4096

typedef struct {
    uint64_t base, size, time;
    uint32_t pid, flags, id_kind;
    uint8_t  uuid[16];
    char     path[256];
} Img;

static Img    imgs[RECS_MAX];
static size_t nimg;
static bool   sizes_ok = true;

static void on_img(void *arg, const RecordHeader *h)
{
    (void)arg;
    const EventModule *e = (const EventModule *)(const void *)h;
    if (e->h.type != EVENT_MODULE_LOADED || e->h.size != RECORD_PAD(sizeof *e + e->path_len)) sizes_ok = false;
    if (nimg >= RECS_MAX) return;
    Img *m = &imgs[nimg++];
    memset(m, 0, sizeof *m);
    m->base = e->base;
    m->size = e->size;
    m->time = e->time_ns;
    m->pid = e->pid;
    m->flags = e->flags;
    m->id_kind = e->id_len == 16 ? e->id_kind : MODULE_ID_NONE;
    memcpy(m->uuid, e->id, 16);
    if (e->path_len < sizeof m->path) memcpy(m->path, e->path, e->path_len);
}

int test_macos_images(void)
{
    failures = 0;
    uint8_t cu[16];
    uint64_t cbase, csize;
    char cpath[1024];
    CHECK(mac_own_shared_cache(cu, &cbase, &csize, cpath, sizeof cpath) == 0);
    Dl_info di;
    double (*volatile fsin)(double) = sin; /* an address in libsystem_m, in the cache */
    CHECK(dladdr((const void *)fsin, &di) != 0);
    uint64_t libm = (uint64_t)(uintptr_t)di.dli_fbase;
    CHECK(cbase && csize && libm >= cbase && libm - cbase < csize);
    CHECK(cpath[0] == '/' && strstr(cpath, "dyld_shared_cache") != NULL);

    nimg = 0;
    CHECK(mac_task_images(getpid(), 1234, on_img, NULL) == 0);
    CHECK(sizes_ok && nimg >= 3); /* dyld, main, region at least */
    size_t regions = 0, main_at = RECS_MAX, region_at = RECS_MAX;
    uint64_t main_base = (uint64_t)(uintptr_t)_dyld_get_image_header(0);
    for (size_t i = 0; i < nimg; i++) {
        const Img *m = &imgs[i];
        CHECK(m->pid == (uint32_t)getpid() && m->time == 1234 && (m->flags & MODULE_AT_START));
        CHECK(m->base != libm); /* cache images are covered by the region */
        if (m->flags & MODULE_SHARED_CACHE) {
            regions++;
            region_at = i;
            CHECK(m->base == cbase && m->size == csize && memcmp(m->uuid, cu, 16) == 0 && strcmp(m->path, cpath) == 0);
        }
        if (m->base == main_base) {
            main_at = i;
            /* dyld's list may hold the path as exec'd, not resolved: compare names */
            const char *want = strrchr(_dyld_get_image_name(0), '/'), *have = strrchr(m->path, '/');
            CHECK((m->id_kind == MODULE_ID_MACHO_UUID) && want && have && strcmp(want, have) == 0);
        }
    }
    CHECK(regions == 1 && main_at < nimg && region_at < nimg);
    /* dyld first, outside the load order; it is in the cache on this OS */
    CHECK(strcmp(imgs[0].path, "/usr/lib/dyld") == 0 && (imgs[0].id_kind == MODULE_ID_MACHO_UUID) &&
          !(imgs[0].flags & MODULE_SHARED_CACHE));
    printf("test_macos_images: %zu images, main at %zu, region at %zu, dyld at 0x%llx\n", nimg, main_at, region_at,
           (unsigned long long)imgs[0].base);

    /* someone else's process without root: refused; a pid that does not exist */
    if (geteuid() != 0) CHECK(mac_task_images(1, 0, on_img, NULL) == EPERM);
    CHECK(mac_task_images(0x7ffffff0, 0, on_img, NULL) == ESRCH);
    return failures;
}
