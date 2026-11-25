/* RAM stress / stability test, see ram_stress.h.

   Every check regenerates the expected value from the block seed and the
   word index, so nothing but the tested memory holds the data. Blocks are
   64 MB, far larger than any CPU cache: the reads after a full pass come from
   DRAM. Compiler barriers keep the write and the verify passes apart. */

#include "ram_stress.h"
#include "stability.h" /* stab_whea_count_since */

#include <process.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------- parameters ---------------------------------------------------- */

#define RAM_BLOCK_BYTES   (64ull << 20)   /* unit of work, checked between stops  */
#define RAM_CHUNK_BLOCKS  4               /* allocation granule: 256 MB           */
#define RAM_KEEP_FREE     (768ull << 20)  /* left to Windows and other programs   */
#define RAM_MAX_CHUNKS    4096            /* 1 TB                                 */
#define RAM_WHEA_POLL_SEC 5.0

static const char *k_test_name[RAM_TEST_COUNT] = {
  "Mixed", "Random data", "Moving inversions", "Address", "Bit patterns", "Block copy"
};

static const char *k_test_desc[RAM_TEST_COUNT] = {
  "All patterns in turn: data, addressing and bandwidth errors.",
  "Pseudo-random data written and read back, then its inverse.",
  "Pattern and its inverse, walked up and down the memory.",
  "Every word holds its own address: catches addressing faults.",
  "Checkerboard, walking ones and zeros: neighbouring bit faults.",
  "Large block copies at full bandwidth, verified afterwards."
};

static const int k_amount_pct[RAM_AMOUNT_COUNT] = { 50, 70, 85, 90 };
static const char *k_amount_name[RAM_AMOUNT_COUNT] = {
  "50% of free", "70% of free", "85% of free", "90% of free"
};

const char *ram_test_name(int test) {
  return (test >= 0 && test < RAM_TEST_COUNT) ? k_test_name[test] : "";
}
const char *ram_test_description(int test) {
  return (test >= 0 && test < RAM_TEST_COUNT) ? k_test_desc[test] : "";
}
const char *ram_amount_name(int amount) {
  return (amount >= 0 && amount < RAM_AMOUNT_COUNT) ? k_amount_name[amount] : "";
}

/* ---------- helpers ------------------------------------------------------- */

static inline uint64_t mix64(uint64_t x) {
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

#define BARRIER() __asm__ __volatile__("" ::: "memory")

/* first wrong word of a kernel run */
typedef struct RamCheck {
  uint64_t bad;      /* wrong words */
  size_t   idx;      /* first one   */
  uint64_t expected;
  uint64_t got;
} RamCheck;

static inline void check_word(RamCheck *c, const uint64_t *p, size_t i, uint64_t exp) {
  uint64_t g = p[i];
  if (__builtin_expect(g != exp, 0)) {
    if (!c->bad) { c->idx = i; c->expected = exp; c->got = g; }
    c->bad++;
  }
}

/* ---------- kernels ------------------------------------------------------- */
/* Each kernel makes several full passes over the block (n 64-bit words). */

__attribute__((noinline))
static void k_random(uint64_t *p, size_t n, uint64_t seed, RamCheck *c) {
  for (size_t i = 0; i < n; i++) p[i] = mix64(seed + i);
  BARRIER();
  for (size_t i = 0; i < n; i++) {          /* verify, then store the inverse */
    uint64_t v = mix64(seed + i);
    check_word(c, p, i, v);
    p[i] = ~v;
  }
  BARRIER();
  for (size_t i = 0; i < n; i++) check_word(c, p, i, ~mix64(seed + i));
}

__attribute__((noinline))
static void k_movinv(uint64_t *p, size_t n, uint64_t seed, RamCheck *c) {
  const uint64_t a = mix64(seed), b = ~a;
  for (size_t i = 0; i < n; i++) p[i] = a;
  BARRIER();
  for (size_t i = 0; i < n; i++) { check_word(c, p, i, a); p[i] = b; }   /* up   */
  BARRIER();
  for (size_t i = n; i-- > 0;)    { check_word(c, p, i, b); p[i] = a; }   /* down */
  BARRIER();
  for (size_t i = 0; i < n; i++) check_word(c, p, i, a);
}

__attribute__((noinline))
static void k_address(uint64_t *p, size_t n, uint64_t seed, RamCheck *c) {
  const uint64_t salt = seed & 0xFFFF000000000000ull; /* keeps the address bits */
  for (size_t i = 0; i < n; i++) p[i] = (uint64_t)(uintptr_t)&p[i] ^ salt;
  BARRIER();
  for (size_t i = 0; i < n; i++) {
    uint64_t v = (uint64_t)(uintptr_t)&p[i] ^ salt;
    check_word(c, p, i, v);
    p[i] = ~v;
  }
  BARRIER();
  for (size_t i = 0; i < n; i++) check_word(c, p, i, ~((uint64_t)(uintptr_t)&p[i] ^ salt));
}

static uint64_t bit_pattern(unsigned pass) {
  static const uint64_t fixed[] = {
    0x5555555555555555ull, 0x3333333333333333ull, 0x0F0F0F0F0F0F0F0Full,
    0x00FF00FF00FF00FFull, 0x0000FFFF0000FFFFull, 0x00000000FFFFFFFFull,
  };
  const unsigned nf = (unsigned)(sizeof(fixed) / sizeof(fixed[0]));
  unsigned k = pass % (nf + 128u);
  if (k < nf) return fixed[k];
  k -= nf;
  return (k < 64u) ? (1ull << k) : ~(1ull << (k - 64u)); /* walking 1, walking 0 */
}

/* checkerboard: neighbouring words hold the pattern and its inverse */
__attribute__((noinline))
static void k_bits(uint64_t *p, size_t n, unsigned pass, RamCheck *c) {
  const uint64_t a = bit_pattern(pass), b = ~a;
  for (size_t i = 0; i < n; i++) p[i] = (i & 1) ? b : a;
  BARRIER();
  for (size_t i = 0; i < n; i++) {
    const uint64_t v = (i & 1) ? b : a;
    check_word(c, p, i, v);
    p[i] = ~v;
  }
  BARRIER();
  for (size_t i = 0; i < n; i++) check_word(c, p, i, (i & 1) ? a : b);
}

/* half -> other half with memcpy (streaming), both directions */
__attribute__((noinline))
static void k_copy(uint64_t *p, size_t n, uint64_t seed, RamCheck *c) {
  const size_t h = n / 2;
  uint64_t *lo = p, *hi = p + h;

  /* indices are relative to the block start (p), for the error log */
  for (size_t i = 0; i < h; i++) lo[i] = mix64(seed + i);
  BARRIER();
  memcpy(hi, lo, h * sizeof(uint64_t));
  BARRIER();
  for (size_t i = 0; i < h; i++) check_word(c, p, h + i, mix64(seed + i));

  const uint64_t s2 = ~seed;
  for (size_t i = 0; i < h; i++) hi[i] = mix64(s2 + i);
  BARRIER();
  memcpy(lo, hi, h * sizeof(uint64_t));
  BARRIER();
  for (size_t i = 0; i < h; i++) check_word(c, p, i, mix64(s2 + i));
}

enum { KIND_RANDOM = 0, KIND_MOVINV, KIND_ADDRESS, KIND_BITS, KIND_COPY, KIND_COUNT };

static const char *kind_name(int k) {
  static const char *n[KIND_COUNT] = { "Random data", "Moving inv.", "Address", "Bit patterns", "Block copy" };
  return (k >= 0 && k < KIND_COUNT) ? n[k] : "";
}

/* ---------- state helpers ------------------------------------------------- */

static double ram_now_sec(const RamStressState *st) {
  LARGE_INTEGER f, now;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&now);
  return (double)(now.QuadPart - st->start_qpc.QuadPart) / (double)f.QuadPart;
}

static void ram_log(RamStressState *st, const char *fmt, ...) {
  char msg[RAM_LOG_LEN - 12];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);

  unsigned t = (unsigned)ram_now_sec(st);
  EnterCriticalSection(&st->cs);
  char *line = st->log[st->log_count % RAM_LOG_LINES];
  snprintf(line, RAM_LOG_LEN, "[%02u:%02u:%02u] %s", (t / 3600u) % 100u, (t / 60u) % 60u, t % 60u, msg);
  st->log_count++;
  LeaveCriticalSection(&st->cs);
}

static void ram_set_status(RamStressState *st, enum RamStatus s) {
  InterlockedExchange(&st->status, (LONG)s);
}

/* ---------- workers ------------------------------------------------------- */

typedef struct RamBlock {
  uint64_t *p;
  size_t    words;
  int       index;  /* position in the tested memory, for the log */
} RamBlock;

typedef struct RamWorker {
  RamStressState *st;
  int       index;
  int       kinds[KIND_COUNT];
  int       nkinds;
  RamBlock *blocks;  /* this thread's blocks */
  int       nblocks;
} RamWorker;

static void report_error(RamStressState *st, int kind, const RamBlock *b, const RamCheck *c) {
  InterlockedAdd64(&st->total_errors, (LONG64)c->bad);

  /* read the word again: still wrong = the stored value is wrong,
     now right = the earlier read returned wrong data */
  const volatile uint64_t *w = b->p;
  const int read_err = (w[c->idx] == c->expected);

  const uint64_t diff = c->expected ^ c->got;
  const int nbits = __builtin_popcountll(diff);
  const double gb = ((double)b->index * (double)RAM_BLOCK_BYTES +
                     (double)c->idx * 8.0) / (1024.0 * 1024.0 * 1024.0);
  char bits[48];
  if (nbits == 1)
    snprintf(bits, sizeof(bits), "bit %d", __builtin_ctzll(diff));
  else
    snprintf(bits, sizeof(bits), "%d bits", nbits);

  ram_log(st, "%s: %llu wrong word(s) at %.2f GB, %s%s", kind_name(kind),
          (unsigned long long)c->bad, gb, bits, read_err ? " (read error)" : "");
  if (st->stop_on_error) SetEvent(st->stop_event);
}

static unsigned __stdcall ram_worker(void *arg) {
  RamWorker *w = (RamWorker *)arg;
  RamStressState *st = w->st;

  for (unsigned pass = 0;; pass++) {
    /* threads start at different kinds: memory sees a mix at all times */
    const int kind = w->kinds[(pass + (unsigned)w->index) % (unsigned)w->nkinds];
    for (int j = 0; j < w->nblocks; j++) {
      if (WaitForSingleObject(st->stop_event, 0) == WAIT_OBJECT_0) return 0;

      const RamBlock *b = &w->blocks[j];
      const uint64_t seed = mix64(((uint64_t)pass << 32) ^ (uint64_t)b->index * 0x9E37ull);
      RamCheck c;
      memset(&c, 0, sizeof(c));
      switch (kind) {
      case KIND_RANDOM:  k_random(b->p, b->words, seed, &c);  break;
      case KIND_MOVINV:  k_movinv(b->p, b->words, seed, &c);  break;
      case KIND_ADDRESS: k_address(b->p, b->words, seed, &c); break;
      case KIND_BITS:    k_bits(b->p, b->words, pass / (unsigned)w->nkinds, &c); break;
      default:           k_copy(b->p, b->words, seed, &c);    break;
      }
      if (c.bad) report_error(st, kind, b, &c);
      InterlockedIncrement64(&st->blocks_done);
    }
  }
}

/* ---------- controller ---------------------------------------------------- */

static int build_kinds(int test, int *kinds) {
  switch (test) {
  case RAM_TEST_RANDOM:  kinds[0] = KIND_RANDOM;  return 1;
  case RAM_TEST_MOVINV:  kinds[0] = KIND_MOVINV;  return 1;
  case RAM_TEST_ADDRESS: kinds[0] = KIND_ADDRESS; return 1;
  case RAM_TEST_BITS:    kinds[0] = KIND_BITS;    return 1;
  case RAM_TEST_COPY:    kinds[0] = KIND_COPY;    return 1;
  default:
    for (int k = 0; k < KIND_COUNT; k++) kinds[k] = k;
    return KIND_COUNT;
  }
}

static int logical_count(void) {
  int n = 0;
  WORD ng = GetActiveProcessorGroupCount();
  for (WORD g = 0; g < ng; g++) n += (int)GetActiveProcessorCount(g);
  return n < 1 ? 1 : (n > 256 ? 256 : n);
}

static DWORD WINAPI ram_main(LPVOID param) {
  RamStressState *st = (RamStressState *)param;
  enum RamStatus final = RAM_STATUS_ERROR;
  void     **chunks  = NULL;
  int        nchunks = 0;
  RamBlock  *blocks  = NULL;
  RamWorker *workers = NULL;
  HANDLE    *threads = NULL;
  int        nthr    = 0;
  int        start_failed = 0;
  int        ws_raised = 0;
  SIZE_T     ws_min = 0, ws_max = 0;
  HANDLE     proc = GetCurrentProcess();

  QueryPerformanceCounter(&st->start_qpc);
  ram_set_status(st, RAM_STATUS_PREPARING);

  /* ── how much ─────────────────────────────────────────────────────────── */
  MEMORYSTATUSEX ms;
  ms.dwLength = sizeof(ms);
  GlobalMemoryStatusEx(&ms);
  unsigned long long avail = ms.ullAvailPhys;
  unsigned long long want  = avail / 100ull * (unsigned long long)k_amount_pct[st->amount];
  if (avail > RAM_KEEP_FREE && want > avail - RAM_KEEP_FREE) want = avail - RAM_KEEP_FREE;
  const unsigned long long chunk_bytes = RAM_BLOCK_BYTES * RAM_CHUNK_BLOCKS;
  int want_chunks = (int)(want / chunk_bytes);
  if (want_chunks > RAM_MAX_CHUNKS) want_chunks = RAM_MAX_CHUNKS;
  if (want_chunks < 1) {
    ram_log(st, "Not enough free memory (%.1f GB free)", (double)avail / 1073741824.0);
    goto done;
  }

  /* ── lock it in RAM where possible (no paging during the test) ────────── */
  if (GetProcessWorkingSetSize(proc, &ws_min, &ws_max)) {
    SIZE_T add = (SIZE_T)((unsigned long long)want_chunks * chunk_bytes);
    ws_raised = SetProcessWorkingSetSize(proc, ws_min + add + (32u << 20),
                                         ws_max + add + (64u << 20)) ? 1 : 0;
  }

  chunks = (void **)calloc((size_t)want_chunks, sizeof(void *));
  if (!chunks) { ram_log(st, "Out of memory"); goto done; }

  int locked_all = ws_raised;
  for (int i = 0; i < want_chunks; i++) {
    if (WaitForSingleObject(st->stop_event, 0) == WAIT_OBJECT_0) { final = RAM_STATUS_STOPPED; goto done; }
    void *m = VirtualAlloc(NULL, (SIZE_T)chunk_bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!m) break; /* commit limit reached: test what we got */
    /* locking also makes the pages resident; without it the first pass does */
    if (ws_raised && !VirtualLock(m, (SIZE_T)chunk_bytes)) locked_all = 0;
    chunks[nchunks++] = m;
  }
  if (nchunks == 0) { ram_log(st, "Could not allocate test memory"); goto done; }

  const int nblocks = nchunks * RAM_CHUNK_BLOCKS;
  blocks = (RamBlock *)calloc((size_t)nblocks, sizeof(RamBlock));
  if (!blocks) { ram_log(st, "Out of memory"); goto done; }

  /* blocks interleaved over the threads: every thread touches the whole range */
  const int nt = st->nthreads;
  workers = (RamWorker *)calloc((size_t)nt, sizeof(RamWorker));
  threads = (HANDLE *)calloc((size_t)nt, sizeof(HANDLE));
  if (!workers || !threads) { ram_log(st, "Out of memory"); goto done; }

  int kinds[KIND_COUNT];
  const int nkinds = build_kinds(st->test, kinds);
  {
    int pos = 0;
    for (int t = 0; t < nt; t++) {
      workers[t].st = st;
      workers[t].index = t;
      workers[t].nkinds = nkinds;
      memcpy(workers[t].kinds, kinds, sizeof(kinds));
      workers[t].blocks = &blocks[pos];
      for (int b = t; b < nblocks; b += nt) {
        RamBlock *rb = &blocks[pos++];
        rb->p     = (uint64_t *)((char *)chunks[b / RAM_CHUNK_BLOCKS] +
                                 (size_t)(b % RAM_CHUNK_BLOCKS) * RAM_BLOCK_BYTES);
        rb->words = (size_t)(RAM_BLOCK_BYTES / sizeof(uint64_t));
        rb->index = b;
        workers[t].nblocks++;
      }
    }
  }

  EnterCriticalSection(&st->cs);
  st->tested_bytes = (unsigned long long)nblocks * RAM_BLOCK_BYTES;
  st->blocks_total = nblocks;
  st->locked       = locked_all;
  LeaveCriticalSection(&st->cs);

  SYSTEMTIME whea_since;
  GetSystemTime(&whea_since);
  QueryPerformanceCounter(&st->start_qpc); /* elapsed time counts the load only */
  ram_set_status(st, RAM_STATUS_RUNNING);
  ram_log(st, "Started: %s, %.1f GB%s, %d threads", ram_test_name(st->test),
          (double)st->tested_bytes / 1073741824.0, locked_all ? " (locked)" : "", nt);
  if (!locked_all)
    ram_log(st, "Memory could not be locked: Windows may page part of it");

  for (int t = 0; t < nt; t++) {
    if (workers[t].nblocks == 0) continue; /* more threads than blocks */
    HANDLE h = (HANDLE)_beginthreadex(NULL, 0, ram_worker, &workers[t], 0, NULL);
    if (!h) {
      ram_log(st, "Could not create worker thread %d", t);
      start_failed = 1;
      SetEvent(st->stop_event);
      break;
    }
    SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL);
    threads[nthr++] = h;
  }

  double next_whea = RAM_WHEA_POLL_SEC;
  int completed = 0;
  for (;;) {
    DWORD wr = WaitForSingleObject(st->stop_event, 250);
    double t = ram_now_sec(st);
    EnterCriticalSection(&st->cs);
    st->elapsed_sec = t;
    LeaveCriticalSection(&st->cs);

    if (t >= next_whea) {
      int n = stab_whea_count_since(&whea_since);
      EnterCriticalSection(&st->cs);
      int prev = st->whea_errors;
      st->whea_errors = n;
      LeaveCriticalSection(&st->cs);
      if (n > prev && prev >= 0) ram_log(st, "Windows logged %d new WHEA hardware error(s)", n - prev);
      next_whea = t + RAM_WHEA_POLL_SEC;
    }

    if (wr == WAIT_OBJECT_0) break;
    if (st->duration_sec > 0.0 && t >= st->duration_sec) {
      completed = 1;
      SetEvent(st->stop_event);
      break;
    }
  }

  /* workers check the stop event between 64 MB blocks */
  for (int i = 0; i < nthr; i++) {
    WaitForSingleObject(threads[i], INFINITE);
    CloseHandle(threads[i]);
  }
  nthr = 0;

  {
    int n = stab_whea_count_since(&whea_since);
    EnterCriticalSection(&st->cs);
    int prev = st->whea_errors;
    st->whea_errors = n;
    st->elapsed_sec = ram_now_sec(st);
    LeaveCriticalSection(&st->cs);
    if (n > prev && prev >= 0) ram_log(st, "Windows logged %d new WHEA hardware error(s)", n - prev);
  }

  if (st->total_errors > 0)  final = RAM_STATUS_FAILED;
  else if (start_failed)     final = RAM_STATUS_ERROR;
  else if (completed)        final = RAM_STATUS_PASSED;
  else                       final = RAM_STATUS_STOPPED;

  if (final == RAM_STATUS_FAILED)
    ram_log(st, "Finished with %lld memory error(s)", (long long)st->total_errors);
  else if (final == RAM_STATUS_PASSED)
    ram_log(st, "Finished: no memory errors");
  else if (final == RAM_STATUS_STOPPED)
    ram_log(st, "Stopped by user: no memory errors");

done:
  for (int i = 0; i < nthr; i++) { /* only after a failed start */
    SetEvent(st->stop_event);
    WaitForSingleObject(threads[i], INFINITE);
    CloseHandle(threads[i]);
  }
  for (int i = 0; i < nchunks; i++) VirtualFree(chunks[i], 0, MEM_RELEASE); /* also unlocks */
  if (ws_raised) SetProcessWorkingSetSize(proc, ws_min, ws_max);
  free(chunks);
  free(blocks);
  free(workers);
  free(threads);
  if (final == RAM_STATUS_ERROR && st->total_errors > 0) final = RAM_STATUS_FAILED;
  ram_set_status(st, final);
  InterlockedExchange(&st->running, 0);
  return 0;
}

/* ---------- public API ---------------------------------------------------- */

void ram_init(RamStressState *st) {
  memset(st, 0, sizeof(*st));
  InitializeCriticalSection(&st->cs);
  st->stop_event = CreateEventA(NULL, TRUE, FALSE, NULL);
  st->status   = RAM_STATUS_IDLE;
  st->nthreads = logical_count();
}

static void ram_join(RamStressState *st) {
  if (st->thread) {
    WaitForSingleObject(st->thread, INFINITE);
    CloseHandle(st->thread);
    st->thread = NULL;
  }
}

void ram_shutdown(RamStressState *st) {
  ram_stop(st);
  ram_join(st);
  if (st->stop_event) CloseHandle(st->stop_event);
  st->stop_event = NULL;
  DeleteCriticalSection(&st->cs);
}

int ram_start(RamStressState *st, int test, int amount, double duration_sec, int stop_on_error) {
  if (!st->stop_event || st->running) return 0;
  ram_join(st);

  if (test < 0 || test >= RAM_TEST_COUNT) test = RAM_TEST_MIXED;
  if (amount < 0 || amount >= RAM_AMOUNT_COUNT) amount = RAM_AMOUNT_70;

  EnterCriticalSection(&st->cs);
  st->test          = test;
  st->amount        = amount;
  st->duration_sec  = duration_sec > 0.0 ? duration_sec : 0.0;
  st->stop_on_error = stop_on_error ? 1 : 0;
  st->elapsed_sec   = 0.0;
  st->whea_errors   = 0;
  st->log_count     = 0;
  st->tested_bytes  = 0;
  st->blocks_total  = 0;
  st->locked        = 0;
  st->total_errors  = 0;
  st->blocks_done   = 0;
  LeaveCriticalSection(&st->cs);

  ResetEvent(st->stop_event);
  st->status  = RAM_STATUS_PREPARING;
  st->running = 1;
  st->thread  = CreateThread(NULL, 0, ram_main, st, 0, NULL);
  if (!st->thread) {
    st->running = 0;
    st->status  = RAM_STATUS_ERROR;
    return 0;
  }
  return 1;
}

void ram_stop(RamStressState *st) {
  if (st->stop_event) SetEvent(st->stop_event);
}

void ram_read_ui(RamStressState *st, RamUiState *out) {
  out->running      = (int)st->running;
  out->status       = (enum RamStatus)st->status;
  out->test         = st->test;
  out->duration_sec = st->duration_sec;
  out->total_errors = (long long)st->total_errors;
  out->blocks_done  = (long long)st->blocks_done;
  out->nthreads     = st->nthreads;

  EnterCriticalSection(&st->cs);
  out->elapsed_sec  = st->elapsed_sec;
  out->whea_errors  = st->whea_errors;
  out->tested_bytes = st->tested_bytes;
  out->blocks_total = st->blocks_total;
  out->locked       = st->locked;
  int n = st->log_count < RAM_LOG_LINES ? st->log_count : RAM_LOG_LINES;
  int first = st->log_count - n;
  for (int i = 0; i < n; i++)
    memcpy(out->log[i], st->log[(first + i) % RAM_LOG_LINES], RAM_LOG_LEN);
  out->log_n = n;
  LeaveCriticalSection(&st->cs);
}
