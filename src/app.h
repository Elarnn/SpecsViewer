// app.h
#pragma once
#include "core/backend.h"
#include "ui.h"
#include "bench/bench.h"
#include "ui/nk_common.h"
#include <stdint.h>
#include <windows.h>
#include "update/updater_check.h"
#include "net/bench_sync.h"
#include "bench/stability.h"
#include "bench/ram_stress.h"
#include "bench/gpu_stress.h"
#include "core/security/secure.h"
#include "ui/overlay/overlay.h"


#define SCAN_IDLE 0
#define SCAN_RUNNING 1
#define SCAN_DONE 2
#define SCAN_ERROR 3

struct AppState {
  enum AppTab active;
  struct nk_glfw nkglfw;
  struct nk_context *ctx;
  GLFWwindow *window;

  Backend backend;
  Snapshot snap;

  BenchState bench;

  // ====== CPU stability test ======
  StabilityState stab;
  int     stab_test_sel;      /* enum StabTest */
  int     stab_dur_sel;       /* index into the duration presets */
  int     stab_custom_min;    /* "Custom" duration in minutes */
  char    stab_custom_buf[8]; /* edit buffer of the custom duration */
  nk_bool stab_stop_on_error;

  // ====== RAM stress / stability test ======
  RamStressState ram;
  int     ram_test_sel;       /* enum RamTest */
  int     ram_amount_sel;     /* enum RamAmount */
  int     ram_dur_sel;        /* index into the duration presets */
  int     ram_custom_min;
  char    ram_custom_buf[8];
  nk_bool ram_stop_on_error;

  // ====== GPU stress test / benchmark ======
  GpuStressState gpus;
  int     gpus_mode_sel;      /* enum GpuStressMode */
  int     gpus_res_sel;       /* enum GpuStressRes */
  int     gpus_dur_sel;       /* index into the duration presets */
  int     gpus_custom_min;
  char    gpus_custom_buf[8];
  nk_bool gpus_stop_on_error;
  nk_bool gpus_temp_stop;     /* stop at the temperature limit */
  int     gpus_temp_sel;      /* index into the temperature limits */
  int     gpus_started_sel;   /* GPU index the running test uses */
  int     gpus_dev_sel;       /* GPU chosen for the test, -1 = the GPU page's choice */

  // ====== Результаты Security Scan (аппаратные механизмы защиты) ======
  Snapshot sec_snap; // data.sec заполнен сканом
  CpuVulnInfo sec_vuln; // CPU vulnerabilities, filled by the scan (scan_cs)
  WinProtInfo sec_win;  // Windows protection, filled by the scan (scan_cs)
  FwInfo sec_fw;        // firmware & TPM, filled by the scan (scan_cs)
  int sec_ready;     // 1 когда результаты скана готовы
  int fp_win_open;
  int usermode_warn_open;
  int usermode_warn_dont_ask; /* 1 = suppress on future launches (saved to config) */
  char fp_text[65536];

  // ====== 3-й поток: Security Scan worker ======
  HANDLE scan_thread;
  HANDLE scan_stop_event;      // на будущее для отмены
  volatile LONG scan_state;    // SCAN_*
  volatile LONG scan_progress; // 0..1000 (проценты*10)
  CRITICAL_SECTION scan_cs;    // защита sec_snap / sec_ready

  char title[64];

  // ====== Background mode (tray) ======
  int hidden;          /* 1 = window closed to the tray, still running */
  int quit;            /* 1 = "Exit" chosen in the tray menu */
  int tray_hint_shown; /* the "still running" notification was shown (config) */

  int   active_theme;       /* AppTheme — runtime selected theme */
  int   theme_panel_open;   /* 1 = panel opening/open */
  float theme_panel_anim;   /* 0.0 closed → 1.0 fully open */

  struct nk_font *font_main;
  struct nk_font *font_cyr;
  struct nk_font *font_subheader;
  struct nk_font *font_header;

  unsigned int tex_warn;
  unsigned int tex_ok;
  unsigned int tex_danger;
  struct nk_image icon_warn;
  struct nk_image icon_ok;
  struct nk_image icon_danger;
  int warn_ready;
  int ok_ready;
  int danger_ready;

  unsigned int tex_github;
  unsigned int tex_win;
  struct nk_image icon_github;
  struct nk_image icon_win;
  int github_ready;
  int win_ready;

  // ====== Updater ======
  UpdateState updater;
  int updater_asked;
  int update_dont_ask;    /* 1 = skip popup on future launches (saved to config) */

  // ====== Bench server sync ======
  BenchSyncState bench_sync;

  // ====== HW Overlay ======
  OverlayState overlay;
  int overlay_enabled;

  // ====== Device selection (multi CPU / GPU) ======
  int   devsel_open;           /* DEVSEL_NONE / DEVSEL_CPU / DEVSEL_GPU — dropdown open */
  float devsel_anim;           /* 0.0 closed → 1.0 fully open                            */
  struct nk_rect devsel_anchor;/* bounds of the clicked device name (dropdown anchor)    */
  int   pref_cpu_sel;          /* active CPU index, persisted in config                  */
  int   pref_gpu_sel;          /* active GPU index, persisted in config                  */
};

int app_init(struct AppState *S, int w, int h, const char *title);
void app_frame(struct AppState *S);
void app_shutdown(struct AppState *S);
