#include "ui.h"
#include "ui/nk_common.h"

void ui_topbar(struct nk_context *ctx, enum AppTab *active) {
  static const char *names[] = {
      "CPU",     "RAM/Mboard", "GPU",
      "Sensors", "Bench",      "Secure", "About"}; // массив подписей кнопок

  nk_layout_row_begin(ctx, NK_DYNAMIC, 24, 7);
  for (int i = 0; i < 7; ++i)
  {
    nk_layout_row_push(ctx, 1.0f / 7.0f);
    struct nk_style_button st =
        ctx->style.button; // локальная копия стиля кнопки
    if ((int)*active == i) {
      st.border_color = theme_accent_or(nk_rgb(30, 144, 255));
      st.border = 2.0f;
    } // если кнопка активна — выделить рамкой и цветом
    if (nk_button_label_styled(ctx, &st, names[i]))
      *active = (enum AppTab)i; // кнопка: ctx — контекст; st — стиль; names[i]
                                // — текст; при клике записать активную вкладку
  }
  nk_layout_row_end(ctx); // завершить строку

  nk_style_push_vec2(ctx, &ctx->style.window.spacing,
                     nk_vec2(ctx->style.window.spacing.x,
                             0)); // временно обнулить вертикальный spacing окна
                                  // (оставив горизонтальный)
  nk_layout_row_dynamic(ctx, 1, 1); // строка высотой 1 px, одна колонка
  nk_rule_horizontal(ctx, nk_rgb(160, 160, 160),
                     1);  // нарисовать горизонтальную линию: цвет; толщина=1
  nk_style_pop_vec2(ctx); // вернуть исходный spacing окна
}
