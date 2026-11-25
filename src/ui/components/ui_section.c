// ui_section.c — collapsible titled section (see UiSection in ui.h)
#include "ui.h"

static float section_title_h(const struct nk_context *ctx) {
  const struct nk_style_window_header *h = &ctx->style.window.header;
  return ctx->style.font->height + 2.0f * h->padding.y + 2.0f * h->label_padding.y;
}

float ui_section_height(const struct nk_context *ctx, float content_h, int collapsed) {
  const float title_h = section_title_h(ctx);
  return collapsed ? title_h + 2.0f
                   : title_h + 2.0f * ctx->style.window.group_padding.y + content_h + 4.0f;
}

int ui_section_begin(struct nk_context *ctx, UiSection *sec, const char *id,
                     const char *title, float content_h, int *collapsed) {
  const float title_h = section_title_h(ctx);

  nk_layout_row_dynamic(ctx, ui_section_height(ctx, content_h, *collapsed), 1);
  /* nk_widget_bounds accounts for the page scroll (nk_layout_widget_bounds
     does not) */
  const struct nk_rect b    = nk_widget_bounds(ctx);
  const struct nk_rect clip = ctx->current->layout->clip; /* visible page area */
  sec->header  = nk_rect(b.x, b.y, b.w, title_h);
  sec->visible = 0;

  /* the title bar reacts only where it is visible and the page takes input */
  const struct nk_input *in = &ctx->input;
  const int rom = (ctx->current->flags & NK_WINDOW_ROM) != 0;
  const int hovered = !rom &&
                      NK_INBOX(in->mouse.pos.x, in->mouse.pos.y,
                               clip.x, clip.y, clip.w, clip.h) &&
                      nk_input_is_mouse_hovering_rect(in, sec->header);
  /* toggles on the press (fires once: `clicked` marks the transition) inside
     the visible title bar; applied after this frame is laid out with the
     current state */
  const struct nk_mouse_button *lb = &in->mouse.buttons[NK_BUTTON_LEFT];
  const struct nk_vec2 cp = lb->clicked_pos;
  const int toggle = !rom && lb->down && lb->clicked &&
                     NK_INBOX(cp.x, cp.y, clip.x, clip.y, clip.w, clip.h) &&
                     NK_INBOX(cp.x, cp.y, sec->header.x, sec->header.y,
                              sec->header.w, sec->header.h);

  /* hover highlight: draw this title bar with the header hover colour */
  struct nk_style_item saved = ctx->style.window.header.normal;
  if (hovered)
    ctx->style.window.header.normal = ctx->style.window.header.hover;

  sec->open = nk_group_begin_titled(ctx, id, title,
                                    NK_WINDOW_TITLE | NK_WINDOW_BORDER |
                                    NK_WINDOW_NO_SCROLLBAR);
  ctx->style.window.header.normal = saved;
  sec->visible = 1;

  /* collapsed: only the title bar, no content */
  if (sec->open && *collapsed) {
    nk_group_end(ctx);
    sec->open = 0;
  }
  sec->collapsed_drawn = *collapsed;
  if (toggle)
    *collapsed = !*collapsed;
  return sec->open;
}

void ui_section_end(struct nk_context *ctx, const UiSection *sec) {
  if (!sec->visible)
    return;
  /* arrow at the right end of the title bar, drawn on the page canvas so it
     lies over the group's title background */
  const struct nk_rect r = sec->header;
  const float s  = ctx->style.font->height * 0.28f;
  const float cx = r.x + r.w - 10.0f - s;
  const float cy = r.y + r.h * 0.5f;
  const struct nk_color c = ctx->style.window.header.label_normal;
  struct nk_command_buffer *out = nk_window_get_canvas(ctx);
  if (sec->collapsed_drawn) /* right */
    nk_fill_triangle(out, cx - s * 0.6f, cy - s, cx - s * 0.6f, cy + s, cx + s * 0.6f, cy, c);
  else                      /* down */
    nk_fill_triangle(out, cx - s, cy - s * 0.6f, cx + s, cy - s * 0.6f, cx, cy + s * 0.6f, c);
}
