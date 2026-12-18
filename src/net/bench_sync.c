// clang-format off
#include "bench_sync.h"
#include "bench/bench.h"
#include "bench/gpu_stress.h"
#include "config.h"
#include "app_version.h"
#include <bcrypt.h>
#include <winhttp.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
// clang-format on

#ifndef BCRYPT_HASH_REUSABLE_FLAG
#define BCRYPT_HASH_REUSABLE_FLAG 0x00000020
#endif

/* ── HTTP helpers ────────────────────────────────────────────────────────── */

#define HTTP_FLAGS (BENCH_SERVER_SECURE ? WINHTTP_FLAG_SECURE : 0)

/* Covers all addresses of the server together: WinHTTP tries them one after
   another and gives up on a dead one only after 21 s (some networks reach one
   of Cloudflare's two addresses only). Later requests of the process go
   straight to the address that answered. */
#define CONNECT_TIMEOUT_MS 30000

static char *http_get(const wchar_t *host, const wchar_t *path) {
    HINTERNET hS = WinHttpOpen(L"SpecsViewer/1.0",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hS) return NULL;
    WinHttpSetTimeouts(hS, 10000, CONNECT_TIMEOUT_MS, 15000, 15000);

    HINTERNET hC = WinHttpConnect(hS, host, BENCH_SERVER_PORT, 0);
    if (!hC) { WinHttpCloseHandle(hS); return NULL; }

    HINTERNET hR = WinHttpOpenRequest(hC, L"GET", path,
        NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, HTTP_FLAGS);
    if (!hR) { WinHttpCloseHandle(hC); WinHttpCloseHandle(hS); return NULL; }

    if (!WinHttpSendRequest(hR, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(hR, NULL)) {
        WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
        return NULL;
    }

    size_t cap = 65536, len = 0;
    char *buf = (char *)malloc(cap);
    DWORD avail;
    while (buf && WinHttpQueryDataAvailable(hR, &avail) && avail > 0) {
        if (len + avail + 1 > cap) {
            cap = len + avail + 16384;
            char *tmp = (char *)realloc(buf, cap);
            if (!tmp) { free(buf); buf = NULL; break; }
            buf = tmp;
        }
        DWORD got = 0;
        WinHttpReadData(hR, buf + len, avail, &got);
        len += got;
    }
    if (buf) buf[len] = '\0';

    WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
    return buf;
}

/* POST a JSON body. Returns the HTTP status (0: no answer); the start of the
   response body goes to resp (may be NULL). */
static int http_post_json(const wchar_t *host, const wchar_t *path, const char *body,
                          char *resp, size_t resp_sz) {
    if (resp && resp_sz) resp[0] = '\0';
    HINTERNET hS = WinHttpOpen(L"SpecsViewer/1.0",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hS) return 0;
    WinHttpSetTimeouts(hS, 10000, CONNECT_TIMEOUT_MS, 15000, 15000);

    HINTERNET hC = WinHttpConnect(hS, host, BENCH_SERVER_PORT, 0);
    if (!hC) { WinHttpCloseHandle(hS); return 0; }

    HINTERNET hR = WinHttpOpenRequest(hC, L"POST", path,
        NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, HTTP_FLAGS);
    if (!hR) { WinHttpCloseHandle(hC); WinHttpCloseHandle(hS); return 0; }

    DWORD blen = (DWORD)strlen(body);
    int sent = WinHttpSendRequest(hR,
            L"Content-Type: application/json\r\n", (DWORD)-1,
            (LPVOID)body, blen, blen, 0) &&
               WinHttpReceiveResponse(hR, NULL);

    int status = 0;
    if (sent) {
        DWORD s = 0, ssz = sizeof(s);
        WinHttpQueryHeaders(hR,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            NULL, &s, &ssz, NULL);
        status = (int)s;
        if (resp && resp_sz > 1) {
            size_t len = 0;
            DWORD avail = 0, got = 0;
            while (len + 1 < resp_sz && WinHttpQueryDataAvailable(hR, &avail) && avail > 0) {
                DWORD want = avail;
                if (want > resp_sz - 1 - len) want = (DWORD)(resp_sz - 1 - len);
                if (!WinHttpReadData(hR, resp + len, want, &got) || got == 0) break;
                len += got;
            }
            resp[len] = '\0';
        }
    }

    WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
    return status;
}

/* ── JSON helpers ────────────────────────────────────────────────────────── */

static void json_escape(const char *in, char *out, size_t out_sz) {
    size_t i = 0;
    while (*in && i + 3 < out_sz) {
        if (*in == '"' || *in == '\\') out[i++] = '\\';
        out[i++] = *in++;
    }
    out[i] = '\0';
}

static int json_str(const char *json, const char *key, char *out, size_t out_sz) {
    char search[128];
    snprintf(search, sizeof(search), "\"%s\":", key);
    const char *p = strstr(json, search);
    if (!p) return 0;
    p += strlen(search);
    while (*p == ' ') p++;
    if (*p != '"') return 0;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_sz) {
        if (*p == '\\') { p++; if (!*p) break; }
        out[i++] = *p++;
    }
    out[i] = '\0';
    return (*p == '"') ? 1 : 0;
}

static int json_int(const char *json, const char *key, int *out) {
    char search[128];
    snprintf(search, sizeof(search), "\"%s\":", key);
    const char *p = strstr(json, search);
    if (!p) return 0;
    p += strlen(search);
    while (*p == ' ') p++;
    if (*p < '0' || *p > '9') return 0;
    *out = (int)strtol(p, NULL, 10);
    return 1;
}

/* ── Proof-of-work ───────────────────────────────────────────────────────── */

static int leading_zero_bits(const BYTE *hash) {
    int bits = 0;
    for (int i = 0; i < 32; i++) {
        if (hash[i] == 0) { bits += 8; continue; }
        BYTE b = hash[i];
        while (!(b & 0x80)) { bits++; b <<= 1; }
        break;
    }
    return bits;
}

/* Finds nonce such that SHA-256("<token>:<nonce>") starts with `bits` zero bits.
   nonce_out must be at least 17 bytes. Returns 1 on success, 0 on failure. */
static int pow_solve(const char *token, int bits, char nonce_out[17]) {
    if (bits < 1 || bits > 26) return 0;

    BCRYPT_ALG_HANDLE alg = NULL;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM,
                                                    NULL, BCRYPT_HASH_REUSABLE_FLAG)))
        return 0;

    DWORD obj_size = 0, got = 0;
    BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&obj_size, sizeof(obj_size), &got, 0);
    PUCHAR obj = (PUCHAR)malloc(obj_size);
    if (!obj) { BCryptCloseAlgorithmProvider(alg, 0); return 0; }

    BCRYPT_HASH_HANDLE hHash = NULL;
    if (!BCRYPT_SUCCESS(BCryptCreateHash(alg, &hHash, obj, obj_size, NULL, 0,
                                          BCRYPT_HASH_REUSABLE_FLAG))) {
        free(obj); BCryptCloseAlgorithmProvider(alg, 0); return 0;
    }

    size_t tlen = strlen(token);
    char *msg = (char *)malloc(tlen + 18); /* token + ':' + 16 hex chars + '\0' */
    if (!msg) {
        BCryptDestroyHash(hHash); free(obj); BCryptCloseAlgorithmProvider(alg, 0);
        return 0;
    }
    memcpy(msg, token, tlen);
    msg[tlen] = ':';

    unsigned long long start = 0;
    BCryptGenRandom(NULL, (PUCHAR)&start, sizeof(start), BCRYPT_USE_SYSTEM_PREFERRED_RNG);

    BYTE hash[32];
    int found = 0;
    for (unsigned long long i = 0; i < 100000000ULL && !found; i++) {
        sprintf(msg + tlen + 1, "%016llx", start + i);
        BCryptHashData(hHash, (PUCHAR)msg, (ULONG)(tlen + 17), 0);
        BCryptFinishHash(hHash, hash, 32, 0);
        if (leading_zero_bits(hash) >= bits) {
            memcpy(nonce_out, msg + tlen + 1, 16);
            nonce_out[16] = '\0';
            found = 1;
        }
    }

    free(msg);
    BCryptDestroyHash(hHash);
    free(obj);
    BCryptCloseAlgorithmProvider(alg, 0);
    return found;
}

/* GET /challenge and solve it. token must hold 512 bytes. */
static int challenge_solve(char token[512], char nonce[17]) {
    char *ch = http_get(BENCH_SERVER_HOST, L"/challenge");
    if (!ch) return 0;
    int bits = 0;
    int ok = json_str(ch, "token", token, 512) &&
             json_int(ch, "bits",  &bits) &&
             bits >= 1;
    free(ch);
    return ok && pow_solve(token, bits, nonce);
}

/* ── Submit worker ───────────────────────────────────────────────────────── */

typedef struct {
    BenchSyncState *bs;
    char  cpu_name[256];
    BenchTestResult single;
    BenchTestResult multi;
    int   threads;
} SubmitCtx;

/* "[1.0,2.0,...]" from the per-sub-test points; empty string if not available */
static void sub_scores_json(const BenchTestResult *r, char *out, size_t out_sz) {
    out[0] = '\0';
    if (!r || r->sub_done < BENCH_SUBTESTS) return;
    size_t pos = 0;
    for (int i = 0; i < BENCH_SUBTESTS; i++) {
        int n = snprintf(out + pos, out_sz - pos, "%s%.1f", i ? "," : "[", r->sub_pts[i]);
        if (n < 0 || (size_t)n >= out_sz - pos) { out[0] = '\0'; return; }
        pos += (size_t)n;
    }
    if (pos + 2 > out_sz) { out[0] = '\0'; return; }
    out[pos++] = ']';
    out[pos]   = '\0';
}

static DWORD WINAPI submit_worker(LPVOID param) {
    SubmitCtx *ctx = (SubmitCtx *)param;

    /* 1-2. Fetch the challenge and solve the proof-of-work */
    char token[512] = {0};
    char nonce[17] = {0};
    if (!challenge_solve(token, nonce)) {
        InterlockedExchange(&ctx->bs->submit_status, (LONG)BENCH_SUBMIT_ERROR);
        free(ctx); return 0;
    }

    /* 3. POST /submit */
    char safe_cpu[512];
    json_escape(ctx->cpu_name, safe_cpu, sizeof(safe_cpu));

    char single_sub[160], multi_sub[160];
    sub_scores_json(&ctx->single, single_sub, sizeof(single_sub));
    sub_scores_json(&ctx->multi,  multi_sub,  sizeof(multi_sub));

    char body[2048];
    int blen_w = snprintf(body, sizeof(body),
        "{\"cpu_name\":\"%s\","
         "\"bench_version\":%d,"
         "\"single_throughput\":%.1f,"
         "\"multi_throughput\":%.1f,"
         "\"threads\":%d,"
         "\"app_version\":\"%s\",",
        safe_cpu,
        BENCH_KERNEL_VERSION,
        ctx->single.throughput,
        ctx->multi.throughput,
        ctx->threads,
        SPECSVIEWER_VERSION);
    if (blen_w > 0 && (size_t)blen_w < sizeof(body)) {
        size_t pos = (size_t)blen_w;
        if (single_sub[0] && multi_sub[0]) {
            int n = snprintf(body + pos, sizeof(body) - pos,
                             "\"single_sub\":%s,\"multi_sub\":%s,", single_sub, multi_sub);
            if (n > 0 && (size_t)n < sizeof(body) - pos) pos += (size_t)n;
        }
        snprintf(body + pos, sizeof(body) - pos,
                 "\"challenge\":\"%s\",\"nonce\":\"%s\"}", token, nonce);
    }

    int status = http_post_json(BENCH_SERVER_HOST, L"/submit", body, NULL, 0);
    InterlockedExchange(&ctx->bs->submit_status,
        (status == 201) ? (LONG)BENCH_SUBMIT_OK : (LONG)BENCH_SUBMIT_ERROR);

    free(ctx);
    return 0;
}

void bench_sync_submit(BenchSyncState *bs, const char *cpu_name,
                       const BenchTestResult *single,
                       const BenchTestResult *multi, int threads) {
    if (bs->submit_thread) {
        if (WaitForSingleObject(bs->submit_thread, 0) == WAIT_TIMEOUT)
            return; /* already in flight */
        CloseHandle(bs->submit_thread);
        bs->submit_thread = NULL;
    }

    SubmitCtx *ctx = (SubmitCtx *)calloc(1, sizeof(SubmitCtx));
    if (!ctx) { InterlockedExchange(&bs->submit_status, (LONG)BENCH_SUBMIT_ERROR); return; }

    ctx->bs      = bs;
    if (single) ctx->single = *single;
    if (multi)  ctx->multi  = *multi;
    ctx->threads = threads;
    strncpy(ctx->cpu_name, cpu_name ? cpu_name : "Unknown", sizeof(ctx->cpu_name) - 1);

    InterlockedExchange(&bs->submit_status, (LONG)BENCH_SUBMIT_PENDING);
    bs->submit_thread = CreateThread(NULL, 0, submit_worker, ctx, 0, NULL);
    if (!bs->submit_thread) {
        InterlockedExchange(&bs->submit_status, (LONG)BENCH_SUBMIT_ERROR);
        free(ctx);
    }
}

/* ── GPU submit worker ───────────────────────────────────────────────────── */

typedef struct {
    BenchSyncState *bs;
    char      gpu_name[128];
    long long frames, ai_steps;
    char      ai_units[16];
    int       vram_mb;
    double    load_avg;
} GpuSubmitCtx;

static void gpu_submit_done(BenchSyncState *bs, BenchSubmitStatus st, const char *msg) {
    EnterCriticalSection(&bs->cs);
    snprintf(bs->gpu_submit_msg, sizeof(bs->gpu_submit_msg), "%s", msg ? msg : "");
    LeaveCriticalSection(&bs->cs);
    InterlockedExchange(&bs->gpu_submit_status, (LONG)st);
}

static void fetch_gpu_refs(BenchSyncState *bs);

static DWORD WINAPI gpu_submit_worker(LPVOID param) {
    GpuSubmitCtx *ctx = (GpuSubmitCtx *)param;
    BenchSyncState *bs = ctx->bs;

    char token[512] = {0};
    char nonce[17] = {0};
    if (!challenge_solve(token, nonce)) {
        gpu_submit_done(bs, BENCH_SUBMIT_ERROR, "server not reachable");
        free(ctx); return 0;
    }

    char safe_gpu[256];
    json_escape(ctx->gpu_name, safe_gpu, sizeof(safe_gpu));

    /* the conditions of the run: the server refuses a slowed-down card too */
    char load[24];
    if (ctx->load_avg >= 0.0) snprintf(load, sizeof(load), "%.1f", ctx->load_avg);
    else                      snprintf(load, sizeof(load), "null");

    char body[2048];
    snprintf(body, sizeof(body),
        "{\"gpu_name\":\"%s\","
         "\"bench_version\":%d,"
         "\"frames\":%lld,"
         "\"ai_steps\":%lld,"
         "\"ai_units\":\"%s\","
         "\"duration_sec\":%d,"
         "\"width\":1920,\"height\":1080,"
         "\"vram_mb\":%d,"
         "\"gpu_load_avg\":%s,"
         "\"power\":\"ac\","
         "\"app_version\":\"%s\","
         "\"challenge\":\"%s\",\"nonce\":\"%s\"}",
        safe_gpu, GPUS_BENCH_SCENE_VERSION, ctx->frames, ctx->ai_steps, ctx->ai_units,
        (int)GPUS_BENCH_SEC, ctx->vram_mb > 0 ? ctx->vram_mb : 0, load,
        SPECSVIEWER_VERSION, token, nonce);

    char resp[512];
    int status = http_post_json(BENCH_SERVER_HOST, L"/gpu/submit", body, resp, sizeof(resp));
    if (status == 201) {
        gpu_submit_done(bs, BENCH_SUBMIT_OK, "");
        fetch_gpu_refs(bs);   /* the card may be new in the list */
    } else {
        /* the server explains a refusal in "error" (rate limit, old scene...) */
        char err[160] = {0};
        if (!status)
            snprintf(err, sizeof(err), "server not reachable");
        else if (!json_str(resp, "error", err, sizeof(err)))
            snprintf(err, sizeof(err), "server answered %d", status);
        gpu_submit_done(bs, BENCH_SUBMIT_ERROR, err);
    }
    free(ctx);
    return 0;
}

void bench_sync_submit_gpu(BenchSyncState *bs, const char *gpu_name,
                           long long frames, long long ai_steps,
                           const char *ai_units, int vram_mb,
                           double load_avg) {
    if (bs->gpu_submit_thread) {
        if (WaitForSingleObject(bs->gpu_submit_thread, 0) == WAIT_TIMEOUT)
            return; /* already in flight */
        CloseHandle(bs->gpu_submit_thread);
        bs->gpu_submit_thread = NULL;
    }

    GpuSubmitCtx *ctx = (GpuSubmitCtx *)calloc(1, sizeof(GpuSubmitCtx));
    if (!ctx) { gpu_submit_done(bs, BENCH_SUBMIT_ERROR, "out of memory"); return; }
    ctx->bs      = bs;
    ctx->frames   = frames;
    ctx->ai_steps = ai_steps;
    snprintf(ctx->ai_units, sizeof(ctx->ai_units), "%s", ai_units ? ai_units : "");
    ctx->vram_mb = vram_mb;
    ctx->load_avg = load_avg;
    snprintf(ctx->gpu_name, sizeof(ctx->gpu_name), "%s", gpu_name ? gpu_name : "Unknown");

    gpu_submit_done(bs, BENCH_SUBMIT_PENDING, "");
    bs->gpu_submit_thread = CreateThread(NULL, 0, gpu_submit_worker, ctx, 0, NULL);
    if (!bs->gpu_submit_thread) {
        gpu_submit_done(bs, BENCH_SUBMIT_ERROR, "could not start");
        free(ctx);
    }
}

void bench_sync_gpu_reset(BenchSyncState *bs) {
    if (InterlockedCompareExchange(&bs->gpu_submit_status, 0, 0) != BENCH_SUBMIT_PENDING)
        gpu_submit_done(bs, BENCH_SUBMIT_IDLE, "");
}

BenchSubmitStatus bench_sync_gpu_status(BenchSyncState *bs, char *msg, size_t msg_sz) {
    if (msg && msg_sz) {
        EnterCriticalSection(&bs->cs);
        snprintf(msg, msg_sz, "%s", bs->gpu_submit_msg);
        LeaveCriticalSection(&bs->cs);
    }
    return (BenchSubmitStatus)InterlockedCompareExchange(&bs->gpu_submit_status, 0, 0);
}

/* ── Refs fetch worker ───────────────────────────────────────────────────── */

/* Value of "key" in [obj, end) (end NULL = to the end of the text). */
static const char *gref_find(const char *obj, const char *end, const char *key) {
    const char *k = strstr(obj, key);
    if (!k || (end && k >= end)) return NULL;
    k = strchr(k + strlen(key), ':');
    if (!k || (end && k >= end)) return NULL;
    k++;
    while (*k == ' ' || *k == '\t' || *k == '\r' || *k == '\n') k++;
    return k;
}

static int gref_str(const char *v, char *out, size_t out_sz) {
    if (!v || *v != '"') return 0;
    v++;
    size_t i = 0;
    while (*v && *v != '"') {
        char c = *v++;
        if (c == '\\') {
            c = *v++;
            if (!c) break;
            if (c == 'u') {   /* the server only stores ASCII names */
                unsigned code = 0;
                int ok = 1;
                for (int d = 0; d < 4; d++) {
                    char h = *v;
                    if (!h) { ok = 0; break; }
                    v++;
                    code <<= 4;
                    if (h >= '0' && h <= '9') code |= (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') code |= (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') code |= (unsigned)(h - 'A' + 10);
                    else ok = 0;
                }
                if (!ok) break;
                c = (code >= 0x20 && code < 0x7f) ? (char)code : '?';
            } else if (c == 'n' || c == 'r' || c == 't' || c == 'b' || c == 'f') {
                c = ' ';
            }
        }
        if (i + 1 < out_sz) out[i++] = c;
    }
    out[i] = '\0';
    return *v == '"' && i > 0;
}

static int gref_num(const char *v, double *out) {
    if (!v) return 0;
    char *e = NULL;
    double d = strtod(v, &e);
    if (e == v) return 0;
    *out = d;
    return 1;
}

int bench_sync_parse_gpu_refs(const char *json, GpuReference *out, int max) {
    if (!json || !out || max <= 0) return 0;
    static const char k_name[] = "\"gpu_name\"";
    int n = 0;
    const char *p = strstr(json, k_name);
    while (p && n < max) {
        const char *next = strstr(p + sizeof(k_name) - 1, k_name);
        GpuReference r;
        memset(&r, 0, sizeof(r));
        double samples = 0.0, version = 0.0;
        /* a server without this benchmark answers with the old list (frames) */
        int ok = gref_num(gref_find(p, next, "\"kernel\""), &version) &&
                 (int)version == GPUS_BENCH_SCENE_VERSION &&
                 gref_str(gref_find(p, next, k_name), r.gpu_name, sizeof(r.gpu_name)) &&
                 gref_num(gref_find(p, next, "\"score\""), &r.score) &&
                 r.score > 0.0;
        if (ok) {
            if (!gref_num(gref_find(p, next, "\"render\""), &r.render)) r.render = 0.0;
            if (!gref_num(gref_find(p, next, "\"ai\""), &r.ai)) r.ai = 0.0;
            if (gref_num(gref_find(p, next, "\"samples\""), &samples)) r.samples = (int)samples;
            out[n++] = r;
        }
        p = next;
    }
    return n;
}

static void fetch_gpu_refs(BenchSyncState *bs) {
    char *body = http_get(BENCH_SERVER_HOST, L"/gpu/refs?v=2");
    if (!body) return;
    GpuReference *refs = (GpuReference *)calloc(GPU_MAX_REFS, sizeof(*refs));
    int n = refs ? bench_sync_parse_gpu_refs(body, refs, GPU_MAX_REFS) : 0;
    free(body);
    if (n <= 0) { free(refs); return; }
    EnterCriticalSection(&bs->cs);
    free(bs->gpu_refs);       /* one the UI has not taken yet */
    bs->gpu_refs       = refs;
    bs->gpu_refs_count = n;
    InterlockedExchange(&bs->gpu_refs_ready, 1);
    LeaveCriticalSection(&bs->cs);
}

GpuReference *bench_sync_take_gpu_refs(BenchSyncState *bs, int *count) {
    if (InterlockedCompareExchange(&bs->gpu_refs_ready, 0, 0) != 1) return NULL;
    EnterCriticalSection(&bs->cs);
    GpuReference *refs = bs->gpu_refs;
    *count = bs->gpu_refs_count;
    bs->gpu_refs       = NULL;
    bs->gpu_refs_count = 0;
    InterlockedExchange(&bs->gpu_refs_ready, 0);
    LeaveCriticalSection(&bs->cs);
    return refs;
}

static DWORD WINAPI refs_worker(LPVOID param) {
    BenchSyncState *bs = (BenchSyncState *)param;

    char *body = http_get(BENCH_SERVER_HOST, L"/refs");
    if (body) {
        BenchReference tmp[BENCH_MAX_REFS];
        int n = bench_refs_parse(body, tmp, BENCH_MAX_REFS);
        free(body);
        if (n > 0) {
            bs->server_refs_count = n;
            for (int i = 0; i < n; i++)
                bs->server_refs[i] = tmp[i];
            InterlockedExchange(&bs->refs_ready, 1);
        }
    }

    fetch_gpu_refs(bs);
    return 0;
}

void bench_sync_fetch_refs(BenchSyncState *bs) {
    if (bs->refs_thread) {
        WaitForSingleObject(bs->refs_thread, 0);
        CloseHandle(bs->refs_thread);
        bs->refs_thread = NULL;
    }
    bs->refs_thread = CreateThread(NULL, 0, refs_worker, bs, 0, NULL);
}

/* ── Init / Shutdown ─────────────────────────────────────────────────────── */

void bench_sync_init(BenchSyncState *bs) {
    memset(bs, 0, sizeof(*bs));
    InitializeCriticalSection(&bs->cs);
}

/* waits for a worker and closes its handle; 0 = it is still running */
static int worker_join(HANDLE *thread, DWORD ms) {
    if (!*thread) return 1;
    const int done = WaitForSingleObject(*thread, ms) == WAIT_OBJECT_0;
    CloseHandle(*thread);
    *thread = NULL;
    return done;
}

void bench_sync_shutdown(BenchSyncState *bs) {
    int done = worker_join(&bs->submit_thread, 10000);
    done &= worker_join(&bs->gpu_submit_thread, 10000);
    done &= worker_join(&bs->refs_thread, 2000); /* nothing is lost with it */
    /* a worker stuck in WinHTTP still uses the lock and the list: they go
       with the process */
    if (!done) return;
    free(bs->gpu_refs);
    bs->gpu_refs       = NULL;
    bs->gpu_refs_count = 0;
    DeleteCriticalSection(&bs->cs);
}
