// gpu_generic.c
// Vendor-agnostic GPU sensors, available for every WDDM adapter:
//   - DXGI:   binds each GpuInfo to its adapter LUID (+ dedicated / shared
//             memory sizes and an "integrated" guess when no vendor library
//             knows the adapter);
//   - D3DKMT: adapter / node perf data (WDDM 2.4+, the source Task Manager
//             uses for GPU temperature): temperature, fan, core and memory
//             clocks — only where the driver reports them;
//   - PDH:    "GPU Engine" utilisation (load = busiest engine, summed over
//             processes, like Task Manager) and "GPU Adapter Memory" usage.
// The poll only fills fields the vendor module left unset (rt->avail).

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <dxgi.h>
#include <pdh.h>
#include <pdhmsg.h> /* PDH_MORE_DATA */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../components.h"

/* ── D3DKMT (declared by hand: d3dkmthk.h is a WDK header, not in MinGW) ─ */

typedef UINT KMT_HANDLE;

typedef struct {
  LUID       AdapterLuid;
  KMT_HANDLE hAdapter;
} KMT_OPENADAPTERFROMLUID;

typedef struct {
  KMT_HANDLE hAdapter;
} KMT_CLOSEADAPTER;

typedef struct {
  KMT_HANDLE hAdapter;
  int        Type;              /* KMTQUERYADAPTERINFOTYPE */
  void      *pPrivateDriverData;
  UINT       PrivateDriverDataSize;
} KMT_QUERYADAPTERINFO;

#define KMTQAITYPE_NODEPERFDATA    61
#define KMTQAITYPE_ADAPTERPERFDATA 62

typedef struct {
  UINT32    PhysicalAdapterIndex;  /* in */
  ULONGLONG MemoryFrequency;       /* Hz */
  ULONGLONG MaxMemoryFrequency;
  ULONGLONG MaxMemoryFrequencyOC;
  ULONGLONG MemoryBandwidth;
  ULONGLONG PCIEBandwidth;
  ULONG     FanRPM;
  ULONG     Power;                 /* tenths of a percent of TDP */
  ULONG     Temperature;           /* deci-Celsius               */
  UCHAR     PowerStateOverride;
} KMT_ADAPTER_PERFDATA;

typedef struct {
  UINT32    NodeOrdinal;           /* in */
  UINT32    PhysicalAdapterIndex;  /* in */
  ULONGLONG Frequency;             /* Hz */
  ULONGLONG MaxFrequency;
  ULONGLONG MaxFrequencyOC;
  ULONG     Voltage;
  ULONG     VoltageMax;
  ULONG     VoltageMaxOC;
  ULONGLONG MaxTransitionLatency;
} KMT_NODE_PERFDATA;

typedef LONG(APIENTRY *PFN_KMT_OPEN)(KMT_OPENADAPTERFROMLUID *);
typedef LONG(APIENTRY *PFN_KMT_CLOSE)(KMT_CLOSEADAPTER *);
typedef LONG(APIENTRY *PFN_KMT_QAI)(KMT_QUERYADAPTERINFO *);

static PFN_KMT_OPEN  pKmtOpen  = NULL;
static PFN_KMT_CLOSE pKmtClose = NULL;
static PFN_KMT_QAI   pKmtQai   = NULL;
static int           g_kmt_state = 0; /* 0 = not loaded, 1 = ok, -1 = n/a */

/* open adapter handles, one per polled adapter (the overlay may poll
   several GPUs every tick) */
#define KMT_CACHE 4
static KMT_HANDLE g_kmt_adapter[KMT_CACHE];
static LUID       g_kmt_luid[KMT_CACHE];
static int        g_kmt_next = 0; /* slot reused when the cache is full */

static int kmt_load(void) {
  if (g_kmt_state)
    return g_kmt_state > 0;
  HMODULE h = GetModuleHandleA("gdi32.dll");
  if (!h)
    h = LoadLibraryA("gdi32.dll");
  if (h) {
    pKmtOpen  = (PFN_KMT_OPEN)(void *)GetProcAddress(h, "D3DKMTOpenAdapterFromLuid");
    pKmtClose = (PFN_KMT_CLOSE)(void *)GetProcAddress(h, "D3DKMTCloseAdapter");
    pKmtQai   = (PFN_KMT_QAI)(void *)GetProcAddress(h, "D3DKMTQueryAdapterInfo");
  }
  g_kmt_state = (pKmtOpen && pKmtClose && pKmtQai) ? 1 : -1;
  return g_kmt_state > 0;
}

static void kmt_close_slot(int i) {
  if (g_kmt_adapter[i] && pKmtClose) {
    KMT_CLOSEADAPTER c = {g_kmt_adapter[i]};
    pKmtClose(&c);
  }
  g_kmt_adapter[i] = 0;
}

static void kmt_close_adapter(void) {
  for (int i = 0; i < KMT_CACHE; i++)
    kmt_close_slot(i);
  g_kmt_next = 0;
}

static KMT_HANDLE kmt_adapter_for(const GpuInfo *g) {
  if (!kmt_load())
    return 0;
  for (int i = 0; i < KMT_CACHE; i++)
    if (g_kmt_adapter[i] && g_kmt_luid[i].LowPart == g->luid_low &&
        g_kmt_luid[i].HighPart == g->luid_high)
      return g_kmt_adapter[i];

  int slot = -1;
  for (int i = 0; i < KMT_CACHE && slot < 0; i++)
    if (!g_kmt_adapter[i]) slot = i;
  if (slot < 0) {
    slot = g_kmt_next;
    g_kmt_next = (g_kmt_next + 1) % KMT_CACHE;
    kmt_close_slot(slot);
  }

  KMT_OPENADAPTERFROMLUID o;
  memset(&o, 0, sizeof(o));
  o.AdapterLuid.LowPart  = g->luid_low;
  o.AdapterLuid.HighPart = g->luid_high;
  if (pKmtOpen(&o) != 0)
    return 0;
  g_kmt_adapter[slot] = o.hAdapter;
  g_kmt_luid[slot]    = o.AdapterLuid;
  return g_kmt_adapter[slot];
}

static void kmt_poll(const GpuInfo *g, GpuRuntime *rt) {
  KMT_HANDLE h = kmt_adapter_for(g);
  if (!h)
    return;

  KMT_ADAPTER_PERFDATA ap;
  memset(&ap, 0, sizeof(ap));
  KMT_QUERYADAPTERINFO q = {h, KMTQAITYPE_ADAPTERPERFDATA, &ap, sizeof(ap)};
  if (pKmtQai(&q) == 0) {
    /* drivers that do not implement a field leave it at 0 */
    if (!(rt->avail & GPU_RT_TEMP) && ap.Temperature > 0) {
      rt->clock_temp = (int)((ap.Temperature + 5) / 10);
      rt->avail |= GPU_RT_TEMP;
    }
    if (!(rt->avail & GPU_RT_FAN) && ap.FanRPM > 0) {
      rt->fan_rpm = (int)ap.FanRPM;
      rt->avail |= GPU_RT_FAN;
    }
    if (!(rt->avail & GPU_RT_MEM_FREQ) && ap.MemoryFrequency > 0) {
      rt->curr_mem_freq = (int)(ap.MemoryFrequency / 1000000ull);
      rt->avail |= GPU_RT_MEM_FREQ;
    }
  }

  if (!(rt->avail & GPU_RT_CORE_FREQ)) {
    /* node 0 is the 3D / graphics engine on every driver seen so far */
    KMT_NODE_PERFDATA np;
    memset(&np, 0, sizeof(np));
    np.NodeOrdinal = 0;
    KMT_QUERYADAPTERINFO qn = {h, KMTQAITYPE_NODEPERFDATA, &np, sizeof(np)};
    if (pKmtQai(&qn) == 0 && np.Frequency > 0) {
      rt->curr_core_freq = (int)(np.Frequency / 1000000ull);
      rt->avail |= GPU_RT_CORE_FREQ;
    }
  }
}

/* ── PDH: engine utilisation and adapter memory ─────────────────────────── */

#define PDH_REOPEN_MS 10000 /* re-expand the wildcards (new processes) */

static PDH_HQUERY   g_pdh_query = NULL;
static PDH_HCOUNTER g_pdh_engine = NULL;
static PDH_HCOUNTER g_pdh_dedicated = NULL;
static PDH_HCOUNTER g_pdh_shared = NULL;
static int          g_pdh_state = 0;   /* 0 = closed, 1 = primed, 2 = ready, -1 = n/a */
static ULONGLONG    g_pdh_opened_at = 0;
static ULONGLONG    g_pdh_collected_at = 0;
static int          g_pdh_priming = 0;  /* last collect gave no valid rates */

#define PDH_TICK_MS 100  /* the backend ticks every 250 ms */
#define HELD_MAX    4
static struct { LUID luid; double load; int used; } g_held[HELD_MAX];

static void pdh_close(void) {
  if (g_pdh_query)
    PdhCloseQuery(g_pdh_query);
  g_pdh_query = NULL;
  g_pdh_engine = g_pdh_dedicated = g_pdh_shared = NULL;
  g_pdh_collected_at = 0; /* the next tick collects on the new query */
  if (g_pdh_state > 0)
    g_pdh_state = 0;
}

static int pdh_open(void) {
  if (g_pdh_state < 0)
    return 0;
  if (PdhOpenQueryA(NULL, 0, &g_pdh_query) != ERROR_SUCCESS) {
    g_pdh_query = NULL;
    g_pdh_state = -1;
    return 0;
  }
  /* English names: the localised ones differ per Windows language */
  if (PdhAddEnglishCounterA(g_pdh_query, "\\GPU Engine(*)\\Utilization Percentage",
                            0, &g_pdh_engine) != ERROR_SUCCESS)
    g_pdh_engine = NULL;
  if (PdhAddEnglishCounterA(g_pdh_query, "\\GPU Adapter Memory(*)\\Dedicated Usage",
                            0, &g_pdh_dedicated) != ERROR_SUCCESS)
    g_pdh_dedicated = NULL;
  if (PdhAddEnglishCounterA(g_pdh_query, "\\GPU Adapter Memory(*)\\Shared Usage",
                            0, &g_pdh_shared) != ERROR_SUCCESS)
    g_pdh_shared = NULL;

  if (!g_pdh_engine && !g_pdh_dedicated && !g_pdh_shared) {
    /* counters missing (pre-1709 Windows or disabled perf counters) */
    PdhCloseQuery(g_pdh_query);
    g_pdh_query = NULL;
    g_pdh_state = -1;
    return 0;
  }
  PdhCollectQueryData(g_pdh_query); /* prime the rate counter */
  g_pdh_state = 1;
  g_pdh_opened_at = GetTickCount64();
  return 1;
}

/* Instance names look like
     "pid_1234_luid_0x00000000_0x00011EC9_phys_0_eng_3_engtype_Copy"  (engine)
     "luid_0x00000000_0x00011EC9_phys_0"                               (memory) */
static int parse_luid(const char *s, LUID *out, int *eng) {
  const char *p = strstr(s, "luid_0x");
  if (!p)
    return 0;
  unsigned long hi = 0, lo = 0;
  int phys = 0, e = -1;
  if (sscanf(p, "luid_0x%lx_0x%lx_phys_%d_eng_%d", &hi, &lo, &phys, &e) < 2)
    return 0;
  out->HighPart = (LONG)hi;
  out->LowPart  = (DWORD)lo;
  if (eng)
    *eng = (phys << 8) | (e & 0xFF);
  return 1;
}

static PDH_FMT_COUNTERVALUE_ITEM_A *pdh_array(PDH_HCOUNTER c, DWORD *count) {
  DWORD sz = 0;
  *count = 0;
  if (!c)
    return NULL;
  PDH_STATUS st = PdhGetFormattedCounterArrayA(c, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100,
                                               &sz, count, NULL);
  if (st != (PDH_STATUS)PDH_MORE_DATA || sz == 0)
    return NULL;
  PDH_FMT_COUNTERVALUE_ITEM_A *it = (PDH_FMT_COUNTERVALUE_ITEM_A *)malloc(sz);
  if (!it)
    return NULL;
  if (PdhGetFormattedCounterArrayA(c, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &sz,
                                   count, it) != ERROR_SUCCESS) {
    free(it);
    *count = 0;
    return NULL;
  }
  return it;
}

#define MAX_ENGINES 64

static double pdh_engine_load(LUID luid, int *ok) {
  DWORD n = 0;
  PDH_FMT_COUNTERVALUE_ITEM_A *it = pdh_array(g_pdh_engine, &n);
  *ok = 0;
  if (!it)
    return 0.0;

  int    keys[MAX_ENGINES];
  double sums[MAX_ENGINES];
  int    ne = 0;

  for (DWORD i = 0; i < n; i++) {
    if (it[i].FmtValue.CStatus != ERROR_SUCCESS)
      continue;
    LUID l;
    int eng = -1;
    if (!parse_luid(it[i].szName, &l, &eng) || l.LowPart != luid.LowPart ||
        l.HighPart != luid.HighPart)
      continue;
    *ok = 1;
    int k = 0;
    while (k < ne && keys[k] != eng)
      k++;
    if (k == ne) {
      if (ne == MAX_ENGINES)
        continue;
      keys[ne] = eng;
      sums[ne] = 0.0;
      ne++;
    }
    sums[k] += it[i].FmtValue.doubleValue;
  }
  free(it);

  double best = 0.0;
  for (int k = 0; k < ne; k++)
    if (sums[k] > best)
      best = sums[k];
  return best > 100.0 ? 100.0 : best;
}

static int pdh_adapter_mem(PDH_HCOUNTER c, LUID luid, double *bytes) {
  DWORD n = 0;
  PDH_FMT_COUNTERVALUE_ITEM_A *it = pdh_array(c, &n);
  if (!it)
    return 0;
  int found = 0;
  double sum = 0.0;
  for (DWORD i = 0; i < n; i++) {
    LUID l;
    if (it[i].FmtValue.CStatus == ERROR_SUCCESS &&
        parse_luid(it[i].szName, &l, NULL) && l.LowPart == luid.LowPart &&
        l.HighPart == luid.HighPart) {
      sum += it[i].FmtValue.doubleValue; /* one entry per physical adapter */
      found = 1;
    }
  }
  free(it);
  *bytes = sum;
  return found;
}

/* last load per adapter, shown while the counters re-prime after a re-open */
static double *held_load(LUID luid, int create) {
  for (int i = 0; i < HELD_MAX; i++)
    if (g_held[i].used && g_held[i].luid.LowPart == luid.LowPart &&
        g_held[i].luid.HighPart == luid.HighPart)
      return &g_held[i].load;
  if (!create)
    return NULL;
  for (int i = 0; i < HELD_MAX; i++)
    if (!g_held[i].used) {
      g_held[i].used = 1;
      g_held[i].luid = luid;
      g_held[i].load = 0.0;
      return &g_held[i].load;
    }
  return &g_held[0].load;
}

/* One PDH collect per backend tick, shared by every adapter polled in it:
   a second collect right after the first would give rates over a few
   microseconds. Returns 0 when the counters cannot be read. */
static int pdh_collect_tick(void) {
  if (g_pdh_state < 0)
    return 0;
  const ULONGLONG now = GetTickCount64();
  if (g_pdh_state > 0 && now - g_pdh_opened_at >= PDH_REOPEN_MS)
    pdh_close();
  if (g_pdh_state == 0 && !pdh_open())
    return 0;

  if (g_pdh_collected_at && now - g_pdh_collected_at < PDH_TICK_MS)
    return 1; /* already collected in this tick */

  if (PdhCollectQueryData(g_pdh_query) != ERROR_SUCCESS)
    return 0;
  g_pdh_collected_at = now;
  /* first collect after (re)opening: rate counters need two collects */
  g_pdh_priming = (g_pdh_state == 1);
  g_pdh_state = 2;
  return 1;
}

static void pdh_poll(const GpuInfo *g, GpuRuntime *rt) {
  if (!pdh_collect_tick())
    return;

  LUID luid;
  luid.LowPart  = g->luid_low;
  luid.HighPart = g->luid_high;

  if (!(rt->avail & GPU_RT_LOAD)) {
    if (g_pdh_priming) {
      const double *h = held_load(luid, 0);
      if (h) {
        rt->core_load = *h;
        rt->avail |= GPU_RT_LOAD;
      }
    } else {
      int ok = 0;
      double load = pdh_engine_load(luid, &ok);
      /* no instance for this adapter = nothing runs on it right now */
      rt->core_load = ok ? load : 0.0;
      rt->avail |= GPU_RT_LOAD;
      *held_load(luid, 1) = rt->core_load;
    }
  }

  if (!(rt->avail & GPU_RT_VRAM)) {
    double bytes = 0.0;
    /* integrated GPUs allocate from shared system memory */
    PDH_HCOUNTER c = g->is_integrated ? g_pdh_shared : g_pdh_dedicated;
    if (pdh_adapter_mem(c, luid, &bytes)) {
      rt->vram_used = (unsigned)(bytes / (1024.0 * 1024.0));
      const unsigned total = g->is_integrated && g->shared_mem_mb
                                 ? g->shared_mem_mb
                                 : g->vram_total;
      rt->vram_load = total ? 100.0 * (double)rt->vram_used / (double)total : 0.0;
      if (rt->vram_load > 100.0)
        rt->vram_load = 100.0;
      rt->avail |= GPU_RT_VRAM;
    }
  }
}

/* ── Public ──────────────────────────────────────────────────────────────── */

void gpu_generic_bind(GpuInfo *gpus, int n) {
  if (!gpus || n <= 0)
    return;

  IDXGIFactory1 *f = NULL;
  if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&f)) || !f)
    return;

  IDXGIAdapter1 *a = NULL;
  for (UINT i = 0; IDXGIFactory1_EnumAdapters1(f, i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
    DXGI_ADAPTER_DESC1 d;
    if (FAILED(IDXGIAdapter1_GetDesc1(a, &d)) || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
      IDXGIAdapter1_Release(a);
      continue;
    }
    /* DXGI SubSysId is the raw PCI value (subdevice << 16 | subvendor);
       GpuInfo.subsys is stored as (subvendor << 16 | subdevice). */
    const unsigned subsys = ((d.SubSysId & 0xFFFFu) << 16) | ((d.SubSysId >> 16) & 0xFFFFu);

    /* exact match first (two identical cards are bound in enumeration order),
       then vendor + device only */
    GpuInfo *hit = NULL;
    for (int pass = 0; pass < 2 && !hit; pass++) {
      for (int k = 0; k < n; k++) {
        GpuInfo *g = &gpus[k];
        if (g->has_luid || g->ven != d.VendorId || (g->dev & 0xFFFF) != d.DeviceId)
          continue;
        if (pass == 0 && (g->subsys != subsys || (g->rev & 0xFF) != d.Revision))
          continue;
        hit = g;
        break;
      }
    }

    if (hit) {
      hit->has_luid  = 1;
      hit->luid_low  = d.AdapterLuid.LowPart;
      hit->luid_high = d.AdapterLuid.HighPart;
      hit->shared_mem_mb = (unsigned)(d.SharedSystemMemory >> 20);
      if (!hit->vram_total)
        hit->vram_total = (unsigned)(d.DedicatedVideoMemory >> 20);
      /* no vendor library yet: an adapter with a small dedicated carve-out
         is an integrated GPU (vendor modules overwrite this when bound) */
      if (hit->source == GPU_SRC_BASIC)
        hit->is_integrated = d.DedicatedVideoMemory < (512ull << 20);
    }
    IDXGIAdapter1_Release(a);
  }
  IDXGIFactory1_Release(f);
}

void gpu_generic_poll(const GpuInfo *g, GpuRuntime *rt) {
  if (!g || !rt || !g->has_luid)
    return;
  kmt_poll(g, rt);
  pdh_poll(g, rt);
}

void gpu_generic_shutdown(void) {
  kmt_close_adapter();
  pdh_close();
  memset(g_held, 0, sizeof(g_held));
}
