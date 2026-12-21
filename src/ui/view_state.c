#include "ui/view_state.h"

#include <stdlib.h>
#include <string.h>

void view_state_init(ViewState *vs)
{
    memset(vs, 0, sizeof *vs);
    vs->query.start_ns = 0;
    vs->query.end_ns = SESSION_TIME_OPEN;
    vs->query.mode = QUERY_ON_CPU;
    vs->query.flags = QUERY_FOLD_STUBS;
    vs->follow = true;
}

void view_state_free(ViewState *vs)
{
    free(vs->threads);
    free(vs->processes);
    free(vs->modules);
    free(vs->search);
    memset(vs, 0, sizeof *vs);
}

void view_set_mode(ViewState *vs, QueryMode mode)
{
    if (vs->query.mode == (uint32_t)mode) return;
    vs->query.mode = mode;
    vs->query_gen++;
}

void view_set_range(ViewState *vs, uint64_t start_ns, uint64_t end_ns)
{
    if (vs->query.start_ns == start_ns && vs->query.end_ns == end_ns) return;
    vs->query.start_ns = start_ns;
    vs->query.end_ns = end_ns;
    vs->follow = end_ns == SESSION_TIME_OPEN;
    vs->query_gen++;
}

void view_set_follow(ViewState *vs, bool follow, uint64_t now_ns)
{
    if (follow == vs->follow) return;
    view_set_range(vs, vs->query.start_ns, follow ? SESSION_TIME_OPEN : now_ns);
}

void view_set_flags(ViewState *vs, uint32_t query_flags)
{
    if (vs->query.flags == query_flags) return;
    vs->query.flags = query_flags;
    vs->query_gen++;
}

/* Replace a list with a copy; false (and no change) when out of memory. */
static bool set_list(void **store, uint32_t *count, const void *src, uint32_t n, size_t elem)
{
    if (*count == n && (n == 0 || memcmp(*store, src, (size_t)n * elem) == 0)) return false;
    void *copy = NULL;
    if (n) {
        copy = malloc((size_t)n * elem);
        if (!copy) return false;
        memcpy(copy, src, (size_t)n * elem);
    }
    free(*store);
    *store = copy;
    *count = n;
    return true;
}

void view_set_search(ViewState *vs, const char *text, uint32_t len)
{
    if (set_list((void **)&vs->search, &vs->query.search_len, text, len, 1)) {
        vs->query.search = vs->search;
        vs->query_gen++;
    }
}

void view_set_threads(ViewState *vs, const uint32_t *sorted, uint32_t n)
{
    if (set_list((void **)&vs->threads, &vs->query.thread_count, sorted, n, sizeof *sorted)) {
        vs->query.threads = vs->threads;
        vs->query_gen++;
        vs->list_gen++;
    }
}

void view_set_processes(ViewState *vs, const uint32_t *sorted, uint32_t n)
{
    if (set_list((void **)&vs->processes, &vs->query.process_count, sorted, n, sizeof *sorted)) {
        vs->query.processes = vs->processes;
        vs->query_gen++;
        vs->list_gen++;
    }
}

void view_set_modules(ViewState *vs, const SymModule *sorted, uint32_t n)
{
    if (set_list((void **)&vs->modules, &vs->query.module_count, sorted, n, sizeof *sorted)) {
        vs->query.modules = vs->modules;
        vs->query_gen++;
    }
}

bool view_marks_to_range(double mark_start, double mark_end, uint64_t base_ns, uint64_t window_end_ns,
                         uint64_t *start_ns, uint64_t *end_ns)
{
    if (window_end_ns <= base_ns || !(mark_end > mark_start)) return false;
    double len = (double)(window_end_ns - base_ns) / 1e9;
    double a = mark_start < 0 ? 0 : mark_start > len ? len : mark_start;
    double b = mark_end < 0 ? 0 : mark_end > len ? len : mark_end;
    uint64_t s = (uint64_t)(a * 1e9 + 0.5), e = (uint64_t)(b * 1e9 + 0.5);
    if (e > window_end_ns - base_ns) e = window_end_ns - base_ns;
    if (e <= s) return false;
    *start_ns = base_ns + s;
    *end_ns = base_ns + e;
    return true;
}

bool view_range_is_fit(double start, double end, double win_len)
{
    double eps = 1e-9 + win_len * 1e-12;
    return end > start && start > -eps && start < eps && end > win_len - eps && end < win_len + eps;
}

void view_select(ViewState *vs, const AggFuncKey *key)
{
    if (view_is_selected(vs, key)) return;
    vs->selected = *key;
    vs->has_selected = true;
    vs->selection_gen++;
}

void view_deselect(ViewState *vs)
{
    if (!vs->has_selected) return;
    vs->has_selected = false;
    vs->selection_gen++;
}

bool view_is_selected(const ViewState *vs, const AggFuncKey *key)
{
    return vs->has_selected && memcmp(&vs->selected, key, sizeof *key) == 0;
}
