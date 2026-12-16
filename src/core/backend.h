// backend.h
#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Maximum number of physical CPUs (sockets) / display adapters tracked. */
#define MAX_CPU_DEVICES 4
#define MAX_GPU_DEVICES 4

typedef struct CpuInfo {
  char model[96];
  int cores, threads;
  int base_mhz;
  int family, model_id, stepping;
  char instructions[128];

  int cache_l1d_kb, cache_l1i_kb;
  int cache_l1d_x, cache_l1i_x;
  int cache_l1d_way, cache_l1i_way;
  int cache_l2_kb, cache_l2_x, cache_l2_way;
  int cache_l3_kb, cache_l3_x, cache_l3_way;

  int package_index; /* physical package (socket) this entry describes */
} CpuInfo;

typedef struct CpuRuntime {
  double load;
  int cpu_temp;   /* CPU package temperature °C, -1 if unavailable        */
  double voltage; /* core voltage (VID) in volts, 0.0 if unavailable      */
  int cur_mhz;    /* effective current frequency in MHz, 0 if unavailable */
} CpuRuntime;

/* Which library describes a GPU (static info + vendor sensors). */
enum GpuSource {
  GPU_SRC_BASIC = 0, /* SetupAPI PnP info only (+ generic D3DKMT/PDH sensors) */
  GPU_SRC_NVAPI,     /* NVIDIA NVAPI                                          */
  GPU_SRC_ADLX,      /* AMD ADLX                                              */
  GPU_SRC_IGCL       /* Intel Graphics Control Library                        */
};

typedef struct GpuInfo {
  int is_nvidia;   /* 1 = NVAPI-backed (== source GPU_SRC_NVAPI)                 */
  int nvapi_index; /* index in NVAPI physical GPU enumeration, -1 if not NVAPI  */
  int source;      /* GPU_SRC_*                                                 */
  int vendor_index;/* index in the ADLX / IGCL enumeration, -1 if not used      */
  int has_luid;    /* adapter LUID known (DXGI): generic D3DKMT/PDH sensors     */
  unsigned int luid_low;
  int luid_high;
  int has_pci;     /* PCI location known (PnP): the OpenCL test finds the card by it */
  int pci_bus, pci_dev, pci_fn;
  int is_integrated;          /* integrated GPU (shared system memory)        */
  unsigned int shared_mem_mb; /* DXGI shared system memory budget, MB         */
  char name[96];
  char vram_type[16];
  unsigned int vram_total;
  unsigned int ven, dev, subsys, rev;
  unsigned int clock_base_mhz, clock_boost_mhz;
  unsigned int mem_mhz;
  unsigned int pci_lanes;
  int feat_cuda;
  int feat_vulkan;
  int feat_dx12;
  int feat_ray_tracing;
  int feat_dlss;
  char arch[32];
  char die[16];
  char process_node[16];
  unsigned int vram_bus_bits;
  char drv_version[32];
  char drv_date[32];
} GpuInfo;

/* GpuRuntime.avail bits: which fields hold a valid value this tick. */
#define GPU_RT_LOAD      (1u << 0)
#define GPU_RT_TEMP      (1u << 1)
#define GPU_RT_MEM_TEMP  (1u << 2)
#define GPU_RT_CORE_FREQ (1u << 3)
#define GPU_RT_MEM_FREQ  (1u << 4)
#define GPU_RT_VRAM      (1u << 5)
#define GPU_RT_POWER     (1u << 6)
#define GPU_RT_FAN       (1u << 7)

typedef struct GpuRuntime {
  unsigned int avail;   /* GPU_RT_* */
  unsigned int vram_used; /* MB (dedicated, or shared on integrated GPUs) */
  double vram_load;       /* memory used, % of vram_total                 */
  double core_load;       /* busiest engine utilisation, %                */
  int clock_temp;         /* core temperature, °C                         */
  int mem_temp;           /* memory temperature, °C                       */
  int curr_mem_freq;      /* MHz */
  int curr_core_freq;     /* MHz */
  double power_w;         /* GPU power, W                                 */
  int fan_rpm;
} GpuRuntime;

typedef struct RamInfo {
  unsigned long long total_mb;
  char type[32];
  char manufacturer[64];      /* module manufacturer (WMI)      */
  char chip_manufacturer[32]; /* DRAM chip manufacturer (SPD)   */
  int mhz, module_count, channel;
  int voltage_mv;     /* SMBIOS Type 17 "Configured Voltage" (mV), 0 = n/a */
  int min_voltage_mv; /* SMBIOS Type 17 "Minimum Voltage"    (mV), 0 = n/a */
  int max_voltage_mv; /* SMBIOS Type 17 "Maximum Voltage"    (mV), 0 = n/a */
} RamInfo;

typedef struct RamRuntime { unsigned long long used_mb; } RamRuntime;

typedef struct BoardInfo {
  char board_vendor[48];
  char board_product[48];
  char bios_vendor[48];
  char bios_version[32];
  char smbios_uuid[37];
} BoardInfo;

typedef struct OsInfo {
  char os_name[128];
  char os_display_ver[32];
  char os_build[32];
  char os_kernel[64];
  char os_patch_level[32];
  char vm_vendor[64];
  int is_hypervisor;
} OsInfo;

typedef struct SecurityInfo {
  int uefi_mode;
  int secure_boot;
  int tpm20;
  int bitlocker;
  int vbs;
  int hvci;
  int cred_guard;
  int ftpm;
  int ptt;
  int nx;
  int smep;
  int cet;
} SecurityInfo;

/* Every detected CPU / GPU. SystemData.cpu / .gpu hold a copy of the
   currently selected entry, so existing consumers keep working unchanged. */
typedef struct DeviceList {
  int cpu_count, cpu_sel;
  int gpu_count, gpu_sel;
  CpuInfo cpus[MAX_CPU_DEVICES];
  GpuInfo gpus[MAX_GPU_DEVICES];
} DeviceList;

typedef struct SystemData {
  CpuInfo cpu; /* selected CPU (== devices.cpus[devices.cpu_sel]) */
  GpuInfo gpu; /* selected GPU (== devices.gpus[devices.gpu_sel]) */
  RamInfo ram;
  BoardInfo board;
  OsInfo os;
  SecurityInfo sec;
  DeviceList devices;
} SystemData;

typedef struct Snapshot {
  SystemData data;
  CpuRuntime cpu_rt;
  GpuRuntime gpu_rt;   /* selected GPU */
  RamRuntime ram_rt;
  /* every GPU of data.devices, filled only while backend_poll_all_gpus() is
     on (the overlay shows several cards); gpus_rt[gpu_sel] == gpu_rt */
  GpuRuntime gpus_rt[MAX_GPU_DEVICES];
  int        gpus_rt_valid;
} Snapshot;

/* GPUs the overlay shows: the selected one plus every other discrete GPU
   with sensors (an integrated GPU next to a discrete one is left out).
   Fills idx[] with device indices in list order; returns the count. */
int gpu_overlay_list(const SystemData *d, int idx[MAX_GPU_DEVICES]);

typedef struct Backend {
  void *thread;
  void *stop_event;
  void *mutex;
  Snapshot front;
  Snapshot back;
  double poll_hz_fast;
  double poll_hz_slow;
  volatile long req_cpu_sel; /* pending CPU selection (index), -1 = none */
  volatile long req_gpu_sel; /* pending GPU selection (index), -1 = none */
  volatile long poll_all_gpus; /* 1 = also poll the other GPUs (overlay) */
} Backend;

/* cpu_sel / gpu_sel: initial device selection (clamped to detected range). */
int backend_start(Backend *b, int cpu_sel, int gpu_sel);
void backend_stop(Backend *b);
void backend_read(Backend *b, Snapshot *out);

/* Request switching the active CPU / GPU. Applied asynchronously by the
   backend thread; the new device appears in the next published snapshot. */
void backend_select_cpu(Backend *b, int index);
void backend_select_gpu(Backend *b, int index);

/* on = also poll the sensors of the other GPUs into Snapshot.gpus_rt
   (costs extra driver calls, so only while the overlay needs them). */
void backend_poll_all_gpus(Backend *b, int on);
