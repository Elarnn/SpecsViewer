/* GPU stress test / benchmark, see gpu_stress.h.

   Frame loop (engine thread, owns the window and the OpenCL context):
     1. throttle: wait for the frame two frames back (marker events), so the
        CPU never queues more than two frames and FPS = GPU throughput;
     2. compute the scene into a device buffer in horizontal strips, each its
        own short kernel launch (no driver timeout on slow GPUs);
     3. a core check every CHECK_EVERY frames, a VRAM fill or verify pass on
        one chunk per frame (VRAM mode); their results are read back on the
        second queue and looked at once they are there, without stalling;
     4. up to PREVIEW_HZ times a second: the frame scaled down to the window
        on the GPU, read back on the second queue while the next frames are
        computed, then drawn with GDI together with the statistics. The copy
        never holds up the work, so a card on a narrow PCIe link (mining
        boards) is measured at its own speed.
   Benchmark: the scene part, then the AI part (ai_part) with the same
   throttling, checks and preview, one network step of a batch of pictures
   per "frame", on CUDA (gpu_cuda.h) or on OpenCL. */

#define COBJMACROS
#include "gpu_stress.h"
#include "gpu_ai.h"
#include "gpu_cl.h"
#include "gpu_cuda.h"

#include <dxgi1_4.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/* ---------- parameters ---------------------------------------------------- */

#define SCENE_STRIPS     4
#define CHECK_THREADS    65536          /* values per core check            */
#define CHECK_SEEDS      4              /* distinct check workloads         */
#define CHECK_EVERY      4              /* frames between core checks       */
#define VRAM_CHUNK_BYTES (256u << 20)
#define VRAM_MAX_CHUNKS  64
#define VRAM_SHARE       0.70           /* of the dedicated memory budget   */
#define VRAM_GROUPS      1024           /* 256 work-items each              */
#define READBACK_RING    4
#define FRAME_RING       3
#define PREVIEW_HZ       30.0
#define HUD_W            720            /* statistics panel, px */
#define HUD_H            112
#define AI_STRIPS        4              /* kernel launches per network step */
#define AI_VERIFY_EVERY  16             /* steps between repeated steps     */
#define AI_RING          4              /* AI steps in flight + 1           */
#define FIN_RING         5              /* finished pictures kept for display */
#define FIN_SHOWN        4
#define PREVIEW_MAX      1440           /* largest AI picture in the window */

static const int k_res_w[GPUS_RES_COUNT] = { 1280, 1920, 2560, 3840 };
static const int k_res_h[GPUS_RES_COUNT] = {  720, 1080, 1440, 2160 };
static const char *k_res_name[GPUS_RES_COUNT] = {
  "1280 x 720", "1920 x 1080", "2560 x 1440", "3840 x 2160"
};
static const char *k_mode_name[GPUS_MODE_COUNT] = { "Shader", "Shader + VRAM" };
static const char *k_mode_desc[GPUS_MODE_COUNT] = {
  "Full load on the GPU core; calculations are checked between frames.",
  "Core load plus most of the video memory filled and verified."
};

const char *gpu_stress_mode_name(int m) { return (m >= 0 && m < GPUS_MODE_COUNT) ? k_mode_name[m] : ""; }
const char *gpu_stress_mode_description(int m) { return (m >= 0 && m < GPUS_MODE_COUNT) ? k_mode_desc[m] : ""; }
const char *gpu_stress_res_name(int r) { return (r >= 0 && r < GPUS_RES_COUNT) ? k_res_name[r] : ""; }

/* ---------- kernels ------------------------------------------------------- */

/* Built with -cl-single-precision-constant: plain literals are floats. */
#define CL_BUILD_OPTIONS "-cl-fast-relaxed-math -cl-mad-enable -cl-single-precision-constant"

/* Ray-traced scene, two rays per pixel (anti-aliased): an oval Moebius strip
   with a cellular, iridescent shell (domed cells, thin-film colours that
   shift with the view angle) in a bright empty space, lit by a wide sunbeam
   from above that circles around it (light and shadows from every side).
     - glossy reflections of the floor and the sky, sun glints;
     - soft shadows of the strip on the floor;
     - the beam is a volume: 40 samples of dusty air per ray inside the beam,
       each with its own shadow ray, plus dust motes floating in the light.
   tm: time, L: direction to the sun (both the same for the whole frame). */
static const char k_cl_src[] =
  "#define R0 1.2\n"
  "#define HW 0.55\n"
  "#define SX 1.4\n"
  "#define FLOOR_Y -1.45\n"
  "#define BOUND 2.55\n"
  "#define SUN ((float3)(1.0, 0.88, 0.7) * 3.0)\n"
  "#define KEY ((float3)(0.62, 0.62, 0.66))\n"
  "#define KDIR ((float3)(0.48, 0.62, 0.62))\n"
  "#define B0 ((float3)(0.0, 0.0, 0.0))\n"
  "#define SAT(x) clamp((x), 0.0, 1.0)\n"
  "float fr(float x) { return x - floor(x); }\n"
  "float2 fr2(float2 x) { return x - floor(x); }\n"
  "float3 fr3(float3 x) { return x - floor(x); }\n"
  "float3 refl(float3 i, float3 n) { return i - 2.0 * dot(n, i) * n; }\n"
  "float2 rot(float2 v, float a) { float c = cos(a), s = sin(a); return (float2)(c*v.x - s*v.y, s*v.x + c*v.y); }\n"
  "float hash(float3 p) { p = fr3(p * 0.3183099 + 0.1); p *= 17.0;\n"
  "  return fr(p.x * p.y * p.z * (p.x + p.y + p.z)); }\n"
  "float noise(float3 x) { float3 i = floor(x); float3 f = fr3(x); f = f * f * (3.0 - 2.0 * f);\n"
  "  return mix(mix(mix(hash(i), hash(i + (float3)(1.0, 0.0, 0.0)), f.x),\n"
  "                 mix(hash(i + (float3)(0.0, 1.0, 0.0)), hash(i + (float3)(1.0, 1.0, 0.0)), f.x), f.y),\n"
  "             mix(mix(hash(i + (float3)(0.0, 0.0, 1.0)), hash(i + (float3)(1.0, 0.0, 1.0)), f.x),\n"
  "                 mix(hash(i + (float3)(0.0, 1.0, 1.0)), hash(i + (float3)(1.0, 1.0, 1.0)), f.x), f.y), f.z); }\n"
  "float3 sun_dir(float tm) { float a = tm * 0.45 + 2.5; return normalize((float3)(0.6 * cos(a), 1.0, 0.6 * sin(a))); }\n"
  /* the beam: a round shaft along L through B0, soft edge */
  "float win_mask(float3 p, float3 L) {\n"
  "  float3 x = (p - B0) - L * dot(p - B0, L);\n"
  "  return 1.0 - smoothstep(1.25, 1.5, length(x)); }\n"
  "float sphere_hit(float3 ro, float3 rd, float *t1) {\n"
  "  float b = dot(ro, rd), h = b * b - dot(ro, ro) + BOUND * BOUND;\n"
  "  if (h < 0.0) { *t1 = -1.0; return -1.0; }\n"
  "  h = sqrt(h); *t1 = -b + h; return -b - h; }\n"
  /* object space: tilted towards the camera, spun about its own axis, stretched along x (an oval) */
  "float3 to_obj(float3 p, float tm) {\n"
  "  p.yz = rot(p.yz, -0.55 + 0.1 * sin(tm * 0.25));\n"
  "  p.xz = rot(p.xz, tm * 0.3);\n"
  "  p.x /= SX;\n"
  "  return p; }\n"
  /* the Moebius band: a wide rounded slab whose cross-section turns half a turn per loop */
  "float strip(float3 p, float tm) {\n"
  "  p = to_obj(p, tm);\n"
  "  float ang = atan2(p.z, p.x);\n"
  "  float2 q = rot((float2)(length(p.xz) - R0, p.y), 0.5 * ang);\n"
  "  float2 b = fabs(q) - (float2)(HW - 0.03, 0.022);\n"
  "  return 0.7 * (length(max(b, 0.0)) + min(max(b.x, b.y), 0.0) - 0.03); }\n"
  "float3 strip_normal(float3 p, float tm) {\n"
  "  float3 n = (float3)(0.0);\n"
  "  for (int i = 0; i < 4; i++) {\n"
  "    uint u = (uint)i;\n"
  "    float3 e = 2.0 * (float3)((float)(((u + 3u) >> 1) & 1u), (float)((u >> 1) & 1u), (float)(u & 1u)) - 1.0;\n"
  "    n += e * strip(p + e * 0.001, tm); }\n"
  "  return normalize(n); }\n"
  "float trace(float3 ro, float3 rd, float tmax, int steps, float tm) {\n"
  "  float t1, t = sphere_hit(ro, rd, &t1);\n"
  "  if (t1 < 0.0) return 1e9;\n"
  "  t = max(t, 0.0); float te = min(t1, tmax);\n"
  "  for (int i = 0; i < steps; i++) {\n"
  "    float d = strip(ro + rd * t, tm);\n"
  "    if (d < 0.0004 * (1.0 + t)) return t;\n"
  "    t += d; if (t > te) break; }\n"
  "  return 1e9; }\n"
  "float shadow(float3 p, int steps, float3 L, float tm) {\n"
  "  float t1, t = sphere_hit(p, L, &t1);\n"
  "  if (t1 < 0.0) return 1.0;\n"
  "  t = max(t, 0.01); float s = 1.0;\n"
  "  for (int i = 0; i < steps; i++) {\n"
  "    float d = strip(p + L * t, tm);\n"
  "    s = min(s, 16.0 * d / t);\n"
  "    if (s < 0.01) return 0.0;\n"
  "    t += clamp(d, 0.01, 0.2); if (t > t1) break; }\n"
  "  return smoothstep(0.0, 1.0, s); }\n"
  /* cells on the surface (3D Voronoi in object space, so the twist has no seam): .x = distance to the cell border, .y = cell id */
  "float2 cells(float3 p) {\n"
  "  float3 i = floor(p), f = fr3(p);\n"
  "  float d1 = 8.0, d2 = 8.0, id = 0.0;\n"
  "  for (int k = 0; k < 27; k++) {\n"
  "    uint u = (uint)k;\n"
  "    float3 o = (float3)((float)(u % 3u), (float)((u / 3u) % 3u), (float)(u / 9u)) - 1.0;\n"
  "    float h = hash(i + o);\n"
  "    float3 r = o + (float3)(h, fr(h * 17.31), fr(h * 41.73)) - f;\n"
  "    float d = dot(r, r);\n"
  "    if (d < d1) { d2 = d1; d1 = d; id = h; } else if (d < d2) { d2 = d; } }\n"
  "  return (float2)(sqrt(d2) - sqrt(d1), id); }\n"
  /* thin-film interference: the colour shifts with the film thickness and the view angle */
  "float3 film(float x) { return 0.5 + 0.5 * cos(6.2831853 * (x + (float3)(0.0, 0.33, 0.67))); }\n"
  "float3 amb(float3 n) { return mix((float3)(0.2, 0.19, 0.18), (float3)(0.32, 0.36, 0.44), n.y * 0.5 + 0.5); }\n"
  "float3 sky(float3 rd, float3 L) {\n"
  "  float3 c = mix((float3)(0.5, 0.48, 0.46), (float3)(0.3, 0.38, 0.52), SAT(rd.y * 1.2));\n"
  "  return c + SUN * 0.5 * pow(SAT(dot(rd, L)), 300.0); }\n"
  /* light stone tiles with dark grout; t: distance, the grout fades out far away (no moire) */
  "float3 floor_alb(float2 xz, float t) {\n"
  "  float2 g = xz * 1.25, c = floor(g), f = fabs(fr2(g) - 0.5);\n"
  "  float grout = smoothstep(0.482, 0.494, max(f.x, f.y)) * exp(-t * 0.09);\n"
  "  float v = 0.85 + 0.15 * hash((float3)(c, 3.0));\n"
  "  float m = noise((float3)(xz * 3.0, c.x * 7.0 + c.y));\n"
  "  float3 a = (float3)(0.42, 0.4, 0.38) * v * (0.88 + 0.24 * m);\n"
  "  return mix(a, (float3)(0.16, 0.15, 0.15), grout); }\n"
  "float3 haze(float3 col, float3 rd, float t, float3 L) {\n"
  "  return mix(col, sky((float3)(rd.x, 0.0, rd.z), L), 1.0 - exp(-max(t - 10.0, 0.0) * 0.025)); }\n"
  /* the floor and the sky, without the strip */
  "float3 env(float3 ro, float3 rd, float3 L) {\n"
  "  if (rd.y >= 0.0) return sky(rd, L);\n"
  "  float t = (FLOOR_Y - ro.y) / rd.y; float3 p = ro + rd * t;\n"
  "  float lit = win_mask(p, L);\n"
  "  return haze(floor_alb(p.xz, t) * (amb((float3)(0.0, 1.0, 0.0)) + KEY * KDIR.y + SUN * lit), rd, t, L); }\n"
  "float3 shade(float2 px, float jit, float2 res, float tm, float3 L) {\n"
  "  float2 uv = (px * 2.0 - res) / res.y; uv.y = -uv.y;\n"
  "  float3 ro = (float3)(0.0, 1.245, 4.93), ta = (float3)(0.0, -0.2, 0.0);\n"
  "  float3 fw = normalize(ta - ro), rt = normalize(cross(fw, (float3)(0.0, 1.0, 0.0))), up = cross(rt, fw);\n"
  "  float3 rd = normalize(uv.x * rt + uv.y * up + 1.75 * fw);\n"
  "  float ts = trace(ro, rd, 14.0, 200, tm);\n"
  "  float tf = rd.y < 0.0 ? (FLOOR_Y - ro.y) / rd.y : 1e9;\n"
  "  float th = min(ts, tf);\n"
  /* the hit: its own light (one shadow ray), then where its reflection goes */
  "  float3 col = (float3)(0.0), direct = (float3)(0.0), w = (float3)(0.0), sp = ro, sr = rd, lp = ro;\n"
  "  float tsec = 0.0, lightme = 0.0;\n"
  "  if (ts < 1e8 && ts <= tf) {\n"
  "    float3 p = ro + rd * ts, n = strip_normal(p, tm);\n"
  /* domed cells: bump normal from the height gradient */
  "    float3 po = to_obj(p, tm);\n"
  "    float2 c0 = (float2)(0.0);\n"
  "    float hs[4];\n"
  "    const float e = 0.002;\n"
  "    for (int k = 0; k < 4; k++) {\n"
  "      float3 o = (float3)(k == 1 ? e : 0.0, k == 2 ? e : 0.0, k == 3 ? e : 0.0);\n"
  "      float2 cc = cells(to_obj(p + o, tm) * 6.0);\n"
  "      if (k == 0) c0 = cc;\n"
  "      hs[k] = smoothstep(0.0, 0.35, cc.x); }\n"
  "    float h0 = hs[0];\n"
  "    float3 gr = (float3)(hs[1], hs[2], hs[3]) - h0;\n"
  "    float3 nb = normalize(n - 0.006 / e * (gr - n * dot(gr, n)));\n"
  "    float cv = SAT(dot(nb, -rd));\n"
  "    float3 iri = film(0.3 + 0.5 * noise(po * 1.6) + 0.06 * c0.y + 0.12 * h0 + 0.75 * cv);\n"
  "    iri = mix((float3)(0.26, 0.26, 0.27), iri, 0.22);\n"
  "    float groove = 1.0 - smoothstep(0.0, 0.035, c0.x);\n"
  "    float F = 0.06 + 0.94 * pow(1.0 - cv, 5.0);\n"
  "    col = iri * (amb(nb) * 0.12 + KEY * 0.2 * SAT(dot(nb, KDIR))) * (1.0 - 0.85 * groove);\n"
  "    w = mix(iri * 0.3, (float3)(0.7), F) * (1.0 - 0.8 * groove);\n"
  "    sp = p + n * 0.004; sr = refl(rd, nb); tsec = 6.0;\n"
  "    float gl = SAT(dot(sr, L));\n"
  "    direct = SUN * (iri * 0.12 * SAT(dot(nb, L)) + w * (2.5 * pow(gl, 80.0) + 0.2 * pow(gl, 10.0)));\n"
  "    col += KEY * w * pow(SAT(dot(sr, KDIR)), 40.0);\n"
  "    lp = p + n * 0.006; lightme = 1.0;\n"
  "  } else if (tf < 1e8) {\n"
  "    float3 p = ro + rd * tf, alb = floor_alb(p.xz, tf);\n"
  "    lp = p; lightme = 1.0;\n"
  "    col = alb * (amb((float3)(0.0, 1.0, 0.0)) + KEY * KDIR.y); direct = alb * SUN;\n"
  "    w = (float3)(0.02 + 0.1 * pow(1.0 - fabs(rd.y), 5.0));\n"
  "    sr = refl(rd, (float3)(0.0, 1.0, 0.0)); sp = p; tsec = 8.0;\n"
  "  } else {\n"
  "    col = sky(rd, L);\n"
  "  }\n"
  "  if (lightme > 0.0) {\n"
  "    float lit = win_mask(lp, L);\n"
  "    if (lit > 0.002) lit *= shadow(lp, 40, L, tm);\n"
  "    col += direct * lit;\n"
  "  }\n"
  "  if (tsec > 0.0) {\n"
  /* reflection: the strip (flat colour) or the floor and the sky */
  "    float t2 = trace(sp, sr, tsec, 80, tm);\n"
  "    col += w * (t2 < 1e8 ? (float3)(0.1, 0.1, 0.11) : env(sp, sr, L));\n"
  "  }\n"
  "  if (th < 1e8) col = haze(col, rd, th, L);\n"
  /* light shaft: dusty air lit by the beam, shadowed by the strip; samples only inside the beam cylinder */
  "  float3 oc = (ro - B0) - L * dot(ro - B0, L), rp = rd - L * dot(rd, L);\n"
  "  float ca = dot(rp, rp), cb = dot(oc, rp), cc = dot(oc, oc) - 1.55 * 1.55, chd = cb * cb - ca * cc;\n"
  "  float t0 = 0.0, tmax = 0.0;\n"
  "  if (chd > 0.0) { chd = sqrt(chd); t0 = max((-cb - chd) / ca, 0.0); tmax = min((-cb + chd) / ca, min(th, 16.0)); }\n"
  "  float dt = max(tmax - t0, 0.0) / 40.0, T = 1.0;\n"
  "  float cs = dot(rd, L), g = 0.45;\n"
  "  float phase = 0.2 + 1.8 * (1.0 - g * g) / pow(fabs(1.0 + g * g - 2.0 * g * cs), 1.5);\n"
  "  float3 acc = (float3)(0.0);\n"
  "  for (int i = 0; i < 40; i++) {\n"
  "    float3 p = ro + rd * (t0 + ((float)i + jit) * dt);\n"
  "    float m = win_mask(p, L);\n"
  "    if (m > 0.002) m *= shadow(p, 16, L, tm);\n"
  "    float dens = 0.022 * (0.3 + noise(p * 1.3 + (float3)(0.15, -0.08, 0.1) * tm));\n"
  "    acc += T * dens * dt * SUN * m * phase;\n"
  "    T *= exp(-dens * dt * 0.5); }\n"
  /* dust motes: particles on depth slices, seen only inside the beam */
  "  for (int k = 0; k < 14; k++) {\n"
  "    float z = 1.6 - (float)k * 0.28, t = (z - ro.z) / rd.z;\n"
  "    if (t <= 0.0 || t >= th) continue;\n"
  "    float3 p = ro + rd * t;\n"
  "    float2 gd = p.xy * 11.0 + (float2)((float)k * 0.37, (float)k * 0.61 + tm * 0.25);\n"
  "    float2 c = floor(gd);\n"
  "    float h = hash((float3)(c, (float)k));\n"
  "    if (h > 0.12) continue;\n"
  "    float2 o = 0.5 + 0.3 * (float2)(sin(tm * 0.7 + h * 40.0), cos(tm * 0.53 + h * 23.0));\n"
  "    float d = length(fr2(gd) - o) / 11.0, sz = 0.0025 + 0.003 * fr(h * 13.0);\n"
  "    float a = 1.0 - smoothstep(sz * 0.3, sz, d);\n"
  "    if (a <= 0.0) continue;\n"
  "    acc += a * win_mask(p, L) * SUN * 0.12 * phase; }\n"
  "  col = col * T + acc;\n"
  "  return SAT(col * (2.51 * col + 0.03) / (col * (2.43 * col + 0.59) + 0.14)); }\n"
  /* one strip of rows [y0, y1) of the frame, BGRA; the launch is rounded up
     to whole work-groups */
  "__kernel void scene(__global uchar4 *out, int w, int h, int y0, int y1, float tm) {\n"
  "  int x = get_global_id(0), y = get_global_id(1) + y0;\n"
  "  if (x >= w || y >= y1) return;\n"
  "  float3 L = sun_dir(tm);\n"
  "  float2 pos = (float2)((float)x + 0.5, (float)y + 0.5), res = (float2)((float)w, (float)h);\n"
  "  float j = fr(52.9829189 * fr(dot(pos, (float2)(0.06711056, 0.00583715))));\n"
  "  float3 c = 0.5 * (shade(pos + (float2)(-0.25, -0.25), j, res, tm, L) +\n"
  "                    shade(pos + (float2)(0.25, 0.25), fr(j + 0.5), res, tm, L));\n"
  "  c = pow(SAT(c), (float3)(0.4545));\n"
  "  out[y * w + x] = (uchar4)((uchar)(c.z * 255.0 + 0.5), (uchar)(c.y * 255.0 + 0.5),\n"
  "                            (uchar)(c.x * 255.0 + 0.5), (uchar)255); }\n"
  /* the frame scaled down to the window: box average of up to 4 x 4 samples */
  "__kernel void preview(__global const uchar4 *src, int sw, int sh, __global uchar4 *dst, int dw, int dh) {\n"
  "  int x = get_global_id(0), y = get_global_id(1);\n"
  "  if (x >= dw || y >= dh) return;\n"
  "  float fx = (float)sw / (float)dw, fy = (float)sh / (float)dh;\n"
  "  int x0 = (int)((float)x * fx), y0 = (int)((float)y * fy);\n"
  "  int x1 = min(max(x0 + 1, (int)((float)(x + 1) * fx)), sw), y1 = min(max(y0 + 1, (int)((float)(y + 1) * fy)), sh);\n"
  "  int stx = max(1, (x1 - x0 + 3) / 4), sty = max(1, (y1 - y0 + 3) / 4);\n"
  "  float4 acc = (float4)(0.0); float n = 0.0;\n"
  "  for (int yy = y0; yy < y1; yy += sty)\n"
  "    for (int xx = x0; xx < x1; xx += stx) { acc += convert_float4(src[yy * sw + xx]); n += 1.0; }\n"
  "  dst[y * dw + x] = convert_uchar4_sat(acc / n + 0.5); }\n"
  /* integer + float chains with a known result (reference taken at start) */
  "__kernel void check(__global uint *outb, uint seed) {\n"
  "  uint id = get_global_id(0);\n"
  "  uint x = id * 0x9E3779B9u ^ seed;\n"
  "  float f = (float)(id & 1023u) * 0.0009765625 + 0.5;\n"
  "  for (uint i = 0; i < 384u; i++) {\n"
  "    x ^= x << 13; x ^= x >> 17; x ^= x << 5; x = x * 0x2545F491u + i;\n"
  "    f = fr(f * 3.71 + (float)(x & 255u) * 0.00390625) + 0.25; }\n"
  "  outb[id] = x ^ as_uint(f); }\n"
  /* VRAM: fill a chunk with a pattern, verify it a frame later */
  "uint pat(uint i, uint seed) { uint x = i * 0x9E3779B9u ^ seed; x ^= x >> 16; x *= 0x7FEB352Du;\n"
  "  x ^= x >> 15; x *= 0x846CA68Bu; x ^= x >> 16; return x; }\n"
  "__kernel void vfill(__global uint *buf, uint seed, uint words, uint stride) {\n"
  "  for (uint i = get_global_id(0); i < words; i += stride) buf[i] = pat(i, seed); }\n"
  "__kernel void vverify(__global const uint *buf, __global uint *res, uint seed, uint words, uint stride) {\n"
  "  uint bad = 0;\n"
  "  for (uint i = get_global_id(0); i < words; i += stride)\n"
  "    if (buf[i] != pat(i, seed)) { bad++; atomic_min(&res[1], i); }\n"
  "  if (bad) atomic_add(&res[0], bad); }\n";

/* ---------- engine context ------------------------------------------------- */

typedef struct Readback {
  cl_mem   dbuf;   /* device side: check output, or [errors, first bad word] */
  uint32_t *host;
  cl_event ev;     /* the read on the copy queue */
  int  busy;
  int  kind;       /* 0 = core check, 1 = VRAM verify, 2 = repeated AI step */
  int  seed;       /* check seed index / VRAM chunk / AI step */
} Readback;

typedef struct Ctx {
  GpuStressState *st;
  const ClApi    *cl;
  const GpuClDevice *dev;
  HWND  hwnd;
  int   win_w, win_h;
  volatile LONG closed;

  cl_context       ctx;
  cl_command_queue qa;      /* the work */
  cl_command_queue qb;      /* read-backs, run alongside the work */
  cl_program       prog;
  cl_kernel        k_scene, k_preview, k_check, k_fill, k_verify;
  cl_int           fatal;   /* first failed OpenCL call (driver reset, ...) */

  cl_mem frame;             /* the scene, scene_w x scene_h BGRA */
  int    scene_w, scene_h;
  int    group;             /* scene work-group: group x group (the
                               driver's own choice is much slower on NVIDIA) */

  /* preview: scaled frame on the device, its copy on the host, a DIB */
  cl_mem   prev_buf;
  uint32_t *prev_host;
  cl_event prev_ev;
  int      prev_busy, prev_w, prev_h;
  double   prev_t;
  HDC      mem_dc;
  HBITMAP  dib, dib_old;
  void    *dib_bits;
  int      dib_w, dib_h;

  uint32_t *check_ref[CHECK_SEEDS];
  Readback rb[READBACK_RING];

  cl_mem   vram[VRAM_MAX_CHUNKS];
  int      vram_n;
  unsigned vram_seed[VRAM_MAX_CHUNKS];

  cl_event marks[FRAME_RING];

  /* AI part (benchmark): on CUDA (cu) on NVIDIA cards, else on OpenCL: network parameters of each picture of a
     batch, the batch (two copies, a step reads one and writes the other),
     a repeated step's result */
  CuAi      *cu;
  int        cu_err;           /* first failed CUDA call                  */
  cl_program ai_prog;
  cl_kernel  k_ai_params, k_ai_noise, k_ai_step, k_ai_view, k_ai_cmp;
  int        ai_tp, ai_nt;     /* pixels / work-items of an ai_step group */
  int        ai_max_batch;     /* pictures the buffers hold               */
  cl_mem     ai_par[GPU_AI_BATCH_MAX], ai_x[2], ai_v, ai_fin;
  int        ai_mode;          /* the window shows the AI pictures        */
  int        prev_step, prev_batch; /* of the pictures being read back    */
  cl_event   ai_marks[AI_RING];
  uint32_t  *fin_host[FIN_RING]; /* finished pictures, BGRA, fin_size^2:  */
  int        fin_size[FIN_RING]; /* one picture or a whole batch (grid)   */
  int        fin_batch[FIN_RING];
  cl_event   fin_ev;
  int        fin_busy;
  long long  fin_count;        /* finished pictures that have arrived     */

  HFONT font, font_small;
} Ctx;

/* ---------- state helpers -------------------------------------------------- */

static double now_sec(const LARGE_INTEGER *start) {
  LARGE_INTEGER f, n;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&n);
  return (double)(n.QuadPart - start->QuadPart) / (double)f.QuadPart;
}

static void gs_log(GpuStressState *st, const char *fmt, ...) {
  char msg[GPUS_LOG_LEN - 12];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  unsigned t = (unsigned)now_sec(&st->start_qpc);
  EnterCriticalSection(&st->cs);
  snprintf(st->log[st->log_count % GPUS_LOG_LINES], GPUS_LOG_LEN, "[%02u:%02u:%02u] %s",
           (t / 3600u) % 100u, (t / 60u) % 60u, t % 60u, msg);
  st->log_count++;
  LeaveCriticalSection(&st->cs);
}

static void set_status(GpuStressState *st, enum GpuStressStatus s) {
  InterlockedExchange(&st->status, (LONG)s);
}

/* remembers the first failure of an OpenCL call; returns 1 if it succeeded */
static int ok(Ctx *c, cl_int err) {
  if (err != CL_SUCCESS && c->fatal == CL_SUCCESS) c->fatal = err ? err : -9999;
  return err == CL_SUCCESS;
}

/* ---------- window ---------------------------------------------------------- */

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
  Ctx *c = (Ctx *)GetWindowLongPtrW(h, GWLP_USERDATA);
  switch (m) {
  case WM_CLOSE:
    if (c) InterlockedExchange(&c->closed, 1); /* the engine stops, then destroys */
    return 0;
  case WM_SIZE:
    if (c && w != SIZE_MINIMIZED) {
      c->win_w = LOWORD(l);
      c->win_h = HIWORD(l);
    }
    return 0;
  case WM_ERASEBKGND:
    return 1;
  default:
    return DefWindowProcW(h, m, w, l);
  }
}

static int create_window(Ctx *c) {
  WNDCLASSEXW wc;
  memset(&wc, 0, sizeof(wc));
  wc.cbSize        = sizeof(wc);
  wc.lpfnWndProc   = wndproc;
  wc.hInstance     = GetModuleHandleW(NULL);
  wc.hCursor       = LoadCursor(NULL, IDC_ARROW);
  wc.hIcon         = LoadIconW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1));
  wc.lpszClassName = L"SpecsViewerGpuStress";
  RegisterClassExW(&wc);

  RECT r = {0, 0, 1280, 720};
  AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
  const int w = r.right - r.left, h = r.bottom - r.top;
  const int sx = GetSystemMetrics(SM_CXSCREEN), sy = GetSystemMetrics(SM_CYSCREEN);
  c->hwnd = CreateWindowExW(0, wc.lpszClassName,
                            c->st->benchmark ? L"SpecsViewer - GPU benchmark"
                                             : L"SpecsViewer - GPU stress test",
                            WS_OVERLAPPEDWINDOW, (sx - w) / 2, (sy - h) / 2, w, h, NULL, NULL,
                            wc.hInstance, NULL);
  if (!c->hwnd)
    return 0;
  SetWindowLongPtrW(c->hwnd, GWLP_USERDATA, (LONG_PTR)c);
  RECT cr;
  GetClientRect(c->hwnd, &cr);
  c->win_w = cr.right;
  c->win_h = cr.bottom;
  ShowWindow(c->hwnd, SW_SHOWNORMAL);
  c->font = CreateFontW(-18, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                        DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
  c->font_small = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                              DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
  return 1;
}

static void pump(void) {
  MSG msg;
  while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
}

static void draw_text(HDC dc, int x, int y, const wchar_t *s, COLORREF col) {
  const int n = (int)wcslen(s);
  SetTextColor(dc, RGB(0, 0, 0));
  TextOutW(dc, x + 2, y + 2, s, n);
  SetTextColor(dc, col);
  TextOutW(dc, x, y, s, n);
}

/* a dark window with one line of text, until the first frame is shown */
static void paint_message(Ctx *c, const wchar_t *msg) {
  HDC dc = GetDC(c->hwnd);
  if (!dc) return;
  RECT all = { 0, 0, c->win_w, c->win_h };
  HBRUSH bg = CreateSolidBrush(RGB(5, 6, 13));
  FillRect(dc, &all, bg);
  DeleteObject(bg);
  SetBkMode(dc, TRANSPARENT);
  HGDIOBJ old = SelectObject(dc, c->font);
  draw_text(dc, 20, 20, msg, RGB(200, 200, 200));
  SelectObject(dc, old);
  ReleaseDC(c->hwnd, dc);
}

/* ---------- power conditions --------------------------------------------- */

/* "Better battery" / "Best power efficiency" power mode overlay */
static const GUID k_overlay_efficiency =
  {0x961CC777, 0x2547, 0x4F9D, {0x81, 0x74, 0x7D, 0x86, 0x18, 0x1B, 0x8A, 0x7A}};
/* the classic "Power saver" plan (GUID_MAX_POWER_SAVINGS) */
static const GUID k_plan_power_saver =
  {0xA1841308, 0x3541, 0x4FAB, {0xBC, 0x81, 0xF7, 0x15, 0x56, 0xF2, 0x0B, 0x4A}};

typedef DWORD (WINAPI *t_PowerGetEffectiveOverlayScheme)(GUID *);
typedef DWORD (WINAPI *t_PowerGetActiveScheme)(HKEY, GUID **);

/* GPUS_LIMIT_* flags of the power state right now: on a laptop on battery or
   in an energy saving mode the GPU runs slower than it can */
static int power_limits(void) {
  static HMODULE pp;
  static t_PowerGetEffectiveOverlayScheme get_overlay;
  static t_PowerGetActiveScheme get_scheme;
  if (!pp && (pp = LoadLibraryA("powrprof.dll")) != NULL) {
    get_overlay = (t_PowerGetEffectiveOverlayScheme)(void *)GetProcAddress(pp, "PowerGetEffectiveOverlayScheme");
    get_scheme  = (t_PowerGetActiveScheme)(void *)GetProcAddress(pp, "PowerGetActiveScheme");
  }

  int f = 0;
  SYSTEM_POWER_STATUS ps;
  if (GetSystemPowerStatus(&ps)) {
    if (ps.ACLineStatus == 0) f |= GPUS_LIMIT_BATTERY;
    if (ps.SystemStatusFlag & 1) f |= GPUS_LIMIT_SAVER;   /* battery / energy saver */
  }
  GUID g;
  if (get_overlay && get_overlay(&g) == ERROR_SUCCESS && IsEqualGUID(&g, &k_overlay_efficiency))
    f |= GPUS_LIMIT_ECO;
  GUID *plan = NULL;
  if (get_scheme && get_scheme(NULL, &plan) == ERROR_SUCCESS && plan) {
    if (IsEqualGUID(plan, &k_plan_power_saver)) f |= GPUS_LIMIT_ECO;
    LocalFree(plan);
  }
  return f;
}

/* ---------- OpenCL setup ----------------------------------------------------- */

static cl_mem make_buffer(Ctx *c, size_t bytes, cl_int *err_out) {
  cl_int err = CL_SUCCESS;
  cl_mem m = c->cl->CreateBuffer(c->ctx, CL_MEM_READ_WRITE, bytes, NULL, &err);
  if (err_out) *err_out = err;
  return err == CL_SUCCESS ? m : NULL;
}

static int create_context(Ctx *c) {
  GpuStressState *st = c->st;
  const ClApi *cl = c->cl;
  cl_int err = CL_SUCCESS;
  const cl_context_properties props[] = { CL_CONTEXT_PLATFORM, (cl_context_properties)c->dev->platform, 0 };
  c->ctx = cl->CreateContext(props, 1, &c->dev->device, NULL, NULL, &err);
  if (!c->ctx) {
    gs_log(st, "OpenCL context failed (error %d)", (int)err);
    return 0;
  }
  c->qa = cl->CreateCommandQueue(c->ctx, c->dev->device, 0, &err);
  if (c->qa) c->qb = cl->CreateCommandQueue(c->ctx, c->dev->device, 0, &err);
  if (!c->qa || !c->qb) {
    gs_log(st, "OpenCL queue failed (error %d)", (int)err);
    return 0;
  }
  return 1;
}

static int build_program(Ctx *c) {
  const ClApi *cl = c->cl;
  cl_int err = CL_SUCCESS;
  const char *src = k_cl_src;
  const size_t len = sizeof(k_cl_src) - 1;
  c->prog = cl->CreateProgramWithSource(c->ctx, 1, &src, &len, &err);
  if (!c->prog) {
    gs_log(c->st, "OpenCL program failed (error %d)", (int)err);
    return 0;
  }
  err = cl->BuildProgram(c->prog, 1, &c->dev->device, CL_BUILD_OPTIONS, NULL, NULL);
  if (err != CL_SUCCESS) {
    char log[512] = "";
    cl->GetProgramBuildInfo(c->prog, c->dev->device, CL_PROGRAM_BUILD_LOG, sizeof(log) - 1, log, NULL);
    log[sizeof(log) - 1] = '\0';
    for (char *p = log; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
    gs_log(c->st, "OpenCL build failed (%d): %.80s", (int)err, log);
    return 0;
  }
  static const struct { const char *name; size_t off; } ks[] = {
    { "scene",   offsetof(Ctx, k_scene)   },
    { "preview", offsetof(Ctx, k_preview) },
    { "check",   offsetof(Ctx, k_check)   },
    { "vfill",   offsetof(Ctx, k_fill)    },
    { "vverify", offsetof(Ctx, k_verify)  },
  };
  for (size_t i = 0; i < sizeof(ks) / sizeof(ks[0]); i++) {
    cl_kernel k = cl->CreateKernel(c->prog, ks[i].name, &err);
    if (!k) {
      gs_log(c->st, "OpenCL kernel %s failed (error %d)", ks[i].name, (int)err);
      return 0;
    }
    *(cl_kernel *)((char *)c + ks[i].off) = k;
  }
  /* 16 x 16 work-groups where the scene kernel takes them (its registers
     may allow fewer threads per group than the device does) */
  size_t max_wg = 0;
  if (cl->GetKernelWorkGroupInfo(c->k_scene, c->dev->device, CL_KERNEL_WORK_GROUP_SIZE,
                                 sizeof(max_wg), &max_wg, NULL) != CL_SUCCESS)
    max_wg = 0;
  c->group = max_wg >= 256 ? 16 : max_wg >= 64 ? 8 : max_wg >= 16 ? 4 : 1;
  return 1;
}

/* buffers of the finished pictures: one picture, or a batch as a grid of
   the size of two cells */
#define FIN_SIDE_MAX (2 * GPU_AI_W + 12)

static int alloc_fin_host(Ctx *c) {
  for (int i = 0; i < FIN_RING; i++)
    if (!(c->fin_host[i] = (uint32_t *)malloc((size_t)FIN_SIDE_MAX * FIN_SIDE_MAX * 4))) return 0;
  return 1;
}

static void set_ai_units(GpuStressState *st, const char *units) {
  EnterCriticalSection(&st->cs);
  snprintf(st->ai_units, sizeof(st->ai_units), "%s", units);
  LeaveCriticalSection(&st->cs);
}

/* The AI part (benchmark only): CUDA where the card has it (NVIDIA), else
   the OpenCL program and its buffers. A step's work-group
   keeps a tile of pixels in local memory: the largest tile the device takes.
   Intel GPUs run 8 neurons a work-item faster, the others 16. */
static int build_ai(Ctx *c) {
  char why[160];
  c->cu = cu_ai_open(c->dev, GPU_AI_BATCH_MAX, PREVIEW_MAX, why, sizeof(why));
  if (c->cu) {
    c->ai_max_batch = GPU_AI_BATCH_MAX;
    set_ai_units(c->st, cu_ai_units(c->cu));
    gs_log(c->st, "Matrix part on CUDA (%s)", cu_ai_units(c->cu));
    if (!alloc_fin_host(c)) {
      gs_log(c->st, "Matrix part: not enough memory");
      return 0;
    }
    return 1;
  }
  set_ai_units(c->st, "OpenCL");
  if (c->dev->vendor_id == 0x10DE) gs_log(c->st, "Matrix part on OpenCL: %s", why);

  const ClApi *cl = c->cl;
  const cl_device_id dev = c->dev->device;
  cl_int err = CL_SUCCESS;
  cl_ulong lmem = 0;
  size_t max_wg = 0;
  cl->GetDeviceInfo(dev, CL_DEVICE_LOCAL_MEM_SIZE, sizeof(lmem), &lmem, NULL);
  cl->GetDeviceInfo(dev, CL_DEVICE_MAX_WORK_GROUP_SIZE, sizeof(max_wg), &max_wg, NULL);
  const int nu = c->dev->vendor_id == 0x8086 ? 8 : 16;
  static const int k_tiles[] = { 64, 32, 16 };
  size_t len = 0;
  const char *src = gpu_ai_source(&len);
  for (size_t t = 0; t < sizeof(k_tiles) / sizeof(k_tiles[0]); t++) {
    const int tp = k_tiles[t], nt = gpu_ai_group(tp, nu);
    const cl_ulong need = 4ull * (GPU_AI_HIDDEN * (tp + 8) + 16 * GPU_AI_HIDDEN + 3 * tp) + 256;
    if ((lmem && need > lmem) || (max_wg && (size_t)nt > max_wg)) continue;
    c->ai_prog = cl->CreateProgramWithSource(c->ctx, 1, &src, &len, &err);
    if (!c->ai_prog) break;
    char opts[160];
    snprintf(opts, sizeof(opts), CL_BUILD_OPTIONS " -D AI_TP=%d -D NU=%d", tp, nu);
    err = cl->BuildProgram(c->ai_prog, 1, &dev, opts, NULL, NULL);
    if (err == CL_SUCCESS) {
      static const struct { const char *name; size_t off; } ks[] = {
        { "ai_params", offsetof(Ctx, k_ai_params) },
        { "ai_noise",  offsetof(Ctx, k_ai_noise)  },
        { "ai_step",   offsetof(Ctx, k_ai_step)   },
        { "ai_view",   offsetof(Ctx, k_ai_view)   },
        { "ai_cmp",    offsetof(Ctx, k_ai_cmp)    },
      };
      int all = 1;
      for (size_t i = 0; i < sizeof(ks) / sizeof(ks[0]); i++) {
        cl_kernel k = cl->CreateKernel(c->ai_prog, ks[i].name, &err);
        if (!k) { all = 0; break; }
        *(cl_kernel *)((char *)c + ks[i].off) = k;
      }
      size_t kwg = 0;
      if (all && cl->GetKernelWorkGroupInfo(c->k_ai_step, dev, CL_KERNEL_WORK_GROUP_SIZE,
                                            sizeof(kwg), &kwg, NULL) == CL_SUCCESS && kwg >= (size_t)nt) {
        c->ai_tp = tp;
        c->ai_nt = nt;
        break;
      }
    } else if (t == 0) {
      char log[512] = "";
      cl->GetProgramBuildInfo(c->ai_prog, dev, CL_PROGRAM_BUILD_LOG, sizeof(log) - 1, log, NULL);
      log[sizeof(log) - 1] = '\0';
      for (char *p = log; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
      gs_log(c->st, "Matrix part: OpenCL build failed (%d): %.70s", (int)err, log);
    }
    /* this tile does not fit: release and try a smaller one */
    cl_kernel *kk[] = { &c->k_ai_params, &c->k_ai_noise, &c->k_ai_step, &c->k_ai_view, &c->k_ai_cmp };
    for (size_t i = 0; i < sizeof(kk) / sizeof(kk[0]); i++)
      if (*kk[i]) { cl->ReleaseKernel(*kk[i]); *kk[i] = NULL; }
    cl->ReleaseProgram(c->ai_prog);
    c->ai_prog = NULL;
  }
  if (!c->ai_tp) {
    gs_log(c->st, "Matrix part: the GPU cannot run the network kernel");
    return 0;
  }
  /* batches as large as the memory allows (3 copies of 4 MB a picture) */
  const size_t pic = (size_t)GPU_AI_W * GPU_AI_H * 16;
  c->ai_max_batch = c->dev->global_mem >= (3ull << 30) && !c->dev->unified ? GPU_AI_BATCH_MAX
                    : c->dev->global_mem >= (1ull << 30) ? 4 : 1;
  if (c->dev->max_alloc && c->dev->max_alloc < pic * (size_t)c->ai_max_batch) c->ai_max_batch = 1;
  int ok_all = 1;
  for (int i = 0; i < c->ai_max_batch && ok_all; i++)
    ok_all = (c->ai_par[i] = make_buffer(c, GPU_AI_PARAMS * 4, &err)) != NULL;
  c->ai_x[0] = make_buffer(c, pic * (size_t)c->ai_max_batch, &err);
  c->ai_x[1] = make_buffer(c, pic * (size_t)c->ai_max_batch, &err);
  c->ai_v = make_buffer(c, pic * (size_t)c->ai_max_batch, &err);
  c->ai_fin = make_buffer(c, (size_t)FIN_SIDE_MAX * FIN_SIDE_MAX * 4, &err);
  ok_all = ok_all && c->ai_x[0] && c->ai_x[1] && c->ai_v && c->ai_fin && alloc_fin_host(c);
  if (!ok_all) {
    gs_log(c->st, "Matrix part: not enough memory (error %d)", (int)err);
    return 0;
  }
  return 1;
}

static int create_resources(Ctx *c) {
  cl_int err = CL_SUCCESS;
  const size_t px = (size_t)c->scene_w * (size_t)c->scene_h;
  c->frame = make_buffer(c, px * 4, &err);
  c->prev_buf = c->frame ? make_buffer(c, px * 4, &err) : NULL;
  c->prev_host = (uint32_t *)malloc(px * 4);
  if (!c->frame || !c->prev_buf || !c->prev_host) {
    gs_log(c->st, "Not enough video memory for a %dx%d frame (error %d)", c->scene_w, c->scene_h, (int)err);
    return 0;
  }
  for (int i = 0; i < READBACK_RING; i++) {
    c->rb[i].dbuf = make_buffer(c, CHECK_THREADS * 4, &err);
    c->rb[i].host = (uint32_t *)malloc(CHECK_THREADS * 4);
    if (!c->rb[i].dbuf || !c->rb[i].host) return 0;
  }
  return 1;
}

/* Video memory this process may fill: the OS budget where the card has a
   graphics adapter (DXGI), else a share of what OpenCL reports. */
static unsigned long long vram_room(const GpuClDevice *d) {
  unsigned long long want = (unsigned long long)((double)d->global_mem * VRAM_SHARE);
  if (!d->has_luid) return want;
  IDXGIFactory1 *f = NULL;
  if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&f)) || !f) return want;
  /* not exported by MinGW's libdxgi (value from dxgi1_4.h) */
  static const IID k_iid_IDXGIAdapter3 =
      {0x645967A4, 0x1392, 0x4310, {0xA7, 0x98, 0x80, 0x53, 0xCE, 0x3E, 0x93, 0xFD}};
  IDXGIAdapter1 *a = NULL;
  for (UINT i = 0; IDXGIFactory1_EnumAdapters1(f, i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
    DXGI_ADAPTER_DESC1 desc;
    IDXGIAdapter1_GetDesc1(a, &desc);
    if (desc.AdapterLuid.LowPart == d->luid.LowPart && desc.AdapterLuid.HighPart == d->luid.HighPart) {
      IDXGIAdapter3 *a3 = NULL;
      if (SUCCEEDED(IDXGIAdapter1_QueryInterface(a, &k_iid_IDXGIAdapter3, (void **)&a3)) && a3) {
        DXGI_QUERY_VIDEO_MEMORY_INFO mi;
        if (SUCCEEDED(IDXGIAdapter3_QueryVideoMemoryInfo(a3, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi)) &&
            mi.Budget > mi.CurrentUsage + (512ull << 20)) {
          unsigned long long room = mi.Budget - mi.CurrentUsage - (512ull << 20);
          if (want > room) want = room;
        }
        IDXGIAdapter3_Release(a3);
      }
    }
    IDXGIAdapter1_Release(a);
  }
  IDXGIFactory1_Release(f);
  return want;
}

/* Most of the dedicated memory, in chunks; an integrated GPU has none. */
static void create_vram(Ctx *c) {
  if (c->dev->unified) return;
  const unsigned long long want = vram_room(c->dev);
  int n = (int)(want / VRAM_CHUNK_BYTES);
  if (n > VRAM_MAX_CHUNKS) n = VRAM_MAX_CHUNKS;
  if (c->dev->max_alloc && c->dev->max_alloc < VRAM_CHUNK_BYTES) n = 0;
  for (int i = 0; i < n; i++) {
    cl_mem m = make_buffer(c, VRAM_CHUNK_BYTES, NULL);
    if (!m) break;
    c->vram[c->vram_n++] = m;
  }
}

static void release_all(Ctx *c) {
  const ClApi *cl = c->cl;
  cu_ai_close(c->cu);
  c->cu = NULL;
  if (cl) {
    if (c->qa && c->fatal == CL_SUCCESS) cl->Finish(c->qa);
    if (c->qb && c->fatal == CL_SUCCESS) cl->Finish(c->qb);
    for (int i = 0; i < FRAME_RING; i++) if (c->marks[i]) cl->ReleaseEvent(c->marks[i]);
    for (int i = 0; i < AI_RING; i++) if (c->ai_marks[i]) cl->ReleaseEvent(c->ai_marks[i]);
    if (c->prev_ev) cl->ReleaseEvent(c->prev_ev);
    for (int i = 0; i < READBACK_RING; i++) {
      if (c->rb[i].ev) cl->ReleaseEvent(c->rb[i].ev);
      if (c->rb[i].dbuf) cl->ReleaseMemObject(c->rb[i].dbuf);
    }
    for (int i = 0; i < c->vram_n; i++) cl->ReleaseMemObject(c->vram[i]);
    if (c->fin_ev) cl->ReleaseEvent(c->fin_ev);
    cl_mem ai_m[] = { c->ai_x[0], c->ai_x[1], c->ai_v, c->ai_fin };
    for (size_t i = 0; i < sizeof(ai_m) / sizeof(ai_m[0]); i++) if (ai_m[i]) cl->ReleaseMemObject(ai_m[i]);
    for (int i = 0; i < GPU_AI_BATCH_MAX; i++) if (c->ai_par[i]) cl->ReleaseMemObject(c->ai_par[i]);
    cl_kernel ai_k[] = { c->k_ai_params, c->k_ai_noise, c->k_ai_step, c->k_ai_view, c->k_ai_cmp };
    for (size_t i = 0; i < sizeof(ai_k) / sizeof(ai_k[0]); i++) if (ai_k[i]) cl->ReleaseKernel(ai_k[i]);
    if (c->ai_prog) cl->ReleaseProgram(c->ai_prog);
    if (c->prev_buf) cl->ReleaseMemObject(c->prev_buf);
    if (c->frame) cl->ReleaseMemObject(c->frame);
    cl_kernel ks[] = { c->k_scene, c->k_preview, c->k_check, c->k_fill, c->k_verify };
    for (size_t i = 0; i < sizeof(ks) / sizeof(ks[0]); i++) if (ks[i]) cl->ReleaseKernel(ks[i]);
    if (c->prog) cl->ReleaseProgram(c->prog);
    if (c->qb) cl->ReleaseCommandQueue(c->qb);
    if (c->qa) cl->ReleaseCommandQueue(c->qa);
    if (c->ctx) cl->ReleaseContext(c->ctx);
  }
  for (int i = 0; i < READBACK_RING; i++) free(c->rb[i].host);
  for (int i = 0; i < CHECK_SEEDS; i++) free(c->check_ref[i]);
  for (int i = 0; i < FIN_RING; i++) free(c->fin_host[i]);
  free(c->prev_host);
  if (c->mem_dc) {
    if (c->dib_old) SelectObject(c->mem_dc, c->dib_old);
    DeleteDC(c->mem_dc);
  }
  if (c->dib) DeleteObject(c->dib);
  if (c->font) { DeleteObject(c->font); c->font = NULL; }
  if (c->font_small) { DeleteObject(c->font_small); c->font_small = NULL; }
  if (c->hwnd) { DestroyWindow(c->hwnd); c->hwnd = NULL; }
  pump();
}

/* ---------- GPU work ------------------------------------------------------- */

/* CL_COMPLETE (0), still running (> 0), or failed (< 0) */
static cl_int event_status(Ctx *c, cl_event e) {
  cl_int s = CL_COMPLETE;
  if (c->cl->GetEventInfo(e, CL_EVENT_COMMAND_EXECUTION_STATUS, sizeof(s), &s, NULL) != CL_SUCCESS)
    return -9999;
  return s;
}

static int ev_done(Ctx *c, cl_event e) {
  const cl_int s = event_status(c, e);
  if (s < 0) ok(c, s);
  return s <= CL_COMPLETE;
}

static void dispatch_check(Ctx *c, cl_mem out, int seed_index, cl_event *ev) {
  const cl_uint seed = 0xC0FFEE00u + (cl_uint)seed_index * 0x01000193u;
  const size_t g = CHECK_THREADS;
  ok(c, c->cl->SetKernelArg(c->k_check, 0, sizeof(cl_mem), &out));
  ok(c, c->cl->SetKernelArg(c->k_check, 1, sizeof(seed), &seed));
  ok(c, c->cl->EnqueueNDRangeKernel(c->qa, c->k_check, 1, NULL, &g, NULL, 0, NULL, ev));
}

static int build_references(Ctx *c) {
  uint32_t *tmp = (uint32_t *)malloc(CHECK_THREADS * 4);
  if (!tmp) return 0;
  for (int s = 0; s < CHECK_SEEDS && c->fatal == CL_SUCCESS; s++) {
    c->check_ref[s] = (uint32_t *)malloc(CHECK_THREADS * 4);
    if (!c->check_ref[s]) { free(tmp); return 0; }
    dispatch_check(c, c->rb[0].dbuf, s, NULL);
    ok(c, c->cl->EnqueueReadBuffer(c->qa, c->rb[0].dbuf, CL_TRUE, 0, CHECK_THREADS * 4, c->check_ref[s], 0, NULL, NULL));
    dispatch_check(c, c->rb[0].dbuf, s, NULL);
    ok(c, c->cl->EnqueueReadBuffer(c->qa, c->rb[0].dbuf, CL_TRUE, 0, CHECK_THREADS * 4, tmp, 0, NULL, NULL));
    if (c->fatal == CL_SUCCESS && memcmp(tmp, c->check_ref[s], CHECK_THREADS * 4) != 0) {
      gs_log(c->st, "Reference passes differ: the GPU is unstable even at light load");
      InterlockedIncrement64(&c->st->core_errors);
    }
  }
  free(tmp);
  if (c->fatal != CL_SUCCESS) {
    gs_log(c->st, "The first calculations on the GPU failed (OpenCL error %d)", (int)c->fatal);
    return 0;
  }
  return 1;
}

static int free_readback(Ctx *c) {
  for (int i = 0; i < READBACK_RING; i++)
    if (!c->rb[i].busy) return i;
  return -1;
}

/* the read of r->dbuf on the copy queue, once the kernel (ev) is done */
static void queue_read(Ctx *c, Readback *r, size_t bytes, cl_event ev) {
  ok(c, c->cl->Flush(c->qa)); /* the copy queue waits on it: it must be submitted */
  ok(c, c->cl->EnqueueReadBuffer(c->qb, r->dbuf, CL_FALSE, 0, bytes, r->host, ev ? 1 : 0,
                                  ev ? &ev : NULL, &r->ev));
  if (ev) c->cl->ReleaseEvent(ev);
  c->cl->Flush(c->qb);
  r->busy = 1;
}

static void queue_check(Ctx *c, int seed_index) {
  int i = free_readback(c);
  if (i < 0) return; /* readbacks lag behind: skip this check */
  Readback *r = &c->rb[i];
  cl_event ev = NULL;
  dispatch_check(c, r->dbuf, seed_index, &ev);
  if (c->fatal != CL_SUCCESS) return;
  r->kind = 0;
  r->seed = seed_index;
  queue_read(c, r, CHECK_THREADS * 4, ev);
}

static void vram_pass(Ctx *c, int chunk, int verify, cl_mem res, cl_event *ev) {
  const cl_uint seed = c->vram_seed[chunk], words = VRAM_CHUNK_BYTES / 4, stride = VRAM_GROUPS * 256;
  const size_t g = VRAM_GROUPS * 256;
  cl_kernel k = verify ? c->k_verify : c->k_fill;
  cl_uint a = 0;
  ok(c, c->cl->SetKernelArg(k, a++, sizeof(cl_mem), &c->vram[chunk]));
  if (verify) ok(c, c->cl->SetKernelArg(k, a++, sizeof(cl_mem), &res));
  ok(c, c->cl->SetKernelArg(k, a++, sizeof(seed), &seed));
  ok(c, c->cl->SetKernelArg(k, a++, sizeof(words), &words));
  ok(c, c->cl->SetKernelArg(k, a++, sizeof(stride), &stride));
  ok(c, c->cl->EnqueueNDRangeKernel(c->qa, k, 1, NULL, &g, NULL, 0, NULL, ev));
}

static void queue_vram_verify(Ctx *c, int chunk) {
  int i = free_readback(c);
  if (i < 0) return;
  Readback *r = &c->rb[i];
  static const uint32_t reset[4] = { 0, 0xFFFFFFFFu, 0, 0 };
  ok(c, c->cl->EnqueueWriteBuffer(c->qa, r->dbuf, CL_FALSE, 0, sizeof(reset), reset, 0, NULL, NULL));
  cl_event ev = NULL;
  vram_pass(c, chunk, 1, r->dbuf, &ev);
  if (c->fatal != CL_SUCCESS) return;
  r->kind = 1;
  r->seed = chunk;
  queue_read(c, r, 16, ev);
}

/* results that are ready, without waiting for the GPU */
static void collect_readbacks(Ctx *c, int wait) {
  GpuStressState *st = c->st;
  for (int i = 0; i < READBACK_RING; i++) {
    Readback *r = &c->rb[i];
    if (!r->busy) continue;
    if (!wait && !ev_done(c, r->ev)) continue;
    if (wait && !ev_done(c, r->ev)) {
      while (event_status(c, r->ev) > CL_COMPLETE) Sleep(1);
      if (!ev_done(c, r->ev)) continue;
    }
    c->cl->ReleaseEvent(r->ev);
    r->ev = NULL;
    r->busy = 0;
    if (c->fatal != CL_SUCCESS) continue;
    if (r->kind == 0) {
      const uint32_t *got = r->host, *ref = c->check_ref[r->seed];
      int bad = 0, first = -1;
      for (int k = 0; k < CHECK_THREADS; k++)
        if (got[k] != ref[k]) { if (first < 0) first = k; bad++; }
      InterlockedIncrement64(&st->checks);
      if (bad) {
        InterlockedIncrement64(&st->core_errors);
        gs_log(st, "Core check: %d wrong result(s) (first at %d)", bad, first);
      }
    } else if (r->kind == 2) {
      InterlockedIncrement64(&st->checks);
      if (r->host[0]) {
        InterlockedIncrement64(&st->core_errors);
        gs_log(st, "Matrix step %d repeated: %u pixel(s) differ (first at %u)", r->seed + 1, r->host[0],
               r->host[1]);
      }
    } else if (r->host[0]) {
      InterlockedAdd64(&st->vram_errors, (LONG64)r->host[0]);
      gs_log(st, "VRAM: %u wrong word(s) in chunk %d at %.1f MB", r->host[0], r->seed,
             (double)r->host[1] * 4.0 / 1048576.0);
    }
  }
  /* repeated AI steps on CUDA */
  while (c->cu) {
    int tag;
    unsigned bad, first;
    if (cu_ai_compared(c->cu, &tag, &bad, &first)) {
      InterlockedIncrement64(&st->checks);
      if (bad) {
        InterlockedIncrement64(&st->core_errors);
        gs_log(st, "Matrix step %d repeated: %u pixel(s) differ (first at %u)", tag + 1, bad, first);
      }
      continue;
    }
    if (!wait || !cu_ai_compare_pending(c->cu) || cu_ai_error(c->cu)) break;
    Sleep(1);
  }
}

/* the frame in SCENE_STRIPS kernel launches, each submitted right away */
static void draw_scene(Ctx *c, float t) {
  const ClApi *cl = c->cl;
  ok(c, cl->SetKernelArg(c->k_scene, 0, sizeof(cl_mem), &c->frame));
  ok(c, cl->SetKernelArg(c->k_scene, 1, sizeof(int), &c->scene_w));
  ok(c, cl->SetKernelArg(c->k_scene, 2, sizeof(int), &c->scene_h));
  ok(c, cl->SetKernelArg(c->k_scene, 5, sizeof(float), &t));
  const size_t lw = c->group, l[2] = { lw, lw };
  for (int s = 0; s < SCENE_STRIPS; s++) {
    const int y0 = c->scene_h * s / SCENE_STRIPS, y1 = c->scene_h * (s + 1) / SCENE_STRIPS;
    if (y1 <= y0) continue;
    const size_t g[2] = { ((size_t)c->scene_w + lw - 1) / lw * lw, ((size_t)(y1 - y0) + lw - 1) / lw * lw };
    ok(c, cl->SetKernelArg(c->k_scene, 3, sizeof(int), &y0));
    ok(c, cl->SetKernelArg(c->k_scene, 4, sizeof(int), &y1));
    ok(c, cl->EnqueueNDRangeKernel(c->qa, c->k_scene, 2, NULL, g, l, 0, NULL, NULL));
    ok(c, cl->Flush(c->qa));
  }
}

/* ---------- preview window -------------------------------------------------- */

static void fmt_hms(wchar_t *out, size_t n, double s) {
  unsigned t = s > 0 ? (unsigned)s : 0u;
  swprintf(out, n, L"%02u:%02u:%02u", t / 3600u, (t / 60u) % 60u, t % 60u);
}

/* statistics panel in the top left corner of dc */
static void draw_hud(Ctx *c, HDC dc) {
  GpuStressState *st = c->st;
  RECT panel = { 8, 8, 8 + HUD_W, 8 + HUD_H };
  HBRUSH bg = CreateSolidBrush(RGB(16, 18, 26));
  FillRect(dc, &panel, bg);
  DeleteObject(bg);
  EnterCriticalSection(&st->cs);
  const double el = st->elapsed_sec, fps = st->fps_now, avg = st->fps_avg;
  const long long fr = st->frames, ce = st->core_errors, ve = st->vram_errors;
  const long long imgs = st->ai_images;
  const double rate = st->ai_rate_now, rate_avg = st->ai_rate_avg;
  const int temp = st->temp_c, mhz = st->core_mhz, phase = st->bench_phase;
  const double pw = st->power_w, load = st->load;
  const unsigned long long vmb = st->vram_tested_mb;
  char adapter[128];
  memcpy(adapter, st->adapter, sizeof(adapter));
  LeaveCriticalSection(&st->cs);

  SetBkMode(dc, TRANSPARENT);
  HGDIOBJ old = SelectObject(dc, c->font);
  const COLORREF white = RGB(235, 235, 235), blue = RGB(110, 200, 255),
                 green = RGB(80, 210, 120), red = RGB(235, 80, 80), amber = RGB(255, 180, 60);
  wchar_t line[160], hms[16], dur[16];
  int y = 18;
  const int x = 20, dy = 24;

  if (c->ai_mode && c->cu)
    swprintf(line, 160, L"%hs  (CUDA, %hs)", adapter, cu_ai_units(c->cu));
  else
    swprintf(line, 160, L"%hs  (OpenCL)", adapter);
  draw_text(dc, x, y, line, blue); y += dy;

  fmt_hms(hms, 16, el);
  if (st->benchmark) {
    fmt_hms(dur, 16, GPUS_BENCH_SEC);
    if (phase == GPUS_PHASE_RENDER_WARMUP)
      swprintf(line, 160, L"Benchmark 1/2, render: warming up   FPS %.0f", fps);
    else if (phase == GPUS_PHASE_RENDER)
      swprintf(line, 160, L"Benchmark 1/2, render %ls / %ls   FPS %.0f   avg %.1f   frames %lld", hms, dur, fps, avg, fr);
    else if (phase == GPUS_PHASE_AI_WARMUP)
      swprintf(line, 160, L"Benchmark 2/2, matrix math: warming up   %.0f steps/s", rate);
    else
      swprintf(line, 160, L"Benchmark 2/2, matrix math %ls / %ls   %.0f steps/s   avg %.1f   images %lld",
               hms, dur, rate, rate_avg, imgs);
  } else if (st->duration_sec > 0) {
    fmt_hms(dur, 16, st->duration_sec);
    swprintf(line, 160, L"Stress test %ls / %ls   FPS %.0f   avg %.1f", hms, dur, fps, avg);
  } else {
    swprintf(line, 160, L"Stress test %ls   FPS %.0f   avg %.1f", hms, fps, avg);
  }
  draw_text(dc, x, y, line, white); y += dy;

  if (c->ai_mode && c->prev_batch > 1)
    swprintf(line, 160, L"%d images %dx%d at once, %d steps", c->prev_batch, GPU_AI_W, GPU_AI_H, GPU_AI_STEPS);
  else if (c->ai_mode)
    swprintf(line, 160, L"%dx%d, %d steps", GPU_AI_W, GPU_AI_H, GPU_AI_STEPS);
  else
    swprintf(line, 160, L"%dx%d", c->scene_w, c->scene_h);
  size_t l = wcslen(line);
  if (temp > 0) l += (size_t)swprintf(line + l, 160 - l, L"   GPU %d \x00B0" L"C", temp);
  if (load >= 0) l += (size_t)swprintf(line + l, 160 - l, L"   load %.0f%%", load);
  if (mhz > 0) l += (size_t)swprintf(line + l, 160 - l, L"   %d MHz", mhz);
  if (pw > 0) swprintf(line + l, 160 - l, L"   %.0f W", pw);
  draw_text(dc, x, y, line, temp >= 85 ? red : (temp >= 75 ? amber : white)); y += dy;

  if (st->mode == GPUS_MODE_SHADER_VRAM && !st->benchmark)
    swprintf(line, 160, L"Errors: core %lld   VRAM %lld   (%llu MB of VRAM tested)", ce, ve, vmb);
  else
    swprintf(line, 160, L"Errors: core %lld", ce);
  draw_text(dc, x, y, line, (ce || ve) ? red : green);
  SelectObject(dc, old);
}

/* the scaled frame on the GPU, its read on the copy queue */
static void queue_preview(Ctx *c, double now) {
  if (c->prev_busy || IsIconic(c->hwnd) || c->win_w <= 0 || c->win_h <= 0) return;
  if (now - c->prev_t < 1.0 / PREVIEW_HZ) return;
  c->prev_t = now;
  const int dw = c->win_w < c->scene_w ? c->win_w : c->scene_w;
  const int dh = c->win_h < c->scene_h ? c->win_h : c->scene_h;
  const ClApi *cl = c->cl;
  const size_t g[2] = { (size_t)dw, (size_t)dh };
  cl_event ev = NULL;
  ok(c, cl->SetKernelArg(c->k_preview, 0, sizeof(cl_mem), &c->frame));
  ok(c, cl->SetKernelArg(c->k_preview, 1, sizeof(int), &c->scene_w));
  ok(c, cl->SetKernelArg(c->k_preview, 2, sizeof(int), &c->scene_h));
  ok(c, cl->SetKernelArg(c->k_preview, 3, sizeof(cl_mem), &c->prev_buf));
  ok(c, cl->SetKernelArg(c->k_preview, 4, sizeof(int), &dw));
  ok(c, cl->SetKernelArg(c->k_preview, 5, sizeof(int), &dh));
  ok(c, cl->EnqueueNDRangeKernel(c->qa, c->k_preview, 2, NULL, g, NULL, 0, NULL, &ev));
  if (c->fatal != CL_SUCCESS) return;
  ok(c, cl->Flush(c->qa));
  ok(c, cl->EnqueueReadBuffer(c->qb, c->prev_buf, CL_FALSE, 0, (size_t)dw * (size_t)dh * 4,
                               c->prev_host, 1, &ev, &c->prev_ev));
  cl->ReleaseEvent(ev);
  cl->Flush(c->qb);
  c->prev_w = dw;
  c->prev_h = dh;
  c->prev_busy = 1;
}

static int ensure_dib(Ctx *c, int w, int h) {
  if (c->dib && c->dib_w == w && c->dib_h == h) return 1;
  if (!c->mem_dc && !(c->mem_dc = CreateCompatibleDC(NULL))) return 0;
  if (c->dib) {
    SelectObject(c->mem_dc, c->dib_old);
    DeleteObject(c->dib);
    c->dib = NULL;
  }
  BITMAPINFO bi;
  memset(&bi, 0, sizeof(bi));
  bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
  bi.bmiHeader.biWidth = w;
  bi.bmiHeader.biHeight = -h; /* top-down, like the frame */
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  c->dib = CreateDIBSection(c->mem_dc, &bi, DIB_RGB_COLORS, &c->dib_bits, NULL, 0);
  if (!c->dib) return 0;
  c->dib_old = (HBITMAP)SelectObject(c->mem_dc, c->dib);
  c->dib_w = w;
  c->dib_h = h;
  return 1;
}

/* layout of the AI window: the current picture (side x side at x0, top),
   finished ones in a 2 x 2 grid of cells beside it; 0 = no room */
static int ai_side(const Ctx *c) {
  int side = c->win_h - (8 + HUD_H + 16) - 40;
  if (side > PREVIEW_MAX) side = PREVIEW_MAX;
  if (side > c->win_w - 32) side = c->win_w - 32;
  return side >= 64 ? side : 0;
}

static int ai_cell(const Ctx *c) {
  int cell = (ai_side(c) - 12) / 2 - 12;
  if (cell > GPU_AI_W) cell = GPU_AI_W;
  return cell;
}

/* a BGRA picture of size x size into dc at w x h: scaled on the GPU to the
   size it is shown at, so normally a plain copy (stretched only for the
   moment after the window was resized) */
static void blit_picture(HDC dc, const uint32_t *px, int size, int x, int y, int w, int h) {
  BITMAPINFO bi;
  memset(&bi, 0, sizeof(bi));
  bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
  bi.bmiHeader.biWidth = size;
  bi.bmiHeader.biHeight = -size;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  if (w == size && h == size) {
    SetDIBitsToDevice(dc, x, y, (DWORD)w, (DWORD)h, 0, 0, 0, (UINT)size, px, &bi, DIB_RGB_COLORS);
  } else {
    SetStretchBltMode(dc, COLORONCOLOR);
    StretchDIBits(dc, x, y, w, h, 0, 0, size, size, px, &bi, DIB_RGB_COLORS, SRCCOPY);
  }
}

static void fill(HDC dc, int x, int y, int w, int h, COLORREF col) {
  RECT r = { x, y, x + w, y + h };
  HBRUSH b = CreateSolidBrush(col);
  FillRect(dc, &r, b);
  DeleteObject(b);
}

/* AI part: the picture being generated with its progress under the
   statistics, the last finished pictures beside it */
static void show_ai(Ctx *c) {
  const int W = c->win_w, Hh = c->win_h;
  if (!ensure_dib(c, W, Hh)) return;
  HDC dc = c->mem_dc;
  fill(dc, 0, 0, W, Hh, RGB(11, 12, 18));
  const int top = 8 + HUD_H + 16, side = ai_side(c), x0 = 16;
  if (side) {
    blit_picture(dc, c->prev_host, c->prev_w, x0, top, side, side);
    /* progress of the picture: step s of GPU_AI_STEPS */
    const int bar = (int)((double)side * (c->prev_step + 1) / GPU_AI_STEPS);
    fill(dc, x0, top + side + 8, side, 6, RGB(40, 44, 58));
    fill(dc, x0, top + side + 8, bar, 6, RGB(110, 200, 255));
    SetBkMode(dc, TRANSPARENT);
    HGDIOBJ old = SelectObject(dc, c->font_small);
    wchar_t t[64];
    if (c->prev_batch > 1)
      swprintf(t, 64, L"Generating %d images: step %d / %d", c->prev_batch, c->prev_step + 1, GPU_AI_STEPS);
    else
      swprintf(t, 64, L"Generating: step %d / %d", c->prev_step + 1, GPU_AI_STEPS);
    draw_text(dc, x0, top + side + 16, t, RGB(170, 175, 190));

    /* finished pictures beside it: the last batch, or the last single
       pictures newest first, in a 2 x 2 grid */
    const int gx = x0 + side + 16, cell = ai_cell(c), fs = 2 * cell + 12;
    if (c->fin_count > 0 && cell >= 48 && gx + fs <= W) {
      draw_text(dc, gx, top - 2, L"Finished", RGB(170, 175, 190));
      const int last = (int)((c->fin_count - 1) % FIN_RING);
      if (c->fin_batch[last] > 1) {
        blit_picture(dc, c->fin_host[last], c->fin_size[last], gx, top + 22, fs, fs);
      } else {
        for (long long i = 0; i < FIN_SHOWN && i < c->fin_count; i++) {
          const int slot = (int)((c->fin_count - 1 - i) % FIN_RING);
          if (c->fin_batch[slot] > 1) break;
          blit_picture(dc, c->fin_host[slot], c->fin_size[slot], gx + (int)(i % 2) * (cell + 12),
                       top + 22 + (int)(i / 2) * (cell + 12), cell, cell);
        }
      }
    }
    SelectObject(dc, old);
  }
  GdiFlush();
  draw_hud(c, dc);
  HDC wdc = GetDC(c->hwnd);
  if (!wdc) return;
  BitBlt(wdc, 0, 0, W, Hh, dc, 0, 0, SRCCOPY);
  ReleaseDC(c->hwnd, wdc);
}

/* 1 = the read of a finished picture (slot 1) or of the preview (slot 0)
   has arrived */
static int arrived(Ctx *c, int slot) {
  int *busy = slot ? &c->fin_busy : &c->prev_busy;
  cl_event *ev = slot ? &c->fin_ev : &c->prev_ev;
  if (!*busy) return 0;
  if (c->cu && c->ai_mode) {
    if (cu_ai_view_busy(c->cu, slot)) return 0;
  } else {
    if (!ev_done(c, *ev)) return 0;
    c->cl->ReleaseEvent(*ev);
    *ev = NULL;
  }
  *busy = 0;
  return c->fatal == CL_SUCCESS && !(c->cu && cu_ai_error(c->cu));
}

/* a preview that has arrived: into the window with the statistics */
static void show_preview(Ctx *c) {
  if (arrived(c, 1)) c->fin_count++;
  if (!arrived(c, 0) || IsIconic(c->hwnd)) return;
  if (c->ai_mode) {
    if (c->win_w > 0 && c->win_h > 0) show_ai(c);
    return;
  }
  const int w = c->prev_w, h = c->prev_h;
  if (!ensure_dib(c, w, h)) return;
  memcpy(c->dib_bits, c->prev_host, (size_t)w * (size_t)h * 4);
  GdiFlush();
  draw_hud(c, c->mem_dc);
  HDC dc = GetDC(c->hwnd);
  if (!dc) return;
  if (w == c->win_w && h == c->win_h) {
    BitBlt(dc, 0, 0, w, h, c->mem_dc, 0, 0, SRCCOPY);
  } else {
    SetStretchBltMode(dc, HALFTONE);
    SetBrushOrgEx(dc, 0, 0, NULL);
    StretchBlt(dc, 0, 0, c->win_w, c->win_h, c->mem_dc, 0, 0, w, h, SRCCOPY);
  }
  ReleaseDC(c->hwnd, dc);
}

/* The Direct3D test of earlier versions kept compiled shaders in
   config\shaders\gpu_<n>.bin next to the program: no longer used. */
static void remove_old_shader_cache(void) {
  char dir[MAX_PATH + 32];
  const DWORD len = GetModuleFileNameA(NULL, dir, MAX_PATH);
  if (len == 0 || len >= MAX_PATH) return;
  char *sep = strrchr(dir, '\\');
  if (!sep) return;
  strcpy(sep, "\\config\\shaders");
  char path[MAX_PATH + 48];
  for (int i = 0; i < 8; i++) {
    snprintf(path, sizeof(path), "%s\\gpu_%d.bin", dir, i);
    DeleteFileA(path);
  }
  RemoveDirectoryA(dir); /* only if nothing else is in it */
}

/* ---------- AI part ---------------------------------------------------------- */

#define AI_PIXELS (GPU_AI_W * GPU_AI_H)
#define AI_V      CU_AI_V /* buffer of a repeated step */

/* buffers: 0 and 1 (a step reads one and writes the other), AI_V */
static cl_mem ai_buf(Ctx *c, int i) { return i == AI_V ? c->ai_v : c->ai_x[i]; }

/* 1 = a CUDA call failed (remembered in cu_err) */
static int cu_failed(Ctx *c) {
  if (c->cu && !c->cu_err) c->cu_err = cu_ai_error(c->cu);
  return c->cu_err != 0;
}

/* pictures number first .. first + n - 1 (a fixed sequence of networks and
   noise, the same on every computer) into buffer x */
static void ai_new_batch(Ctx *c, int x, unsigned first, int n) {
  if (c->cu) {
    cu_ai_new_batch(c->cu, x, first, n);
    return;
  }
  const ClApi *cl = c->cl;
  const size_t gp = (GPU_AI_PARAMS + 255) / 256 * 256, gn = AI_PIXELS;
  cl_mem xb = ai_buf(c, x);
  for (int p = 0; p < n; p++) {
    const cl_uint seed = 0x5EED0000u + first + (cl_uint)p;
    const cl_int end = (p + 1) * AI_PIXELS;
    const size_t off = (size_t)p * AI_PIXELS;
    ok(c, cl->SetKernelArg(c->k_ai_params, 0, sizeof(cl_mem), &c->ai_par[p]));
    ok(c, cl->SetKernelArg(c->k_ai_params, 1, sizeof(seed), &seed));
    ok(c, cl->EnqueueNDRangeKernel(c->qa, c->k_ai_params, 1, NULL, &gp, NULL, 0, NULL, NULL));
    ok(c, cl->SetKernelArg(c->k_ai_noise, 0, sizeof(cl_mem), &xb));
    ok(c, cl->SetKernelArg(c->k_ai_noise, 1, sizeof(seed), &seed));
    ok(c, cl->SetKernelArg(c->k_ai_noise, 2, sizeof(end), &end));
    ok(c, cl->EnqueueNDRangeKernel(c->qa, c->k_ai_noise, 1, &off, &gn, NULL, 0, NULL, NULL));
  }
}

/* step s of the n pictures: in -> out; on OpenCL in AI_STRIPS launches a
   picture */
static void ai_dispatch_step(Ctx *c, int in, int out, int s, int n) {
  if (c->cu) {
    cu_ai_step(c->cu, in, out, s, n);
    return;
  }
  const ClApi *cl = c->cl;
  const cl_int total = n * AI_PIXELS;
  const float ts = gpu_ai_time(s), k = gpu_ai_mix(s);
  cl_kernel kk = c->k_ai_step;
  cl_mem bi = ai_buf(c, in), bo = ai_buf(c, out);
  ok(c, cl->SetKernelArg(kk, 0, sizeof(cl_mem), &bi));
  ok(c, cl->SetKernelArg(kk, 1, sizeof(cl_mem), &bo));
  ok(c, cl->SetKernelArg(kk, 4, sizeof(total), &total));
  ok(c, cl->SetKernelArg(kk, 5, sizeof(ts), &ts));
  ok(c, cl->SetKernelArg(kk, 6, sizeof(k), &k));
  const size_t lw = (size_t)c->ai_nt;
  const int per = AI_PIXELS / AI_STRIPS;
  for (int p = 0; p < n; p++) {
    ok(c, cl->SetKernelArg(kk, 2, sizeof(cl_mem), &c->ai_par[p]));
    for (int r = 0; r < AI_STRIPS; r++) {
      const cl_int p0 = p * AI_PIXELS + per * r;
      const size_t g = (size_t)(per / c->ai_tp) * lw;
      ok(c, cl->SetKernelArg(kk, 3, sizeof(p0), &p0));
      ok(c, cl->EnqueueNDRangeKernel(c->qa, kk, 1, NULL, &g, &lw, 0, NULL, NULL));
      ok(c, cl->Flush(c->qa));
    }
  }
}

/* the step just done (in -> out) once more into AI_V: both results must be
   identical to the bit */
static void queue_ai_verify(Ctx *c, int in, int out, int s, int n) {
  if (c->cu) {
    if (cu_ai_compare_pending(c->cu) < 2) { /* else the results lag behind: skip */
      cu_ai_step(c->cu, in, AI_V, s, n);
      cu_ai_compare(c->cu, out, n, s);
    }
    return;
  }
  const int i = free_readback(c);
  if (i < 0) return;
  Readback *r = &c->rb[i];
  const ClApi *cl = c->cl;
  static const uint32_t reset[4] = { 0, 0xFFFFFFFFu, 0, 0 };
  ok(c, cl->EnqueueWriteBuffer(c->qa, r->dbuf, CL_FALSE, 0, sizeof(reset), reset, 0, NULL, NULL));
  ai_dispatch_step(c, in, AI_V, s, n);
  const cl_int cnt = n * AI_PIXELS;
  const size_t g = (size_t)cnt;
  cl_mem bo = ai_buf(c, out);
  cl_event ev = NULL;
  ok(c, cl->SetKernelArg(c->k_ai_cmp, 0, sizeof(cl_mem), &bo));
  ok(c, cl->SetKernelArg(c->k_ai_cmp, 1, sizeof(cl_mem), &c->ai_v));
  ok(c, cl->SetKernelArg(c->k_ai_cmp, 2, sizeof(cl_mem), &r->dbuf));
  ok(c, cl->SetKernelArg(c->k_ai_cmp, 3, sizeof(cnt), &cnt));
  ok(c, cl->EnqueueNDRangeKernel(c->qa, c->k_ai_cmp, 1, NULL, &g, NULL, 0, NULL, &ev));
  if (c->fatal != CL_SUCCESS) return;
  r->kind = 2;
  r->seed = s;
  queue_read(c, r, 16, ev);
}

/* pictures first .. first + count - 1 of buffer x in a grid of cols x cols,
   size x size, BGRA, made on the GPU and read into host alongside the work:
   slot 0 = the preview, 1 = a finished picture (see arrived) */
static void ai_read_picture(Ctx *c, int slot, int x, int size, int cols, int count, void *host) {
  if (c->cu) {
    cu_ai_view(c->cu, slot, x, size, cols, 0, count, host);
    return;
  }
  const ClApi *cl = c->cl;
  cl_mem src = ai_buf(c, x), dst = slot ? c->ai_fin : c->prev_buf;
  const cl_int first = 0;
  const size_t g[2] = { (size_t)size, (size_t)size };
  cl_event ev = NULL;
  ok(c, cl->SetKernelArg(c->k_ai_view, 0, sizeof(cl_mem), &src));
  ok(c, cl->SetKernelArg(c->k_ai_view, 1, sizeof(cl_mem), &dst));
  ok(c, cl->SetKernelArg(c->k_ai_view, 2, sizeof(int), &size));
  ok(c, cl->SetKernelArg(c->k_ai_view, 3, sizeof(int), &cols));
  ok(c, cl->SetKernelArg(c->k_ai_view, 4, sizeof(int), &first));
  ok(c, cl->SetKernelArg(c->k_ai_view, 5, sizeof(int), &count));
  ok(c, cl->EnqueueNDRangeKernel(c->qa, c->k_ai_view, 2, NULL, g, NULL, 0, NULL, &ev));
  if (c->fatal != CL_SUCCESS) return;
  ok(c, cl->Flush(c->qa));
  ok(c, cl->EnqueueReadBuffer(c->qb, dst, CL_FALSE, 0, (size_t)size * (size_t)size * 4, host, 1, &ev,
                               slot ? &c->fin_ev : &c->prev_ev));
  cl->ReleaseEvent(ev);
  cl->Flush(c->qb);
}

static void queue_ai_preview(Ctx *c, int x, int s, int n, double now) {
  if (c->prev_busy || IsIconic(c->hwnd) || c->win_w <= 0 || c->win_h <= 0) return;
  if (now - c->prev_t < 1.0 / PREVIEW_HZ) return;
  const int side = ai_side(c);
  if (!side) return;
  c->prev_t = now;
  ai_read_picture(c, 0, x, side, gpu_ai_cols(n), n, c->prev_host);
  if (c->fatal != CL_SUCCESS) return;
  c->prev_w = c->prev_h = side;
  c->prev_step = s;
  c->prev_batch = n;
  c->prev_busy = 1;
}

/* a finished picture (or batch), for beside the current one (skipped while
   the previous one is still on its way) */
static void queue_ai_finished(Ctx *c, int x, int n) {
  const int cell = ai_cell(c), size = n > 1 ? 2 * cell + 12 : cell;
  if (c->fin_busy || IsIconic(c->hwnd) || cell < 48) return;
  const int slot = (int)(c->fin_count % FIN_RING);
  ai_read_picture(c, 1, x, size, gpu_ai_cols(n), n, c->fin_host[slot]);
  if (c->fatal != CL_SUCCESS) return;
  c->fin_size[slot] = size;
  c->fin_batch[slot] = n;
  c->fin_busy = 1;
}

/* a mark after the work queued so far; ai_mark_busy: 1 while the GPU has
   not passed it */
static void ai_mark(Ctx *c, int m) {
  if (c->cu) {
    cu_ai_mark(c->cu, m);
    return;
  }
  ok(c, c->cl->EnqueueMarkerWithWaitList(c->qa, 0, NULL, &c->ai_marks[m]));
  ok(c, c->cl->Flush(c->qa));
}

static int ai_mark_busy(Ctx *c, int m) {
  if (c->cu) return cu_ai_mark_busy(c->cu, m);
  cl_event *e = &c->ai_marks[m];
  if (!*e) return 0;
  if (event_status(c, *e) > CL_COMPLETE) return 1;
  ev_done(c, *e);
  c->cl->ReleaseEvent(*e);
  *e = NULL;
  return 0;
}

/* The AI part of the benchmark: batches of pictures one after another, one
   network step of a batch per throttled "frame". The batch grows with the
   speed measured at the start of the warm-up. 1 = measured to the end,
   0 = stopped, -1 = a GPU command failed. */
static int ai_part(Ctx *c) {
  GpuStressState *st = c->st;
  const ClApi *cl = c->cl;
  for (int i = 0; i < FRAME_RING; i++) /* the scene's last frames */
    if (c->marks[i]) { cl->ReleaseEvent(c->marks[i]); c->marks[i] = NULL; }
  while (c->prev_busy) { /* the scene's last preview */
    arrived(c, 0);
    Sleep(1);
  }
  /* a step is short: more of them in flight than frames, so the GPU never
     waits for the window */
  c->ai_mode = 1;
  c->prev_t = -1.0;
  EnterCriticalSection(&st->cs);
  st->bench_phase = GPUS_PHASE_AI_WARMUP;
  st->elapsed_sec = 0.0;
  LeaveCriticalSection(&st->cs);
  gs_log(st, "Matrix part started");

  const double t0 = now_sec(&st->start_qpc);
  double win_t = t0, measure_t0 = t0;
  long long step = 0, measured = 0, win_steps = 0, done_steps = 0, images = 0;
  int s = 0, cur = 0, result = 0, batch = 1, sized = 0;
  int mark_n[AI_RING] = { 0 };   /* pictures of the step behind a mark */
  unsigned pic = 0;              /* number of the first picture of the batch */
  c->prev_batch = 1;
  ai_new_batch(c, 0, pic, batch);

  for (;;) {
    pump();
    if (c->closed || WaitForSingleObject(st->stop_event, 0) == WAIT_OBJECT_0)
      break;
    if (step >= AI_RING - 1) {
      const int m = (int)((step - (AI_RING - 1)) % AI_RING);
      while (ai_mark_busy(c, m)) {
        if (c->closed || WaitForSingleObject(st->stop_event, 0) == WAIT_OBJECT_0) break;
        show_preview(c);
        collect_readbacks(c, 0);
        Sleep(0);
        pump();
      }
      if (ai_mark_busy(c, m)) break; /* stopped while waiting */
      if (st->bench_phase == GPUS_PHASE_AI) measured += mark_n[m];
      win_steps += mark_n[m];
      done_steps += mark_n[m];
    }
    if (c->fatal != CL_SUCCESS || cu_failed(c)) { result = -1; break; }

    const double t = now_sec(&st->start_qpc);
    /* the batch: as many pictures as take a second or two a batch */
    if (!sized && done_steps > 0 && t - t0 >= 0.6) {
      int b = gpu_ai_batch((double)done_steps / (t - t0));
      if (b > c->ai_max_batch) b = c->ai_max_batch;
      sized = 1;
      if (b != batch) { /* drop the picture begun, start a batch */
        pic += (unsigned)batch;
        batch = b;
        s = 0;
        ai_new_batch(c, cur, pic, batch);
      }
    }
    ai_dispatch_step(c, cur, 1 - cur, s, batch);
    if (step % AI_VERIFY_EVERY == AI_VERIFY_EVERY - 1)
      queue_ai_verify(c, cur, 1 - cur, s, batch);
    if (!c->cu && step % CHECK_EVERY == 0) /* (an OpenCL check would slow CUDA down) */
      queue_check(c, (int)((step / CHECK_EVERY) % CHECK_SEEDS));
    cur = 1 - cur;
    queue_ai_preview(c, cur, s, batch, t);
    if (++s == GPU_AI_STEPS) { /* finished: show them, start the next batch */
      queue_ai_finished(c, cur, batch);
      images += batch;
      s = 0;
      pic += (unsigned)batch;
      ai_new_batch(c, cur, pic, batch);
    }
    ai_mark(c, (int)(step % AI_RING));
    mark_n[step % AI_RING] = batch;
    collect_readbacks(c, 0);
    show_preview(c);
    if (c->fatal != CL_SUCCESS || cu_failed(c)) { result = -1; break; }
    step++;

    const double t2 = now_sec(&st->start_qpc);
    if (t2 - win_t >= 0.5) {
      const double rate = win_steps / (t2 - win_t);
      win_steps = 0;
      win_t = t2;
      const int pl = st->bench_phase == GPUS_PHASE_AI ? power_limits() : 0;
      EnterCriticalSection(&st->cs);
      st->ai_rate_now = rate;
      st->ai_images = images;
      if (st->bench_phase == GPUS_PHASE_AI) {
        st->limits |= pl;
        st->elapsed_sec = t2 - measure_t0;
        st->ai_steps = measured;
        st->ai_rate_avg = st->elapsed_sec > 0 ? (double)measured / st->elapsed_sec : 0.0;
      }
      LeaveCriticalSection(&st->cs);
    }
    if (st->bench_phase == GPUS_PHASE_AI_WARMUP && t2 - t0 >= GPUS_BENCH_AI_WARMUP_SEC && sized) {
      const int pl = power_limits();
      EnterCriticalSection(&st->cs);
      st->bench_phase = GPUS_PHASE_AI;
      st->limits |= pl;
      LeaveCriticalSection(&st->cs);
      measure_t0 = t2;
      measured = 0;
    } else if (st->bench_phase == GPUS_PHASE_AI && t2 - measure_t0 >= GPUS_BENCH_SEC) {
      result = 1;
      break;
    }
    if (st->stop_on_error && (st->core_errors > 0 || st->vram_errors > 0))
      break;
  }

  EnterCriticalSection(&st->cs);
  if (st->bench_phase == GPUS_PHASE_AI) {
    const double el = result == 1 ? GPUS_BENCH_SEC : now_sec(&st->start_qpc) - measure_t0;
    st->elapsed_sec = el;
    st->ai_steps = measured;
    st->ai_rate_avg = el > 0 ? (double)measured / el : 0.0;
  }
  st->ai_images = images;
  LeaveCriticalSection(&st->cs);
  return result;
}

/* ---------- engine thread -------------------------------------------------- */

static DWORD WINAPI gpu_main(LPVOID param) {
  GpuStressState *st = (GpuStressState *)param;
  Ctx *c = (Ctx *)calloc(1, sizeof(Ctx));
  enum GpuStressStatus final = GPUS_STATUS_ERROR;
  int device_lost = 0;
  if (!c) goto out;
  c->st = st;
  c->cl = gpu_cl_api();
  c->dev = gpu_cl_device(st->cl_index);

  QueryPerformanceCounter(&st->start_qpc);
  set_status(st, GPUS_STATUS_STARTING);
  c->scene_w = st->benchmark ? 1920 : k_res_w[st->res];
  c->scene_h = st->benchmark ? 1080 : k_res_h[st->res];

  if (!c->cl || !c->dev) {
    gs_log(st, "The selected GPU has no OpenCL device");
    goto done;
  }
  EnterCriticalSection(&st->cs);
  snprintf(st->adapter, sizeof(st->adapter), "%s", c->dev->name);
  st->vram_mb = c->dev->unified ? 0 : (int)(c->dev->global_mem >> 20);
  LeaveCriticalSection(&st->cs);

  remove_old_shader_cache();
  if (!create_window(c))
    goto done;
  paint_message(c, L"Preparing the test...");
  pump();
  if (!create_context(c) || !build_program(c) || !create_resources(c))
    goto done;
  pump();
  if (st->benchmark && !build_ai(c))
    goto done;
  pump();

  if (!build_references(c))
    goto done;

  const int use_vram = !st->benchmark && st->mode == GPUS_MODE_SHADER_VRAM;
  if (use_vram)
    create_vram(c);

  /* the log clock starts with the load: log the setup from here on */
  QueryPerformanceCounter(&st->start_qpc);
  set_status(st, GPUS_STATUS_RUNNING);
  if (st->benchmark)
    gs_log(st, "Benchmark started on %s", st->adapter);
  else
    gs_log(st, "Stress test started on %s, %dx%d", st->adapter, c->scene_w, c->scene_h);
  if (use_vram) {
    if (c->dev->unified)
      gs_log(st, "Integrated GPU: no video memory of its own to test");
    else if (c->vram_n == 0)
      gs_log(st, "Could not allocate video memory for the VRAM test");
    else
      gs_log(st, "VRAM test: %d MB in %d chunks", c->vram_n * (int)(VRAM_CHUNK_BYTES >> 20), c->vram_n);
  }

  long long frame = 0, done_frames = 0, measured = 0, vram_steps = 0;
  long long win_frames = 0;
  double win_t = 0.0, measure_t0 = 0.0;
  int completed = 0;
  st->bench_phase = st->benchmark ? GPUS_PHASE_RENDER_WARMUP : GPUS_PHASE_RENDER;
  EnterCriticalSection(&st->cs);
  st->limits   = 0;
  st->load_sum = 0.0;
  st->load_n   = 0;
  LeaveCriticalSection(&st->cs);

  for (;;) {
    pump();
    if (c->closed || WaitForSingleObject(st->stop_event, 0) == WAIT_OBJECT_0)
      break;

    /* throttle: the frame two frames back must be done */
    if (frame >= FRAME_RING - 1) {
      cl_event *m = &c->marks[(frame - (FRAME_RING - 1)) % FRAME_RING];
      while (*m && event_status(c, *m) > CL_COMPLETE) {
        if (c->closed || WaitForSingleObject(st->stop_event, 0) == WAIT_OBJECT_0) break;
        show_preview(c);
        collect_readbacks(c, 0);
        Sleep(0);
        pump();
      }
      if (*m && event_status(c, *m) > CL_COMPLETE) break; /* stopped while waiting */
      if (*m) {
        ev_done(c, *m);
        c->cl->ReleaseEvent(*m);
        *m = NULL;
      }
      done_frames++;
      if (st->bench_phase == GPUS_PHASE_RENDER) measured++;
      win_frames++;
    }
    if (c->fatal != CL_SUCCESS) { device_lost = 1; break; }

    const double t = now_sec(&st->start_qpc);
    draw_scene(c, (float)t);
    if (frame % CHECK_EVERY == 0)
      queue_check(c, (int)((frame / CHECK_EVERY) % CHECK_SEEDS));
    if (use_vram && c->vram_n > 0) {
      /* fill chunk k, verify it on the next step, then move on */
      const int chunk = (int)((vram_steps / 2) % c->vram_n);
      if ((vram_steps & 1) == 0) {
        c->vram_seed[chunk] = (unsigned)(vram_steps * 0x9E3779B1ull) ^ 0xA5A5A5A5u;
        vram_pass(c, chunk, 0, NULL, NULL);
      } else {
        queue_vram_verify(c, chunk);
        EnterCriticalSection(&st->cs);
        st->vram_tested_mb += VRAM_CHUNK_BYTES >> 20;
        LeaveCriticalSection(&st->cs);
      }
      vram_steps++;
    }
    queue_preview(c, t);
    ok(c, c->cl->EnqueueMarkerWithWaitList(c->qa, 0, NULL, &c->marks[frame % FRAME_RING]));
    ok(c, c->cl->Flush(c->qa));
    collect_readbacks(c, 0);
    show_preview(c);
    if (c->fatal != CL_SUCCESS) { device_lost = 1; break; }
    frame++;

    /* statistics */
    const double t2 = now_sec(&st->start_qpc);
    if (t2 - win_t >= 0.5) {
      const double fps_now = win_frames / (t2 - win_t);
      win_frames = 0;
      win_t = t2;
      EnterCriticalSection(&st->cs);
      st->fps_now = fps_now;
      if (st->bench_phase == GPUS_PHASE_RENDER) {
        if (st->benchmark) st->limits |= power_limits(); /* any moment of the run */
        const double el = st->benchmark ? t2 - measure_t0 : t2;
        st->elapsed_sec = el;
        st->frames = st->benchmark ? measured : done_frames;
        st->fps_avg = el > 0 ? (double)st->frames / el : 0.0;
      } else {
        st->elapsed_sec = 0.0;
      }
      LeaveCriticalSection(&st->cs);
    }

    /* benchmark phases / stress duration */
    if (st->benchmark) {
      if (st->bench_phase == GPUS_PHASE_RENDER_WARMUP && t2 >= GPUS_BENCH_WARMUP_SEC) {
        const int pl = power_limits();
        EnterCriticalSection(&st->cs);
        st->bench_phase = GPUS_PHASE_RENDER;
        st->limits |= pl;
        st->load_sum = 0.0;  /* the load of the measured part only */
        st->load_n   = 0;
        LeaveCriticalSection(&st->cs);
        measure_t0 = t2;
        measured = 0;
      } else if (st->bench_phase == GPUS_PHASE_RENDER && t2 - measure_t0 >= GPUS_BENCH_SEC) {
        completed = 1;
        break;
      }
    } else if (st->duration_sec > 0.0 && t2 >= st->duration_sec) {
      completed = 1;
      break;
    }
    if (st->stop_on_error && (st->core_errors > 0 || st->vram_errors > 0))
      break;
  }

  {
    const double t2 = now_sec(&st->start_qpc);
    EnterCriticalSection(&st->cs);
    if (st->benchmark && st->bench_phase == GPUS_PHASE_RENDER) {
      st->elapsed_sec = t2 - measure_t0;
      if (completed) st->elapsed_sec = GPUS_BENCH_SEC;
      st->frames = measured;
      st->fps_avg = st->elapsed_sec > 0 ? (double)measured / st->elapsed_sec : 0.0;
    } else if (!st->benchmark) {
      st->elapsed_sec = t2;
      st->frames = done_frames;
      st->fps_avg = t2 > 0 ? (double)done_frames / t2 : 0.0;
    }
    LeaveCriticalSection(&st->cs);
  }

  /* benchmark: the scene is measured, the AI part follows */
  if (st->benchmark && completed && !device_lost && c->fatal == CL_SUCCESS &&
      !(st->stop_on_error && st->core_errors > 0)) {
    const int r = ai_part(c);
    if (r < 0) device_lost = 1;
    else if (r == 0) completed = 0;
  }

  /* drain: results of the last checks */
  if (!device_lost) {
    c->cl->Flush(c->qa);
    collect_readbacks(c, 1);
    if (c->fatal != CL_SUCCESS || cu_failed(c)) device_lost = 1;
  }

  const int errors = st->core_errors > 0 || st->vram_errors > 0;
  if (device_lost) {
    if (c->cu_err)
      gs_log(st, "The GPU stopped responding or the driver was reset (CUDA error %d)", c->cu_err);
    else
      gs_log(st, "The GPU stopped responding or the driver was reset (OpenCL error %d)", (int)c->fatal);
    final = GPUS_STATUS_ERROR;
  } else if (st->stop_reason_temp) {
    gs_log(st, "Stopped: GPU temperature %ld C reached the limit", (long)st->stop_reason_temp);
    final = errors ? GPUS_STATUS_FAILED : GPUS_STATUS_TEMP_STOP;
  } else if (errors) {
    gs_log(st, "Finished with %lld core and %lld VRAM error(s)", (long long)st->core_errors,
           (long long)st->vram_errors);
    final = GPUS_STATUS_FAILED;
  } else if (st->benchmark) {
    if (completed) {
      double rp, ap, tp;
      gpu_stress_points(st->frames, st->ai_steps, &rp, &ap, &tp);
      gs_log(st, "Render: %lld frames, %.1f FPS average", (long long)st->frames, st->fps_avg);
      gs_log(st, "Matrix part: %lld steps, %.1f steps/s average", (long long)st->ai_steps, st->ai_rate_avg);
      gs_log(st, "Benchmark done: %.0f points (render %.0f, matrix %.0f)", tp, rp, ap);
      final = GPUS_STATUS_DONE;
    } else {
      gs_log(st, "Benchmark interrupted");
      final = GPUS_STATUS_STOPPED;
    }
  } else if (completed) {
    gs_log(st, "Finished: no errors");
    final = GPUS_STATUS_PASSED;
  } else {
    gs_log(st, c->closed ? "Window closed: no errors" : "Stopped by user: no errors");
    final = GPUS_STATUS_STOPPED;
  }

done:
  if (final == GPUS_STATUS_ERROR && !device_lost && st->log_count == 0)
    gs_log(st, "Could not start the GPU test");
  release_all(c);
  free(c);
out:
  set_status(st, final);
  InterlockedExchange(&st->running, 0);
  return 0;
}

/* ---------- public API ----------------------------------------------------- */

void gpu_stress_points(long long frames, long long ai_steps, double *render, double *ai,
                       double *total) {
  const double r = 1000.0 * (double)frames / GPUS_REF_FRAMES;
  const double a = 1000.0 * (double)ai_steps / GPUS_REF_AI_STEPS;
  if (render) *render = r;
  if (ai) *ai = a;
  if (total) *total = sqrt(r * a);
}

void gpu_stress_init(GpuStressState *st) {
  memset(st, 0, sizeof(*st));
  InitializeCriticalSection(&st->cs);
  st->stop_event = CreateEventA(NULL, TRUE, FALSE, NULL);
  st->status = GPUS_STATUS_IDLE;
  st->temp_c = -1;
  st->load = -1.0;
}

static void gs_join(GpuStressState *st) {
  if (st->thread) {
    WaitForSingleObject(st->thread, INFINITE);
    CloseHandle(st->thread);
    st->thread = NULL;
  }
}

void gpu_stress_shutdown(GpuStressState *st) {
  gpu_stress_stop(st);
  gs_join(st);
  if (st->stop_event) CloseHandle(st->stop_event);
  st->stop_event = NULL;
  DeleteCriticalSection(&st->cs);
}

int gpu_stress_start(GpuStressState *st, int benchmark, int mode, int res, double duration_sec,
                     int stop_on_error, int cl_index) {
  if (!st->stop_event || st->running || !gpu_cl_device(cl_index)) return 0;
  gs_join(st);

  EnterCriticalSection(&st->cs);
  st->benchmark     = benchmark ? 1 : 0;
  st->mode          = (mode >= 0 && mode < GPUS_MODE_COUNT) ? mode : GPUS_MODE_SHADER;
  st->res           = (res >= 0 && res < GPUS_RES_COUNT) ? res : GPUS_RES_1080;
  st->duration_sec  = (!benchmark && duration_sec > 0.0) ? duration_sec : 0.0;
  st->stop_on_error = stop_on_error ? 1 : 0;
  st->cl_index      = cl_index;
  st->elapsed_sec = st->fps_now = st->fps_avg = 0.0;
  st->frames = st->checks = st->core_errors = st->vram_errors = 0;
  st->ai_steps = st->ai_images = 0;
  st->ai_rate_now = st->ai_rate_avg = 0.0;
  st->vram_tested_mb = 0;
  st->bench_phase = 0;
  st->adapter[0] = 0;
  st->ai_units[0] = 0;
  st->log_count = 0;
  st->stop_reason_temp = 0;
  LeaveCriticalSection(&st->cs);

  ResetEvent(st->stop_event);
  st->status  = GPUS_STATUS_STARTING;
  st->running = 1;
  st->thread  = CreateThread(NULL, 0, gpu_main, st, 0, NULL);
  if (!st->thread) {
    st->running = 0;
    st->status = GPUS_STATUS_ERROR;
    return 0;
  }
  return 1;
}

void gpu_stress_stop(GpuStressState *st) {
  if (st->stop_event) SetEvent(st->stop_event);
}

void gpu_stress_stop_temp(GpuStressState *st, int temp_c) {
  InterlockedExchange(&st->stop_reason_temp, temp_c > 0 ? temp_c : 1);
  gpu_stress_stop(st);
}

void gpu_stress_set_sensors(GpuStressState *st, int temp_c, double power_w, int core_mhz,
                            double load) {
  EnterCriticalSection(&st->cs);
  st->temp_c   = temp_c;
  st->power_w  = power_w;
  st->core_mhz = core_mhz;
  st->load     = load;
  /* average load of the measured part: a capped frame rate leaves the GPU idle */
  if (st->running && st->benchmark && load >= 0.0 &&
      (st->bench_phase == GPUS_PHASE_RENDER || st->bench_phase == GPUS_PHASE_AI)) {
    st->load_sum += load;
    st->load_n++;
  }
  LeaveCriticalSection(&st->cs);
}

void gpu_stress_read_ui(GpuStressState *st, GpuStressUi *out) {
  out->running   = (int)st->running;
  out->status    = (enum GpuStressStatus)st->status;
  EnterCriticalSection(&st->cs);
  out->benchmark    = st->benchmark;
  out->mode         = st->mode;
  out->res          = st->res;
  out->duration_sec = st->duration_sec;
  out->elapsed_sec  = st->elapsed_sec;
  out->frames       = st->frames;
  out->fps_now      = st->fps_now;
  out->fps_avg      = st->fps_avg;
  out->ai_steps     = st->ai_steps;
  out->ai_images    = st->ai_images;
  out->ai_rate_now  = st->ai_rate_now;
  out->ai_rate_avg  = st->ai_rate_avg;
  gpu_stress_points(st->frames, st->ai_steps, &out->render_pts, &out->ai_pts, &out->total_pts);
  out->checks       = st->checks;
  out->core_errors  = st->core_errors;
  out->vram_errors  = st->vram_errors;
  out->vram_tested_mb = st->vram_tested_mb;
  out->bench_phase  = st->bench_phase;
  memcpy(out->adapter, st->adapter, sizeof(out->adapter));
  memcpy(out->ai_units, st->ai_units, sizeof(out->ai_units));
  out->vram_mb = st->vram_mb;
  out->load_avg = st->load_n > 0 ? st->load_sum / st->load_n : -1.0;
  out->limits   = st->limits;
  if (out->load_avg >= 0.0 && out->load_avg < GPUS_MIN_BENCH_LOAD)
    out->limits |= GPUS_LIMIT_LOAD;
  int n = st->log_count < GPUS_LOG_LINES ? st->log_count : GPUS_LOG_LINES;
  int first = st->log_count - n;
  for (int i = 0; i < n; i++)
    memcpy(out->log[i], st->log[(first + i) % GPUS_LOG_LINES], GPUS_LOG_LEN);
  out->log_n = n;
  LeaveCriticalSection(&st->cs);
}
