#pragma once

/* GPU stress test and benchmark (Direct3D 11).

   One engine, two modes:
     - Stress test: a heavy procedural scene (a ray-traced Moebius strip
       with an iridescent cellular shell in a sunbeam) keeps the GPU at full load until Stop
       or the chosen duration;
     - Benchmark: the same scene at 1920x1080 for a fixed time; the score is
       the number of frames rendered.
   The test runs on the GPU picked in the program (DXGI adapter by LUID), in
   its own window like FurMark; closing the window stops the test. The scene
   is drawn off screen at the chosen resolution and scaled into the window,
   with FPS, time, temperature and errors written on top.

   Error detection without lowering the load:
     - core: a compute shader with integer and float chains whose results are
       known (reference computed twice at the start) runs between frames;
     - VRAM (optional): a large part of the video memory is filled with a
       pattern and verified chunk by chunk.
   A driver reset (TDR, "device removed") ends the test as a failure. */

#include <windows.h>

/* Why a benchmark score is not comparable (GpuStressUi.limits): the card
   did not run at its normal speed. Such a score is shown but not submitted. */
#define GPUS_LIMIT_BATTERY  0x01  /* laptop on battery during the run          */
#define GPUS_LIMIT_SAVER    0x02  /* energy / battery saver on                  */
#define GPUS_LIMIT_ECO      0x04  /* power mode "best power efficiency" or the
                                     "Power saver" plan                         */
#define GPUS_LIMIT_LOAD     0x08  /* GPU not fully loaded: frame rate capped by
                                     V-Sync, a frame limiter, Battery Boost...  */
#define GPUS_MIN_BENCH_LOAD 85.0  /* % average load below which the FPS was capped */

#define GPUS_LOG_LINES 8
#define GPUS_LOG_LEN   128

enum GpuStressMode {
  GPUS_MODE_SHADER = 0, /* scene + core checks                 */
  GPUS_MODE_SHADER_VRAM,/* scene + core checks + VRAM pattern   */
  GPUS_MODE_COUNT
};

enum GpuStressRes {
  GPUS_RES_720 = 0,
  GPUS_RES_1080,
  GPUS_RES_1440,
  GPUS_RES_2160,
  GPUS_RES_COUNT
};

enum GpuStressStatus {
  GPUS_STATUS_IDLE = 0,
  GPUS_STATUS_STARTING,   /* window, device, shaders, references     */
  GPUS_STATUS_RUNNING,
  GPUS_STATUS_PASSED,     /* stress: full duration without errors     */
  GPUS_STATUS_STOPPED,    /* stopped by the user / window closed      */
  GPUS_STATUS_FAILED,     /* calculation or VRAM errors               */
  GPUS_STATUS_TEMP_STOP,  /* stopped by the temperature limit         */
  GPUS_STATUS_DONE,       /* benchmark finished                       */
  GPUS_STATUS_ERROR       /* could not start, or the driver was reset */
};

typedef struct GpuStressState {
  HANDLE thread;
  HANDLE stop_event;
  CRITICAL_SECTION cs;

  volatile LONG running;
  volatile LONG status;           /* enum GpuStressStatus */

  /* settings of the current run */
  int    benchmark;               /* 1 = benchmark, 0 = stress test        */
  int    mode;
  int    res;
  double duration_sec;            /* stress: 0 = until Stop                */
  int    stop_on_error;
  LUID   luid;                    /* adapter, LowPart = HighPart = 0: default */
  int    has_luid;
  LUID   run_luid;                /* adapter the test really runs on (cs) */
  int    run_has_luid;

  /* sensors pushed by the UI thread, drawn in the window (cs) */
  int    temp_c;                  /* -1 = n/a */
  double power_w;                 /* <= 0 = n/a */
  int    core_mhz;                /* 0 = n/a */
  double load;                    /* < 0 = n/a */
  volatile LONG stop_reason_temp; /* set by gpu_stress_stop_temp */

  /* results (cs) */
  LARGE_INTEGER start_qpc;
  double elapsed_sec;             /* load time (benchmark: measured part) */
  long long frames;               /* frames in the measured part          */
  double fps_now;
  double fps_avg;
  long long checks;               /* core checks verified                 */
  long long core_errors;          /* core checks with a wrong result      */
  long long vram_errors;          /* wrong VRAM words                     */
  unsigned long long vram_tested_mb;
  char   adapter[128];
  int    vram_mb;                 /* dedicated video memory of the adapter */
  int    bench_phase;             /* 0 warm-up, 1 measuring               */
  int    limits;                  /* GPUS_LIMIT_* seen while measuring    */
  double load_sum;                /* GPU load samples while measuring     */
  int    load_n;

  char log[GPUS_LOG_LINES][GPUS_LOG_LEN];
  int  log_count;
} GpuStressState;

typedef struct GpuStressUi {
  int    running;
  enum GpuStressStatus status;
  int    benchmark;
  int    mode;
  int    res;
  double duration_sec;
  double elapsed_sec;
  long long frames;
  double fps_now, fps_avg;
  long long checks, core_errors, vram_errors;
  unsigned long long vram_tested_mb;
  int    bench_phase;
  char   adapter[128];
  int    vram_mb;
  int    limits;                  /* GPUS_LIMIT_*: score not comparable */
  double load_avg;                /* average GPU load while measuring, < 0 = n/a */
  LUID   run_luid;                /* adapter the test runs on */
  int    run_has_luid;
  int    log_n;
  char   log[GPUS_LOG_LINES][GPUS_LOG_LEN];
} GpuStressUi;

#define GPUS_BENCH_WARMUP_SEC  5.0
#define GPUS_BENCH_SEC        60.0
/* Version of the benchmark scene, sent with the score ("bench_version").
   Bump it whenever the scene or the run changes: scores of another scene are
   in other units and the server keeps them apart. */
#define GPUS_BENCH_SCENE_VERSION 1

void gpu_stress_init(GpuStressState *st);
void gpu_stress_shutdown(GpuStressState *st);

/* luid: adapter of the selected GPU (has_luid = 0: system default GPU).
   Benchmark ignores mode / res / duration (scene at 1080p, fixed time). */
int  gpu_stress_start(GpuStressState *st, int benchmark, int mode, int res,
                      double duration_sec, int stop_on_error, int has_luid, LUID luid);
void gpu_stress_stop(GpuStressState *st);
/* stop because the GPU reached the temperature limit (logged as such) */
void gpu_stress_stop_temp(GpuStressState *st, int temp_c);
/* current sensor values, drawn in the test window */
void gpu_stress_set_sensors(GpuStressState *st, int temp_c, double power_w,
                            int core_mhz, double load);
void gpu_stress_read_ui(GpuStressState *st, GpuStressUi *out);

const char *gpu_stress_mode_name(int mode);
const char *gpu_stress_mode_description(int mode);
const char *gpu_stress_res_name(int res);
