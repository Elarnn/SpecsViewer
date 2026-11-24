// gpu_intel.c
// Intel GPUs (Arc and integrated Xe) via the Intel Graphics Control Library.
// ControlLib.dll ships with the Intel graphics driver (System32); it is loaded
// at runtime, so the program works without it. IGCL's own C++ wrapper
// (cApiWrapper.cpp) is not used: the functions are resolved by name.
//
// Support depends on the driver: older drivers / older iGPUs (UHD 6xx-7xx,
// some Xe-LP with 2022 drivers) answer CTL_RESULT_ERROR_PLATFORM_NOT_SUPPORTED
// and the adapter then falls back to the generic D3DKMT / PDH sensors.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdbool.h> /* igcl_api.h uses bool without including it */
#include <stdio.h>
#include <string.h>
#include "IGCL/igcl_api.h"
#include "../../components.h"

#define INTEL_MAX_DEVICES 8

typedef struct IntelDev {
  ctl_device_adapter_handle_t h;
  LUID     luid;
  unsigned ven, dev, rev;
  int      integrated;
  int      used;               /* already bound to a GpuInfo              */
  ctl_freq_handle_t freq_gpu;  /* GPU core frequency domain, NULL = n/a    */
  ctl_mem_handle_t  mem;       /* device-local memory module, NULL = n/a  */
  int      tel_version;        /* ctl_power_telemetry_t.Version, -1 = n/a */
  /* previous telemetry sample (counters are cumulative) */
  double   prev_ts, prev_energy, prev_activity;
  int      have_prev;
} IntelDev;

static HMODULE g_lib = NULL;
static int     g_state = 0; /* 0 = not tried, 1 = ok, -1 = n/a */
static ctl_api_handle_t g_api = NULL;
static IntelDev g_devs[INTEL_MAX_DEVICES];
static int      g_ndev = 0;

static ctl_pfnInit_t                   pInit;
static ctl_pfnClose_t                  pClose;
static ctl_pfnEnumerateDevices_t       pEnumDevices;
static ctl_pfnGetDeviceProperties_t    pGetProps;
static ctl_pfnPowerTelemetryGet_t      pTelemetry;
static ctl_pfnEnumFrequencyDomains_t   pEnumFreq;
static ctl_pfnFrequencyGetProperties_t pFreqProps;
static ctl_pfnFrequencyGetState_t      pFreqState;
static ctl_pfnEnumMemoryModules_t      pEnumMem;
static ctl_pfnMemoryGetProperties_t    pMemProps;
static ctl_pfnMemoryGetState_t         pMemState;
static ctl_pfnPciGetState_t            pPciState;

#define RESOLVE(var, type, name) var = (type)(void *)GetProcAddress(g_lib, name)

static int lib_load(void) {
  g_lib = LoadLibraryExA("ControlLib.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!g_lib)
    return 0;
  RESOLVE(pInit,        ctl_pfnInit_t,                   "ctlInit");
  RESOLVE(pClose,       ctl_pfnClose_t,                  "ctlClose");
  RESOLVE(pEnumDevices, ctl_pfnEnumerateDevices_t,       "ctlEnumerateDevices");
  RESOLVE(pGetProps,    ctl_pfnGetDeviceProperties_t,    "ctlGetDeviceProperties");
  RESOLVE(pTelemetry,   ctl_pfnPowerTelemetryGet_t,      "ctlPowerTelemetryGet");
  RESOLVE(pEnumFreq,    ctl_pfnEnumFrequencyDomains_t,   "ctlEnumFrequencyDomains");
  RESOLVE(pFreqProps,   ctl_pfnFrequencyGetProperties_t, "ctlFrequencyGetProperties");
  RESOLVE(pFreqState,   ctl_pfnFrequencyGetState_t,      "ctlFrequencyGetState");
  RESOLVE(pEnumMem,     ctl_pfnEnumMemoryModules_t,      "ctlEnumMemoryModules");
  RESOLVE(pMemProps,    ctl_pfnMemoryGetProperties_t,    "ctlMemoryGetProperties");
  RESOLVE(pMemState,    ctl_pfnMemoryGetState_t,         "ctlMemoryGetState");
  RESOLVE(pPciState,    ctl_pfnPciGetState_t,            "ctlPciGetState");
  if (!pInit || !pClose || !pEnumDevices || !pGetProps) {
    FreeLibrary(g_lib);
    g_lib = NULL;
    return 0;
  }
  return 1;
}

static void lib_unload(void) {
  if (g_lib)
    FreeLibrary(g_lib);
  g_lib = NULL;
}

static ctl_result_t try_init(uint32_t app_version, ctl_init_flags_t flags,
                             uint32_t *supported) {
  ctl_init_args_t a;
  memset(&a, 0, sizeof(a));
  a.Size       = sizeof(a);
  a.Version    = 0;
  a.AppVersion = app_version;
  a.flags      = flags;
  g_api = NULL;
  ctl_result_t r = pInit(&a, &g_api);
  if (supported)
    *supported = a.SupportedVersion;
  return r;
}

/* ctlInit keeps state after a failed call in some runtime versions, so every
   retry starts from a freshly loaded library. */
static int igcl_init(void) {
  uint32_t supported = 0;
  if (!lib_load())
    return 0;

  /* Level Zero is required for telemetry / frequency / memory */
  ctl_result_t r = try_init(CTL_IMPL_VERSION, CTL_INIT_FLAG_USE_LEVEL_ZERO, &supported);
  if (r == CTL_RESULT_SUCCESS)
    return 1;

  if (r == CTL_RESULT_ERROR_UNSUPPORTED_VERSION && supported &&
      CTL_MAJOR_VERSION(supported) == CTL_IMPL_MAJOR_VERSION) {
    /* older runtime (same major, lower minor) */
    lib_unload();
    if (!lib_load())
      return 0;
    r = try_init(supported, CTL_INIT_FLAG_USE_LEVEL_ZERO, NULL);
    if (r == CTL_RESULT_SUCCESS)
      return 1;
  }

  lib_unload();
  return 0;
}

static void probe_device(IntelDev *d) {
  d->freq_gpu = NULL;
  d->mem = NULL;
  d->tel_version = -1;

  if (pEnumFreq && pFreqProps) {
    uint32_t n = 0;
    ctl_freq_handle_t fh[8];
    if (pEnumFreq(d->h, &n, NULL) == CTL_RESULT_SUCCESS && n) {
      if (n > 8)
        n = 8;
      if (pEnumFreq(d->h, &n, fh) == CTL_RESULT_SUCCESS)
        for (uint32_t i = 0; i < n && !d->freq_gpu; i++) {
          ctl_freq_properties_t fp;
          memset(&fp, 0, sizeof(fp));
          fp.Size = sizeof(fp);
          if (pFreqProps(fh[i], &fp) == CTL_RESULT_SUCCESS &&
              fp.type == CTL_FREQ_DOMAIN_GPU)
            d->freq_gpu = fh[i];
        }
    }
  }

  if (pEnumMem && pMemProps) {
    uint32_t n = 0;
    ctl_mem_handle_t mh[8];
    if (pEnumMem(d->h, &n, NULL) == CTL_RESULT_SUCCESS && n) {
      if (n > 8)
        n = 8;
      if (pEnumMem(d->h, &n, mh) == CTL_RESULT_SUCCESS)
        for (uint32_t i = 0; i < n && !d->mem; i++) {
          ctl_mem_properties_t mp;
          memset(&mp, 0, sizeof(mp));
          mp.Size = sizeof(mp);
          if (pMemProps(mh[i], &mp) == CTL_RESULT_SUCCESS &&
              mp.location == CTL_MEM_LOC_DEVICE)
            d->mem = mh[i];
        }
    }
  }

  /* telemetry struct version: newest first */
  if (pTelemetry) {
    for (int v = 1; v >= 0 && d->tel_version < 0; v--) {
      ctl_power_telemetry_t t;
      memset(&t, 0, sizeof(t));
      t.Size = sizeof(t);
      t.Version = (uint8_t)v;
      if (pTelemetry(d->h, &t) == CTL_RESULT_SUCCESS)
        d->tel_version = v;
    }
  }
}

static int igcl_open(void) {
  if (g_state)
    return g_state > 0;
  g_state = -1;

  if (!igcl_init())
    return 0;

  uint32_t n = 0;
  ctl_device_adapter_handle_t hs[INTEL_MAX_DEVICES];
  if (pEnumDevices(g_api, &n, NULL) != CTL_RESULT_SUCCESS || n == 0) {
    pClose(g_api);
    lib_unload();
    return 0;
  }
  if (n > INTEL_MAX_DEVICES)
    n = INTEL_MAX_DEVICES;
  if (pEnumDevices(g_api, &n, hs) != CTL_RESULT_SUCCESS) {
    pClose(g_api);
    lib_unload();
    return 0;
  }

  g_ndev = 0;
  for (uint32_t i = 0; i < n; i++) {
    IntelDev *d = &g_devs[g_ndev];
    memset(d, 0, sizeof(*d));
    d->h = hs[i];

    ctl_device_adapter_properties_t p;
    memset(&p, 0, sizeof(p));
    p.Size           = sizeof(p);
    p.Version        = 2;
    p.pDeviceID      = &d->luid;
    p.device_id_size = sizeof(d->luid);
    if (pGetProps(d->h, &p) != CTL_RESULT_SUCCESS ||
        p.device_type != CTL_DEVICE_TYPE_GRAPHICS)
      continue;

    d->ven = p.pci_vendor_id;
    d->dev = p.pci_device_id;
    d->rev = p.rev_id;
    d->integrated = (p.graphics_adapter_properties & CTL_ADAPTER_PROPERTIES_FLAG_INTEGRATED) != 0;
    probe_device(d);
    g_ndev++;
  }

  if (g_ndev == 0) {
    pClose(g_api);
    lib_unload();
    return 0;
  }
  g_state = 1;
  return 1;
}

static double tel_value(const ctl_oc_telemetry_item_t *t, int *ok) {
  *ok = t->bSupported ? 1 : 0;
  if (!*ok)
    return 0.0;
  switch (t->type) {
  case CTL_DATA_TYPE_INT8:   return t->value.data8;
  case CTL_DATA_TYPE_UINT8:  return t->value.datau8;
  case CTL_DATA_TYPE_INT16:  return t->value.data16;
  case CTL_DATA_TYPE_UINT16: return t->value.datau16;
  case CTL_DATA_TYPE_INT32:  return t->value.data32;
  case CTL_DATA_TYPE_UINT32: return t->value.datau32;
  case CTL_DATA_TYPE_INT64:  return (double)t->value.data64;
  case CTL_DATA_TYPE_UINT64: return (double)t->value.datau64;
  case CTL_DATA_TYPE_FLOAT:  return t->value.datafloat;
  case CTL_DATA_TYPE_DOUBLE: return t->value.datadouble;
  default:
    *ok = 0;
    return 0.0;
  }
}

static const char *mem_type_name(ctl_mem_type_t t) {
  switch (t) {
  case CTL_MEM_TYPE_HBM:    return "HBM";
  case CTL_MEM_TYPE_DDR:    return "DDR";
  case CTL_MEM_TYPE_DDR3:   return "DDR3";
  case CTL_MEM_TYPE_DDR4:   return "DDR4";
  case CTL_MEM_TYPE_DDR5:   return "DDR5";
  case CTL_MEM_TYPE_LPDDR:  return "LPDDR";
  case CTL_MEM_TYPE_LPDDR3: return "LPDDR3";
  case CTL_MEM_TYPE_LPDDR4: return "LPDDR4";
  case CTL_MEM_TYPE_LPDDR5: return "LPDDR5";
  case CTL_MEM_TYPE_GDDR4:  return "GDDR4";
  case CTL_MEM_TYPE_GDDR5:  return "GDDR5";
  case CTL_MEM_TYPE_GDDR5X: return "GDDR5X";
  case CTL_MEM_TYPE_GDDR6:  return "GDDR6";
  case CTL_MEM_TYPE_GDDR6X: return "GDDR6X";
  case CTL_MEM_TYPE_GDDR7:  return "GDDR7";
  default:                  return NULL;
  }
}

/* ── Public ──────────────────────────────────────────────────────────────── */

int gpu_intel_bind(GpuInfo *g) {
  if (!g || g->ven != 0x8086 || !igcl_open())
    return 0;

  int idx = -1;
  for (int pass = 0; pass < 2 && idx < 0; pass++)
    for (int i = 0; i < g_ndev; i++) {
      const IntelDev *d = &g_devs[i];
      if (d->used)
        continue;
      if (pass == 0) {
        if (g->has_luid && d->luid.LowPart == g->luid_low &&
            d->luid.HighPart == g->luid_high) {
          idx = i;
          break;
        }
      } else if (d->dev == (g->dev & 0xFFFF)) {
        idx = i;
        break;
      }
    }
  if (idx < 0)
    return 0;

  IntelDev *d = &g_devs[idx];
  d->used = 1;
  g->source        = GPU_SRC_IGCL;
  g->vendor_index  = idx;
  g->is_integrated = d->integrated;

  if (d->freq_gpu && pFreqProps) {
    ctl_freq_properties_t fp;
    memset(&fp, 0, sizeof(fp));
    fp.Size = sizeof(fp);
    if (pFreqProps(d->freq_gpu, &fp) == CTL_RESULT_SUCCESS && fp.max > 0)
      g->clock_boost_mhz = (unsigned)(fp.max + 0.5);
  }

  if (d->mem && pMemProps) {
    ctl_mem_properties_t mp;
    memset(&mp, 0, sizeof(mp));
    mp.Size = sizeof(mp);
    if (pMemProps(d->mem, &mp) == CTL_RESULT_SUCCESS) {
      const char *tn = mem_type_name(mp.type);
      if (tn)
        snprintf(g->vram_type, sizeof(g->vram_type), "%s", tn);
      if (mp.busWidth > 0)
        g->vram_bus_bits = (unsigned)mp.busWidth;
      if (mp.physicalSize)
        g->vram_total = (unsigned)(mp.physicalSize >> 20);
    }
  }

  if (pPciState && !d->integrated) {
    ctl_pci_state_t ps;
    memset(&ps, 0, sizeof(ps));
    ps.Size = sizeof(ps);
    if (pPciState(d->h, &ps) == CTL_RESULT_SUCCESS && ps.speed.width > 0)
      g->pci_lanes = (unsigned)ps.speed.width;
  }
  return 1;
}

void gpu_intel_poll(const GpuInfo *g, GpuRuntime *rt) {
  if (!g || !rt || g->source != GPU_SRC_IGCL || g_state <= 0 ||
      g->vendor_index < 0 || g->vendor_index >= g_ndev)
    return;
  IntelDev *d = &g_devs[g->vendor_index];

  if (d->tel_version >= 0) {
    ctl_power_telemetry_t t;
    memset(&t, 0, sizeof(t));
    t.Size    = sizeof(t);
    t.Version = (uint8_t)d->tel_version;
    if (pTelemetry(d->h, &t) == CTL_RESULT_SUCCESS) {
      int ok;
      double v;

      v = tel_value(&t.gpuCurrentTemperature, &ok);
      if (ok && v > 0) {
        rt->clock_temp = (int)(v + 0.5);
        rt->avail |= GPU_RT_TEMP;
      }
      v = tel_value(&t.vramCurrentTemperature, &ok);
      if (ok && v > 0) {
        rt->mem_temp = (int)(v + 0.5);
        rt->avail |= GPU_RT_MEM_TEMP;
      }
      v = tel_value(&t.gpuCurrentClockFrequency, &ok);
      if (ok && v > 0) {
        rt->curr_core_freq = (int)(v + 0.5);
        rt->avail |= GPU_RT_CORE_FREQ;
      }
      v = tel_value(&t.vramCurrentClockFrequency, &ok);
      if (ok && v > 0) {
        rt->curr_mem_freq = (int)(v + 0.5);
        rt->avail |= GPU_RT_MEM_FREQ;
      }
      v = tel_value(&t.fanSpeed[0], &ok);
      if (ok && v > 0) {
        rt->fan_rpm = (int)(v + 0.5);
        rt->avail |= GPU_RT_FAN;
      }

      /* power and load come from cumulative counters: delta / delta time */
      int ok_ts, ok_e, ok_a;
      const double ts  = tel_value(&t.timeStamp, &ok_ts);
      const double en  = tel_value(&t.gpuEnergyCounter, &ok_e);
      const double act = tel_value(&t.globalActivityCounter, &ok_a);
      if (ok_ts && d->have_prev) {
        const double dt = ts - d->prev_ts;
        if (dt > 0.01) {
          if (ok_e && en >= d->prev_energy) {
            rt->power_w = (en - d->prev_energy) / dt;
            rt->avail |= GPU_RT_POWER;
          }
          if (ok_a && act >= d->prev_activity) {
            double load = 100.0 * (act - d->prev_activity) / dt;
            rt->core_load = load > 100.0 ? 100.0 : load;
            rt->avail |= GPU_RT_LOAD;
          }
        }
      }
      if (ok_ts) {
        d->prev_ts       = ts;
        d->prev_energy   = ok_e ? en : 0.0;
        d->prev_activity = ok_a ? act : 0.0;
        d->have_prev     = 1;
      }
    }
  }

  if (!(rt->avail & GPU_RT_CORE_FREQ) && d->freq_gpu && pFreqState) {
    ctl_freq_state_t fs;
    memset(&fs, 0, sizeof(fs));
    fs.Size = sizeof(fs);
    if (pFreqState(d->freq_gpu, &fs) == CTL_RESULT_SUCCESS && fs.actual > 0) {
      rt->curr_core_freq = (int)(fs.actual + 0.5);
      rt->avail |= GPU_RT_CORE_FREQ;
    }
  }

  if (d->mem && pMemState) {
    ctl_mem_state_t ms;
    memset(&ms, 0, sizeof(ms));
    ms.Size = sizeof(ms);
    if (pMemState(d->mem, &ms) == CTL_RESULT_SUCCESS && ms.size >= ms.free && ms.size) {
      rt->vram_used = (unsigned)((ms.size - ms.free) >> 20);
      rt->vram_load = 100.0 * (double)(ms.size - ms.free) / (double)ms.size;
      rt->avail |= GPU_RT_VRAM;
    }
  }
}

void gpu_intel_shutdown(void) {
  if (g_state > 0 && g_api && pClose)
    pClose(g_api);
  g_api = NULL;
  g_ndev = 0;
  lib_unload();
  g_state = 0;
}
