#pragma once

/* CUDA path of the AI part of the GPU benchmark (gpu_ai.h): the same network
   on the matrix units (tensor cores) of NVIDIA cards from the RTX 20 series
   on, which OpenCL cannot use; on older NVIDIA cards (Maxwell, Pascal,
   Volta) as FP32 matrix products, faster than NVIDIA's OpenCL compiler
   makes them.

   nvcuda.dll (part of the NVIDIA driver) is loaded at run time and the
   kernels are generated here as PTX, which the driver compiles for the card:
   no CUDA toolkit is needed. Matrix products in FP16 with FP32 sums, the
   activations in FP16 (in FP32 on the older cards); the weights and the starting noise are the ones of
   the OpenCL path (same seeds), so the pictures are the same up to rounding.

   All work runs in order on one stream of the card; reads back to the host
   run on a second stream and are polled, so nothing here waits for the GPU.
   Must be used from one thread (the one that opened it). */

#include <stddef.h>

struct GpuClDevice;
typedef struct CuAi CuAi;

#define CU_AI_V        2   /* the third picture buffer: a repeated step   */
#define CU_AI_MARKS    8   /* marks for throttling, see cu_ai_mark        */

/* The CUDA device of an OpenCL device (by PCI location, else by name) if it
   can run the kernels (compute capability 5.0 or newer); NULL otherwise,
   with the reason in why. max_batch: pictures of a batch at most;
   max_view: the largest side of a cu_ai_view. */
CuAi *cu_ai_open(const struct GpuClDevice *d, int max_batch, int max_view, char *why, size_t why_n);
void  cu_ai_close(CuAi *a);

/* "tensor cores", "FP16" (cards of compute capability 7.5 without tensor
   cores: GTX 16, MX, Quadro T) or "FP32" (below 7.5) */
const char *cu_ai_units(const CuAi *a);
/* first failed CUDA call (a CUresult), 0 = none */
int   cu_ai_error(const CuAi *a);

/* Buffers 0, 1 and CU_AI_V hold a batch of pictures one after another. */

/* pictures number first .. first + n - 1 into buffer x (0 or 1): their
   networks and noise */
void cu_ai_new_batch(CuAi *a, int x, unsigned first, int n);
/* network step s of the n pictures: in -> out (0, 1 or CU_AI_V) */
void cu_ai_step(CuAi *a, int in, int out, int s, int n);
/* compares the n pictures of x with CU_AI_V; the result comes from
   cu_ai_compared. 0 = skipped (the earlier results are not read yet). */
int  cu_ai_compare(CuAi *a, int x, int n, int tag);
/* 1 = a comparison is done: its tag, differing pixels and the first one */
int  cu_ai_compared(CuAi *a, int *tag, unsigned *bad, unsigned *first);
/* comparisons not read yet */
int  cu_ai_compare_pending(const CuAi *a);
/* pictures first .. first + count - 1 of x in a grid of cols x cols,
   size x size, BGRA, into host (slot 0 or 1; as gpu_ai.c's ai_view); it is
   there once cu_ai_view_busy returns 0 */
void cu_ai_view(CuAi *a, int slot, int x, int size, int cols, int first, int count, void *host);
int  cu_ai_view_busy(CuAi *a, int slot);
/* a mark after the work queued so far; busy until the GPU has passed it */
void cu_ai_mark(CuAi *a, int m);
int  cu_ai_mark_busy(CuAi *a, int m);
