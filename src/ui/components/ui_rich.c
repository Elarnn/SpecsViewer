#include "ui.h"

#include <stdarg.h>
#include <stdio.h>

/* One-line label with coloured parts, see UI_V / UI_E / ... in ui.h. */

static struct nk_color part_color(int marker, struct nk_color text, struct nk_color vc) {
  switch (marker) {
  case 1: return vc.a ? vc : text;                        /* UI_V    */
  case 3: return nk_rgb(235, 80, 80);                     /* UI_BAD  */
  case 4: return nk_rgb(255, 170, 40);                    /* UI_WARN */
  case 5: return nk_rgb(80, 200, 120);                    /* UI_OK   */
  case 6: return nk_rgba(text.r, text.g, text.b, (nk_byte)(text.a * 0.55f)); /* UI_DIM */
  default: return text;                                   /* UI_E    */
  }
}

static int is_marker(char ch) { return ch >= 1 && ch <= 6; }

void ui_rich_label(struct nk_context *ctx, const char *s, nk_flags align, struct nk_color vc) {
  struct nk_rect b;
  if (!nk_widget(&b, ctx))
    return;
  const struct nk_user_font *f = ctx->style.font;
  struct nk_command_buffer *canvas = nk_window_get_canvas(ctx);
  const struct nk_color text = ctx->style.text.color;
  const float pad = ctx->style.text.padding.x;

  /* width of the visible text, for centred and right alignment */
  float total = 0.0f;
  for (const char *p = s; *p;) {
    if (is_marker(*p)) { p++; continue; }
    const char *q = p;
    while (*q && !is_marker(*q)) q++;
    total += f->width(f->userdata, f->height, p, (int)(q - p));
    p = q;
  }

  float x = b.x + pad;
  if (align & NK_TEXT_ALIGN_CENTERED)
    x = b.x + (b.w - total) * 0.5f;
  else if (align & NK_TEXT_ALIGN_RIGHT)
    x = b.x + b.w - pad - total;
  const float y = b.y + (b.h - f->height) * 0.5f;
  const float right = b.x + b.w;

  struct nk_color col = text;
  for (const char *p = s; *p && x < right;) {
    if (is_marker(*p)) {
      col = part_color(*p, text, vc);
      p++;
      continue;
    }
    const char *q = p;
    while (*q && !is_marker(*q)) q++;
    const float w = f->width(f->userdata, f->height, p, (int)(q - p));
    nk_draw_text(canvas, nk_rect(x, y, (x + w + 1.0f > right) ? right - x : w + 1.0f, f->height),
                 p, (int)(q - p), f, nk_rgba(0, 0, 0, 0), col);
    x += w;
    p = q;
  }
}

void ui_rich_labelf(struct nk_context *ctx, nk_flags align, struct nk_color vc, const char *fmt, ...) {
  char buf[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  ui_rich_label(ctx, buf, align, vc);
}
