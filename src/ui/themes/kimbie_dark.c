#include "kimbie_dark.h"

/* Warm brown theme in the style of Kimbie Dark */
void theme_kimbie_dark_apply(struct nk_context *ctx) {
    struct nk_color t[NK_COLOR_COUNT];

    t[NK_COLOR_TEXT]                    = nk_rgba(243, 231, 211, 255); /* #F3E7D3, light cream */
    t[NK_COLOR_WINDOW]                  = nk_rgba( 34,  26,  15, 255); /* #221A0F, dark brown */
    t[NK_COLOR_HEADER]                  = nk_rgba( 54,  39,  18, 255); /* #362712 */
    t[NK_COLOR_BORDER]                  = nk_rgba( 94,  69,  43, 255);
    t[NK_COLOR_BUTTON]                  = nk_rgba( 66,  53,  35, 255); /* #423523 */
    t[NK_COLOR_BUTTON_HOVER]            = nk_rgba( 94,  75,  50, 255);
    t[NK_COLOR_BUTTON_ACTIVE]           = nk_rgba(110,  88,  59, 255); /* #6E583B */
    t[NK_COLOR_TOGGLE]                  = nk_rgba( 81,  65,  44, 255); /* #51412C */
    t[NK_COLOR_TOGGLE_HOVER]            = nk_rgba(110,  88,  59, 255);
    t[NK_COLOR_TOGGLE_CURSOR]           = nk_rgba(247, 154,  50, 255); /* #F79A32, orange */
    t[NK_COLOR_SELECT]                  = nk_rgba( 66,  53,  35, 255);
    t[NK_COLOR_SELECT_ACTIVE]           = nk_rgba(132,  97,  61, 255); /* #84613D */
    t[NK_COLOR_SLIDER]                  = nk_rgba( 54,  39,  18, 255);
    t[NK_COLOR_SLIDER_CURSOR]           = nk_rgba(208, 103,  47, 255);
    t[NK_COLOR_SLIDER_CURSOR_HOVER]     = nk_rgba(224, 121,  62, 255);
    t[NK_COLOR_SLIDER_CURSOR_ACTIVE]    = nk_rgba(247, 154,  50, 255);
    t[NK_COLOR_PROPERTY]                = nk_rgba( 54,  39,  18, 255);
    t[NK_COLOR_EDIT]                    = nk_rgba( 81,  65,  44, 255); /* #51412C */
    t[NK_COLOR_EDIT_CURSOR]             = nk_rgba(243, 231, 211, 255);
    t[NK_COLOR_COMBO]                   = nk_rgba( 66,  53,  35, 255);
    t[NK_COLOR_CHART]                   = nk_rgba( 46,  34,  18, 255);
    t[NK_COLOR_CHART_COLOR]             = nk_rgba(208, 103,  47, 255);
    t[NK_COLOR_CHART_COLOR_HIGHLIGHT]   = nk_rgba(247, 154,  50, 255);
    t[NK_COLOR_SCROLLBAR]               = nk_rgba( 46,  34,  18, 255);
    t[NK_COLOR_SCROLLBAR_CURSOR]        = nk_rgba( 94,  75,  50, 255);
    t[NK_COLOR_SCROLLBAR_CURSOR_HOVER]  = nk_rgba(132,  97,  61, 255);
    t[NK_COLOR_SCROLLBAR_CURSOR_ACTIVE] = nk_rgba(160, 120,  78, 255);
    t[NK_COLOR_TAB_HEADER]              = nk_rgba( 54,  39,  18, 255);

    nk_style_from_table(ctx, t);
}
