#include "ui/view.h"

void view_placeholder(ViewCtx *vc, const char *title, const char *what)
{
    cui_column(vc->ui, .pad = 12, .gap = 4) {
        cui_label(vc->ui, title);
        cui_text(vc->ui, what, .color = CUI_COLOR_TEXT_MUTED);
    }
}
