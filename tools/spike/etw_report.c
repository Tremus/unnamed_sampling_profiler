/*
 * etw_report.c - throwaway spike: offline analysis of a raw file written by etw_spike -o.
 * Checks the spike's claims on Windows: sample count against the target's on-CPU time
 * times the rate, burn_sin : burn_sqrt, who wakes the waiter, the top wait stacks, what marks a
 * wake-up made in a DPC or interrupt, whether Thread/SetName appears; plus per-thread samples per
 * second of on-CPU time (the spinner runs) and event volume (the top-rate runs). Runs unelevated.
 *
 * Build:  cmake --build build --target etw_report   (clang-cl, Ninja; links dbghelp)
 * Run:    build\etw_report <file.raw>      prints the analysis, then the list of spike runs
 *         build\etw_report -runs           prints only the list of spike runs
 *
 * The file format is described at the top of etw_spike.c (ETWRAWS1). Payload layouts are the
 * documented MOF classes of the NT kernel logger (learn.microsoft.com: "PerfInfo_SampledProfile",
 * "StackWalk_Event", "CSwitch", "ReadyThread", "Thread_TypeGroup1", "Image_Load", "DPC", "ISR",
 * "Thread_SetName"), x64 pointer size; the type table at the top of the output lists every
 * version and payload size seen, so a layout that moved shows up there first.
 * Names come from DbgHelp over the target's images (tool only; the product has its own PDB reader).
 */

#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <evntcons.h>
#include <dbghelp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/* ---------------------------------------------------------------- GUIDs (as in etw_spike.c) */

static const GUID g_guid_process    = { 0x3d6fa8d0, 0xfe05, 0x11d0, { 0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c } };
static const GUID g_guid_thread     = { 0x3d6fa8d1, 0xfe05, 0x11d0, { 0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c } };
static const GUID g_guid_image      = { 0x2cb15d1d, 0x5fc1, 0x11d2, { 0xab, 0xe1, 0x00, 0xa0, 0xc9, 0x11, 0xf5, 0x18 } };
static const GUID g_guid_perfinfo   = { 0xce1dbfb4, 0x137e, 0x4da6, { 0x87, 0xb0, 0x3f, 0x59, 0xaa, 0x10, 0x2c, 0xbc } };
static const GUID g_guid_stackwalk  = { 0xdef2fe46, 0x7bd6, 0x4b80, { 0xbd, 0x94, 0xf5, 0x7f, 0xe2, 0x0d, 0x0c, 0xe3 } };
static const GUID g_guid_eventtrace = { 0x68fdd900, 0x4a3e, 0x11d1, { 0x84, 0xf4, 0x00, 0x00, 0xf8, 0x04, 0x64, 0xe3 } };
static const GUID g_guid_rt_lost    = { 0x6a399ae0, 0x4bc6, 0x4de9, { 0x87, 0x0b, 0x36, 0x57, 0xf8, 0x94, 0x7e, 0x7e } };

enum { K_OTHER, K_PROCESS, K_THREAD, K_IMAGE, K_PERFINFO, K_STACK, K_EVENTTRACE, K_LOST, K_COUNT };

/* Opcodes. Thread: 1 Start, 2 End, 3 DCStart, 4 DCEnd, 36 CSwitch, 50 ReadyThread, 72 SetName.
 * PerfInfo: 46 SampledProfile, 50 ISR-MSI, 66 ThreadedDPC, 67 ISR, 68 DPC, 69 TimerDPC.
 * Image: 2 UnLoad, 3 DCStart, 4 DCEnd, 10 Load. StackWalk: 32 Stack. */

static const char *event_name(int kind, unsigned op)
{
    switch (kind) {
    case K_PROCESS:
        switch (op) {
        case 1: return "Process/Start";
        case 2: return "Process/End";
        case 3: return "Process/DCStart";
        case 4: return "Process/DCEnd";
        case 39: return "Process/Defunct";
        }
        return "Process/?";
    case K_THREAD:
        switch (op) {
        case 1: return "Thread/Start";
        case 2: return "Thread/End";
        case 3: return "Thread/DCStart";
        case 4: return "Thread/DCEnd";
        case 36: return "Thread/CSwitch";
        case 50: return "Thread/ReadyThread";
        case 72: return "Thread/SetName";
        }
        return "Thread/?";
    case K_IMAGE:
        switch (op) {
        case 2: return "Image/UnLoad";
        case 3: return "Image/DCStart";
        case 4: return "Image/DCEnd";
        case 10: return "Image/Load";
        }
        return "Image/?";
    case K_PERFINFO:
        switch (op) {
        case 46: return "PerfInfo/SampledProfile";
        case 50: return "PerfInfo/ISR-MSI";
        case 66: return "PerfInfo/ThreadedDPC";
        case 67: return "PerfInfo/ISR";
        case 68: return "PerfInfo/DPC";
        case 69: return "PerfInfo/TimerDPC";
        }
        return "PerfInfo/?";
    case K_STACK: return op == 32 ? "StackWalk/Stack" : "StackWalk/?";
    case K_EVENTTRACE: return op == 0 ? "EventTrace/Header" : "EventTrace/?";
    case K_LOST:
        switch (op) {
        case 32: return "RT_LostEvent/Event";
        case 33: return "RT_LostEvent/Buffer";
        case 34: return "RT_LostEvent/Metadata";
        }
        return "RT_LostEvent/?";
    }
    return "?";
}

/* ---------------------------------------------------------------- little readers */

static uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static void *xcalloc(size_t n, size_t size)
{
    void *p = calloc(n ? n : 1, size);
    if (!p) {
        fprintf(stderr, "out of memory\n");
        exit(1);
    }
    return p;
}

/* ---------------------------------------------------------------- hash map (u64, u32) -> u64 */

typedef struct {
    uint64_t a, v;
    uint32_t b, used;
} Slot;

typedef struct {
    Slot  *s;
    size_t cap, n;
} Map;

static size_t map_hash(uint64_t a, uint32_t b)
{
    uint64_t h = (a ^ ((uint64_t)b << 32 | b)) * 0x9e3779b97f4a7c15ull;
    return (size_t)(h ^ h >> 29);
}

static uint64_t *map_find(const Map *m, uint64_t a, uint32_t b)
{
    if (!m->cap) return NULL;
    for (size_t i = map_hash(a, b) & (m->cap - 1);; i = (i + 1) & (m->cap - 1)) {
        Slot *s = &m->s[i];
        if (!s->used) return NULL;
        if (s->a == a && s->b == b) return &s->v;
    }
}

/* Value of a new key starts at 0; *fresh says whether it was new. */
static uint64_t *map_put(Map *m, uint64_t a, uint32_t b, bool *fresh)
{
    if ((m->n + 1) * 2 > m->cap) {
        Map g = { xcalloc(m->cap ? m->cap * 2 : 1024, sizeof(Slot)), m->cap ? m->cap * 2 : 1024, 0 };
        for (size_t i = 0; i < m->cap; i++)
            if (m->s[i].used) *map_put(&g, m->s[i].a, m->s[i].b, NULL) = m->s[i].v;
        free(m->s);
        *m = g;
    }
    for (size_t i = map_hash(a, b) & (m->cap - 1);; i = (i + 1) & (m->cap - 1)) {
        Slot *s = &m->s[i];
        if (!s->used) {
            *s = (Slot){ a, 0, b, 1 };
            m->n++;
            if (fresh) *fresh = true;
            return &s->v;
        }
        if (s->a == a && s->b == b) {
            if (fresh) *fresh = false;
            return &s->v;
        }
    }
}

/* ---------------------------------------------------------------- records */

typedef struct {
    const uint8_t *data;  /* user data */
    uint64_t       ts;    /* raw QPC */
    uint32_t       htid, hpid;
    uint16_t       len, cpu, hflags;
    uint8_t        kind, op, ver;
    int32_t        stack; /* event: first paired StackWalk record, -1 */
    int32_t        next;  /* StackWalk: the next StackWalk paired with the same event, -1 */
} Rec;

static Rec     *g_rec;
static size_t   g_nrec;
static double   g_qpc_to_s;
static uint32_t g_target_pid, g_interval_set, g_interval_old, g_requested_hz, g_options, g_cpu_count;

static int kind_of(const GUID *g)
{
    if (!memcmp(g, &g_guid_process, sizeof *g)) return K_PROCESS;
    if (!memcmp(g, &g_guid_thread, sizeof *g)) return K_THREAD;
    if (!memcmp(g, &g_guid_image, sizeof *g)) return K_IMAGE;
    if (!memcmp(g, &g_guid_perfinfo, sizeof *g)) return K_PERFINFO;
    if (!memcmp(g, &g_guid_stackwalk, sizeof *g)) return K_STACK;
    if (!memcmp(g, &g_guid_eventtrace, sizeof *g)) return K_EVENTTRACE;
    if (!memcmp(g, &g_guid_rt_lost, sizeof *g)) return K_LOST;
    return K_OTHER;
}

static bool load(const wchar_t *path)
{
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "%ls: cannot open (error %lu)\n", path, GetLastError());
        return false;
    }
    LARGE_INTEGER size;
    GetFileSizeEx(f, &size);
    uint8_t *buf = xcalloc((size_t)size.QuadPart + 8, 1);
    size_t got = 0;
    while (got < (size_t)size.QuadPart) {
        DWORD n = 0, want = (DWORD)min((size_t)size.QuadPart - got, (size_t)1 << 30);
        if (!ReadFile(f, buf + got, want, &n, NULL) || n == 0) break;
        got += n;
    }
    CloseHandle(f);
    if (got < 64 || memcmp(buf, "ETWRAWS1", 8) != 0 || rd32(buf + 8) != 1) {
        fprintf(stderr, "%ls: not an ETWRAWS1 version 1 file\n", path);
        return false;
    }
    uint32_t hdr = rd32(buf + 12);
    uint64_t freq = rd64(buf + 16);
    g_qpc_to_s = 1.0 / (double)freq;
    g_target_pid = rd32(buf + 24);
    g_requested_hz = rd32(buf + 28);
    g_interval_old = rd32(buf + 32);
    g_interval_set = rd32(buf + 36);
    g_options = rd32(buf + 44);
    g_cpu_count = rd32(buf + 56);
    printf("file %ls: %.1f MB, QPC %llu Hz, target pid %u, rate asked %u Hz, interval was %u, set (read back) %u"
           " (%.1f Hz), CSwitch stacks %s%s, %u CPUs\n",
           path, got / 1048576.0, (unsigned long long)freq, g_target_pid, g_requested_hz, g_interval_old,
           g_interval_set, g_interval_set ? 1e7 / g_interval_set : 0.0, (g_options & 1) ? "on" : "off (-W)",
           (g_options & 2) ? ", one buffer (-P)" : "", g_cpu_count);
    if (g_target_pid == 0 || g_interval_set == 0)
        printf("note: target pid or interval is 0: no target, or the run was cut short\n");

    size_t cap = 1 << 16;
    g_rec = xcalloc(cap, sizeof *g_rec);
    size_t at = hdr, bad = 0;
    while (at + 96 <= got) {
        const uint8_t *p = buf + at;
        uint32_t fsize = rd32(p);
        if (fsize < 96 || (fsize & 7) || at + fsize > got) {
            bad++;
            break;
        }
        uint16_t ext = rd16(p + 4), ulen = rd16(p + 6);
        EVENT_HEADER eh;
        memcpy(&eh, p + 8, sizeof eh);
        size_t u = 96;
        for (uint16_t i = 0; i < ext && u + 8 <= fsize; i++) u += 8 + ((rd16(p + u + 2) + 7u) & ~7u);
        if (u + ulen > fsize) {
            bad++;
            break;
        }
        if (g_nrec == cap) {
            Rec *n = xcalloc(cap * 2, sizeof *n);
            memcpy(n, g_rec, cap * sizeof *n);
            free(g_rec);
            g_rec = n;
            cap *= 2;
        }
        Rec *r = &g_rec[g_nrec++];
        r->data = p + u;
        r->len = ulen;
        r->ts = (uint64_t)eh.TimeStamp.QuadPart;
        r->htid = eh.ThreadId;
        r->hpid = eh.ProcessId;
        r->hflags = eh.Flags;
        r->cpu = (eh.Flags & EVENT_HEADER_FLAG_PROCESSOR_INDEX) ? rd16(p + 88) : p[88];
        r->kind = (uint8_t)kind_of(&eh.ProviderId);
        r->op = eh.EventDescriptor.Opcode;
        r->ver = eh.EventDescriptor.Version;
        r->stack = -1;
        r->next = -1;
        at += fsize;
    }
    printf("%zu records%s\n", g_nrec, bad ? "; the file ends in a broken frame (cut short?)" : "");
    return true;
}

static double secs(uint64_t ticks) { return ticks * g_qpc_to_s; }

/* ---------------------------------------------------------------- payload decoders */

/* PerfInfo_SampledProfile: InstructionPointer ptr @0, ThreadId u32 @8, Count u16 @12,
 * flags byte @14 (bit 0 ExecutingDPC, bit 1 ExecutingISR, as PerfView's TraceEvent reads it). */
static bool sp_ok(const Rec *r) { return r->kind == K_PERFINFO && r->op == 46 && r->len >= 12; }
static uint32_t sp_tid(const Rec *r) { return rd32(r->data + 8); }
static unsigned sp_flags(const Rec *r) { return r->len >= 15 ? r->data[14] : 0; }

/* CSwitch: NewThreadId u32 @0, OldThreadId u32 @4, NewThreadPriority @8, OldThreadPriority @9,
 * PreviousCState @10, SpareByte @11, OldThreadWaitReason @12, OldThreadWaitMode @13,
 * OldThreadState @14, OldThreadWaitIdealProcessor @15, NewThreadWaitTime u32 @16. */
static bool cs_ok(const Rec *r) { return r->kind == K_THREAD && r->op == 36 && r->len >= 16; }

/* ReadyThread: TThreadId u32 @0, AdjustReason @4, AdjustIncrement @5, Flag @6. */
static bool rt_ok(const Rec *r) { return r->kind == K_THREAD && r->op == 50 && r->len >= 7; }

/* StackWalk_Event: EventTimeStamp u64 @0, StackProcess u32 @8, StackThread u32 @12, frames @16. */
static bool sw_ok(const Rec *r) { return r->kind == K_STACK && r->op == 32 && r->len >= 16; }
static unsigned sw_nframes(const Rec *r) { return (r->len - 16u) / 8u; }
static uint64_t sw_frame(const Rec *r, unsigned i) { return rd64(r->data + 16 + 8 * i); }

/* DPC, TimerDPC, ThreadedDPC, ISR, ISR-MSI: InitialTime u64 @0 (entry, session clock), Routine ptr @8.
 * Logged when the routine returns, so the record's own timestamp is the exit. */
static int bracket_kind(const Rec *r)
{
    if (r->kind != K_PERFINFO || r->len < 8) return 0;
    switch (r->op) {
    case 66: return 3; /* threaded DPC: runs at passive level in a thread; counted apart */
    case 68: case 69: return 1;
    case 67: case 50: return 2;
    }
    return 0;
}

/* Thread_TypeGroup1 (Start, End, DCStart, DCEnd), V3: ProcessId @0, TThreadId @4, ..., Win32StartAddr
 * ptr @48, ..., ThreadFlags @71; V4 adds ThreadName (wide string) @72. */
static bool thr_ok(const Rec *r) { return r->kind == K_THREAD && r->op >= 1 && r->op <= 4 && r->len >= 8; }

/* ---------------------------------------------------------------- DPC / ISR brackets per CPU */

typedef struct {
    uint64_t start, end, max_end; /* max_end: largest end of this and every earlier interval */
    int      kind;
} Bracket;

typedef struct {
    Bracket *b;
    size_t   n, cap;
} BracketList;

static BracketList *g_br;
static unsigned     g_ncpu;
static uint64_t     g_br_bad;

static int cmp_bracket(const void *x, const void *y)
{
    const Bracket *a = x, *b = y;
    return a->start < b->start ? -1 : a->start > b->start ? 1 : 0;
}

static void brackets_build(void)
{
    g_ncpu = g_cpu_count;
    for (size_t i = 0; i < g_nrec; i++)
        if (g_rec[i].cpu + 1u > g_ncpu) g_ncpu = g_rec[i].cpu + 1u;
    g_br = xcalloc(g_ncpu, sizeof *g_br);
    for (size_t i = 0; i < g_nrec; i++) {
        const Rec *r = &g_rec[i];
        int k = bracket_kind(r);
        if (!k || k == 3) continue;
        uint64_t start = rd64(r->data);
        if (start > r->ts || r->ts - start > (uint64_t)(0.1 / g_qpc_to_s)) {
            g_br_bad++;
            continue;
        }
        BracketList *l = &g_br[r->cpu];
        if (l->n == l->cap) {
            Bracket *n = xcalloc(l->cap ? l->cap * 2 : 256, sizeof *n);
            if (l->n) memcpy(n, l->b, l->n * sizeof *n);
            free(l->b);
            l->b = n;
            l->cap = l->cap ? l->cap * 2 : 256;
        }
        l->b[l->n++] = (Bracket){ start, r->ts, 0, k };
    }
    for (unsigned c = 0; c < g_ncpu; c++) {
        BracketList *l = &g_br[c];
        if (l->n) qsort(l->b, l->n, sizeof *l->b, cmp_bracket);
        uint64_t m = 0;
        for (size_t i = 0; i < l->n; i++) {
            if (l->b[i].end > m) m = l->b[i].end;
            l->b[i].max_end = m;
        }
    }
}

/* 0: in no bracket, 1: inside a DPC, 2: inside an ISR (an ISR wins over the DPC it interrupted). */
static int bracket_at(unsigned cpu, uint64_t ts)
{
    if (cpu >= g_ncpu) return 0;
    const BracketList *l = &g_br[cpu];
    size_t lo = 0, hi = l->n; /* first start > ts */
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (l->b[mid].start <= ts) lo = mid + 1;
        else hi = mid;
    }
    int found = 0;
    for (size_t i = lo; i-- > 0;) {
        if (l->b[i].max_end < ts) break;
        if (l->b[i].end >= ts && l->b[i].kind > found) found = l->b[i].kind;
    }
    return found;
}

/* ---------------------------------------------------------------- symbols (DbgHelp) */

static HANDLE g_sym = (HANDLE)(uintptr_t)0x5eed;
static Map    g_sym_cache; /* addr -> offset into g_names + 1 */
static char  *g_names;
static size_t g_names_used, g_names_cap;

typedef struct {
    wchar_t  nt[128], dos[8];
    size_t   ntlen;
} DriveMap;

static DriveMap g_drives[26];
static int      g_ndrives;

static void drives_init(void)
{
    for (wchar_t l = L'A'; l <= L'Z'; l++) {
        wchar_t dev[3] = { l, L':', 0 }, target[512];
        if (!QueryDosDeviceW(dev, target, 512)) continue;
        DriveMap *d = &g_drives[g_ndrives++];
        wcsncpy(d->nt, target, 127);
        d->ntlen = wcslen(d->nt);
        wcscpy(d->dos, dev);
    }
}

/* \Device\HarddiskVolume3\x -> C:\x; \SystemRoot\x -> %SystemRoot%\x. */
static void dos_path(const wchar_t *nt, wchar_t *out, size_t cap)
{
    for (int i = 0; i < g_ndrives; i++) {
        const DriveMap *d = &g_drives[i];
        if (!_wcsnicmp(nt, d->nt, d->ntlen) && nt[d->ntlen] == L'\\') {
            _snwprintf(out, cap, L"%ls%ls", d->dos, nt + d->ntlen);
            out[cap - 1] = 0;
            return;
        }
    }
    if (!_wcsnicmp(nt, L"\\SystemRoot\\", 12)) {
        wchar_t root[MAX_PATH];
        GetEnvironmentVariableW(L"SystemRoot", root, MAX_PATH);
        _snwprintf(out, cap, L"%ls%ls", root, nt + 11);
        out[cap - 1] = 0;
        return;
    }
    wcsncpy(out, nt, cap - 1);
    out[cap - 1] = 0;
}

static int g_images_loaded, g_images_failed;

/* Image_Load V3: ImageBase ptr @0, ImageSize ptr @8, ProcessId @16, ImageCheckSum @20,
 * TimeDateStamp @24, Reserved0 @28, DefaultBase ptr @32, Reserved1..4 @40, FileName @56. */
static void symbols_init(void)
{
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS);
    if (!SymInitializeW(g_sym, NULL, FALSE)) {
        fprintf(stderr, "SymInitialize failed (error %lu)\n", GetLastError());
        return;
    }
    drives_init();
    Map seen = { 0 };
    for (size_t i = 0; i < g_nrec; i++) {
        const Rec *r = &g_rec[i];
        if (r->kind != K_IMAGE || (r->op != 10 && r->op != 3) || r->len < 58) continue;
        if (rd32(r->data + 16) != g_target_pid) continue;
        uint64_t base = rd64(r->data), size = rd64(r->data + 8);
        bool fresh;
        map_put(&seen, base, 0, &fresh);
        if (!fresh) continue;
        wchar_t nt[1024], dos[1024];
        size_t n = 0;
        for (size_t at = 56; at + 1 < r->len && n < 1023; at += 2) {
            wchar_t c = (wchar_t)rd16(r->data + at);
            if (!c) break;
            nt[n++] = c;
        }
        nt[n] = 0;
        dos_path(nt, dos, 1024);
        if (SymLoadModuleExW(g_sym, NULL, dos, NULL, base, (DWORD)size, NULL, 0)) g_images_loaded++;
        else g_images_failed++;
    }
    free(seen.s);
}

/* "module!function" or "module+0xoff" or "0xaddr"; kernel addresses are "[kernel]". */
static const char *sym_name(uint64_t addr)
{
    if (addr >> 63) return "[kernel]";
    uint64_t *v = map_find(&g_sym_cache, addr, 0);
    if (v) return g_names + *v - 1;
    char out[600];
    char sbuf[sizeof(SYMBOL_INFO) + 512];
    SYMBOL_INFO *si = (SYMBOL_INFO *)sbuf;
    memset(si, 0, sizeof(SYMBOL_INFO));
    si->SizeOfStruct = sizeof(SYMBOL_INFO);
    si->MaxNameLen = 511;
    IMAGEHLP_MODULE64 mi;
    memset(&mi, 0, sizeof mi);
    mi.SizeOfStruct = sizeof mi;
    bool have_mod = SymGetModuleInfo64(g_sym, addr, &mi) != 0;
    DWORD64 disp = 0;
    if (have_mod && SymFromAddr(g_sym, addr, &disp, si))
        snprintf(out, sizeof out, "%s!%s", mi.ModuleName, si->Name);
    else if (have_mod)
        snprintf(out, sizeof out, "%s+0x%llx", mi.ModuleName, (unsigned long long)(addr - mi.BaseOfImage));
    else
        snprintf(out, sizeof out, "0x%llx", (unsigned long long)addr);
    size_t len = strlen(out) + 1;
    if (g_names_used + len > g_names_cap) {
        size_t cap = g_names_cap ? g_names_cap * 2 : 1 << 16;
        while (cap < g_names_used + len) cap *= 2;
        char *n = xcalloc(cap, 1);
        if (g_names_used) memcpy(n, g_names, g_names_used);
        free(g_names);
        g_names = n;
        g_names_cap = cap;
    }
    memcpy(g_names + g_names_used, out, len);
    *map_put(&g_sym_cache, addr, 0, NULL) = g_names_used + 1;
    g_names_used += len;
    return g_names + g_names_used - len;
}

/* The function part of "module!function", or NULL. */
static const char *func_part(const char *name)
{
    const char *bang = strchr(name, '!');
    return bang ? bang + 1 : NULL;
}

static bool stack_has(const Rec *sw, const char *func)
{
    for (unsigned i = 0; i < sw_nframes(sw); i++) {
        uint64_t a = sw_frame(sw, i);
        if (a >> 63) continue;
        const char *f = func_part(sym_name(a));
        if (f && !strcmp(f, func)) return true;
    }
    return false;
}

/* User frames of an event over all its paired stacks, in pairing (delivery) order: a kernel-mode
 * event gets its kernel stack first and its user stack as a second StackWalk later. */
static unsigned user_frames(const Rec *e, uint64_t *out, unsigned cap)
{
    unsigned n = 0;
    for (int32_t s = e->stack; s >= 0; s = g_rec[s].next) {
        const Rec *sw = &g_rec[s];
        for (unsigned i = 0; i < sw_nframes(sw) && n < cap; i++) {
            uint64_t a = sw_frame(sw, i);
            if (!(a >> 63)) out[n++] = a;
        }
    }
    return n;
}

/* ---------------------------------------------------------------- target threads */

enum { ROLE_OTHER, ROLE_MAIN, ROLE_CALLBACK, ROLE_WAITER };
static const char *const g_role_name[] = { "other", "main", "callback", "waiter" };

typedef struct {
    uint32_t tid;
    int      role;
    uint64_t start_addr;
    uint64_t first_ts;
    uint64_t oncpu;       /* ticks, complete switch-in .. switch-out intervals */
    uint64_t in_ts;       /* last switch-in, 0 when off CPU */
    uint64_t out_ts;      /* last switch-out, 0 when not yet seen */
    uint64_t samples, samples_stack, switches_in;
    int8_t   out_state;   /* CSwitch.OldThreadState of the last switch-out */
    char     name[64];
} Thread;

static Thread g_thr[256];
static int    g_nthr;
static Map    g_thr_index; /* tid -> index + 1 (target threads only) */
static Map    g_tid_pid;   /* tid -> pid + 1 (every thread seen) */

static Thread *thread_of(uint32_t tid)
{
    uint64_t *v = map_find(&g_thr_index, tid, 0);
    return v ? &g_thr[*v - 1] : NULL;
}

static uint32_t pid_of(uint32_t tid)
{
    uint64_t *v = map_find(&g_tid_pid, tid, 0);
    return v ? (uint32_t)(*v - 1) : UINT32_MAX;
}

static void threads_build(void)
{
    for (size_t i = 0; i < g_nrec; i++) {
        const Rec *r = &g_rec[i];
        uint32_t pid, tid;
        if (thr_ok(r)) {
            pid = rd32(r->data);
            tid = rd32(r->data + 4);
        } else if (sw_ok(r)) {
            pid = rd32(r->data + 8);
            tid = rd32(r->data + 12);
        } else {
            continue;
        }
        if (tid == 0) continue;
        *map_put(&g_tid_pid, tid, 0, NULL) = (uint64_t)pid + 1;
        if (pid != g_target_pid || g_target_pid == 0) continue;
        bool fresh;
        uint64_t *v = map_put(&g_thr_index, tid, 0, &fresh);
        if (fresh) {
            if (g_nthr == (int)(sizeof g_thr / sizeof g_thr[0])) {
                *v = 0;
                continue;
            }
            Thread *t = &g_thr[g_nthr++];
            memset(t, 0, sizeof *t);
            t->tid = tid;
            t->first_ts = r->ts;
            *v = (uint64_t)g_nthr;
        }
        Thread *t = thread_of(tid);
        if (t && thr_ok(r) && (r->op == 1 || r->op == 3) && r->len >= 56) {
            t->start_addr = rd64(r->data + 48);
            if (r->len > 72) { /* V4 ThreadName */
                size_t n = 0;
                for (size_t at = 72; at + 1 < r->len && n < sizeof t->name - 1; at += 2) {
                    uint16_t c = rd16(r->data + at);
                    if (!c) break;
                    t->name[n++] = c < 128 ? (char)c : '?';
                }
                t->name[n] = 0;
            }
        }
    }
}

/* Role by the thread's start routine, else by a function its stacks pass through. */
static void threads_roles(void)
{
    uint64_t first = UINT64_MAX;
    Thread *main_t = NULL;
    for (int i = 0; i < g_nthr; i++) {
        Thread *t = &g_thr[i];
        const char *f = t->start_addr ? func_part(sym_name(t->start_addr)) : NULL;
        if (f && !strcmp(f, "callback_thread")) t->role = ROLE_CALLBACK;
        else if (f && !strcmp(f, "waiter_thread")) t->role = ROLE_WAITER;
        if (t->first_ts < first) {
            first = t->first_ts;
            main_t = t;
        }
    }
    for (size_t i = 0; i < g_nrec; i++) {
        const Rec *r = &g_rec[i];
        if (!sw_ok(r)) continue;
        Thread *t = thread_of(rd32(r->data + 12));
        if (!t || t->role != ROLE_OTHER) continue;
        if (stack_has(r, "callback_thread")) t->role = ROLE_CALLBACK;
        else if (stack_has(r, "waiter_thread")) t->role = ROLE_WAITER;
        else if (stack_has(r, "burn_sin") || stack_has(r, "burn_sqrt")) t->role = ROLE_MAIN;
    }
    bool have_main = false;
    for (int i = 0; i < g_nthr; i++) have_main |= g_thr[i].role == ROLE_MAIN;
    if (!have_main && main_t && main_t->role == ROLE_OTHER) main_t->role = ROLE_MAIN;
}

static Thread *thread_role(int role)
{
    for (int i = 0; i < g_nthr; i++)
        if (g_thr[i].role == role) return &g_thr[i];
    return NULL;
}

/* ---------------------------------------------------------------- analysis */

static size_t *g_order; /* record indexes by (timestamp, delivery) */

static int cmp_order(const void *x, const void *y)
{
    size_t a = *(const size_t *)x, b = *(const size_t *)y;
    if (g_rec[a].ts != g_rec[b].ts) return g_rec[a].ts < g_rec[b].ts ? -1 : 1;
    return a < b ? -1 : a > b ? 1 : 0;
}

typedef struct {
    int      kind;
    uint8_t  op, ver;
    uint64_t count;
    unsigned min_len, max_len;
} TypeRow;

static int cmp_type(const void *x, const void *y)
{
    const TypeRow *a = x, *b = y;
    return a->count < b->count ? 1 : a->count > b->count ? -1 : 0;
}

static void report_types(uint64_t t0, uint64_t t1)
{
    static TypeRow rows[1024];
    int n = 0;
    uint64_t stack_bytes = 0, stack_frames = 0;
    for (size_t i = 0; i < g_nrec; i++) {
        const Rec *r = &g_rec[i];
        int j = 0;
        while (j < n && !(rows[j].kind == r->kind && rows[j].op == r->op && rows[j].ver == r->ver)) j++;
        if (j == n) {
            if (n == 1024) continue;
            rows[n++] = (TypeRow){ r->kind, r->op, r->ver, 0, UINT32_MAX, 0 };
        }
        rows[j].count++;
        if (r->len < rows[j].min_len) rows[j].min_len = r->len;
        if (r->len > rows[j].max_len) rows[j].max_len = r->len;
        if (sw_ok(r)) {
            stack_bytes += r->len;
            stack_frames += sw_nframes(r);
        }
    }
    qsort(rows, (size_t)n, sizeof *rows, cmp_type);
    double span = secs(t1 - t0);
    printf("\n== volume: %zu records over %.2f s of timestamps (%.0f/s) ==\n", g_nrec, span, g_nrec / span);
    printf("%10s %9s  %-24s %3s %3s  %s\n", "count", "per s", "event", "op", "ver", "payload bytes");
    for (int i = 0; i < n; i++)
        printf("%10llu %9.0f  %-24s %3u %3u  %u..%u\n", (unsigned long long)rows[i].count, rows[i].count / span,
               event_name(rows[i].kind, rows[i].op), rows[i].op, rows[i].ver, rows[i].min_len, rows[i].max_len);
    uint64_t nstack = 0;
    for (int i = 0; i < n; i++)
        if (rows[i].kind == K_STACK && rows[i].op == 32) nstack += rows[i].count;
    if (nstack)
        printf("stacks: %llu (%.0f/s), %.1f frames each, %.2f MB/s of stack payload\n", (unsigned long long)nstack,
               nstack / span, (double)stack_frames / nstack, stack_bytes / span / 1048576.0);
    uint64_t lost[3] = { 0 };
    for (size_t i = 0; i < g_nrec; i++)
        if (g_rec[i].kind == K_LOST && g_rec[i].op >= 32 && g_rec[i].op <= 34) lost[g_rec[i].op - 32]++;
    printf("RT_LostEvent records: events %llu, buffers %llu, metadata %llu (session counters: etw_spike's summary)\n",
           (unsigned long long)lost[0], (unsigned long long)lost[1], (unsigned long long)lost[2]);
}

static int cmp_u64(const void *x, const void *y)
{
    uint64_t a = *(const uint64_t *)x, b = *(const uint64_t *)y;
    return a < b ? -1 : a > b ? 1 : 0;
}

/* Pairs every StackWalk with the SampledProfile or CSwitch it was taken for: same timestamp and the
 * stack's thread equal to the sample's thread, or to the switch's new (or old) thread. */
static void pair_stacks(void)
{
    Map samp = { 0 }, cs_new = { 0 }, cs_old = { 0 };
    uint64_t n_samp = 0, n_cs = 0;
    for (size_t i = 0; i < g_nrec; i++) {
        const Rec *r = &g_rec[i];
        if (sp_ok(r)) {
            *map_put(&samp, r->ts, sp_tid(r), NULL) = i + 1;
            n_samp++;
        } else if (cs_ok(r)) {
            *map_put(&cs_new, r->ts, rd32(r->data), NULL) = i + 1;
            *map_put(&cs_old, r->ts, rd32(r->data + 4), NULL) = i + 1;
            n_cs++;
        }
    }
    uint64_t to_samp = 0, to_new = 0, to_old = 0, none = 0, n_sw = 0, pid_mismatch = 0;
    uint64_t gap_max = 0, gap_sum = 0, gap_n = 0, late_max = 0;
    uint64_t *late_u[2] = { xcalloc(g_nrec, 8), xcalloc(g_nrec, 8) }; /* user-only stacks: [0] samples, [1] CSwitch */
    size_t    nlate[2] = { 0, 0 };
    uint64_t comp[3] = { 0 }; /* kernel-only, user-only, both */
    for (size_t i = 0; i < g_nrec; i++) {
        Rec *r = &g_rec[i];
        if (!sw_ok(r)) continue;
        n_sw++;
        uint64_t ets = rd64(r->data);
        uint32_t tid = rd32(r->data + 12);
        unsigned nk = 0, nu = 0;
        for (unsigned f = 0; f < sw_nframes(r); f++) (sw_frame(r, f) >> 63) ? nk++ : nu++;
        comp[nk && nu ? 2 : nu ? 1 : 0]++;
        uint64_t *v;
        if ((v = map_find(&samp, ets, tid)) != NULL) to_samp++;
        else if ((v = map_find(&cs_new, ets, tid)) != NULL) to_new++;
        else if ((v = map_find(&cs_old, ets, tid)) != NULL) to_old++;
        if (!v) {
            none++;
            continue;
        }
        size_t ei = (size_t)(*v - 1);
        Rec *e = &g_rec[ei];
        if (e->stack < 0) {
            e->stack = (int32_t)i;
        } else {
            int32_t s = e->stack;
            while (g_rec[s].next >= 0) s = g_rec[s].next;
            g_rec[s].next = (int32_t)i;
        }
        uint64_t gap = i > ei ? i - ei : ei - i;
        if (gap > gap_max) gap_max = gap;
        gap_sum += gap;
        gap_n++;
        uint64_t late = r->ts > e->ts ? r->ts - e->ts : 0;
        if (late > late_max) late_max = late;
        if (nu && !nk) {
            int which = sp_ok(e) ? 0 : 1;
            late_u[which][nlate[which]++] = late;
        }
        uint32_t spid = rd32(r->data + 8), p = pid_of(tid);
        if (p != UINT32_MAX && p != spid) pid_mismatch++;
    }
    uint64_t samp_with = 0, samp_idle = 0, cs_with = 0, cs_idle_new = 0, nstacks[4] = { 0 }, k_then_u = 0;
    for (size_t i = 0; i < g_nrec; i++) {
        const Rec *r = &g_rec[i];
        if (sp_ok(r)) {
            if (r->stack >= 0) samp_with++;
            else if (sp_tid(r) == 0) samp_idle++;
        } else if (cs_ok(r)) {
            if (r->stack >= 0) cs_with++;
            else if (rd32(r->data) == 0) cs_idle_new++;
        } else {
            continue;
        }
        unsigned n = 0;
        for (int32_t s = r->stack; s >= 0; s = g_rec[s].next) n++;
        nstacks[n < 3 ? n : 3]++;
        if (n == 2) {
            const Rec *a = &g_rec[r->stack], *b = &g_rec[g_rec[r->stack].next];
            bool a_kernel = sw_nframes(a) && (sw_frame(a, sw_nframes(a) - 1) >> 63);
            bool b_user = sw_nframes(b) && !(sw_frame(b, 0) >> 63);
            k_then_u += a_kernel && b_user;
        }
    }
    printf("\n== stack pairing (StackWalk.EventTimeStamp == event timestamp, StackThread == event thread) ==\n");
    printf("StackWalk %llu: to SampledProfile %llu, to CSwitch new thread %llu, to CSwitch old thread %llu,"
           " unpaired %llu\n",
           (unsigned long long)n_sw, (unsigned long long)to_samp, (unsigned long long)to_new,
           (unsigned long long)to_old, (unsigned long long)none);
    printf("StackWalk frames: kernel only %llu, user only %llu, both %llu\n", (unsigned long long)comp[0],
           (unsigned long long)comp[1], (unsigned long long)comp[2]);
    printf("events by stacks paired: 0 %llu, 1 %llu, 2 %llu (kernel part then user part: %llu), 3+ %llu\n",
           (unsigned long long)nstacks[0], (unsigned long long)nstacks[1], (unsigned long long)nstacks[2],
           (unsigned long long)k_then_u, (unsigned long long)nstacks[3]);
    printf("SampledProfile %llu: with stack %llu, without %llu (idle thread 0: %llu)\n", (unsigned long long)n_samp,
           (unsigned long long)samp_with, (unsigned long long)(n_samp - samp_with), (unsigned long long)samp_idle);
    printf("CSwitch %llu: with stack %llu, without %llu (switching to idle thread 0: %llu)\n",
           (unsigned long long)n_cs, (unsigned long long)cs_with, (unsigned long long)(n_cs - cs_with),
           (unsigned long long)cs_idle_new);
    if (gap_n)
        printf("stack after its event in delivery: records between them mean %.1f, max %llu; stack's own timestamp"
               " later than the event's by at most %.1f us\n",
               (double)gap_sum / gap_n, (unsigned long long)gap_max, 1e6 * secs(late_max));
    for (int w = 0; w < 2; w++) {
        size_t n = nlate[w];
        if (!n) continue;
        qsort(late_u[w], n, 8, cmp_u64);
        printf("user-only stack of a %s: %zu, later than the event by p50 %.1f us, p99 %.1f us, max %.1f us\n",
               w ? "CSwitch" : "SampledProfile", n, 1e6 * secs(late_u[w][n / 2]), 1e6 * secs(late_u[w][n * 99 / 100]),
               1e6 * secs(late_u[w][n - 1]));
    }
    free(late_u[0]);
    free(late_u[1]);
    if (pid_mismatch) printf("stacks whose StackProcess disagrees with the thread's process: %llu\n",
                             (unsigned long long)pid_mismatch);
    free(samp.s);
    free(cs_new.s);
    free(cs_old.s);
}

/* ---------------------------------------------------------------- wait stacks */

typedef struct {
    char    *key;
    uint64_t count, wait_ticks;
    int      role, state;
} WaitRow;

static WaitRow g_wait[4096];
static int     g_nwait;

/* KTHREAD_STATE of CSwitch.OldThreadState: 1 Ready (preempted), 5 Waiting (blocked), 7 DeferredReady. */
static const char *state_name(int s)
{
    switch (s) {
    case 1: return "preempted (Ready)";
    case 5: return "blocked (Waiting)";
    case 7: return "DeferredReady";
    case -1: return "unknown";
    }
    return "other state";
}

static void wait_add(const Rec *e, uint64_t wait, int role, int state)
{
    char key[1024];
    size_t n = 0;
    uint64_t fr[64];
    unsigned nf = user_frames(e, fr, 64), shown = 0;
    key[0] = 0;
    for (unsigned i = 0; i < nf && shown < 7; i++) {
        int w = snprintf(key + n, sizeof key - n, "%s%s", shown ? " <- " : "", sym_name(fr[i]));
        if (w < 0 || (size_t)w >= sizeof key - n) break;
        n += (size_t)w;
        shown++;
    }
    if (!shown) snprintf(key, sizeof key, "(no user frames)");
    for (int i = 0; i < g_nwait; i++) {
        if (g_wait[i].role == role && g_wait[i].state == state && !strcmp(g_wait[i].key, key)) {
            g_wait[i].count++;
            g_wait[i].wait_ticks += wait;
            return;
        }
    }
    if (g_nwait == (int)(sizeof g_wait / sizeof g_wait[0])) return;
    WaitRow *w = &g_wait[g_nwait++];
    w->key = _strdup(key);
    w->count = 1;
    w->wait_ticks = wait;
    w->role = role;
    w->state = state;
}

static int cmp_wait(const void *x, const void *y)
{
    const WaitRow *a = x, *b = y;
    return a->wait_ticks < b->wait_ticks ? 1 : a->wait_ticks > b->wait_ticks ? -1 : 0;
}

/* ---------------------------------------------------------------- the 5.1 checks */

typedef struct {
    Map      by;          /* waker tid -> count */
    uint64_t total, bracket[3], flag[256], waker_unknown;
} WakeStats;

static void print_wakers(const char *what, const Thread *who, WakeStats *w)
{
    printf("%s tid %u readied %llu times; inside a DPC %llu, an ISR %llu, neither %llu\n", what, who->tid,
           (unsigned long long)w->total, (unsigned long long)w->bracket[1], (unsigned long long)w->bracket[2],
           (unsigned long long)w->bracket[0]);
    printf("  Flag:");
    for (int f = 0; f < 256; f++)
        if (w->flag[f]) printf(" %d x%llu", f, (unsigned long long)w->flag[f]);
    printf("\n  waker (thread running on the record's CPU, from the CSwitch stream):\n");
    for (int shown = 0; shown < 4; shown++) {
        Slot *best = NULL;
        for (size_t s = 0; s < w->by.cap; s++)
            if (w->by.s[s].used && w->by.s[s].v && (!best || w->by.s[s].v > best->v)) best = &w->by.s[s];
        if (!best) break;
        uint32_t tid = (uint32_t)best->a;
        const Thread *t = thread_of(tid);
        uint32_t p = pid_of(tid);
        if (t) printf("  %8llu  tid %u (target %s)\n", (unsigned long long)best->v, tid, g_role_name[t->role]);
        else if (tid == 0) printf("  %8llu  tid 0 (idle)\n", (unsigned long long)best->v);
        else if (p == UINT32_MAX) printf("  %8llu  tid %u (process unknown)\n", (unsigned long long)best->v, tid);
        else printf("  %8llu  tid %u (pid %u)\n", (unsigned long long)best->v, tid, p);
        best->v = 0;
    }
    if (w->waker_unknown) printf("  %8llu  CPU's thread not known yet\n", (unsigned long long)w->waker_unknown);
}

static void report_target(void)
{
    if (!g_target_pid) {
        printf("\nno target in this file: the target checks are skipped\n");
        return;
    }
    double rate = g_interval_set ? 1e7 / g_interval_set : (double)g_requested_hz;
    Thread *waiter = thread_role(ROLE_WAITER), *cb = thread_role(ROLE_CALLBACK);

    /* Walk everything in timestamp order: on-CPU time, the thread on each CPU, waits, wake-ups. */
    uint32_t *cur = xcalloc(g_ncpu, sizeof *cur);
    for (unsigned c = 0; c < g_ncpu; c++) cur[c] = UINT32_MAX;
    uint64_t sp_flag_vs_bracket[4][3] = { { 0 } }; /* [flags & 3][bracket] */
    uint64_t rt_flag_vs_bracket[256][3] = { { 0 } };
    uint64_t rt_flag_idle[256] = { 0 }, rt_total = 0, rt_hdr_ffff = 0;
    uint64_t switch_ins = 0, switch_ins_stack = 0, first_ins = 0, waiter_by_cb = 0;
    WakeStats ws_waiter = { 0 }, ws_cb = { 0 };
    for (size_t k = 0; k < g_nrec; k++) {
        const Rec *r = &g_rec[g_order[k]];
        if (cs_ok(r)) {
            uint32_t nt = rd32(r->data), ot = rd32(r->data + 4);
            if (r->cpu < g_ncpu) cur[r->cpu] = nt;
            Thread *o = thread_of(ot), *n = thread_of(nt);
            if (o && o->in_ts) {
                o->oncpu += r->ts - o->in_ts;
                o->in_ts = 0;
            }
            if (o) {
                o->out_ts = r->ts;
                o->out_state = (int8_t)r->data[14];
            }
            if (n) {
                n->in_ts = r->ts;
                n->switches_in++;
                switch_ins++;
                if (r->stack >= 0) {
                    switch_ins_stack++;
                    if (n->out_ts) wait_add(r, r->ts - n->out_ts, n->role, n->out_state);
                    else first_ins++;
                }
            }
        } else if (sp_ok(r)) {
            sp_flag_vs_bracket[sp_flags(r) & 3][bracket_at(r->cpu, r->ts)]++;
            Thread *t = thread_of(sp_tid(r));
            if (t) {
                t->samples++;
                if (r->stack >= 0) t->samples_stack++;
            }
        } else if (rt_ok(r)) {
            unsigned f = r->data[6];
            int b = bracket_at(r->cpu, r->ts);
            uint32_t waker = r->cpu < g_ncpu ? cur[r->cpu] : UINT32_MAX;
            rt_total++;
            rt_flag_vs_bracket[f][b]++;
            rt_flag_idle[f] += waker == 0;
            rt_hdr_ffff += r->htid == UINT32_MAX;
            uint32_t readied = rd32(r->data);
            WakeStats *w = waiter && readied == waiter->tid ? &ws_waiter : cb && readied == cb->tid ? &ws_cb : NULL;
            if (w) {
                w->total++;
                w->bracket[b]++;
                w->flag[f]++;
                if (waker == UINT32_MAX) w->waker_unknown++;
                else (*map_put(&w->by, waker, 0, NULL))++;
                if (w == &ws_waiter && cb && waker == cb->tid) waiter_by_cb++;
            }
        }
    }
    free(cur);

    printf("\n== target pid %u: samples against on-CPU time x rate (%.1f Hz read back) ==\n", g_target_pid, rate);
    printf("%7s %-9s %-26s %10s %9s %9s %7s %10s %8s\n", "tid", "role", "start routine", "on-CPU s", "samples",
           "predicted", "ratio", "samples/s", "switches");
    double tot_cpu = 0;
    uint64_t tot_samp = 0, with_stack = 0;
    for (int i = 0; i < g_nthr; i++) {
        Thread *t = &g_thr[i];
        double cpu = secs(t->oncpu);
        tot_cpu += cpu;
        tot_samp += t->samples;
        with_stack += t->samples_stack;
        const char *sr = t->start_addr ? sym_name(t->start_addr) : "-";
        printf("%7u %-9s %-26.26s %10.4f %9llu %9.0f %7.3f %10.0f %8llu%s%s\n", t->tid, g_role_name[t->role], sr, cpu,
               (unsigned long long)t->samples, cpu * rate, cpu > 0 ? t->samples / (cpu * rate) : 0.0,
               cpu > 0 ? t->samples / cpu : 0.0, (unsigned long long)t->switches_in, t->name[0] ? " name " : "",
               t->name);
    }
    printf("total: on-CPU %.4f s, samples %llu, predicted %.0f, ratio %.3f (macOS 1 kHz: 5827 / 5816 = 1.002)\n",
           tot_cpu, (unsigned long long)tot_samp, tot_cpu * rate, tot_cpu > 0 ? tot_samp / (tot_cpu * rate) : 0.0);
    printf("target samples with a stack: %llu of %llu\n", (unsigned long long)with_stack, (unsigned long long)tot_samp);

    /* burn_sin : burn_sqrt over every target sample: the first burn_* frame from the leaf. */
    uint64_t n_sin = 0, n_sqrt = 0, n_other = 0, n_nostack = 0;
    for (size_t i = 0; i < g_nrec; i++) {
        const Rec *r = &g_rec[i];
        if (!sp_ok(r) || !thread_of(sp_tid(r))) continue;
        if (r->stack < 0) {
            n_nostack++;
            continue;
        }
        uint64_t fr[64];
        unsigned nf = user_frames(r, fr, 64);
        int which = 0;
        for (unsigned f = 0; f < nf && !which; f++) {
            const char *fn = func_part(sym_name(fr[f]));
            if (fn && !strcmp(fn, "burn_sin")) which = 1;
            else if (fn && !strcmp(fn, "burn_sqrt")) which = 2;
        }
        if (which == 1) n_sin++;
        else if (which == 2) n_sqrt++;
        else n_other++;
    }
    printf("\n== profile shape (DbgHelp: %d target images loaded, %d failed) ==\n", g_images_loaded, g_images_failed);
    printf("samples under burn_sin %llu, under burn_sqrt %llu, elsewhere %llu, no stack %llu: ratio %.2f"
           " (3 by construction; macOS 3.3)\n",
           (unsigned long long)n_sin, (unsigned long long)n_sqrt, (unsigned long long)n_other,
           (unsigned long long)n_nostack, n_sqrt ? (double)n_sin / n_sqrt : 0.0);

    printf("\n== wake-ups (Thread/ReadyThread) ==\n");
    printf("ReadyThread header ThreadId 0xffffffff in %llu of %llu records: the header does not name the waker\n",
           (unsigned long long)rt_hdr_ffff, (unsigned long long)rt_total);
    if (waiter) print_wakers("waiter", waiter, &ws_waiter);
    else printf("waiter thread not identified\n");
    if (cb) print_wakers("callback", cb, &ws_cb);
    else printf("callback thread not identified\n");
    if (waiter && cb)
        printf("waiter woken %llu times, %llu of them by the callback thread (macOS: 838, 836)\n",
               (unsigned long long)ws_waiter.total, (unsigned long long)waiter_by_cb);
    free(ws_waiter.by.s);
    free(ws_cb.by.s);

    printf("\n== in-interrupt marker (every ReadyThread; brackets = DPC/TimerDPC/ISR/ISR-MSI InitialTime..timestamp"
           " on the same CPU; %llu bracket records rejected) ==\n",
           (unsigned long long)g_br_bad);
    printf("%-6s %10s %10s %10s %14s\n", "Flag", "no bracket", "in DPC", "in ISR", "CPU was idle");
    for (int f = 0; f < 256; f++) {
        uint64_t *row = rt_flag_vs_bracket[f];
        if (row[0] + row[1] + row[2] == 0) continue;
        printf("%-6d %10llu %10llu %10llu %14llu\n", f, (unsigned long long)row[0], (unsigned long long)row[1],
               (unsigned long long)row[2], (unsigned long long)rt_flag_idle[f]);
    }
    printf("SampledProfile flags byte (bit 0 DPC, bit 1 ISR) against the same brackets:\n");
    printf("%-6s %10s %10s %10s\n", "flags", "no bracket", "in DPC", "in ISR");
    for (int f = 0; f < 4; f++) {
        uint64_t *row = sp_flag_vs_bracket[f];
        if (row[0] + row[1] + row[2] == 0) continue;
        printf("%-6d %10llu %10llu %10llu\n", f, (unsigned long long)row[0], (unsigned long long)row[1],
               (unsigned long long)row[2]);
    }

    qsort(g_wait, (size_t)g_nwait, sizeof *g_wait, cmp_wait);
    printf("\n== wait stacks (CSwitch stacks of the switched-in target thread, user frames leaf first; wait = switch-in"
           " minus its last switch-out; ranked by total wait) ==\n");
    printf("target switch-ins %llu, with a stack %llu, first switch-in (no wait known) %llu, %d distinct stacks\n",
           (unsigned long long)switch_ins, (unsigned long long)switch_ins_stack, (unsigned long long)first_ins,
           g_nwait);
    for (int i = 0; i < g_nwait && i < 6; i++) {
        const WaitRow *w = &g_wait[i];
        printf("#%d %.1f ms total, %llu waits, %.3f ms each, thread %s, switched out %s\n   %s\n", i + 1,
               1e3 * secs(w->wait_ticks), (unsigned long long)w->count, 1e3 * secs(w->wait_ticks) / (double)w->count,
               g_role_name[w->role], state_name(w->state), w->key);
    }
}

static void report_setname(void)
{
    uint64_t n = 0, n_target = 0;
    int shown = 0;
    printf("\n== Thread/SetName (opcode 72: ProcessId @0, ThreadId @4, ThreadName @8) ==\n");
    for (size_t i = 0; i < g_nrec; i++) {
        const Rec *r = &g_rec[i];
        if (r->kind != K_THREAD || r->op != 72) continue;
        n++;
        if (r->len >= 8 && rd32(r->data) == g_target_pid) n_target++;
        if (shown < 8 && r->len >= 8) {
            char name[64];
            size_t k = 0;
            for (size_t at = 8; at + 1 < r->len && k < sizeof name - 1; at += 2) {
                uint16_t c = rd16(r->data + at);
                if (!c) break;
                name[k++] = c < 128 ? (char)c : '?';
            }
            name[k] = 0;
            printf("  pid %u tid %u \"%s\" (v%u, %u bytes)\n", rd32(r->data), rd32(r->data + 4), name, r->ver, r->len);
            shown++;
        }
    }
    uint64_t named_rundown = 0, rundown = 0;
    for (size_t i = 0; i < g_nrec; i++) {
        const Rec *r = &g_rec[i];
        if (!thr_ok(r) || (r->op != 3 && r->op != 1)) continue;
        rundown++;
        if (r->len > 74 && rd16(r->data + 72) != 0) named_rundown++;
    }
    printf("SetName records %llu (target %llu). Thread Start/DCStart records %llu, %llu of them carrying a"
           " non-empty ThreadName\n",
           (unsigned long long)n, (unsigned long long)n_target, (unsigned long long)rundown,
           (unsigned long long)named_rundown);
    printf("(spike_target names none of its threads, so SetName for the target is not expected)\n");
}

static void print_runs(void)
{
    unsigned cpus = g_cpu_count ? g_cpu_count : (unsigned)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    unsigned spin = cpus >= 8 ? 4 : cpus >= 2 ? cpus / 2 : 1;
    static const unsigned rates[] = { 10000, 8000, 5000, 1000 };
    printf("\n== spike runs to do (elevated command prompt, repo root; each under a minute) ==\n");
    printf("Paste each etw_spike summary and the etw_report output that follows it.\n");
    printf("Top rate on the spinner (%u threads, %u CPUs; compare 'samples/s' to the rate read back):\n", spin, cpus);
    int n = 1;
    for (int i = 0; i < 4; i++) {
        printf("  %d. build\\etw_spike -s 20 -r %u -o build\\etw_spin%uk.raw -- build\\spike_target.exe spin %u 10\n"
               "     build\\etw_report build\\etw_spin%uk.raw\n",
               n++, rates[i], rates[i] / 1000, spin, rates[i] / 1000);
    }
    printf("Volume and lost events at the top rate (10 kHz asked; the 5.1 checks again at that rate):\n");
    printf("  %d. build\\etw_spike -s 20 -r 10000 -o build\\etw_10k.raw -- build\\spike_target.exe 10\n"
           "     build\\etw_report build\\etw_10k.raw\n", n++);
    printf("  %d. build\\etw_spike -s 20 -r 10000 -W -o build\\etw_10k_nocs.raw -- build\\spike_target.exe 10\n"
           "     build\\etw_report build\\etw_10k_nocs.raw\n", n++);
    printf("System-wide, no target, with the desktop in normal use (play a video in a browser and open a new tab\n"
           "during each run):\n");
    printf("  %d. build\\etw_spike -s 15 -r 10000 -o build\\etw_sys10k.raw\n"
           "     build\\etw_report build\\etw_sys10k.raw\n", n++);
    printf("  %d. build\\etw_spike -s 15 -r 10000 -W -o build\\etw_sys10k_nocs.raw\n"
           "     build\\etw_report build\\etw_sys10k_nocs.raw\n", n++);
    printf("Delete the .raw files afterwards except build\\etw_1k.raw and build\\etw_10k.raw (W3 replays).\n");
}

int wmain(int argc, wchar_t **argv)
{
    if (argc == 2 && !wcscmp(argv[1], L"-runs")) {
        print_runs();
        return 0;
    }
    if (argc != 2) {
        fprintf(stderr, "usage: etw_report <file.raw>   (a file from etw_spike -o)\n"
                        "       etw_report -runs        (only the list of spike runs)\n");
        return 2;
    }
    if (!load(argv[1])) return 1;
    if (!g_nrec) return 1;

    g_order = xcalloc(g_nrec, sizeof *g_order);
    for (size_t i = 0; i < g_nrec; i++) g_order[i] = i;
    qsort(g_order, g_nrec, sizeof *g_order, cmp_order);
    size_t first = 0;
    while (first < g_nrec && g_rec[g_order[first]].ts == 0) first++;
    uint64_t t0 = first < g_nrec ? g_rec[g_order[first]].ts : 0, t1 = g_rec[g_order[g_nrec - 1]].ts;
    uint64_t back = 0, max_ts = 0;
    for (size_t i = 0; i < g_nrec; i++) {
        if (g_rec[i].ts < max_ts) back++;
        else max_ts = g_rec[i].ts;
    }
    printf("records delivered earlier than one before them: %llu\n", (unsigned long long)back);

    report_types(t0, t1);
    threads_build();
    pair_stacks();
    brackets_build();
    symbols_init();
    threads_roles();
    report_target();
    report_setname();
    print_runs();
    SymCleanup(g_sym);
    return 0;
}
