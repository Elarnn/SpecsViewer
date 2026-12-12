#include "config.h"
#include "app.h"
#include "ui/themes/themes.h"
#include <stdio.h>
#include <windows.h>

static void build_paths(char *out_dir, char *out_file, size_t sz) {
    char exe[MAX_PATH];
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    char *sep = strrchr(exe, '\\');
    if (sep) *sep = '\0';
    snprintf(out_dir,  sz, "%s\\config",              exe);
    snprintf(out_file, sz, "%s\\config\\settings.cfg", exe);
}

void config_load(struct AppState *S) {
    char dir[MAX_PATH], path[MAX_PATH];
    build_paths(dir, path, MAX_PATH);

    FILE *f = fopen(path, "r");
    if (!f) return;

    char line[64];
    while (fgets(line, sizeof(line), f)) {
        int v;
        if (sscanf(line, "theme=%d",           &v) == 1 &&
            v >= 0 && v < THEME_COUNT) {
            S->active_theme = v;
            theme_apply_nk(S->ctx, (AppTheme)v);
        }
        if (sscanf(line, "dont_ask_update=%d", &v) == 1)
            S->update_dont_ask = v ? 1 : 0;
        if (sscanf(line, "dont_ask_usermode=%d", &v) == 1)
            S->usermode_warn_dont_ask = v ? 1 : 0;
        if (sscanf(line, "tray_hint_shown=%d", &v) == 1)
            S->tray_hint_shown = v ? 1 : 0;
        if (sscanf(line, "cpu_sel=%d", &v) == 1 &&
            v >= 0 && v < MAX_CPU_DEVICES)
            S->pref_cpu_sel = v;
        if (sscanf(line, "gpu_sel=%d", &v) == 1 &&
            v >= 0 && v < MAX_GPU_DEVICES)
            S->pref_gpu_sel = v;
        if (sscanf(line, "stab_test=%d", &v) == 1 && v >= 0 && v < STAB_TEST_COUNT)
            S->stab_test_sel = v;
        if (sscanf(line, "stab_duration=%d", &v) == 1 && v >= 0 && v < 16)
            S->stab_dur_sel = v;
        if (sscanf(line, "stab_custom_min=%d", &v) == 1 && v >= 1 && v <= 99999)
            S->stab_custom_min = v;
        if (sscanf(line, "stab_stop_on_error=%d", &v) == 1)
            S->stab_stop_on_error = v ? 1 : 0;
        if (sscanf(line, "ram_test=%d", &v) == 1 && v >= 0 && v < RAM_TEST_COUNT)
            S->ram_test_sel = v;
        if (sscanf(line, "ram_amount=%d", &v) == 1 && v >= 0 && v < RAM_AMOUNT_COUNT)
            S->ram_amount_sel = v;
        if (sscanf(line, "ram_duration=%d", &v) == 1 && v >= 0 && v < 16)
            S->ram_dur_sel = v;
        if (sscanf(line, "ram_custom_min=%d", &v) == 1 && v >= 1 && v <= 99999)
            S->ram_custom_min = v;
        if (sscanf(line, "ram_stop_on_error=%d", &v) == 1)
            S->ram_stop_on_error = v ? 1 : 0;
        if (sscanf(line, "gpu_test_mode=%d", &v) == 1 && v >= 0 && v < GPUS_MODE_COUNT)
            S->gpus_mode_sel = v;
        if (sscanf(line, "gpu_test_res=%d", &v) == 1 && v >= 0 && v < GPUS_RES_COUNT)
            S->gpus_res_sel = v;
        if (sscanf(line, "gpu_test_duration=%d", &v) == 1 && v >= 0 && v < 16)
            S->gpus_dur_sel = v;
        if (sscanf(line, "gpu_test_custom_min=%d", &v) == 1 && v >= 1 && v <= 99999)
            S->gpus_custom_min = v;
        if (sscanf(line, "gpu_test_stop_on_error=%d", &v) == 1)
            S->gpus_stop_on_error = v ? 1 : 0;
        if (sscanf(line, "gpu_test_temp_stop=%d", &v) == 1)
            S->gpus_temp_stop = v ? 1 : 0;
        if (sscanf(line, "gpu_test_temp_limit=%d", &v) == 1 && v >= 0 && v < 5)
            S->gpus_temp_sel = v;
        if (sscanf(line, "gpu_test_device=%d", &v) == 1 && v >= -1 && v < MAX_GPU_DEVICES)
            S->gpus_dev_sel = v;
    }
    fclose(f);
}

void config_save(const struct AppState *S) {
    char dir[MAX_PATH], path[MAX_PATH];
    build_paths(dir, path, MAX_PATH);

    CreateDirectoryA(dir, NULL);
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "theme=%d\n",              S->active_theme);
    fprintf(f, "dont_ask_update=%d\n",   S->update_dont_ask);
    fprintf(f, "dont_ask_usermode=%d\n", S->usermode_warn_dont_ask);
    fprintf(f, "tray_hint_shown=%d\n",   S->tray_hint_shown);
    fprintf(f, "cpu_sel=%d\n",           S->pref_cpu_sel);
    fprintf(f, "gpu_sel=%d\n",           S->pref_gpu_sel);
    fprintf(f, "stab_test=%d\n",         S->stab_test_sel);
    fprintf(f, "stab_duration=%d\n",     S->stab_dur_sel);
    fprintf(f, "stab_custom_min=%d\n",   S->stab_custom_min);
    fprintf(f, "stab_stop_on_error=%d\n", S->stab_stop_on_error ? 1 : 0);
    fprintf(f, "ram_test=%d\n",          S->ram_test_sel);
    fprintf(f, "ram_amount=%d\n",        S->ram_amount_sel);
    fprintf(f, "ram_duration=%d\n",      S->ram_dur_sel);
    fprintf(f, "ram_custom_min=%d\n",    S->ram_custom_min);
    fprintf(f, "ram_stop_on_error=%d\n", S->ram_stop_on_error ? 1 : 0);
    fprintf(f, "gpu_test_mode=%d\n",          S->gpus_mode_sel);
    fprintf(f, "gpu_test_res=%d\n",           S->gpus_res_sel);
    fprintf(f, "gpu_test_duration=%d\n",      S->gpus_dur_sel);
    fprintf(f, "gpu_test_custom_min=%d\n",    S->gpus_custom_min);
    fprintf(f, "gpu_test_stop_on_error=%d\n", S->gpus_stop_on_error ? 1 : 0);
    fprintf(f, "gpu_test_temp_stop=%d\n",     S->gpus_temp_stop ? 1 : 0);
    fprintf(f, "gpu_test_temp_limit=%d\n",    S->gpus_temp_sel);
    fprintf(f, "gpu_test_device=%d\n",        S->gpus_dev_sel);
    fclose(f);
}
