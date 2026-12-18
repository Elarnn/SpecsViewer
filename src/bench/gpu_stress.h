#pragma once

/* GPU stress test and benchmark (OpenCL).

   One engine, two modes:
     - Stress test: a heavy procedural scene (a ray-traced Moebius strip
       with an iridescent cellular shell in a sunbeam) keeps the GPU at full load until Stop
       or the chosen duration;
     - Benchmark in two parts: the same scene at 1920x1080 for a fixed time
       (render: frames), then an "AI image" for the same time (gpu_ai.h: a
       neural network paints pictures that develop from noise; picture
       steps), through CUDA on NVIDIA cards (gpu_cuda.h: on the tensor
       cores where the card has them), else on OpenCL. Each part is scored against a reference
       card (= 1000 points), the overall score is the geometric mean of both.
   The scene is computed by OpenCL kernels, so the test also runs on cards
   without a graphics adapter (compute-only drivers, mining boards). It runs
   on the OpenCL device picked in the program (gpu_cl.h), in its own window
   like FurMark; closing the window stops the test. A scaled-down copy of the
   frames is read back on a second queue, alongside the work, and shown with
   FPS, time, temperature and errors written on top.

   Error detection without lowering the load:
     - core: a kernel with integer and float chains whose results are known
       (reference computed twice at the start) runs between frames;
     - VRAM (optional): a large part of the video memory is filled with a
       pattern and verified chunk by chunk.
   A driver reset or a failed OpenCL or CUDA command ends the test as a
   failure. */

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
  int    cl_index;                /* OpenCL device (gpu_cl_device)         */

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
  long long ai_steps;             /* benchmark: steps in the measured AI part */
  long long ai_images;            /* pictures finished in the AI part     */
  double ai_rate_now;             /* steps per second                     */
  double ai_rate_avg;
  char   ai_units[16];            /* what ran the AI part: cu_ai_units or "OpenCL" */
  long long checks;               /* core checks verified                 */
  long long core_errors;          /* core checks with a wrong result      */
  long long vram_errors;          /* wrong VRAM words                     */
  unsigned long long vram_tested_mb;
  char   adapter[128];
  int    vram_mb;                 /* dedicated video memory of the adapter */
  int    bench_phase;             /* enum GpuBenchPhase                   */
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
  long long ai_steps, ai_images;
  double ai_rate_now, ai_rate_avg;
  char   ai_units[16];
  double render_pts, ai_pts, total_pts; /* benchmark score (DONE)        */
  long long checks, core_errors, vram_errors;
  unsigned long long vram_tested_mb;
  int    bench_phase;
  char   adapter[128];
  int    vram_mb;
  int    limits;                  /* GPUS_LIMIT_*: score not comparable */
  double load_avg;                /* average GPU load while measuring, < 0 = n/a */
  int    log_n;
  char   log[GPUS_LOG_LINES][GPUS_LOG_LEN];
} GpuStressUi;

enum GpuBenchPhase {
  GPUS_PHASE_RENDER_WARMUP = 0,
  GPUS_PHASE_RENDER,              /* measuring the scene                 */
  GPUS_PHASE_AI_WARMUP,
  GPUS_PHASE_AI                   /* measuring the AI image              */
};

#define GPUS_BENCH_WARMUP_SEC     5.0   /* before the scene                */
#define GPUS_BENCH_AI_WARMUP_SEC  3.0   /* before the AI part              */
#define GPUS_BENCH_SEC           30.0   /* each measured part              */
/* Reference card (1000 points per part): RTX 3060 Laptop GPU on AC power:
   frames of the scene (OpenCL) and picture steps of the AI image (CUDA,
   tensor cores) in GPUS_BENCH_SEC. */
#define GPUS_REF_FRAMES        1780.0
#define GPUS_REF_AI_STEPS      16130.0
/* Version of the benchmark, sent with the score ("bench_version"). Bump it
   whenever the work or the run changes: scores of another version are in
   other units and the server keeps them apart. 1 = Direct3D 11 scene, 60 s,
   frames; 2 = OpenCL scene + AI image, 30 s each, points. */
#define GPUS_BENCH_SCENE_VERSION 2

/* points of a benchmark run: per part and overall (geometric mean) */
void gpu_stress_points(long long frames, long long ai_steps, double *render, double *ai,
                       double *total);

void gpu_stress_init(GpuStressState *st);
void gpu_stress_shutdown(GpuStressState *st);

/* cl_index: OpenCL device of the selected GPU (gpu_cl_device; the probe
   must be READY). Benchmark ignores mode / res / duration (scene at 1080p,
   fixed time). */
int  gpu_stress_start(GpuStressState *st, int benchmark, int mode, int res,
                      double duration_sec, int stop_on_error, int cl_index);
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
