// main.c
#include "app.h"
#include "app_tray.h"
#include "onstart/privilege.h"
#include "onstart/winring_check.h"

int main(void) {
  static struct AppState S = {0};

  /* already running (maybe hidden in the tray): bring it up instead */
  if (instance_signal_existing())
    return 0;

  int elevated = app_is_elevated();
  if (elevated)
    winring_ensure();   /* download DLL+SYS if missing, may restart */

  /* after winring_ensure: its elevated restart must not see us as running */
  if (!instance_lock())
    return 0;

  if (elevated)
    app_driver_load();

  const char *title = elevated ? "SpecsViewer (full-mode)" : "SpecsViewer (user-mode)";
  if (!app_init(&S, 760, 656, title))
    return -1;

  if (!elevated && !S.usermode_warn_dont_ask)
    S.usermode_warn_open = 1;

  /* closing the window hides it to the tray; "Exit" in the tray menu quits */
  while (!S.quit)
    app_frame(&S);

  app_shutdown(&S);
  if (elevated)
    app_driver_unload();
  return 0;
}
