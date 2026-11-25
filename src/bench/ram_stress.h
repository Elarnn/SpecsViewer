#pragma once

/* RAM stress / stability test with error detection.

   A large part of the free physical memory is allocated (and locked in RAM
   where Windows allows it, so the test hits DRAM and not the page file),
   split into blocks and handed to one worker thread per logical processor.
   The workers write patterns and read them back; any word that does not read
   back as written is a memory error (unstable RAM overclock / timings / IMC
   voltage, or a faulty module). WHEA-Logger events (errors corrected by ECC
   or the memory controller) are counted as well. No benchmark scores. */

#include <windows.h>

#define RAM_LOG_LINES 8
#define RAM_LOG_LEN   128

enum RamTest {
  RAM_TEST_MIXED = 0, /* all patterns in turn                                  */
  RAM_TEST_RANDOM,    /* pseudo-random data, regenerated for every check       */
  RAM_TEST_MOVINV,    /* moving inversions: pattern / inverse, up and down     */
  RAM_TEST_ADDRESS,   /* every word holds its own address: addressing errors   */
  RAM_TEST_BITS,      /* checkerboard + walking ones / zeros                   */
  RAM_TEST_COPY,      /* block copies: maximum bandwidth, verified afterwards  */
  RAM_TEST_COUNT
};

/* share of the free physical memory to test */
enum RamAmount {
  RAM_AMOUNT_50 = 0,
  RAM_AMOUNT_70,
  RAM_AMOUNT_85,
  RAM_AMOUNT_90,
  RAM_AMOUNT_COUNT
};

enum RamStatus {
  RAM_STATUS_IDLE = 0,
  RAM_STATUS_PREPARING, /* allocating and locking memory               */
  RAM_STATUS_RUNNING,
  RAM_STATUS_PASSED,    /* full duration without errors                */
  RAM_STATUS_STOPPED,   /* stopped by the user, no errors              */
  RAM_STATUS_FAILED,    /* at least one memory error                   */
  RAM_STATUS_ERROR      /* could not run (no memory, thread creation)  */
};

typedef struct RamStressState {
  HANDLE thread;
  HANDLE stop_event;
  CRITICAL_SECTION cs;

  volatile LONG running;
  volatile LONG status;           /* enum RamStatus                         */
  volatile LONG64 total_errors;   /* wrong 64-bit words                     */
  volatile LONG64 blocks_done;    /* verified blocks, all threads           */

  int    test;
  int    amount;
  double duration_sec;            /* 0 = until Stop                         */
  int    stop_on_error;
  int    nthreads;

  /* guarded by cs */
  LARGE_INTEGER start_qpc;
  double elapsed_sec;
  int    whea_errors;             /* -1 = event log unavailable             */
  unsigned long long tested_bytes;/* memory under test                      */
  int    blocks_total;            /* blocks of the tested memory            */
  int    locked;                  /* 1 = all of it locked in RAM            */

  char log[RAM_LOG_LINES][RAM_LOG_LEN]; /* ring buffer                       */
  int  log_count;
} RamStressState;

typedef struct RamUiState {
  int    running;
  enum RamStatus status;
  int    test;
  double duration_sec;
  double elapsed_sec;
  long long total_errors;
  int    whea_errors;
  long long blocks_done;
  int    blocks_total;
  unsigned long long tested_bytes;
  int    locked;
  int    nthreads;
  int    log_n;
  char   log[RAM_LOG_LINES][RAM_LOG_LEN];
} RamUiState;

void ram_init(RamStressState *st);
void ram_shutdown(RamStressState *st);

/* duration_sec <= 0 runs until ram_stop(). Returns 0 if already running. */
int  ram_start(RamStressState *st, int test, int amount, double duration_sec, int stop_on_error);
void ram_stop(RamStressState *st);
void ram_read_ui(RamStressState *st, RamUiState *out);

const char *ram_test_name(int test);
const char *ram_test_description(int test);
const char *ram_amount_name(int amount);
