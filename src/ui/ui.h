// ui.h
#pragma once
#include "ui/nk_common.h"
#include "ui/themes/themes.h"

/* Render a spec value label. Uses theme's value accent color when configured,
   falls back to nk_label (default text color) when alpha == 0. */
static inline void nk_label_val(struct nk_context *ctx, const char *str,
                                nk_flags align, struct nk_color vc) {
    if (vc.a == 0)
        nk_label(ctx, str, align);
    else
        nk_label_colored(ctx, str, align, vc);
}

/* One-line label with coloured parts (ui/components/ui_rich.c). Markers in
   the text switch the colour of what follows:
     UI_V    the theme value colour vc (text colour when vc.a == 0)
     UI_E    back to the text colour
     UI_OK / UI_WARN / UI_BAD   green / orange / red status colours
     UI_DIM  dimmed text (secondary details)
   e.g. ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "CPU temp: " UI_V "%d C" UI_DIM "  (max %d C)", t, m);
   Keep a marker in its own literal (UI_V "1A", not "\x011A": a hex escape
   would swallow the digits after it). */
#define UI_V    "\x01"
#define UI_E    "\x02"
#define UI_BAD  "\x03"
#define UI_WARN "\x04"
#define UI_OK   "\x05"
#define UI_DIM  "\x06"
void ui_rich_label(struct nk_context *ctx, const char *s, nk_flags align, struct nk_color vc);
void ui_rich_labelf(struct nk_context *ctx, nk_flags align, struct nk_color vc, const char *fmt, ...);

/* Benchmark chart of the Bench page: title, a bar of the score against the
   reference (relative = score / reference, the yellow marker is 100 %), then
   the percentage and the score; 3 rows, 22 + 18 + 18. Without a reference the
   bar is scaled by default_ref. */
void ui_compare_chart(struct nk_context *ctx, const char *title, double score,
                      double relative, int has_ref, double default_ref,
                      struct nk_color vc);

#define TITLEBAR_H          28
#define TITLEBAR_BTN_W      40
#define TITLEBAR_THEMES_W   68   /* width of the "Themes" button */
#define TITLEBAR_LEFT_ZONE 320   /* WndProc: left interactive area (title + Themes) */

enum AppTab {
  TAB_CPU = 0,
  TAB_RAM_MBOARD,
  TAB_GPU,
  TAB_SENSORS,
  TAB_BENCH,
  TAB_SECURE,
  TAB_ABOUT
};

/* Device-selection popup state (AppState.devsel_open) */
#define DEVSEL_NONE 0
#define DEVSEL_CPU  1
#define DEVSEL_GPU  2

struct AppState; // из app.h

/* top-level контейнер кадра */
void ui_frame(struct AppState *S);

/* Win32-специфичная инициализация окна: иконка, WndProc-drag, DWM-углы */
void titlebar_win32_setup(GLFWwindow *win);

/* заголовок окна (custom title bar) */
void ui_titlebar(struct nk_context *ctx, struct AppState *S);

/* выезжающая панель смены темы */
void ui_theme_panel(struct nk_context *ctx, struct AppState *S, int ww, int wh);


/* верхняя панель */
void ui_topbar(struct nk_context *ctx, enum AppTab *active);

/* страницы */
void ui_page_cpu(struct nk_context *ctx, struct AppState *S);
void ui_page_ram(struct nk_context *ctx, const struct AppState *S);
void ui_page_gpu(struct nk_context *ctx, struct AppState *S);
void ui_page_about(struct nk_context *ctx, struct AppState *S);
void ui_page_secure(struct nk_context *ctx, const struct AppState *S);
void ui_page_sensors(struct nk_context *ctx, struct AppState *S);
void sensors_update_graphs(const struct AppState *S);
void ui_page_bench(struct nk_context *ctx, const struct AppState *S);
/* "CPU stability test" group, drawn on the Bench page under the benchmark.
   ui_stability_update() reads the test state and tracks sensor extremes —
   call it every frame, also while the group is collapsed; the height and the
   group use that state. */
void  ui_stability_update(struct AppState *S);
float ui_stability_group_height(const struct nk_context *ctx);
void  ui_stability_group(struct nk_context *ctx, struct AppState *S);
/* ── Collapsible section (ui/components/ui_section.c) ─────────────────────
   A titled, bordered group whose title bar toggles it (open: down arrow,
   collapsed: right arrow; only the title bar is drawn while collapsed).
     UiSection sec;
     if (ui_section_begin(ctx, &sec, "Id", "Title", content_h, &collapsed)) {
       ... rows, content_h tall in total ...
       nk_group_end(ctx);
     }
     ui_section_end(ctx, &sec);   // always: draws the arrow over the title bar
   A click on the title bar takes effect from the next frame. */
typedef struct UiSection {
  struct nk_rect header;    /* title bar, screen coordinates      */
  int            open;
  int            visible;
  int            collapsed_drawn; /* state this frame was laid out with */
} UiSection;
int   ui_section_begin(struct nk_context *ctx, UiSection *sec, const char *id,
                       const char *title, float content_h, int *collapsed);
void  ui_section_end(struct nk_context *ctx, const UiSection *sec);
/* total row height the section takes for content_h of content */
float ui_section_height(const struct nk_context *ctx, float content_h, int collapsed);

/* RAM stress / stability test group (RAM section of the Bench page), same
   pattern: update every frame, then height / group. */
void  ui_ram_stress_update(struct AppState *S);
float ui_ram_stress_group_height(const struct nk_context *ctx);
void  ui_ram_stress_group(struct nk_context *ctx, struct AppState *S);
/* GPU stress test / benchmark group (GPU section of the Bench page). The
   update also pushes sensors to the test window and applies the
   temperature limit, so it runs every frame even when collapsed. */
void  ui_gpu_stress_update(struct AppState *S);
float ui_gpu_stress_group_height(const struct nk_context *ctx);
void  ui_gpu_stress_group(struct nk_context *ctx, struct AppState *S);
int   ui_gpu_stress_running(const struct AppState *S);
/* 1 = the backend must also poll GPUs other than the selected one */
int   ui_gpu_stress_needs_all_gpus(const struct AppState *S);
void ui_window_hardware_fingerprint(struct nk_context *ctx, struct AppState *S, int ww,
                           int wh);
void ui_window_usermode_warn(struct nk_context *ctx, struct AppState *S, int ww,
                             int wh);
/* Device switching (several CPUs / GPUs):
   ui_device_name_dropdown() draws the device name as a clickable field with a
   dropdown arrow and toggles the list; ui_window_device_select() renders the
   list itself under the name (call once per frame after the Root window). */
void ui_device_name_dropdown(struct nk_context *ctx, struct AppState *S,
                             int kind, const char *name, struct nk_color vc);
void ui_window_device_select(struct nk_context *ctx, struct AppState *S, int ww,
                             int wh);
/* generic dropdown shutter: a panel that unfolds from (anchor_x, anchor_y).
   A left click outside the panel closes it, except inside `exclude`
   (the widget that toggles the panel — it handles its own click). */
typedef struct { const char *label; int id; } UiShutterItem;

int ui_shutter(struct nk_context   *ctx,
               const char          *panel_id,
               float                anchor_x,
               float                anchor_y,
               float                panel_w,
               struct nk_rect       exclude,
               int                 *open,
               float               *anim,
               double              *last_t,
               const char          *header,
               const UiShutterItem *items,
               int                  n_items,
               int                  active_id);

int  load_texture_rgba(const char *path, unsigned int *out_tex);
void ui_icons_load(struct AppState *S);
void ui_icons_free(struct AppState *S);

/* Nuklear lifecycle */
void nk_setup_init(struct AppState *S);
void nk_setup_render(struct AppState *S);
void nk_setup_shutdown(struct AppState *S);
