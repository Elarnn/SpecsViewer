// rating.c — security rating from the hardware protection mechanisms
#include "secure.h"
#include <stddef.h>
#include <string.h>

static int clampi(int v, int lo, int hi) {
  if (v < lo)
    return lo;
  if (v > hi)
    return hi;
  return v;
}

/* Weighted sum: ON counts fully, UNKNOWN counts as a half, OFF as nothing. */
static void hw_add(int v, int w, int *max_w, int *got_x2, int *unknowns) {
  *max_w += w;
  if (v == 1) {
    *got_x2 += (w * 2);
  } else if (v < 0) {
    *got_x2 += w; // UNKNOWN = 0.5
    (*unknowns)++;
  }
}

/* weights of the rating, shared by the score and its breakdown */
typedef struct RatingItem {
  const char *name;
  int weight;
  size_t offset; /* into SecurityInfo */
} RatingItem;

#define RI(n, w, f) { n, w, offsetof(SecurityInfo, f) }
static const RatingItem k_items[] = {
  RI("UEFI boot mode", 18, uefi_mode),   RI("Secure Boot", 22, secure_boot),
  RI("TPM 2.0", 14, tpm20),              RI("BitLocker", 8, bitlocker),
  RI("VBS", 14, vbs),                    RI("Memory integrity", 18, hvci),
  RI("NX", 10, nx),                      RI("SMEP", 12, smep),
  RI("Kernel stack protection", 12, cet),
};
#define RATING_ITEMS ((int)(sizeof(k_items) / sizeof(k_items[0])))

static int item_value(const SecurityInfo *s, int i) {
  return *(const int *)((const char *)s + k_items[i].offset);
}

int sec_rating_losses(const Snapshot *snap, SecRatingLoss *out, int max) {
  if (!snap || !out || max <= 0)
    return 0;
  int total = 0;
  for (int i = 0; i < RATING_ITEMS; i++)
    total += k_items[i].weight;

  int n = 0;
  for (int i = 0; i < RATING_ITEMS && n < max; i++) {
    const int v = item_value(&snap->data.sec, i);
    if (v == 1)
      continue;
    /* OFF loses the full weight, UNKNOWN half of it (see hw_add) */
    const int w2 = (v < 0) ? k_items[i].weight : k_items[i].weight * 2;
    out[n].name = k_items[i].name;
    out[n].points = (w2 * 100 + total) / (total * 2);
    out[n].unknown = v < 0;
    n++;
  }
  /* biggest first */
  for (int a = 1; a < n; a++)
    for (int b = a; b > 0 && out[b].points > out[b - 1].points; b--) {
      SecRatingLoss t = out[b]; out[b] = out[b - 1]; out[b - 1] = t;
    }
  return n;
}

SecRating sec_rating_compute(const Snapshot *snap) {
  SecRating r;
  memset(&r, 0, sizeof(r));

  if (!snap) {
    r.score = 0;
    r.level = SEC_RATE_UNKNOWN;
    r.label = "UNKNOWN";
    return r;
  }

  int hw_max = 0;
  int hw_got_x2 = 0;
  int hw_unknowns = 0;

  for (int i = 0; i < RATING_ITEMS; i++)
    hw_add(item_value(&snap->data.sec, i), k_items[i].weight, &hw_max, &hw_got_x2,
           &hw_unknowns);

  int score = 0;
  if (hw_max > 0)
    score = (hw_got_x2 * 100 + hw_max) / (hw_max * 2); // rounded percentage

  // small penalty for UNKNOWN values so incomplete data is never "perfect"
  score -= clampi(hw_unknowns, 0, 6);
  score = clampi(score, 0, 100);

  r.score = score;
  if (score >= 80) {
    r.level = SEC_RATE_GREEN;
    r.label = "PROTECTED";
  } else if (score >= 50) {
    r.level = SEC_RATE_YELLOW;
    r.label = "WARNING";
  } else {
    r.level = SEC_RATE_RED;
    r.label = "DANGEROUS";
  }
  return r;
}
