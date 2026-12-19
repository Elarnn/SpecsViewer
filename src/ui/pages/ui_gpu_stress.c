#include "app.h"
#include "bench/gpu_cl.h"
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

/* Reference cards: the list of the server (taken from bench_sync), until it
   arrives the card the points are defined by. The card compared against:
   REF_AUTO = not chosen by the user, REF_NONE = none. */
#define REF_NONE (-1)
#define REF_AUTO (-2)
static const GpuReference k_ref_builtin = {
  .gpu_name = "NVIDIA GeForce RTX 3060 Laptop GPU", .score = 1000.0, .render = 1000.0, .ai = 1000.0,
};
static GpuReference       *g_refs_srv;
static const GpuReference *g_refs   = &k_ref_builtin;
static int                 g_refs_n = 1;
static int                 g_ref_sel = REF_AUTO;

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

/* OpenCL device of a card: >= 0, -1 = none, -2 = the device list is not
   ready yet */
static int cl_of(const GpuInfo *g) {
  if (gpu_cl_probe_state() != GPUCL_READY) return -2;
  return gpu_cl_match(g);
}

/* GPU the test will run on: the one chosen in the group's GPU list (also a
   card without OpenCL: the buttons then say why it cannot run), else the
   card selected on the GPU page if it has OpenCL, else the first card with
   OpenCL. -1 = no card in the list. */
static int test_device_index(const struct AppState *S) {
  const DeviceList *dl = &S->snap.data.devices;
  const int pick = S->gpus_dev_sel;
  if (pick >= 0 && pick < dl->gpu_count)
    return pick;
  const int sel = (dl->gpu_sel >= 0 && dl->gpu_sel < dl->gpu_count) ? dl->gpu_sel : -1;
  if (sel >= 0 && cl_of(&dl->gpus[sel]) != -1)
    return sel;
  for (int i = 0; i < dl->gpu_count; i++)
    if (cl_of(&dl->gpus[i]) >= 0) return i;
  return sel >= 0 ? sel : (dl->gpu_count > 0 ? 0 : -1);
}

/* Runtime sensors of the GPU the test runs on (the card it was started
   for). The selected GPU reads from gpu_rt, another one from gpus_rt
   (polled while the test runs). NULL = not known (yet). */
static const GpuRuntime *test_gpu_rt(const struct AppState *S) {
  const DeviceList *dl = &S->snap.data.devices;
  const int i = S->gpus_started_sel;
  if (i < 0 || i >= dl->gpu_count)
    return NULL;
  if (i == dl->gpu_sel)
    return &S->snap.gpu_rt;
  return S->snap.gpus_rt_valid ? &S->snap.gpus_rt[i] : NULL;
}

/* GPU name as the server keys it (normalizeGpu in the Worker): no (R)/(TM)/(C),
   no stand-alone "tm"/"r", only [a-z0-9 .+-], single spaces, lower case. */
static void gpu_key(const char *in, char *out, size_t sz) {
  char tmp[160];
  size_t n = 0;
  for (const char *p = in; *p && n + 1 < sizeof(tmp);) {
    if (p[0] == '(') {
      const char *m = NULL;
      if (!_strnicmp(p, "(R)", 3) || !_strnicmp(p, "(C)", 3)) m = p + 3;
      else if (!_strnicmp(p, "(TM)", 4)) m = p + 4;
      if (m) { p = m; continue; }
    }
    char c = *p++;
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '+' || c == '-'))
      c = ' ';
    tmp[n++] = c;
  }
  tmp[n] = '\0';

  /* words, without "tm" / "r", joined by single spaces */
  size_t o = 0;
  if (sz) out[0] = '\0';
  for (char *w = strtok(tmp, " "); w; w = strtok(NULL, " ")) {
    if (!strcmp(w, "tm") || !strcmp(w, "r")) continue;
    size_t wl = strlen(w);
    if (o + wl + (o ? 1 : 0) + 1 > sz) break;
    if (o) out[o++] = ' ';
    memcpy(out + o, w, wl);
    o += wl;
    out[o] = '\0';
  }
}

/* the reference list arrives from the server at start and after a submit; the
   user's choice is kept */
static void refs_update(struct AppState *S) {
  int n = 0;
  GpuReference *fresh = bench_sync_take_gpu_refs(&S->bench_sync, &n);
  if (!fresh) return;
  if (g_ref_sel >= 0) {
    int sel = REF_AUTO;
    for (int i = 0; i < n && sel < 0; i++)
      if (!strcmp(fresh[i].gpu_name, g_refs[g_ref_sel].gpu_name)) sel = i;
    g_ref_sel = sel;
  }
  free(g_refs_srv);
  g_refs_srv = fresh;
  g_refs     = fresh;
  g_refs_n   = n;
}

static int ref_find(const char *name) {
  char want[160], key[160];
  gpu_key(name, want, sizeof(want));
  for (int i = 0; i < g_refs_n && want[0]; i++) {
    gpu_key(g_refs[i].gpu_name, key, sizeof(key));
    if (!strcmp(key, want)) return i;
  }
  return REF_NONE;
}

/* index of the reference to compare card with: the user's choice, else the
   same model, else the card of 1000 points */
static int ref_index(const char *card) {
  if (g_ref_sel != REF_AUTO) return g_ref_sel;
  const int same = ref_find(card);
  return same >= 0 ? same : ref_find(k_ref_builtin.gpu_name);
}

/* every frame, also while the section is collapsed: state, sensors pushed to
   the test window, extremes and the temperature limit */
void ui_gpu_stress_update(struct AppState *S) {
  GpuStressUi *u = &g_ui;
  gpu_stress_read_ui(&S->gpus, u);
  refs_update(S);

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
    int lim_sel = S->gpus_temp_sel;
    if (lim_sel < 0 || lim_sel >= TEMP_COUNT) lim_sel = 3;
    if (S->gpus_temp_stop && temp >= k_temp_vals[lim_sel])
      gpu_stress_stop_temp(&S->gpus, temp);
  }
}

static void status_line(struct nk_context *ctx, const GpuStressUi *u, struct nk_color vc) {
  char el[16];
  fmt_hms(el, sizeof(el), u->elapsed_sec);
  switch (u->status) {
  case GPUS_STATUS_STARTING:
    nk_label(ctx, "Starting...", NK_TEXT_LEFT);
    break;
  case GPUS_STATUS_RUNNING:
    if (u->core_errors || u->vram_errors)
      nk_label_colored(ctx, "Running: ERRORS DETECTED", NK_TEXT_LEFT, COL_BAD);
    else if (u->benchmark) {
      static const char *k_parts[] = {
        "Running: " UI_V "benchmark 1/2, render (warm-up)",
        "Running: " UI_V "benchmark 1/2, render",
        "Running: " UI_V "benchmark 2/2, matrix math (warm-up)",
        "Running: " UI_V "benchmark 2/2, matrix math",
      };
      const int ph = u->bench_phase >= 0 && u->bench_phase <= GPUS_PHASE_AI ? u->bench_phase : 0;
      ui_rich_label(ctx, k_parts[ph], NK_TEXT_LEFT, vc);
    }
    else
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "Running: " UI_V "stress test, %s", gpu_stress_mode_name(u->mode));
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
    nk_spacer(ctx); /* idle: nothing to report */
    break;
  }
}

/* Why the score is not comparable with other cards, or NULL. */
static const char *limit_reason(const GpuStressUi *u, char *buf, size_t sz) {
  if (u->limits & GPUS_LIMIT_BATTERY)
    return "the laptop ran on battery: plug in the charger and run again";
  if (u->limits & GPUS_LIMIT_SAVER)
    return "energy saver was on: turn it off and run again";
  if (u->limits & GPUS_LIMIT_ECO)
    return "power mode was \"Best power efficiency\": set Balanced or Best performance";
  if (u->limits & GPUS_LIMIT_LOAD) {
    snprintf(buf, sz, "GPU load only %.0f%%: the frame rate was capped "
                      "(V-Sync, a frame limiter, Battery Boost?)", u->load_avg);
    return buf;
  }
  return NULL;
}

/* "Submit to server" under the charts. A run with calculation
   errors computed wrong frames: it is never submitted. */
static void ui_gpu_submit_row(struct nk_context *ctx, struct AppState *S,
                              const GpuStressUi *u, struct nk_color vc) {
  char msg[160], why[128];
  const BenchSubmitStatus st = bench_sync_gpu_status(&S->bench_sync, msg, sizeof(msg));
  const int clean = u->core_errors == 0 && u->vram_errors == 0 && u->frames > 0 && u->ai_steps > 0;

  nk_layout_row_template_begin(ctx, 28);
  nk_layout_row_template_push_static(ctx, 170);
  nk_layout_row_template_push_dynamic(ctx);
  nk_layout_row_template_end(ctx);

  if (u->status != GPUS_STATUS_DONE) {
    nk_widget_disable_begin(ctx);
    nk_button_label(ctx, "Submit to server");
    nk_widget_disable_end(ctx);
    nk_spacer(ctx);
  } else if (st == BENCH_SUBMIT_PENDING) {
    nk_widget_disable_begin(ctx);
    nk_button_label(ctx, "Submitting...");
    nk_widget_disable_end(ctx);
    nk_spacer(ctx);
  } else if (st == BENCH_SUBMIT_OK) {
    nk_widget_disable_begin(ctx);
    nk_button_label(ctx, "Submitted");
    nk_widget_disable_end(ctx);
    nk_spacer(ctx);
  } else if (clean && limit_reason(u, why, sizeof(why))) {
    /* a slowed-down card would drag its average down on the server */
    nk_widget_disable_begin(ctx);
    nk_button_label(ctx, "Submit to server");
    nk_widget_disable_end(ctx);
    ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, UI_WARN " Not comparable:" UI_DIM " %s", why);
  } else if (!clean) {
    nk_widget_disable_begin(ctx);
    nk_button_label(ctx, "Submit to server");
    nk_widget_disable_end(ctx);
    ui_rich_label(ctx, UI_BAD " Error:" UI_DIM " calculation errors in the run", NK_TEXT_LEFT, vc);
  } else {
    if (nk_button_label(ctx, st == BENCH_SUBMIT_ERROR ? "Retry submit" : "Submit to server"))
      bench_sync_submit_gpu(&S->bench_sync, u->adapter, u->frames, u->ai_steps, u->ai_units,
                            u->vram_mb, u->load_avg);
    if (st == BENCH_SUBMIT_ERROR)
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, UI_BAD " Error:" UI_DIM " %s", msg);
    else
      nk_spacer(ctx);
  }
}

/* a log line: 2 = error, 1 = warning, 0 = information */
static int log_kind(const char *line) {
  if (strstr(line, "wrong") || strstr(line, "reset") || strstr(line, "failed") ||
      strstr(line, "differ") || strstr(line, "not available") || strstr(line, "with ") ||
      strstr(line, "cannot") || strstr(line, "not enough"))
    return 2;
  if (strstr(line, "temperature") || strstr(line, "Could not"))
    return 1;
  return 0;
}

/* The event log is shown only when the run went wrong: errors, a driver
   reset, a start that failed, the temperature limit. */
static int log_shown(const GpuStressUi *u) {
  if (u->log_n <= 0) return 0;
  if (u->status == GPUS_STATUS_FAILED || u->status == GPUS_STATUS_ERROR ||
      u->status == GPUS_STATUS_TEMP_STOP || u->core_errors || u->vram_errors)
    return 1;
  for (int i = 0; i < u->log_n; i++)
    if (log_kind(u->log[i])) return 1;
  return 0;
}

/* Points of the parts measured so far: of a finished run the result, while it
   runs from the averages up to now; 0 = nothing (yet). */
static void part_points(const GpuStressUi *u, double *render, double *ai) {
  *render = *ai = 0.0;
  if (u->status == GPUS_STATUS_DONE) {
    *render = u->render_pts;
    *ai     = u->ai_pts;
  } else if (u->running && u->benchmark) {
    if (u->bench_phase > GPUS_PHASE_RENDER)
      *render = u->render_pts;
    else if (u->bench_phase == GPUS_PHASE_RENDER && u->elapsed_sec >= 1.0)
      *render = 1000.0 * u->fps_avg * GPUS_BENCH_SEC / GPUS_REF_FRAMES;
    if (u->bench_phase == GPUS_PHASE_AI && u->elapsed_sec >= 1.0)
      *ai = 1000.0 * u->ai_rate_avg * GPUS_BENCH_SEC / GPUS_REF_AI_STEPS;
  }
}

/* overall score and the two charts, as in the CPU section */
static void result_rows(struct nk_context *ctx, const GpuStressUi *u,
                        const GpuReference *r, struct nk_color vc) {
  double render, ai;
  part_points(u, &render, &ai);
  const int done = u->status == GPUS_STATUS_DONE;

  nk_layout_row_dynamic(ctx, 22, 2);
  if (done)
    ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, UI_OK "Overall score: " UI_V "%.0f" UI_E " pts", u->total_pts);
  else
    ui_rich_label(ctx, "Overall score: " UI_DIM "-", NK_TEXT_LEFT, vc);
  if (done && r && r->score > 0.0)
    ui_rich_labelf(ctx, NK_TEXT_RIGHT, vc, UI_V "%.0f%%" UI_E " of reference",
                   100.0 * u->total_pts / r->score);
  else
    nk_spacer(ctx);

  ui_compare_chart(ctx, "Render", render, r && r->render > 0.0 ? render / r->render : 0.0,
                   r != NULL, 1000.0, vc);
  nk_layout_row_dynamic(ctx, 8, 1);
  nk_spacer(ctx);
  ui_compare_chart(ctx, "Matrix", ai, r && r->ai > 0.0 ? ai / r->ai : 0.0, r != NULL, 1000.0, vc);
  nk_layout_row_dynamic(ctx, 8, 1);
  nk_spacer(ctx);
}

float ui_gpu_stress_group_height(const struct nk_context *ctx) {
  const GpuStressUi *u = &g_ui;
  const float sy = ctx->style.window.spacing.y;
  const struct nk_user_font *font = ctx->style.font;
  return (font ? font->height : 14.0f) + 4.0f * 4.0f        /* title bar   */
       + 2.0f * ctx->style.window.group_padding.y
       + 4.0f * (24 + sy) + (28 + sy)                       /* settings    */
       + (6 + sy) + (20 + sy) + 4.0f * (ROW_H + sy)         /* status      */
       + (6 + sy) + (24 + sy) + (18 + sy)                   /* reference   */
       + (22 + sy) + 2.0f * ((22 + sy) + 2.0f * (18 + sy) + (8 + sy)) /* result */
       + (28 + sy)                                          /* submit      */
       + (log_shown(u) ? (6 + sy) + (float)u->log_n * (LOG_H + sy) : 0.0f) /* log */
       + 4.0f;
}

void ui_gpu_stress_group(struct nk_context *ctx, struct AppState *S) {
  const GpuStressUi *u = &g_ui;
  const struct nk_color vc = theme_get_value_color((AppTheme)S->active_theme);
  const int custom = (S->gpus_dur_sel == DUR_CUSTOM);
  const int cpu_bench = (int)S->bench.running;
  const int cpu_tests = (int)S->stab.running || (int)S->ram.running;
  const DeviceList *dl = &S->snap.data.devices;
  /* the OpenCL devices are listed in the background the first time the
     section is shown */
  gpu_cl_probe_start();
  const int probing = gpu_cl_probe_state() != GPUCL_READY;
  const int dev = test_device_index(S);          /* -1: no card in the list */
  const GpuInfo *g = dev >= 0 ? &dl->gpus[dev] : NULL;
  /* OpenCL device to run on: the chosen card's; without a card list, the
     first OpenCL GPU */
  const int cl_dev = probing ? -1 : (g ? gpu_cl_match(g) : (gpu_cl_device_count() > 0 ? 0 : -1));
  const int no_cl = !probing && cl_dev < 0;      /* the test cannot run */

  nk_layout_row_dynamic(ctx, ui_gpu_stress_group_height(ctx), 1);
  if (!nk_group_begin_titled(ctx, "GPUStressTest", "Stress test & benchmark",
                             NK_WINDOW_TITLE | NK_WINDOW_BORDER | NK_WINDOW_NO_SCROLLBAR))
    return;

  /* ── settings ────────────────────────────────────────────────────────── */
  if (u->running) nk_widget_disable_begin(ctx);

  nk_layout_row_template_begin(ctx, 24);
  nk_layout_row_template_push_static(ctx, 84);
  nk_layout_row_template_push_static(ctx, 431);
  nk_layout_row_template_push_dynamic(ctx);
  nk_layout_row_template_end(ctx);
  {
    /* cards without OpenCL are listed too, marked: they cannot run the test */
    static char names[MAX_GPU_DEVICES][136];
    const char *items[MAX_GPU_DEVICES];
    int map[MAX_GPU_DEVICES], n = 0, cur = 0;
    for (int i = 0; i < dl->gpu_count && n < MAX_GPU_DEVICES; i++) {
      snprintf(names[n], sizeof(names[n]), "#%d   %s%s", i + 1,
               dl->gpus[i].name[0] ? dl->gpus[i].name : "Unknown GPU",
               cl_of(&dl->gpus[i]) == -1 ? "   (no OpenCL)" : "");
      if (i == dev) cur = n;
      items[n] = names[n];
      map[n++] = i;
    }
    nk_label(ctx, "GPU:", NK_TEXT_LEFT);
    if (n == 0) {
      static const char *def[1] = { "First OpenCL GPU" };
      nk_combo(ctx, def, 1, 0, 22, nk_vec2(431, 60));
    } else {
      int c = nk_combo(ctx, items, n, cur, 22, nk_vec2(431, 30.0f * (float)n + 16.0f));
      if (!u->running && c != cur) {
        S->gpus_dev_sel = map[c];
        config_save(S);
      }
    }
    nk_spacer(ctx);
  }

  nk_layout_row_template_begin(ctx, 24);
  nk_layout_row_template_push_static(ctx, 84);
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
  nk_layout_row_template_push_static(ctx, 84);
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
  nk_layout_row_template_push_static(ctx, 262);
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
    /* the stress test may run next to the CPU / RAM tests (full-system load),
       never next to a benchmark */
    const int stress_blocked = cpu_bench || cl_dev < 0;
    if (stress_blocked) nk_widget_disable_begin(ctx);
    if (nk_button_label(ctx, "Start stress test") && !stress_blocked) {
      if (gpu_stress_start(&S->gpus, 0, S->gpus_mode_sel, S->gpus_res_sel,
                           selected_duration_sec(S), S->gpus_stop_on_error, cl_dev)) {
        S->gpus_started_sel = dev;
        config_save(S);
      }
    }
    if (stress_blocked) nk_widget_disable_end(ctx);
    nk_spacer(ctx);
    const int bench_blocked = cpu_bench || cpu_tests || cl_dev < 0;
    if (bench_blocked) nk_widget_disable_begin(ctx);
    if (nk_button_label(ctx, (cpu_bench || cpu_tests) ? "CPU test running" : "Run benchmark") &&
        !bench_blocked) {
      if (gpu_stress_start(&S->gpus, 1, S->gpus_mode_sel, S->gpus_res_sel, 0.0,
                           S->gpus_stop_on_error, cl_dev)) {
        bench_sync_gpu_reset(&S->bench_sync); /* a new score to submit */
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
  if (u->running || (!probing && !no_cl))
    status_line(ctx, u, vc);
  else if (probing)
    ui_rich_label(ctx, UI_DIM "Looking for OpenCL devices...", NK_TEXT_LEFT, vc);
  else if (gpu_cl_device_count() == 0)
    ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, UI_WARN "No OpenCL:" UI_DIM " %s", gpu_cl_probe_error());
  else
    ui_rich_label(ctx, UI_WARN "No OpenCL on this card:" UI_DIM
                  " its driver does not offer it, the test cannot run on it",
                  NK_TEXT_LEFT, vc);
  {
    char el[16], du[16];
    fmt_hms(el, sizeof(el), u->elapsed_sec);
    const int started = u->status != GPUS_STATUS_IDLE;
    nk_layout_row_dynamic(ctx, ROW_H, 2);

    if (u->benchmark && started) {
      fmt_hms(du, sizeof(du), GPUS_BENCH_SEC);
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "Elapsed: " UI_V "%s" UI_DIM " / %s", el, du);
    } else if (u->duration_sec > 0.0 && started) {
      fmt_hms(du, sizeof(du), u->duration_sec);
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "Elapsed: " UI_V "%s" UI_DIM " / %s", el, du);
    } else {
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "Elapsed: " UI_V "%s", el);
    }
    if (started && u->benchmark && u->bench_phase >= GPUS_PHASE_AI_WARMUP)
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "Steps/s: " UI_V "%.0f", u->ai_rate_now);
    else if (started)
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "FPS: " UI_V "%.0f", u->fps_now);
    else
      ui_rich_label(ctx, "FPS: " UI_DIM "-", NK_TEXT_LEFT, vc);

    if (u->core_errors)
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "Core errors: " UI_BAD "%lld", u->core_errors);
    else
      ui_rich_label(ctx, "Core errors: " UI_V "0", NK_TEXT_LEFT, vc);
    if (u->mode == GPUS_MODE_SHADER_VRAM && !u->benchmark && started) {
      if (u->vram_errors)
        ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "VRAM errors: " UI_BAD "%lld", u->vram_errors);
      else
        ui_rich_label(ctx, "VRAM errors: " UI_V "0", NK_TEXT_LEFT, vc);
    } else {
      ui_rich_label(ctx, "VRAM errors: " UI_DIM "-", NK_TEXT_LEFT, vc);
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
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "GPU temp: " UI_V "%d C", rt->clock_temp);
    } else {
      ui_rich_label(ctx, "GPU temp: " UI_DIM "n/a", NK_TEXT_LEFT, vc);
    }
    if (rt->avail & GPU_RT_POWER) {
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "Power: " UI_V "%.0f W", rt->power_w);
    } else {
      ui_rich_label(ctx, "Power: " UI_DIM "n/a", NK_TEXT_LEFT, vc);
    }

    if (rt->avail & GPU_RT_CORE_FREQ)
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "Core clock: " UI_V "%d MHz", rt->curr_core_freq);
    else
      ui_rich_label(ctx, "Core clock: " UI_DIM "n/a", NK_TEXT_LEFT, vc);
    if (rt->avail & GPU_RT_LOAD)
      ui_rich_labelf(ctx, NK_TEXT_LEFT, vc, "GPU load: " UI_V "%.0f%%", rt->core_load);
    else
      ui_rich_label(ctx, "GPU load: " UI_DIM "n/a", NK_TEXT_LEFT, vc);
  }

  /* ── result ──────────────────────────────────────────────────────────── */
  /* the card to compare with, chosen before the run: right above the bars,
     away from the GPU list so that the two cards are not mixed up */
  const GpuClDevice *cd = cl_dev >= 0 ? gpu_cl_device(cl_dev) : NULL;
  const int shows_run = u->benchmark && (u->running || u->status == GPUS_STATUS_DONE);
  const int ref_i = ref_index(shows_run && u->adapter[0] ? u->adapter
                              : cd ? cd->name : g ? g->name : "");
  const GpuReference *ref = ref_i >= 0 && ref_i < g_refs_n ? &g_refs[ref_i] : NULL;
  nk_layout_row_dynamic(ctx, 6, 1);
  nk_spacer(ctx);
  if (u->running) nk_widget_disable_begin(ctx);
  nk_layout_row_template_begin(ctx, 24);
  nk_layout_row_template_push_static(ctx, 94);   /* the list ends where the GPU list does */
  nk_layout_row_template_push_static(ctx, 421);
  nk_layout_row_template_push_dynamic(ctx);
  nk_layout_row_template_end(ctx);
  {
    static const char *items[GPU_MAX_REFS + 1];
    items[0] = "-- None --";
    for (int i = 0; i < g_refs_n; i++) items[i + 1] = g_refs[i].gpu_name;
    const int cur = ref ? ref_i + 1 : 0;
    const float list_h = 30.0f * (float)(g_refs_n + 1 < 10 ? g_refs_n + 1 : 10) + 16.0f;
    nk_label(ctx, "Reference:", NK_TEXT_LEFT);
    const int c = nk_combo(ctx, items, g_refs_n + 1, cur, 22, nk_vec2(421, list_h));
    if (!u->running && c != cur) {
      g_ref_sel = c - 1;
      ref = c > 0 ? &g_refs[c - 1] : NULL;
    }
    nk_spacer(ctx);
  }
  if (u->running) nk_widget_disable_end(ctx);
  nk_layout_row_dynamic(ctx, 18, 1);
  if (ref)
    ui_rich_labelf(ctx, NK_TEXT_LEFT, vc,
                   "Reference score:   overall " UI_V "%.0f" UI_E "   render " UI_V "%.0f" UI_E
                   "   matrix " UI_V "%.0f" UI_E " pts", ref->score, ref->render, ref->ai);
  else
    nk_spacer(ctx);
  result_rows(ctx, u, ref, vc);
  ui_gpu_submit_row(ctx, S, u, vc);

  /* ── events of the last run: only when something went wrong ─────────── */
  if (log_shown(u)) {
    nk_layout_row_dynamic(ctx, 6, 1);
    nk_spacer(ctx);
    nk_layout_row_dynamic(ctx, LOG_H, 1);
  }
  for (int i = 0; log_shown(u) && i < u->log_n; i++) {
    const char *line = u->log[i];
    const int kind = log_kind(line);
    if (kind == 2)
      nk_label_colored(ctx, line, NK_TEXT_LEFT, COL_BAD);
    else if (kind == 1)
      nk_label_colored(ctx, line, NK_TEXT_LEFT, COL_WARN);
    else
      nk_label(ctx, line, NK_TEXT_LEFT);
  }

  nk_group_end(ctx);
}
