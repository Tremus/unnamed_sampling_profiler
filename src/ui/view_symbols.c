/* Symbol settings: the dSYM search paths, persisted in
 * the user's config directory, and a table of where each module of the session
 * got its symbols. Adding or removing a path calls the symbols instance, whose
 * worker re-resolves; nothing here reads a file on the UI thread apart from
 * the tiny settings file at start and on a change. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cui/cui.h>
#include <cui/cui_app.h>

#include "symbols/symbols.h"
#include "ui/sym_paths.h"
#include "ui/view.h"
#include "ui/view_symbols.h"

#ifdef _WIN32
#define SYM_PLACEHOLDER  "C:\\path\\to\\symbols"
#define SYM_DIALOG_TITLE "Add a symbol search folder"
#define SYM_LAST_COLUMN  "Debug symbols, reason or path"
#else
#define SYM_PLACEHOLDER  "/path/to/dSYMs"
#define SYM_DIALOG_TITLE "Add a dSYM search folder"
#define SYM_LAST_COLUMN  "dSYM, reason or path"
#endif

#define IDX_MAX       50000u  /* most modules listed */
#define IDX_PER_FRAME 2048u   /* session module instances examined per frame */
#define ROW_H         28.0f

static struct {
    Symbols    *symbols;
    SymPathList paths;
    char        input[SYM_PATH_LEN];
    char        note[128];
    /* An index over the session's module instances, not a copy of model data:
     * the distinct SymModule ids in order of first appearance. Rebuilt from
     * nothing when the session epoch changes (Clear) or the instance count goes
     * down. */
    uint32_t   *ids;
    uint32_t    n, cap;
    uint8_t    *seen;         /* bit per SymModule id */
    uint32_t    seen_cap;     /* ids covered by seen */
    uint32_t    scanned;      /* session module instances examined */
    uint32_t    epoch;
    bool        epoch_known;
} g_syms;

static void index_reset(void)
{
    g_syms.n = 0;
    g_syms.scanned = 0;
    if (g_syms.seen) memset(g_syms.seen, 0, (g_syms.seen_cap + 7u) / 8u);
}

static bool seen_test_set(uint32_t id)
{
    if (id >= g_syms.seen_cap) {
        uint32_t want = id + 1024u;
        uint8_t *p = realloc(g_syms.seen, (want + 7u) / 8u);
        if (!p) return true; /* out of memory: leave it out */
        memset(p + (g_syms.seen_cap + 7u) / 8u, 0, (want + 7u) / 8u - (g_syms.seen_cap + 7u) / 8u);
        g_syms.seen = p;
        g_syms.seen_cap = want;
    }
    bool was = g_syms.seen[id >> 3] & (1u << (id & 7u));
    g_syms.seen[id >> 3] |= (uint8_t)(1u << (id & 7u));
    return was;
}

static void index_push(uint32_t id)
{
    if (g_syms.n >= IDX_MAX) return;
    if (g_syms.n == g_syms.cap) {
        uint32_t cap = g_syms.cap ? g_syms.cap * 2 : 256;
        uint32_t *p = realloc(g_syms.ids, cap * sizeof *p);
        if (!p) return;
        g_syms.ids = p;
        g_syms.cap = cap;
    }
    g_syms.ids[g_syms.n++] = id;
}

/* Brings the index up to the snapshot, a bounded step per frame. True while
 * more is left. */
static bool index_update(const ViewCtx *vc)
{
    uint32_t epoch = session_epoch(vc->session);
    if (!g_syms.epoch_known || epoch != g_syms.epoch || vc->snap->modules < g_syms.scanned) {
        index_reset();
        g_syms.epoch = epoch;
        g_syms.epoch_known = true;
    }
    uint32_t end = vc->snap->modules;
    if (end - g_syms.scanned > IDX_PER_FRAME) end = g_syms.scanned + IDX_PER_FRAME;
    for (; g_syms.scanned < end; g_syms.scanned++) {
        uint32_t id = session_module(vc->session, g_syms.scanned)->sym;
        if (id && !seen_test_set(id)) index_push(id);
    }
    return g_syms.scanned < vc->snap->modules;
}

/* ------------------------------------------------------------------ paths */

static void add_path(const char *text, bool screenshot)
{
    char norm[SYM_PATH_LEN];
    SymPathStatus s = sym_paths_add(&g_syms.paths, text, norm, sizeof norm);
    if (s != SYM_PATH_OK) {
        snprintf(g_syms.note, sizeof g_syms.note, "%s", sym_path_status_text(s));
        return;
    }
    if (!screenshot) {
        /* sym_paths_add refused a repeat, so 0 here means the resolver refused (out of memory or its list is full):
         * keep the two lists equal by not keeping the path */
        if (g_syms.symbols && !g_syms.symbols->ops->add_search_path(g_syms.symbols, norm)) {
            sym_paths_remove(&g_syms.paths, g_syms.paths.count - 1);
            snprintf(g_syms.note, sizeof g_syms.note, "The symbol reader could not take that path (its list is full or it is out of memory).");
            return;
        }
        if (!sym_paths_save(&g_syms.paths)) snprintf(g_syms.note, sizeof g_syms.note, "Added, but the list could not be saved.");
        else snprintf(g_syms.note, sizeof g_syms.note, "Added. Modules are being read again.");
    } else {
        snprintf(g_syms.note, sizeof g_syms.note, "Added.");
    }
    g_syms.input[0] = 0;
}

static void remove_path(uint32_t i, bool screenshot)
{
    if (i >= g_syms.paths.count) return;
    char p[SYM_PATH_LEN];
    memcpy(p, g_syms.paths.items[i], sizeof p);
    sym_paths_remove(&g_syms.paths, i);
    if (!screenshot) {
        if (g_syms.symbols) g_syms.symbols->ops->remove_search_path(g_syms.symbols, p);
        if (!sym_paths_save(&g_syms.paths)) snprintf(g_syms.note, sizeof g_syms.note, "Removed, but the list could not be saved.");
        else snprintf(g_syms.note, sizeof g_syms.note, "Removed. Modules are being read again.");
    } else {
        snprintf(g_syms.note, sizeof g_syms.note, "Removed.");
    }
}

void view_symbols_init(Symbols *symbols, bool screenshot)
{
    g_syms.symbols = symbols;
    memset(&g_syms.paths, 0, sizeof g_syms.paths);
    if (screenshot) { /* shown only: nothing is read, written or searched */
        sym_paths_add(&g_syms.paths, "/fixture/dsyms", NULL, 0);
        sym_paths_add(&g_syms.paths, "/fixture/build/Debug", NULL, 0);
        return;
    }
    if (sym_paths_load(&g_syms.paths) && symbols) {
        for (uint32_t i = 0; i < g_syms.paths.count;) {
            if (symbols->ops->add_search_path(symbols, g_syms.paths.items[i])) { i++; continue; }
            /* refused: not searched, so not listed (the file keeps it until the next save drops it) */
            sym_paths_remove(&g_syms.paths, i);
            snprintf(g_syms.note, sizeof g_syms.note, "A saved path could not be taken by the symbol reader and is not listed.");
        }
    }
}

/* ------------------------------------------------------------------ draw */

static void module_row(ViewCtx *vc, uint32_t id)
{
    SymModuleInfo mi;
    cui_ctx *ui = vc->ui;
    if (!vc->symbols->ops->module_info(vc->symbols, id, &mi)) {
        cui_data_grid_cell_text(ui, "?");
        cui_data_grid_cell_text(ui, "");
        cui_data_grid_cell_text(ui, "");
        return;
    }
    char name[160];
    snprintf(name, sizeof name, "%s%s", mi.name, (mi.flags & SYM_MODULE_CACHE_REGION) ? " (cache)" : "");
    cui_data_grid_cell_text(ui, name);
    cui_data_grid_cell_text(ui, sym_source_text(mi.source, mi.state));
    const char *detail = "";
    if (mi.state != SYM_STATE_DONE) detail = mi.path;
    else if (mi.debug_path[0]) detail = mi.debug_path;
    else if (mi.error[0]) detail = mi.error;
    else detail = mi.path;
    cui_data_grid_cell_text(ui, detail);
}

void view_symbols_draw(ViewCtx *vc)
{
    cui_ctx *ui = vc->ui;
    bool more = false;
    if (!vc->stale && vc->snap) more = index_update(vc);
    else index_reset();
    if (more) cui_request_redraw(ui);
    if (!g_syms.symbols) g_syms.symbols = vc->symbols;

    cui_column(ui, .pad = 12, .gap = 8, .width = CUI_FILL, .height = CUI_FILL) {
#ifdef _WIN32
        cui_heading(ui, "Debug symbol search paths", 4);
        cui_muted(ui, "A folder searched for .pdb files. Next to each binary is always searched.");
#else
        cui_heading(ui, "dSYM search paths", 4);
        cui_muted(ui, "A folder searched for .dSYM bundles, or a .dSYM bundle. Next to each binary is always searched.");
#endif
        char picked[SYM_PATH_LEN] = "";
        bool add = false;
        cui_row(ui, .gap = 6, .align = CUI_ALIGN_END, .width = CUI_FILL) {
            cui_input(ui, "path", g_syms.input, sizeof g_syms.input, .label = "Folder", .placeholder = SYM_PLACEHOLDER,
                      .width = CUI_FILL, .clearable = true);
            if (cui_button(ui, "Add", .variant = CUI_BUTTON_PRIMARY, .icon = CUI_ICON_PLUS, .disabled = !g_syms.input[0])) add = true;
            if (cui_button(ui, "Browse", .icon = CUI_ICON_FOLDER_OPEN, .tooltip = "Choose a folder",
                           .disabled = vc->screenshot)) {
                cui_file_dialog_opts o = { .kind = CUI_FILE_FOLDER, .title = SYM_DIALOG_TITLE };
                if (!cui_app_file_dialog(NULL, &o, picked, sizeof picked)) picked[0] = 0;
            }
        }
        if (add) add_path(g_syms.input, vc->screenshot);
        if (picked[0]) add_path(picked, vc->screenshot);
        if (g_syms.note[0]) cui_muted(ui, g_syms.note);

        int drop = -1;
        if (g_syms.paths.count == 0) cui_muted(ui, "No search paths added.");
        for (uint32_t i = 0; i < g_syms.paths.count; i++) {
            cui_push_id_int(ui, (int)i);
            cui_row(ui, .gap = 4, .align = CUI_ALIGN_CENTER, .width = CUI_FILL) {
                cui_text(ui, g_syms.paths.items[i], .nowrap = true, .width = CUI_FILL);
                if (cui_icon_button(ui, CUI_ICON_X, .size = CUI_SIZE_SM, .tooltip = "Remove this path")) drop = (int)i;
            }
            cui_pop_id(ui);
        }
        if (drop >= 0) remove_path((uint32_t)drop, vc->screenshot);

        cui_separator(ui);
        cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
            cui_heading(ui, "Modules", 4);
            char c[64];
            if (vc->stale) snprintf(c, sizeof c, "clearing");
            else snprintf(c, sizeof c, "%u%s", (unsigned)g_syms.n, more ? " so far" : "");
            cui_muted(ui, c);
        }
        if (vc->stale || g_syms.n == 0) {
            cui_muted(ui, vc->stale ? "Clearing the session." : "No modules in this session yet.");
        } else {
            static const cui_grid_column cols[] = {
                { "Module", 260, CUI_TEXT_LEFT, false, false, 0, false },
                { "Symbols from", 130, CUI_TEXT_LEFT, false, false, 0, false },
                { SYM_LAST_COLUMN, 520, CUI_TEXT_LEFT, false, false, 1, false },
            };
            int first, last;
            if (cui_data_grid_begin(ui, "modules", cols, 3, (int)g_syms.n, &first, &last, .row_height = ROW_H, .striped = true)) {
                for (int r = first; r < last && (uint32_t)r < g_syms.n; r++) {
                    cui_data_grid_row(ui, r);
                    module_row(vc, g_syms.ids[r]);
                }
                cui_data_grid_end(ui);
            }
        }
    }
}
