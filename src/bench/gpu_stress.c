/* GPU stress test / benchmark, see gpu_stress.h.

   Frame loop (engine thread, owns the window and the D3D11 device):
     1. throttle: wait for the frame two frames back (event queries), so the
        CPU never queues more than two frames and FPS = GPU throughput;
     2. draw the scene into the off-screen target in horizontal strips with a
        flush after each (keeps every GPU packet short: no TDR on slow GPUs);
     3. a core check dispatch every CHECK_EVERY frames, a VRAM fill or verify
        pass on one chunk per frame (VRAM mode), results read back a few
        frames later without stalling;
     4. scale the scene into the window, write the statistics with GDI on the
        back buffer and present without vsync. */

#define COBJMACROS
#include "gpu_stress.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <stddef.h>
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
#define VRAM_GROUPS      1024           /* 256 threads each                 */
#define READBACK_RING    4
#define QUERY_RING       3
#define HUD_W            720            /* statistics panel, px */
#define HUD_H            112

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

/* ---------- shaders ------------------------------------------------------- */

static const char k_hlsl_vs[] =
  "float4 main(uint id : SV_VertexID) : SV_Position {\n"
  "  float2 p = float2((id << 1) & 2, id & 2);\n"
  "  return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);\n"
  "}\n";

/* raymarched Moebius strip of engraved metal (fbm relief), colour flowing
   along the band, two rays per pixel (anti-aliased): ~15000 noise lookups
   per pixel */
static const char k_hlsl_scene[] =
  "cbuffer C : register(b0) { float time; float2 res; float pad0; };\n"
  "float hash(float3 p) { p = frac(p * 0.3183099 + 0.1); p *= 17.0;\n"
  "  return frac(p.x * p.y * p.z * (p.x + p.y + p.z)); }\n"
  "float noise(float3 x) { float3 i = floor(x); float3 f = frac(x); f = f * f * (3.0 - 2.0 * f);\n"
  "  return lerp(lerp(lerp(hash(i), hash(i + float3(1,0,0)), f.x),\n"
  "                   lerp(hash(i + float3(0,1,0)), hash(i + float3(1,1,0)), f.x), f.y),\n"
  "              lerp(lerp(hash(i + float3(0,0,1)), hash(i + float3(1,0,1)), f.x),\n"
  "                   lerp(hash(i + float3(0,1,1)), hash(i + float3(1,1,1)), f.x), f.y), f.z); }\n"
  "float fbm(float3 p) { float a = 0.5, s = 0.0;\n"
  /* [loop]: an unrolled fbm inlined into every map() call made the shader
     300 KB and took 13 s to compile; the driver unrolls it anyway */
  "  [loop] for (int i = 0; i < 6; i++) { s += a * noise(p); p *= 2.03; a *= 0.5; } return s; }\n"
  "float2 rot(float2 v, float a) { float c = cos(a), s = sin(a); return float2(c*v.x - s*v.y, s*v.x + c*v.y); }\n"
  /* colour along the band: teal -> violet -> gold, period 1 (seamless) */
  "float3 palette(float t) { return 0.5 + 0.5 * cos(6.28318 * (t + float3(0.55, 0.75, 0.95))); }\n"
  /* Moebius strip: around the Y axis at radius 1.1, the cross-section (a thin
     slab with fbm relief) turns by half the angle: one half-twist per loop */
  "float map(float3 p, out float tex, out float ang) {\n"
  /* tilt towards the camera first, then spin about the ring's own axis:
     the ring keeps its tilt and never turns edge-on */
  "  p.yz = rot(p.yz, 0.8 + 0.12 * sin(time * 0.25));\n"
  "  p.xz = rot(p.xz, time * 0.4);\n"
  "  ang = atan2(p.z, p.x);\n"
  "  float2 q = float2(length(p.xz) - 1.15, p.y);\n"
  "  q = rot(q, 0.5 * ang + time * 0.2);\n"
  "  tex = fbm(p * 12.0 + time * 0.15);\n"
  "  float2 b = abs(q) - float2(0.36, 0.035 + 0.025 * tex);\n"
  /* the twist breaks the distance bound: scaled for safe steps */
  "  return 0.7 * (length(max(b, 0.0)) + min(max(b.x, b.y), 0.0)); }\n"
  "float3 shade(float2 px) {\n"
  "  float2 uv = (px * 2.0 - res) / res.y; uv.y = -uv.y;\n"
  "  float3 ro = float3(0, 0, 3.4), rd = normalize(float3(uv, -1.6));\n"
  "  float t = 0.0, tex = 0.0, ang = 0.0, glow = 0.0;\n"
  "  float3 col = lerp(float3(0.015,0.02,0.05), float3(0.06,0.04,0.10), uv.y * 0.5 + 0.5);\n"
  "  [loop] for (int i = 0; i < 160; i++) {\n"
  "    float3 p = ro + rd * t; float d = map(p, tex, ang);\n"
  "    glow += exp(-max(d, 0.0) * 12.0) * 0.010;\n"
  "    if (d < 0.0015) {\n"
  "      float e = 0.002, a, b2;\n"
  "      float3 n = normalize(float3(map(p + float3(e,0,0), a, b2) - map(p - float3(e,0,0), a, b2),\n"
  "                                  map(p + float3(0,e,0), a, b2) - map(p - float3(0,e,0), a, b2),\n"
  "                                  map(p + float3(0,0,e), a, b2) - map(p - float3(0,0,e), a, b2)));\n"
  "      float3 l = normalize(float3(0.5, 0.8, 0.6)), h = normalize(l - rd);\n"
  "      float dif = saturate(dot(n, l));\n"
  "      float spe = pow(saturate(dot(n, h)), 48.0);\n"
  "      float fre = pow(1.0 - saturate(abs(dot(n, rd))), 3.0);\n"
  "      float3 base = palette(ang / 6.28318 + time * 0.03) * (0.45 + 0.55 * tex);\n"
  "      col = base * (0.14 + 0.86 * dif) + spe * 0.85 + fre * float3(0.45, 0.6, 1.0) * 0.5;\n"
  "      break; }\n"
  "    t += d; if (t > 8.0) break; }\n"
  "  col += glow * float3(0.35, 0.45, 1.0);\n"
  "  return saturate(col); }\n"
  "float4 main(float4 pos : SV_Position) : SV_Target {\n"
  "  float3 c = 0.5 * (shade(pos.xy + float2(-0.25, -0.25)) + shade(pos.xy + float2(0.25, 0.25)));\n"
  "  return float4(pow(c, 0.4545), 1.0); }\n";

/* textured rectangle: the scene into the window, the text panel on top */
static const char k_hlsl_blit[] =
  "Texture2D tex : register(t0); SamplerState smp : register(s0);\n"
  "cbuffer B : register(b0) { float2 inv_size; float2 offset; };\n"
  "float4 main(float4 pos : SV_Position) : SV_Target {\n"
  "  return tex.Sample(smp, (pos.xy - offset) * inv_size); }\n";

/* integer + float chains with a known result (reference taken at start) */
static const char k_hlsl_check[] =
  "cbuffer C : register(b0) { uint seed; uint3 pad; };\n"
  "RWStructuredBuffer<uint> outb : register(u0);\n"
  "[numthreads(64,1,1)] void main(uint3 id : SV_DispatchThreadID) {\n"
  "  uint x = id.x * 0x9E3779B9u ^ seed;\n"
  "  float f = (float)(id.x & 1023) * 0.0009765625 + 0.5;\n"
  "  [loop] for (uint i = 0; i < 384; i++) {\n"
  "    x ^= x << 13; x ^= x >> 17; x ^= x << 5; x = x * 0x2545F491u + i;\n"
  "    f = frac(f * 3.71 + (float)(x & 255) * 0.00390625) + 0.25; }\n"
  "  outb[id.x] = x ^ asuint(f); }\n";

/* VRAM: fill a chunk with a pattern, verify it a frame later */
static const char k_hlsl_vram[] =
  "cbuffer V : register(b0) { uint seed; uint words; uint stride; uint pad; };\n"
  "RWByteAddressBuffer buf : register(u0);\n"
  "RWByteAddressBuffer res : register(u1);\n"
  "uint pat(uint i) { uint x = i * 0x9E3779B9u ^ seed; x ^= x >> 16; x *= 0x7FEB352Du;\n"
  "  x ^= x >> 15; x *= 0x846CA68Bu; x ^= x >> 16; return x; }\n"
  "[numthreads(256,1,1)] void fill(uint3 id : SV_DispatchThreadID) {\n"
  "  [loop] for (uint i = id.x; i < words; i += stride) buf.Store(i * 4, pat(i)); }\n"
  "[numthreads(256,1,1)] void verify(uint3 id : SV_DispatchThreadID) {\n"
  "  uint bad = 0, o;\n"
  "  [loop] for (uint i = id.x; i < words; i += stride)\n"
  "    if (buf.Load(i * 4) != pat(i)) { bad++; res.InterlockedMin(4, i, o); }\n"
  "  if (bad) res.InterlockedAdd(0, bad, o); }\n";

typedef HRESULT(WINAPI *PFN_D3DCompile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *,
                                        ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT,
                                        ID3DBlob **, ID3DBlob **);

/* ---------- engine context ------------------------------------------------- */

typedef struct Readback {
  ID3D11Buffer *staging;
  int  busy;
  int  kind;   /* 0 = core check, 1 = VRAM verify */
  int  seed;   /* check seed index / VRAM chunk   */
} Readback;

typedef struct Ctx {
  GpuStressState *st;
  HWND  hwnd;
  int   win_w, win_h, resized;
  volatile LONG closed;

  IDXGIFactory1          *factory;
  IDXGIAdapter1          *adapter;
  ID3D11Device           *dev;
  ID3D11DeviceContext    *ctx;
  IDXGISwapChain         *swap;
  ID3D11RenderTargetView *bb_rtv;

  ID3D11Texture2D          *scene_tex;
  ID3D11RenderTargetView   *scene_rtv;
  ID3D11ShaderResourceView *scene_srv;
  int scene_w, scene_h;

  ID3D11Texture2D          *hud_tex;  /* GDI-compatible statistics panel */
  ID3D11ShaderResourceView *hud_srv;

  ID3D11VertexShader  *vs;
  ID3D11PixelShader   *ps_scene, *ps_blit;
  ID3D11ComputeShader *cs_check, *cs_fill, *cs_verify;
  ID3D11SamplerState  *sampler;
  ID3D11Buffer        *cb;            /* 16 floats / uints, shared */

  ID3D11Buffer              *check_buf;
  ID3D11UnorderedAccessView *check_uav;
  uint32_t                  *check_ref[CHECK_SEEDS];

  ID3D11Buffer              *vram[VRAM_MAX_CHUNKS];
  ID3D11UnorderedAccessView *vram_uav[VRAM_MAX_CHUNKS];
  int                        vram_n;
  ID3D11Buffer              *vres_buf;     /* [errors, first bad word] */
  ID3D11UnorderedAccessView *vres_uav;
  unsigned                   vram_seed[VRAM_MAX_CHUNKS];

  Readback rb[READBACK_RING];
  ID3D11Query *q[QUERY_RING];

  HFONT font;
} Ctx;

#define REL(p) do { if (p) { (p)->lpVtbl->Release(p); (p) = NULL; } } while (0)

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
      c->resized = 1;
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
  return 1;
}

static void pump(void) {
  MSG msg;
  while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
}

/* ---------- device and resources ------------------------------------------- */

static int create_device(Ctx *c) {
  GpuStressState *st = c->st;
  if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&c->factory)))
    return 0;

  IDXGIAdapter1 *a = NULL;
  for (UINT i = 0; IDXGIFactory1_EnumAdapters1(c->factory, i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
    DXGI_ADAPTER_DESC1 d;
    IDXGIAdapter1_GetDesc1(a, &d);
    const int sw = (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
    const int hit = st->has_luid ? (d.AdapterLuid.LowPart == st->luid.LowPart &&
                                    d.AdapterLuid.HighPart == st->luid.HighPart)
                                 : !sw;
    if (hit) {
      c->adapter = a;
      WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, st->adapter, sizeof(st->adapter), NULL, NULL);
      /* the adapter really used: the UI reads the sensors of this GPU */
      EnterCriticalSection(&st->cs);
      st->run_luid = d.AdapterLuid;
      st->run_has_luid = 1;
      LeaveCriticalSection(&st->cs);
      break;
    }
    IDXGIAdapter1_Release(a);
  }
  if (!c->adapter) {
    gs_log(st, "The selected GPU is not available to Direct3D (compute mode?)");
    return 0;
  }
  if (!st->has_luid)
    gs_log(st, "The selected GPU has no Direct3D adapter: the test runs on %s", st->adapter);

  static const D3D_FEATURE_LEVEL fl[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
  D3D_FEATURE_LEVEL got;
  HRESULT hr = D3D11CreateDevice((IDXGIAdapter *)c->adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT, fl, 2, D3D11_SDK_VERSION,
                                 &c->dev, &got, &c->ctx);
  if (FAILED(hr)) /* 11.1 unknown to the runtime: try 11.0 only */
    hr = D3D11CreateDevice((IDXGIAdapter *)c->adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL,
                           D3D11_CREATE_DEVICE_BGRA_SUPPORT, fl + 1, 1, D3D11_SDK_VERSION,
                           &c->dev, &got, &c->ctx);
  if (FAILED(hr)) {
    gs_log(st, "Direct3D 11 device failed (0x%08lX)", (unsigned long)hr);
    return 0;
  }

  DXGI_SWAP_CHAIN_DESC sd;
  memset(&sd, 0, sizeof(sd));
  sd.BufferDesc.Width  = (UINT)c->win_w;
  sd.BufferDesc.Height = (UINT)c->win_h;
  sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  sd.SampleDesc.Count  = 1;
  sd.BufferUsage       = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sd.BufferCount       = 1;
  sd.OutputWindow      = c->hwnd;
  sd.Windowed          = TRUE;
  sd.SwapEffect        = DXGI_SWAP_EFFECT_DISCARD;
  sd.Flags             = 0;
  hr = IDXGIFactory1_CreateSwapChain(c->factory, (IUnknown *)c->dev, &sd, &c->swap);
  if (FAILED(hr)) {
    gs_log(st, "Swap chain failed (0x%08lX)", (unsigned long)hr);
    return 0;
  }
  IDXGIFactory1_MakeWindowAssociation(c->factory, c->hwnd, DXGI_MWA_NO_ALT_ENTER);
  return 1;
}

static int create_bb_rtv(Ctx *c) {
  ID3D11Texture2D *bb = NULL;
  if (FAILED(IDXGISwapChain_GetBuffer(c->swap, 0, &IID_ID3D11Texture2D, (void **)&bb)))
    return 0;
  HRESULT hr = ID3D11Device_CreateRenderTargetView(c->dev, (ID3D11Resource *)bb, NULL, &c->bb_rtv);
  ID3D11Texture2D_Release(bb);
  return SUCCEEDED(hr);
}

static ID3DBlob *compile(Ctx *c, PFN_D3DCompile fn, const char *src, const char *entry,
                         const char *target) {
  ID3DBlob *code = NULL, *err = NULL;
  HRESULT hr = fn(src, strlen(src), "specsviewer", NULL, NULL, entry, target,
                  D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
  if (FAILED(hr)) {
    const char *msg = err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "";
    gs_log(c->st, "Shader %s failed: %.70s", entry, msg);
    REL(err);
    return NULL;
  }
  REL(err);
  return code;
}

static int create_shaders(Ctx *c) {
  HMODULE dll = LoadLibraryExA("d3dcompiler_47.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
  PFN_D3DCompile fn = dll ? (PFN_D3DCompile)(void *)GetProcAddress(dll, "D3DCompile") : NULL;
  if (!fn) {
    gs_log(c->st, "d3dcompiler_47.dll not found");
    return 0;
  }
  static const struct { const char *src, *entry, *target; int kind; size_t off; } list[] = {
    { k_hlsl_vs,    "main",   "vs_5_0", 0, offsetof(Ctx, vs)        },
    { k_hlsl_scene, "main",   "ps_5_0", 1, offsetof(Ctx, ps_scene)  },
    { k_hlsl_blit,  "main",   "ps_5_0", 1, offsetof(Ctx, ps_blit)   },
    { k_hlsl_check, "main",   "cs_5_0", 2, offsetof(Ctx, cs_check)  },
    { k_hlsl_vram,  "fill",   "cs_5_0", 2, offsetof(Ctx, cs_fill)   },
    { k_hlsl_vram,  "verify", "cs_5_0", 2, offsetof(Ctx, cs_verify) },
  };
  int ok = 1;
  for (size_t i = 0; i < sizeof(list) / sizeof(list[0]) && ok; i++) {
    ID3DBlob *b = compile(c, fn, list[i].src, list[i].entry, list[i].target);
    if (!b) { ok = 0; break; }
    const void *code = ID3D10Blob_GetBufferPointer(b);
    const SIZE_T size = ID3D10Blob_GetBufferSize(b);
    void **slot = (void **)((char *)c + list[i].off);
    HRESULT hr;
    if (list[i].kind == 0)
      hr = ID3D11Device_CreateVertexShader(c->dev, code, size, NULL, (ID3D11VertexShader **)slot);
    else if (list[i].kind == 1)
      hr = ID3D11Device_CreatePixelShader(c->dev, code, size, NULL, (ID3D11PixelShader **)slot);
    else
      hr = ID3D11Device_CreateComputeShader(c->dev, code, size, NULL, (ID3D11ComputeShader **)slot);
    ok = SUCCEEDED(hr);
    REL(b);
  }
  FreeLibrary(dll); /* the created shaders do not need the compiler */
  return ok;
}

static ID3D11Buffer *make_buffer(Ctx *c, UINT bytes, UINT bind, D3D11_USAGE usage, UINT cpu,
                                 UINT misc, UINT stride) {
  D3D11_BUFFER_DESC d;
  memset(&d, 0, sizeof(d));
  d.ByteWidth           = bytes;
  d.Usage               = usage;
  d.BindFlags           = bind;
  d.CPUAccessFlags      = cpu;
  d.MiscFlags           = misc;
  d.StructureByteStride = stride;
  ID3D11Buffer *b = NULL;
  if (FAILED(ID3D11Device_CreateBuffer(c->dev, &d, NULL, &b)))
    return NULL;
  return b;
}

static ID3D11UnorderedAccessView *make_raw_uav(Ctx *c, ID3D11Buffer *b, UINT words) {
  D3D11_UNORDERED_ACCESS_VIEW_DESC u;
  memset(&u, 0, sizeof(u));
  u.Format              = DXGI_FORMAT_R32_TYPELESS;
  u.ViewDimension       = D3D11_UAV_DIMENSION_BUFFER;
  u.Buffer.NumElements  = words;
  u.Buffer.Flags        = D3D11_BUFFER_UAV_FLAG_RAW;
  ID3D11UnorderedAccessView *v = NULL;
  if (FAILED(ID3D11Device_CreateUnorderedAccessView(c->dev, (ID3D11Resource *)b, &u, &v)))
    return NULL;
  return v;
}

static int create_resources(Ctx *c) {
  /* off-screen scene target */
  D3D11_TEXTURE2D_DESC td;
  memset(&td, 0, sizeof(td));
  td.Width = (UINT)c->scene_w;
  td.Height = (UINT)c->scene_h;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  if (FAILED(ID3D11Device_CreateTexture2D(c->dev, &td, NULL, &c->scene_tex)) ||
      FAILED(ID3D11Device_CreateRenderTargetView(c->dev, (ID3D11Resource *)c->scene_tex, NULL, &c->scene_rtv)) ||
      FAILED(ID3D11Device_CreateShaderResourceView(c->dev, (ID3D11Resource *)c->scene_tex, NULL, &c->scene_srv)))
    return 0;

  /* statistics panel: GDI draws into it (GDI-compatible needs RT binding) */
  td.Width = HUD_W;
  td.Height = HUD_H;
  td.MiscFlags = D3D11_RESOURCE_MISC_GDI_COMPATIBLE;
  if (SUCCEEDED(ID3D11Device_CreateTexture2D(c->dev, &td, NULL, &c->hud_tex)))
    ID3D11Device_CreateShaderResourceView(c->dev, (ID3D11Resource *)c->hud_tex, NULL, &c->hud_srv);

  D3D11_SAMPLER_DESC sd;
  memset(&sd, 0, sizeof(sd));
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sd.MaxLOD = D3D11_FLOAT32_MAX;
  if (FAILED(ID3D11Device_CreateSamplerState(c->dev, &sd, &c->sampler)))
    return 0;

  c->cb = make_buffer(c, 64, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DEFAULT, 0, 0, 0);

  /* core check output + its readback ring */
  c->check_buf = make_buffer(c, CHECK_THREADS * 4, D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT,
                             0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4);
  if (!c->cb || !c->check_buf)
    return 0;
  {
    D3D11_UNORDERED_ACCESS_VIEW_DESC u;
    memset(&u, 0, sizeof(u));
    u.Format = DXGI_FORMAT_UNKNOWN;
    u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    u.Buffer.NumElements = CHECK_THREADS;
    if (FAILED(ID3D11Device_CreateUnorderedAccessView(c->dev, (ID3D11Resource *)c->check_buf, &u, &c->check_uav)))
      return 0;
  }
  for (int i = 0; i < READBACK_RING; i++) {
    c->rb[i].staging = make_buffer(c, CHECK_THREADS * 4, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ, 0, 0);
    if (!c->rb[i].staging)
      return 0;
  }

  D3D11_QUERY_DESC qd = { D3D11_QUERY_EVENT, 0 };
  for (int i = 0; i < QUERY_RING; i++)
    if (FAILED(ID3D11Device_CreateQuery(c->dev, &qd, &c->q[i])))
      return 0;
  return 1;
}

/* not exported by MinGW's libdxgi (value from dxgi1_4.h) */
static const IID k_iid_IDXGIAdapter3 =
    {0x645967A4, 0x1392, 0x4310, {0xA7, 0x98, 0x80, 0x53, 0xCE, 0x3E, 0x93, 0xFD}};

/* Most of the dedicated memory, within the OS budget for this process. */
static void create_vram(Ctx *c) {
  DXGI_ADAPTER_DESC1 d;
  IDXGIAdapter1_GetDesc1(c->adapter, &d);
  unsigned long long want = (unsigned long long)((double)d.DedicatedVideoMemory * VRAM_SHARE);

  IDXGIAdapter3 *a3 = NULL;
  if (SUCCEEDED(IDXGIAdapter1_QueryInterface(c->adapter, &k_iid_IDXGIAdapter3, (void **)&a3)) && a3) {
    DXGI_QUERY_VIDEO_MEMORY_INFO mi;
    if (SUCCEEDED(IDXGIAdapter3_QueryVideoMemoryInfo(a3, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi)) &&
        mi.Budget > mi.CurrentUsage + (512ull << 20)) {
      unsigned long long room = mi.Budget - mi.CurrentUsage - (512ull << 20);
      if (want > room) want = room;
    }
    IDXGIAdapter3_Release(a3);
  }

  int n = (int)(want / VRAM_CHUNK_BYTES);
  if (n > VRAM_MAX_CHUNKS) n = VRAM_MAX_CHUNKS;
  for (int i = 0; i < n; i++) {
    ID3D11Buffer *b = make_buffer(c, VRAM_CHUNK_BYTES, D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT,
                                  0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0);
    if (!b) break;
    ID3D11UnorderedAccessView *v = make_raw_uav(c, b, VRAM_CHUNK_BYTES / 4);
    if (!v) { ID3D11Buffer_Release(b); break; }
    c->vram[c->vram_n] = b;
    c->vram_uav[c->vram_n] = v;
    c->vram_n++;
  }
  c->vres_buf = make_buffer(c, 16, D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, 0,
                            D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0);
  if (c->vres_buf)
    c->vres_uav = make_raw_uav(c, c->vres_buf, 4);
  if (!c->vres_uav) {
    for (int i = 0; i < c->vram_n; i++) { REL(c->vram_uav[i]); REL(c->vram[i]); }
    c->vram_n = 0;
  }
}

static void release_all(Ctx *c) {
  if (c->ctx) ID3D11DeviceContext_ClearState(c->ctx);
  for (int i = 0; i < VRAM_MAX_CHUNKS; i++) { REL(c->vram_uav[i]); REL(c->vram[i]); }
  REL(c->vres_uav); REL(c->vres_buf);
  for (int i = 0; i < READBACK_RING; i++) REL(c->rb[i].staging);
  for (int i = 0; i < QUERY_RING; i++) REL(c->q[i]);
  for (int i = 0; i < CHECK_SEEDS; i++) { free(c->check_ref[i]); c->check_ref[i] = NULL; }
  REL(c->check_uav); REL(c->check_buf); REL(c->cb); REL(c->sampler);
  REL(c->cs_verify); REL(c->cs_fill); REL(c->cs_check);
  REL(c->ps_blit); REL(c->ps_scene); REL(c->vs);
  REL(c->hud_srv); REL(c->hud_tex);
  REL(c->scene_srv); REL(c->scene_rtv); REL(c->scene_tex);
  REL(c->bb_rtv); REL(c->swap); REL(c->ctx); REL(c->dev); REL(c->adapter); REL(c->factory);
  if (c->font) { DeleteObject(c->font); c->font = NULL; }
  if (c->hwnd) { DestroyWindow(c->hwnd); c->hwnd = NULL; }
  pump();
}

/* ---------- GPU work ------------------------------------------------------- */

static void set_cb(Ctx *c, const void *data) {
  ID3D11DeviceContext_UpdateSubresource(c->ctx, (ID3D11Resource *)c->cb, 0, NULL, data, 0, 0);
}

static void dispatch_check(Ctx *c, int seed_index) {
  uint32_t cb[16] = {0};
  cb[0] = 0xC0FFEE00u + (uint32_t)seed_index * 0x01000193u;
  set_cb(c, cb);
  ID3D11DeviceContext_CSSetShader(c->ctx, c->cs_check, NULL, 0);
  ID3D11DeviceContext_CSSetConstantBuffers(c->ctx, 0, 1, &c->cb);
  ID3D11DeviceContext_CSSetUnorderedAccessViews(c->ctx, 0, 1, &c->check_uav, NULL);
  ID3D11DeviceContext_Dispatch(c->ctx, CHECK_THREADS / 64, 1, 1);
  ID3D11UnorderedAccessView *none = NULL;
  ID3D11DeviceContext_CSSetUnorderedAccessViews(c->ctx, 0, 1, &none, NULL);
}

/* blocking read of the check buffer (references at start only) */
static int read_check_now(Ctx *c, uint32_t *out) {
  ID3D11DeviceContext_CopyResource(c->ctx, (ID3D11Resource *)c->rb[0].staging, (ID3D11Resource *)c->check_buf);
  D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(ID3D11DeviceContext_Map(c->ctx, (ID3D11Resource *)c->rb[0].staging, 0, D3D11_MAP_READ, 0, &m)))
    return 0;
  memcpy(out, m.pData, CHECK_THREADS * 4);
  ID3D11DeviceContext_Unmap(c->ctx, (ID3D11Resource *)c->rb[0].staging, 0);
  return 1;
}

static int build_references(Ctx *c) {
  uint32_t *tmp = (uint32_t *)malloc(CHECK_THREADS * 4);
  if (!tmp) return 0;
  for (int s = 0; s < CHECK_SEEDS; s++) {
    c->check_ref[s] = (uint32_t *)malloc(CHECK_THREADS * 4);
    if (!c->check_ref[s]) { free(tmp); return 0; }
    dispatch_check(c, s);
    if (!read_check_now(c, c->check_ref[s])) { free(tmp); return 0; }
    dispatch_check(c, s);
    if (!read_check_now(c, tmp)) { free(tmp); return 0; }
    if (memcmp(tmp, c->check_ref[s], CHECK_THREADS * 4) != 0) {
      gs_log(c->st, "Reference passes differ: the GPU is unstable even at light load");
      InterlockedIncrement64(&c->st->core_errors);
    }
  }
  free(tmp);
  return 1;
}

static int free_readback(Ctx *c) {
  for (int i = 0; i < READBACK_RING; i++)
    if (!c->rb[i].busy) return i;
  return -1;
}

static void queue_check(Ctx *c, int seed_index) {
  int r = free_readback(c);
  if (r < 0) return; /* readbacks lag behind: skip this check */
  dispatch_check(c, seed_index);
  ID3D11DeviceContext_CopyResource(c->ctx, (ID3D11Resource *)c->rb[r].staging, (ID3D11Resource *)c->check_buf);
  c->rb[r].busy = 1;
  c->rb[r].kind = 0;
  c->rb[r].seed = seed_index;
}

static void vram_pass(Ctx *c, int chunk, int verify) {
  uint32_t cb[16] = {0};
  cb[0] = c->vram_seed[chunk];
  cb[1] = VRAM_CHUNK_BYTES / 4;
  cb[2] = VRAM_GROUPS * 256;
  set_cb(c, cb);
  ID3D11UnorderedAccessView *uav[2] = { c->vram_uav[chunk], c->vres_uav };
  ID3D11DeviceContext_CSSetShader(c->ctx, verify ? c->cs_verify : c->cs_fill, NULL, 0);
  ID3D11DeviceContext_CSSetConstantBuffers(c->ctx, 0, 1, &c->cb);
  ID3D11DeviceContext_CSSetUnorderedAccessViews(c->ctx, 0, 2, uav, NULL);
  ID3D11DeviceContext_Dispatch(c->ctx, VRAM_GROUPS, 1, 1);
  ID3D11UnorderedAccessView *none[2] = { NULL, NULL };
  ID3D11DeviceContext_CSSetUnorderedAccessViews(c->ctx, 0, 2, none, NULL);
}

static void queue_vram_verify(Ctx *c, int chunk) {
  int r = free_readback(c);
  if (r < 0) return;
  const uint32_t reset[4] = { 0, 0xFFFFFFFFu, 0, 0 };
  ID3D11DeviceContext_UpdateSubresource(c->ctx, (ID3D11Resource *)c->vres_buf, 0, NULL, reset, 0, 0);
  vram_pass(c, chunk, 1);
  D3D11_BOX box = { 0, 0, 0, 16, 1, 1 };
  ID3D11DeviceContext_CopySubresourceRegion(c->ctx, (ID3D11Resource *)c->rb[r].staging, 0, 0, 0, 0,
                                            (ID3D11Resource *)c->vres_buf, 0, &box);
  c->rb[r].busy = 1;
  c->rb[r].kind = 1;
  c->rb[r].seed = chunk;
}

/* results that are ready, without waiting for the GPU */
static void collect_readbacks(Ctx *c) {
  GpuStressState *st = c->st;
  for (int i = 0; i < READBACK_RING; i++) {
    Readback *r = &c->rb[i];
    if (!r->busy) continue;
    D3D11_MAPPED_SUBRESOURCE m;
    HRESULT hr = ID3D11DeviceContext_Map(c->ctx, (ID3D11Resource *)r->staging, 0, D3D11_MAP_READ,
                                         D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING || FAILED(hr)) continue;
    if (r->kind == 0) {
      const uint32_t *got = (const uint32_t *)m.pData, *ref = c->check_ref[r->seed];
      int bad = 0, first = -1;
      for (int k = 0; k < CHECK_THREADS; k++)
        if (got[k] != ref[k]) { if (first < 0) first = k; bad++; }
      InterlockedIncrement64(&st->checks);
      if (bad) {
        InterlockedIncrement64(&st->core_errors);
        gs_log(st, "Core check: %d wrong result(s) (first at %d)", bad, first);
      }
    } else {
      const uint32_t *v = (const uint32_t *)m.pData;
      if (v[0]) {
        InterlockedAdd64(&st->vram_errors, (LONG64)v[0]);
        gs_log(st, "VRAM: %u wrong word(s) in chunk %d at %.1f MB", v[0], r->seed,
               (double)v[1] * 4.0 / 1048576.0);
      }
    }
    ID3D11DeviceContext_Unmap(c->ctx, (ID3D11Resource *)r->staging, 0);
    r->busy = 0;
  }
}

static void draw_scene(Ctx *c, float t) {
  float cb[16] = {0};
  cb[0] = t;
  cb[1] = (float)c->scene_w;
  cb[2] = (float)c->scene_h;
  set_cb(c, cb);

  D3D11_VIEWPORT vp = { 0, 0, (float)c->scene_w, (float)c->scene_h, 0, 1 };
  ID3D11DeviceContext_OMSetRenderTargets(c->ctx, 1, &c->scene_rtv, NULL);
  ID3D11DeviceContext_RSSetViewports(c->ctx, 1, &vp);
  ID3D11DeviceContext_IASetPrimitiveTopology(c->ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ID3D11DeviceContext_IASetInputLayout(c->ctx, NULL);
  ID3D11DeviceContext_VSSetShader(c->ctx, c->vs, NULL, 0);
  ID3D11DeviceContext_PSSetShader(c->ctx, c->ps_scene, NULL, 0);
  ID3D11DeviceContext_PSSetConstantBuffers(c->ctx, 0, 1, &c->cb);

  /* horizontal strips, each its own short GPU packet */
  for (int s = 0; s < SCENE_STRIPS; s++) {
    D3D11_RECT r = { 0, c->scene_h * s / SCENE_STRIPS, c->scene_w, c->scene_h * (s + 1) / SCENE_STRIPS };
    ID3D11DeviceContext_RSSetScissorRects(c->ctx, 1, &r);
    ID3D11DeviceContext_Draw(c->ctx, 3, 0);
    ID3D11DeviceContext_Flush(c->ctx);
  }
}

static int ensure_backbuffer(Ctx *c) {
  if (!c->resized) return 1;
  c->resized = 0;
  if (c->win_w <= 0 || c->win_h <= 0) return 1;
  ID3D11DeviceContext_OMSetRenderTargets(c->ctx, 0, NULL, NULL);
  REL(c->bb_rtv);
  if (FAILED(IDXGISwapChain_ResizeBuffers(c->swap, 0, (UINT)c->win_w, (UINT)c->win_h,
                                          DXGI_FORMAT_UNKNOWN, 0)))
    return 0;
  return create_bb_rtv(c);
}

static void fmt_hms(wchar_t *out, size_t n, double s) {
  unsigned t = s > 0 ? (unsigned)s : 0u;
  swprintf(out, n, L"%02u:%02u:%02u", t / 3600u, (t / 60u) % 60u, t % 60u);
}

static void draw_text(HDC dc, int x, int y, const wchar_t *s, COLORREF col) {
  const int n = (int)wcslen(s);
  SetTextColor(dc, RGB(0, 0, 0));
  TextOutW(dc, x + 2, y + 2, s, n);
  SetTextColor(dc, col);
  TextOutW(dc, x, y, s, n);
}

/* Statistics panel: GDI text drawn into its own texture twice a second and
   laid over the scene by the blit shader. Drawing into the back buffer every
   frame would sync the GPU each frame (GetDC) and cost load. */
static void update_hud(Ctx *c) {
  GpuStressState *st = c->st;
  IDXGISurface1 *surf = NULL;
  if (!c->hud_tex ||
      FAILED(ID3D11Texture2D_QueryInterface(c->hud_tex, &IID_IDXGISurface1, (void **)&surf)))
    return;
  HDC dc = NULL;
  ID3D11DeviceContext_OMSetRenderTargets(c->ctx, 0, NULL, NULL);
  if (SUCCEEDED(IDXGISurface1_GetDC(surf, TRUE, &dc))) {
    RECT all = { 0, 0, HUD_W, HUD_H };
    HBRUSH bg = CreateSolidBrush(RGB(16, 18, 26));
    FillRect(dc, &all, bg);
    DeleteObject(bg);
    EnterCriticalSection(&st->cs);
    const double el = st->elapsed_sec, fps = st->fps_now, avg = st->fps_avg;
    const long long fr = st->frames, ce = st->core_errors, ve = st->vram_errors;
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
    int y = 10;
    const int dy = 24;

    swprintf(line, 160, L"%hs", adapter);
    draw_text(dc, 12, y, line, blue); y += dy;

    fmt_hms(hms, 16, el);
    if (st->benchmark) {
      if (phase == 0)
        swprintf(line, 160, L"Benchmark: warming up   FPS %.0f", fps);
      else {
        fmt_hms(dur, 16, GPUS_BENCH_SEC);
        swprintf(line, 160, L"Benchmark %ls / %ls   FPS %.0f   avg %.1f   frames %lld", hms, dur, fps, avg, fr);
      }
    } else if (st->duration_sec > 0) {
      fmt_hms(dur, 16, st->duration_sec);
      swprintf(line, 160, L"Stress test %ls / %ls   FPS %.0f   avg %.1f", hms, dur, fps, avg);
    } else {
      swprintf(line, 160, L"Stress test %ls   FPS %.0f   avg %.1f", hms, fps, avg);
    }
    draw_text(dc, 12, y, line, white); y += dy;

    swprintf(line, 160, L"%dx%d", c->scene_w, c->scene_h);
    size_t l = wcslen(line);
    if (temp > 0) l += (size_t)swprintf(line + l, 160 - l, L"   GPU %d \x00B0" L"C", temp);
    if (load >= 0) l += (size_t)swprintf(line + l, 160 - l, L"   load %.0f%%", load);
    if (mhz > 0) l += (size_t)swprintf(line + l, 160 - l, L"   %d MHz", mhz);
    if (pw > 0) swprintf(line + l, 160 - l, L"   %.0f W", pw);
    draw_text(dc, 12, y, line, temp >= 85 ? red : (temp >= 75 ? amber : white)); y += dy;

    if (st->mode == GPUS_MODE_SHADER_VRAM && !st->benchmark)
      swprintf(line, 160, L"Errors: core %lld   VRAM %lld   (%llu MB of VRAM tested)", ce, ve, vmb);
    else
      swprintf(line, 160, L"Errors: core %lld", ce);
    draw_text(dc, 12, y, line, (ce || ve) ? red : green);

    SelectObject(dc, old);
    IDXGISurface1_ReleaseDC(surf, NULL);
  }
  IDXGISurface1_Release(surf);
}

/* textured rectangle (x, y, w, h) of the window from srv */
static void blit(Ctx *c, ID3D11ShaderResourceView *srv, int x, int y, int w, int h) {
  float cb[4] = { 1.0f / (float)w, 1.0f / (float)h, (float)x, (float)y };
  set_cb(c, cb);
  D3D11_VIEWPORT vp = { (float)x, (float)y, (float)w, (float)h, 0, 1 };
  D3D11_RECT r = { x, y, x + w, y + h };
  ID3D11DeviceContext_RSSetViewports(c->ctx, 1, &vp);
  ID3D11DeviceContext_RSSetScissorRects(c->ctx, 1, &r);
  ID3D11DeviceContext_PSSetShaderResources(c->ctx, 0, 1, &srv);
  ID3D11DeviceContext_Draw(c->ctx, 3, 0);
  ID3D11ShaderResourceView *none = NULL;
  ID3D11DeviceContext_PSSetShaderResources(c->ctx, 0, 1, &none);
}

static void present(Ctx *c) {
  if (IsIconic(c->hwnd) || !c->bb_rtv)
    return; /* minimized: keep the load, skip the window */
  ID3D11DeviceContext_OMSetRenderTargets(c->ctx, 1, &c->bb_rtv, NULL);
  ID3D11DeviceContext_PSSetShader(c->ctx, c->ps_blit, NULL, 0);
  ID3D11DeviceContext_PSSetConstantBuffers(c->ctx, 0, 1, &c->cb);
  ID3D11DeviceContext_PSSetSamplers(c->ctx, 0, 1, &c->sampler);
  blit(c, c->scene_srv, 0, 0, c->win_w, c->win_h);
  if (c->hud_srv)
    blit(c, c->hud_srv, 8, 8, HUD_W, HUD_H); /* 1:1, clipped by the window */
}

/* ---------- engine thread -------------------------------------------------- */

static int rasterizer_scissor(Ctx *c) {
  D3D11_RASTERIZER_DESC rd;
  memset(&rd, 0, sizeof(rd));
  rd.FillMode = D3D11_FILL_SOLID;
  rd.CullMode = D3D11_CULL_NONE;
  rd.ScissorEnable = TRUE;
  rd.DepthClipEnable = TRUE;
  ID3D11RasterizerState *rs = NULL;
  if (FAILED(ID3D11Device_CreateRasterizerState(c->dev, &rd, &rs)))
    return 0;
  ID3D11DeviceContext_RSSetState(c->ctx, rs);
  ID3D11RasterizerState_Release(rs); /* the context keeps a reference */
  return 1;
}

static DWORD WINAPI gpu_main(LPVOID param) {
  GpuStressState *st = (GpuStressState *)param;
  Ctx *c = (Ctx *)calloc(1, sizeof(Ctx));
  enum GpuStressStatus final = GPUS_STATUS_ERROR;
  int device_lost = 0;
  if (!c) goto out;
  c->st = st;

  QueryPerformanceCounter(&st->start_qpc);
  set_status(st, GPUS_STATUS_STARTING);
  c->scene_w = st->benchmark ? 1920 : k_res_w[st->res];
  c->scene_h = st->benchmark ? 1080 : k_res_h[st->res];

  if (!create_window(c) || !create_device(c) || !create_bb_rtv(c))
    goto done;
  { /* a dark window right away instead of a white one while shaders compile */
    const float dark[4] = { 0.02f, 0.025f, 0.05f, 1.0f };
    ID3D11DeviceContext_ClearRenderTargetView(c->ctx, c->bb_rtv, dark);
    IDXGISwapChain_Present(c->swap, 0, 0);
    pump();
  }
  if (!create_shaders(c) || !create_resources(c) || !rasterizer_scissor(c))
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
    if (c->vram_n == 0)
      gs_log(st, "Could not allocate video memory for the VRAM test");
    else
      gs_log(st, "VRAM test: %d MB in %d chunks", c->vram_n * (int)(VRAM_CHUNK_BYTES >> 20), c->vram_n);
  }

  long long frame = 0, done_frames = 0, measured = 0, vram_steps = 0;
  long long win_frames = 0;
  double win_t = 0.0, measure_t0 = 0.0;
  int completed = 0;
  st->bench_phase = st->benchmark ? 0 : 1;
  update_hud(c);

  for (;;) {
    pump();
    if (c->closed || WaitForSingleObject(st->stop_event, 0) == WAIT_OBJECT_0)
      break;

    /* throttle: the frame two frames back must be done */
    if (frame >= QUERY_RING - 1) {
      ID3D11Query *q = c->q[(frame - (QUERY_RING - 1)) % QUERY_RING];
      BOOL ok = FALSE;
      while (ID3D11DeviceContext_GetData(c->ctx, (ID3D11Asynchronous *)q, &ok, sizeof(ok), 0) == S_FALSE) {
        if (c->closed || WaitForSingleObject(st->stop_event, 0) == WAIT_OBJECT_0) break;
        Sleep(0);
        pump();
      }
      done_frames++;
      if (st->bench_phase == 1) measured++;
      win_frames++;
    }

    const double t = now_sec(&st->start_qpc);
    if (!ensure_backbuffer(c)) { device_lost = 1; break; }

    draw_scene(c, (float)t);
    if (frame % CHECK_EVERY == 0)
      queue_check(c, (int)((frame / CHECK_EVERY) % CHECK_SEEDS));
    if (use_vram && c->vram_n > 0) {
      /* fill chunk k, verify it on the next step, then move on */
      const int chunk = (int)((vram_steps / 2) % c->vram_n);
      if ((vram_steps & 1) == 0) {
        c->vram_seed[chunk] = (unsigned)(vram_steps * 0x9E3779B1ull) ^ 0xA5A5A5A5u;
        vram_pass(c, chunk, 0);
      } else {
        queue_vram_verify(c, chunk);
        EnterCriticalSection(&st->cs);
        st->vram_tested_mb += VRAM_CHUNK_BYTES >> 20;
        LeaveCriticalSection(&st->cs);
      }
      vram_steps++;
    }
    collect_readbacks(c);

    present(c);
    ID3D11DeviceContext_End(c->ctx, (ID3D11Asynchronous *)c->q[frame % QUERY_RING]);
    /* minimized: no present, the work is still submitted and throttled */
    HRESULT hr = IsIconic(c->hwnd) ? S_OK : IDXGISwapChain_Present(c->swap, 0, 0);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
      device_lost = 1;
      break;
    }
    if (IsIconic(c->hwnd)) ID3D11DeviceContext_Flush(c->ctx);
    if (FAILED(ID3D11Device_GetDeviceRemovedReason(c->dev))) { device_lost = 1; break; }
    frame++;

    /* statistics */
    const double t2 = now_sec(&st->start_qpc);
    if (t2 - win_t >= 0.5) {
      const double fps_now = win_frames / (t2 - win_t);
      win_frames = 0;
      win_t = t2;
      EnterCriticalSection(&st->cs);
      st->fps_now = fps_now;
      if (st->bench_phase == 1) {
        const double el = st->benchmark ? t2 - measure_t0 : t2;
        st->elapsed_sec = el;
        st->frames = st->benchmark ? measured : done_frames;
        st->fps_avg = el > 0 ? (double)st->frames / el : 0.0;
      } else {
        st->elapsed_sec = 0.0;
      }
      LeaveCriticalSection(&st->cs);
      update_hud(c); /* twice a second: GetDC syncs this small texture only */
    }

    /* benchmark phases / stress duration */
    if (st->benchmark) {
      if (st->bench_phase == 0 && t2 >= GPUS_BENCH_WARMUP_SEC) {
        st->bench_phase = 1;
        measure_t0 = t2;
        measured = 0;
      } else if (st->bench_phase == 1 && t2 - measure_t0 >= GPUS_BENCH_SEC) {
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

  /* drain: results of the last checks */
  if (!device_lost) {
    ID3D11DeviceContext_Flush(c->ctx);
    for (int k = 0; k < 50; k++) {
      collect_readbacks(c);
      int busy = 0;
      for (int i = 0; i < READBACK_RING; i++) busy |= c->rb[i].busy;
      if (!busy) break;
      Sleep(10);
    }
  }

  {
    const double t2 = now_sec(&st->start_qpc);
    EnterCriticalSection(&st->cs);
    if (st->benchmark && st->bench_phase == 1) {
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

  const int errors = st->core_errors > 0 || st->vram_errors > 0;
  if (device_lost) {
    HRESULT why = c->dev ? ID3D11Device_GetDeviceRemovedReason(c->dev) : E_FAIL;
    gs_log(st, "The GPU driver was reset (device removed, 0x%08lX)", (unsigned long)why);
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
      gs_log(st, "Benchmark done: %lld frames, %.1f FPS average", (long long)st->frames, st->fps_avg);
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
                     int stop_on_error, int has_luid, LUID luid) {
  if (!st->stop_event || st->running) return 0;
  gs_join(st);

  EnterCriticalSection(&st->cs);
  st->benchmark     = benchmark ? 1 : 0;
  st->mode          = (mode >= 0 && mode < GPUS_MODE_COUNT) ? mode : GPUS_MODE_SHADER;
  st->res           = (res >= 0 && res < GPUS_RES_COUNT) ? res : GPUS_RES_1080;
  st->duration_sec  = (!benchmark && duration_sec > 0.0) ? duration_sec : 0.0;
  st->stop_on_error = stop_on_error ? 1 : 0;
  st->has_luid      = has_luid;
  st->luid          = luid;
  st->elapsed_sec = st->fps_now = st->fps_avg = 0.0;
  st->frames = st->checks = st->core_errors = st->vram_errors = 0;
  st->vram_tested_mb = 0;
  st->bench_phase = 0;
  st->adapter[0] = 0;
  st->run_has_luid = 0;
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
  out->checks       = st->checks;
  out->core_errors  = st->core_errors;
  out->vram_errors  = st->vram_errors;
  out->vram_tested_mb = st->vram_tested_mb;
  out->bench_phase  = st->bench_phase;
  memcpy(out->adapter, st->adapter, sizeof(out->adapter));
  out->run_luid     = st->run_luid;
  out->run_has_luid = st->run_has_luid;
  int n = st->log_count < GPUS_LOG_LINES ? st->log_count : GPUS_LOG_LINES;
  int first = st->log_count - n;
  for (int i = 0; i < n; i++)
    memcpy(out->log[i], st->log[(first + i) % GPUS_LOG_LINES], GPUS_LOG_LEN);
  out->log_n = n;
  LeaveCriticalSection(&st->cs);
}
