// secure.h — hardware security mechanisms, rating and hardware fingerprint
#pragma once
#include "../backend.h"
#include <stddef.h>
#include <stdint.h>

/* =================================
        HARDWARE SECURITY SCAN
   ================================= */
typedef struct HwSecInfo {
  int secure_boot; // 1/0/-1
  int uefi_mode;   // 1/0/-1
  int tpm20;       // 1/0/-1  (TPM 2.0 specifically)
  int bitlocker;   // 1/0/-1  (protection enabled on the system drive)
  int vbs;
  int hvci;
  int ftpm; // AMD firmware TPM
  int ptt;  // Intel Platform Trust Technology
  int nx;
  int smep;
  int cet;
} HwSecInfo;

int hwsec_query_win(HwSecInfo *out);

/* One check of the CPU-vulnerability and Windows-protection lists:
   a traffic-light state plus a short value text ("Mitigated (eIBRS)"). */
typedef enum SecState {
  SECST_UNKNOWN = 0,
  SECST_OK,      /* protected / not affected       */
  SECST_WARN,    /* weaker than recommended        */
  SECST_BAD,     /* unprotected                    */
  SECST_INFO     /* neutral information            */
} SecState;

typedef struct SecCheck {
  SecState state;
  char     value[72];
} SecCheck;

/* =================================
         CPU VULNERABILITIES
   ================================= */
/* Read from NtQuerySystemInformation (speculation control and KVA shadow
   information, the source of Get-SpeculationControlSettings). */
enum CpuVuln {
  CVULN_SPECTRE_V1 = 0, /* CVE-2017-5753 bounds check bypass          */
  CVULN_SPECTRE_V2,     /* CVE-2017-5715 branch target injection      */
  CVULN_MELTDOWN,       /* CVE-2017-5754 rogue data cache load        */
  CVULN_SSB,            /* CVE-2018-3639 speculative store bypass     */
  CVULN_L1TF,           /* CVE-2018-3620 L1 terminal fault            */
  CVULN_MDS,            /* CVE-2018-12126/12127/12130, CVE-2019-11091 */
  CVULN_MMIO,           /* CVE-2022-21123/21125/21166 MMIO stale data */
  CVULN_BHI,            /* CVE-2022-0001 branch history injection     */
  CVULN_COUNT
};

typedef struct CpuVulnInfo {
  int      available;          /* 1 = the kernel reported speculation flags */
  unsigned flags1, flags2, kva;/* raw values, for the report                */
  SecCheck item[CVULN_COUNT];
} CpuVulnInfo;

int         cpu_vuln_query(CpuVulnInfo *out);
const char *cpu_vuln_name(int id); /* "Spectre v2"      */
const char *cpu_vuln_cve(int id);  /* "CVE-2017-5715"   */

/* =================================
          WINDOWS PROTECTION
   ================================= */
enum WinProt {
  WINP_ANTIVIRUS = 0,  /* active antivirus + real-time protection  */
  WINP_SIGNATURES,     /* antivirus definitions age                */
  WINP_FIREWALL,       /* firewall on the active network profiles  */
  WINP_UAC,            /* User Account Control level               */
  WINP_SMARTSCREEN,    /* SmartScreen for apps and files           */
  WINP_LSA,            /* LSA protection (lsass runs as PPL)       */
  WINP_DRIVER_BLOCK,   /* Microsoft vulnerable driver blocklist    */
  WINP_OS_SUPPORT,     /* Windows version still gets updates       */
  WINP_UPDATES,        /* last installed update, pending restart   */
  WINP_COUNT
};

typedef struct WinProtInfo {
  SecCheck item[WINP_COUNT];
} WinProtInfo;

/* =================================
            FIRMWARE & TPM
   ================================= */
enum FwCheck {
  FW_BIOS = 0,     /* BIOS version and age                               */
  FW_MICROCODE,    /* CPU microcode revision (BIOS / Windows loaded)     */
  FW_VIRT,         /* CPU virtualization enabled in the firmware         */
  FW_SB_CERTS,     /* Secure Boot 2023 certificates (2011 ones expired)  */
  FW_TPM,          /* TPM vendor, type and spec revision                 */
  FW_TPM_FW,       /* TPM firmware version, known vulnerable versions    */
  FW_COUNT
};

typedef struct FwInfo {
  SecCheck item[FW_COUNT];
} FwInfo;

/* vbs: VBS state from the hardware scan (1/0/-1) — a running hypervisor
   proves virtualization is enabled. No administrator rights needed. */
int         fw_query(FwInfo *out, int vbs);
const char *fw_name(int id);

/* hvci: HVCI state from the hardware scan (1/0/-1); while HVCI runs the
   vulnerable driver blocklist is always enforced. */
int         winprot_query(WinProtInfo *out, int hvci);
const char *winprot_name(int id);

/* =================================
               RATING
   ================================= */
typedef enum SecRatingLevel {
  SEC_RATE_GREEN = 0,
  SEC_RATE_YELLOW = 1,
  SEC_RATE_RED = 2,
  SEC_RATE_UNKNOWN = 3
} SecRatingLevel;

typedef struct SecRating {
  int score;            // 0..100
  SecRatingLevel level; // for UI color
  const char *label;    // "PROTECTED"/"WARNING"/"DANGEROUS"/"UNKNOWN"
} SecRating;

/* Rating built from the hardware security mechanisms in snap->data.sec. */
SecRating sec_rating_compute(const Snapshot *snap);

/* What lowers the rating: items that are off (or unknown) with the
   percentage points each one costs, biggest first. Returns the count. */
typedef struct SecRatingLoss {
  const char *name;
  int points;   /* percentage points of the score */
  int unknown;  /* 1 = state unknown (counts as half) */
} SecRatingLoss;
int sec_rating_losses(const Snapshot *snap, SecRatingLoss *out, int max);

/* =================================
         HARDWARE FINGERPRINT
   ================================= */
/* Currently unused: the feature is disabled on the Secure page, see the
   comment at the top of hardware_fingerprint.c. */
// Save current hardware fingerprint JSON to file selected by user.
// Returns: 1 saved, 0 canceled, -1 error. Human-readable status -> out.
int hardware_fingerprint_build(const Snapshot *snap, char *out, size_t out_sz);

// Compare current snapshot hardware fingerprint with JSON file selected by user.
// Returns: 1 match, 0 canceled, -1 error/mismatch. Human-readable status -> out.
int hardware_fingerprint_compare(const Snapshot *snap, char *out, size_t out_sz);
