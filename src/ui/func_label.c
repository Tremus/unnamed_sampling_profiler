#include "ui/func_label.h"

#include <stdio.h>
#include <string.h>

#include "symbols/symbols.h"

static void put(char *buf, size_t cap, const char *s)
{
    if (!cap) return;
    snprintf(buf, cap, "%s", s ? s : "");
}

void view_func_name(const ViewCtx *vc, const AggFuncKey *key, char *buf, size_t cap)
{
    if (key->flags & AGG_FUNC_PROCESS) {
        uint32_t pi = (uint32_t)key->start;
        if (!vc->session || pi >= vc->snap->processes) { put(buf, cap, "process"); return; }
        const SessionProcess *p = session_process(vc->session, pi);
        const SessionString *str = p->name < vc->snap->strings ? session_string(vc->session, p->name) : NULL;
        const char *path = str ? str->ptr : "";
        const char *base = strrchr(path, '/');
        base = base ? base + 1 : path;
        if (*base) snprintf(buf, cap, "%s (pid %u)", base, (unsigned)p->pid);
        else snprintf(buf, cap, "pid %u", (unsigned)p->pid);
        return;
    }
    if (key->flags & AGG_FUNC_TRUNCATED) { put(buf, cap, "[truncated]"); return; }
    if ((key->flags & AGG_FUNC_INLINED) && key->inl_name) { put(buf, cap, key->inl_name); return; }
    if (key->flags & AGG_FUNC_NO_MODULE) {
        snprintf(buf, cap, "0x%llx", (unsigned long long)key->start);
        return;
    }
    SymLookup lk;
    SymStatus st = vc->symbols->ops->lookup(vc->symbols, key->module, key->start, 0, &lk);
    if (st == SYM_RESOLVED && lk.count > 0 && lk.frames[lk.count - 1].name) {
        put(buf, cap, lk.frames[lk.count - 1].name);
        return;
    }
    put(buf, cap, lk.fallback);
}

void view_func_module(const ViewCtx *vc, const AggFuncKey *key, char *buf, size_t cap)
{
    if (cap) buf[0] = 0;
    if (key->flags & (AGG_FUNC_PROCESS | AGG_FUNC_TRUNCATED | AGG_FUNC_NO_MODULE)) return;
    SymModuleInfo mi;
    if (key->module && vc->symbols->ops->module_info(vc->symbols, key->module, &mi)) put(buf, cap, mi.name);
}
