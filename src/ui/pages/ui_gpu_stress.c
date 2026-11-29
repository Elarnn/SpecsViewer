#include "app.h"
#include "bench/gpu_stress.h"
#include "config.h"
#include "ui.h"
#include "ui/nk_common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* "GPU" section of the Bench page: settings, Start stress test / Run
   benchmark, live status, the benchmark result and the event log. The test
   itself runs in its own window (bench/gpu_stress.c). */

static const char  *k_dur_names[] = {
  "5 min", "15 min", "30 min", "1 hour", "3 hours", "Custom", "Unlimited"
};
static const double k_dur_sec[] = { 300.0, 900.0, 1800.0, 3600.0, 10800.0, -1.0, 0.0 };
#define DUR_COUNT  ((int)(sizeof(k_dur_sec) / sizeof(k_dur_sec[0])))
#define DUR_CUSTOM 5

static const char *k_temp_names[] = { "75 C", "80 C", "85 C", "90 C", "95 C" };
static const int    k_temp_vals[] = { 75, 80, 85, 90, 95 };
#define TEMP_COUNT ((int)(sizeof(k_temp_vals) / sizeof(k_temp_vals[0])))

#define COL_OK   nk_rgb(80, 200, 120)
#define COL_BAD  nk_rgb(235, 80, 80)
#define COL_WARN nk_rgb(255, 170, 40)

#define ROW_H 18.0f
#define LOG_H 15.0f

static GpuStressUi g_ui;
/* sensor extremes of the current run, and the GPU it runs on */
static int    g_temp_max = -1;
static double g_power_max = 0.0;
static int    g_was_running = 0;

static void fmt_hms(char *out, size_t n, double sec) {
  unsigned t = sec > 0.0 ? (unsigned)sec : 0u;
  snprintf(out, n, "%02u:%02u:%02u", t / 3600u, (t / 60u) % 60u, t % 60u);
}

static double selected_duration_sec(const struct AppState *S) {
  int d = S->gpus_dur_sel;
  if (d < 0 || d >= DUR_COUNT) d = 1;
  if (d == DUR_CUSTOM) return (double)(S->gpus_custom_min > 0 ? S->gpus_custom_min : 1) * 60.0;
  return k_dur_sec[d];
}

int ui_gpu_stress_running(const struct AppState *S) { return (int)S->gpus.running; }

static int test_device_index(const struct AppState *S);

/* the other GPUs must be polled while a test runs, or while the test's GPU
   list names a card other than the one selected on the GPU page */
int ui_gpu_stress_needs_all_gpus(const struct AppState *S) {
  if (S->gpus.running) return 1;
  const int dev = test_device_index(S);
  return dev >= 0 && dev != S->snap.data.devices.gpu_sel;
}

/* GPU the test will run on: the one chosen in the group's GPU list, else the
   card selected on the GPU page, else the first card with a Direct3D adapter.
   -1 = none has one (the engine then uses the system default GPU). */
static int test_device_index(const struct AppState *S) {
  const DeviceList *dl = &S->snap.data.devices;
  const int pick = S->gpus_dev_sel;
  if (pick >= 0 && pick < dl->gpu_count && dl->gpus[pick].has_luid)
    return pick;
  if (dl->gpu_sel >= 0 && dl->gpu_sel < dl->gpu_count && dl->gpus[dl->gpu_sel].has_luid)
    return dl->gpu_sel;
  for (int i = 0; i < dl->gpu_count; i++)
    if (dl->gpus[i].has_luid) return i;
  return -1;
}

/* Runtime sensors of the GPU the test runs on: matched by the adapter LUID
   the engine reports. The selected GPU reads from gpu_rt, another one from
   gpus_rt (polled while the test runs). NULL = not known (yet). */
static const GpuRuntime *test_gpu_rt(const struct AppState *S) {
  const GpuStressUi *u = &g_ui;
  const DeviceList *dl = &S->snap.data.devices;
  if (!u->run_has_luid)
    return NULL;
  for (int i = 0; i < dl->gpu_count; i++) {
    const GpuInfo *g = &dl->gpus[i];
    if (!g->has_luid || g->luid_low != u->run_luid.LowPart ||
        g->luid_high != u->run_luid.HighPart)
      continue;
    if (i == dl->gpu_sel)
      return &S->snap.gpu_rt;
    return S->snap.gpus_rt_valid ? &S->snap.gpus_rt[i] : NULL;
  }
  return NULL;
}

/* every frame, also while the section is collapsed: state, sensors pushed to
   the test window, extremes and the temperature limit */
void ui_gpu_stress_update(struct AppState *S) {
  GpuStressUi *u = &g_ui;
  gpu_stress_read_ui(&S->gpus, u);

  if (u->running && !g_was_running) { g_temp_max = -1; g_power_max = 0.0; }
  g_was_running = u->running;
  if (!u->running)
    return;

  /* sensors of the GPU the test really runs on (by adapter LUID), which may
     differ from the selected one */
  const GpuRuntime *rt = test_gpu_rt(S);
  const int ok = rt != NULL;
  const int temp = (ok && (rt->avail & GPU_RT_TEMP)) ? rt->clock_temp : -1;
  const double pw = (ok && (rt->avail & GPU_RT_POWER)) ? rt->power_w : 0.0;
  gpu_stress_set_sensors(&S->gpus, temp, pw,
                         (ok && (rt->avail & GPU_RT_CORE_FREQ)) ? rt->curr_core_freq : 0,
                         (ok && (rt->avail & GPU_RT_LOAD)) ? rt->core_load : -1.0);

  if (u->status == GPUS_STATUS_RUNNING) {
    if (temp > g_temp_max) g_temp_max = temp;
    if (pw > g_power_max) g_power_max = pw;
    int lim_sel = S->gpus_temp_sel;
    if (lim_sel < 0 || lim_sel >= TEMP_COUNT) lim_sel = 3;
    if (S->gpus_temp_stop && temp >= k_temp_vals[lim_sel])
      gpu_stress_stop_temp(&S->gpus, temp);
  }
}

static void status_line(struct nk_context *ctx, const GpuStressUi *u) {
  char el[16];
  fmt_hms(el, sizeof(el), u->elapsed_sec);
  switch (u->status) {
  case GPUS_STATUS_STARTING:
    nk_label(ctx, "Status: starting (window, shaders, references)...", NK_TEXT_LEFT);
    break;
  case GPUS_STATUS_RUNNING:
    if (u->core_errors || u->vram_errors)
      nk_label_colored(ctx, "Status: running, ERRORS DETECTED", NK_TEXT_LEFT, COL_BAD);
    else if (u->benchmark)
      nk_label(ctx, u->bench_phase ? "Status: benchmark running" : "Status: benchmark warming up",
               NK_TEXT_LEFT);
    else
      nk_labelf(ctx, NK_TEXT_LEFT, "Status: stress test running (%s)", gpu_stress_mode_name(u->mode));
    break;
  case GPUS_STATUS_PASSED:
    nk_labelf_colored(ctx, NK_TEXT_LEFT, COL_OK, "PASSED: no errors in %s", el);
    break;
  case GPUS_STATUS_STOPPED:
    nk_labelf_colored(ctx, NK_TEXT_LEFT, COL_OK, "Stopped after %s: no errors", el);
    break;
  case GPUS_STATUS_TEMP_STOP:
    nk_labelf_colored(ctx, NK_TEXT_LEFT, COL_WARN, "Stopped by the temperature limit after %s", el);
    break;
  case GPUS_STATUS_FAILED:
    nk_labelf_colored(ctx, NK_TEXT_LEFT, COL_BAD, "FAILED: %lld core / %lld VRAM error(s)",
                      u->core_errors, u->vram_errors);
    break;
  case GPUS_STATUS_DONE:
    nk_label_colored(ctx, "Benchmark completed", NK_TEXT_LEFT, COL_OK);
    break;
  case GPUS_STATUS_ERROR:
    nk_label_colored(ctx, "Could not run the test or the driver was reset, see the log",
                     NK_TEXT_LEFT, COL_BAD);
    break;
  default:
    nk_label(ctx, "Status: idle", NK_TEXT_LEFT);
    break;
  }
}

float ui_gpu_stress_group_height(const struct nk_context *ctx) {
  const GpuStressUi *u = &g_ui;
  const float sy = ctx->style.window.spacing.y;
  const int log_rows = u->log_n > 0 ? u->log_n : 1;
  const int result = u->status == GPUS_STATUS_DONE;
  const struct nk_user_font *font = ctx->style.font;
  return (font ? font->height : 14.0f) + 4.0f * 4.0f        /* title bar   */
       + 2.0f * ctx->style.window.group_padding.y
       + 4.0f * (24 + sy) + (ROW_H + sy) + (28 + sy)        /* settings    */
       + (6 + sy) + (20 + sy) + 4.0f * (ROW_H + sy)         /* status      */
       + (result ? (26 + sy) : 0.0f)                        /* result      */
       + (6 + sy) + (ROW_H + sy)                            /* log title   */
       + (float)log_rows * (LOG_H + sy)                     /* log         */
       + 4.0f;
}

void ui_gpu_stress_group(struct nk_context *ctx, struct AppState *S) {
  const GpuStressUi *u = &g_ui;
  const int custom = (S->gpus_dur_sel == DUR_CUSTOM);
  const int cpu_bench = (int)S->bench.running;
  const int cpu_tests = (int)S->stab.running || (int)S->ram.running;
  const DeviceList *dl = &S->snap.data.devices;
  const int dev = test_device_index(S);          /* -1: system default GPU */
  const GpuInfo *g = dev >= 0 ? &dl->gpus[dev] : NULL;

  nk_layout_row_dynamic(ctx, ui_gpu_stress_group_height(ctx), 1);
  if (!nk_group_begin_titled(ctx, "GPUStressTest", "Stress test & benchmark",
                             NK_WINDOW_TITLE | NK_WINDOW_BORDER | NK_WINDOW_NO_SCROLLBAR))
    return;

  /* ── settings ────────────────────────────────────────────────────────── */
  if (u->running) nk_widget_disable_begin(ctx);

  /* GPU under test: only cards with a Direct3D adapter (LUID) can run it */
  nk_layout_row_template_begin(ctx, 24);
  nk_layout_row_template_push_static(ctx, 72);
  nk_layout_row_template_push_static(ctx, 443);
  nk_layout_row_template_push_dynamic(ctx);
  nk_layout_row_template_end(ctx);
  {
    static char names[MAX_GPU_DEVICES][112];
    const char *items[MAX_GPU_DEVICES];
    int map[MAX_GPU_DEVICES], n = 0, cur = 0;
    for (int i = 0; i < dl->gpu_count && n < MAX_GPU_DEVICES; i++) {
      if (!dl->gpus[i].has_luid) continue;
      snprintf(names[n], sizeof(names[n]), "#%d   %s", i + 1,
               dl->gpus[i].name[0] ? dl->gpus[i].name : "Unknown GPU");
      if (i == dev) cur = n;
      items[n] = names[n];
      map[n++] = i;
    }
    nk_label(ctx, "GPU:", NK_TEXT_LEFT);
    if (n == 0) {
      static const char *def[1] = { "System default GPU" };
      nk_combo(ctx, def, 1, 0, 22, nk_vec2(443, 60));
    } else {
      int c = nk_combo(ctx, items, n, cur, 22, nk_vec2(443, 30.0f * (float)n + 16.0f));
      if (!u->running && c != cur) {
        S->gpus_dev_sel = map[c];
        config_save(S);
      }
    }
    nk_spacer(ctx);
  }

  nk_layout_row_template_begin(ctx, 24);
  nk_layout_row_template_push_static(ctx, 72);
  nk_layout_row_template_push_static(ctx, 175);
  nk_layout_row_template_push_static(ctx, 14);
  nk_layout_row_template_push_static(ctx, 104);
  nk_layout_row_template_push_static(ctx, 150);
  nk_layout_row_template_push_dynamic(ctx);
  nk_layout_row_template_end(ctx);
  {
    const char *modes[GPUS_MODE_COUNT], *res[GPUS_RES_COUNT];
    for (int i = 0; i < GPUS_MODE_COUNT; i++) modes[i] = gpu_stress_mode_name(i);
    for (int i = 0; i < GPUS_RES_COUNT; i++) res[i] = gpu_stress_res_name(i);
    nk_label(ctx, "Mode:", NK_TEXT_LEFT);
    int m = nk_combo(ctx, modes, GPUS_MODE_COUNT, S->gpus_mode_sel, 22, nk_vec2(175, 90));
    if (!u->running) S->gpus_mode_sel = m;
    nk_spacer(ctx);
    nk_label(ctx, "Resolution:", NK_TEXT_LEFT);
    int r = nk_combo(ctx, res, GPUS_RES_COUNT, S->gpus_res_sel, 22, nk_vec2(150, 140));
    if (!u->running) S->gpus_res_sel = r;
    nk_spacer(ctx);
  }

  nk_layout_row_template_begin(ctx, 24);
  nk_layout_row_template_push_static(ctx, 72);
  nk_layout_row_template_push_static(ctx, 175);
  if (custom) {
    nk_layout_row_template_push_static(ctx, 6);
    nk_layout_row_template_push_static(ctx, 64);
    nk_layout_row_template_push_static(ctx, 40);
  }
  nk_layout_row_template_push_static(ctx, 14);
  nk_layout_row_template_push_dynamic(ctx);
  nk_layout_row_template_end(ctx);
  {
    nk_label(ctx, "Duration:", NK_TEXT_LEFT);
    int d = nk_combo(ctx, k_dur_names, DUR_COUNT, S->gpus_dur_sel, 22, nk_vec2(175, 210));
    if (!u->running) S->gpus_dur_sel = d;
    if (custom) {
      nk_spacer(ctx);
      if (!S->gpus_custom_buf[0])
        snprintf(S->gpus_custom_buf, sizeof(S->gpus_custom_buf), "%d", S->gpus_custom_min);
      nk_edit_string_zero_terminated(ctx, NK_EDIT_FIELD, S->gpus_custom_buf,
                                     (int)sizeof(S->gpus_custom_buf), nk_filter_decimal);
      int mm = atoi(S->gpus_custom_buf);
      if (mm > 0) S->gpus_custom_min = (mm > 99999) ? 99999 : mm;
      nk_label(ctx, "min", NK_TEXT_LEFT);
    }
    nk_spacer(ctx);
    nk_checkbox_label(ctx, "Stop on first error", &S->gpus_stop_on_error);
  }

  nk_layout_row_template_begin(ctx, 24);
  nk_layout_row_template_push_static(ctx, 247);
  nk_layout_row_template_push_static(ctx, 90);
  nk_layout_row_template_push_dynamic(ctx);
  nk_layout_row_template_end(ctx);
  {
    nk_checkbox_label(ctx, "Stop when the GPU reaches", &S->gpus_temp_stop);
    int t = nk_combo(ctx, k_temp_names, TEMP_COUNT, S->gpus_temp_sel, 22, nk_vec2(90, 150));
    if (!u->running) S->gpus_temp_sel = t;
    nk_spacer(ctx);
  }

  if (u->running) nk_widget_disable_end(ctx);

  nk_layout_row_dynamic(ctx, ROW_H, 1);
  nk_label(ctx, gpu_stress_mode_description(S->gpus_mode_sel), NK_TEXT_LEFT);

  /* ── buttons ─────────────────────────────────────────────────────────── */
  nk_layout_row_template_begin(ctx, 28);
  nk_layout_row_template_push_dynamic(ctx);
  nk_layout_row_template_push_static(ctx, 165);
  nk_layout_row_template_push_static(ctx, 6);
  nk_layout_row_template_push_static(ctx, 165);
  nk_layout_row_template_push_dynamic(ctx);
  nk_layout_row_template_end(ctx);
  nk_spacer(ctx);
  if (u->running) {
    if (nk_button_label(ctx, u->benchmark ? "Stop benchmark" : "Stop stress test"))
      gpu_stress_stop(&S->gpus);
    nk_spacer(ctx);
    nk_spacer(ctx);
  } else {
    const LUID luid = { g ? g->luid_low : 0, g ? g->luid_high : 0 };
    const int has_luid = g ? g->has_luid : 0;
    /* the stress test may run next to the CPU / RAM tests (full-system load),
       never next to a benchmark */
    if (cpu_bench) nk_widget_disable_begin(ctx);
    if (nk_button_label(ctx, "Start stress test") && !cpu_bench) {
      if (gpu_stress_start(&S->gpus, 0, S->gpus_mode_sel, S->gpus_res_sel,
                           selected_duration_sec(S), S->gpus_stop_on_error, has_luid, luid)) {
        S->gpus_started_sel = dev;
        config_save(S);
      }
    }
    if (cpu_bench) nk_widget_disable_end(ctx);
    nk_spacer(ctx);
    const int bench_blocked = cpu_bench || cpu_tests;
    if (bench_blocked) nk_widget_disable_begin(ctx);
    if (nk_button_label(ctx, bench_blocked ? "CPU test running" : "Run benchmark") && !bench_blocked) {
      if (gpu_stress_start(&S->gpus, 1, S->gpus_mode_sel, S->gpus_res_sel, 0.0,
                           S->gpus_stop_on_error, has_luid, luid)) {
        S->gpus_started_sel = dev;
        config_save(S);
      }
    }
    if (bench_blocked) nk_widget_disable_end(ctx);
  }
  nk_spacer(ctx);

  /* ── status ──────────────────────────────────────────────────────────── */
  nk_layout_row_dynamic(ctx, 6, 1);
  nk_spacer(ctx);
  nk_layout_row_dynamic(ctx, 20, 1);
  status_line(ctx, u);
  {
    char el[16], du[16];
    fmt_hms(el, sizeof(el), u->elapsed_sec);
    const int started = u->status != GPUS_STATUS_IDLE;
    nk_layout_row_dynamic(ctx, ROW_H, 2);

    if (u->benchmark && started) {
      fmt_hms(du, sizeof(du), GPUS_BENCH_SEC);
      nk_labelf(ctx, NK_TEXT_LEFT, "Elapsed: %s / %s", el, du);
    } else if (u->duration_sec > 0.0 && started) {
      fmt_hms(du, sizeof(du), u->duration_sec);
      nk_labelf(ctx, NK_TEXT_LEFT, "Elapsed: %s / %s", el, du);
    } else {
      nk_labelf(ctx, NK_TEXT_LEFT, "Elapsed: %s", el);
    }
    if (started)
      nk_labelf(ctx, NK_TEXT_LEFT, "FPS: %.0f   (average %.1f)", u->fps_now, u->fps_avg);
    else
      nk_label(ctx, "FPS: -", NK_TEXT_LEFT);

    if (u->core_errors)
      nk_labelf_colored(ctx, NK_TEXT_LEFT, COL_BAD, "Core errors: %lld", u->core_errors);
    else
      nk_labelf(ctx, NK_TEXT_LEFT, "Core errors: 0   (%lld checks)", u->checks);
    if (u->mode == GPUS_MODE_SHADER_VRAM && !u->benchmark && started) {
      if (u->vram_errors)
        nk_labelf_colored(ctx, NK_TEXT_LEFT, COL_BAD, "VRAM errors: %lld", u->vram_errors);
      else
        nk_labelf(ctx, NK_TEXT_LEFT, "VRAM errors: 0   (%llu GB checked)", u->vram_tested_mb / 1024ull);
    } else {
      nk_label(ctx, "VRAM errors: -", NK_TEXT_LEFT);
    }

    /* the card under test while it runs, the card in the GPU list otherwise */
    static const GpuRuntime k_none;
    const GpuRuntime *rt = &k_none;
    if (u->running) {
      const GpuRuntime *trt = test_gpu_rt(S);
      if (trt) rt = trt;
    } else if (dev < 0 || dev == dl->gpu_sel) {
      rt = &S->snap.gpu_rt;
    } else if (S->snap.gpus_rt_valid) {
      rt = &S->snap.gpus_rt[dev];
    }
    if (rt->avail & GPU_RT_TEMP) {
      if (g_temp_max > 0)
        nk_labelf(ctx, NK_TEXT_LEFT, "GPU temp: %d C   (max %d C)", rt->clock_temp, g_temp_max);
      else
        nk_labelf(ctx, NK_TEXT_LEFT, "GPU temp: %d C", rt->clock_temp);
    } else {
      nk_label(ctx, "GPU temp: n/a", NK_TEXT_LEFT);
    }
    if (rt->avail & GPU_RT_POWER) {
      if (g_power_max > 0.0)
        nk_labelf(ctx, NK_TEXT_LEFT, "Power: %.0f W   (max %.0f W)", rt->power_w, g_power_max);
      else
        nk_labelf(ctx, NK_TEXT_LEFT, "Power: %.0f W", rt->power_w);
    } else {
      nk_label(ctx, "Power: n/a", NK_TEXT_LEFT);
    }

    if (rt->avail & GPU_RT_CORE_FREQ)
      nk_labelf(ctx, NK_TEXT_LEFT, "Core clock: %d MHz", rt->curr_core_freq);
    else
      nk_label(ctx, "Core clock: n/a", NK_TEXT_LEFT);
    if (rt->avail & GPU_RT_LOAD)
      nk_labelf(ctx, NK_TEXT_LEFT, "GPU load: %.0f%%", rt->core_load);
    else
      nk_label(ctx, "GPU load: n/a", NK_TEXT_LEFT);
  }

  if (u->status == GPUS_STATUS_DONE) {
    nk_layout_row_dynamic(ctx, 26, 1);
    nk_labelf_colored(ctx, NK_TEXT_LEFT, COL_OK, "Score: %lld points   (%.1f FPS average, 1920x1080, %.0f s)",
                      u->frames, u->fps_avg, GPUS_BENCH_SEC);
  }

  /* ── log ─────────────────────────────────────────────────────────────── */
  nk_layout_row_dynamic(ctx, 6, 1);
  nk_spacer(ctx);
  nk_layout_row_dynamic(ctx, ROW_H, 1);
  nk_label(ctx, "Log:", NK_TEXT_LEFT);
  nk_layout_row_dynamic(ctx, LOG_H, 1);
  if (u->log_n == 0)
    nk_label(ctx, "The test opens its own window; closing it stops the test.", NK_TEXT_LEFT);
  for (int i = 0; i < u->log_n; i++) {
    const char *line = u->log[i];
    if (strstr(line, "wrong") || strstr(line, "reset") || strstr(line, "failed") ||
        strstr(line, "differ") || strstr(line, "not available") || strstr(line, "with "))
      nk_label_colored(ctx, line, NK_TEXT_LEFT, COL_BAD);
    else if (strstr(line, "temperature") || strstr(line, "Could not"))
      nk_label_colored(ctx, line, NK_TEXT_LEFT, COL_WARN);
    else
      nk_label(ctx, line, NK_TEXT_LEFT);
  }

  nk_group_end(ctx);
}
