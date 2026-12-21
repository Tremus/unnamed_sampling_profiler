/* Attach picker (plan 3.1, Attach): the user's processes with a name filter.
 * The list is the platform's (capture/proclist.h), re-read about once a second
 * and on Refresh; it is not model data, so this file keeps it. The view does
 * not talk to the helper: choosing Attach leaves a request that the app takes
 * after the frame (view_attach_take_request) and sends as CMD_ATTACH. */
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "capture/proclist.h"
#include "ui/attach_list.h"
#include "ui/view.h"
#include "ui/view_attach.h"

#define ATTACH_LIST_MAX 4096u
#define ATTACH_ROW_H    38.0f
#define ATTACH_REFRESH_NS 1000000000ull

static struct {
    ProcEntry list[ATTACH_LIST_MAX];
    uint32_t  shown[ATTACH_LIST_MAX]; /* indices into list passing the filter */
    uint32_t  n;
    uint64_t  read_ns;
    bool      have_list;
    bool      fixed;                  /* synthetic list: screenshots */
    char      filter[64];
    uint32_t  selected;               /* pid; 0: none */
    char      selected_name[PROCLIST_NAME_MAX]; /* its name when chosen: a reused pid is another process */
    bool      enabled;
    char      why[160];               /* when not enabled: what to do instead */
    bool      requested;
    uint32_t  request_pid;
} g_attach;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void refresh(void)
{
    g_attach.n = g_attach.fixed ? proclist_fixed(g_attach.list, ATTACH_LIST_MAX)
                                : proclist_read(g_attach.list, ATTACH_LIST_MAX);
    g_attach.read_ns = now_ns();
    g_attach.have_list = true;
}

void view_attach_configure(bool fixed_list, const char *filter)
{
    g_attach.fixed = fixed_list;
    g_attach.have_list = false;
    if (filter) snprintf(g_attach.filter, sizeof g_attach.filter, "%s", filter);
}

void view_attach_set_enabled(bool enabled, const char *why)
{
    g_attach.enabled = enabled;
    snprintf(g_attach.why, sizeof g_attach.why, "%s", why ? why : "");
}

bool view_attach_take_request(uint32_t *pid)
{
    if (!g_attach.requested) return false;
    g_attach.requested = false;
    *pid = g_attach.request_pid;
    return true;
}

void view_attach_draw(ViewCtx *vc)
{
    cui_ctx *ui = vc->ui;
    bool manual = false;
    if (!g_attach.have_list || (!g_attach.fixed && now_ns() - g_attach.read_ns >= ATTACH_REFRESH_NS)) refresh();

    cui_column(ui, .pad = 12, .gap = 8, .width = CUI_FILL, .height = CUI_FILL) {
        cui_search(ui, "filter", g_attach.filter, sizeof g_attach.filter, .placeholder = "Filter by name or pid");
        uint32_t shown = attach_filter(g_attach.list, g_attach.n, g_attach.filter, g_attach.shown, ATTACH_LIST_MAX);
        /* the choice stays only while that same process is listed and passes the filter */
        if (g_attach.selected) {
            bool found = false;
            for (uint32_t i = 0; i < shown && !found; i++) {
                const ProcEntry *e = &g_attach.list[g_attach.shown[i]];
                found = e->pid == g_attach.selected && !strcmp(e->name, g_attach.selected_name);
            }
            if (!found) g_attach.selected = 0;
        }

        if (shown == 0) {
            cui_text(ui, g_attach.n ? "No process matches the filter." : "No processes of yours were found.",
                     .color = CUI_COLOR_TEXT_MUTED);
        } else {
            int first, last;
            cui_virtual_list(ui, "procs", (int)shown, ATTACH_ROW_H, CUI_FILL, &first, &last) {
                for (int i = first; i < last; i++) {
                    const ProcEntry *e = &g_attach.list[g_attach.shown[i]];
                    char pid[24];
                    snprintf(pid, sizeof pid, "%u", (unsigned)e->pid);
                    cui_push_id_int(ui, (int)e->pid);
                    if (cui_list_item(ui, e->name, .trailing = pid, .selected = g_attach.selected == e->pid))
                    { g_attach.selected = e->pid; snprintf(g_attach.selected_name, sizeof g_attach.selected_name, "%s", e->name); }
                    cui_pop_id(ui);
                }
            }
        }

        cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER, .width = CUI_FILL) {
            bool can = g_attach.enabled && g_attach.selected != 0;
            if (cui_button(ui, "Attach", .variant = CUI_BUTTON_PRIMARY, .disabled = !can)) {
                g_attach.requested = true;
                g_attach.request_pid = g_attach.selected;
                g_attach.selected = 0; /* one click, one command */
            }
            if (cui_button(ui, "Refresh")) manual = true;
            if (!g_attach.enabled && g_attach.why[0]) cui_text(ui, g_attach.why, .color = CUI_COLOR_TEXT_MUTED);
            else if (g_attach.selected == 0) cui_text(ui, "Choose a process.", .color = CUI_COLOR_TEXT_MUTED);
        }
    }
    if (manual) refresh();
}
