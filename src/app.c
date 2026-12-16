// app.c
#include "app.h"
#include "ui/ui.h"
#include "ui/nk_common.h"
#include "config.h"
#include "update/update_dialog.h"
#include "net/bench_sync.h"
#include "app_tray.h"
#include <stdio.h>

#define FAIL(MSG) \
    do { MessageBoxA(NULL, MSG, "SpecsViewer error", MB_OK | MB_ICONERROR); return 0; } while (0)

int app_init(struct AppState *S, int w, int h, const char *title) {
    /* GLFW + window */
    if (!glfwInit())
        FAIL("glfwInit failed");

    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 2);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 1);
    glfwWindowHint(GLFW_RESIZABLE,  GLFW_FALSE);
    glfwWindowHint(GLFW_DECORATED,  GLFW_FALSE);
    glfwWindowHint(GLFW_VISIBLE,    GLFW_FALSE);

    S->window = glfwCreateWindow(w, h, title, NULL, NULL);
    if (!S->window) {
        glfwTerminate();
        FAIL("glfwCreateWindow failed (OpenGL not supported)");
    }
    glfwMakeContextCurrent(S->window);
    glfwSwapInterval(1);

    snprintf(S->title, sizeof(S->title), "%s", title);

    /* Win32: icon, drag WndProc, DWM sharp corners */
    titlebar_win32_setup(S->window);

    /* OpenGL */
    if (!gladLoadGLLoader((GLADloadproc)glfwGetProcAddress))
        FAIL("gladLoadGLLoader failed");

    /* UI icons */
    ui_icons_load(S);

    /* App state defaults — must come before config_load so config can override */
    InitializeCriticalSection(&S->scan_cs);
    S->scan_thread     = NULL;
    S->scan_stop_event = CreateEventA(NULL, TRUE, FALSE, NULL);
    S->scan_state      = SCAN_IDLE;
    S->scan_progress   = 0;
    S->sec_ready       = 0;
    S->fp_win_open     = 0;
    S->fp_text[0]      = '\0';

    S->updater.state         = UPDATE_IDLE;
    S->updater.thread        = NULL;
    S->updater.latest_ver[0] = '\0';
    S->updater_asked   = 0;
    S->update_dont_ask = 0;

    S->devsel_open  = DEVSEL_NONE;
    S->devsel_anim  = 0.0f;
    S->devsel_anchor = nk_rect(0, 0, 0, 0);
    S->pref_cpu_sel = 0;
    S->pref_gpu_sel = 0;

    /* stability test settings (config_load may override them) */
    S->stab_test_sel      = 0;
    S->stab_dur_sel       = 1;
    S->stab_custom_min    = 60;
    S->stab_stop_on_error = 1;

    /* RAM test settings (config_load may override them) */
    S->ram_test_sel      = RAM_TEST_MIXED;
    S->ram_amount_sel    = RAM_AMOUNT_70;
    S->ram_dur_sel       = 1;
    S->ram_custom_min    = 60;
    S->ram_stop_on_error = 1;

    /* GPU test settings (config_load may override them) */
    S->gpus_mode_sel      = GPUS_MODE_SHADER;
    S->gpus_res_sel       = GPUS_RES_1080;
    S->gpus_dur_sel       = 1;
    S->gpus_custom_min    = 60;
    S->gpus_stop_on_error = 0;
    S->gpus_temp_stop     = 1;   /* on by default: the stress test is a power virus */
    S->gpus_temp_sel      = 3;   /* 90 C */
    S->gpus_dev_sel       = -1;  /* follow the GPU page until chosen */

    /* Nuklear: init, fonts, default theme */
    nk_setup_init(S);
    config_load(S); /* override theme and dont_ask from saved config */
    bench_init(&S->bench);
    stab_init(&S->stab);
    ram_init(&S->ram);
    gpu_stress_init(&S->gpus);
    bench_sync_init(&S->bench_sync);
    S->overlay_enabled = 0;
    overlay_init(&S->overlay, S->window);

    /* Backend + updater */
    if (!backend_start(&S->backend, S->pref_cpu_sel, S->pref_gpu_sel))
        FAIL("backend_start failed");

    update_check_start(&S->updater);
    bench_sync_fetch_refs(&S->bench_sync);

    tray_init(S);
    glfwShowWindow(S->window);
    return 1;
}

void app_frame(struct AppState *S) {
    if (!S->updater_asked && !S->update_dont_ask &&
        (int)S->updater.state == UPDATE_AVAILABLE) {
        S->updater_asked = 1;

        int dont_ask = 0;
        int yes = update_dialog_show(S->updater.latest_ver, &dont_ask);
        if (dont_ask) {
            S->update_dont_ask = 1;
            config_save(S);
        }
        if (yes)
            update_launch_updater(&S->updater);
    }

    /* the updater is running and force-kills us (taskkill /f): leave on our
       own first, so the settings are saved and no dead tray icon stays */
    if (S->updater.launched) {
        S->quit = 1;
        return;
    }

    /* closed to the tray: keep the sensors, the GPU test watch and the
       overlay going, draw nothing (a hidden window does not wait for the
       vsync, so wait for messages instead of spinning) */
    if (S->hidden) {
        glfwWaitEventsTimeout(0.1);
        glfwSetWindowShouldClose(S->window, 0);
        if (S->hidden) {
            backend_poll_all_gpus(&S->backend, (S->overlay_enabled && S->overlay.visible) ||
                                                   ui_gpu_stress_needs_all_gpus(S));
            backend_read(&S->backend, &S->snap);
            ui_gpu_stress_update(S);
            sensors_update_graphs(S);
            if (S->overlay_enabled && S->overlay.hwnd)
                overlay_frame(&S->overlay, &S->snap, S->window);
            return;
        }
    }

    glfwPollEvents();
    /* the close button and Alt+F4 quit, unless the sensor overlay is on:
       then the window goes to the tray and the overlay stays */
    if (glfwWindowShouldClose(S->window)) {
        glfwSetWindowShouldClose(S->window, 0);
        if (S->overlay_enabled)
            app_window_hide(S);
        else
            S->quit = 1;
        return;
    }
    nk_glfw3_new_frame(&S->nkglfw);

    /* the overlay shows every discrete GPU, the GPU test reads the card it
       runs on: poll the other GPUs only then */
    backend_poll_all_gpus(&S->backend, (S->overlay_enabled && S->overlay.visible) ||
                                           ui_gpu_stress_needs_all_gpus(S));
    backend_read(&S->backend, &S->snap);
    /* GPU test: sensors for its window and the temperature limit, on every page */
    ui_gpu_stress_update(S);
    sensors_update_graphs(S);
    ui_frame(S);

    nk_setup_render(S);

    if (S->overlay_enabled && S->overlay.hwnd)
        overlay_frame(&S->overlay, &S->snap, S->window);
}

void app_shutdown(struct AppState *S) {
    /* stopping the workers takes a moment: disappear at once */
    if (S->window) glfwHideWindow(S->window);
    tray_shutdown();
    config_save(S);
    ui_icons_free(S);

    if (S->scan_stop_event) SetEvent(S->scan_stop_event);
    if (S->scan_thread) {
        WaitForSingleObject(S->scan_thread, INFINITE);
        CloseHandle(S->scan_thread);
        S->scan_thread = NULL;
    }
    if (S->scan_stop_event) {
        CloseHandle(S->scan_stop_event);
        S->scan_stop_event = NULL;
    }
    DeleteCriticalSection(&S->scan_cs);

    update_cleanup(&S->updater);
    overlay_shutdown(&S->overlay);
    bench_sync_shutdown(&S->bench_sync);
    stab_shutdown(&S->stab);
    ram_shutdown(&S->ram);
    gpu_stress_shutdown(&S->gpus);
    bench_shutdown(&S->bench);
    backend_stop(&S->backend);

    nk_setup_shutdown(S);

    if (S->window) glfwDestroyWindow(S->window);
    glfwTerminate();
}
