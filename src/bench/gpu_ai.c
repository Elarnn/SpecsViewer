/* "AI image" part of the GPU benchmark, see gpu_ai.h. */

#include "gpu_ai.h"

#include <math.h>

#define STR_(x) #x
#define STR(x)  STR_(x)

/* The network, per pixel:
     inputs (32): x, y, radius, the current picture's colour (3), the time
       as sin / cos (2), 24 random Fourier features sin(bx x + by y + phase);
     layer 1: 32 -> 128, sine;
     4 layers: 128 -> 128, tanh;
     output: 128 -> 3: tone, light and saturation of a colour from a palette
       = the colour the picture moves to.
   Pixels are processed in tiles of AI_TP: the activations of a tile live in
   local memory (128 rows of AI_TP pixels). A work-item computes 4 pixels x
   NU neurons of a layer; the work-items of a warp share the neurons and
   differ in the pixels, so they all read the same weights (one broadcast
   read) and neighbouring activations (no bank conflicts). The weights pass
   through local memory in slices of KT inputs; the next slice is loaded
   while one is computed.

   Parameter buffer: Fourier features (24 x [bx, by, phase, 0]), then for
   each layer the weights [input][128] and the 128 biases, then the output
   weights [128][4] and the palette (offset, spread). Weight column
   c = 8 i + j of a layer belongs to neuron i + 16 j (the order of the
   first version of the kernel, kept so that the pictures stay the same;
   gpu_cuda.c uses it too). */
static const char k_src[] =
  "#define AI_W " STR(GPU_AI_W) "\n"
  "#define AI_H " STR(GPU_AI_H) "\n"
  "#define H " STR(GPU_AI_HIDDEN) "\n"
  "#define F " STR(GPU_AI_INPUTS) "\n"
  "#define NL " STR(GPU_AI_LAYERS) "\n"
  "#ifndef NU\n#define NU 16\n#endif\n"
  "#define KT 16\n"
  "#define LPG (AI_TP / 4)\n"          /* work-items sharing the neurons */
  "#define NT (LPG * H / NU)\n"
  "#define TPS (AI_TP + 8)\n"
  "#define WQ (KT * H / 4)\n"          /* float4 of a slice of weights   */
  "#define PF ((WQ + NT - 1) / NT)\n"
  /* fast activations (tanh = 1 - 2 / (e^2x + 1)) */
  "#define ASIN(x) native_sin(x)\n"
  "#define ATANH(x) (1.0 - 2.0 * native_recip(native_exp(2.0 * (x)) + 1.0))\n"
  "#define O_FB 0\n"
  "#define O_W1 96\n"
  "#define O_B1 (O_W1 + F * H)\n"
  "#define O_WH (O_B1 + H)\n"
  "#define LSZ (H * H + H)\n"
  "#define O_WO (O_WH + NL * LSZ)\n"
  "#define O_PAL (O_WO + H * 4)\n"
  "#define NPAR (O_PAL + 4)\n"
  "uint hsh(uint x) { x ^= x >> 16; x *= 0x7FEB352Du; x ^= x >> 15; x *= 0x846CA68Bu; x ^= x >> 16; return x; }\n"
  /* uniform -1 .. 1 */
  "float u11(uint i, uint seed) { return (float)(hsh(i * 0x9E3779B9u ^ hsh(seed)) >> 8) * (2.0 / 16777216.0) - 1.0; }\n"
  /* the network of a picture; hidden weights: uniform with gain 2 (sqrt(3 / 128) = 0.1531) */
  "__kernel void ai_params(__global float *P, uint seed) {\n"
  "  uint i = get_global_id(0);\n"
  "  if (i >= NPAR) return;\n"
  "  float u = u11(i, seed), v;\n"
  "  if (i < O_W1) { uint j = i & 3u; v = j == 2u ? (u + 1.0) * 3.14159265 : j == 3u ? 0.0 : u * 1.5; }\n"
  "  else if (i < O_B1) v = u * 3.0;\n"
  "  else if (i < O_WH) v = u * 1.5;\n"
  "  else if (i < O_WO) { uint r = (i - O_WH) % LSZ; v = r < H * H ? u * (2.0 * 0.1530931) : u * 0.3; }\n"
  "  else if (i < O_PAL) v = u * (1.5 * 0.1530931);\n"
  "  else v = 0.5 + 0.5 * u;\n"
  "  P[i] = v; }\n"
  /* the starting noise of a picture (launched with the offset of the
     picture in a batch) */
  "__kernel void ai_noise(__global float4 *x, uint seed, int n) {\n"
  "  int i = get_global_id(0);\n"
  "  if (i >= n) return;\n"
  "  uint s = hsh(seed * 0x9E3779B9u + 0x51ED270Bu), q = (uint)(i - (int)get_global_offset(0)) * 3u;\n"
  "  x[i] = (float4)(0.5 + 0.5 * u11(q, s), 0.5 + 0.5 * u11(q + 1u, s), 0.5 + 0.5 * u11(q + 2u, s), 0.0); }\n"
  /* one layer on the tile in act (K inputs -> H outputs, in place); wt: KT
     rows of weights */
  "void dense(__local float *act, __local float *wt, __global const float *W, __global const float *b,\n"
  "           int K, int sine, int lid) {\n"
  "  const int tp = lid % LPG, tn = lid / LPG;\n"
  "  __local const float *ap = act + tp * 4;\n"
  "  __local const float *wq = wt + tn * NU;\n"
  "  float4 c[NU];\n"
  "  #pragma unroll\n"
  "  for (int j = 0; j < NU; j++) c[j] = (float4)(b[tn * NU + j]);\n"
  "  float4 pf[PF];\n"
  "  #pragma unroll\n"
  "  for (int i = 0; i < PF; i++) { const int j = lid + i * NT; if (j < WQ) pf[i] = vload4(j, W); }\n"
  "  for (int k0 = 0; k0 < K; k0 += KT) {\n"
  "    barrier(CLK_LOCAL_MEM_FENCE);\n"
  "    #pragma unroll\n"
  "    for (int i = 0; i < PF; i++) { const int j = lid + i * NT; if (j < WQ) vstore4(pf[i], j, wt); }\n"
  "    barrier(CLK_LOCAL_MEM_FENCE);\n"
  "    if (k0 + KT < K) {\n"
  "      #pragma unroll\n"
  "      for (int i = 0; i < PF; i++) { const int j = lid + i * NT; if (j < WQ) pf[i] = vload4(j, W + (k0 + KT) * H); } }\n"
  "    #pragma unroll\n"
  "    for (int kk = 0; kk < KT; kk++) {\n"
  "      const float4 a = vload4(0, ap + (k0 + kk) * TPS);\n"
  "      #pragma unroll\n"
  "      for (int j = 0; j < NU; j += 4) {\n"
  "        const float4 w = vload4(0, wq + kk * H + j);\n"
  "        c[j] = mad(a, (float4)(w.x), c[j]); c[j + 1] = mad(a, (float4)(w.y), c[j + 1]);\n"
  "        c[j + 2] = mad(a, (float4)(w.z), c[j + 2]); c[j + 3] = mad(a, (float4)(w.w), c[j + 3]); } } }\n"
  "  barrier(CLK_LOCAL_MEM_FENCE);\n"
  "  #pragma unroll\n"
  "  for (int j = 0; j < NU; j++) {\n"
  "    const int col = tn * NU + j, n = (col >> 3) + 16 * (col & 7);\n"
  "    vstore4(sine ? ASIN(c[j]) : ATANH(c[j]), 0, act + n * TPS + tp * 4); }\n"
  "  barrier(CLK_LOCAL_MEM_FENCE); }\n"
  /* one step for the pixels [p0, p0 + groups * AI_TP) of n: xout = xin moved
     by k towards the network's output; ts = the time input */
  "__kernel __attribute__((reqd_work_group_size(NT, 1, 1)))\n"
  "void ai_step(__global const float4 *xin, __global float4 *xout, __global const float *P,\n"
  "             int p0, int n, float ts, float k) {\n"
  "  __local float act[H * TPS];\n"
  "  __local float wt[KT * H];\n"
  "  __local float outc[3 * AI_TP];\n"
  "  const int lid = get_local_id(0), base = p0 + get_group_id(0) * AI_TP;\n"
  "  const float st = sin(ts), ct = cos(ts);\n"
  "  for (int i = lid; i < F * AI_TP; i += NT) {\n"
  "    const int f = i / AI_TP, p = i - f * AI_TP, q = min(base + p, n - 1);\n"
  "    const float x = ((float)(q % AI_W) + 0.5) * (2.0 / AI_W) - 1.0;\n"
  "    const float y = ((float)((q / AI_W) % AI_H) + 0.5) * (2.0 / AI_H) - 1.0;\n"
  "    float v;\n"
  "    if (f == 0) v = x;\n"
  "    else if (f == 1) v = y;\n"
  "    else if (f == 2) v = sqrt(x * x + y * y);\n"
  "    else if (f < 6) { const float4 c = xin[q]; v = ((f == 3 ? c.x : f == 4 ? c.y : c.z) * 2.0 - 1.0) * 0.1; }\n"
  "    else if (f == 6) v = st;\n"
  "    else if (f == 7) v = ct;\n"
  "    else { __global const float *fb = P + O_FB + (f - 8) * 4; v = sin(fb[0] * x + fb[1] * y + fb[2]); }\n"
  "    act[f * TPS + p] = v; }\n"
  "  dense(act, wt, P + O_W1, P + O_B1, F, 1, lid);\n"
  "  for (int l = 0; l < NL; l++) dense(act, wt, P + O_WH + l * LSZ, P + O_WH + l * LSZ + H * H, H, 0, lid);\n"
  /* output layer: its weights through local memory */
  "  for (int i = lid; i < H * 4; i += NT) wt[i] = P[O_WO + i];\n"
  "  barrier(CLK_LOCAL_MEM_FENCE);\n"
  "  for (int i = lid; i < 3 * AI_TP; i += NT) {\n"
  "    const int p = i % AI_TP, c = i / AI_TP;\n"
  "    float o = 0.0;\n"
  "    for (int j = 0; j < H; j++) o = mad(act[j * TPS + p], wt[j * 4 + c], o);\n"
  "    outc[i] = tanh(o); }\n"
  "  barrier(CLK_LOCAL_MEM_FENCE);\n"
  "  for (int p = lid; p < AI_TP; p += NT) {\n"
  "    const int q = base + p;\n"
  "    if (q >= n) break;\n"
  "    const float o0 = outc[p], o1 = outc[AI_TP + p], o2 = outc[2 * AI_TP + p];\n"
  "    const float3 pal = 0.5 + 0.5 * cos(6.2831853 * (0.5 + 0.5 * o0 + (float3)(0.0, 0.3, 0.6) * P[O_PAL + 1] + P[O_PAL]));\n"
  "    const float lum = 0.5 + 0.5 * o1;\n"
  "    const float3 col = mix((float3)(lum), pal * (0.3 + 0.7 * lum), 0.75 + 0.25 * o2);\n"
  "    const float4 c = xin[q];\n"
  "    xout[q] = c + ((float4)(col, 0.0) - c) * k; } }\n"
  /* pictures first .. first + count - 1 of a batch as BGRA in a grid of
     cols x cols cells, size x size in all, each picture scaled (bilinear) */
  "__kernel void ai_view(__global const float4 *xb, __global uchar4 *o, int size, int cols, int first, int count) {\n"
  "  const int i = get_global_id(0), j = get_global_id(1);\n"
  "  if (i >= size || j >= size) return;\n"
  "  const int gap = cols > 1 ? " STR(GPU_AI_GAP) " : 0, cell = (size - gap * (cols - 1)) / cols, pitch = cell + gap;\n"
  "  const int cx = i / pitch, cy = j / pitch, lx = i - cx * pitch, ly = j - cy * pitch, pic = cy * cols + cx;\n"
  "  if (lx >= cell || ly >= cell || cx >= cols || cy >= cols || pic >= count) {\n"
  "    o[j * size + i] = (uchar4)(18, 12, 11, 255); return; }\n"
  "  __global const float4 *x = xb + (size_t)(first + pic) * (AI_W * AI_H);\n"
  "  const float fx = clamp(((float)lx + 0.5) * AI_W / (float)cell - 0.5, 0.0, AI_W - 1.0);\n"
  "  const float fy = clamp(((float)ly + 0.5) * AI_H / (float)cell - 0.5, 0.0, AI_H - 1.0);\n"
  "  const int x0 = (int)fx, y0 = (int)fy, x1 = min(x0 + 1, AI_W - 1), y1 = min(y0 + 1, AI_H - 1);\n"
  "  const float ax = fx - (float)x0, ay = fy - (float)y0;\n"
  "  float4 c = mix(mix(x[y0 * AI_W + x0], x[y0 * AI_W + x1], ax), mix(x[y1 * AI_W + x0], x[y1 * AI_W + x1], ax), ay);\n"
  "  c = clamp(c, 0.0, 1.0);\n"
  "  o[j * size + i] = (uchar4)((uchar)(c.z * 255.0 + 0.5), (uchar)(c.y * 255.0 + 0.5), (uchar)(c.x * 255.0 + 0.5), (uchar)255); }\n"
  /* two results of the same step must be identical: res[0] = pixels that
     differ, res[1] = the first one */
  "__kernel void ai_cmp(__global const uint4 *a, __global const uint4 *b, __global uint *res, int n) {\n"
  "  int i = get_global_id(0);\n"
  "  if (i >= n) return;\n"
  "  uint4 x = a[i], y = b[i];\n"
  "  if (x.x != y.x || x.y != y.y || x.z != y.z) { atomic_add(&res[0], 1u); atomic_min(&res[1], (uint)i); } }\n";

const char *gpu_ai_source(size_t *len) {
  if (len) *len = sizeof(k_src) - 1;
  return k_src;
}

int gpu_ai_group(int tp, int nu) { return tp / 4 * GPU_AI_HIDDEN / nu; }

double gpu_ai_flops_per_step(void) {
  const double per_px = 2.0 * (GPU_AI_INPUTS * GPU_AI_HIDDEN +
                               GPU_AI_LAYERS * GPU_AI_HIDDEN * GPU_AI_HIDDEN + GPU_AI_HIDDEN * 3);
  return per_px * GPU_AI_W * GPU_AI_H;
}

/* signal level after s steps: 0 (noise) .. 1 (finished), slow at both ends */
static double level(int s) {
  const double a = sin(1.5707963267948966 * (double)s / GPU_AI_STEPS);
  return a * a;
}

float gpu_ai_mix(int s) {
  if (s >= GPU_AI_STEPS - 1) return 1.0f;
  const double a0 = level(s), a1 = level(s + 1);
  return (float)((a1 - a0) / (1.0 - a0));
}

float gpu_ai_time(int s) { return 2.0f * (float)s / GPU_AI_STEPS; }

int gpu_ai_cols(int n) { return n <= 1 ? 1 : n <= 4 ? 2 : 4; }

int gpu_ai_batch(double rate) {
  for (int b = GPU_AI_BATCH_MAX; b > 1; b /= 4)
    if (GPU_AI_STEPS * b <= 2.5 * rate) return b;
  return 1;
}
