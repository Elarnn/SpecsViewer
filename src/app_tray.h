// app_tray.h
// Single instance and the notification-area (tray) icon.
//
// Closing the main window hides it: the program keeps running in the
// background (overlay, running tests) with an icon among the hidden icons.
// Launching SpecsViewer again brings the running window back instead of
// starting a second copy.
#pragma once

struct AppState;

/* Another SpecsViewer is running: ask it to show its window. Returns 1 if one
   was found (the caller should exit), 0 otherwise. */
int  instance_signal_existing(void);

/* Take the single-instance lock. Returns 0 if another instance holds it (it
   has then been asked to show its window, the caller should exit). */
int  instance_lock(void);

/* Create the tray icon and the window that receives its messages. */
int  tray_init(struct AppState *S);
void tray_shutdown(void);

/* Main window: hide to the tray / bring back to the front. */
void app_window_hide(struct AppState *S);
void app_window_show(struct AppState *S);
