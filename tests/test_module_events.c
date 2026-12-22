/* Decoding a recorded trace (build/trace_1k.kdraw and
 * trace_10k.kdraw) yields a module event for spike_target whose range
 * holds the sampled burn_sin addresses. The range's size comes from the image
 * file, read here as the user the way the GUI does (the helper never
 * opens a trace-supplied path). The burn_sin count must equal the spike's
 * report, which named functions with the task port, so the module base is
 * checked against an independent source. Also: the on-disk dyld is loaded at
 * the exec and unloaded later, the first samples land in it, one
 * shared-cache region per process, and the stream stays in time order.
 * Skipped with a message when the recordings or the binary are absent or the
 * binary was rebuilt since (UUID differs). */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base/arena.h"
#include "capture/macos/decode.h"
#include "capture/macos/kdraw_replay.h"
#include "symbols/macho.h"

#ifndef KDRAW_DIR
#define KDRAW_DIR "build"
#endif

static int failures;

#define CHECK(cond) \
    do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

#define MODS_MAX    256
#define SAMPLES_MAX 200000

typedef struct {
    uint16_t type;
    uint64_t time, base;
    uint32_t pid, flags, id_kind;
    uint8_t  uuid[16];
    char     path[1100];
} Mod;

typedef struct {
    uint64_t time, leaf;
    uint32_t pid;
    bool     on_cpu;
} Smp;

typedef struct {
    uint32_t target;
    size_t   nmods, nsmp;
    Mod      mods[MODS_MAX];
    Smp     *smp;
    uint64_t last, exec_ns; /* exec_ns: the target's latest EVENT_PROCESS_EXEC */
    bool     order_ok;
} Got;

static void on_rec(void *user, const RecordHeader *h)
{
    Got *g = user;
    uint64_t t;
    memcpy(&t, (const uint8_t *)h + sizeof *h, 8);
    if (t < g->last) g->order_ok = false;
    g->last = t;
    if (h->type == EVENT_CAPTURE_STARTED) {
        g->target = ((const EventCaptureStarted *)(const void *)h)->pid;
    } else if (h->type == EVENT_MODULE_LOADED || h->type == EVENT_MODULE_UNLOADED) {
        const EventModule *e = (const EventModule *)(const void *)h;
        if (g->nmods >= MODS_MAX) return;
        Mod *m = &g->mods[g->nmods++];
        memset(m, 0, sizeof *m);
        m->type = h->type;
        m->time = t;
        m->base = e->base;
        m->pid = e->pid;
        m->flags = e->flags;
        m->id_kind = e->id_len == 16 ? e->id_kind : MODULE_ID_NONE;
        memcpy(m->uuid, e->id, 16);
        if (e->path_len < sizeof m->path) memcpy(m->path, e->path, e->path_len);
    } else if (h->type == EVENT_PROCESS_EXEC) {
        if (((const EventProcessExec *)(const void *)h)->pid == g->target) g->exec_ns = t;
    } else if (h->type == EVENT_SAMPLE) {
        const EventSample *e = (const EventSample *)(const void *)h;
        if (g->nsmp >= SAMPLES_MAX || e->frame_count == 0) return;
        Smp *s = &g->smp[g->nsmp++];
        s->time = t;
        s->leaf = e->frames[0];
        s->pid = e->pid;
        s->on_cpu = e->kind == SAMPLE_ON_CPU;
    }
}

static bool ends_with(const char *s, const char *tail)
{
    size_t a = strlen(s), b = strlen(tail);
    return a >= b && strcmp(s + a - b, tail) == 0;
}

/* The self-sample count of `func` in the spike's report (top functions). */
static long report_count(const char *path, const char *func)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[512];
    long n = -1;
    while (fgets(line, sizeof line, f)) {
        float pct;
        long cnt;
        char name[128], mod[128];
        if (sscanf(line, " %f%% %ld %127s %127s", &pct, &cnt, name, mod) == 4 && strcmp(name, func) == 0) {
            n = cnt;
            break;
        }
    }
    fclose(f);
    return n;
}

/* The image's span from its header (segments other than __PAGEZERO), as the
 * GUI fills EventModule.size. 0 when the file is not that image. */
static uint64_t image_span(const char *path, const uint8_t uuid[16], MachO *m, Arena *a)
{
    MachOWant w;
    memset(&w, 0, sizeof w);
    w.uuid = uuid;
    if (macho_open(m, path, &w, a) != MACHO_OK) return 0;
    if (!m->has_uuid || memcmp(m->uuid, uuid, 16) != 0) {
        macho_close(m);
        return 0;
    }
    uint64_t end = 0;
    for (uint32_t i = 0; i < m->nsegs; i++) {
        const MachOSegment *s = &m->segs[i];
        if (s->vmaddr < m->image_base) continue; /* __PAGEZERO */
        if (s->vmaddr + s->vmsize > end) end = s->vmaddr + s->vmsize;
    }
    return end > m->image_base ? end - m->image_base : 0;
}

static void test_trace(const char *name)
{
    char raw[1024], rep[1024];
    snprintf(raw, sizeof raw, "%s/%s.kdraw", KDRAW_DIR, name);
    snprintf(rep, sizeof rep, "%s/%s.txt", KDRAW_DIR, name);
    Got *g = calloc(1, sizeof *g); /* test scratch */
    if (!g) { CHECK(0); return; }
    g->smp = calloc(SAMPLES_MAX, sizeof *g->smp);
    g->order_ok = true;
    KdrawInfo info;
    KdrawStatus st = g->smp ? kdraw_replay(raw, on_rec, g, &info) : KDRAW_MEMORY;
    if (st == KDRAW_ABSENT) {
        printf("test_module_events: %s absent, skipped (record it with tools/spike/kperf_spike)\n", raw);
        goto out;
    }
    CHECK(st == KDRAW_OK);
    if (st != KDRAW_OK) goto out;
    CHECK(g->order_ok);

    /* the target's module events, in order */
    const Mod *disk_dyld = NULL, *disk_unload = NULL, *main_mod = NULL, *region = NULL;
    size_t regions = 0, i_dyld = 0, i_unload = 0, i_main = 0, i_region = 0;
    for (size_t i = 0; i < g->nmods; i++) {
        const Mod *m = &g->mods[i];
        if (m->pid != info.pid) continue;
        if (m->flags & MODULE_SHARED_CACHE) {
            regions++;
            if (!region) { region = m; i_region = i; }
        } else if (m->type == EVENT_MODULE_LOADED && !disk_dyld && strcmp(m->path, "/usr/lib/dyld") == 0) {
            disk_dyld = m;
            i_dyld = i;
        } else if (m->type == EVENT_MODULE_UNLOADED && disk_dyld && m->base == disk_dyld->base && !disk_unload) {
            disk_unload = m;
            i_unload = i;
        } else if (m->type == EVENT_MODULE_LOADED && ends_with(m->path, "/spike_target") && !main_mod) {
            main_mod = m;
            i_main = i;
        }
    }
    CHECK(regions == 1);
    bool slow_exec = disk_dyld && !disk_unload && main_mod && region && disk_dyld->time - g->exec_ns >= DECODE_HOLD_NS;
    if (slow_exec) {
        /* The decoder holds a place for the on-disk dyld's load at the exec
         * and drops it when the dyld's UNMAP comes DECODE_HOLD_NS or more of
         * trace time later (decode.h): after such a slow exec (here the first
         * module event, the in-cache dyld, is that late) there is no on-disk
         * dyld load and unload, by design. Only the rest is checked. */
        printf("test_module_events: %s: exec to the first module event %.1f ms (hold limit %.0f ms), on-disk dyld not expected\n",
               name, (double)(disk_dyld->time - g->exec_ns) / 1e6, (double)DECODE_HOLD_NS / 1e6);
        CHECK(i_dyld < i_main && i_main < i_region);
        CHECK(disk_dyld->time <= main_mod->time && main_mod->id_kind == MODULE_ID_MACHO_UUID);
        CHECK(region->base != 0 && region->id_kind == MODULE_ID_MACHO_UUID);
    } else {
        CHECK(disk_dyld && disk_unload && main_mod && region);
        if (!disk_dyld || !disk_unload || !main_mod || !region) goto out;
        /* dyld first, unloaded before the batch; main before the region (main is
         * not in the cache, libSystem is the first cache image of the batch) */
        CHECK(i_dyld < i_unload && i_unload < i_main && i_main < i_region);
        CHECK(disk_dyld->time < disk_unload->time && disk_unload->time < main_mod->time);
        CHECK(main_mod->id_kind == MODULE_ID_MACHO_UUID && disk_dyld->id_kind == MODULE_ID_MACHO_UUID);
        CHECK(region->base != 0 && region->id_kind == MODULE_ID_MACHO_UUID);
    }

    Arena a;
    CHECK(arena_init(&a, (size_t)64 << 20));

    /* the first samples ran in the on-disk dyld before its UNMAP */
    MachO dm;
    uint64_t dyld_span = 0;
    if (!slow_exec) dyld_span = image_span("/usr/lib/dyld", disk_dyld->uuid, &dm, &a);
    if (slow_exec) {
        /* no on-disk dyld in this trace */
    } else if (!dyld_span) {
        printf("test_module_events: /usr/lib/dyld has another UUID than %s's, dyld range not checked\n", name);
    } else {
        macho_close(&dm);
        size_t in_dyld = 0, before_exec = 0;
        for (size_t i = 0; i < g->nsmp; i++) {
            const Smp *s = &g->smp[i];
            if (s->pid != info.pid || s->leaf < disk_dyld->base || s->leaf - disk_dyld->base >= dyld_span) continue;
            if (s->time < disk_dyld->time) before_exec++;
            if (s->time < disk_unload->time) in_dyld++;
        }
        CHECK(in_dyld > 0 && before_exec == 0);
        printf("test_module_events: %s: %zu samples in the on-disk dyld before its unload\n", name, in_dyld);
    }

#ifdef SPIKE_TARGET_PATH
    MachO mm;
    uint64_t span = image_span(SPIKE_TARGET_PATH, main_mod->uuid, &mm, &a);
    if (!span) {
        printf("test_module_events: %s is not the binary %s recorded (rebuilt?), burn_sin not checked\n",
               SPIKE_TARGET_PATH, name);
    } else {
        uint64_t lo = 0, hi = 0;
        for (uint32_t i = 0; i < mm.nsyms; i++)
            if (strcmp(mm.syms[i].name, "_burn_sin") == 0) lo = mm.syms[i].offset;
        for (uint32_t i = 0; i < mm.nfunc_starts; i++)
            if (mm.func_starts[i] == lo) hi = macho_function_end(&mm, i);
        macho_close(&mm);
        CHECK(lo != 0 && hi > lo && hi <= span);
        size_t in_burn = 0, outside = 0;
        for (size_t i = 0; i < g->nsmp; i++) {
            const Smp *s = &g->smp[i];
            if (s->pid != info.pid || !s->on_cpu || s->leaf < main_mod->base) continue;
            uint64_t off = s->leaf - main_mod->base;
            if (off >= lo && off < hi) {
                in_burn++;
                if (s->time < main_mod->time || off >= span) outside++;
            }
        }
        long want = report_count(rep, "burn_sin");
        printf("test_module_events: %s: spike_target at 0x%llx size 0x%llx, %zu burn_sin samples (spike: %ld)\n",
               name, (unsigned long long)main_mod->base, (unsigned long long)span, in_burn, want);
        CHECK(in_burn > 0 && outside == 0);
        if (want >= 0) CHECK((long)in_burn == want);
    }
#else
    printf("test_module_events: no spike_target on this platform, burn_sin not checked\n");
#endif
    arena_release(&a);
out:
    free(g->smp);
    free(g);
}

int test_module_events(void)
{
    failures = 0;
    test_trace("trace_1k");
    test_trace("trace_10k");
    return failures;
}
