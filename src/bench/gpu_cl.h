#pragma once

/* OpenCL for the GPU test: the run-time loaded API and the GPUs it offers.

   The devices are listed once, in a background thread started on first use
   (loading a vendor's OpenCL driver takes a moment and some memory, so it is
   not done at program start). A card of the GPU list is matched to its OpenCL
   device by PCI bus, else by adapter LUID, else by vendor and name. */

#include "cl_min.h"

struct GpuInfo;

typedef struct GpuClDevice {
  cl_platform_id platform;
  cl_device_id   device;
  char     name[128];        /* board name where the driver gives one      */
  char     platform_name[64];
  char     driver[64];
  cl_uint  vendor_id;        /* PCI vendor id                              */
  cl_uint  compute_units;
  cl_uint  clock_mhz;
  cl_ulong global_mem;       /* bytes                                      */
  cl_ulong max_alloc;        /* largest single buffer, bytes               */
  int      unified;          /* integrated GPU: memory shared with the CPU */
  int      has_pci;          /* PCI location known                         */
  int      pci_bus, pci_dev, pci_fn;  /* pci_dev / pci_fn: -1 = not known  */
  int      has_luid;
  LUID     luid;
} GpuClDevice;

enum GpuClProbe {
  GPUCL_NOT_STARTED = 0,
  GPUCL_PROBING,
  GPUCL_READY,       /* the list is final (may be empty) */
};

/* Starts listing the OpenCL GPUs (once; later calls do nothing). */
void gpu_cl_probe_start(void);
enum GpuClProbe gpu_cl_probe_state(void);
/* Why the list is empty ("OpenCL is not installed", ...), "" otherwise. */
const char *gpu_cl_probe_error(void);

/* Valid once the probe is READY. */
int                gpu_cl_device_count(void);
const GpuClDevice *gpu_cl_device(int index);
/* OpenCL device of a card of the GPU list, -1 = none (or not probed yet). */
int                gpu_cl_match(const struct GpuInfo *g);

/* The API (NULL until the probe has loaded OpenCL.dll). */
const ClApi *gpu_cl_api(void);
