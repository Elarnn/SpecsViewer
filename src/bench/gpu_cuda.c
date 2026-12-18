/* CUDA path of the AI part, see gpu_cuda.h. */

#include "gpu_cuda.h"
#include "gpu_ai.h"
#include "gpu_cl.h"

#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

/* ---------- the driver API (the few declarations used) -------------------- */

typedef int CUresult;
typedef int CUdevice;
typedef unsigned long long CUdeviceptr;
typedef struct CUctx_st *CUcontext;
typedef struct CUmod_st *CUmodule;
typedef struct CUfunc_st *CUfunction;
typedef struct CUstream_st *CUstream;
typedef struct CUevent_st *CUevent;

#define CUDA_SUCCESS          0
#define CUDA_ERROR_NOT_READY  600
#define ATTR_PCI_BUS_ID       33
#define ATTR_PCI_DEVICE_ID    34
#define ATTR_CC_MAJOR         75
#define ATTR_CC_MINOR         76
#define STREAM_NON_BLOCKING   1
#define EVENT_DISABLE_TIMING  2
#define JIT_ERROR_LOG_BUFFER  5
#define JIT_ERROR_LOG_SIZE    6

typedef struct CuApi {
  CUresult (__stdcall *Init)(unsigned);
  CUresult (__stdcall *DeviceGetCount)(int *);
  CUresult (__stdcall *DeviceGet)(CUdevice *, int);
  CUresult (__stdcall *DeviceGetAttribute)(int *, int, CUdevice);
  CUresult (__stdcall *DeviceGetName)(char *, int, CUdevice);
  CUresult (__stdcall *DevicePrimaryCtxRetain)(CUcontext *, CUdevice);
  CUresult (__stdcall *DevicePrimaryCtxRelease)(CUdevice);
  CUresult (__stdcall *CtxSetCurrent)(CUcontext);
  CUresult (__stdcall *ModuleLoadDataEx)(CUmodule *, const void *, unsigned, int *, void **);
  CUresult (__stdcall *ModuleGetFunction)(CUfunction *, CUmodule, const char *);
  CUresult (__stdcall *ModuleUnload)(CUmodule);
  CUresult (__stdcall *MemAlloc)(CUdeviceptr *, size_t);
  CUresult (__stdcall *MemFree)(CUdeviceptr);
  CUresult (__stdcall *MemAllocHost)(void **, size_t);
  CUresult (__stdcall *MemFreeHost)(void *);
  CUresult (__stdcall *MemcpyHtoDAsync)(CUdeviceptr, const void *, size_t, CUstream);
  CUresult (__stdcall *MemcpyDtoHAsync)(void *, CUdeviceptr, size_t, CUstream);
  CUresult (__stdcall *MemsetD32Async)(CUdeviceptr, unsigned, size_t, CUstream);
  CUresult (__stdcall *StreamCreate)(CUstream *, unsigned);
  CUresult (__stdcall *StreamDestroy)(CUstream);
  CUresult (__stdcall *StreamQuery)(CUstream);
  CUresult (__stdcall *StreamSynchronize)(CUstream);
  CUresult (__stdcall *StreamWaitEvent)(CUstream, CUevent, unsigned);
  CUresult (__stdcall *EventCreate)(CUevent *, unsigned);
  CUresult (__stdcall *EventRecord)(CUevent, CUstream);
  CUresult (__stdcall *EventQuery)(CUevent);
  CUresult (__stdcall *EventSynchronize)(CUevent);
  CUresult (__stdcall *EventDestroy)(CUevent);
  CUresult (__stdcall *LaunchKernel)(CUfunction, unsigned, unsigned, unsigned, unsigned, unsigned,
                                      unsigned, unsigned, CUstream, void **, void **);
} CuApi;

static CuApi g_cu;
static int   g_cu_state; /* 0 = not loaded, 1 = ready, -1 = not available */

static int load_cuda(char *why, size_t why_n) {
  if (g_cu_state) return g_cu_state > 0;
  g_cu_state = -1;
  HMODULE m = LoadLibraryExA("nvcuda.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!m) {
    snprintf(why, why_n, "no CUDA driver");
    return 0;
  }
  /* names of the current entry points (the _v2 ones where there are two) */
  static const struct { const char *name, *alt; size_t off; } fns[] = {
#define F(f, n)     { "cu" n, NULL, offsetof(CuApi, f) }
#define F2(f, n, a) { "cu" n, "cu" a, offsetof(CuApi, f) }
    F(Init, "Init"), F(DeviceGetCount, "DeviceGetCount"), F(DeviceGet, "DeviceGet"),
    F(DeviceGetAttribute, "DeviceGetAttribute"), F(DeviceGetName, "DeviceGetName"),
    F(DevicePrimaryCtxRetain, "DevicePrimaryCtxRetain"),
    F2(DevicePrimaryCtxRelease, "DevicePrimaryCtxRelease_v2", "DevicePrimaryCtxRelease"),
    F(CtxSetCurrent, "CtxSetCurrent"), F(ModuleLoadDataEx, "ModuleLoadDataEx"),
    F(ModuleGetFunction, "ModuleGetFunction"), F(ModuleUnload, "ModuleUnload"),
    F(MemAlloc, "MemAlloc_v2"), F(MemFree, "MemFree_v2"), F(MemAllocHost, "MemAllocHost_v2"),
    F(MemFreeHost, "MemFreeHost"), F(MemcpyHtoDAsync, "MemcpyHtoDAsync_v2"),
    F(MemcpyDtoHAsync, "MemcpyDtoHAsync_v2"), F(MemsetD32Async, "MemsetD32Async"),
    F(StreamCreate, "StreamCreate"), F(StreamDestroy, "StreamDestroy_v2"),
    F(StreamQuery, "StreamQuery"), F(StreamSynchronize, "StreamSynchronize"),
    F(StreamWaitEvent, "StreamWaitEvent"), F(EventCreate, "EventCreate"),
    F(EventRecord, "EventRecord"), F(EventQuery, "EventQuery"),
    F(EventSynchronize, "EventSynchronize"), F(EventDestroy, "EventDestroy_v2"),
    F(LaunchKernel, "LaunchKernel"),
#undef F
#undef F2
  };
  for (size_t i = 0; i < sizeof(fns) / sizeof(fns[0]); i++) {
    FARPROC p = GetProcAddress(m, fns[i].name);
    if (!p && fns[i].alt) p = GetProcAddress(m, fns[i].alt);
    if (!p) {
      snprintf(why, why_n, "CUDA driver too old (no %s)", fns[i].name);
      return 0;
    }
    memcpy((char *)&g_cu + fns[i].off, &p, sizeof(p));
  }
  if (g_cu.Init(0) != CUDA_SUCCESS) {
    snprintf(why, why_n, "CUDA could not start");
    return 0;
  }
  g_cu_state = 1;
  return 1;
}

/* ---------- parameters on the device --------------------------------------

   The network of gpu_ai.c (its ai_params kernel, made here on the CPU from
   the same seed). FP32 part: Fourier features, biases (in neuron order),
   palette. FP16 part: the weight matrices in the order of the B operand of
   mma.m16n8k16 (row.col): for each 16-input slice kt and each 8-neuron
   tile j, 32 lanes x 2 words; lane = 4 g + t holds the inputs 2t, 2t+1
   (word 0) and 2t+8, 2t+9 (word 1) of the slice for neuron 8j + g, the lower
   index in the lower half. */

#define H        GPU_AI_HIDDEN
#define NFEAT    GPU_AI_INPUTS
#define O_W1     96
#define O_B1     (O_W1 + NFEAT * H)
#define O_WH     (O_B1 + H)
#define LSZ      (H * H + H)
#define O_WO     (O_WH + GPU_AI_LAYERS * LSZ)
#define O_PAL    (O_WO + H * 4)

#define OFF_FB   0                                  /* 24 x float4        */
#define OFF_B1   384                                /* 128 floats         */
#define OFF_BH   896                                /* 4 x 128 floats     */
#define OFF_PAL  2944                               /* 2 floats           */
#define OFF_W1   3072                               /* 2 x 16 x 256 bytes */
#define OFF_WH   (OFF_W1 + 2 * 16 * 256)            /* 4 x 32 KB          */
#define OFF_WO   (OFF_WH + GPU_AI_LAYERS * 32768)   /* 8 x 256 bytes      */
#define PAR_BYTES (OFF_WO + 8 * 256)

static uint32_t hsh(uint32_t x) {
  x ^= x >> 16; x *= 0x7FEB352Du; x ^= x >> 15; x *= 0x846CA68Bu; x ^= x >> 16;
  return x;
}

static float u11(uint32_t i, uint32_t seed) {
  return (float)(hsh(i * 0x9E3779B9u ^ hsh(seed)) >> 8) * (2.0f / 16777216.0f) - 1.0f;
}

/* one parameter of gpu_ai.c's buffer, as its ai_params kernel makes it */
static float param(uint32_t i, uint32_t seed) {
  const float u = u11(i, seed);
  if (i < O_W1) { const uint32_t j = i & 3u; return j == 2u ? (u + 1.0f) * 3.14159265f : j == 3u ? 0.0f : u * 1.5f; }
  if (i < O_B1) return u * 3.0f;
  if (i < O_WH) return u * 1.5f;
  if (i < O_WO) { const uint32_t r = (i - O_WH) % LSZ; return r < H * H ? u * (2.0f * 0.1530931f) : u * 0.3f; }
  if (i < O_PAL) return u * (1.5f * 0.1530931f);
  return 0.5f + 0.5f * u;
}

/* OpenCL's column of neuron n (its work-items' order) */
static int col(int n) { return (n % 16) * 8 + n / 16; }

static uint16_t f2h(float f) {
  uint32_t x;
  memcpy(&x, &f, 4);
  const uint32_t sign = (x >> 16) & 0x8000u, m = x & 0x7FFFFFu;
  const int e = (int)((x >> 23) & 0xFF) - 127 + 15;
  if (e >= 31) return (uint16_t)(sign | 0x7C00u);
  if (e <= 0) {
    if (e < -10) return (uint16_t)sign;
    const uint32_t mm = m | 0x800000u;
    const int sh = 14 - e;
    uint32_t h = mm >> sh;
    const uint32_t rem = mm & ((1u << sh) - 1u), half = 1u << (sh - 1);
    if (rem > half || (rem == half && (h & 1u))) h++;
    return (uint16_t)(sign | h);
  }
  uint32_t h = sign | ((uint32_t)e << 10) | (m >> 13);
  const uint32_t rem = m & 0x1FFFu;
  if (rem > 0x1000u || (rem == 0x1000u && (h & 1u))) h++;
  return (uint16_t)h;
}

/* weights w[k * ldn + n] (K inputs, nreal neurons, the rest 0) as B fragments */
static void put_frags(uint8_t *out, const float *w, int K, int ldn, int tiles, int nreal) {
  uint32_t *o = (uint32_t *)out;
  for (int kt = 0; kt < K / 16; kt++)
    for (int j = 0; j < tiles; j++)
      for (int lane = 0; lane < 32; lane++) {
        const int g = lane >> 2, t = lane & 3, n = 8 * j + g;
        uint32_t v[4];
        static const int dk[4] = { 0, 1, 8, 9 };
        for (int e = 0; e < 4; e++)
          v[e] = n < nreal ? f2h(w[(16 * kt + 2 * t + dk[e]) * ldn + n]) : 0u;
        uint32_t *d = o + ((size_t)(kt * tiles + j) * 32 + (size_t)lane) * 2;
        d[0] = v[0] | (v[1] << 16);
        d[1] = v[2] | (v[3] << 16);
      }
}

static void make_params(uint8_t *out, uint32_t seed) {
  static float P[GPU_AI_PARAMS];
  static float w[H * H];
  for (uint32_t i = 0; i < GPU_AI_PARAMS; i++) P[i] = param(i, seed);
  memset(out, 0, PAR_BYTES);
  float *fb = (float *)(out + OFF_FB), *b1 = (float *)(out + OFF_B1), *bh = (float *)(out + OFF_BH);
  memcpy(fb, P, 96 * sizeof(float));
  for (int n = 0; n < H; n++) b1[n] = P[O_B1 + col(n)];
  for (int k = 0; k < NFEAT; k++)
    for (int n = 0; n < H; n++) w[k * H + n] = P[O_W1 + k * H + col(n)];
  put_frags(out + OFF_W1, w, NFEAT, H, H / 8, H);
  for (int l = 0; l < GPU_AI_LAYERS; l++) {
    const float *L = P + O_WH + l * LSZ;
    for (int n = 0; n < H; n++) bh[l * H + n] = L[H * H + col(n)];
    for (int k = 0; k < H; k++)
      for (int n = 0; n < H; n++) w[k * H + n] = L[k * H + col(n)];
    put_frags(out + OFF_WH + l * 32768, w, H, H, H / 8, H);
  }
  put_frags(out + OFF_WO, P + O_WO, H, 4, 1, 3);
  float *pal = (float *)(out + OFF_PAL);
  pal[0] = P[O_PAL];
  pal[1] = P[O_PAL + 1];
}

/* ---------- the kernels as PTX ---------------------------------------------

   ai_step: a warp computes 16 pixels (rows of the A operand), a block of 4
   warps 64. The activations never leave the registers: the accumulators of
   two 8-neuron tiles are, converted to FP16 pairs, the A fragment of the
   next layer's 16-input slice. The weights are read by each warp straight
   from memory (they stay in the caches: every warp reads the same ones).
   sm_80 and newer: mma.m16n8k16; sm_75: two mma.m16n8k8 per slice. */

typedef struct { char *p; size_t n, cap; int bad; } Buf;

static void em(Buf *b, const char *fmt, ...) {
  if (b->bad) return;
  for (;;) {
    va_list ap;
    va_start(ap, fmt);
    const int k = vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap);
    va_end(ap);
    if (k < 0) { b->bad = 1; return; }
    if ((size_t)k < b->cap - b->n) { b->n += (size_t)k; return; }
    const size_t cap = b->cap * 2 + (size_t)k;
    char *p = (char *)realloc(b->p, cap);
    if (!p) { b->bad = 1; return; }
    b->p = p;
    b->cap = cap;
  }
}

/* a float as a PTX literal */
static const char *fl(float v, char *s) {
  uint32_t x;
  memcpy(&x, &v, 4);
  sprintf(s, "0f%08X", x);
  return s;
}

/* d = the FP16 pair (lo, hi) */
static void pack(Buf *b, int sm80, const char *d, const char *lo, const char *hi) {
  if (sm80) em(b, "cvt.rn.f16x2.f32 %s, %s, %s;\n", d, hi, lo);
  else em(b, "cvt.rn.f16.f32 %%h0, %s;\ncvt.rn.f16.f32 %%h1, %s;\nmov.b32 %s, {%%h0, %%h1};\n", lo, hi, d);
}

/* tile j += slice kt of A times B fragments b[2j], b[2j + 1] */
static void mma(Buf *b, int sm80, int j, int kt) {
  const int c = 4 * j, a = 4 * kt, w = 2 * j;
  if (sm80) {
    em(b, "mma.sync.aligned.m16n8k16.row.col.f32.f16.f16.f32 {%%c%d,%%c%d,%%c%d,%%c%d}, "
          "{%%a%d,%%a%d,%%a%d,%%a%d}, {%%b%d,%%b%d}, {%%c%d,%%c%d,%%c%d,%%c%d};\n",
       c, c + 1, c + 2, c + 3, a, a + 1, a + 2, a + 3, w, w + 1, c, c + 1, c + 2, c + 3);
  } else {
    for (int h = 0; h < 2; h++)
      em(b, "mma.sync.aligned.m16n8k8.row.col.f32.f16.f16.f32 {%%c%d,%%c%d,%%c%d,%%c%d}, "
            "{%%a%d,%%a%d}, {%%b%d}, {%%c%d,%%c%d,%%c%d,%%c%d};\n",
         c, c + 1, c + 2, c + 3, a + 2 * h, a + 2 * h + 1, w + h, c, c + 1, c + 2, c + 3);
  }
}

/* a dense layer: biases from [bias + 32 j] (this lane's pair of tile j),
   weights from [wt + 256 (16 kt + j)], K / 16 slices, into c0..c63 */
static void layer(Buf *b, int sm80, const char *bias, const char *wt, int slices) {
  for (int j = 0; j < 16; j++)
    em(b, "ld.global.nc.v2.f32 {%%c%d, %%c%d}, [%s+%d];\nmov.f32 %%c%d, %%c%d;\nmov.f32 %%c%d, %%c%d;\n",
       4 * j, 4 * j + 1, bias, 32 * j, 4 * j + 2, 4 * j, 4 * j + 3, 4 * j + 1);
  for (int kt = 0; kt < slices; kt++) {
    for (int j = 0; j < 16; j++)
      em(b, "ld.global.nc.v2.b32 {%%b%d, %%b%d}, [%s+%d];\n", 2 * j, 2 * j + 1, wt, 256 * (16 * kt + j));
    for (int j = 0; j < 16; j++) mma(b, sm80, j, kt);
  }
}

static void colour_out(Buf *b, int pal);

static void gen_step(Buf *b, int sm80) {
  char s1[16], s2[16];
  em(b, ".visible .entry ai_step(.param .u64 pin, .param .u64 pout, .param .u64 ppar, .param .u32 pp0,\n"
        "  .param .f32 pst, .param .f32 pct, .param .f32 pk)\n{\n"
        ".reg .pred %%p<8>;\n.reg .b16 %%h<2>;\n.reg .b32 %%r<40>;\n.reg .b64 %%rd<20>;\n"
        ".reg .f32 %%f<90>;\n.reg .f32 %%c<64>;\n.reg .b32 %%a<32>;\n.reg .b32 %%b<32>;\n"
        "ld.param.u64 %%rd1, [pin];\ncvta.to.global.u64 %%rd1, %%rd1;\n"
        "ld.param.u64 %%rd2, [pout];\ncvta.to.global.u64 %%rd2, %%rd2;\n"
        "ld.param.u64 %%rd3, [ppar];\ncvta.to.global.u64 %%rd3, %%rd3;\n"
        "ld.param.u32 %%r1, [pp0];\nld.param.f32 %%f1, [pst];\nld.param.f32 %%f2, [pct];\nld.param.f32 %%f3, [pk];\n"
        "mov.u32 %%r2, %%tid.x;\nmov.u32 %%r3, %%ctaid.x;\n"
        "and.b32 %%r4, %%r2, 31;\nshr.u32 %%r5, %%r2, 5;\nshr.u32 %%r6, %%r4, 2;\nand.b32 %%r7, %%r4, 3;\n"
        "shl.b32 %%r8, %%r3, 2;\nadd.u32 %%r8, %%r8, %%r5;\nshl.b32 %%r8, %%r8, 4;\nadd.u32 %%r8, %%r8, %%r1;\n"
        "add.u32 %%r9, %%r8, %%r6;\nadd.u32 %%r10, %%r9, 8;\n"
        /* the two pixels of this lane: qa (row g), qb (row g + 8); their colours */
        "mul.wide.u32 %%rd4, %%r9, 16;\nadd.u64 %%rd4, %%rd1, %%rd4;\n"
        "ld.global.nc.v4.f32 {%%f10, %%f11, %%f12, %%f13}, [%%rd4];\n"
        "mul.wide.u32 %%rd5, %%r10, 16;\nadd.u64 %%rd5, %%rd1, %%rd5;\n"
        "ld.global.nc.v4.f32 {%%f14, %%f15, %%f16, %%f17}, [%%rd5];\n");
  /* x, y in -1 .. 1 at pixel centres, the radius */
  const char *k_q[2] = { "%r9", "%r10" };
  for (int p = 0; p < 2; p++) {
    em(b, "and.b32 %%r11, %s, 511;\ncvt.rn.f32.u32 %%f%d, %%r11;\nfma.rn.f32 %%f%d, %%f%d, %s, %s;\n",
       k_q[p], 20 + 2 * p, 20 + 2 * p, 20 + 2 * p, fl(2.0f / GPU_AI_W, s1), fl(1.0f / GPU_AI_W - 1.0f, s2));
    em(b, "shr.u32 %%r11, %s, 9;\ncvt.rn.f32.u32 %%f%d, %%r11;\nfma.rn.f32 %%f%d, %%f%d, %s, %s;\n",
       k_q[p], 21 + 2 * p, 21 + 2 * p, 21 + 2 * p, fl(2.0f / GPU_AI_H, s1), fl(1.0f / GPU_AI_H - 1.0f, s2));
    em(b, "mul.f32 %%f%d, %%f%d, %%f%d;\nfma.rn.f32 %%f%d, %%f%d, %%f%d, %%f%d;\nsqrt.approx.ftz.f32 %%f%d, %%f%d;\n",
       24 + p, 20 + 2 * p, 20 + 2 * p, 24 + p, 21 + 2 * p, 21 + 2 * p, 24 + p, 24 + p, 24 + p);
  }
  /* the colours as inputs: (c * 2 - 1) * 0.1 */
  for (int i = 0; i < 6; i++)
    em(b, "fma.rn.f32 %%f%d, %%f%d, %s, %s;\n", 26 + i, (i < 3 ? 10 : 14) + i % 3, fl(0.2f, s1), fl(-0.1f, s2));
  /* inputs 2t, 2t + 1: t = 0: x, y; 1: radius, red; 2: green, blue; 3: time */
  em(b, "setp.eq.u32 %%p1, %%r7, 0;\nsetp.eq.u32 %%p2, %%r7, 1;\nsetp.eq.u32 %%p3, %%r7, 2;\n");
  for (int p = 0; p < 2; p++) {
    const int x = 20 + 2 * p, y = 21 + 2 * p, r = 24 + p, R = 26 + 3 * p, G = 27 + 3 * p, B = 28 + 3 * p;
    const int v0 = 32 + 2 * p, v1 = 33 + 2 * p;
    em(b, "selp.f32 %%f%d, %%f%d, %%f1, %%p3;\nselp.f32 %%f%d, %%f%d, %%f%d, %%p2;\nselp.f32 %%f%d, %%f%d, %%f%d, %%p1;\n",
       v0, G, v0, r, v0, v0, x, v0);
    em(b, "selp.f32 %%f%d, %%f%d, %%f2, %%p3;\nselp.f32 %%f%d, %%f%d, %%f%d, %%p2;\nselp.f32 %%f%d, %%f%d, %%f%d, %%p1;\n",
       v1, B, v1, R, v1, v1, y, v1);
  }
  pack(b, sm80, "%a0", "%f32", "%f33");
  pack(b, sm80, "%a1", "%f34", "%f35");
  /* Fourier features 2t, 2t + 1, 8 + 2t, 9 + 2t, 16 + 2t, 17 + 2t (inputs 8 +) */
  em(b, "mul.wide.u32 %%rd6, %%r7, 32;\nadd.u64 %%rd6, %%rd3, %%rd6;\n");
  static const int k_fo[6] = { 0, 1, 8, 9, 16, 17 };
  for (int m = 0; m < 6; m++) {
    em(b, "ld.global.nc.v4.f32 {%%f48, %%f49, %%f50, %%f51}, [%%rd6+%d];\n", OFF_FB + 16 * k_fo[m]);
    for (int p = 0; p < 2; p++)
      em(b, "fma.rn.f32 %%f52, %%f49, %%f%d, %%f50;\nfma.rn.f32 %%f52, %%f48, %%f%d, %%f52;\nsin.approx.ftz.f32 %%f%d, %%f52;\n",
         21 + 2 * p, 20 + 2 * p, 36 + 6 * p + m);
  }
  for (int m = 0; m < 3; m++)
    for (int p = 0; p < 2; p++) {
      char d[8], lo[8], hi[8];
      sprintf(d, "%%a%d", 2 + 2 * m + p);
      sprintf(lo, "%%f%d", 36 + 6 * p + 2 * m);
      sprintf(hi, "%%f%d", 37 + 6 * p + 2 * m);
      pack(b, sm80, d, lo, hi);
    }

  /* layer 1: 32 -> 128, sine */
  em(b, "mul.wide.u32 %%rd7, %%r7, 8;\nadd.u64 %%rd8, %%rd3, %%rd7;\nadd.u64 %%rd8, %%rd8, %d;\n", OFF_B1);
  em(b, "mul.wide.u32 %%rd9, %%r4, 8;\nadd.u64 %%rd10, %%rd3, %%rd9;\nadd.u64 %%rd10, %%rd10, %d;\n", OFF_W1);
  layer(b, sm80, "%rd8", "%rd10", NFEAT / 16);
  for (int i = 0; i < 64; i++) em(b, "sin.approx.ftz.f32 %%c%d, %%c%d;\n", i, i);
  for (int i = 0; i < 32; i++) {
    char d[8], lo[8], hi[8];
    sprintf(d, "%%a%d", i);
    sprintf(lo, "%%c%d", 2 * i);
    sprintf(hi, "%%c%d", 2 * i + 1);
    pack(b, sm80, d, lo, hi);
  }

  /* 4 layers 128 -> 128, tanh (in FP16 pairs) */
  em(b, "add.u64 %%rd11, %%rd3, %%rd7;\nadd.u64 %%rd11, %%rd11, %d;\n", OFF_BH);
  em(b, "add.u64 %%rd12, %%rd3, %%rd9;\nadd.u64 %%rd12, %%rd12, %d;\n", OFF_WH);
  em(b, "mov.u32 %%r20, 0;\nLAYER:\n");
  layer(b, sm80, "%rd11", "%rd12", H / 16);
  for (int i = 0; i < 32; i++) {
    char lo[8], hi[8];
    sprintf(lo, "%%c%d", 2 * i);
    sprintf(hi, "%%c%d", 2 * i + 1);
    pack(b, sm80, "%r21", lo, hi);
    em(b, "tanh.approx.f16x2 %%a%d, %%r21;\n", i);
  }
  em(b, "add.u64 %%rd11, %%rd11, %d;\nadd.u64 %%rd12, %%rd12, 32768;\n"
        "add.u32 %%r20, %%r20, 1;\nsetp.lt.u32 %%p4, %%r20, %d;\n@%%p4 bra LAYER;\n", 4 * H, GPU_AI_LAYERS);

  /* output: 128 -> 3 (one tile of 8, 5 of them zero) */
  em(b, "mov.f32 %%c0, 0f00000000;\nmov.f32 %%c1, 0f00000000;\nmov.f32 %%c2, 0f00000000;\nmov.f32 %%c3, 0f00000000;\n");
  em(b, "add.u64 %%rd13, %%rd3, %%rd9;\nadd.u64 %%rd13, %%rd13, %d;\n", OFF_WO);
  for (int kt = 0; kt < H / 16; kt++) {
    em(b, "ld.global.nc.v2.b32 {%%b0, %%b1}, [%%rd13+%d];\n", 256 * kt);
    mma(b, sm80, 0, kt);
  }
  /* lane t = 0 finishes pixel qa (outputs 0, 1 its own, 2 from lane + 1),
     lane t = 1 pixel qb (0, 1 from lane - 1, 2 its own) */
  em(b, "shfl.sync.down.b32 %%f60, %%c0, 1, 31, 0xffffffff;\n"
        "shfl.sync.up.b32 %%f61, %%c2, 1, 0, 0xffffffff;\n"
        "shfl.sync.up.b32 %%f62, %%c3, 1, 0, 0xffffffff;\n"
        "setp.gt.u32 %%p5, %%r7, 1;\n@%%p5 bra DONE;\n"
        "selp.f32 %%f63, %%c0, %%f61, %%p1;\nselp.f32 %%f64, %%c1, %%f62, %%p1;\nselp.f32 %%f65, %%f60, %%c2, %%p1;\n"
        "tanh.approx.f32 %%f63, %%f63;\ntanh.approx.f32 %%f64, %%f64;\ntanh.approx.f32 %%f65, %%f65;\n"
        "selp.b32 %%r12, %%r9, %%r10, %%p1;\n"
        "selp.f32 %%f70, %%f10, %%f14, %%p1;\nselp.f32 %%f71, %%f11, %%f15, %%p1;\n"
        "selp.f32 %%f72, %%f12, %%f16, %%p1;\nselp.f32 %%f73, %%f13, %%f17, %%p1;\n");
  colour_out(b, OFF_PAL);
  em(b, "DONE:\nret;\n}\n");
}

/* the end of a step for one pixel: %f63 .. %f65 = the outputs (after tanh),
   %f70 .. %f73 its colour, %r12 its index, %f3 = k; the palette at [%rd3 +
   pal], the pictures at [%rd2] */
static void colour_out(Buf *b, int pal) {
  char s1[16], s2[16];
  em(b, "ld.global.nc.v2.f32 {%%f66, %%f67}, [%%rd3+%d];\n", pal);
  /* palette: 0.5 + 0.5 cos(2 pi (0.5 + 0.5 o0 + (0, 0.3, 0.6) P1 + P0)) */
  em(b, "fma.rn.f32 %%f74, %%f63, %s, %s;\n", fl(0.5f, s1), fl(0.5f, s2));
  em(b, "add.f32 %%f74, %%f74, %%f66;\nmul.f32 %%f74, %%f74, %s;\n", fl(6.2831853f, s1));
  em(b, "fma.rn.f32 %%f75, %%f67, %s, %%f74;\n", fl(6.2831853f * 0.3f, s1));
  em(b, "fma.rn.f32 %%f76, %%f67, %s, %%f74;\n", fl(6.2831853f * 0.6f, s1));
  for (int i = 0; i < 3; i++)
    em(b, "cos.approx.ftz.f32 %%f%d, %%f%d;\nfma.rn.f32 %%f%d, %%f%d, %s, %s;\n",
       74 + i, 74 + i, 74 + i, 74 + i, fl(0.5f, s1), fl(0.5f, s2));
  /* lum, colour = mix(lum, pal (0.3 + 0.7 lum), 0.75 + 0.25 o2), moved to by k */
  em(b, "fma.rn.f32 %%f77, %%f64, %s, %s;\n", fl(0.5f, s1), fl(0.5f, s2));
  em(b, "fma.rn.f32 %%f78, %%f77, %s, %s;\n", fl(0.7f, s1), fl(0.3f, s2));
  em(b, "fma.rn.f32 %%f79, %%f65, %s, %s;\n", fl(0.25f, s1), fl(0.75f, s2));
  for (int i = 0; i < 3; i++)
    em(b, "neg.f32 %%f80, %%f77;\nfma.rn.f32 %%f80, %%f%d, %%f78, %%f80;\nfma.rn.f32 %%f80, %%f80, %%f79, %%f77;\n"
          "sub.f32 %%f80, %%f80, %%f%d;\nfma.rn.f32 %%f%d, %%f80, %%f3, %%f%d;\n",
       74 + i, 70 + i, 81 + i, 70 + i);
  em(b, "neg.f32 %%f84, %%f73;\nfma.rn.f32 %%f84, %%f84, %%f3, %%f73;\n"
        "mul.wide.u32 %%rd14, %%r12, 16;\nadd.u64 %%rd14, %%rd2, %%rd14;\n"
        "st.global.v4.f32 [%%rd14], {%%f81, %%f82, %%f83, %%f84};\n");
}

/* ---------- FP32 path (no FP16 matrix instructions: Maxwell, Pascal, Volta)

   The parameter buffer of gpu_ai.c as it is (weights [input][column], see
   its comment). A block computes F_TP pixels; their activations stay in
   shared memory (128 rows x F_TP), the weights pass through it in slices of
   F_KT rows (two buffers: the next slice is loaded into registers while one
   is computed). A thread computes 8 pixels x 8 neurons, an outer product per
   input: pixels 4 tp .. 4 tp + 3 and 32 + 4 tp .. + 3, columns 4 tn .. + 3
   and 64 + 4 tn .. + 3 (tp = tid % 8, tn = tid / 8). */

#define F_TP   64
#define F_NTH  128
#define F_KT   16
#define F_UN   4      /* rows per turn of the inner loop, see f_layer */
#define F_PF   (F_KT * 32 / F_NTH)            /* float4 of a slice per thread */
#define F_PAR_BYTES ((size_t)GPU_AI_PARAMS * 4)

/* x = tanh(x) = 1 - 2 / (e^2x + 1) (as gpu_ai.c) */
static void ftanh(Buf *b, const char *x) {
  char s1[16];
  em(b, "mul.f32 %%f13, %s, %s;\nex2.approx.ftz.f32 %%f13, %%f13;\nadd.f32 %%f13, %%f13, 0f3F800000;\n"
        "rcp.approx.ftz.f32 %%f13, %%f13;\nfma.rn.f32 %s, %%f13, 0fC0000000, 0f3F800000;\n",
     x, fl(2.0f * 1.44269504f, s1), x);
}

/* a layer on the block's pixels: weights [%rd5] (slices x F_KT rows of 128),
   biases [%rd6]; the outputs (sine or tanh) replace the activations */
static void f_layer(Buf *b, int slices, int sine, const char *tag) {
  em(b, "mul.wide.u32 %%rd7, %%r8, 16;\nadd.u64 %%rd7, %%rd6, %%rd7;\n"
        "ld.global.nc.v4.f32 {%%w0, %%w1, %%w2, %%w3}, [%%rd7];\n"
        "ld.global.nc.v4.f32 {%%w4, %%w5, %%w6, %%w7}, [%%rd7+256];\n");
  for (int i = 0; i < 64; i++) em(b, "mov.f32 %%c%d, %%w%d;\n", i, i % 8);
  /* slice 0 into buffer 0, slice 1 into the registers */
  em(b, "mul.wide.u32 %%rd8, %%r2, 16;\nadd.u64 %%rd8, %%rd5, %%rd8;\n");
  for (int m = 0; m < F_PF; m++)
    em(b, "ld.global.nc.v4.f32 {%%v%d, %%v%d, %%v%d, %%v%d}, [%%rd8+%d];\n",
       4 * m, 4 * m + 1, 4 * m + 2, 4 * m + 3, m * F_NTH * 16);
  for (int m = 0; m < F_PF; m++)
    em(b, "st.shared.v4.f32 [%%r14+%d], {%%v%d, %%v%d, %%v%d, %%v%d};\n",
       m * F_NTH * 16, 4 * m, 4 * m + 1, 4 * m + 2, 4 * m + 3);
  if (slices > 1) {
    em(b, "add.u64 %%rd8, %%rd8, %d;\n", F_KT * 512);
    for (int m = 0; m < F_PF; m++)
      em(b, "ld.global.nc.v4.f32 {%%v%d, %%v%d, %%v%d, %%v%d}, [%%rd8+%d];\n",
         4 * m, 4 * m + 1, 4 * m + 2, 4 * m + 3, m * F_NTH * 16);
  }
  em(b, "bar.sync 0;\nmov.u32 %%r15, 0;\nmov.u32 %%r16, 0;\nshl.b32 %%r17, %%r7, 4;\nadd.u32 %%r17, %%r17, %%r9;\n"
        "L%s:\nadd.u32 %%r19, %%r18, %%r16;\n", tag);
  /* Unrolled only F_UN rows deep: in a longer body the compiler moves so many
     loads ahead that the registers run out (measured on a GTX 1080 and a
     P102-100: 16 rows -24%, 8 rows -5%, 2 rows -6%). */
  em(b, "mov.u32 %%r25, 0;\nM%s:\n.pragma \"nounroll\";\n", tag);
  for (int kk = 0; kk < F_UN; kk++) {
    em(b, "ld.shared.v4.f32 {%%a0, %%a1, %%a2, %%a3}, [%%r17+%d];\n"
          "ld.shared.v4.f32 {%%a4, %%a5, %%a6, %%a7}, [%%r17+%d];\n"
          "ld.shared.v4.f32 {%%w0, %%w1, %%w2, %%w3}, [%%r19+%d];\n"
          "ld.shared.v4.f32 {%%w4, %%w5, %%w6, %%w7}, [%%r19+%d];\n",
       kk * F_TP * 4, kk * F_TP * 4 + F_TP * 2, kk * 512, kk * 512 + 256);
    for (int i = 0; i < 8; i++)
      for (int j = 0; j < 8; j++)
        em(b, "fma.rn.f32 %%c%d, %%a%d, %%w%d, %%c%d;\n", 8 * i + j, i, j, 8 * i + j);
  }
  /* next slice: store the one in the registers, load the one after it */
  em(b, "add.u32 %%r17, %%r17, %d;\nadd.u32 %%r19, %%r19, %d;\nadd.u32 %%r25, %%r25, 1;\n"
        "setp.lt.u32 %%p6, %%r25, %d;\n@%%p6 bra M%s;\n", F_UN * F_TP * 4, F_UN * 512, F_KT / F_UN, tag);
  em(b, "xor.b32 %%r16, %%r16, %d;\nadd.u32 %%r15, %%r15, 1;\n"
        "setp.lt.u32 %%p2, %%r15, %d;\n@!%%p2 bra S%s;\nadd.u32 %%r20, %%r14, %%r16;\n",
     F_KT * 512, slices, tag);
  for (int m = 0; m < F_PF; m++)
    em(b, "st.shared.v4.f32 [%%r20+%d], {%%v%d, %%v%d, %%v%d, %%v%d};\n",
       m * F_NTH * 16, 4 * m, 4 * m + 1, 4 * m + 2, 4 * m + 3);
  em(b, "add.u32 %%r21, %%r15, 1;\nsetp.lt.u32 %%p3, %%r21, %d;\n@%%p3 add.u64 %%rd8, %%rd8, %d;\n",
     slices, F_KT * 512);
  for (int m = 0; m < F_PF; m++)
    em(b, "@%%p3 ld.global.nc.v4.f32 {%%v%d, %%v%d, %%v%d, %%v%d}, [%%rd8+%d];\n",
       4 * m, 4 * m + 1, 4 * m + 2, 4 * m + 3, m * F_NTH * 16);
  em(b, "S%s:\nbar.sync 0;\n@%%p2 bra L%s;\n", tag, tag);
  /* the activation; column c = 4 tn + jj + 64 h is neuron n = (tn >> 1) + 8 h
     + 64 (tn & 1) + 16 jj, row n of the activations ([%r22] = row (tn >> 1)
     + 64 (tn & 1), this thread's first pixel) */
  for (int i = 0; i < 64; i++) {
    char c[8];
    sprintf(c, "%%c%d", i);
    if (sine) em(b, "sin.approx.ftz.f32 %s, %s;\n", c, c);
    else ftanh(b, c);
  }
  for (int j = 0; j < 8; j++)
    for (int ih = 0; ih < 2; ih++)
      em(b, "st.shared.v4.f32 [%%r22+%d], {%%c%d, %%c%d, %%c%d, %%c%d};\n",
         (8 * (j >> 2) + 16 * (j & 3)) * F_TP * 4 + ih * F_TP * 2,
         32 * ih + j, 32 * ih + 8 + j, 32 * ih + 16 + j, 32 * ih + 24 + j);
  em(b, "bar.sync 0;\n");
}

static void gen_step_f32(Buf *b) {
  char s1[16], s2[16];
  const int G = F_NTH / F_TP; /* threads per pixel while making the inputs */
  em(b, ".visible .entry ai_step(.param .u64 pin, .param .u64 pout, .param .u64 ppar, .param .u32 pp0,\n"
        "  .param .f32 pst, .param .f32 pct, .param .f32 pk)\n.maxntid %d, 1, 1\n.minnctapersm 2\n{\n"
        ".shared .align 16 .b8 sact[%d];\n.shared .align 16 .b8 swt[%d];\n"
        ".reg .pred %%p<8>;\n.reg .b32 %%r<40>;\n.reg .b64 %%rd<20>;\n.reg .f32 %%f<90>;\n"
        ".reg .f32 %%c<64>;\n.reg .f32 %%a<8>;\n.reg .f32 %%w<8>;\n.reg .f32 %%v<%d>;\n"
        "ld.param.u64 %%rd1, [pin];\ncvta.to.global.u64 %%rd1, %%rd1;\n"
        "ld.param.u64 %%rd2, [pout];\ncvta.to.global.u64 %%rd2, %%rd2;\n"
        "ld.param.u64 %%rd3, [ppar];\ncvta.to.global.u64 %%rd3, %%rd3;\n"
        "ld.param.u32 %%r1, [pp0];\nld.param.f32 %%f1, [pst];\nld.param.f32 %%f2, [pct];\nld.param.f32 %%f3, [pk];\n"
        "mov.u32 %%r2, %%tid.x;\nmov.u32 %%r3, %%ctaid.x;\n"
        "mul.lo.u32 %%r4, %%r3, %d;\nadd.u32 %%r4, %%r4, %%r1;\n"
        "rem.u32 %%r5, %%r2, %d;\ndiv.u32 %%r6, %%r2, %d;\n"
        "and.b32 %%r7, %%r2, 7;\nshr.u32 %%r8, %%r2, 3;\n"
        "mov.u32 %%r9, sact;\nmov.u32 %%r10, swt;\n"
        "shl.b32 %%r13, %%r5, 2;\nadd.u32 %%r13, %%r13, %%r9;\n"
        "shl.b32 %%r14, %%r2, 4;\nadd.u32 %%r14, %%r14, %%r10;\n"
        "shl.b32 %%r18, %%r8, 4;\nadd.u32 %%r18, %%r18, %%r10;\n"
        "shr.u32 %%r22, %%r8, 1;\nand.b32 %%r23, %%r8, 1;\nshl.b32 %%r23, %%r23, 6;\nadd.u32 %%r22, %%r22, %%r23;\n"
        "mul.lo.u32 %%r22, %%r22, %d;\nadd.u32 %%r22, %%r22, %%r9;\nshl.b32 %%r23, %%r7, 4;\nadd.u32 %%r22, %%r22, %%r23;\n"
        "add.u32 %%r11, %%r4, %%r5;\n",
     F_NTH, H * F_TP * 4, 2 * F_KT * 512, 4 * F_PF, F_TP, F_TP, F_TP, F_TP * 4);
  /* the inputs of pixel q = %r11 (x, y as in gen_step) into the rows of the
     activations; thread group g of G makes the Fourier features g 24 / G .. */
  em(b, "and.b32 %%r30, %%r11, 511;\ncvt.rn.f32.u32 %%f4, %%r30;\nfma.rn.f32 %%f4, %%f4, %s, %s;\n",
     fl(2.0f / GPU_AI_W, s1), fl(1.0f / GPU_AI_W - 1.0f, s2));
  em(b, "shr.u32 %%r30, %%r11, 9;\nand.b32 %%r30, %%r30, 511;\ncvt.rn.f32.u32 %%f5, %%r30;\nfma.rn.f32 %%f5, %%f5, %s, %s;\n",
     fl(2.0f / GPU_AI_H, s1), fl(1.0f / GPU_AI_H - 1.0f, s2));
  for (int g = 0; g < G; g++) {
    em(b, "FG%d:\nsetp.ne.u32 %%p1, %%r6, %d;\n@%%p1 bra FG%d;\n", g, g, g + 1);
    if (g == 0) {
      em(b, "st.shared.f32 [%%r13], %%f4;\nst.shared.f32 [%%r13+%d], %%f5;\n"
            "mul.f32 %%f6, %%f4, %%f4;\nfma.rn.f32 %%f6, %%f5, %%f5, %%f6;\nsqrt.approx.ftz.f32 %%f6, %%f6;\n"
            "st.shared.f32 [%%r13+%d], %%f6;\n"
            "mul.wide.u32 %%rd4, %%r11, 16;\nadd.u64 %%rd4, %%rd1, %%rd4;\n"
            "ld.global.nc.v4.f32 {%%f20, %%f21, %%f22, %%f23}, [%%rd4];\n",
         F_TP * 4, 2 * F_TP * 4);
      for (int i = 0; i < 3; i++)
        em(b, "fma.rn.f32 %%f24, %%f%d, %s, %s;\nst.shared.f32 [%%r13+%d], %%f24;\n",
           20 + i, fl(0.2f, s1), fl(-0.1f, s2), (3 + i) * F_TP * 4);
      em(b, "st.shared.f32 [%%r13+%d], %%f1;\nst.shared.f32 [%%r13+%d], %%f2;\n", 6 * F_TP * 4, 7 * F_TP * 4);
    }
    for (int i = 24 * g / G; i < 24 * (g + 1) / G; i++)
      em(b, "ld.global.nc.v4.f32 {%%f8, %%f9, %%f10, %%f11}, [%%rd3+%d];\n"
            "fma.rn.f32 %%f12, %%f9, %%f5, %%f10;\nfma.rn.f32 %%f12, %%f8, %%f4, %%f12;\n"
            "sin.approx.ftz.f32 %%f12, %%f12;\nst.shared.f32 [%%r13+%d], %%f12;\n",
         16 * i, (8 + i) * F_TP * 4);
    em(b, "bra.uni FEND;\n");
  }
  em(b, "FG%d:\nFEND:\nbar.sync 0;\n", G);

  /* layer 1: 32 -> 128, sine; 4 layers 128 -> 128, tanh */
  em(b, "add.u64 %%rd5, %%rd3, %d;\nadd.u64 %%rd6, %%rd3, %d;\n", O_W1 * 4, O_B1 * 4);
  f_layer(b, NFEAT / F_KT, 1, "1");
  em(b, "add.u64 %%rd9, %%rd3, %d;\nmov.u32 %%r24, 0;\nHL:\nmov.u64 %%rd5, %%rd9;\nadd.u64 %%rd6, %%rd9, %d;\n",
     O_WH * 4, H * H * 4);
  f_layer(b, H / F_KT, 0, "H");
  em(b, "add.u64 %%rd9, %%rd9, %d;\nadd.u32 %%r24, %%r24, 1;\nsetp.lt.u32 %%p4, %%r24, %d;\n@%%p4 bra HL;\n",
     LSZ * 4, GPU_AI_LAYERS);

  /* output: 128 -> 3, a thread per pixel */
  em(b, "setp.ge.u32 %%p5, %%r2, %d;\n@%%p5 bra FDONE;\n"
        "mov.f32 %%f30, 0f00000000;\nmov.f32 %%f31, 0f00000000;\nmov.f32 %%f32, 0f00000000;\n"
        "add.u64 %%rd10, %%rd3, %d;\n", F_TP, O_WO * 4);
  for (int j = 0; j < H; j++)
    em(b, "ld.shared.f32 %%f33, [%%r13+%d];\nld.global.nc.v4.f32 {%%f34, %%f35, %%f36, %%f37}, [%%rd10+%d];\n"
          "fma.rn.f32 %%f30, %%f33, %%f34, %%f30;\nfma.rn.f32 %%f31, %%f33, %%f35, %%f31;\n"
          "fma.rn.f32 %%f32, %%f33, %%f36, %%f32;\n", j * F_TP * 4, 16 * j);
  em(b, "mov.f32 %%f63, %%f30;\nmov.f32 %%f64, %%f31;\nmov.f32 %%f65, %%f32;\n");
  ftanh(b, "%f63");
  ftanh(b, "%f64");
  ftanh(b, "%f65");
  em(b, "mov.u32 %%r12, %%r11;\nmul.wide.u32 %%rd4, %%r11, 16;\nadd.u64 %%rd4, %%rd1, %%rd4;\n"
        "ld.global.nc.v4.f32 {%%f70, %%f71, %%f72, %%f73}, [%%rd4];\n");
  colour_out(b, O_PAL * 4);
  em(b, "FDONE:\nret;\n}\n");
}

static void gen_hash(Buf *b, const char *r) {
  em(b, "shr.u32 %%r30, %s, 16;\nxor.b32 %s, %s, %%r30;\nmul.lo.u32 %s, %s, 0x7FEB352D;\n"
        "shr.u32 %%r30, %s, 15;\nxor.b32 %s, %s, %%r30;\nmul.lo.u32 %s, %s, 0x846CA68B;\n"
        "shr.u32 %%r30, %s, 16;\nxor.b32 %s, %s, %%r30;\n",
     r, r, r, r, r, r, r, r, r, r, r, r, r);
}

static void gen_misc(Buf *b) {
  char s1[16], s2[16];
  /* ai_noise(x, hs): the starting noise, hs = hsh(seed of gpu_ai.c's u11) */
  em(b, ".visible .entry ai_noise(.param .u64 px, .param .u32 phs)\n{\n"
        ".reg .b32 %%r<40>;\n.reg .b64 %%rd<4>;\n.reg .f32 %%f<8>;\n"
        "ld.param.u64 %%rd1, [px];\ncvta.to.global.u64 %%rd1, %%rd1;\nld.param.u32 %%r1, [phs];\n"
        "mov.u32 %%r2, %%ctaid.x;\nmov.u32 %%r3, %%tid.x;\nmad.lo.u32 %%r4, %%r2, 256, %%r3;\n"
        "mul.lo.u32 %%r5, %%r4, 3;\n");
  for (int m = 0; m < 3; m++) {
    em(b, "add.u32 %%r6, %%r5, %d;\nmul.lo.u32 %%r6, %%r6, 0x9E3779B9;\nxor.b32 %%r6, %%r6, %%r1;\n", m);
    gen_hash(b, "%r6");
    em(b, "shr.u32 %%r6, %%r6, 8;\ncvt.rn.f32.u32 %%f%d, %%r6;\nmul.f32 %%f%d, %%f%d, %s;\n",
       m + 1, m + 1, m + 1, fl(1.0f / 16777216.0f, s1));
  }
  em(b, "mov.f32 %%f4, 0f00000000;\nmul.wide.u32 %%rd2, %%r4, 16;\nadd.u64 %%rd2, %%rd1, %%rd2;\n"
        "st.global.v4.f32 [%%rd2], {%%f1, %%f2, %%f3, %%f4};\nret;\n}\n");

  /* ai_view(xb, o, size, cols, first, count): pictures first .. first +
     count - 1 of a batch in a grid, bilinear, BGRA (as gpu_ai.c) */
  em(b, ".visible .entry ai_view(.param .u64 px, .param .u64 po, .param .u32 psize, .param .u32 pcols,\n"
        "  .param .u32 pfirst, .param .u32 pcount)\n{\n"
        ".reg .pred %%p<8>;\n.reg .b32 %%r<40>;\n.reg .b64 %%rd<12>;\n.reg .f32 %%f<60>;\n"
        "ld.param.u64 %%rd1, [px];\ncvta.to.global.u64 %%rd1, %%rd1;\n"
        "ld.param.u64 %%rd2, [po];\ncvta.to.global.u64 %%rd2, %%rd2;\n"
        "ld.param.u32 %%r1, [psize];\nld.param.u32 %%r2, [pcols];\n"
        "ld.param.u32 %%r13, [pfirst];\nld.param.u32 %%r14, [pcount];\n"
        "mov.u32 %%r3, %%ctaid.x;\nmov.u32 %%r4, %%tid.x;\nmad.lo.u32 %%r5, %%r3, 16, %%r4;\n"
        "mov.u32 %%r3, %%ctaid.y;\nmov.u32 %%r4, %%tid.y;\nmad.lo.u32 %%r6, %%r3, 16, %%r4;\n"
        "setp.ge.u32 %%p1, %%r5, %%r1;\nsetp.ge.u32 %%p2, %%r6, %%r1;\nor.pred %%p1, %%p1, %%p2;\n@%%p1 bra VDONE;\n"
        "mad.lo.u32 %%r11, %%r6, %%r1, %%r5;\nmul.wide.u32 %%rd4, %%r11, 4;\nadd.u64 %%rd4, %%rd2, %%rd4;\n"
        /* the cell: gap, cell, pitch; cx, lx, cy, ly, picture */
        "setp.gt.u32 %%p3, %%r2, 1;\nselp.b32 %%r15, %d, 0, %%p3;\n"
        "sub.u32 %%r16, %%r2, 1;\nmul.lo.u32 %%r16, %%r16, %%r15;\nsub.u32 %%r16, %%r1, %%r16;\n"
        "div.u32 %%r17, %%r16, %%r2;\nadd.u32 %%r18, %%r17, %%r15;\n"
        "div.u32 %%r23, %%r5, %%r18;\nmul.lo.u32 %%r24, %%r23, %%r18;\nsub.u32 %%r24, %%r5, %%r24;\n"
        "div.u32 %%r25, %%r6, %%r18;\nmul.lo.u32 %%r26, %%r25, %%r18;\nsub.u32 %%r26, %%r6, %%r26;\n"
        "mad.lo.u32 %%r27, %%r25, %%r2, %%r23;\n"
        "setp.ge.u32 %%p1, %%r24, %%r17;\nsetp.ge.u32 %%p2, %%r26, %%r17;\nor.pred %%p1, %%p1, %%p2;\n"
        "setp.ge.u32 %%p2, %%r23, %%r2;\nor.pred %%p1, %%p1, %%p2;\nsetp.ge.u32 %%p2, %%r25, %%r2;\nor.pred %%p1, %%p1, %%p2;\n"
        "setp.ge.u32 %%p2, %%r27, %%r14;\nor.pred %%p1, %%p1, %%p2;\n@%%p1 bra VBG;\n"
        "add.u32 %%r28, %%r13, %%r27;\nmul.wide.u32 %%rd5, %%r28, %d;\nadd.u64 %%rd1, %%rd1, %%rd5;\n",
     GPU_AI_GAP, GPU_AI_W * GPU_AI_H * 16);
  /* f1 = fx, f2 = fy (clamped), r7 x0, r8 x1, r9 y0, r10 y1, f3 ax, f4 ay */
  const char *k_l[2] = { "%r24", "%r26" };
  em(b, "cvt.rn.f32.u32 %%f10, %%r17;\n");
  for (int a = 0; a < 2; a++) {
    const float side = a ? (float)GPU_AI_H : (float)GPU_AI_W;
    em(b, "cvt.rn.f32.u32 %%f11, %s;\ndiv.rn.f32 %%f13, %s, %%f10;\nadd.f32 %%f11, %%f11, %s;\n",
       k_l[a], fl(side, s1), fl(0.5f, s2));
    em(b, "fma.rn.f32 %%f%d, %%f11, %%f13, %s;\n", 1 + a, fl(-0.5f, s1));
    em(b, "max.f32 %%f%d, %%f%d, 0f00000000;\nmin.f32 %%f%d, %%f%d, %s;\n", 1 + a, 1 + a, 1 + a, 1 + a, fl(side - 1.0f, s1));
    em(b, "cvt.rzi.s32.f32 %%r%d, %%f%d;\nadd.s32 %%r%d, %%r%d, 1;\nmin.s32 %%r%d, %%r%d, %d;\n",
       7 + 2 * a, 1 + a, 8 + 2 * a, 7 + 2 * a, 8 + 2 * a, 8 + 2 * a, (int)side - 1);
    em(b, "cvt.rn.f32.s32 %%f12, %%r%d;\nsub.f32 %%f%d, %%f%d, %%f12;\n", 7 + 2 * a, 3 + a, 1 + a);
  }
  /* the four pixels: (x0,y0) f20.., (x1,y0) f24.., (x0,y1) f28.., (x1,y1) f32.. */
  static const int k_xy[4][2] = { { 7, 9 }, { 8, 9 }, { 7, 10 }, { 8, 10 } };
  for (int k = 0; k < 4; k++)
    em(b, "mad.lo.u32 %%r11, %%r%d, %d, %%r%d;\nmul.wide.u32 %%rd3, %%r11, 16;\nadd.u64 %%rd3, %%rd1, %%rd3;\n"
          "ld.global.nc.v4.f32 {%%f%d, %%f%d, %%f%d, %%f%d}, [%%rd3];\n",
       k_xy[k][1], GPU_AI_W, k_xy[k][0], 20 + 4 * k, 21 + 4 * k, 22 + 4 * k, 23 + 4 * k);
  for (int ch = 0; ch < 3; ch++) {
    const int a = 20 + ch, bb = 24 + ch, c = 28 + ch, d = 32 + ch, o = 40 + ch;
    em(b, "sub.f32 %%f50, %%f%d, %%f%d;\nfma.rn.f32 %%f50, %%f50, %%f3, %%f%d;\n", bb, a, a);
    em(b, "sub.f32 %%f51, %%f%d, %%f%d;\nfma.rn.f32 %%f51, %%f51, %%f3, %%f%d;\n", d, c, c);
    em(b, "sub.f32 %%f52, %%f51, %%f50;\nfma.rn.f32 %%f%d, %%f52, %%f4, %%f50;\n", o);
    em(b, "max.f32 %%f%d, %%f%d, 0f00000000;\nmin.f32 %%f%d, %%f%d, 0f3F800000;\n", o, o, o, o);
    em(b, "fma.rn.f32 %%f%d, %%f%d, %s, %s;\ncvt.rzi.u32.f32 %%r%d, %%f%d;\n",
       o, o, fl(255.0f, s1), fl(0.5f, s2), 20 + ch, o);
  }
  em(b, "shl.b32 %%r21, %%r21, 8;\nshl.b32 %%r20, %%r20, 16;\nor.b32 %%r22, %%r22, %%r21;\nor.b32 %%r22, %%r22, %%r20;\n"
        "or.b32 %%r22, %%r22, 0xFF000000;\n"
        "st.global.u32 [%%rd4], %%r22;\nbra.uni VDONE;\n"
        "VBG:\nmov.u32 %%r22, 0xFF0B0C12;\nst.global.u32 [%%rd4], %%r22;\nVDONE:\nret;\n}\n");

  /* ai_cmp(a, b, res, n): res[0] = pixels that differ, res[1] = the first */
  em(b, ".visible .entry ai_cmp(.param .u64 pa, .param .u64 pb, .param .u64 pres, .param .u32 pn)\n{\n"
        ".reg .pred %%p<4>;\n.reg .b32 %%r<20>;\n.reg .b64 %%rd<8>;\n"
        "ld.param.u64 %%rd1, [pa];\ncvta.to.global.u64 %%rd1, %%rd1;\n"
        "ld.param.u64 %%rd2, [pb];\ncvta.to.global.u64 %%rd2, %%rd2;\n"
        "ld.param.u64 %%rd3, [pres];\ncvta.to.global.u64 %%rd3, %%rd3;\nld.param.u32 %%r1, [pn];\n"
        "mov.u32 %%r2, %%ctaid.x;\nmov.u32 %%r3, %%tid.x;\nmad.lo.u32 %%r4, %%r2, 256, %%r3;\n"
        "setp.ge.u32 %%p1, %%r4, %%r1;\n@%%p1 bra CDONE;\n"
        "mul.wide.u32 %%rd4, %%r4, 16;\nadd.u64 %%rd5, %%rd1, %%rd4;\nadd.u64 %%rd6, %%rd2, %%rd4;\n"
        "ld.global.v4.u32 {%%r5, %%r6, %%r7, %%r8}, [%%rd5];\n"
        "ld.global.v4.u32 {%%r9, %%r10, %%r11, %%r12}, [%%rd6];\n"
        "xor.b32 %%r5, %%r5, %%r9;\nxor.b32 %%r6, %%r6, %%r10;\nxor.b32 %%r7, %%r7, %%r11;\n"
        "or.b32 %%r5, %%r5, %%r6;\nor.b32 %%r5, %%r5, %%r7;\n"
        "setp.eq.u32 %%p2, %%r5, 0;\n@%%p2 bra CDONE;\n"
        "atom.global.add.u32 %%r13, [%%rd3], 1;\natom.global.min.u32 %%r13, [%%rd3+4], %%r4;\n"
        "CDONE:\nret;\n}\n");
}

/* sm: 80 = mma.m16n8k16, 75 = mma.m16n8k8, else FP32 */
static char *make_ptx(int sm) {
  Buf b = { (char *)malloc(1 << 17), 0, 1 << 17, 0 };
  if (!b.p) return NULL;
  if (sm >= 75) {
    em(&b, ".version 7.0\n.target %s\n.address_size 64\n\n", sm >= 80 ? "sm_80" : "sm_75");
    gen_step(&b, sm >= 80);
  } else {
    em(&b, ".version 6.0\n.target sm_50\n.address_size 64\n\n");
    gen_step_f32(&b);
  }
  gen_misc(&b);
  if (b.bad) { free(b.p); return NULL; }
  return b.p;
}


/* ---------- the engine ------------------------------------------------------ */

#define CMP_RING  4
#ifndef CU_FORCE_FP32
#define CU_FORCE_FP32 0 /* tests: the FP32 kernel on any GPU */
#endif
#define PIC_BYTES ((size_t)GPU_AI_W * GPU_AI_H * 16)

struct CuAi {
  CUdevice   dev;
  CUcontext  ctx;
  CUmodule   mod;
  CUfunction f_step, f_noise, f_view, f_cmp;
  CUstream   sa, sb;        /* the work; reads back                       */
  CUevent    hand;          /* hands work of sa over to sb                */
  CUdeviceptr par, x[3], view[2], cmp;
  int        max_batch;
  void      *stage[2];      /* parameters on their way to the GPU         */
  CUevent    stage_ev[2];
  int        stage_used[2], stage_i;
  void      *view_pin[2], *view_host[2];
  size_t     view_bytes[2];
  CUevent    view_ev[2];
  int        view_busy[2];
  uint32_t  *cmp_pin;       /* CMP_RING x 2 words                         */
  CUevent    cmp_ev[CMP_RING];
  int        cmp_busy[CMP_RING], cmp_tag[CMP_RING], cmp_next;
  CUevent    marks[CU_AI_MARKS];
  int        mark_set[CU_AI_MARKS];
  int        err;
  int        sm;            /* make_ptx's sm: 80, 75 or 0 (FP32)           */
  int        tensor;
  size_t     par_bytes;     /* parameters of a picture                    */
};

static int ck(CuAi *a, CUresult r) {
  if (r != CUDA_SUCCESS && !a->err) a->err = r;
  return r == CUDA_SUCCESS;
}

const char *cu_ai_units(const CuAi *a) { return a->tensor ? "tensor cores" : a->sm ? "FP16" : "FP32"; }
int cu_ai_error(const CuAi *a) { return a->err; }

void cu_ai_close(CuAi *a) {
  if (!a) return;
  if (a->ctx) {
    g_cu.CtxSetCurrent(a->ctx);
    if (a->sa) g_cu.StreamSynchronize(a->sa);
    if (a->sb) g_cu.StreamSynchronize(a->sb);
    for (int i = 0; i < CU_AI_MARKS; i++) if (a->marks[i]) g_cu.EventDestroy(a->marks[i]);
    for (int i = 0; i < CMP_RING; i++) if (a->cmp_ev[i]) g_cu.EventDestroy(a->cmp_ev[i]);
    for (int i = 0; i < 2; i++) {
      if (a->view_ev[i]) g_cu.EventDestroy(a->view_ev[i]);
      if (a->stage_ev[i]) g_cu.EventDestroy(a->stage_ev[i]);
      if (a->view_pin[i]) g_cu.MemFreeHost(a->view_pin[i]);
      if (a->stage[i]) g_cu.MemFreeHost(a->stage[i]);
      if (a->view[i]) g_cu.MemFree(a->view[i]);
    }
    if (a->hand) g_cu.EventDestroy(a->hand);
    if (a->cmp_pin) g_cu.MemFreeHost(a->cmp_pin);
    if (a->cmp) g_cu.MemFree(a->cmp);
    for (int i = 0; i < 3; i++) if (a->x[i]) g_cu.MemFree(a->x[i]);
    if (a->par) g_cu.MemFree(a->par);
    if (a->sb) g_cu.StreamDestroy(a->sb);
    if (a->sa) g_cu.StreamDestroy(a->sa);
    if (a->mod) g_cu.ModuleUnload(a->mod);
    g_cu.CtxSetCurrent(NULL);
    g_cu.DevicePrimaryCtxRelease(a->dev);
  }
  free(a);
}

static int contains(const char *s, const char *what) { return strstr(s, what) != NULL; }

/* the CUDA device of d: same PCI bus and slot, else the same name */
static int find_device(const GpuClDevice *d, CUdevice *out) {
  int n = 0;
  if (g_cu.DeviceGetCount(&n) != CUDA_SUCCESS) return 0;
  for (int i = 0; i < n; i++) {
    CUdevice dv;
    if (g_cu.DeviceGet(&dv, i) != CUDA_SUCCESS) continue;
    int bus = -1, slot = -1;
    char name[128] = "";
    g_cu.DeviceGetAttribute(&bus, ATTR_PCI_BUS_ID, dv);
    g_cu.DeviceGetAttribute(&slot, ATTR_PCI_DEVICE_ID, dv);
    g_cu.DeviceGetName(name, sizeof(name), dv);
    if (d->has_pci ? (bus == d->pci_bus && (d->pci_dev < 0 || slot == d->pci_dev))
                   : strcmp(name, d->name) == 0) {
      *out = dv;
      return 1;
    }
  }
  return 0;
}

CuAi *cu_ai_open(const GpuClDevice *d, int max_batch, int max_view, char *why, size_t why_n) {
  why[0] = '\0';
  if (!d || d->vendor_id != 0x10DE) { snprintf(why, why_n, "not an NVIDIA GPU"); return NULL; }
  if (!load_cuda(why, why_n)) return NULL;
  CuAi *a = (CuAi *)calloc(1, sizeof(CuAi));
  if (!a) return NULL;
  if (!find_device(d, &a->dev)) {
    snprintf(why, why_n, "the GPU is not among the CUDA devices");
    free(a);
    return NULL;
  }
  int major = 0, minor = 0;
  char name[128] = "";
  g_cu.DeviceGetAttribute(&major, ATTR_CC_MAJOR, a->dev);
  g_cu.DeviceGetAttribute(&minor, ATTR_CC_MINOR, a->dev);
  g_cu.DeviceGetName(name, sizeof(name), a->dev);
  const int cc = major * 10 + minor;
  if (cc < 50) {
    snprintf(why, why_n, "compute capability %d.%d is too old", major, minor);
    free(a);
    return NULL;
  }
  /* FP16 matrix instructions from Turing on; Turing chips without tensor
     cores (GTX 16, MX, Quadro T400 .. T2000) run them on their FP16 units */
  a->sm = CU_FORCE_FP32 || cc < 75 ? 0 : cc >= 80 ? 80 : 75;
  a->par_bytes = a->sm ? PAR_BYTES : F_PAR_BYTES;
  a->tensor = a->sm && (!(cc == 75 && (contains(name, "GTX") || contains(name, " MX") || contains(name, " T4") ||
                             contains(name, " T5") || contains(name, " T6") || contains(name, " T1") ||
                             contains(name, " T2"))) || contains(name, "Tesla T4"));

  if (g_cu.DevicePrimaryCtxRetain(&a->ctx, a->dev) != CUDA_SUCCESS) {
    snprintf(why, why_n, "CUDA context failed");
    free(a);
    return NULL;
  }
  ck(a, g_cu.CtxSetCurrent(a->ctx));
  char *ptx = make_ptx(a->sm);
  if (!ptx) { snprintf(why, why_n, "out of memory"); cu_ai_close(a); return NULL; }
  char log[1024] = "";
  int opt[2] = { JIT_ERROR_LOG_BUFFER, JIT_ERROR_LOG_SIZE };
  void *val[2] = { log, (void *)(uintptr_t)sizeof(log) };
  const CUresult r = g_cu.ModuleLoadDataEx(&a->mod, ptx, 2, opt, val);
  free(ptx);
  if (r != CUDA_SUCCESS) {
    for (char *p = log; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
    snprintf(why, why_n, "kernels not accepted (%d): %.80s", (int)r, log);
    a->mod = NULL;
    cu_ai_close(a);
    return NULL;
  }
  ck(a, g_cu.ModuleGetFunction(&a->f_step, a->mod, "ai_step"));
  ck(a, g_cu.ModuleGetFunction(&a->f_noise, a->mod, "ai_noise"));
  ck(a, g_cu.ModuleGetFunction(&a->f_view, a->mod, "ai_view"));
  ck(a, g_cu.ModuleGetFunction(&a->f_cmp, a->mod, "ai_cmp"));
  ck(a, g_cu.StreamCreate(&a->sa, STREAM_NON_BLOCKING));
  ck(a, g_cu.StreamCreate(&a->sb, STREAM_NON_BLOCKING));
  ck(a, g_cu.EventCreate(&a->hand, EVENT_DISABLE_TIMING));
  a->max_batch = max_batch < 1 ? 1 : max_batch;
  const size_t vmax = (size_t)max_view * (size_t)max_view * 4;
  ck(a, g_cu.MemAlloc(&a->par, a->par_bytes * (size_t)a->max_batch));
  for (int i = 0; i < 3; i++) ck(a, g_cu.MemAlloc(&a->x[i], PIC_BYTES * (size_t)a->max_batch));
  ck(a, g_cu.MemAlloc(&a->cmp, CMP_RING * 8));
  ck(a, g_cu.MemAllocHost((void **)&a->cmp_pin, CMP_RING * 8));
  for (int i = 0; i < 2; i++) {
    ck(a, g_cu.MemAlloc(&a->view[i], vmax));
    ck(a, g_cu.MemAllocHost(&a->view_pin[i], vmax));
    ck(a, g_cu.MemAllocHost(&a->stage[i], a->par_bytes * (size_t)a->max_batch));
    ck(a, g_cu.EventCreate(&a->view_ev[i], EVENT_DISABLE_TIMING));
    ck(a, g_cu.EventCreate(&a->stage_ev[i], EVENT_DISABLE_TIMING));
  }
  for (int i = 0; i < CMP_RING; i++) ck(a, g_cu.EventCreate(&a->cmp_ev[i], EVENT_DISABLE_TIMING));
  for (int i = 0; i < CU_AI_MARKS; i++) ck(a, g_cu.EventCreate(&a->marks[i], EVENT_DISABLE_TIMING));
  if (a->err) {
    snprintf(why, why_n, "CUDA set-up failed (%d)", a->err);
    cu_ai_close(a);
    return NULL;
  }
  return a;
}

static void launch(CuAi *a, CUfunction f, unsigned gx, unsigned gy, unsigned bx, unsigned by, void **args) {
  ck(a, g_cu.LaunchKernel(f, gx, gy, 1, bx, by, 1, 0, a->sa, args, NULL));
}

void cu_ai_new_batch(CuAi *a, int x, unsigned first, int n) {
  if (a->err) return;
  const int s = a->stage_i;
  a->stage_i ^= 1;
  if (a->stage_used[s]) ck(a, g_cu.EventSynchronize(a->stage_ev[s]));
  for (int p = 0; p < n; p++) {
    uint8_t *out = (uint8_t *)a->stage[s] + a->par_bytes * (size_t)p;
    const uint32_t seed = 0x5EED0000u + first + (unsigned)p;
    if (a->sm) make_params(out, seed);
    else for (uint32_t i = 0; i < GPU_AI_PARAMS; i++) ((float *)out)[i] = param(i, seed);
  }
  ck(a, g_cu.MemcpyHtoDAsync(a->par, a->stage[s], a->par_bytes * (size_t)n, a->sa));
  ck(a, g_cu.EventRecord(a->stage_ev[s], a->sa));
  a->stage_used[s] = 1;
  for (int p = 0; p < n; p++) {
    /* gpu_ai.c: u11(i, hsh(seed * 0x9E3779B9 + 0x51ED270B)) hashes its seed once more */
    const uint32_t seed = 0x5EED0000u + first + (unsigned)p;
    uint32_t hs = hsh(hsh(seed * 0x9E3779B9u + 0x51ED270Bu));
    CUdeviceptr xp = a->x[x] + PIC_BYTES * (size_t)p;
    void *args[] = { &xp, &hs };
    launch(a, a->f_noise, GPU_AI_W * GPU_AI_H / 256, 1, 256, 1, args);
  }
}

#define STEP_BLOCK_PX 64 /* 4 warps of 16 pixels */

void cu_ai_step(CuAi *a, int in, int out, int s, int n) {
  if (a->err) return;
  float ts = gpu_ai_time(s), k = gpu_ai_mix(s);
  float st = (float)sin((double)ts), ct = (float)cos((double)ts);
  unsigned p0 = 0;
  for (int p = 0; p < n; p++) {
    CUdeviceptr xi = a->x[in] + PIC_BYTES * (size_t)p, xo = a->x[out] + PIC_BYTES * (size_t)p;
    CUdeviceptr pp = a->par + a->par_bytes * (size_t)p;
    void *args[] = { &xi, &xo, &pp, &p0, &st, &ct, &k };
    if (a->sm) launch(a, a->f_step, GPU_AI_W * GPU_AI_H / STEP_BLOCK_PX, 1, 128, 1, args);
    else launch(a, a->f_step, GPU_AI_W * GPU_AI_H / F_TP, 1, F_NTH, 1, args);
  }
  g_cu.StreamQuery(a->sa); /* hands the batch to the GPU (WDDM) */
}

int cu_ai_compare(CuAi *a, int x, int n, int tag) {
  if (a->err) return 0;
  const int i = a->cmp_next;
  if (a->cmp_busy[i]) return 0;
  a->cmp_next = (i + 1) % CMP_RING;
  CUdeviceptr res = a->cmp + (CUdeviceptr)i * 8;
  ck(a, g_cu.MemsetD32Async(res, 0u, 1, a->sa));
  ck(a, g_cu.MemsetD32Async(res + 4, 0xFFFFFFFFu, 1, a->sa));
  unsigned cnt = (unsigned)n * GPU_AI_W * GPU_AI_H;
  void *args[] = { &a->x[x], &a->x[CU_AI_V], &res, &cnt };
  launch(a, a->f_cmp, cnt / 256, 1, 256, 1, args);
  ck(a, g_cu.EventRecord(a->hand, a->sa));
  ck(a, g_cu.StreamWaitEvent(a->sb, a->hand, 0));
  ck(a, g_cu.MemcpyDtoHAsync(a->cmp_pin + i * 2, res, 8, a->sb));
  ck(a, g_cu.EventRecord(a->cmp_ev[i], a->sb));
  a->cmp_busy[i] = 1;
  a->cmp_tag[i] = tag;
  return 1;
}

int cu_ai_compared(CuAi *a, int *tag, unsigned *bad, unsigned *first) {
  for (int i = 0; i < CMP_RING; i++) {
    if (!a->cmp_busy[i]) continue;
    const CUresult r = g_cu.EventQuery(a->cmp_ev[i]);
    if (r == CUDA_ERROR_NOT_READY) continue;
    a->cmp_busy[i] = 0;
    if (!ck(a, r)) return 0;
    *tag = a->cmp_tag[i];
    *bad = a->cmp_pin[i * 2];
    *first = a->cmp_pin[i * 2 + 1];
    return 1;
  }
  return 0;
}

int cu_ai_compare_pending(const CuAi *a) {
  int n = 0;
  for (int i = 0; i < CMP_RING; i++) n += a->cmp_busy[i];
  return n;
}

void cu_ai_view(CuAi *a, int slot, int x, int size, int cols, int first, int count, void *host) {
  if (a->err || a->view_busy[slot]) return;
  unsigned sz = (unsigned)size, c = (unsigned)cols, f = (unsigned)first, k = (unsigned)count;
  void *args[] = { &a->x[x], &a->view[slot], &sz, &c, &f, &k };
  launch(a, a->f_view, (sz + 15) / 16, (sz + 15) / 16, 16, 16, args);
  ck(a, g_cu.EventRecord(a->hand, a->sa));
  ck(a, g_cu.StreamWaitEvent(a->sb, a->hand, 0));
  a->view_bytes[slot] = (size_t)sz * sz * 4;
  ck(a, g_cu.MemcpyDtoHAsync(a->view_pin[slot], a->view[slot], a->view_bytes[slot], a->sb));
  ck(a, g_cu.EventRecord(a->view_ev[slot], a->sb));
  g_cu.StreamQuery(a->sb);
  a->view_host[slot] = host;
  a->view_busy[slot] = 1;
}

int cu_ai_view_busy(CuAi *a, int slot) {
  if (!a->view_busy[slot]) return 0;
  const CUresult r = g_cu.EventQuery(a->view_ev[slot]);
  if (r == CUDA_ERROR_NOT_READY) return 1;
  a->view_busy[slot] = 0;
  if (ck(a, r)) memcpy(a->view_host[slot], a->view_pin[slot], a->view_bytes[slot]);
  return 0;
}

void cu_ai_mark(CuAi *a, int m) {
  if (a->err) return;
  ck(a, g_cu.EventRecord(a->marks[m], a->sa));
  a->mark_set[m] = 1;
}

int cu_ai_mark_busy(CuAi *a, int m) {
  if (!a->mark_set[m]) return 0;
  const CUresult r = g_cu.EventQuery(a->marks[m]);
  if (r == CUDA_ERROR_NOT_READY) return 1;
  a->mark_set[m] = 0;
  ck(a, r);
  return 0;
}
