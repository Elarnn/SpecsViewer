// winprot_collect.c — Windows protection settings for the Secure page:
// antivirus and its definitions, firewall, UAC, SmartScreen, LSA protection,
// the vulnerable driver blocklist and Windows Update. Everything works
// without administrator rights.

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <oleauto.h>
#include <wbemidl.h>
#include <netfw.h>
#include <tlhelp32.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../secure.h"

static const char *k_name[WINP_COUNT] = {
  "Antivirus", "Virus definitions", "Firewall", "User Account Control",
  "SmartScreen", "LSA protection", "Driver blocklist", "Windows version",
  "Windows Update"
};
const char *winprot_name(int id) { return (id >= 0 && id < WINP_COUNT) ? k_name[id] : ""; }

static void set(SecCheck *c, SecState s, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  c->state = s;
  vsnprintf(c->value, sizeof(c->value), fmt, ap);
  va_end(ap);
}

/* ── registry ────────────────────────────────────────────────────────────── */

static int reg_dword(HKEY root, const char *key, const char *name, DWORD *out) {
  DWORD type = 0, v = 0, cb = sizeof(v);
  if (RegGetValueA(root, key, name, RRF_RT_REG_DWORD, &type, &v, &cb) != ERROR_SUCCESS)
    return 0;
  *out = v;
  return 1;
}

static int reg_str(HKEY root, const char *key, const char *name, char *out, DWORD sz) {
  DWORD cb = sz;
  if (RegGetValueA(root, key, name, RRF_RT_REG_SZ, NULL, out, &cb) != ERROR_SUCCESS) {
    out[0] = '\0';
    return 0;
  }
  return 1;
}

static int reg_key_exists(HKEY root, const char *key) {
  HKEY h;
  if (RegOpenKeyExA(root, key, 0, KEY_READ, &h) != ERROR_SUCCESS)
    return 0;
  RegCloseKey(h);
  return 1;
}

static DWORD os_build(void) {
  char b[16];
  if (reg_str(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
              "CurrentBuildNumber", b, sizeof(b)))
    return (DWORD)strtoul(b, NULL, 10);
  return 0;
}

/* ── WMI ─────────────────────────────────────────────────────────────────── */

static IWbemServices *wmi_open(IWbemLocator *loc, const wchar_t *ns) {
  IWbemServices *svc = NULL;
  BSTR b = SysAllocString(ns);
  HRESULT hr = IWbemLocator_ConnectServer(loc, b, NULL, NULL, NULL, 0, NULL, NULL, &svc);
  SysFreeString(b);
  if (FAILED(hr) || !svc)
    return NULL;
  CoSetProxyBlanket((IUnknown *)svc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, NULL,
                    RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, NULL, EOAC_NONE);
  return svc;
}

static IEnumWbemClassObject *wmi_query(IWbemServices *svc, const wchar_t *wql) {
  IEnumWbemClassObject *e = NULL;
  BSTR lang = SysAllocString(L"WQL"), q = SysAllocString(wql);
  HRESULT hr = IWbemServices_ExecQuery(svc, lang, q,
                                       WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
                                       NULL, &e);
  SysFreeString(lang);
  SysFreeString(q);
  return SUCCEEDED(hr) ? e : NULL;
}

static IWbemClassObject *wmi_next(IEnumWbemClassObject *e) {
  IWbemClassObject *o = NULL;
  ULONG n = 0;
  if (!e || FAILED(IEnumWbemClassObject_Next(e, 8000, 1, &o, &n)) || n == 0)
    return NULL;
  return o;
}

/* -1 = missing */
static long long wmi_int(IWbemClassObject *o, const wchar_t *prop) {
  VARIANT v;
  VariantInit(&v);
  long long r = -1;
  if (SUCCEEDED(IWbemClassObject_Get(o, prop, 0, &v, NULL, NULL))) {
    switch (v.vt) {
    case VT_BOOL: r = v.boolVal ? 1 : 0; break;
    case VT_I4:   r = v.lVal; break;
    case VT_UI4:  r = v.ulVal; break;
    case VT_I2:   r = v.iVal; break;
    case VT_UI1:  r = v.bVal; break;
    case VT_BSTR: if (v.bstrVal) r = _wtoi64(v.bstrVal); break;
    default: break;
    }
  }
  VariantClear(&v);
  return r;
}

static int wmi_str(IWbemClassObject *o, const wchar_t *prop, char *out, int sz) {
  VARIANT v;
  VariantInit(&v);
  out[0] = '\0';
  int ok = 0;
  if (SUCCEEDED(IWbemClassObject_Get(o, prop, 0, &v, NULL, NULL)) && v.vt == VT_BSTR && v.bstrVal) {
    ok = WideCharToMultiByte(CP_UTF8, 0, v.bstrVal, -1, out, sz, NULL, NULL) > 0;
    out[sz - 1] = '\0';
  }
  VariantClear(&v);
  return ok;
}

/* ── antivirus ───────────────────────────────────────────────────────────── */

/* Security Center productState: byte 1 = 0x10/0x11 enabled,
   byte 0 = 0x00 definitions up to date, 0x10 out of date. */
#define WSC_ENABLED(s)  ((((s) >> 8) & 0xF0u) == 0x10u)
#define WSC_OUTDATED(s) (((s) & 0xF0u) == 0x10u)

typedef struct AvState {
  char third_name[64];     /* active non-Microsoft antivirus, "" = none   */
  int  third_outdated;
  int  wsc_ok;             /* Security Center answered                    */
  int  def_present;        /* Defender status available                   */
  int  def_rtp;            /* real-time protection                        */
  int  def_av_enabled;
  int  def_passive;        /* passive mode next to another antivirus      */
  long long def_sig_age;   /* days, -1 = unknown                          */
} AvState;

static void query_antivirus(IWbemLocator *loc, AvState *av) {
  IWbemServices *svc = wmi_open(loc, L"ROOT\\SecurityCenter2");
  if (svc) {
    IEnumWbemClassObject *e = wmi_query(svc, L"SELECT displayName, productState FROM AntiVirusProduct");
    if (e) {
      av->wsc_ok = 1;
      IWbemClassObject *o;
      while ((o = wmi_next(e)) != NULL) {
        char name[64];
        wmi_str(o, L"displayName", name, sizeof(name));
        long long st = wmi_int(o, L"productState");
        if (st >= 0 && WSC_ENABLED((unsigned)st) && !strstr(name, "Defender") &&
            !av->third_name[0]) {
          snprintf(av->third_name, sizeof(av->third_name), "%s", name);
          av->third_outdated = WSC_OUTDATED((unsigned)st);
        }
        IWbemClassObject_Release(o);
      }
      IEnumWbemClassObject_Release(e);
    }
    IWbemServices_Release(svc);
  }

  svc = wmi_open(loc, L"ROOT\\Microsoft\\Windows\\Defender");
  if (svc) {
    IEnumWbemClassObject *e = wmi_query(svc,
        L"SELECT AntivirusEnabled, RealTimeProtectionEnabled, AntivirusSignatureAge, "
        L"AMRunningMode FROM MSFT_MpComputerStatus");
    IWbemClassObject *o = wmi_next(e);
    if (o) {
      av->def_present    = 1;
      av->def_av_enabled = wmi_int(o, L"AntivirusEnabled") == 1;
      av->def_rtp        = wmi_int(o, L"RealTimeProtectionEnabled") == 1;
      av->def_sig_age    = wmi_int(o, L"AntivirusSignatureAge");
      char mode[48];
      wmi_str(o, L"AMRunningMode", mode, sizeof(mode));
      av->def_passive = strstr(mode, "assive") != NULL; /* "Passive Mode", "SxS Passive Mode" */
      IWbemClassObject_Release(o);
    }
    if (e) IEnumWbemClassObject_Release(e);
    IWbemServices_Release(svc);
  }
}

static void eval_antivirus(const AvState *av, WinProtInfo *out) {
  SecCheck *a = &out->item[WINP_ANTIVIRUS], *s = &out->item[WINP_SIGNATURES];

  if (av->third_name[0]) {
    set(a, SECST_OK, "%s", av->third_name);
    if (av->third_outdated)
      set(s, SECST_BAD, "Out of date");
    else
      set(s, SECST_OK, "Up to date");
    return;
  }

  if (av->def_present && av->def_av_enabled && !av->def_passive) {
    if (av->def_rtp)
      set(a, SECST_OK, "Microsoft Defender");
    else
      set(a, SECST_BAD, "Defender: real-time protection off");
  } else if (av->def_present || av->wsc_ok) {
    set(a, SECST_BAD, "No active antivirus");
  }

  if (av->def_present && av->def_sig_age >= 0) {
    const long long d = av->def_sig_age;
    if (d <= 3)
      set(s, SECST_OK, d == 0 ? "Updated today" : "Updated %lld day(s) ago", d);
    else if (d <= 14)
      set(s, SECST_WARN, "Updated %lld days ago", d);
    else
      set(s, SECST_BAD, "Updated %lld days ago", d);
  }
}

/* ── firewall ────────────────────────────────────────────────────────────── */

/* not exported by MinGW's libuuid (values from netfw.idl) */
static const CLSID k_clsid_NetFwPolicy2 =
    {0xE2B3C97F, 0x6AE1, 0x41AC, {0x81, 0x7A, 0xF6, 0xF9, 0x21, 0x66, 0xD7, 0xDD}};
static const IID k_iid_INetFwPolicy2 =
    {0x98325047, 0xC671, 0x4174, {0x8D, 0x81, 0xDE, 0xFC, 0xD3, 0xF0, 0x31, 0x86}};

static void query_firewall(IWbemLocator *loc, WinProtInfo *out) {
  SecCheck *c = &out->item[WINP_FIREWALL];

  /* a third-party firewall registered in Security Center replaces Windows' */
  char third[64] = "";
  IWbemServices *svc = wmi_open(loc, L"ROOT\\SecurityCenter2");
  if (svc) {
    IEnumWbemClassObject *e = wmi_query(svc, L"SELECT displayName, productState FROM FirewallProduct");
    IWbemClassObject *o;
    while (e && (o = wmi_next(e)) != NULL) {
      char name[64];
      wmi_str(o, L"displayName", name, sizeof(name));
      long long st = wmi_int(o, L"productState");
      if (st >= 0 && WSC_ENABLED((unsigned)st) && !third[0])
        snprintf(third, sizeof(third), "%s", name);
      IWbemClassObject_Release(o);
    }
    if (e) IEnumWbemClassObject_Release(e);
    IWbemServices_Release(svc);
  }

  INetFwPolicy2 *fw = NULL;
  if (FAILED(CoCreateInstance(&k_clsid_NetFwPolicy2, NULL, CLSCTX_INPROC_SERVER,
                              &k_iid_INetFwPolicy2, (void **)&fw)) || !fw) {
    if (third[0]) set(c, SECST_OK, "%s", third);
    return;
  }

  static const struct { NET_FW_PROFILE_TYPE2 t; const char *name; } prof[3] = {
    { NET_FW_PROFILE2_DOMAIN,  "Domain"  },
    { NET_FW_PROFILE2_PRIVATE, "Private" },
    { NET_FW_PROFILE2_PUBLIC,  "Public"  },
  };
  long active = 0;
  INetFwPolicy2_get_CurrentProfileTypes(fw, &active);

  char off[48] = "";
  int off_active = 0, off_any = 0;
  for (int i = 0; i < 3; i++) {
    VARIANT_BOOL on = VARIANT_TRUE;
    if (FAILED(INetFwPolicy2_get_FirewallEnabled(fw, prof[i].t, &on)) || on)
      continue;
    off_any = 1;
    if (active & prof[i].t)
      off_active = 1;
    size_t l = strlen(off);
    snprintf(off + l, sizeof(off) - l, "%s%s", l ? ", " : "", prof[i].name);
  }
  INetFwPolicy2_Release(fw);

  if (third[0] && off_any)
    set(c, SECST_OK, "%s", third);
  else if (!off_any)
    set(c, SECST_OK, "On (all profiles)");
  else if (off_active)
    set(c, SECST_BAD, "Off: %s", off);
  else
    set(c, SECST_WARN, "Off: %s (not active now)", off);
}

/* ── UAC, SmartScreen ────────────────────────────────────────────────────── */

static void query_uac(WinProtInfo *out) {
  SecCheck *c = &out->item[WINP_UAC];
  const char *k = "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System";
  DWORD lua = 1, cpba = 5, secure = 1;
  reg_dword(HKEY_LOCAL_MACHINE, k, "EnableLUA", &lua);
  reg_dword(HKEY_LOCAL_MACHINE, k, "ConsentPromptBehaviorAdmin", &cpba);
  reg_dword(HKEY_LOCAL_MACHINE, k, "PromptOnSecureDesktop", &secure);

  if (!lua)
    set(c, SECST_BAD, "Off");
  else if (cpba == 0)
    set(c, SECST_BAD, "Never notify");
  else if (cpba == 2)
    set(c, SECST_OK, "Always notify");
  else if (cpba == 5 && secure)
    set(c, SECST_OK, "On (default)");
  else if (cpba == 5)
    set(c, SECST_WARN, "On, no secure desktop");
  else
    set(c, SECST_OK, "On");
}

static void query_smartscreen(WinProtInfo *out) {
  SecCheck *c = &out->item[WINP_SMARTSCREEN];
  DWORD pol = 0;
  if (reg_dword(HKEY_LOCAL_MACHINE, "SOFTWARE\\Policies\\Microsoft\\Windows\\System",
                "EnableSmartScreen", &pol)) {
    set(c, pol ? SECST_OK : SECST_WARN, pol ? "On (policy)" : "Off (policy)");
    return;
  }
  char v[32];
  if (reg_str(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer",
              "SmartScreenEnabled", v, sizeof(v)) && _stricmp(v, "Off") == 0)
    set(c, SECST_WARN, "Off");
  else
    set(c, SECST_OK, "On");
}

/* ── LSA protection: the real state of lsass.exe ─────────────────────────── */

static DWORD find_pid(const char *exe) {
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE)
    return 0;
  PROCESSENTRY32 pe;
  pe.dwSize = sizeof(pe);
  DWORD pid = 0;
  for (BOOL ok = Process32First(snap, &pe); ok; ok = Process32Next(snap, &pe))
    if (_stricmp(pe.szExeFile, exe) == 0) { pid = pe.th32ProcessID; break; }
  CloseHandle(snap);
  return pid;
}

static void query_lsa(WinProtInfo *out) {
  SecCheck *c = &out->item[WINP_LSA];
  DWORD pid = find_pid("lsass.exe");
  HANDLE h = pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : NULL;
  if (h) {
    PROCESS_PROTECTION_LEVEL_INFORMATION pl;
    memset(&pl, 0, sizeof(pl));
    BOOL ok = GetProcessInformation(h, ProcessProtectionLevelInfo, &pl, sizeof(pl));
    CloseHandle(h);
    if (ok) {
      if (pl.ProtectionLevel == PROTECTION_LEVEL_NONE)
        set(c, SECST_WARN, "Off");
      else
        set(c, SECST_OK, "On (lsass is protected)");
      return;
    }
  }
  /* without administrator rights lsass cannot be opened: use the setting */
  DWORD v = 0;
  if (reg_dword(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Control\\Lsa", "RunAsPPL", &v))
    set(c, v ? SECST_OK : SECST_WARN, v ? "On (configured)" : "Off");
  else
    set(c, SECST_UNKNOWN, "Unknown (needs administrator)");
}

/* ── Windows version support ─────────────────────────────────────────────── */

typedef struct OsRelease {
  DWORD build;
  const char *name;
  int home_end;   /* yyyymmdd, Home / Pro            */
  int ent_end;    /* yyyymmdd, Enterprise / Education */
} OsRelease;

/* Microsoft lifecycle (Windows 10 22H2 ended for every edition without ESU) */
static const OsRelease k_os[] = {
  { 19045, "Win 10 22H2", 20251014, 20251014 },
  { 22000, "21H2", 20231010, 20241008 },
  { 22621, "22H2", 20241008, 20251014 },
  { 22631, "23H2", 20251111, 20261110 },
  { 26100, "24H2", 20261013, 20271012 },
  { 26200, "25H2", 20271012, 20281010 },
};

static void query_os_support(WinProtInfo *out) {
  SecCheck *c = &out->item[WINP_OS_SUPPORT];
  const DWORD build = os_build();
  if (!build)
    return;

  char ed[48] = "";
  reg_str(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "EditionID",
          ed, sizeof(ed));
  const int ent = strstr(ed, "Enterprise") || strstr(ed, "Education");

  SYSTEMTIME now;
  GetLocalTime(&now);
  const int today = now.wYear * 10000 + now.wMonth * 100 + now.wDay;

  const OsRelease *r = NULL;
  for (size_t i = 0; i < sizeof(k_os) / sizeof(k_os[0]); i++)
    if (k_os[i].build == build) r = &k_os[i];

  if (!r) {
    if (build > k_os[sizeof(k_os) / sizeof(k_os[0]) - 1].build)
      set(c, SECST_OK, "Build %lu: supported", (unsigned long)build);
    else
      set(c, SECST_BAD, "Build %lu: no longer supported", (unsigned long)build);
    return;
  }
  const int end = ent ? r->ent_end : r->home_end;
  const int y = end / 10000, m = (end / 100) % 100, d = end % 100;
  if (today > end)
    set(c, SECST_BAD, "%s: support ended %04d-%02d-%02d", r->name, y, m, d);
  else if (today + 10000 > end) /* less than a year left */
    set(c, SECST_WARN, "%s: support until %04d-%02d-%02d", r->name, y, m, d);
  else
    set(c, SECST_OK, "%s: supported until %04d-%02d-%02d", r->name, y, m, d);
}

/* ── vulnerable driver blocklist ─────────────────────────────────────────── */

static void query_driver_blocklist(WinProtInfo *out, int hvci) {
  SecCheck *c = &out->item[WINP_DRIVER_BLOCK];
  DWORD v = 0;
  if (hvci == 1) {
    set(c, SECST_OK, "On (enforced by HVCI)");
  } else if (reg_dword(HKEY_LOCAL_MACHINE, "SYSTEM\\CurrentControlSet\\Control\\CI\\Config",
                       "VulnerableDriverBlocklistEnable", &v)) {
    set(c, v ? SECST_OK : SECST_WARN, v ? "On" : "Off");
  } else {
    /* default: on since Windows 11 22H2 */
    if (os_build() >= 22621)
      set(c, SECST_OK, "On (default)");
    else
      set(c, SECST_WARN, "Off (default)");
  }
}

/* ── Windows Update ──────────────────────────────────────────────────────── */

/* InstalledOn of Win32_QuickFixEngineering is "M/D/YYYY" (or a FILETIME in
   hex on some old entries, skipped). Returns days since 1970, -1 if bad. */
static long date_days(const char *s, int *y, int *m, int *d) {
  if (sscanf(s, "%d/%d/%d", m, d, y) != 3 || *y < 2000 || *m < 1 || *m > 12 || *d < 1 || *d > 31)
    return -1;
  SYSTEMTIME st;
  memset(&st, 0, sizeof(st));
  st.wYear = (WORD)*y; st.wMonth = (WORD)*m; st.wDay = (WORD)*d;
  FILETIME ft;
  if (!SystemTimeToFileTime(&st, &ft)) return -1;
  ULARGE_INTEGER u;
  u.LowPart = ft.dwLowDateTime; u.HighPart = ft.dwHighDateTime;
  return (long)(u.QuadPart / 864000000000ull);
}

static void query_updates(IWbemLocator *loc, WinProtInfo *out) {
  SecCheck *c = &out->item[WINP_UPDATES];

  const int reboot =
      reg_key_exists(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\WindowsUpdate\\Auto Update\\RebootRequired") ||
      reg_key_exists(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Component Based Servicing\\RebootPending");

  long best = -1;
  int by = 0, bm = 0, bd = 0;
  IWbemServices *svc = wmi_open(loc, L"ROOT\\CIMV2");
  if (svc) {
    IEnumWbemClassObject *e = wmi_query(svc, L"SELECT InstalledOn FROM Win32_QuickFixEngineering");
    IWbemClassObject *o;
    while (e && (o = wmi_next(e)) != NULL) {
      char s[32];
      int y, m, d;
      if (wmi_str(o, L"InstalledOn", s, sizeof(s))) {
        long days = date_days(s, &y, &m, &d);
        if (days > best) { best = days; by = y; bm = m; bd = d; }
      }
      IWbemClassObject_Release(o);
    }
    if (e) IEnumWbemClassObject_Release(e);
    IWbemServices_Release(svc);
  }

  if (best < 0) {
    if (reboot) set(c, SECST_WARN, "Restart pending");
    return;
  }
  FILETIME now;
  GetSystemTimeAsFileTime(&now);
  ULARGE_INTEGER u;
  u.LowPart = now.dwLowDateTime; u.HighPart = now.dwHighDateTime;
  long age = (long)(u.QuadPart / 864000000000ull) - best;
  if (age < 0) age = 0;

  const SecState s = age > 90 ? SECST_BAD : (age > 45 || reboot) ? SECST_WARN : SECST_OK;
  if (reboot)
    set(c, s, "%ld day%s ago, restart pending", age, age == 1 ? "" : "s");
  else
    set(c, s, "%ld day%s ago (%04d-%02d-%02d)", age, age == 1 ? "" : "s", by, bm, bd);
}

/* ── public ──────────────────────────────────────────────────────────────── */

int winprot_query(WinProtInfo *out, int hvci) {
  if (!out)
    return 0;
  memset(out, 0, sizeof(*out));
  for (int i = 0; i < WINP_COUNT; i++)
    set(&out->item[i], SECST_UNKNOWN, "Unknown");

  query_uac(out);
  query_smartscreen(out);
  query_lsa(out);
  query_driver_blocklist(out, hvci);
  query_os_support(out);

  HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  const int uninit = SUCCEEDED(hr);
  if (FAILED(hr) && hr != RPC_E_CHANGED_MODE)
    return 1;
  hr = CoInitializeSecurity(NULL, -1, NULL, NULL, RPC_C_AUTHN_LEVEL_DEFAULT,
                            RPC_C_IMP_LEVEL_IMPERSONATE, NULL, EOAC_NONE, NULL);
  (void)hr; /* RPC_E_TOO_LATE: already set by an earlier query, fine */

  IWbemLocator *loc = NULL;
  if (SUCCEEDED(CoCreateInstance(&CLSID_WbemLocator, NULL, CLSCTX_INPROC_SERVER,
                                 &IID_IWbemLocator, (void **)&loc)) && loc) {
    AvState av;
    memset(&av, 0, sizeof(av));
    av.def_sig_age = -1;
    query_antivirus(loc, &av);
    eval_antivirus(&av, out);
    query_firewall(loc, out);
    query_updates(loc, out);
    IWbemLocator_Release(loc);
  }
  if (uninit)
    CoUninitialize();
  return 1;
}
