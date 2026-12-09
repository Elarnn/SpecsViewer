#include "app.h"
#include "bench/ram_stress.h"
#include "config.h"
#include "ui.h"
#include "ui/nk_common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* "Stability test" group of the RAM section on the Bench page: settings,
   status and the event log. Like the CPU test group it has no scrollbar of
   its own (the height follows the content). */

static const char  *k_dur_names[] = {
  "5 min", "15 min", "30 min", "1 hour", "3 hours", "Custom", "Unlimited"
};
static const double k_dur_sec[] = { 300.0, 900.0, 1800.0, 3600.0, 10800.0, -1.0, 0.0 };
#define DUR_COUNT  ((int)(sizeof(k_dur_sec) / sizeof(k_dur_sec[0])))
#define DUR_CUSTOM 5

#define COL_OK   nk_rgb(80, 200, 120)
#define COL_BAD  nk_rgb(235, 80, 80)
#define COL_WARN nk_rgb(255, 170, 40)

#define ROW_H    18.0f
#define LOG_H    15.0f

static RamUiState g_ui;

static void fmt_hms(char *out, size_t n, double sec) {
  unsigned t = sec > 0.0 ? (unsigned)sec : 0u;
  snprintf(out, n, "%02u:%02u:%02u", t / 3600u, (t / 60u) % 60u, t % 60u);
}

static double selected_duration_sec(const struct AppState *S) {
  int d = S->ram_dur_sel;
  if (d < 0 || d >= DUR_COUNT) d = 1;
  if (d == DUR_CUSTOM) return (double)(S->ram_custom_min > 0 ? S->ram_custom_min : 1) * 60.0;
  return k_dur_sec[d];
}

static void status_line(struct nk_context *ctx, const RamUiState *u, struct nk_color vc) {
  char el[16];
  fmt_hms(el, sizeof(el), u->elapsed_sec);

  switch (u->status) {
  case RAM_STATUS_PREPARING:
    nk_label(ctx, "Allocating and locking memory...", NK_TEXT_LEFT);
    break;
  case RAM_STATUS_RUNNING:
    if (u->total_errors > 0)
      nk_label_colored(ctx, "Running: MEMORY ERRORS DETECTED", NK_TEXT_LEFT, COL_BAD);
    else
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "Running: " UI_V "%s", ram_test_name(u->test));
    break;
  case RAM_STATUS_PASSED:
    if (u->whea_errors > 0)
      nk_labelf_colored(ctx, NK_TEXT_LEFT, COL_WARN,
                        "PASSED %s, but Windows logged WHEA hardware errors", el);
    else
      nk_labelf_colored(ctx, NK_TEXT_LEFT, COL_OK, "PASSED: no memory errors in %s", el);
    break;
  case RAM_STATUS_STOPPED:
    nk_labelf_colored(ctx, NK_TEXT_LEFT, u->whea_errors > 0 ? COL_WARN : COL_OK,
                      "Stopped after %s: no memory errors", el);
    break;
  case RAM_STATUS_FAILED:
    nk_labelf_colored(ctx, NK_TEXT_LEFT, COL_BAD,
                      "FAILED: %lld memory error(s) after %s", u->total_errors, el);
    break;
  case RAM_STATUS_ERROR:
    nk_label_colored(ctx, "Could not run the test, see the log", NK_TEXT_LEFT, COL_BAD);
    break;
  default:
    nk_spacer(ctx); /* idle: nothing to report */
    break;
  }
}

void ui_ram_stress_update(struct AppState *S) {
  ram_read_ui(&S->ram, &g_ui);
}

float ui_ram_stress_group_height(const struct nk_context *ctx) {
  const RamUiState *u = &g_ui;
  const float sy = ctx->style.window.spacing.y;
  const int log_rows = u->log_n > 0 ? u->log_n : 1;
  const struct nk_user_font *font = ctx->style.font;
  return (font ? font->height : 14.0f) + 4.0f * 4.0f         /* title bar      */
       + 2.0f * ctx->style.window.group_padding.y
       + 2.0f * (24 + sy) + (ROW_H + sy) + (28 + sy)          /* settings       */
       + (6 + sy) + (20 + sy) + 3.0f * (ROW_H + sy)           /* status         */
       + (6 + sy) + (ROW_H + sy)                              /* log title      */
       + (float)log_rows * (LOG_H + sy)                       /* log            */
       + 4.0f;
}

void ui_ram_stress_group(struct nk_context *ctx, struct AppState *S) {
  const RamUiState *u = &g_ui; /* read by ui_ram_stress_update() this frame */
  const struct nk_color vc = theme_get_value_color((AppTheme)S->active_theme);
  const int other_busy = (int)S->bench.running || (int)S->stab.running;
  const int custom = (S->ram_dur_sel == DUR_CUSTOM);

  nk_layout_row_dynamic(ctx, ui_ram_stress_group_height(ctx), 1);
  /* own id: group state is keyed by name per window, the CPU section has a
     "Stability test" group as well */
  if (!nk_group_begin_titled(ctx, "RAMStabilityTest", "Stability test",
                             NK_WINDOW_TITLE | NK_WINDOW_BORDER | NK_WINDOW_NO_SCROLLBAR))
    return;

  /* ── Settings ─────────────────────────────────────────────────────────── */
  if (u->running) nk_widget_disable_begin(ctx);

  nk_layout_row_template_begin(ctx, 24);
  nk_layout_row_template_push_static(ctx, 72);
  nk_layout_row_template_push_static(ctx, 175);
  nk_layout_row_template_push_static(ctx, 14);
  nk_layout_row_template_push_static(ctx, 92);
  nk_layout_row_template_push_static(ctx, 130);
  if (custom) {
    nk_layout_row_template_push_static(ctx, 6);
    nk_layout_row_template_push_static(ctx, 64);
    nk_layout_row_template_push_static(ctx, 40);
  }
  nk_layout_row_template_push_dynamic(ctx);
  nk_layout_row_template_end(ctx);

  {
    const char *tests[RAM_TEST_COUNT];
    for (int i = 0; i < RAM_TEST_COUNT; i++) tests[i] = ram_test_name(i);
    nk_label(ctx, "Test:", NK_TEXT_LEFT);
    int sel = nk_combo(ctx, tests, RAM_TEST_COUNT, S->ram_test_sel, 22, nk_vec2(220, 180));
    if (!u->running) S->ram_test_sel = sel;
  }
  nk_spacer(ctx);
  nk_label(ctx, "Duration:", NK_TEXT_LEFT);
  {
    int sel = nk_combo(ctx, k_dur_names, DUR_COUNT, S->ram_dur_sel, 22, nk_vec2(150, 210));
    if (!u->running) S->ram_dur_sel = sel;
  }
  if (custom) {
    nk_spacer(ctx);
    if (!S->ram_custom_buf[0])
      snprintf(S->ram_custom_buf, sizeof(S->ram_custom_buf), "%d", S->ram_custom_min);
    nk_edit_string_zero_terminated(ctx, NK_EDIT_FIELD, S->ram_custom_buf,
                                   (int)sizeof(S->ram_custom_buf), nk_filter_decimal);
    int m = atoi(S->ram_custom_buf);
    if (m > 0) S->ram_custom_min = (m > 99999) ? 99999 : m;
    nk_label(ctx, "min", NK_TEXT_LEFT);
  }
  nk_spacer(ctx);

  nk_layout_row_template_begin(ctx, 24);
  nk_layout_row_template_push_static(ctx, 72);
  nk_layout_row_template_push_static(ctx, 175);
  nk_layout_row_template_push_static(ctx, 14);
  nk_layout_row_template_push_dynamic(ctx);
  nk_layout_row_template_end(ctx);
  {
    const char *amounts[RAM_AMOUNT_COUNT];
    for (int i = 0; i < RAM_AMOUNT_COUNT; i++) amounts[i] = ram_amount_name(i);
    nk_label(ctx, "Memory:", NK_TEXT_LEFT);
    int sel = nk_combo(ctx, amounts, RAM_AMOUNT_COUNT, S->ram_amount_sel, 22, nk_vec2(175, 130));
    if (!u->running) S->ram_amount_sel = sel;
  }
  nk_spacer(ctx);
  nk_checkbox_label(ctx, "Stop on first error", &S->ram_stop_on_error);

  if (u->running) nk_widget_disable_end(ctx);

  nk_layout_row_dynamic(ctx, ROW_H, 1);
  ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, UI_DIM "%s", ram_test_description(S->ram_test_sel));

  nk_layout_row_template_begin(ctx, 28);
  nk_layout_row_template_push_dynamic(ctx);
  nk_layout_row_template_push_static(ctx, 155);
  nk_layout_row_template_push_dynamic(ctx);
  nk_layout_row_template_end(ctx);
  nk_spacer(ctx);
  if (u->running) {
    if (nk_button_label(ctx, "Stop test")) ram_stop(&S->ram);
  } else if (other_busy) {
    nk_widget_disable_begin(ctx);
    nk_button_label(ctx, S->bench.running ? "Benchmark running" : "CPU test running");
    nk_widget_disable_end(ctx);
  } else if (nk_button_label(ctx, "Start test")) {
    if (ram_start(&S->ram, S->ram_test_sel, S->ram_amount_sel, selected_duration_sec(S),
                  S->ram_stop_on_error))
      config_save(S); /* remember the settings of the last run */
  }
  nk_spacer(ctx);

  /* ── Status ───────────────────────────────────────────────────────────── */
  nk_layout_row_dynamic(ctx, 6, 1);
  nk_spacer(ctx);
  nk_layout_row_dynamic(ctx, 20, 1);
  status_line(ctx, u, vc);

  {
    char el[16], du[16];
    fmt_hms(el, sizeof(el), u->elapsed_sec);
    fmt_hms(du, sizeof(du), u->duration_sec);
    const int started = u->status != RAM_STATUS_IDLE;

    nk_layout_row_dynamic(ctx, ROW_H, 2);
    if (u->duration_sec > 0.0 && started)
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "Elapsed: " UI_V "%s" UI_DIM " / %s", el, du);
    else
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "Elapsed: " UI_V "%s", el);
    if (u->total_errors > 0)
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "Memory errors: " UI_BAD "%lld", u->total_errors);
    else
      ui_rich_label(ctx, "Memory errors: " UI_V "0", NK_TEXT_LEFT, vc);

    if (u->tested_bytes > 0)
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "Tested: " UI_V "%.1f GB" UI_DIM "   %s",
                     (double)u->tested_bytes / 1073741824.0, u->locked ? "locked in RAM" : "not locked");
    else
      ui_rich_label(ctx, "Tested: " UI_DIM "-", NK_TEXT_LEFT, vc);
    if (u->whea_errors < 0)
      ui_rich_label(ctx, "WHEA errors: " UI_DIM "n/a", NK_TEXT_LEFT, vc);
    else if (u->whea_errors > 0)
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "WHEA errors: " UI_WARN "%d", u->whea_errors);
    else
      ui_rich_label(ctx, "WHEA errors: " UI_V "0", NK_TEXT_LEFT, vc);

    /* full passes over the tested memory, all patterns together */
    if (u->blocks_total > 0)
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "Coverage: " UI_V "%.1f" UI_E " passes",
                     (double)u->blocks_done / (double)u->blocks_total);
    else
      ui_rich_label(ctx, "Coverage: " UI_DIM "-", NK_TEXT_LEFT, vc);
    if (S->snap.data.ram.total_mb > 0)
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "RAM in use: " UI_V "%.1f" UI_DIM " / %.1f GB",
                     (double)S->snap.ram_rt.used_mb / 1024.0,
                     (double)S->snap.data.ram.total_mb / 1024.0);
    else
      ui_rich_label(ctx, "RAM in use: " UI_DIM "n/a", NK_TEXT_LEFT, vc);
  }

  /* ── Log (last in the group; grows up to RAM_LOG_LINES rows) ─────────── */
  nk_layout_row_dynamic(ctx, 6, 1);
  nk_spacer(ctx);
  nk_layout_row_dynamic(ctx, ROW_H, 1);
  nk_label(ctx, "Log:", NK_TEXT_LEFT);
  nk_layout_row_dynamic(ctx, LOG_H, 1);
  if (u->log_n == 0)
    ui_rich_label(ctx, UI_DIM "Memory errors and events of the test appear here.", NK_TEXT_LEFT, vc);
  for (int i = 0; i < u->log_n; i++) {
    const char *line = u->log[i];
    if (strstr(line, "wrong") || strstr(line, "with ") || strstr(line, "Could not") ||
        strstr(line, "Not enough"))
      nk_label_colored(ctx, line, NK_TEXT_LEFT, COL_BAD);
    else if (strstr(line, "WHEA") || strstr(line, "not be locked"))
      nk_label_colored(ctx, line, NK_TEXT_LEFT, COL_WARN);
    else
      nk_label(ctx, line, NK_TEXT_LEFT);
  }

  nk_group_end(ctx);
}
