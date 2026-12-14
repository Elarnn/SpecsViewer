#include "overlay.h"
#include "core/fps/fps_etw.h"
#include <string.h>
#include <stdio.h>
#include <wchar.h>

/* GDI overlay via UpdateLayeredWindow.
   Pixels where GDI drew (RGB != 0) get alpha=255; cleared pixels stay
   alpha=0. UpdateLayeredWindow with AC_SRC_ALPHA then composites correctly. */

/* ── layout constants ─────────────────────────────────────────────────── */
#define OVL_MARGIN   14
#define FONT_H       40   /* main text character height */
#define FSMALL_H     24   /* graph label/value character height */
#define ROW_H        54   /* text row height */
#define ROW_GAP       6
#define V_PAD        12
#define H_PAD        14
#define COL_GAP      22   /* space after the label and after the value column */
#define OUTLINE       2   /* dark text outline, px: readable on any background */
#define INIT_W      460   /* first window size, replaced by the measured one */

/* graph section */
#define GR_W        240   /* graph width */
#define GR_GAP_X     12
#define GR_H         44   /* graph row height */
#define GR_GAP        5
#define GR_PAD        8   /* top/bottom padding of graph section */

#define OVL_MAX_ROWS (3 + MAX_GPU_DEVICES) /* FPS, CPU, GPUs, RAM */

/* labels: light blue, apart from the green / yellow / red of the values */
#define COL_LABEL_TXT RGB(110, 200, 255)
#define COL_OUTLINE   RGB(12, 12, 12) /* not 0: black pixels stay transparent */

/* ── helpers ──────────────────────────────────────────────────────────── */

static COLORREF cr_load(double pct) {
    if (pct >= 80.0) return RGB(220,  60,  60);
    if (pct >= 50.0) return RGB(230, 180,  60);
    return                  RGB( 80, 210, 120);
}

static COLORREF cr_temp(int c) {
    if (c >= 85) return RGB(220,  60,  60);
    if (c >= 65) return RGB(230, 180,  60);
    return              RGB( 80, 210, 120);
}

/* frame rate: 60+ smooth, 30+ playable */
static COLORREF cr_fps(double fps) {
    if (fps >= 60.0) return RGB( 80, 210, 120);
    if (fps >= 30.0) return RGB(230, 180,  60);
    return                  RGB(220,  60,  60);
}

/* The process whose frame rate is shown: the one owning the foreground
   window, like FRAPS. Not SpecsViewer itself and not the desktop. */
static DWORD fps_target_pid(void) {
    static DWORD cached_pid;
    static int   cached_ok;
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    if (!fg) return 0;
    GetWindowThreadProcessId(fg, &pid);
    if (!pid || pid == GetCurrentProcessId()) return 0;
    if (pid != cached_pid) {
        cached_pid = pid;
        cached_ok  = 1;
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (h) {
            WCHAR path[MAX_PATH];
            DWORD n = MAX_PATH;
            if (QueryFullProcessImageNameW(h, 0, path, &n)) {
                const WCHAR *name = wcsrchr(path, L'\\');
                name = name ? name + 1 : path;
                if (_wcsicmp(name, L"explorer.exe") == 0) cached_ok = 0;
            }
            CloseHandle(h);
        }
    }
    return cached_ok ? pid : 0;
}

static int text_section_h(int n) {
    return 2 * V_PAD + n * ROW_H + (n - 1) * ROW_GAP;
}

static int graph_section_h(int n) {
    return GR_PAD + n * GR_H + (n - 1) * GR_GAP + GR_PAD;
}

static int total_h(int n_text, int advanced, int n_graphs) {
    return text_section_h(n_text) + (advanced ? graph_section_h(n_graphs) : 0);
}

static void rebuild_dib(OverlayState *o, int w, int h) {
    if (o->hbm) { DeleteObject(o->hbm); o->hbm = NULL; o->pbits = NULL; }
    BITMAPINFO bmi = {0};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = w;
    bmi.bmiHeader.biHeight      = -h;  /* top-down */
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    o->hbm = CreateDIBSection(o->hdc_mem, &bmi, DIB_RGB_COLORS,
                              (void **)&o->pbits, NULL, 0);
    SelectObject(o->hdc_mem, o->hbm);
    o->width  = w;
    o->height = h;
}

static LRESULT CALLBACK ovl_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static void graph_push(OvlGraph *g, float value) {
    double now = (double)GetTickCount64();
    if (!g->initialized) {
        for (int i = 0; i < OVL_GRAPH_COUNT; i++) g->values[i] = value;
        g->head        = 0;
        g->initialized = 1;
        g->last_t      = now;
        return;
    }
    if (now - g->last_t >= 500.0) {
        g->values[g->head] = value;
        g->head = (g->head + 1) % OVL_GRAPH_COUNT;
        g->last_t = now;
    }
}

/* text with a dark outline: stays readable on light and dark backgrounds */
static void wdraw(HDC hdc, int x, int y, const WCHAR *s, COLORREF c) {
    const int n = (int)wcslen(s);
    SetTextColor(hdc, COL_OUTLINE);
    for (int dy = -OUTLINE; dy <= OUTLINE; dy += OUTLINE)
        for (int dx = -OUTLINE; dx <= OUTLINE; dx += OUTLINE)
            if (dx || dy) TextOutW(hdc, x + dx, y + dy, s, n);
    SetTextColor(hdc, c);
    TextOutW(hdc, x, y, s, n);
}

static int text_w(HDC hdc, const WCHAR *s) {
    SIZE sz = {0, 0};
    GetTextExtentPoint32W(hdc, s, (int)wcslen(s), &sz);
    return sz.cx;
}

static void draw_graph(OverlayState *o, int x, int y, int w, int h,
                       const OvlGraph *g, COLORREF color) {
    if (!g->initialized || w < 2 || h < 2) return;

    HPEN pen     = CreatePen(PS_SOLID, 2, color);
    HPEN old_pen = (HPEN)SelectObject(o->hdc_mem, pen);

    int inner_top = y + 2;
    int inner_h   = h - 4;

    BOOL first = TRUE;
    for (int i = 0; i < OVL_GRAPH_COUNT; i++) {
        int   idx = (g->head + i) % OVL_GRAPH_COUNT;
        float v   = g->values[idx];
        if (v < 0.0f)   v = 0.0f;
        if (v > 100.0f) v = 100.0f;
        float t  = v / 100.0f;
        int   px = x + (int)((float)i * (w - 1) / (OVL_GRAPH_COUNT - 1));
        int   py = inner_top + inner_h - 1 - (int)(t * (inner_h - 1));
        if (first) { MoveToEx(o->hdc_mem, px, py, NULL); first = FALSE; }
        else        LineTo(o->hdc_mem, px, py);
    }

    SelectObject(o->hdc_mem, old_pen);
    DeleteObject(pen);
}

/* ── public API ───────────────────────────────────────────────────────── */

void overlay_init(OverlayState *o, struct GLFWwindow *share) {
    (void)share;
    memset(o, 0, sizeof(*o));

    WNDCLASSEXA wc = {0};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = ovl_wndproc;
    wc.hInstance     = GetModuleHandleA(NULL);
    wc.lpszClassName = "SpecsOvl";
    RegisterClassExA(&wc);

    HMONITOR hmon = MonitorFromPoint((POINT){0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi = {sizeof(mi)};
    GetMonitorInfoA(hmon, &mi);
    o->mon_x = mi.rcWork.left;
    o->mon_y = mi.rcWork.top;

    int init_h = total_h(3, 0, 0);
    o->hwnd = CreateWindowExA(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST |
        WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        "SpecsOvl", "", WS_POPUP,
        o->mon_x + OVL_MARGIN, o->mon_y + OVL_MARGIN, INIT_W, init_h,
        NULL, NULL, GetModuleHandleA(NULL), NULL
    );
    if (!o->hwnd) return;

    o->hdc_screen = GetDC(NULL);
    o->hdc_mem    = CreateCompatibleDC(o->hdc_screen);
    rebuild_dib(o, INIT_W, init_h);

    o->hfont = CreateFontA(
        -FONT_H, 0, 0, 0, FW_NORMAL,
        FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        NONANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
        "Segoe UI"
    );
    o->hfont_small = CreateFontA(
        -FSMALL_H, 0, 0, 0, FW_NORMAL,
        FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        NONANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
        "Segoe UI"
    );
}

void overlay_show(OverlayState *o) {
    if (!o->hwnd) return;
    ShowWindow(o->hwnd, SW_SHOWNOACTIVATE);
    o->visible = 1;
    fps_start(); /* listens to Present events only while the overlay is up */
}

void overlay_hide(OverlayState *o) {
    if (!o->hwnd) return;
    ShowWindow(o->hwnd, SW_HIDE);
    o->visible = 0;
    fps_stop();
}

/* one text row: label, value (coloured), optional temperature */
typedef struct OvlRow {
    WCHAR    label[8];
    WCHAR    value[32];
    COLORREF value_c;
    WCHAR    temp[16];          /* "" = none */
    COLORREF temp_c;
    double   graph_v;           /* load for the graph row, % */
    OvlGraph *graph;
} OvlRow;

void overlay_frame(OverlayState *o, const Snapshot *snap, struct GLFWwindow *main_win) {
    (void)main_win;
    if (!o->hwnd || !o->pbits || !o->visible) return;

    MSG msg;
    while (PeekMessageA(&msg, o->hwnd, 0, 0, PM_REMOVE))
        DispatchMessageA(&msg);

    /* ── rows: CPU, one per GPU, RAM ───────────────────────────────── */
    OvlRow rows[OVL_MAX_ROWS];
    int n_rows = 0;
    memset(rows, 0, sizeof(rows));

    /* FPS of the game in front, while it draws frames */
    {
        double fps, frame_ms;
        const DWORD pid = fps_target_pid();
        if (pid && fps_read(pid, &fps, &frame_ms)) {
            OvlRow *r = &rows[n_rows++];
            wcscpy(r->label, L"FPS");
            swprintf(r->value, 32, L"%.0f", fps);
            r->value_c = cr_fps(fps);
            swprintf(r->temp, 16, L"%.1f ms", frame_ms);
            r->temp_c = COL_LABEL_TXT;
            r->graph  = NULL; /* no load graph */
        }
    }

    {
        OvlRow *r = &rows[n_rows++];
        wcscpy(r->label, L"CPU");
        swprintf(r->value, 32, L"%.1f%%", snap->cpu_rt.load);
        r->value_c = cr_load(snap->cpu_rt.load);
        if (snap->cpu_rt.cpu_temp >= 0) {
            swprintf(r->temp, 16, L"%d°C", snap->cpu_rt.cpu_temp);
            r->temp_c = cr_temp(snap->cpu_rt.cpu_temp);
        }
        r->graph_v = snap->cpu_rt.load;
        r->graph   = &o->g_cpu_load;
    }

    /* the selected GPU, plus every other discrete GPU while the backend
       polls them (two discrete cards; a laptop iGPU is left out) */
    {
        int idx[MAX_GPU_DEVICES], show[MAX_GPU_DEVICES], ns = 0;
        const int n = gpu_overlay_list(&snap->data, idx);
        const int sel_i = snap->data.devices.gpu_sel;
        const GpuInfo *sel = &snap->data.gpu;
        const int sel_ok = sel->name[0] && (sel->source != GPU_SRC_BASIC || sel->has_luid);
        for (int k = 0; k < n; k++) {
            if (idx[k] == sel_i ? !sel_ok : !snap->gpus_rt_valid)
                continue; /* others only once the backend polls them */
            show[ns++] = idx[k];
        }
        for (int k = 0; k < ns; k++) {
            const int gi = show[k];
            const GpuRuntime *rt = (gi == sel_i) ? &snap->gpu_rt : &snap->gpus_rt[gi];
            OvlRow *r = &rows[n_rows++];
            if (ns > 1)
                swprintf(r->label, 8, L"GPU%d", gi + 1); /* numbering of the GPU list */
            else
                wcscpy(r->label, L"GPU");
            swprintf(r->value, 32, L"%.1f%%", rt->core_load);
            r->value_c = cr_load(rt->core_load);
            if (rt->avail & GPU_RT_TEMP) {
                swprintf(r->temp, 16, L"%d°C", rt->clock_temp);
                r->temp_c = cr_temp(rt->clock_temp);
            }
            r->graph_v = rt->core_load;
            r->graph   = &o->g_gpu_load[gi];
        }
    }

    double ram_pct = 0.0;
    if (snap->data.ram.total_mb > 0)
        ram_pct = (double)snap->ram_rt.used_mb * 100.0 / snap->data.ram.total_mb;
    {
        OvlRow *r = &rows[n_rows++];
        wcscpy(r->label, L"RAM");
        if (snap->data.ram.total_mb > 0) {
            swprintf(r->value, 32, L"%.1f / %.0f GB", snap->ram_rt.used_mb / 1024.0,
                     snap->data.ram.total_mb / 1024.0);
            r->value_c = cr_load(ram_pct);
        } else {
            wcscpy(r->value, L"N/A");
            r->value_c = COL_LABEL_TXT;
        }
        r->graph_v = ram_pct;
        r->graph   = &o->g_ram;
    }

    int n_graphs = 0;
    for (int i = 0; i < n_rows; i++)
        if (rows[i].graph) {
            graph_push(rows[i].graph, (float)rows[i].graph_v);
            n_graphs++;
        }

    /* ── measure: columns follow the real text width ───────────────── */
    SetBkMode(o->hdc_mem, TRANSPARENT);
    SelectObject(o->hdc_mem, o->hfont);
    int w_label = 0, w_value = text_w(o->hdc_mem, L"100.0%"), w_temp = 0;
    for (int i = 0; i < n_rows; i++) {
        int w = text_w(o->hdc_mem, rows[i].label);
        if (w > w_label) w_label = w;
        w = text_w(o->hdc_mem, rows[i].value);
        if (w > w_value) w_value = w;
        if (rows[i].temp[0]) {
            w = text_w(o->hdc_mem, L"100°C");
            if (w > w_temp) w_temp = w;
            w = text_w(o->hdc_mem, rows[i].temp);
            if (w > w_temp) w_temp = w;
        }
    }
    const int x_value = H_PAD + w_label + COL_GAP;
    const int x_temp  = x_value + w_value + COL_GAP;
    int width = x_temp + w_temp + H_PAD + OUTLINE;

    SelectObject(o->hdc_mem, o->hfont_small);
    int gw_label = 0;
    for (int i = 0; i < n_rows; i++) {
        int w = text_w(o->hdc_mem, rows[i].label);
        if (w > gw_label) gw_label = w;
    }
    const int gx_graph = H_PAD + gw_label + GR_GAP_X;
    const int gx_value = gx_graph + GR_W + GR_GAP_X;
    if (o->advanced) {
        const int gw = gx_value + text_w(o->hdc_mem, L"100%") + H_PAD + OUTLINE;
        if (gw > width) width = gw;
    }

    const int need_h = total_h(n_rows, o->advanced, n_graphs);
    if (need_h != o->height || width != o->width) {
        rebuild_dib(o, width, need_h);
        SetWindowPos(o->hwnd, NULL, 0, 0, width, need_h,
                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }

    memset(o->pbits, 0, (size_t)o->width * o->height * 4);

    /* ── text rows ─────────────────────────────────────────────────── */
    SelectObject(o->hdc_mem, o->hfont);
    TEXTMETRIC tm;
    GetTextMetricsA(o->hdc_mem, &tm);
    const int ty = (ROW_H - tm.tmHeight) / 2;

    for (int i = 0; i < n_rows; i++) {
        const int y = V_PAD + i * (ROW_H + ROW_GAP) + ty;
        wdraw(o->hdc_mem, H_PAD, y, rows[i].label, COL_LABEL_TXT);
        wdraw(o->hdc_mem, x_value, y, rows[i].value, rows[i].value_c);
        if (rows[i].temp[0])
            wdraw(o->hdc_mem, x_temp, y, rows[i].temp, rows[i].temp_c);
    }

    /* ── graph section ─────────────────────────────────────────────── */
    if (o->advanced) {
        SelectObject(o->hdc_mem, o->hfont_small);
        GetTextMetricsA(o->hdc_mem, &tm);
        const int sty  = (GR_H - tm.tmHeight) / 2;
        const int base = text_section_h(n_rows) + GR_PAD;
        WCHAR buf[16];

        for (int i = 0, gi = 0; i < n_rows; i++) {
            if (!rows[i].graph) continue;
            const int gy = base + (gi++) * (GR_H + GR_GAP);
            const COLORREF c = cr_load(rows[i].graph_v);
            wdraw(o->hdc_mem, H_PAD, gy + sty, rows[i].label, COL_LABEL_TXT);
            draw_graph(o, gx_graph, gy, GR_W, GR_H, rows[i].graph, c);
            swprintf(buf, 16, L"%.0f%%", rows[i].graph_v);
            wdraw(o->hdc_mem, gx_value, gy + sty, buf, c);
        }
    }

    /* ── alpha fix-up ──────────────────────────────────────────────── */
    int npx = o->width * o->height;
    for (int i = 0; i < npx; i++) {
        if (o->pbits[i] & 0x00FFFFFFu)
            o->pbits[i] |= 0xFF000000u;
    }

    /* ── present ───────────────────────────────────────────────────── */
    POINT          pt_src = {0, 0};
    POINT          pt_dst = {o->mon_x + OVL_MARGIN, o->mon_y + OVL_MARGIN};
    SIZE           sz     = {o->width, o->height};
    BLENDFUNCTION  blend  = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(o->hwnd, o->hdc_screen, &pt_dst, &sz,
                        o->hdc_mem, &pt_src, 0, &blend, ULW_ALPHA);
}

void overlay_shutdown(OverlayState *o) {
    fps_stop();
    if (!o->hwnd) return;
    ShowWindow(o->hwnd, SW_HIDE);
    if (o->hfont_small)  { DeleteObject(o->hfont_small);   o->hfont_small = NULL; }
    if (o->hfont)        { DeleteObject(o->hfont);         o->hfont = NULL; }
    if (o->hbm)          { DeleteObject(o->hbm);           o->hbm = NULL; }
    if (o->hdc_mem)      { DeleteDC(o->hdc_mem);           o->hdc_mem = NULL; }
    if (o->hdc_screen)   { ReleaseDC(NULL, o->hdc_screen); o->hdc_screen = NULL; }
    DestroyWindow(o->hwnd);
    o->hwnd   = NULL;
    o->pbits  = NULL;
    o->visible = 0;
}
