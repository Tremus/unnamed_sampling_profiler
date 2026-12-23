/* Filter bar. The query in the ViewState is the only copy of
 * every filter; the controls read it each frame and write it through the
 * view_set_* functions, which bump the generations only on a real change. The
 * timeline reads only the thread and process lists, so only those two pickers
 * restart its build (ViewState.list_gen, see update_lives).
 *
 * UI state kept here is editing state only: the text of the two text fields,
 * each reloaded from the query when it differs at the start of a frame, and
 * the scratch arrays of the open picker. Ids are session thread, process and
 * module ids; the app resets the lists when the session epoch changes. */
#include "ui/filter_bar.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cui/cui_icons.h>

#include "symbols/symbols.h"
#include "ui/filter_ids.h"

enum { PICK_THREADS, PICK_PROCESSES, PICK_MODULES, PICK_KINDS };
enum { PICK_LABEL = 96, PICK_FILTER = 48, PICK_ROW_H = 26 };

static const char *const k_pick_names[PICK_KINDS] = { "Threads", "Processes", "Modules" };
static const char *const k_pick_ids[PICK_KINDS] = { "pop-threads", "pop-processes", "pop-modules" };

typedef struct PickScratch {
    uint32_t *shown;   /* ids that pass the picker's text, in display order */
    uint32_t  cap;
    uint32_t *all;     /* modules: the session's distinct image ids */
    uint32_t  all_cap;
} PickScratch;

static char        g_search[FILTER_SEARCH_MAX];
static char        g_pick_text[PICK_KINDS][PICK_FILTER];
static PickScratch g_scratch[PICK_KINDS];

void view_filters_reset_lists(ViewState *vs)
{
    view_set_threads(vs, NULL, 0);
    view_set_processes(vs, NULL, 0);
    view_set_modules(vs, NULL, 0);
}

void view_filters_reset(ViewState *vs)
{
    view_filters_reset_lists(vs);
    view_set_search(vs, NULL, 0);
    view_set_flags(vs, vs->query.flags & QUERY_FOLD_STUBS);
}

/* ------------------------------------------------------------ list access */

static const uint32_t *list_of(const ViewState *vs, int kind, uint32_t *n)
{
    switch (kind) {
    case PICK_THREADS: *n = vs->query.thread_count; return vs->query.threads;
    case PICK_PROCESSES: *n = vs->query.process_count; return vs->query.processes;
    default: *n = vs->query.module_count; return vs->query.modules;
    }
}

static void list_store(ViewState *vs, int kind, const uint32_t *ids, uint32_t n)
{
    if (kind == PICK_THREADS) view_set_threads(vs, ids, n);
    else if (kind == PICK_PROCESSES) view_set_processes(vs, ids, n);
    else view_set_modules(vs, ids, n);
}

/* A thread or process id at or above the snapshot's count names nothing and is
 * dropped. Module ids are not pruned (an id has no upper bound to test); they
 * are cleared with the other lists when the session epoch changes. */
static void prune_lists(const ViewCtx *vc)
{
    ViewState *vs = vc->state;
    uint32_t limits[PICK_KINDS] = { vc->snap->threads, vc->snap->processes, UINT32_MAX };
    for (int k = 0; k < PICK_MODULES; k++) {
        uint32_t n;
        const uint32_t *l = list_of(vs, k, &n);
        if (n && l[n - 1] >= limits[k]) {
            uint32_t *tmp = malloc((size_t)n * sizeof *tmp);
            if (!tmp) continue;
            list_store(vs, k, tmp, filter_ids_prune(l, n, limits[k], tmp));
            free(tmp);
        }
    }
}

static bool grow(uint32_t **p, uint32_t *cap, uint32_t need)
{
    if (need <= *cap) return true;
    uint32_t c = *cap ? *cap : 64;
    while (c < need) c *= 2;
    uint32_t *q = realloc(*p, (size_t)c * sizeof **p);
    if (!q) return false;
    *p = q;
    *cap = c;
    return true;
}

/* -------------------------------------------------------------- labels */

static const char *base_name(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static void label_for(const ViewCtx *vc, int kind, uint32_t id, char *buf, size_t cap)
{
    const Session *s = vc->session;
    if (kind == PICK_THREADS) {
        const SessionThread *t = session_thread(s, id);
        const SessionString *nm = session_string(s, t->name);
        const SessionProcess *p = session_process(s, t->process);
        if (nm->len) snprintf(buf, cap, "%.*s  (tid %llu, pid %u)", (int)nm->len, nm->ptr, (unsigned long long)t->tid, (unsigned)p->pid);
        else snprintf(buf, cap, "tid %llu  (pid %u)", (unsigned long long)t->tid, (unsigned)p->pid);
    } else if (kind == PICK_PROCESSES) {
        const SessionProcess *p = session_process(s, id);
        const SessionString *nm = session_string(s, p->name);
        if (nm->len) snprintf(buf, cap, "%s  (pid %u)", base_name(nm->ptr), (unsigned)p->pid);
        else snprintf(buf, cap, "pid %u", (unsigned)p->pid);
    } else {
        SymModuleInfo mi;
        if (vc->symbols && vc->symbols->ops->module_info(vc->symbols, id, &mi))
            snprintf(buf, cap, "%s%s", mi.name, (mi.flags & SYM_MODULE_SYSTEM) ? "  (system)" : "");
        else snprintf(buf, cap, "module %u", (unsigned)id);
    }
}

static bool fbar_contains_nocase(const char *h, const char *needle)
{
    size_t nl = strlen(needle);
    if (!nl) return true;
    for (; *h; h++) {
        size_t i = 0;
        while (i < nl && h[i] && tolower((unsigned char)h[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nl) return true;
    }
    return false;
}

/* The ids the picker offers, filtered by its text. External threads and
 * processes (seen only as wakers) have no samples and are not offered. */
static uint32_t fbar_collect(const ViewCtx *vc, int kind, PickScratch *sc, const char *text)
{
    const Session *s = vc->session;
    uint32_t n = 0, total = 0;
    char label[PICK_LABEL];
    if (kind == PICK_MODULES) {
        uint32_t mods = vc->snap->modules;
        if (!grow(&sc->all, &sc->all_cap, mods ? mods : 1)) return 0;
        for (uint32_t i = 0; i < mods; i++) {
            const SessionModule *m = session_module(s, i);
            if (m->flags & SESSION_MODULE_CACHE_REGION) continue; /* the filter names images, not the cache */
            sc->all[total++] = m->sym;
        }
        total = filter_ids_unique(sc->all, total);
    } else {
        total = kind == PICK_THREADS ? vc->snap->threads : vc->snap->processes;
    }
    if (!grow(&sc->shown, &sc->cap, total ? total : 1)) return 0;
    for (uint32_t i = 0; i < total; i++) {
        uint32_t id = kind == PICK_MODULES ? sc->all[i] : i;
        if (kind == PICK_THREADS && (session_thread(s, id)->flags & SESSION_THREAD_EXTERNAL)) continue;
        if (kind == PICK_PROCESSES && (session_process(s, id)->flags & SESSION_PROC_EXTERNAL)) continue;
        if (text[0]) {
            label_for(vc, kind, id, label, sizeof label);
            if (!fbar_contains_nocase(label, text)) continue;
        }
        sc->shown[n++] = id;
    }
    return n;
}

/* ------------------------------------------------------------- pickers */

static void picker(ViewCtx *vc, int kind)
{
    cui_ctx *ui = vc->ui;
    ViewState *vs = vc->state;
    uint32_t cnt;
    const uint32_t *cur = list_of(vs, kind, &cnt);
    char title[48];
    if (cnt) snprintf(title, sizeof title, "%s (%u)###%s", k_pick_names[kind], (unsigned)cnt, k_pick_ids[kind]);
    else snprintf(title, sizeof title, "%s###%s", k_pick_names[kind], k_pick_ids[kind]);
    if (cui_button(ui, title, .size = CUI_SIZE_SM, .selected = cnt != 0, .icon_right = CUI_ICON_CHEVRON_DOWN,
                   .tooltip = "Count only the chosen ones; none chosen means all"))
        cui_popover_toggle(ui, k_pick_ids[kind]);

    cui_popover(ui, k_pick_ids[kind], .placement = CUI_PLACE_BOTTOM_START, .width = 340) {
        cui_search(ui, "pick-text", g_pick_text[kind], sizeof g_pick_text[kind], .placeholder = "Search");
        uint32_t shown = vc->stale ? 0 : fbar_collect(vc, kind, &g_scratch[kind], g_pick_text[kind]);
        if (shown == 0) {
            cui_text(ui, vc->stale ? "Clearing." : "Nothing to choose yet.", .color = CUI_COLOR_TEXT_MUTED);
        } else {
            int first, last;
            cui_virtual_list(ui, "pick-list", (int)shown, PICK_ROW_H, CUI_PX(220), &first, &last) {
                if (first < 0) first = 0;
                if (last > (int)shown) last = (int)shown;
                for (int i = first; i < last; i++) {
                    uint32_t id = g_scratch[kind].shown[i];
                    char label[PICK_LABEL];
                    label_for(vc, kind, id, label, sizeof label);
                    bool on = filter_ids_has(cur, cnt, id);
                    cui_push_id_int(ui, (int)id);
                    if (cui_checkbox(ui, label, &on)) {
                        uint32_t *out = malloc(((size_t)cnt + 1) * sizeof *out);
                        if (out) {
                            list_store(vs, kind, out, filter_ids_set(cur, cnt, id, on, out));
                            free(out);
                            /* the store freed the buffer cur pointed into: read the new one for the rows below */
                            cur = list_of(vs, kind, &cnt);
                        }
                    }
                    cui_pop_id(ui);
                }
            }
        }
        cui_row(ui, .gap = 8, .justify = CUI_JUSTIFY_END, .width = CUI_FILL) {
            if (cui_button(ui, "Clear", .size = CUI_SIZE_SM, .disabled = cnt == 0)) list_store(vs, kind, NULL, 0);
            if (cui_button(ui, "Done", .size = CUI_SIZE_SM, .variant = CUI_BUTTON_PRIMARY)) cui_popover_close(ui, k_pick_ids[kind]);
        }
    }
}

/* ----------------------------------------------------------------- bar */

static bool any_filter(const ViewState *vs)
{
    const SessionQuery *q = &vs->query;
    return q->thread_count || q->process_count || q->module_count || q->search_len ||
           (q->flags & (QUERY_HIDE_SYSTEM | QUERY_COLLAPSE_SYSTEM | QUERY_INLINED));
}

void view_filter_bar_draw(ViewCtx *vc)
{
    cui_ctx *ui = vc->ui;
    ViewState *vs = vc->state;
    if (!vc->stale) prune_lists(vc);

    /* the field shows what the query holds when something else changed it */
    uint32_t blen;
    const char *btxt = filter_search_trim(g_search, &blen);
    if (blen != vs->query.search_len || (blen && memcmp(btxt, vs->query.search, blen) != 0)) {
        uint32_t n = vs->query.search_len < FILTER_SEARCH_MAX - 1 ? vs->query.search_len : FILTER_SEARCH_MAX - 1;
        if (n) memcpy(g_search, vs->query.search, n);
        g_search[n] = 0;
    }

    cui_row(ui, .pad = 4, .gap = 8, .width = CUI_FILL, .align = CUI_ALIGN_CENTER) {
        if (cui_search(ui, "fb-search", g_search, sizeof g_search, .placeholder = "Function name",
                       .width = CUI_PX(200), .size = CUI_SIZE_SM) & CUI_CHANGED) {
            g_search[FILTER_SEARCH_MAX - 1] = 0;
            uint32_t len;
            const char *t = filter_search_trim(g_search, &len);
            view_set_search(vs, t, len);
        }
        cui_separator(ui);

        static const char *const sys[] = { "Show system", "Collapse", "Hide" };
        int mode = filter_system_mode(vs->query.flags);
        if (cui_segmented(ui, "fb-system", sys, 3, &mode, .size = CUI_SIZE_SM))
            view_set_flags(vs, filter_system_flags(vs->query.flags, mode));
        bool inl = (vs->query.flags & QUERY_INLINED) != 0;
        if (cui_checkbox(ui, "Inlined", &inl))
            view_set_flags(vs, inl ? vs->query.flags | QUERY_INLINED : vs->query.flags & ~QUERY_INLINED);
        cui_separator(ui);

        for (int k = 0; k < PICK_KINDS; k++) picker(vc, k);
        if (cui_button(ui, "Reset filters", .size = CUI_SIZE_SM, .variant = CUI_BUTTON_GHOST, .disabled = !any_filter(vs)))
            view_filters_reset(vs);
    }
}
