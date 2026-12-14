// app_tray.c
// Single instance and the tray icon (see app_tray.h).
//
// A hidden top-level window of class "SpecsViewer.Tray" receives the tray
// icon's messages and doubles as the address a second launch uses to find
// the running instance. A second launch posts WM_SV_ACTIVATE to it; the
// message is allowed through UIPI, so a non-elevated launch (a plain
// shortcut) also reaches an elevated instance.
#include "app_tray.h"
#include "app.h"
#include "config.h"
#include <shellapi.h>
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>

/* test builds may set their own names to run next to the installed program */
#ifndef TRAY_CLASS
#define TRAY_CLASS     L"SpecsViewer.Tray"
#endif
#ifndef INSTANCE_MUTEX
#define INSTANCE_MUTEX L"Local\\SpecsViewer.Instance"
#endif

#define WM_SV_TRAY     (WM_APP + 1)  /* tray icon callback        */
#define WM_SV_ACTIVATE (WM_APP + 2)  /* a second launch: show up  */

#define ID_TRAY_OPEN    1
#define ID_TRAY_OVERLAY 2
#define ID_TRAY_EXIT    3

static HANDLE           g_mutex;
static HWND             g_tray_hwnd;
static UINT             g_taskbar_created;
static NOTIFYICONDATAW  g_nid;
static struct AppState *g_S;

/* ── single instance ─────────────────────────────────────────────────────── */

int instance_signal_existing(void) {
  HWND h = FindWindowW(TRAY_CLASS, NULL);
  if (!h) return 0;
  /* let the running instance take the foreground (we got the right to it
     from the shell that launched us) */
  AllowSetForegroundWindow(ASFW_ANY);
  PostMessageW(h, WM_SV_ACTIVATE, 0, 0);
  return 1;
}

int instance_lock(void) {
  g_mutex = CreateMutexW(NULL, FALSE, INSTANCE_MUTEX);
  /* ERROR_ACCESS_DENIED: an elevated instance owns it and we are not */
  DWORD err = GetLastError();
  if (g_mutex && err != ERROR_ALREADY_EXISTS) return 1;
  if (g_mutex) { CloseHandle(g_mutex); g_mutex = NULL; }

  /* the other instance is still starting: wait for its window */
  for (int i = 0; i < 100; i++) {
    if (instance_signal_existing()) break;
    Sleep(100);
  }
  return 0;
}

/* ── main window ─────────────────────────────────────────────────────────── */

void app_window_hide(struct AppState *S) {
  if (S->hidden) return;
  S->hidden = 1;
  S->theme_panel_open = 0;
  glfwHideWindow(S->window);

  /* first time: tell where the program went */
  if (!S->tray_hint_shown && g_tray_hwnd) {
    S->tray_hint_shown = 1;
    config_save(S);
    NOTIFYICONDATAW n = g_nid;
    n.uFlags = NIF_INFO;
    n.dwInfoFlags = NIIF_INFO;
    wcscpy(n.szInfoTitle, L"SpecsViewer is still running");
    wcscpy(n.szInfo, L"It keeps working in the background. "
                     L"Click the tray icon to open it, right-click to exit.");
    Shell_NotifyIconW(NIM_MODIFY, &n);
  }
}

void app_window_show(struct AppState *S) {
  S->hidden = 0;
  glfwShowWindow(S->window);
  if (glfwGetWindowAttrib(S->window, GLFW_ICONIFIED))
    glfwRestoreWindow(S->window);
  HWND h = glfwGetWin32Window(S->window);
  SetForegroundWindow(h);
}

/* ── tray icon ───────────────────────────────────────────────────────────── */

static void tray_add(void) {
  Shell_NotifyIconW(NIM_ADD, &g_nid);
}

static void tray_menu(HWND hwnd) {
  struct AppState *S = g_S;
  HMENU m = CreatePopupMenu();
  if (!m) return;
  AppendMenuW(m, MF_STRING, ID_TRAY_OPEN, L"Open SpecsViewer");
  AppendMenuW(m, MF_STRING | (S->overlay_enabled ? MF_CHECKED : 0),
              ID_TRAY_OVERLAY, L"Show overlay");
  AppendMenuW(m, MF_SEPARATOR, 0, NULL);
  AppendMenuW(m, MF_STRING, ID_TRAY_EXIT, L"Exit");
  SetMenuDefaultItem(m, ID_TRAY_OPEN, FALSE);

  POINT pt;
  GetCursorPos(&pt);
  /* the menu closes on an outside click only if its owner is foreground */
  SetForegroundWindow(hwnd);
  TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, NULL);
  PostMessageW(hwnd, WM_NULL, 0, 0);
  DestroyMenu(m);
}

static LRESULT CALLBACK tray_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  struct AppState *S = g_S;
  if (msg == WM_SV_ACTIVATE) {
    if (S) app_window_show(S);
    return 0;
  }
  if (msg == WM_SV_TRAY) {
    switch ((UINT)lp) {
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
      if (S) app_window_show(S);
      break;
    case WM_RBUTTONUP:
      if (S) tray_menu(hwnd);
      break;
    }
    return 0;
  }
  if (msg == WM_COMMAND && S) {
    switch (LOWORD(wp)) {
    case ID_TRAY_OPEN:
      app_window_show(S);
      break;
    case ID_TRAY_OVERLAY:
      S->overlay_enabled = !S->overlay_enabled;
      if (S->overlay_enabled) overlay_show(&S->overlay);
      else                    overlay_hide(&S->overlay);
      break;
    case ID_TRAY_EXIT:
      S->quit = 1;
      break;
    }
    return 0;
  }
  if (g_taskbar_created && msg == g_taskbar_created) {
    tray_add(); /* Explorer restarted: the icon is gone */
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

int tray_init(struct AppState *S) {
  g_S = S;
  HINSTANCE inst = GetModuleHandleW(NULL);

  WNDCLASSEXW wc = {0};
  wc.cbSize        = sizeof(wc);
  wc.lpfnWndProc   = tray_wndproc;
  wc.hInstance     = inst;
  wc.lpszClassName = TRAY_CLASS;
  RegisterClassExW(&wc);

  /* a real (never shown) top-level window: FindWindow finds it, and the
     tray menu needs a window that can be made foreground */
  g_tray_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, TRAY_CLASS, L"SpecsViewer",
                                WS_POPUP, 0, 0, 0, 0, NULL, NULL, inst, NULL);
  if (!g_tray_hwnd) return 0;

  /* an elevated instance still hears a plain launch and Explorer */
  g_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
  ChangeWindowMessageFilterEx(g_tray_hwnd, WM_SV_ACTIVATE, MSGFLT_ALLOW, NULL);
  if (g_taskbar_created)
    ChangeWindowMessageFilterEx(g_tray_hwnd, g_taskbar_created, MSGFLT_ALLOW, NULL);

  memset(&g_nid, 0, sizeof(g_nid));
  g_nid.cbSize           = sizeof(g_nid);
  g_nid.hWnd             = g_tray_hwnd;
  g_nid.uID              = 1;
  g_nid.uFlags           = NIF_ICON | NIF_MESSAGE | NIF_TIP;
  g_nid.uCallbackMessage = WM_SV_TRAY;
  g_nid.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                  GetSystemMetrics(SM_CXSMICON),
                                  GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
  wcscpy(g_nid.szTip, L"SpecsViewer");
  tray_add();
  return 1;
}

void tray_shutdown(void) {
  if (g_tray_hwnd) {
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    DestroyWindow(g_tray_hwnd);
    g_tray_hwnd = NULL;
  }
  if (g_nid.hIcon) { DestroyIcon(g_nid.hIcon); g_nid.hIcon = NULL; }
  if (g_mutex) { CloseHandle(g_mutex); g_mutex = NULL; }
  g_S = NULL;
}
