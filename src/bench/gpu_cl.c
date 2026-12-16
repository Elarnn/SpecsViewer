/* OpenCL loader and GPU list, see gpu_cl.h. */
#include "gpu_cl.h"
#include "core/backend.h"

#include <stdio.h>
#include <string.h>

#define MAX_PLATFORMS 8
#define MAX_DEVICES   16

static ClApi       g_api;
static int         g_api_ok;
static GpuClDevice g_dev[MAX_DEVICES];
static int         g_dev_n;
static char        g_error[96];
static volatile LONG g_state = GPUCL_NOT_STARTED;

/* ---------- loading ------------------------------------------------------- */

static int load_api(void) {
  /* the system copy only: a stray OpenCL.dll next to the program is not used */
  HMODULE m = LoadLibraryExA("OpenCL.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!m) {
    snprintf(g_error, sizeof(g_error), "OpenCL is not installed (no GPU driver with OpenCL)");
    return 0;
  }
  static const struct { const char *name; size_t off; } fns[] = {
#define F(n) { "cl" #n, offsetof(ClApi, n) }
    F(GetPlatformIDs), F(GetPlatformInfo), F(GetDeviceIDs), F(GetDeviceInfo),
    F(CreateContext), F(ReleaseContext), F(CreateCommandQueue), F(ReleaseCommandQueue),
    F(CreateBuffer), F(ReleaseMemObject), F(CreateProgramWithSource),
    F(CreateProgramWithBinary), F(BuildProgram), F(GetProgramBuildInfo), F(GetProgramInfo),
    F(ReleaseProgram), F(CreateKernel), F(ReleaseKernel), F(SetKernelArg), F(GetKernelWorkGroupInfo),
    F(EnqueueNDRangeKernel), F(EnqueueReadBuffer), F(EnqueueWriteBuffer),
    F(EnqueueMarkerWithWaitList), F(Flush), F(Finish), F(GetEventInfo), F(ReleaseEvent),
#undef F
  };
  for (size_t i = 0; i < sizeof(fns) / sizeof(fns[0]); i++) {
    FARPROC p = GetProcAddress(m, fns[i].name);
    if (!p) {
      snprintf(g_error, sizeof(g_error), "OpenCL.dll is too old (no %s)", fns[i].name);
      return 0;
    }
    memcpy((char *)&g_api + fns[i].off, &p, sizeof(p));
  }
  return 1;
}

/* ---------- device list ----------------------------------------------------- */

static void dev_str(cl_device_id d, cl_device_info what, char *out, size_t sz) {
  out[0] = '\0';
  if (g_api.GetDeviceInfo(d, what, sz, out, NULL) != CL_SUCCESS) out[0] = '\0';
  out[sz - 1] = '\0';
}

static int has_ext(const char *exts, const char *name) {
  const size_t n = strlen(name);
  for (const char *p = exts; (p = strstr(p, name)) != NULL; p += n)
    if ((p == exts || p[-1] == ' ') && (p[n] == ' ' || p[n] == '\0')) return 1;
  return 0;
}

static void trim(char *s) {
  size_t n = strlen(s);
  while (n && (s[n - 1] == ' ' || s[n - 1] == '\n')) s[--n] = '\0';
  size_t k = 0;
  while (s[k] == ' ') k++;
  if (k) memmove(s, s + k, n - k + 1);
}

static void add_device(cl_platform_id p, cl_device_id d, const char *platform_name) {
  if (g_dev_n >= MAX_DEVICES) return;
  GpuClDevice *o = &g_dev[g_dev_n];
  memset(o, 0, sizeof(*o));
  o->platform = p;
  o->device = d;
  o->pci_bus = o->pci_dev = o->pci_fn = -1;
  snprintf(o->platform_name, sizeof(o->platform_name), "%s", platform_name);

  cl_bool avail = CL_TRUE;
  g_api.GetDeviceInfo(d, CL_DEVICE_AVAILABLE, sizeof(avail), &avail, NULL);
  if (!avail) return;

  static char exts[8192];
  dev_str(d, CL_DEVICE_EXTENSIONS, exts, sizeof(exts));
  dev_str(d, CL_DEVICE_NAME, o->name, sizeof(o->name));
  if (has_ext(exts, "cl_amd_device_attribute_query")) {
    char board[128];
    dev_str(d, CL_DEVICE_BOARD_NAME_AMD, board, sizeof(board)); /* "gfx1030" -> the card */
    if (board[0]) snprintf(o->name, sizeof(o->name), "%s", board);
  }
  trim(o->name);
  dev_str(d, CL_DRIVER_VERSION, o->driver, sizeof(o->driver));
  g_api.GetDeviceInfo(d, CL_DEVICE_VENDOR_ID, sizeof(o->vendor_id), &o->vendor_id, NULL);
  g_api.GetDeviceInfo(d, CL_DEVICE_MAX_COMPUTE_UNITS, sizeof(o->compute_units), &o->compute_units, NULL);
  g_api.GetDeviceInfo(d, CL_DEVICE_MAX_CLOCK_FREQUENCY, sizeof(o->clock_mhz), &o->clock_mhz, NULL);
  g_api.GetDeviceInfo(d, CL_DEVICE_GLOBAL_MEM_SIZE, sizeof(o->global_mem), &o->global_mem, NULL);
  g_api.GetDeviceInfo(d, CL_DEVICE_MAX_MEM_ALLOC_SIZE, sizeof(o->max_alloc), &o->max_alloc, NULL);
  cl_bool uni = CL_FALSE;
  g_api.GetDeviceInfo(d, CL_DEVICE_HOST_UNIFIED_MEMORY, sizeof(uni), &uni, NULL);
  o->unified = uni ? 1 : 0;

  /* PCI location: the Khronos extension, else the vendor ones */
  cl_device_pci_bus_info_khr pci;
  cl_device_topology_amd topo;
  cl_uint nv_bus = 0, nv_slot = 0;
  if (has_ext(exts, "cl_khr_pci_bus_info") &&
      g_api.GetDeviceInfo(d, CL_DEVICE_PCI_BUS_INFO_KHR, sizeof(pci), &pci, NULL) == CL_SUCCESS) {
    o->has_pci = 1;
    o->pci_bus = (int)pci.pci_bus;
    o->pci_dev = (int)pci.pci_device;
    o->pci_fn  = (int)pci.pci_function;
  } else if (has_ext(exts, "cl_nv_device_attribute_query") &&
             g_api.GetDeviceInfo(d, CL_DEVICE_PCI_BUS_ID_NV, sizeof(nv_bus), &nv_bus, NULL) == CL_SUCCESS) {
    o->has_pci = 1;
    o->pci_bus = (int)nv_bus;
    if (g_api.GetDeviceInfo(d, CL_DEVICE_PCI_SLOT_ID_NV, sizeof(nv_slot), &nv_slot, NULL) == CL_SUCCESS)
      o->pci_dev = (int)(nv_slot >> 3); /* slot id: device << 3 | function */
  } else if (has_ext(exts, "cl_amd_device_attribute_query") &&
             g_api.GetDeviceInfo(d, CL_DEVICE_TOPOLOGY_AMD, sizeof(topo), &topo, NULL) == CL_SUCCESS &&
             topo.raw.type == CL_DEVICE_TOPOLOGY_TYPE_PCIE_AMD) {
    o->has_pci = 1;
    o->pci_bus = (unsigned char)topo.pcie.bus;
    o->pci_dev = (unsigned char)topo.pcie.device;
    o->pci_fn  = (unsigned char)topo.pcie.function;
  }

  if (has_ext(exts, "cl_khr_device_uuid")) {
    cl_bool valid = CL_FALSE;
    unsigned char luid[8];
    if (g_api.GetDeviceInfo(d, CL_DEVICE_LUID_VALID_KHR, sizeof(valid), &valid, NULL) == CL_SUCCESS &&
        valid &&
        g_api.GetDeviceInfo(d, CL_DEVICE_LUID_KHR, sizeof(luid), luid, NULL) == CL_SUCCESS) {
      memcpy(&o->luid, luid, sizeof(o->luid));
      o->has_luid = 1;
    }
  }
  g_dev_n++;
}

static DWORD WINAPI probe_main(LPVOID unused) {
  (void)unused;
  if (load_api()) {
    g_api_ok = 1;
    cl_platform_id plats[MAX_PLATFORMS];
    cl_uint np = 0;
    cl_int err = g_api.GetPlatformIDs(MAX_PLATFORMS, plats, &np);
    if (err != CL_SUCCESS || np == 0) {
      snprintf(g_error, sizeof(g_error), "No OpenCL platform (driver without OpenCL support?)");
      np = 0;
    }
    if (np > MAX_PLATFORMS) np = MAX_PLATFORMS;
    for (cl_uint i = 0; i < np; i++) {
      char pname[64];
      if (g_api.GetPlatformInfo(plats[i], CL_PLATFORM_NAME, sizeof(pname), pname, NULL) != CL_SUCCESS)
        pname[0] = '\0';
      pname[sizeof(pname) - 1] = '\0';
      cl_device_id devs[MAX_DEVICES];
      cl_uint nd = 0;
      if (g_api.GetDeviceIDs(plats[i], CL_DEVICE_TYPE_GPU, MAX_DEVICES, devs, &nd) != CL_SUCCESS)
        continue;
      if (nd > MAX_DEVICES) nd = MAX_DEVICES;
      for (cl_uint k = 0; k < nd; k++) add_device(plats[i], devs[k], pname);
    }
    if (np && !g_dev_n)
      snprintf(g_error, sizeof(g_error), "OpenCL found no GPU");
  }
  InterlockedExchange(&g_state, GPUCL_READY);
  return 0;
}

void gpu_cl_probe_start(void) {
  if (InterlockedCompareExchange(&g_state, GPUCL_PROBING, GPUCL_NOT_STARTED) != GPUCL_NOT_STARTED)
    return;
  HANDLE t = CreateThread(NULL, 0, probe_main, NULL, 0, NULL);
  if (t) CloseHandle(t);
  else probe_main(NULL);
}

enum GpuClProbe gpu_cl_probe_state(void) {
  return (enum GpuClProbe)InterlockedCompareExchange(&g_state, 0, 0);
}

const char *gpu_cl_probe_error(void) {
  return gpu_cl_probe_state() == GPUCL_READY ? g_error : "";
}

int gpu_cl_device_count(void) {
  return gpu_cl_probe_state() == GPUCL_READY ? g_dev_n : 0;
}

const GpuClDevice *gpu_cl_device(int i) {
  return (i >= 0 && i < gpu_cl_device_count()) ? &g_dev[i] : NULL;
}

const ClApi *gpu_cl_api(void) {
  return (gpu_cl_probe_state() == GPUCL_READY && g_api_ok) ? &g_api : NULL;
}

/* ---------- matching -------------------------------------------------------- */

/* lower-case letters and digits, words separated by one space, without
   "(r)", "(tm)" */
static void name_key(const char *in, char *out, size_t sz) {
  size_t o = 0;
  int space = 0;
  for (const char *p = in; *p && o + 2 < sz; p++) {
    if (*p == '(') {
      if (!_strnicmp(p, "(r)", 3)) { p += 2; continue; }
      if (!_strnicmp(p, "(tm)", 4)) { p += 3; continue; }
    }
    char c = *p;
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
      if (space && o) out[o++] = ' ';
      space = 0;
      out[o++] = c;
    } else {
      space = 1;
    }
  }
  out[o] = '\0';
}

static int names_match(const char *a, const char *b) {
  char ka[160], kb[160];
  name_key(a, ka, sizeof(ka));
  name_key(b, kb, sizeof(kb));
  if (!ka[0] || !kb[0]) return 0;
  return strcmp(ka, kb) == 0 || strstr(ka, kb) != NULL || strstr(kb, ka) != NULL;
}

int gpu_cl_match(const GpuInfo *g) {
  const int n = gpu_cl_device_count();
  if (!g || n == 0) return -1;

  /* PCI location: unique per card */
  if (g->has_pci)
    for (int i = 0; i < n; i++) {
      const GpuClDevice *d = &g_dev[i];
      if (!d->has_pci || d->pci_bus != g->pci_bus) continue;
      if (d->pci_dev >= 0 && d->pci_dev != g->pci_dev) continue;
      if (d->pci_fn >= 0 && d->pci_fn != g->pci_fn) continue;
      return i;
    }
  /* adapter LUID (cards Windows has a WDDM graphics adapter for) */
  if (g->has_luid)
    for (int i = 0; i < n; i++) {
      const GpuClDevice *d = &g_dev[i];
      if (d->has_luid && d->luid.LowPart == g->luid_low && d->luid.HighPart == g->luid_high)
        return i;
    }
  /* vendor and name; a device with a known, different PCI location is
     another card */
  for (int i = 0; i < n; i++) {
    const GpuClDevice *d = &g_dev[i];
    if (d->vendor_id != g->ven) continue;
    if (g->has_pci && d->has_pci) continue;
    if (names_match(d->name, g->name)) return i;
  }
  return -1;
}
