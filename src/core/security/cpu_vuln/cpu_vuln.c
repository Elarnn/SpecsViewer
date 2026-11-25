// cpu_vuln.c — speculative-execution vulnerabilities of the CPU and the state
// of their Windows mitigations.
//
// Source: NtQuerySystemInformation
//   SystemSpeculationControlInformation (201): two flag words
//   SystemKernelVaShadowInformation     (196): KVA shadow / L1TF flags
// — the same data Microsoft's Get-SpeculationControlSettings evaluates. No
// administrator rights are needed. Bits a Windows build does not know stay
// 0, so every verdict checks the matching "reported" bit first.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <cpuid.h>
#include "../secure.h"

/* SystemSpeculationControlInformation, first word */
#define SCF_BPB_ENABLED               0x00000001u
#define SCF_BPB_DISABLED_POLICY       0x00000002u
#define SCF_BPB_DISABLED_NO_HW        0x00000004u
#define SCF_SPEC_CTRL_ENUMERATED      0x00000008u
#define SCF_SPEC_CMD_ENUMERATED       0x00000010u
#define SCF_SSBD_AVAILABLE            0x00000100u
#define SCF_SSBD_SUPPORTED            0x00000200u
#define SCF_SSBD_SYSTEM_WIDE          0x00000400u
#define SCF_SSBD_REQUIRED             0x00001000u
#define SCF_RETPOLINE_ENABLED         0x00004000u
#define SCF_ENHANCED_IBRS             0x00010000u
#define SCF_HV_L1TF_STATUS_AVAILABLE  0x00020000u
#define SCF_HV_L1TF_NOT_AFFECTED      0x00040000u
#define SCF_ENHANCED_IBRS_REPORTED    0x00800000u
#define SCF_MDS_HW_PROTECTED          0x01000000u
#define SCF_MB_CLEAR_ENABLED          0x02000000u
#define SCF_MB_CLEAR_REPORTED         0x04000000u

/* second word */
#define SCF2_SBDR_SSDP_HW_PROTECTED   0x00000001u
#define SCF2_FBSDP_HW_PROTECTED       0x00000002u
#define SCF2_PSDP_HW_PROTECTED        0x00000004u
#define SCF2_FB_CLEAR_ENABLED         0x00000008u
#define SCF2_FB_CLEAR_REPORTED        0x00000010u
#define SCF2_BHB_ENABLED              0x00000020u
#define SCF2_BHB_DISABLED_POLICY      0x00000040u
#define SCF2_BHB_DISABLED_NO_HW       0x00000080u
#define SCF2_RDCL_HW_PROTECTED_REP    0x00000800u
#define SCF2_RDCL_HW_PROTECTED        0x00001000u

/* SystemKernelVaShadowInformation */
#define KVA_ENABLED                   0x00000001u
#define KVA_REQUIRED                  0x00000010u
#define KVA_REQUIRED_AVAILABLE        0x00000020u
#define KVA_L1TF_MITIGATION_PRESENT   0x00002000u

#define SystemKernelVaShadowInformation     196
#define SystemSpeculationControlInformation 201

typedef LONG(NTAPI *PFN_NtQuerySystemInformation)(ULONG, PVOID, ULONG, PULONG);

static const char *k_name[CVULN_COUNT] = {
  "Spectre v1", "Spectre v2", "Meltdown", "Spec. Store Bypass",
  "L1 Terminal Fault", "MDS", "MMIO Stale Data", "Branch History Inj."
};
static const char *k_cve[CVULN_COUNT] = {
  "CVE-2017-5753", "CVE-2017-5715", "CVE-2017-5754", "CVE-2018-3639",
  "CVE-2018-3620", "CVE-2018-12130", "CVE-2022-21166", "CVE-2022-0001"
};

const char *cpu_vuln_name(int id) { return (id >= 0 && id < CVULN_COUNT) ? k_name[id] : ""; }
const char *cpu_vuln_cve(int id)  { return (id >= 0 && id < CVULN_COUNT) ? k_cve[id] : ""; }

static void set(SecCheck *c, SecState s, const char *v) {
  c->state = s;
  snprintf(c->value, sizeof(c->value), "%s", v);
}

static int cpu_is_amd(void) {
  unsigned a, b, c, d;
  if (!__get_cpuid(0, &a, &b, &c, &d))
    return 0;
  /* "AuthenticAMD": ebx="Auth" edx="enti" ecx="cAMD"; also "HygonGenuine" */
  return (b == 0x68747541u && d == 0x69746E65u && c == 0x444D4163u) ||
         (b == 0x6F677948u && d == 0x6E65476Eu && c == 0x656E6975u);
}

int cpu_vuln_query(CpuVulnInfo *out) {
  if (!out)
    return 0;
  memset(out, 0, sizeof(*out));
  for (int i = 0; i < CVULN_COUNT; i++)
    set(&out->item[i], SECST_UNKNOWN, "Unknown");

  PFN_NtQuerySystemInformation q = (PFN_NtQuerySystemInformation)(void *)
      GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQuerySystemInformation");
  if (!q)
    return 0;

  ULONG f[2] = {0, 0}, got = 0;
  int have2 = 0;
  if (q(SystemSpeculationControlInformation, f, sizeof(f), &got) == 0) {
    have2 = got >= sizeof(f);
  } else {
    f[0] = f[1] = 0; /* older builds know only the first word */
    if (q(SystemSpeculationControlInformation, f, sizeof(f[0]), &got) != 0)
      return 0;
  }
  ULONG kva = 0;
  const int have_kva = q(SystemKernelVaShadowInformation, &kva, sizeof(kva), &got) == 0;

  const unsigned f1 = f[0], f2 = f[1];
  const int amd = cpu_is_amd();
  out->available = 1;
  out->flags1 = f1;
  out->flags2 = f2;
  out->kva    = kva;

  /* Spectre v1: no hardware fix; compilers and the kernel insert fences */
  set(&out->item[CVULN_SPECTRE_V1], SECST_OK, "Mitigated (software)");

  /* Spectre v2 */
  {
    SecCheck *c = &out->item[CVULN_SPECTRE_V2];
    if (f1 & SCF_BPB_ENABLED) {
      if ((f1 & SCF_ENHANCED_IBRS_REPORTED) && (f1 & SCF_ENHANCED_IBRS))
        set(c, SECST_OK, "Mitigated (Enhanced IBRS)");
      else if (f1 & SCF_RETPOLINE_ENABLED)
        set(c, SECST_OK, "Mitigated (Retpoline)");
      else
        set(c, SECST_OK, "Mitigated (IBRS / IBPB)");
    } else if (f1 & SCF_BPB_DISABLED_NO_HW) {
      set(c, SECST_BAD, "Vulnerable: no microcode support");
    } else if (f1 & SCF_BPB_DISABLED_POLICY) {
      set(c, SECST_BAD, "Vulnerable: disabled by system policy");
    } else {
      set(c, SECST_BAD, "Vulnerable");
    }
  }

  /* Meltdown */
  {
    SecCheck *c = &out->item[CVULN_MELTDOWN];
    if (have2 && (f2 & SCF2_RDCL_HW_PROTECTED_REP) && (f2 & SCF2_RDCL_HW_PROTECTED))
      set(c, SECST_OK, "Not affected (hardware)");
    else if (have_kva && (kva & KVA_REQUIRED_AVAILABLE) && !(kva & KVA_REQUIRED))
      set(c, SECST_OK, "Not affected");
    else if (have_kva && (kva & KVA_ENABLED))
      set(c, SECST_OK, "Mitigated (KVA shadow)");
    else if (amd)
      set(c, SECST_OK, "Not affected (AMD)");
    else if (have_kva)
      set(c, SECST_BAD, "Vulnerable: KVA shadow off");
  }

  /* Speculative Store Bypass: Windows leaves SSBD off by default */
  {
    SecCheck *c = &out->item[CVULN_SSB];
    if (!(f1 & SCF_SSBD_REQUIRED) && (f1 & SCF_SSBD_AVAILABLE))
      set(c, SECST_OK, "Not affected");
    else if (f1 & SCF_SSBD_SYSTEM_WIDE)
      set(c, SECST_OK, "Mitigated (SSBD system-wide)");
    else if (f1 & SCF_SSBD_SUPPORTED)
      set(c, SECST_WARN, "Mitigation off (Windows default)");
    else if (f1 & SCF_SSBD_REQUIRED)
      set(c, SECST_BAD, "Vulnerable: no microcode support");
  }

  /* L1 Terminal Fault */
  {
    SecCheck *c = &out->item[CVULN_L1TF];
    if ((f1 & SCF_HV_L1TF_STATUS_AVAILABLE) && (f1 & SCF_HV_L1TF_NOT_AFFECTED))
      set(c, SECST_OK, "Not affected");
    else if (amd)
      set(c, SECST_OK, "Not affected (AMD)");
    else if (have_kva && (kva & KVA_REQUIRED_AVAILABLE) && !(kva & KVA_REQUIRED))
      set(c, SECST_OK, "Not affected");
    else if (have_kva && (kva & KVA_L1TF_MITIGATION_PRESENT))
      set(c, SECST_OK, "Mitigated");
    else if (have_kva)
      set(c, SECST_BAD, "Vulnerable");
  }

  /* Microarchitectural Data Sampling */
  {
    SecCheck *c = &out->item[CVULN_MDS];
    if (f1 & SCF_MB_CLEAR_REPORTED) {
      if (f1 & SCF_MDS_HW_PROTECTED)
        set(c, SECST_OK, "Not affected (hardware)");
      else if (f1 & SCF_MB_CLEAR_ENABLED)
        set(c, SECST_OK, "Mitigated (buffer clearing)");
      else
        set(c, SECST_BAD, "Vulnerable");
    } else if (amd) {
      set(c, SECST_OK, "Not affected (AMD)");
    }
  }

  /* MMIO Stale Data. CPUs released before 2022 that are not affected often
     do not report the immunity bits either, so an unmitigated state is only a
     warning. */
  {
    SecCheck *c = &out->item[CVULN_MMIO];
    const unsigned immune = SCF2_SBDR_SSDP_HW_PROTECTED | SCF2_FBSDP_HW_PROTECTED |
                            SCF2_PSDP_HW_PROTECTED;
    if (amd)
      set(c, SECST_OK, "Not affected (AMD)");
    else if (have2 && (f2 & SCF2_FB_CLEAR_REPORTED)) {
      if ((f2 & immune) == immune)
        set(c, SECST_OK, "Not affected (hardware)");
      else if (f2 & SCF2_FB_CLEAR_ENABLED)
        set(c, SECST_OK, "Mitigated (buffer clearing)");
      else
        set(c, SECST_WARN, "Immunity not reported");
    }
  }

  /* Branch History Injection: Intel only; Windows keeps it off by default */
  {
    SecCheck *c = &out->item[CVULN_BHI];
    if (amd)
      set(c, SECST_OK, "Not affected (AMD)");
    else if (have2) {
      if (f2 & SCF2_BHB_ENABLED)
        set(c, SECST_OK, "Mitigated (BHB clearing)");
      else if (f2 & SCF2_BHB_DISABLED_NO_HW)
        set(c, SECST_INFO, "No hardware support");
      else if (f2 & SCF2_BHB_DISABLED_POLICY)
        set(c, SECST_WARN, "Mitigation off (Windows default)");
    }
  }
  return 1;
}
