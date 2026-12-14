// fps_etw.c
// Frame rate per process from ETW Present events (see fps_etw.h).
//
// Sources, by priority. A game is measured by the first one it emits, so a
// frame seen by several layers (DXGI Present -> kernel Present) counts once:
//   1. Microsoft-Windows-DXGI     event 42  Present start   (D3D10/11/12)
//   2. Microsoft-Windows-D3D9     event 1   Present start   (D3D9)
//   3. Microsoft-Windows-DxgKrnl  event 184 Present         (OpenGL, Vulkan,
//                                                           older blit paths)
//   4. Microsoft-Windows-DxgKrnl  event 171 PresentHistory  (flip-model
//                                                           presents of the
//                                                           other APIs)
//   5. Microsoft-Windows-DxgKrnl  event 215 PresentHistoryDetailed
#include "fps_etw.h"
#include <evntrace.h>
#include <evntcons.h>
#include <stddef.h>
#include <string.h>

#ifndef INVALID_PROCESSTRACE_HANDLE
#define INVALID_PROCESSTRACE_HANDLE ((TRACEHANDLE)INVALID_HANDLE_VALUE)
#endif

/* {CA11C036-0102-4A2D-A6AD-F03CFED5D3C9} */
static const GUID k_dxgi =
  {0xCA11C036, 0x0102, 0x4A2D, {0xA6, 0xAD, 0xF0, 0x3C, 0xFE, 0xD5, 0xD3, 0xC9}};
/* {783ACA0A-790E-4D7F-8451-AA850511C6B9} */
static const GUID k_d3d9 =
  {0x783ACA0A, 0x790E, 0x4D7F, {0x84, 0x51, 0xAA, 0x85, 0x05, 0x11, 0xC6, 0xB9}};
/* {802EC45A-1E99-4B83-9920-87C98277BA9D} */
static const GUID k_dxgkrnl =
  {0x802EC45A, 0x1E99, 0x4B83, {0x99, 0x20, 0x87, 0xC9, 0x82, 0x77, 0xBA, 0x9D}};

#define KW_DXGI_EVENTS     0x2ull
#define KW_D3D9_EVENTS     0x2ull
#define KW_DXGKRNL_PRESENT 0x8000000ull

enum { SRC_DXGI, SRC_D3D9, SRC_KMT, SRC_PH, SRC_PHD, SRC_COUNT };

#define SESSION_NAME L"SpecsViewer FPS"
#define MAX_PROCS    32
#define RING         256   /* timestamps kept per source */
#define WINDOW_SEC   1.0   /* frame rate over the last second */
#define STALE_SEC    2.5   /* events arrive up to ~1 s late (buffer flush) */

typedef struct {
  LONGLONG t[RING];
  int      head;  /* next slot */
  int      n;
} Ring;

typedef struct {
  DWORD    pid;
  LONGLONG last;  /* newest event of any source, for eviction */
  Ring     src[SRC_COUNT];
} Proc;

typedef struct {
  EVENT_TRACE_PROPERTIES p;
  WCHAR name[64];
} Props;

static CRITICAL_SECTION g_cs;
static int              g_cs_ready;
static Proc             g_procs[MAX_PROCS];
static TRACEHANDLE      g_session;
static TRACEHANDLE      g_trace = INVALID_PROCESSTRACE_HANDLE;
static HANDLE           g_thread;
static LONGLONG         g_freq;

/* ── recording ───────────────────────────────────────────────────────────── */

static void record(DWORD pid, int src, LONGLONG t) {
  EnterCriticalSection(&g_cs);
  Proc *p = NULL, *oldest = &g_procs[0];
  for (int i = 0; i < MAX_PROCS; i++) {
    if (g_procs[i].pid == pid) { p = &g_procs[i]; break; }
    if (g_procs[i].last < oldest->last) oldest = &g_procs[i];
  }
  if (!p) { /* new process: reuse the quietest slot */
    p = oldest;
    memset(p, 0, sizeof(*p));
    p->pid = pid;
  }
  Ring *r = &p->src[src];
  r->t[r->head] = t;
  r->head = (r->head + 1) % RING;
  if (r->n < RING) r->n++;
  if (t > p->last) p->last = t;
  LeaveCriticalSection(&g_cs);
}

static void WINAPI on_event(PEVENT_RECORD e) {
  const EVENT_HEADER *h = &e->EventHeader;
  const USHORT id = h->EventDescriptor.Id;
  int src = -1;
  if (IsEqualGUID(&h->ProviderId, &k_dxgi)) {
    if (id == 42) src = SRC_DXGI;
  } else if (IsEqualGUID(&h->ProviderId, &k_d3d9)) {
    if (id == 1) src = SRC_D3D9;
  } else if (IsEqualGUID(&h->ProviderId, &k_dxgkrnl)) {
    if      (id == 184) src = SRC_KMT;
    else if (id == 171) src = SRC_PH;
    else if (id == 215) src = SRC_PHD;
  }
  if (src >= 0 && h->ProcessId != 0 && h->ProcessId != (ULONG)-1)
    record(h->ProcessId, src, h->TimeStamp.QuadPart);
}

static DWORD WINAPI trace_thread(LPVOID arg) {
  (void)arg;
  ProcessTrace(&g_trace, 1, NULL, NULL); /* returns when the session stops */
  return 0;
}

/* ── session ─────────────────────────────────────────────────────────────── */

static void props_init(Props *s) {
  memset(s, 0, sizeof(*s));
  s->p.Wnode.BufferSize    = sizeof(*s);
  s->p.Wnode.ClientContext = 1;            /* QueryPerformanceCounter time */
  s->p.Wnode.Flags         = WNODE_FLAG_TRACED_GUID;
  s->p.LogFileMode         = EVENT_TRACE_REAL_TIME_MODE;
  s->p.BufferSize          = 64;           /* KB */
  s->p.MinimumBuffers      = 4;
  s->p.MaximumBuffers      = 32;
  s->p.FlushTimer          = 1;            /* s: deliver at least once a second */
  s->p.LoggerNameOffset    = offsetof(Props, name);
}

static void session_stop_by_name(void) {
  Props s;
  props_init(&s);
  ControlTraceW(0, SESSION_NAME, &s.p, EVENT_TRACE_CONTROL_STOP);
}

static void enable(const GUID *g, ULONGLONG kw) {
  EnableTraceEx2(g_session, g, EVENT_CONTROL_CODE_ENABLE_PROVIDER,
                 TRACE_LEVEL_INFORMATION, kw, 0, 0, NULL);
}

int fps_running(void) { return g_thread != NULL; }

int fps_start(void) {
  if (g_thread) return 1;
  if (!g_cs_ready) { InitializeCriticalSection(&g_cs); g_cs_ready = 1; }
  LARGE_INTEGER f;
  QueryPerformanceFrequency(&f);
  g_freq = f.QuadPart;
  memset(g_procs, 0, sizeof(g_procs));

  /* a session left over by a killed SpecsViewer keeps the name taken */
  session_stop_by_name();

  Props s;
  props_init(&s);
  if (StartTraceW(&g_session, SESSION_NAME, &s.p) != ERROR_SUCCESS) {
    g_session = 0;  /* not elevated, or ETW refused */
    return 0;
  }
  enable(&k_dxgi,    KW_DXGI_EVENTS);
  enable(&k_d3d9,    KW_D3D9_EVENTS);
  enable(&k_dxgkrnl, KW_DXGKRNL_PRESENT);

  EVENT_TRACE_LOGFILEW lf;
  memset(&lf, 0, sizeof(lf));
  lf.LoggerName          = (LPWSTR)SESSION_NAME;
  lf.ProcessTraceMode    = PROCESS_TRACE_MODE_REAL_TIME |
                           PROCESS_TRACE_MODE_EVENT_RECORD |
                           PROCESS_TRACE_MODE_RAW_TIMESTAMP;
  lf.EventRecordCallback = on_event;
  g_trace = OpenTraceW(&lf);
  if (g_trace == INVALID_PROCESSTRACE_HANDLE) {
    fps_stop();
    return 0;
  }
  g_thread = CreateThread(NULL, 0, trace_thread, NULL, 0, NULL);
  if (!g_thread) {
    fps_stop();
    return 0;
  }
  return 1;
}

void fps_stop(void) {
  if (g_session) {
    Props s;
    props_init(&s);
    ControlTraceW(g_session, NULL, &s.p, EVENT_TRACE_CONTROL_STOP);
    g_session = 0;
  }
  if (g_trace != INVALID_PROCESSTRACE_HANDLE) {
    CloseTrace(g_trace);
    g_trace = INVALID_PROCESSTRACE_HANDLE;
  }
  if (g_thread) {
    WaitForSingleObject(g_thread, 3000);
    CloseHandle(g_thread);
    g_thread = NULL;
  }
}

/* ── reading ─────────────────────────────────────────────────────────────── */

int fps_read(DWORD pid, double *fps, double *frame_ms) {
  if (!g_thread || !pid) return 0;
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  const LONGLONG stale  = (LONGLONG)(STALE_SEC  * (double)g_freq);
  const LONGLONG window = (LONGLONG)(WINDOW_SEC * (double)g_freq);
  int ok = 0;

  EnterCriticalSection(&g_cs);
  for (int i = 0; i < MAX_PROCS && !ok; i++) {
    const Proc *p = &g_procs[i];
    if (p->pid != pid) continue;
    for (int s = 0; s < SRC_COUNT; s++) {
      const Ring *r = &p->src[s];
      if (r->n < 2) continue;
      const LONGLONG newest = r->t[(r->head - 1 + RING) % RING];
      if (now.QuadPart - newest > stale) continue;
      /* frames within the last second before the newest one */
      int k = 1;
      LONGLONG first = newest;
      while (k < r->n) {
        const LONGLONG t = r->t[(r->head - 1 - k + 2 * RING) % RING];
        if (newest - t > window) break;
        first = t;
        k++;
      }
      if (k < 2 || newest <= first) continue;
      const double sec = (double)(newest - first) / (double)g_freq;
      const double f   = (double)(k - 1) / sec;
      if (fps)      *fps      = f;
      if (frame_ms) *frame_ms = 1000.0 / f;
      ok = 1;
      break;
    }
  }
  LeaveCriticalSection(&g_cs);
  return ok;
}
