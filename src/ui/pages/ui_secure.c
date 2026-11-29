// ui_secure.c — Secure page: hardware security mechanisms, rating, fingerprint
#include "app.h"
#include "ui.h"
#include "ui/nk_common.h"

#include "../../core/backend.h"
#include "../../core/security/secure.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <commdlg.h>
#include <shellapi.h>
#include <stdio.h>
#include <string.h>

#include "app_version.h"

#ifndef SCAN_IDLE
#define SCAN_IDLE 0
#define SCAN_RUNNING 1
#define SCAN_DONE 2
#define SCAN_ERROR 3
#endif

/* -------------------- helpers -------------------- */

static void scan_cleanup_if_finished(struct AppState *A) {
  if (!A->scan_thread)
    return;

  DWORD w = WaitForSingleObject(A->scan_thread, 0);
  if (w == WAIT_OBJECT_0) {
    CloseHandle(A->scan_thread);
    A->scan_thread = NULL;
  }
}



static const char *tpm_type_str(int tpm20, int ftpm, int ptt) {
  if (tpm20 == 0)
    return "OFF";
  if (tpm20 < 0)
    return "UNKNOWN";

  if (ptt == 1)
    return "PTT";
  if (ftpm == 1)
    return "fTPM";

  if (ptt == 0 && ftpm == 0)
    return "dTPM";

  return "UNKNOWN";
}

static void progress_colored(struct nk_context *ctx, nk_size *value,
                             nk_size max, struct nk_color col) {
  struct nk_style_item old_norm = ctx->style.progress.cursor_normal;
  struct nk_style_item old_hover = ctx->style.progress.cursor_hover;
  struct nk_style_item old_act = ctx->style.progress.cursor_active;

  ctx->style.progress.cursor_normal = nk_style_item_color(col);
  ctx->style.progress.cursor_hover = nk_style_item_color(col);
  ctx->style.progress.cursor_active = nk_style_item_color(col);

  nk_progress(ctx, value, max, NK_FIXED);

  ctx->style.progress.cursor_normal = old_norm;
  ctx->style.progress.cursor_hover = old_hover;
  ctx->style.progress.cursor_active = old_act;
}

/* Hardware fingerprint (Generate / Compare) is DISABLED: removed from the
   page, the code is kept. In its current form it compares whole sections by
   hash, so every Windows update or security setting change reads as a
   mismatch, it does not say what changed, and the JSON file is not signed.
   Planned replacement: "save report / compare with report" with a per-field
   diff (see core/security/hardware_fingerprint). Set to 1 to bring the
   buttons back. */
#define SECURE_PAGE_FINGERPRINT 0

#if SECURE_PAGE_FINGERPRINT
/* Live hardware snapshot + security results of the last scan (for the
   fingerprint, which covers both). */
static void build_fingerprint_snapshot(struct AppState *A, Snapshot *out) {
  *out = A->snap;
  EnterCriticalSection(&A->scan_cs);
  out->data.sec = A->sec_snap.data.sec;
  LeaveCriticalSection(&A->scan_cs);
}
#endif /* SECURE_PAGE_FINGERPRINT */

/* -------------------- scan worker (3rd thread) -------------------- */

static DWORD WINAPI scan_thread_proc(LPVOID param) {
  struct AppState *A = (struct AppState *)param;

  InterlockedExchange(&A->scan_progress, 0);

  // local snapshot (do the work without holding locks)
  Snapshot tmp;
  memset(&tmp, 0, sizeof(tmp));

  if (WaitForSingleObject(A->scan_stop_event, 0) == WAIT_OBJECT_0) {
    InterlockedExchange(&A->scan_state, SCAN_IDLE);
    return 0;
  }

  // hardware security mechanisms (firmware, TPM, VBS/HVCI, CPU features)
  {
    HwSecInfo h;
    memset(&h, 0, sizeof(h));

    if (hwsec_query_win(&h)) {
      tmp.data.sec.uefi_mode = h.uefi_mode;
      tmp.data.sec.secure_boot = h.secure_boot;
      tmp.data.sec.tpm20 = h.tpm20;
      tmp.data.sec.bitlocker = h.bitlocker;
      tmp.data.sec.vbs = h.vbs;
      tmp.data.sec.hvci = h.hvci;
      tmp.data.sec.ftpm = h.ftpm;
      tmp.data.sec.ptt = h.ptt;
      tmp.data.sec.nx = h.nx;
      tmp.data.sec.smep = h.smep;
      tmp.data.sec.cet = h.cet;
    } else {
      tmp.data.sec.uefi_mode = -1;
      tmp.data.sec.secure_boot = -1;
      tmp.data.sec.tpm20 = -1;
      tmp.data.sec.bitlocker = -1;
      tmp.data.sec.vbs = -1;
      tmp.data.sec.hvci = -1;
      tmp.data.sec.ftpm = -1;
      tmp.data.sec.ptt = -1;
      tmp.data.sec.nx = -1;
      tmp.data.sec.smep = -1;
      tmp.data.sec.cet = -1;
    }
  }
  InterlockedExchange(&A->scan_progress, 500);

  // CPU vulnerabilities (speculative execution) and their mitigations
  CpuVulnInfo vuln;
  cpu_vuln_query(&vuln);
  InterlockedExchange(&A->scan_progress, 550);

  // firmware & TPM (BIOS age, microcode, Secure Boot certificates, TPM)
  FwInfo fw;
  fw_query(&fw, tmp.data.sec.vbs);
  InterlockedExchange(&A->scan_progress, 600);

  // Windows protection (antivirus, firewall, UAC, updates, ...)
  WinProtInfo win;
  winprot_query(&win, tmp.data.sec.hvci);
  InterlockedExchange(&A->scan_progress, 950);

  if (WaitForSingleObject(A->scan_stop_event, 0) == WAIT_OBJECT_0) {
    InterlockedExchange(&A->scan_state, SCAN_IDLE);
    return 0;
  }

  // publish results under lock
  EnterCriticalSection(&A->scan_cs);
  A->sec_snap = tmp;
  A->sec_vuln = vuln;
  A->sec_win  = win;
  A->sec_fw   = fw;
  A->sec_ready = 1;
  LeaveCriticalSection(&A->scan_cs);

  InterlockedExchange(&A->scan_progress, 1000);
  InterlockedExchange(&A->scan_state, SCAN_DONE);
  return 0;
}

static void scan_start_async(struct AppState *A) {
  // if already running -> ignore
  LONG st = A->scan_state;
  if (st == SCAN_RUNNING)
    return;

  // close finished thread handle if any
  scan_cleanup_if_finished(A);

  // reset state
  ResetEvent(A->scan_stop_event);
  InterlockedExchange(&A->scan_state, SCAN_RUNNING);
  InterlockedExchange(&A->scan_progress, 0);

  // clear previous results so the UI is clean while scanning
  EnterCriticalSection(&A->scan_cs);
  memset(&A->sec_snap, 0, sizeof(A->sec_snap));
  A->sec_ready = 0;
  LeaveCriticalSection(&A->scan_cs);

  // create worker thread
  DWORD tid = 0;
  A->scan_thread = CreateThread(NULL, 0, scan_thread_proc, A, 0, &tid);
  if (!A->scan_thread) {
    InterlockedExchange(&A->scan_state, SCAN_ERROR);
    return;
  }

  SetThreadPriority(A->scan_thread, THREAD_PRIORITY_BELOW_NORMAL);
}

/* -------------------- check texts -------------------- */

/* What a check means and how to fix it; shown when its row is expanded.
   firmware = the fix is in the UEFI setup (offers the restart button). */
typedef struct SecTip {
  const char *about;
  const char *fix;
  int firmware;
} SecTip;

enum HwItem {
  HW_UEFI = 0, HW_SECURE_BOOT, HW_TPM, HW_BITLOCKER, HW_VBS, HW_HVCI, HW_CET,
  HW_NX, HW_SMEP, HW_COUNT
};

static const char *k_hw_name[HW_COUNT] = {
  "UEFI boot mode", "Secure Boot", "TPM 2.0", "BitLocker", "Virtualization-based security",
  "Memory integrity (HVCI)", "Kernel stack protection (CET)", "No-execute (NX / DEP)", "SMEP"
};

static const SecTip k_hw_tip[HW_COUNT] = {
  { "The firmware starts Windows in UEFI mode. Legacy (CSM / BIOS) boot cannot use Secure Boot "
    "and several newer protections.",
    "Convert the system disk to GPT (\"mbr2gpt /convert /allowFullOS\" in an administrator command "
    "prompt), then disable CSM / Legacy boot in the firmware setup.", 1 },
  { "Only signed boot loaders and drivers can start before Windows. This stops bootkits, which "
    "load before any antivirus can see them.",
    "Enable Secure Boot in the firmware setup (Boot or Security tab). It needs UEFI mode; if the "
    "option is greyed out, restore the factory Secure Boot keys first.", 1 },
  { "A security chip (or the firmware TPM inside the CPU) that holds BitLocker keys and Windows "
    "Hello credentials and records how the system booted.",
    "Enable it in the firmware setup: Intel PTT or AMD fTPM, usually on the Security or Advanced "
    "tab.", 1 },
  { "Encrypts the system drive, so nobody can read your files from a stolen laptop or disk.",
    "Settings > Privacy & security > Device encryption, or Control Panel > BitLocker Drive "
    "Encryption on Windows Pro. Keep the recovery key somewhere safe.", 0 },
  { "Windows runs its most sensitive parts in an isolated area protected by the hypervisor, "
    "out of reach of a compromised kernel.",
    "Enable CPU virtualization (Intel VT-x / AMD SVM) in the firmware setup, then turn on "
    "Memory integrity: Windows Security > Device security > Core isolation.", 1 },
  { "The hypervisor checks every kernel driver before it runs, so malware cannot inject code "
    "into the kernel.",
    "Windows Security > Device security > Core isolation > Memory integrity, then restart. "
    "Incompatible drivers are listed there. Note: it may block WinRing0, the driver SpecsViewer "
    "uses for CPU temperature and voltage.", 0 },
  { "The CPU keeps a shadow copy of return addresses and stops return-oriented attacks on the "
    "kernel (Intel 11th gen and newer, AMD Zen 3 and newer).",
    "Windows Security > Device security > Core isolation > Kernel-mode Hardware-enforced Stack "
    "Protection. It needs Memory integrity and a supported CPU.", 0 },
  { "Memory holding data cannot be executed as code: basic protection against buffer overflow "
    "exploits.",
    "Enable \"Execute Disable Bit\" (Intel) or \"NX mode\" (AMD) in the firmware setup.", 1 },
  { "The kernel cannot execute code placed in user memory. Windows uses it automatically when "
    "the CPU supports it.",
    "Available on Intel CPUs since 3rd gen (Ivy Bridge) and on AMD Ryzen; older CPUs do not have "
    "it.", 0 },
};

static const SecTip k_cpu_tip[CVULN_COUNT] = {
  { "Bounds check bypass: speculative execution can read memory past the end of an array. "
    "Compilers and Windows fix it in software; there is no hardware fix.",
    "Keep Windows and your browsers up to date.", 0 },
  { "Branch target injection: an attacker trains the branch predictor so that the kernel or "
    "another program speculatively runs chosen code and leaks data.",
    "Update the BIOS (it carries the CPU microcode) and Windows. Newer CPUs have Enhanced IBRS "
    "in hardware.", 1 },
  { "Rogue data cache load: programs could read kernel memory. Fixed in hardware on newer CPUs; "
    "older Intel CPUs rely on Windows kernel page table isolation (KVA shadow).",
    "Install Windows updates: KVA shadow is turned on automatically where it is needed.", 0 },
  { "Speculative store bypass (Spectre v4): a load can read stale data. Mostly a risk for "
    "programs that run untrusted scripts, such as browsers, which protect themselves. Windows "
    "leaves the system-wide fix off because it costs performance.",
    "To enable it anyway set FeatureSettingsOverride = 8 and FeatureSettingsOverrideMask = 3 "
    "(DWORD) in HKLM\\SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management "
    "and restart.", 0 },
  { "L1 Terminal Fault (Foreshadow): data in the L1 cache can leak, mainly between virtual "
    "machines on older Intel CPUs.",
    "Install BIOS and Windows updates. Hosts that run untrusted virtual machines should also "
    "disable Hyper-Threading.", 1 },
  { "Microarchitectural Data Sampling (ZombieLoad, RIDL, Fallout): data in internal CPU buffers "
    "can leak to another program. The fix clears the buffers on every context switch.",
    "Update the BIOS (CPU microcode) and Windows.", 1 },
  { "MMIO stale data: data from device memory accesses can leak through CPU buffers, mostly a "
    "concern for virtual machines. CPUs released before 2022 that are not affected often do not "
    "report it, so a warning here is not proof of a problem.",
    "Update the BIOS (CPU microcode) and Windows.", 1 },
  { "Branch History Injection (Spectre-BHB) bypasses Enhanced IBRS on recent Intel CPUs through "
    "the branch history. Windows ships this fix turned off.",
    "Set FeatureSettingsOverride = 0x00800000 and FeatureSettingsOverrideMask = 3 (DWORD) in "
    "HKLM\\SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management and restart "
    "(combine with other bits already set there).", 0 },
};

static const SecTip k_win_tip[WINP_COUNT] = {
  { "Real-time antivirus checks files and programs as they are opened.",
    "Windows Security > Virus & threat protection > Real-time protection, or make sure your "
    "own antivirus is running.", 0 },
  { "Virus definitions describe new malware; old definitions miss recent threats.",
    "Windows Security > Virus & threat protection > Protection updates > Check for updates.", 0 },
  { "Blocks unsolicited incoming network connections.",
    "Windows Security > Firewall & network protection: turn the firewall on for the listed "
    "network profiles.", 0 },
  { "Asks before a program gets administrator rights, so malware cannot silently take over the "
    "system.",
    "Control Panel > User Accounts > Change User Account Control settings: keep the default "
    "level (third notch) or higher.", 0 },
  { "Warns before you run unknown or known-malicious programs downloaded from the internet.",
    "Windows Security > App & browser control > Reputation-based protection: turn on \"Check "
    "apps and files\".", 0 },
  { "Runs the Local Security Authority (lsass.exe) as a protected process, so password-stealing "
    "tools cannot read credentials from its memory.",
    "Windows Security > Device security > Core isolation > Local Security Authority protection, "
    "then restart. Run SpecsViewer as administrator to see its real state.", 0 },
  { "Microsoft's list of signed drivers with known holes that attackers load to get into the "
    "kernel. It may also block old hardware-monitoring drivers such as WinRing0.",
    "Windows Security > Device security > Core isolation > Microsoft Vulnerable Driver "
    "Blocklist.", 0 },
  { "Each Windows version gets security updates only for a limited time. After that, newly "
    "found holes stay open.",
    "Upgrade to the current Windows version: Settings > Windows Update, or the Windows 11 "
    "Installation Assistant from microsoft.com.", 0 },
  { "Monthly Windows updates close security holes, often ones attackers already use.",
    "Settings > Windows Update > Check for updates, then restart when asked.", 0 },
};

static const SecTip k_fw_tip[FW_COUNT] = {
  { "BIOS updates fix firmware security holes and bring new CPU microcode. An old BIOS may "
    "still be the newest one for an older machine.",
    "Check the support page of your laptop or motherboard maker for a newer BIOS and install "
    "it with their tool (keep the laptop on the charger).", 0 },
  { "Microcode is the CPU's own firmware; updates fix CPU bugs and vulnerabilities. It is "
    "loaded by the BIOS and can be replaced by a newer one from Windows Update.",
    "Install BIOS and Windows updates.", 0 },
  { "Hardware virtualization (Intel VT-x / AMD SVM). Windows needs it for virtualization-based "
    "security, Memory integrity, Windows Sandbox and virtual machines.",
    "Enable \"Intel Virtualization Technology\" or \"SVM Mode\" in the firmware setup "
    "(Advanced or CPU configuration).", 1 },
  { "Secure Boot trusts Microsoft certificates stored in the firmware. The 2011 ones expired in "
    "June to October 2026: without the 2023 certificates the PC no longer receives Secure Boot "
    "security fixes, and newer boot media may not start.",
    "Install the latest Windows updates, which deploy the 2023 certificates, and a current "
    "BIOS. Windows needs a supported version (see Windows version) to get them.", 0 },
  { "The TPM chip in use. A firmware TPM (Intel PTT, AMD fTPM) runs inside the CPU or chipset, "
    "a discrete one is a separate chip. Both are fine for Windows 11.",
    "Turn the TPM on in the firmware setup if it is missing: Intel PTT or AMD fTPM.", 1 },
  { "Firmware of the TPM. Old Infineon TPM firmware creates weak RSA keys (ROCA, "
    "CVE-2017-15361).",
    "Install the TPM firmware update from the device maker, then clear the TPM in Windows "
    "Security > Device security > Security processor details.", 0 },
};

/* hardware scan results -> checks */
static void hw_set(SecCheck *c, int v, const char *on, const char *off, SecState off_state) {
  if (v == 1) {
    c->state = SECST_OK;
    snprintf(c->value, sizeof(c->value), "%s", on);
  } else if (v == 0) {
    c->state = off_state;
    snprintf(c->value, sizeof(c->value), "%s", off);
  } else {
    c->state = SECST_UNKNOWN;
    snprintf(c->value, sizeof(c->value), "Unknown");
  }
}

static void hw_checks(const SecurityInfo *s, SecCheck out[HW_COUNT]) {
  hw_set(&out[HW_UEFI],        s->uefi_mode,   "UEFI",     "Legacy BIOS", SECST_BAD);
  hw_set(&out[HW_SECURE_BOOT], s->secure_boot, "On",       "Off",         SECST_BAD);
  {
    char on[40];
    const char *type = tpm_type_str(s->tpm20, s->ftpm, s->ptt);
    if (strcmp(type, "UNKNOWN") == 0) /* type needs administrator rights */
      snprintf(on, sizeof(on), "On");
    else
      snprintf(on, sizeof(on), "On (%s)", type);
    hw_set(&out[HW_TPM], s->tpm20, on, "Off", SECST_BAD);
  }
  hw_set(&out[HW_BITLOCKER], s->bitlocker, "On",  "Off", SECST_WARN);
  hw_set(&out[HW_VBS],       s->vbs,       "On",  "Off", SECST_WARN);
  hw_set(&out[HW_HVCI],      s->hvci,      "On",  "Off", SECST_WARN);
  hw_set(&out[HW_CET],       s->cet,       "On",  "Off", SECST_WARN);
  hw_set(&out[HW_NX],        s->nx,        "On",  "Off", SECST_BAD);
  hw_set(&out[HW_SMEP],      s->smep,      "On",  "Not supported", SECST_WARN);
}

/* -------------------- check list widget -------------------- */

#define ROW_H      22.0f
#define INDENT     22.0f
#define BTN_H      26.0f
#define VALUE_W    340.0f

static struct nk_color state_color(SecState s) {
  switch (s) {
  case SECST_OK:   return nk_rgb(80, 200, 120);
  case SECST_WARN: return nk_rgb(255, 170, 40);
  case SECST_BAD:  return nk_rgb(235, 80, 80);
  default:         return nk_rgb(150, 150, 150);
  }
}

static float text_w(const struct nk_user_font *f, const char *s, int len) {
  return f->width(f->userdata, f->height, s, len);
}

/* lines nk_label_wrap needs for `t` at width w (greedy word wrap, like
   nk_text_clamp) */
static int wrap_lines(const struct nk_user_font *f, const char *t, float w) {
  const float space = text_w(f, " ", 1);
  int lines = 1;
  float line = 0.0f;
  while (*t) {
    while (*t == ' ') t++;
    const char *e = t;
    while (*e && *e != ' ') e++;
    if (e == t) break;
    const float ww = text_w(f, t, (int)(e - t));
    if (line <= 0.0f)
      line = ww;
    else if (line + space + ww <= w)
      line += space + ww;
    else {
      lines++;
      line = ww;
    }
    t = e;
  }
  return lines;
}

static float para_h(const struct nk_user_font *f, const char *t, float w) {
  return (float)wrap_lines(f, t, w) * f->height + 4.0f;
}

typedef struct SecList {
  int               n;
  const char *const *names;
  const char *const *subs;  /* dim second label (CVE ids), may be NULL */
  const SecCheck   *items;
  const SecTip     *tips;
  int              *expanded; /* open row, -1 = none */
} SecList;

static int show_fix(const SecCheck *c) {
  return c->state == SECST_WARN || c->state == SECST_BAD || c->state == SECST_UNKNOWN;
}

/* text column width inside a section of page width page_w; slightly narrower
   than the real one, so measured heights never fall short */
static float tip_width(const struct nk_context *ctx, float page_w) {
  return page_w - 2.0f * ctx->style.window.group_padding.x - INDENT -
         ctx->style.window.spacing.x - 24.0f;
}

static float list_height(const struct nk_context *ctx, const SecList *l, float tw,
                         int uefi_ok) {
  const struct nk_user_font *f = ctx->style.font;
  const float sy = ctx->style.window.spacing.y;
  float h = (float)l->n * (ROW_H + sy);
  const int e = *l->expanded;
  if (e >= 0 && e < l->n) {
    h += para_h(f, l->tips[e].about, tw) + sy;
    if (show_fix(&l->items[e])) {
      char buf[512];
      snprintf(buf, sizeof(buf), "How to fix: %s", l->tips[e].fix);
      h += para_h(f, buf, tw) + sy;
      if (l->tips[e].firmware && uefi_ok)
        h += BTN_H + sy;
    }
    h += 6.0f + sy;
  }
  return h;
}

static void restart_to_firmware(void) {
  int r = MessageBoxA(NULL,
                      "Windows will restart straight into the UEFI firmware setup.\n\n"
                      "Save your work and close other programs first. Continue?",
                      "Restart into UEFI settings", MB_YESNO | MB_ICONWARNING | MB_TOPMOST);
  if (r != IDYES)
    return;
  /* shutdown /fw needs administrator rights: "runas" asks for them if needed */
  ShellExecuteA(NULL, "runas", "shutdown.exe", "/r /fw /t 0", NULL, SW_HIDE);
}

static void draw_list(struct nk_context *ctx, const SecList *l, float tw, int uefi_ok) {
  const struct nk_user_font *f = ctx->style.font;
  const struct nk_color txt = ctx->style.text.color;
  const struct nk_color dim = nk_rgb(130, 130, 130);
  const struct nk_color none = nk_rgba(0, 0, 0, 0);

  for (int i = 0; i < l->n; i++) {
    const SecCheck *c = &l->items[i];
    const int open = (*l->expanded == i);

    nk_layout_row_dynamic(ctx, ROW_H, 1);
    struct nk_rect r;
    const enum nk_widget_layout_states ws = nk_widget(&r, ctx);
    if (ws == NK_WIDGET_INVALID)
      continue;
    struct nk_command_buffer *out = nk_window_get_canvas(ctx);

    const int hover = ws != NK_WIDGET_ROM && nk_input_is_mouse_hovering_rect(&ctx->input, r);
    if (hover || open)
      nk_fill_rect(out, r, 3.0f, ctx->style.selectable.hover.data.color);
    {
      /* toggles on the press inside the row (once: `clicked` marks the
         transition), like the section title bars */
      const struct nk_mouse_button *lb = &ctx->input.mouse.buttons[NK_BUTTON_LEFT];
      const struct nk_rect clip = ctx->current->layout->clip;
      if (ws != NK_WIDGET_ROM && lb->down && lb->clicked &&
          NK_INBOX(lb->clicked_pos.x, lb->clicked_pos.y, r.x, r.y, r.w, r.h) &&
          NK_INBOX(lb->clicked_pos.x, lb->clicked_pos.y, clip.x, clip.y, clip.w, clip.h))
        *l->expanded = open ? -1 : i;
    }

    const float cy = r.y + r.h * 0.5f, th = f->height;
    nk_fill_circle(out, nk_rect(r.x + 6.0f, cy - 4.0f, 8.0f, 8.0f), state_color(c->state));

    const char *name = l->names[i];
    const float nx = r.x + 22.0f;
    const float nw = text_w(f, name, (int)strlen(name));
    nk_draw_text(out, nk_rect(nx, cy - th * 0.5f, nw + 2.0f, th), name, (int)strlen(name), f,
                 none, txt);
    if (l->subs && l->subs[i]) {
      const char *s = l->subs[i];
      nk_draw_text(out, nk_rect(nx + nw + 10.0f, cy - th * 0.5f, 140.0f, th), s, (int)strlen(s),
                   f, none, dim);
    }

    const float vx = r.x + r.w - VALUE_W - 18.0f;
    nk_draw_text(out, nk_rect(vx, cy - th * 0.5f, VALUE_W, th), c->value, (int)strlen(c->value),
                 f, none, state_color(c->state));

    /* arrow: right = closed, down = open */
    const float ax = r.x + r.w - 9.0f, s = th * 0.22f;
    if (open)
      nk_fill_triangle(out, ax - s, cy - s * 0.6f, ax + s, cy - s * 0.6f, ax, cy + s * 0.6f, dim);
    else
      nk_fill_triangle(out, ax - s * 0.6f, cy - s, ax - s * 0.6f, cy + s, ax + s * 0.6f, cy, dim);

    if (!open)
      continue;

    /* ── expanded: what it is, how to fix it ── */
    const SecTip *t = &l->tips[i];
    nk_layout_row_template_begin(ctx, para_h(f, t->about, tw));
    nk_layout_row_template_push_static(ctx, INDENT);
    nk_layout_row_template_push_dynamic(ctx);
    nk_layout_row_template_end(ctx);
    nk_spacer(ctx);
    nk_label_wrap(ctx, t->about);

    if (show_fix(c)) {
      char buf[512];
      snprintf(buf, sizeof(buf), "How to fix: %s", t->fix);
      nk_layout_row_template_begin(ctx, para_h(f, buf, tw));
      nk_layout_row_template_push_static(ctx, INDENT);
      nk_layout_row_template_push_dynamic(ctx);
      nk_layout_row_template_end(ctx);
      nk_spacer(ctx);
      nk_label_colored_wrap(ctx, buf, state_color(c->state));

      if (t->firmware && uefi_ok) {
        nk_layout_row_template_begin(ctx, BTN_H);
        nk_layout_row_template_push_static(ctx, INDENT);
        nk_layout_row_template_push_static(ctx, 280);
        nk_layout_row_template_push_dynamic(ctx);
        nk_layout_row_template_end(ctx);
        nk_spacer(ctx);
        if (nk_button_label(ctx, "Restart into UEFI settings"))
          restart_to_firmware();
        nk_spacer(ctx);
      }
    }
    nk_layout_row_dynamic(ctx, 6.0f, 1);
    nk_spacer(ctx);
  }
}

/* -------------------- UI drawing -------------------- */

static int g_hw_collapsed = 0, g_fw_collapsed = 0, g_cpu_collapsed = 0, g_win_collapsed = 0;
static int g_hw_open = -1, g_fw_open = -1, g_cpu_open = -1, g_win_open = -1;

static void draw_rating(struct nk_context *ctx, struct AppState *A) {
  Snapshot snap;
  EnterCriticalSection(&A->scan_cs);
  snap = A->sec_snap;
  LeaveCriticalSection(&A->scan_cs);

  SecRating rr = sec_rating_compute(&snap);
  struct nk_color bar = nk_rgb(50, 200, 80);
  if (rr.level == SEC_RATE_YELLOW)
    bar = nk_rgb(220, 180, 30);
  else if (rr.level == SEC_RATE_RED)
    bar = nk_rgb(220, 50, 50);

  nk_layout_row_begin(ctx, NK_DYNAMIC, 20, 3);
  nk_layout_row_push(ctx, 0.25f);
  nk_label(ctx, "Hardware protection:", NK_TEXT_LEFT);
  nk_layout_row_push(ctx, 0.15f);
  {
    char buf[32];
    snprintf(buf, sizeof(buf), "%s %d%%", rr.label, rr.score);
    nk_label_colored(ctx, buf, NK_TEXT_CENTERED, bar);
  }
  nk_layout_row_push(ctx, 0.6f);
  {
    int s = rr.score < 0 ? 0 : (rr.score > 100 ? 100 : rr.score);
    nk_size p = (nk_size)s * 10;
    progress_colored(ctx, &p, 1000, bar);
  }
  nk_layout_row_end(ctx);

  /* what lowered it: the three biggest losses */
  SecRatingLoss loss[16];
  const int nl = sec_rating_losses(&snap, loss, 16);
  if (nl > 0) {
    char line[256] = "Lowered by: ";
    const int show = nl < 3 ? nl : 3;
    for (int i = 0; i < show; i++) {
      size_t l = strlen(line);
      snprintf(line + l, sizeof(line) - l, "%s%s -%d%%%s", i ? ", " : "", loss[i].name,
               loss[i].points, loss[i].unknown ? " (unknown)" : "");
    }
    if (nl > show) {
      size_t l = strlen(line);
      snprintf(line + l, sizeof(line) - l, " and %d more", nl - show);
    }
    nk_layout_row_dynamic(ctx, 18, 1);
    nk_label(ctx, line, NK_TEXT_LEFT);
  }
}

/* -------------------- report -------------------- */

static const char *report_tag(SecState s) {
  switch (s) {
  case SECST_OK:   return "OK  ";
  case SECST_WARN: return "WARN";
  case SECST_BAD:  return "FAIL";
  case SECST_INFO: return "INFO";
  default:         return " ?  ";
  }
}

static void report_list(FILE *f, const char *title, const SecList *l) {
  fprintf(f, "\n%s\n", title);
  for (size_t i = 0; i < strlen(title); i++) fputc('-', f);
  fputc('\n', f);
  for (int i = 0; i < l->n; i++) {
    const SecCheck *c = &l->items[i];
    char name[96];
    if (l->subs && l->subs[i])
      snprintf(name, sizeof(name), "%s (%s)", l->names[i], l->subs[i]);
    else
      snprintf(name, sizeof(name), "%s", l->names[i]);
    fprintf(f, "  [%s] %-44s %s\n", report_tag(c->state), name, c->value);
    if (c->state == SECST_WARN || c->state == SECST_BAD)
      fprintf(f, "         How to fix: %s\n", l->tips[i].fix);
  }
}

/* Plain-text report of the last scan, for support requests and forums. */
static void save_report(struct AppState *A, const SecList *const *lists,
                        const char *const *titles, int nlists) {
  SYSTEMTIME t;
  GetLocalTime(&t);
  char path[MAX_PATH];
  snprintf(path, sizeof(path), "SpecsViewer-security-%04u-%02u-%02u.txt", t.wYear, t.wMonth,
           t.wDay);

  OPENFILENAMEA ofn;
  memset(&ofn, 0, sizeof(ofn));
  ofn.lStructSize = sizeof(ofn);
  ofn.hwndOwner   = GetActiveWindow();
  ofn.lpstrFilter = "Text files (*.txt)\0*.txt\0All files (*.*)\0*.*\0";
  ofn.lpstrFile   = path;
  ofn.nMaxFile    = sizeof(path);
  ofn.lpstrDefExt = "txt";
  ofn.Flags       = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
  if (!GetSaveFileNameA(&ofn))
    return;

  FILE *f = fopen(path, "w");
  if (!f) {
    MessageBoxA(ofn.hwndOwner, "Could not write the file.", "Save report", MB_ICONERROR);
    return;
  }

  Snapshot snap;
  EnterCriticalSection(&A->scan_cs);
  snap = A->sec_snap;
  LeaveCriticalSection(&A->scan_cs);
  const SystemData *d = &A->snap.data; /* live hardware info */

  fprintf(f, "SpecsViewer %s security report\n", SPECSVIEWER_VERSION);
  fprintf(f, "Created: %04u-%02u-%02u %02u:%02u\n", t.wYear, t.wMonth, t.wDay, t.wHour,
          t.wMinute);

  fprintf(f, "\nSystem\n------\n");
  fprintf(f, "  CPU:    %s\n", d->cpu.model);
  fprintf(f, "  GPU:    %s\n", d->gpu.name[0] ? d->gpu.name : "-");
  fprintf(f, "  RAM:    %.1f GB %s %d MHz\n", (double)d->ram.total_mb / 1024.0, d->ram.type,
          d->ram.mhz);
  fprintf(f, "  Board:  %s %s\n", d->board.board_vendor, d->board.board_product);
  fprintf(f, "  BIOS:   %s %s\n", d->board.bios_vendor, d->board.bios_version);
  fprintf(f, "  OS:     %s %s (build %s)\n", d->os.os_name, d->os.os_display_ver, d->os.os_build);

  SecRating rr = sec_rating_compute(&snap);
  fprintf(f, "\nHardware protection rating: %s %d%%\n", rr.label, rr.score);
  SecRatingLoss loss[16];
  const int nl = sec_rating_losses(&snap, loss, 16);
  for (int i = 0; i < nl; i++)
    fprintf(f, "  -%d%%  %s%s\n", loss[i].points, loss[i].name,
            loss[i].unknown ? " (unknown)" : "");

  for (int i = 0; i < nlists; i++)
    report_list(f, titles[i], lists[i]);
  fclose(f);

  MessageBoxA(ofn.hwndOwner, "The report was saved.", "Save report", MB_ICONINFORMATION);
}

/* one line: "3 problems, 2 warnings" over all lists */
static void draw_summary(struct nk_context *ctx, const SecCheck *const *lists,
                         const int *counts, int nlists) {
  int bad = 0, warn = 0;
  for (int l = 0; l < nlists; l++)
    for (int i = 0; i < counts[l]; i++) {
      if (lists[l][i].state == SECST_BAD) bad++;
      else if (lists[l][i].state == SECST_WARN) warn++;
    }
  nk_layout_row_dynamic(ctx, 20, 1);
  if (!bad && !warn)
    nk_label_colored(ctx, "No problems found. Click a row for details.", NK_TEXT_LEFT,
                     state_color(SECST_OK));
  else
    nk_labelf_colored(ctx, NK_TEXT_LEFT, state_color(bad ? SECST_BAD : SECST_WARN),
                      "%d problem(s), %d warning(s). Click a row to see what it means and how "
                      "to fix it.", bad, warn);
}

void ui_page_secure(struct nk_context *ctx, const struct AppState *S) {
  struct AppState *A = (struct AppState *)S;

  // cleanup finished scan thread handle (non-blocking)
  scan_cleanup_if_finished(A);

  LONG st = A->scan_state;

  if (!A->sec_ready && st != SCAN_RUNNING) {
    struct nk_rect content = nk_window_get_content_region(ctx);
    float button_w = 360.0f;
    const float button_h = 80.0f;
    if (button_w > content.w)
      button_w = content.w;

    float side_w = (content.w - button_w) * 0.5f;
    float top_h = (content.h - button_h) * 0.5f;

    if (side_w < 0.0f)
      side_w = 0.0f;
    if (top_h < 0.0f)
      top_h = 0.0f;

    nk_layout_space_begin(ctx, NK_STATIC, content.h, 1);
    nk_layout_space_push(ctx, nk_rect(side_w, top_h, button_w, button_h));
    if (nk_button_label(ctx, "Scan security"))
      scan_start_async(A);
    nk_layout_space_end(ctx);
    return;
  }

  if (st == SCAN_RUNNING) {
    LONG p = A->scan_progress;
    if (p < 0) p = 0;
    if (p > 1000) p = 1000;
    nk_layout_row_dynamic(ctx, 26, 1);
    nk_labelf(ctx, NK_TEXT_LEFT, "Scanning... %ld%%", p / 10);
    nk_layout_row_dynamic(ctx, 18, 1);
    nk_size prog = (nk_size)p;
    nk_progress(ctx, &prog, 1000, NK_FIXED);
    return;
  }

  /* results of the last scan (copied under the lock) */
  SecurityInfo sec;
  CpuVulnInfo vuln;
  WinProtInfo win;
  FwInfo fw;
  EnterCriticalSection(&A->scan_cs);
  sec  = A->sec_snap.data.sec;
  vuln = A->sec_vuln;
  win  = A->sec_win;
  fw   = A->sec_fw;
  LeaveCriticalSection(&A->scan_cs);

  SecCheck hw[HW_COUNT];
  hw_checks(&sec, hw);
  const int uefi_ok = sec.uefi_mode == 1; /* "restart into UEFI" needs UEFI boot */

  const char *cpu_names[CVULN_COUNT], *cpu_cves[CVULN_COUNT], *win_names[WINP_COUNT];
  const char *fw_names[FW_COUNT];
  for (int i = 0; i < CVULN_COUNT; i++) { cpu_names[i] = cpu_vuln_name(i); cpu_cves[i] = cpu_vuln_cve(i); }
  for (int i = 0; i < WINP_COUNT; i++) win_names[i] = winprot_name(i);
  for (int i = 0; i < FW_COUNT; i++) fw_names[i] = fw_name(i);

  const SecList hw_list  = { HW_COUNT,    k_hw_name,  NULL,     hw,        k_hw_tip,  &g_hw_open };
  const SecList fw_list  = { FW_COUNT,    fw_names,   NULL,     fw.item,   k_fw_tip,  &g_fw_open };
  const SecList cpu_list = { CVULN_COUNT, cpu_names,  cpu_cves, vuln.item, k_cpu_tip, &g_cpu_open };
  const SecList win_list = { WINP_COUNT,  win_names,  NULL,     win.item,  k_win_tip, &g_win_open };

  /* the page scrolls as a whole */
  struct nk_rect region = nk_window_get_content_region(ctx);
  nk_layout_row_dynamic(ctx, region.h - 2.0f * ctx->style.window.group_padding.y, 1);
  if (!nk_group_begin(ctx, "SecurePage", 0))
    return;

  /* page width minus the vertical scrollbar */
  const float page_w = nk_window_get_content_region(ctx).w;
  const float tw = tip_width(ctx, page_w);

  /* ── summary: rating, problem count, rescan ── */
  draw_rating(ctx, A);
  {
    const SecCheck *lists[4] = { hw, fw.item, vuln.item, win.item };
    const int counts[4] = { HW_COUNT, FW_COUNT, CVULN_COUNT, WINP_COUNT };
    draw_summary(ctx, lists, counts, 4);
  }
#if !SECURE_PAGE_FINGERPRINT
  nk_layout_row_begin(ctx, NK_DYNAMIC, 26, 4);
  nk_layout_row_push(ctx, 0.18f);
  nk_spacer(ctx);
  nk_layout_row_push(ctx, 0.32f);
  if (nk_button_label(ctx, "Rescan"))
    scan_start_async(A);
  nk_layout_row_push(ctx, 0.32f);
  if (nk_button_label(ctx, "Save report")) {
    const SecList *lists[4] = { &hw_list, &fw_list, &cpu_list, &win_list };
    const char *titles[4] = { "Hardware protection", "Firmware & TPM", "CPU vulnerabilities",
                              "Windows protection" };
    save_report(A, lists, titles, 4);
  }
  nk_layout_row_push(ctx, 0.18f);
  nk_spacer(ctx);
  nk_layout_row_end(ctx);
#else
  nk_layout_row_begin(ctx, NK_DYNAMIC, 26, 3);
  nk_layout_row_push(ctx, 0.34f);
  if (nk_button_label(ctx, "Rescan"))
    scan_start_async(A);
  nk_layout_row_push(ctx, 0.33f);
  if (nk_button_label(ctx, "Generate fingerprint")) {
    Snapshot fp_snap;
    build_fingerprint_snapshot(A, &fp_snap);
    hardware_fingerprint_build(&fp_snap, A->fp_text, sizeof(A->fp_text));
    A->fp_win_open = 1;
  }
  nk_layout_row_push(ctx, 0.33f);
  if (nk_button_label(ctx, "Compare fingerprints")) {
    Snapshot fp_snap;
    build_fingerprint_snapshot(A, &fp_snap);
    hardware_fingerprint_compare(&fp_snap, A->fp_text, sizeof(A->fp_text));
    A->fp_win_open = 1;
  }
  nk_layout_row_end(ctx);
#endif /* SECURE_PAGE_FINGERPRINT */

  /* ── sections ── */
  UiSection sec_ui;
  if (ui_section_begin(ctx, &sec_ui, "SecHardware", "Hardware protection",
                       list_height(ctx, &hw_list, tw, uefi_ok), &g_hw_collapsed)) {
    draw_list(ctx, &hw_list, tw, uefi_ok);
    nk_group_end(ctx);
  }
  ui_section_end(ctx, &sec_ui);

  if (ui_section_begin(ctx, &sec_ui, "SecFirmware", "Firmware & TPM",
                       list_height(ctx, &fw_list, tw, uefi_ok), &g_fw_collapsed)) {
    draw_list(ctx, &fw_list, tw, uefi_ok);
    nk_group_end(ctx);
  }
  ui_section_end(ctx, &sec_ui);

  if (ui_section_begin(ctx, &sec_ui, "SecCpuVuln", "CPU vulnerabilities",
                       list_height(ctx, &cpu_list, tw, uefi_ok) +
                           (vuln.available ? 0.0f : ROW_H + ctx->style.window.spacing.y),
                       &g_cpu_collapsed)) {
    if (!vuln.available) {
      nk_layout_row_dynamic(ctx, ROW_H, 1);
      nk_label(ctx, "This Windows version does not report speculation control data.",
               NK_TEXT_LEFT);
    }
    draw_list(ctx, &cpu_list, tw, uefi_ok);
    nk_group_end(ctx);
  }
  ui_section_end(ctx, &sec_ui);

  if (ui_section_begin(ctx, &sec_ui, "SecWindows", "Windows protection",
                       list_height(ctx, &win_list, tw, uefi_ok), &g_win_collapsed)) {
    draw_list(ctx, &win_list, tw, uefi_ok);
    nk_group_end(ctx);
  }
  ui_section_end(ctx, &sec_ui);

  nk_group_end(ctx); /* SecurePage */
}
