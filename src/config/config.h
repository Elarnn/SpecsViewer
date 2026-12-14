#pragma once

/* ── Server settings ──────────────────────────────────────────────────────── */
#ifndef BENCH_SERVER_HOST
#define BENCH_SERVER_HOST   L"specsviewer.elarnn.workers.dev"
#endif
#ifndef BENCH_SERVER_PORT
#define BENCH_SERVER_PORT   443   /* INTERNET_DEFAULT_HTTPS_PORT */
#endif
#ifndef BENCH_SERVER_SECURE
#define BENCH_SERVER_SECURE 1     /* 0 only for a local test server */
#endif

struct AppState;

void config_load(struct AppState *S);
void config_save(const struct AppState *S);
