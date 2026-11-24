// gpu_amd.c
// AMD Radeon GPUs via ADLX (AMD Device Library eXtra), C interface.
// amdadlx64.dll ships with the AMD Adrenalin driver and is loaded at runtime
// by ADLXHelper (libs/ADLX/C), so the program works on machines without it.
// The library is only initialised when an AMD adapter (VEN_1002) is present.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ADLX/C/ADLXHelper.h"
#include "ADLX/Include/ISystem2.h"
#include "ADLX/Include/IPerformanceMonitoring.h"
#include "../../components.h"

#define AMD_MAX_GPUS 8

typedef struct AmdGpu {
  IADLXGPU *gpu;
  unsigned  dev, subsys, rev; /* subsys stored as (subvendor << 16) | subdevice */
  int       has_luid;
  ADLX_LUID luid;
  int       used;
} AmdGpu;

static int    g_state = 0; /* 0 = not tried, 1 = ok, -1 = n/a */
static AmdGpu g_gpus[AMD_MAX_GPUS];
static int    g_ngpu = 0;
static IADLXPerformanceMonitoringServices *g_perf = NULL;

static unsigned hex_str(const char *s) {
  return s ? (unsigned)strtoul(s, NULL, 16) : 0u; /* "0x73BF" or "73BF" */
}

static int adlx_open(void) {
  if (g_state)
    return g_state > 0;
  g_state = -1;

  if (!ADLX_SUCCEEDED(ADLXHelper_Initialize()))
    return 0;

  IADLXSystem *sys = ADLXHelper_GetSystemServices();
  IADLXGPUList *list = NULL;
  if (!sys || !ADLX_SUCCEEDED(sys->pVtbl->GetGPUs(sys, &list)) || !list) {
    ADLXHelper_Terminate();
    return 0;
  }

  g_ngpu = 0;
  const adlx_uint end = list->pVtbl->End(list);
  for (adlx_uint i = list->pVtbl->Begin(list); i != end && g_ngpu < AMD_MAX_GPUS; i++) {
    IADLXGPU *gpu = NULL;
    if (!ADLX_SUCCEEDED(list->pVtbl->At_GPUList(list, i, &gpu)) || !gpu)
      continue;

    AmdGpu *a = &g_gpus[g_ngpu];
    memset(a, 0, sizeof(*a));
    a->gpu = gpu; /* keeps the reference until shutdown */

    const char *s = NULL;
    if (ADLX_SUCCEEDED(gpu->pVtbl->DeviceId(gpu, &s)))
      a->dev = hex_str(s);
    if (ADLX_SUCCEEDED(gpu->pVtbl->RevisionId(gpu, &s)))
      a->rev = hex_str(s);
    {
      unsigned sv = 0, sd = 0;
      if (ADLX_SUCCEEDED(gpu->pVtbl->SubSystemVendorId(gpu, &s)))
        sv = hex_str(s);
      if (ADLX_SUCCEEDED(gpu->pVtbl->SubSystemId(gpu, &s)))
        sd = hex_str(s);
      a->subsys = ((sv & 0xFFFFu) << 16) | (sd & 0xFFFFu);
    }

    IADLXGPU2 *gpu2 = NULL;
    if (ADLX_SUCCEEDED(gpu->pVtbl->QueryInterface(gpu, IID_IADLXGPU2(), (void **)&gpu2)) && gpu2) {
      if (ADLX_SUCCEEDED(gpu2->pVtbl->LUID(gpu2, &a->luid)))
        a->has_luid = 1;
      gpu2->pVtbl->Release(gpu2);
    }
    g_ngpu++;
  }
  list->pVtbl->Release(list);

  if (g_ngpu == 0) {
    ADLXHelper_Terminate();
    return 0;
  }

  if (!ADLX_SUCCEEDED(sys->pVtbl->GetPerformanceMonitoringServices(sys, &g_perf)))
    g_perf = NULL;

  g_state = 1;
  return 1;
}

/* ── Public ──────────────────────────────────────────────────────────────── */

int gpu_amd_bind(GpuInfo *g) {
  if (!g || g->ven != 0x1002 || !adlx_open())
    return 0;

  /* LUID first (exact), then PCI IDs (identical cards in enumeration order) */
  int idx = -1;
  for (int pass = 0; pass < 3 && idx < 0; pass++)
    for (int i = 0; i < g_ngpu; i++) {
      const AmdGpu *a = &g_gpus[i];
      if (a->used)
        continue;
      int hit = 0;
      if (pass == 0)
        hit = g->has_luid && a->has_luid && a->luid.lowPart == g->luid_low &&
              a->luid.highPart == g->luid_high;
      else if (pass == 1)
        hit = a->dev == (g->dev & 0xFFFF) && a->subsys == g->subsys &&
              a->rev == (g->rev & 0xFF);
      else
        hit = a->dev == (g->dev & 0xFFFF);
      if (hit) {
        idx = i;
        break;
      }
    }
  if (idx < 0)
    return 0;

  AmdGpu *a = &g_gpus[idx];
  IADLXGPU *gpu = a->gpu;
  a->used = 1;
  g->source       = GPU_SRC_ADLX;
  g->vendor_index = idx;

  ADLX_GPU_TYPE type = GPUTYPE_UNDEFINED;
  if (ADLX_SUCCEEDED(gpu->pVtbl->Type(gpu, &type)))
    g->is_integrated = (type == GPUTYPE_INTEGRATED);

  adlx_uint vram = 0;
  if (ADLX_SUCCEEDED(gpu->pVtbl->TotalVRAM(gpu, &vram)) && vram)
    g->vram_total = vram;

  const char *s = NULL;
  if (ADLX_SUCCEEDED(gpu->pVtbl->VRAMType(gpu, &s)) && s && s[0])
    snprintf(g->vram_type, sizeof(g->vram_type), "%s", s);

  IADLXGPU1 *gpu1 = NULL;
  if (ADLX_SUCCEEDED(gpu->pVtbl->QueryInterface(gpu, IID_IADLXGPU1(), (void **)&gpu1)) && gpu1) {
    adlx_uint lanes = 0;
    if (ADLX_SUCCEEDED(gpu1->pVtbl->PCIBusLaneWidth(gpu1, &lanes)) && lanes)
      g->pci_lanes = lanes;
    gpu1->pVtbl->Release(gpu1);
  }
  return 1;
}

void gpu_amd_poll(const GpuInfo *g, GpuRuntime *rt) {
  if (!g || !rt || g->source != GPU_SRC_ADLX || g_state <= 0 || !g_perf ||
      g->vendor_index < 0 || g->vendor_index >= g_ngpu)
    return;

  IADLXGPUMetrics *m = NULL;
  if (!ADLX_SUCCEEDED(g_perf->pVtbl->GetCurrentGPUMetrics(
          g_perf, g_gpus[g->vendor_index].gpu, &m)) || !m)
    return;

  adlx_double d = 0.0;
  adlx_int    i = 0;

  if (ADLX_SUCCEEDED(m->pVtbl->GPUUsage(m, &d))) {
    rt->core_load = d < 0.0 ? 0.0 : (d > 100.0 ? 100.0 : d);
    rt->avail |= GPU_RT_LOAD;
  }
  if (ADLX_SUCCEEDED(m->pVtbl->GPUTemperature(m, &d)) && d > 0.0) {
    rt->clock_temp = (int)(d + 0.5);
    rt->avail |= GPU_RT_TEMP;
  }
  if (ADLX_SUCCEEDED(m->pVtbl->GPUClockSpeed(m, &i)) && i > 0) {
    rt->curr_core_freq = i;
    rt->avail |= GPU_RT_CORE_FREQ;
  }
  if (ADLX_SUCCEEDED(m->pVtbl->GPUVRAMClockSpeed(m, &i)) && i > 0) {
    rt->curr_mem_freq = i;
    rt->avail |= GPU_RT_MEM_FREQ;
  }
  /* board power where reported (discrete), else chip power */
  if ((ADLX_SUCCEEDED(m->pVtbl->GPUTotalBoardPower(m, &d)) && d > 0.0) ||
      (ADLX_SUCCEEDED(m->pVtbl->GPUPower(m, &d)) && d > 0.0)) {
    rt->power_w = d;
    rt->avail |= GPU_RT_POWER;
  }
  if (ADLX_SUCCEEDED(m->pVtbl->GPUFanSpeed(m, &i)) && i > 0) {
    rt->fan_rpm = i;
    rt->avail |= GPU_RT_FAN;
  }
  if (ADLX_SUCCEEDED(m->pVtbl->GPUVRAM(m, &i)) && i >= 0) {
    rt->vram_used = (unsigned)i;
    rt->vram_load = g->vram_total ? 100.0 * (double)i / (double)g->vram_total : 0.0;
    if (rt->vram_load > 100.0)
      rt->vram_load = 100.0;
    rt->avail |= GPU_RT_VRAM;
  }

  m->pVtbl->Release(m);
}

void gpu_amd_shutdown(void) {
  if (g_state > 0) {
    if (g_perf)
      g_perf->pVtbl->Release(g_perf);
    for (int k = 0; k < g_ngpu; k++)
      if (g_gpus[k].gpu)
        g_gpus[k].gpu->pVtbl->Release(g_gpus[k].gpu);
    ADLXHelper_Terminate();
  }
  g_perf = NULL;
  g_ngpu = 0;
  g_state = 0;
}
