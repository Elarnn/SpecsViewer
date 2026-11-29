// fw_collect.c — firmware and TPM details for the Secure page:
// BIOS age, CPU microcode, virtualization in the firmware, Secure Boot 2023
// certificates and the TPM (vendor, spec revision, firmware version).
// Everything works without administrator rights: the TPM is asked through
// TBS (TPM2_GetCapability is allowed for standard users), the Secure Boot
// certificate state comes from the registry key Windows keeps for the 2023
// certificate rollout.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tbs.h>
#include <cpuid.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../secure.h"

#ifndef PF_VIRT_FIRMWARE_ENABLED
#define PF_VIRT_FIRMWARE_ENABLED 21
#endif

static const char *k_name[FW_COUNT] = {
  "BIOS", "CPU microcode", "Virtualization (VT-x / SVM)", "Secure Boot certificates",
  "TPM", "TPM firmware"
};
const char *fw_name(int id) { return (id >= 0 && id < FW_COUNT) ? k_name[id] : ""; }

static void set(SecCheck *c, SecState s, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  c->state = s;
  vsnprintf(c->value, sizeof(c->value), fmt, ap);
  va_end(ap);
}

static int reg_str(const char *key, const char *name, char *out, DWORD sz) {
  DWORD cb = sz;
  out[0] = '\0';
  return RegGetValueA(HKEY_LOCAL_MACHINE, key, name, RRF_RT_REG_SZ, NULL, out, &cb) == ERROR_SUCCESS;
}

static int reg_dword(const char *key, const char *name, DWORD *out) {
  DWORD cb = sizeof(*out);
  return RegGetValueA(HKEY_LOCAL_MACHINE, key, name, RRF_RT_REG_DWORD, NULL, out, &cb) == ERROR_SUCCESS;
}

/* ── BIOS ────────────────────────────────────────────────────────────────── */

static void query_bios(FwInfo *out) {
  SecCheck *c = &out->item[FW_BIOS];
  const char *k = "HARDWARE\\DESCRIPTION\\System\\BIOS";
  char ver[64], date[32];
  reg_str(k, "BIOSVersion", ver, sizeof(ver));
  if (!reg_str(k, "BIOSReleaseDate", date, sizeof(date))) {
    if (ver[0]) set(c, SECST_INFO, "%s", ver);
    return;
  }
  int m = 0, d = 0, y = 0;
  if (sscanf(date, "%d/%d/%d", &m, &d, &y) != 3 || y < 1990) {
    set(c, SECST_INFO, "%s (%s)", ver[0] ? ver : "-", date);
    return;
  }
  SYSTEMTIME now;
  GetLocalTime(&now);
  const int months = (now.wYear - y) * 12 + (now.wMonth - m);
  const int years = months / 12;
  /* an old BIOS may still be the newest one for an old machine: a warning */
  const SecState s = months > 24 ? SECST_WARN : SECST_OK;
  if (years >= 1)
    set(c, s, "%s, %04d-%02d-%02d (%d year%s old)", ver, y, m, d, years, years == 1 ? "" : "s");
  else
    set(c, s, "%s, %04d-%02d-%02d", ver, y, m, d);
}

/* ── microcode ───────────────────────────────────────────────────────────── */

/* "Update Revision" is REG_BINARY: Intel keeps the revision in the high
   dword, AMD in the low one. */
static unsigned microcode_rev(const char *name) {
  BYTE b[8] = {0};
  DWORD cb = sizeof(b);
  if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                   name, RRF_RT_REG_BINARY, NULL, b, &cb) != ERROR_SUCCESS || cb < 8)
    return 0;
  unsigned lo = (unsigned)b[0] | (unsigned)b[1] << 8 | (unsigned)b[2] << 16 | (unsigned)b[3] << 24;
  unsigned hi = (unsigned)b[4] | (unsigned)b[5] << 8 | (unsigned)b[6] << 16 | (unsigned)b[7] << 24;
  return hi ? hi : lo;
}

static void query_microcode(FwInfo *out) {
  SecCheck *c = &out->item[FW_MICROCODE];
  const unsigned cur = microcode_rev("Update Revision");
  const unsigned prev = microcode_rev("Previous Update Revision");
  if (!cur)
    return;
  if (prev && prev != cur)
    set(c, SECST_INFO, "0x%X (Windows updated it from 0x%X)", cur, prev);
  else
    set(c, SECST_INFO, "Revision 0x%X", cur);
}

/* ── virtualization ──────────────────────────────────────────────────────── */

static int hypervisor_present(void) {
  unsigned a, b, c, d;
  if (!__get_cpuid(1, &a, &b, &c, &d))
    return 0;
  return (c >> 31) & 1;
}

static void query_virt(FwInfo *out, int vbs) {
  SecCheck *c = &out->item[FW_VIRT];
  /* under Hyper-V / VBS Windows itself runs in a virtual machine and the
     flag below may read 0: a running hypervisor proves it is enabled */
  if (vbs == 1 || hypervisor_present())
    set(c, SECST_OK, "Enabled (in use by Hyper-V / VBS)");
  else if (IsProcessorFeaturePresent(PF_VIRT_FIRMWARE_ENABLED))
    set(c, SECST_OK, "Enabled");
  else
    set(c, SECST_WARN, "Disabled in the firmware");
}

/* ── Secure Boot 2023 certificates ───────────────────────────────────────── */

/* Windows tracks the rollout in HKLM\SYSTEM\...\SecureBoot\Servicing:
   WindowsUEFICA2023Capable 0 = not in DB, 1 = in DB, 2 = in DB and the boot
   manager signed with it is in use; UEFICA2023Status NotStarted /
   InProgress / Updated. */
static void query_sb_certs(FwInfo *out) {
  SecCheck *c = &out->item[FW_SB_CERTS];
  const char *k = "SYSTEM\\CurrentControlSet\\Control\\SecureBoot\\Servicing";
  DWORD capable = 0;
  char status[32];
  const int have_cap = reg_dword(k, "WindowsUEFICA2023Capable", &capable);
  const int have_st = reg_str(k, "UEFICA2023Status", status, sizeof(status));

  if (!have_cap && !have_st) {
    set(c, SECST_UNKNOWN, "Not reported by this Windows build");
    return;
  }
  if (capable == 2 || _stricmp(status, "Updated") == 0)
    set(c, SECST_OK, "2023 certificates in use");
  else if (capable == 1)
    set(c, SECST_OK, "2023 certificate installed");
  else if (_stricmp(status, "InProgress") == 0)
    set(c, SECST_INFO, "Update to 2023 certificates in progress");
  else
    set(c, SECST_WARN, "Only the expired 2011 certificates");
}

/* ── TPM ─────────────────────────────────────────────────────────────────── */

static unsigned be32(const BYTE *p) {
  return (unsigned)p[0] << 24 | (unsigned)p[1] << 16 | (unsigned)p[2] << 8 | p[3];
}

#define TPM_PT_FAMILY_INDICATOR 0x100
#define TPM_PT_REVISION         0x102
#define TPM_PT_MANUFACTURER     0x105
#define TPM_PT_VENDOR_STRING_1  0x106
#define TPM_PT_FIRMWARE_1       0x10B
#define TPM_PT_FIRMWARE_2       0x10C

/* TPM2_GetCapability(TPM_CAP_TPM_PROPERTIES, 0x100, 13): fixed properties */
static int tpm_properties(unsigned props[13]) {
  TBS_CONTEXT_PARAMS2 p;
  memset(&p, 0, sizeof(p));
  p.version = TBS_CONTEXT_VERSION_TWO;
  p.includeTpm20 = 1;
  TBS_HCONTEXT h = 0;
  if (Tbsi_Context_Create((PCTBS_CONTEXT_PARAMS)&p, &h) != TBS_SUCCESS)
    return 0;

  static const BYTE cmd[22] = {
    0x80, 0x01,             /* TPM_ST_NO_SESSIONS       */
    0x00, 0x00, 0x00, 22,   /* size                     */
    0x00, 0x00, 0x01, 0x7A, /* TPM_CC_GetCapability     */
    0x00, 0x00, 0x00, 0x06, /* TPM_CAP_TPM_PROPERTIES   */
    0x00, 0x00, 0x01, 0x00, /* first: PT_FIXED (0x100)  */
    0x00, 0x00, 0x00, 13    /* count                    */
  };
  BYTE resp[512];
  UINT32 len = sizeof(resp);
  int ok = 0;
  memset(props, 0, 13 * sizeof(unsigned));
  if (Tbsip_Submit_Command(h, TBS_COMMAND_LOCALITY_ZERO, TBS_COMMAND_PRIORITY_NORMAL, cmd,
                           sizeof(cmd), resp, &len) == TBS_SUCCESS &&
      len >= 19 && be32(resp + 6) == 0) {
    /* tag(2) size(4) rc(4) moreData(1) capability(4) count(4) {prop, value}* */
    const unsigned n = be32(resp + 15);
    for (unsigned i = 0; i < n && 19 + (i + 1) * 8 <= len; i++) {
      const unsigned prop = be32(resp + 19 + i * 8);
      if (prop >= 0x100 && prop < 0x100 + 13)
        props[prop - 0x100] = be32(resp + 23 + i * 8);
    }
    ok = 1;
  }
  Tbsip_Context_Close(h);
  return ok;
}

static void fourcc(unsigned v, char out[5]) {
  out[0] = (char)(v >> 24); out[1] = (char)(v >> 16); out[2] = (char)(v >> 8); out[3] = (char)v;
  out[4] = 0;
  for (int i = 3; i >= 0 && (out[i] == ' ' || out[i] == 0); i--) out[i] = 0;
}

static const char *tpm_vendor(const char *id, int *firmware_tpm) {
  static const struct { const char *id, *name; int fw; } v[] = {
    { "INTC", "Intel PTT", 1 },   { "AMD", "AMD fTPM", 1 },     { "MSFT", "Microsoft", 1 },
    { "IFX", "Infineon", 0 },     { "NTC", "Nuvoton", 0 },      { "STM", "STMicroelectronics", 0 },
    { "ATML", "Atmel", 0 },       { "NSM", "National Semi.", 0 }, { "QCOM", "Qualcomm", 1 },
    { "IBM", "IBM", 0 },          { "ROCC", "Fuzhou Rockchip", 1 }, { "GOOG", "Google", 0 },
  };
  for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++)
    if (strcmp(id, v[i].id) == 0) { *firmware_tpm = v[i].fw; return v[i].name; }
  *firmware_tpm = -1;
  return NULL;
}

/* Infineon ROCA (CVE-2017-15361): weak RSA key generation. Affected firmware
   lines and the first fixed version of each, after Microsoft ADV170012. */
static int infineon_roca(unsigned major, unsigned minor) {
  switch (major) {
  case 4: return minor < 34 || (minor >= 40 && minor < 43);
  case 5: return minor < 62;
  case 6: return minor < 43;
  case 7: return minor < 62;
  default: return 0;
  }
}

static void query_tpm(FwInfo *out) {
  SecCheck *t = &out->item[FW_TPM], *f = &out->item[FW_TPM_FW];

  TPM_DEVICE_INFO di;
  memset(&di, 0, sizeof(di));
  if (Tbsi_GetDeviceInfo(sizeof(di), &di) != TBS_SUCCESS) {
    set(t, SECST_INFO, "No TPM found");
    set(f, SECST_INFO, "-");
    return;
  }
  if (di.tpmVersion == TPM_VERSION_12) {
    set(t, SECST_WARN, "TPM 1.2 (Windows 11 needs 2.0)");
    return; /* GetCapability below is a TPM 2.0 command */
  }

  unsigned p[13];
  if (!tpm_properties(p)) {
    set(t, SECST_OK, "TPM 2.0");
    return;
  }
  char id[5], vs[5];
  fourcc(p[TPM_PT_MANUFACTURER - 0x100], id);
  fourcc(p[TPM_PT_VENDOR_STRING_1 - 0x100], vs);
  int fw_tpm = -1;
  const char *vendor = tpm_vendor(id, &fw_tpm);
  const unsigned rev = p[TPM_PT_REVISION - 0x100]; /* 138 = 1.38 */

  (void)fw_tpm; /* firmware vs discrete is explained in the tip */
  set(t, SECST_OK, "%s%s%s, rev %u.%02u", vendor ? vendor : id, vs[0] ? " " : "", vs,
      rev / 100, rev % 100);

  const unsigned v1 = p[TPM_PT_FIRMWARE_1 - 0x100], v2 = p[TPM_PT_FIRMWARE_2 - 0x100];
  const unsigned major = v1 >> 16, minor = v1 & 0xFFFF;
  if (strcmp(id, "IFX") == 0 && infineon_roca(major, minor))
    set(f, SECST_BAD, "%u.%u: affected by ROCA, update it", major, minor);
  else
    set(f, SECST_INFO, "%u.%u.%u.%u", major, minor, v2 >> 16, v2 & 0xFFFF);
}

/* ── public ──────────────────────────────────────────────────────────────── */

int fw_query(FwInfo *out, int vbs) {
  if (!out)
    return 0;
  memset(out, 0, sizeof(*out));
  for (int i = 0; i < FW_COUNT; i++)
    set(&out->item[i], SECST_UNKNOWN, "Unknown");
  query_bios(out);
  query_microcode(out);
  query_virt(out, vbs);
  query_sb_certs(out);
  query_tpm(out);
  return 1;
}
