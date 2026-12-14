#pragma once
#include <windows.h>
#include "bench/bench.h"

typedef enum {
    BENCH_SUBMIT_IDLE    = 0,
    BENCH_SUBMIT_PENDING = 1,
    BENCH_SUBMIT_OK      = 2,
    BENCH_SUBMIT_ERROR   = 3
} BenchSubmitStatus;

/* One card of the server's GPU reference list (GET /gpu/refs): the median
   benchmark score of all its submissions. */
#define GPU_MAX_REFS 256
typedef struct GpuReference {
    char   gpu_name[128];
    double score;          /* frames in the 60 s benchmark */
    double fps_avg;
    int    samples;
} GpuReference;

typedef struct {
    HANDLE submit_thread;
    HANDLE refs_thread;
    volatile LONG submit_status;
    volatile LONG refs_ready;               /* set to 1 when server_refs is populated */
    BenchReference server_refs[BENCH_MAX_REFS];
    int server_refs_count;

    /* GPU benchmark submit */
    HANDLE gpu_submit_thread;
    volatile LONG gpu_submit_status;        /* BenchSubmitStatus */
    char gpu_submit_msg[160];               /* server's reason for a refusal (cs) */
    CRITICAL_SECTION cs;

    /* GPU reference list, fetched with the CPU refs. Written once by the
       worker before gpu_refs_ready is set, read-only afterwards. */
    volatile LONG gpu_refs_ready;
    GpuReference *gpu_refs;                 /* malloc'd, GPU_MAX_REFS entries */
    int gpu_refs_count;
} BenchSyncState;

void bench_sync_init(BenchSyncState *bs);
void bench_sync_shutdown(BenchSyncState *bs);

/* Benchmark kernel version sent as "bench_version"; the server only accepts
   results of the kernel it was deployed for (points, since 2.2). */
#define BENCH_KERNEL_VERSION 2

/* POST /submit in a background thread. Sends the composite scores plus the
   per-sub-test points of both runs. */
void bench_sync_submit(BenchSyncState *bs, const char *cpu_name,
                       const BenchTestResult *single,
                       const BenchTestResult *multi, int threads);

/* POST /gpu/submit in a background thread: the GPU benchmark score (frames
   in the measured 60 s at 1920x1080) of the card it ran on. */
void bench_sync_submit_gpu(BenchSyncState *bs, const char *gpu_name,
                           long long score, double fps_avg, int vram_mb,
                           double load_avg /* % while measuring, < 0 = n/a */);
/* back to idle for a new benchmark run (not while a submit is in flight) */
void bench_sync_gpu_reset(BenchSyncState *bs);
/* status of the GPU submit; msg gets the server's reason when it refused */
BenchSubmitStatus bench_sync_gpu_status(BenchSyncState *bs, char *msg, size_t msg_sz);

/* GET /refs and /gpu/refs, parse in-memory, signal refs_ready and
   gpu_refs_ready. Fire-and-forget at startup. */
void bench_sync_fetch_refs(BenchSyncState *bs);

/* Parses the /gpu/refs JSON array; returns the number of entries written. */
int bench_sync_parse_gpu_refs(const char *json, GpuReference *out, int max);
