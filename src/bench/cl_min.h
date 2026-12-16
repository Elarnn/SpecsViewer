#pragma once

/* The part of the OpenCL 1.2 API the GPU test uses, declared here so the
   program needs no OpenCL SDK: OpenCL.dll (the ICD loader, installed with
   every GPU driver) is loaded at run time and the entry points are looked up
   by name (gpu_cl.c). Values are those of the Khronos headers. */

#include <stddef.h>
#include <stdint.h>
#include <windows.h>

typedef int32_t  cl_int;
typedef uint32_t cl_uint;
typedef uint64_t cl_ulong;
typedef cl_uint  cl_bool;
typedef cl_ulong cl_bitfield;
typedef cl_bitfield cl_device_type;
typedef cl_uint  cl_platform_info;
typedef cl_uint  cl_device_info;
typedef cl_bitfield cl_mem_flags;
typedef cl_bitfield cl_map_flags;
typedef cl_bitfield cl_command_queue_properties;
typedef intptr_t cl_context_properties;
typedef cl_uint  cl_program_build_info;
typedef cl_uint  cl_program_info;
typedef cl_uint  cl_event_info;

typedef struct _cl_platform_id   *cl_platform_id;
typedef struct _cl_device_id     *cl_device_id;
typedef struct _cl_context       *cl_context;
typedef struct _cl_command_queue *cl_command_queue;
typedef struct _cl_mem           *cl_mem;
typedef struct _cl_program       *cl_program;
typedef struct _cl_kernel        *cl_kernel;
typedef struct _cl_event         *cl_event;

#define CL_SUCCESS                        0
#define CL_DEVICE_NOT_FOUND              -1
#define CL_MEM_OBJECT_ALLOCATION_FAILURE -4
#define CL_OUT_OF_RESOURCES              -5
#define CL_OUT_OF_HOST_MEMORY            -6
#define CL_BUILD_PROGRAM_FAILURE        -11
#define CL_INVALID_VALUE                -30
#define CL_INVALID_BUFFER_SIZE          -61
#define CL_PLATFORM_NOT_FOUND_KHR     -1001

#define CL_FALSE 0
#define CL_TRUE  1

#define CL_PLATFORM_VERSION 0x0901
#define CL_PLATFORM_NAME    0x0902
#define CL_PLATFORM_VENDOR  0x0903

#define CL_DEVICE_TYPE_GPU (1u << 2)

#define CL_DEVICE_TYPE                0x1000
#define CL_DEVICE_VENDOR_ID           0x1001
#define CL_DEVICE_MAX_COMPUTE_UNITS   0x1002
#define CL_DEVICE_MAX_WORK_GROUP_SIZE 0x1004
#define CL_DEVICE_MAX_CLOCK_FREQUENCY 0x100C
#define CL_DEVICE_MAX_MEM_ALLOC_SIZE  0x1010
#define CL_DEVICE_GLOBAL_MEM_SIZE     0x101F
#define CL_DEVICE_LOCAL_MEM_SIZE      0x1023
#define CL_DEVICE_AVAILABLE           0x1027
#define CL_DEVICE_NAME                0x102B
#define CL_DEVICE_VENDOR              0x102C
#define CL_DRIVER_VERSION             0x102D
#define CL_DEVICE_VERSION             0x102F
#define CL_DEVICE_EXTENSIONS          0x1030
#define CL_DEVICE_HOST_UNIFIED_MEMORY 0x1035

/* cl_khr_device_uuid */
#define CL_DEVICE_LUID_VALID_KHR 0x106C
#define CL_DEVICE_LUID_KHR       0x106D
/* cl_khr_pci_bus_info */
#define CL_DEVICE_PCI_BUS_INFO_KHR 0x410F
typedef struct { cl_uint pci_domain, pci_bus, pci_device, pci_function; } cl_device_pci_bus_info_khr;
/* cl_nv_device_attribute_query */
#define CL_DEVICE_PCI_BUS_ID_NV  0x4008
#define CL_DEVICE_PCI_SLOT_ID_NV 0x4009
/* cl_amd_device_attribute_query */
#define CL_DEVICE_TOPOLOGY_AMD   0x4037
#define CL_DEVICE_BOARD_NAME_AMD 0x4038
typedef union {
  struct { cl_uint type; cl_uint data[5]; } raw;
  struct { cl_uint type; char unused[17]; char bus; char device; char function; } pcie;
} cl_device_topology_amd;
#define CL_DEVICE_TOPOLOGY_TYPE_PCIE_AMD 1

#define CL_CONTEXT_PLATFORM 0x1084

#define CL_MEM_READ_WRITE     (1u << 0)
#define CL_MEM_WRITE_ONLY     (1u << 1)
#define CL_MEM_READ_ONLY      (1u << 2)
#define CL_MEM_ALLOC_HOST_PTR (1u << 4)
#define CL_MEM_COPY_HOST_PTR  (1u << 5)

#define CL_MAP_READ  (1u << 0)
#define CL_MAP_WRITE (1u << 1)

#define CL_PROGRAM_BINARY_SIZES 0x1165
#define CL_PROGRAM_BINARIES     0x1166
#define CL_PROGRAM_BUILD_LOG    0x1183

#define CL_KERNEL_WORK_GROUP_SIZE 0x11B0

#define CL_EVENT_COMMAND_EXECUTION_STATUS 0x11D3
#define CL_COMPLETE 0x0

#define CLAPI WINAPI

/* the entry points, filled by gpu_cl_load() */
typedef struct ClApi {
  cl_int (CLAPI *GetPlatformIDs)(cl_uint, cl_platform_id *, cl_uint *);
  cl_int (CLAPI *GetPlatformInfo)(cl_platform_id, cl_platform_info, size_t, void *, size_t *);
  cl_int (CLAPI *GetDeviceIDs)(cl_platform_id, cl_device_type, cl_uint, cl_device_id *, cl_uint *);
  cl_int (CLAPI *GetDeviceInfo)(cl_device_id, cl_device_info, size_t, void *, size_t *);
  cl_context (CLAPI *CreateContext)(const cl_context_properties *, cl_uint, const cl_device_id *,
                                    void (CLAPI *)(const char *, const void *, size_t, void *),
                                    void *, cl_int *);
  cl_int (CLAPI *ReleaseContext)(cl_context);
  cl_command_queue (CLAPI *CreateCommandQueue)(cl_context, cl_device_id,
                                               cl_command_queue_properties, cl_int *);
  cl_int (CLAPI *ReleaseCommandQueue)(cl_command_queue);
  cl_mem (CLAPI *CreateBuffer)(cl_context, cl_mem_flags, size_t, void *, cl_int *);
  cl_int (CLAPI *ReleaseMemObject)(cl_mem);
  cl_program (CLAPI *CreateProgramWithSource)(cl_context, cl_uint, const char **, const size_t *,
                                              cl_int *);
  cl_program (CLAPI *CreateProgramWithBinary)(cl_context, cl_uint, const cl_device_id *,
                                              const size_t *, const unsigned char **, cl_int *,
                                              cl_int *);
  cl_int (CLAPI *BuildProgram)(cl_program, cl_uint, const cl_device_id *, const char *,
                               void (CLAPI *)(cl_program, void *), void *);
  cl_int (CLAPI *GetProgramBuildInfo)(cl_program, cl_device_id, cl_program_build_info, size_t,
                                      void *, size_t *);
  cl_int (CLAPI *GetProgramInfo)(cl_program, cl_program_info, size_t, void *, size_t *);
  cl_int (CLAPI *ReleaseProgram)(cl_program);
  cl_kernel (CLAPI *CreateKernel)(cl_program, const char *, cl_int *);
  cl_int (CLAPI *ReleaseKernel)(cl_kernel);
  cl_int (CLAPI *SetKernelArg)(cl_kernel, cl_uint, size_t, const void *);
  cl_int (CLAPI *GetKernelWorkGroupInfo)(cl_kernel, cl_device_id, cl_uint, size_t, void *, size_t *);
  cl_int (CLAPI *EnqueueNDRangeKernel)(cl_command_queue, cl_kernel, cl_uint, const size_t *,
                                       const size_t *, const size_t *, cl_uint, const cl_event *,
                                       cl_event *);
  cl_int (CLAPI *EnqueueReadBuffer)(cl_command_queue, cl_mem, cl_bool, size_t, size_t, void *,
                                    cl_uint, const cl_event *, cl_event *);
  cl_int (CLAPI *EnqueueWriteBuffer)(cl_command_queue, cl_mem, cl_bool, size_t, size_t,
                                     const void *, cl_uint, const cl_event *, cl_event *);
  cl_int (CLAPI *EnqueueMarkerWithWaitList)(cl_command_queue, cl_uint, const cl_event *,
                                            cl_event *);
  cl_int (CLAPI *Flush)(cl_command_queue);
  cl_int (CLAPI *Finish)(cl_command_queue);
  cl_int (CLAPI *GetEventInfo)(cl_event, cl_event_info, size_t, void *, size_t *);
  cl_int (CLAPI *ReleaseEvent)(cl_event);
} ClApi;
