#include "app.h"
#include "ui.h"
#include "ui/nk_common.h"
#include <stdio.h>


static const char *lookup_subvendor(unsigned int id) {
  switch (id) {
    case 0x1462: return "MSI";
    case 0x1043: return "ASUS";
    case 0x1458: return "Gigabyte";
    case 0x3842: return "EVGA";
    case 0x196E: return "PNY";
    case 0x1569: return "Palit";
    case 0x1B4C: return "Colorful";
    case 0x1ACC: return "Inno3D";
    case 0x19DA: return "Zotac";
    case 0x174B: return "Sapphire";
    case 0x1DA2: return "Sapphire";
    case 0x16B3: return "XFX";
    case 0x10DE: return "NVIDIA";
    case 0x1028: return "Dell";
    case 0x103C: return "HP";
    case 0x17AA: return "Lenovo";
    default:     return NULL;
  }
}

static const char *lookup_vendor(unsigned int id) {
  switch (id) {
    case 0x10DE: return "NVIDIA";
    case 0x1002:
    case 0x1022: return "AMD";
    case 0x8086: return "Intel";
    case 0x1414: return "Microsoft";
    case 0x15AD: return "VMware";
    case 0x80EE: return "Oracle VirtualBox";
    case 0x1AF4: return "Red Hat (virtio)";
    case 0x5333: return "S3 Graphics";
    case 0x102B: return "Matrox";
    case 0x1A03: return "ASPEED";
    default:     return NULL;
  }
}

/* "used MB / total MB" — integrated GPUs allocate from shared system memory */
static void fmt_gpu_memory(char *buf, size_t n, const GpuInfo *g, const GpuRuntime *rt) {
  const unsigned total = (g->is_integrated && g->shared_mem_mb) ? g->shared_mem_mb
                                                                : g->vram_total;
  if (rt->avail & GPU_RT_VRAM)
    snprintf(buf, n, "%u MB / %u MB", rt->vram_used, total);
  else if (total)
    snprintf(buf, n, "- / %u MB", total);
  else
    snprintf(buf, n, "-");
}

/* sensor value or "N/A" when the bit is missing from rt->avail */
static const char *fmt_sensor(char *buf, size_t n, const GpuRuntime *rt,
                              unsigned bit, const char *fmt, double v) {
  if (rt->avail & bit)
    snprintf(buf, n, fmt, v);
  else
    snprintf(buf, n, "N/A");
  return buf;
}

void ui_page_gpu(struct nk_context *ctx, struct AppState *S) {
  char buf[128];
  struct nk_color vc = theme_get_value_color((AppTheme)S->active_theme);
  const GpuInfo    *g  = &S->snap.data.gpu;
  const GpuRuntime *rt = &S->snap.gpu_rt;
  const DeviceList *dl = &S->snap.data.devices;
  const int multi_gpu  = dl->gpu_count > 1;
  const char *mem_label = g->is_integrated ? "Shared used / total:" : "Memory used / total:";

  if (dl->gpu_count == 0) {
    nk_layout_row_dynamic(ctx, 24, 1);
    nk_label(ctx, "No graphics adapter detected", NK_TEXT_ALIGN_CENTERED);
    return;
  }

  struct nk_rect content = nk_window_get_content_region(ctx);

  const float usage_h = 160.0f;
  const float gap_h = 6.0f;
  float top_h = content.h - usage_h - gap_h;
  if (top_h < 0)
    top_h = 0;

  nk_layout_row_dynamic(ctx, top_h, 1);
  if (nk_group_begin(ctx, "Graphics card",
                     NK_WINDOW_NO_SCROLLBAR | NK_WINDOW_TITLE)) {

    /* GPU name — clickable with a dropdown arrow when several adapters exist */
    nk_layout_row_template_begin(ctx, 26);
    nk_layout_row_template_push_static(ctx, 140);
    nk_layout_row_template_push_dynamic(ctx);
    nk_layout_row_template_end(ctx);

    nk_label(ctx, "GPU name:", NK_TEXT_RIGHT);
    if (multi_gpu)
      ui_device_name_dropdown(ctx, S, DEVSEL_GPU, g->name, vc);
    else
      nk_label_val(ctx, g->name[0] ? g->name : "-", NK_TEXT_CENTERED, vc);

    /* chip right under the name: architecture, die, process node */
    if (g->source != GPU_SRC_BASIC) {
      nk_layout_row_template_begin(ctx, 26);
      nk_layout_row_template_push_dynamic(ctx);
      nk_layout_row_template_push_static(ctx, 70);
      nk_layout_row_template_push_dynamic(ctx);
      nk_layout_row_template_push_static(ctx, 95);
      nk_layout_row_template_push_static(ctx, 150);
      nk_layout_row_template_push_dynamic(ctx);
      nk_layout_row_template_end(ctx);

      nk_label(ctx, "Architecture:", NK_TEXT_RIGHT);
      nk_label_val(ctx, g->arch[0] ? g->arch : "-", NK_TEXT_LEFT, vc);
      nk_label(ctx, "Die:", NK_TEXT_RIGHT);
      nk_label_val(ctx, g->die[0] ? g->die : "-", NK_TEXT_LEFT, vc);
      nk_label(ctx, "Process node:", NK_TEXT_RIGHT);
      nk_label_val(ctx, g->process_node[0] ? g->process_node : "-", NK_TEXT_LEFT, vc);
    }

    nk_layout_row_template_begin(ctx, 26);
    nk_layout_row_template_push_static(ctx, 140);
    nk_layout_row_template_push_dynamic(ctx);
    nk_layout_row_template_push_static(ctx, 115); /* fits "Driver date:" */
    nk_layout_row_template_push_dynamic(ctx);
    nk_layout_row_template_end(ctx);

    nk_label(ctx, "Device ID:", NK_TEXT_RIGHT);
    snprintf(buf, sizeof(buf), "%04X %04X - %04X %04X",
             g->ven,
             g->dev & 0xFFFF,
             (g->subsys >> 16) & 0xFFFF,
             g->subsys & 0xFFFF);
    nk_label_val(ctx, buf, NK_TEXT_CENTERED, vc);
    nk_label(ctx, "Subvendor:", NK_TEXT_RIGHT);
    {
      unsigned int subven = (g->subsys >> 16) & 0xFFFF;
      const char *svname = lookup_subvendor(subven);
      if (svname)
        snprintf(buf, sizeof(buf), "%s", svname);
      else
        snprintf(buf, sizeof(buf), "%04X", subven);
    }
    nk_label_val(ctx, buf, NK_TEXT_LEFT, vc);

    if (g->source == GPU_SRC_BASIC) {
      /* ── Basic PnP information (no vendor library for this adapter) ─── */
      nk_label(ctx, "Vendor:", NK_TEXT_RIGHT);
      {
        const char *vn = lookup_vendor(g->ven);
        if (vn)
          snprintf(buf, sizeof(buf), "%s", vn);
        else
          snprintf(buf, sizeof(buf), "%04X", g->ven);
      }
      nk_label_val(ctx, buf, NK_TEXT_CENTERED, vc);
      nk_label(ctx, "Revision:", NK_TEXT_RIGHT);
      snprintf(buf, sizeof(buf), "%02X", g->rev & 0xFF);
      nk_label_val(ctx, buf, NK_TEXT_LEFT, vc);

      nk_label(ctx, "Driver version:", NK_TEXT_RIGHT);
      nk_label_val(ctx, g->drv_version[0] ? g->drv_version : "-", NK_TEXT_CENTERED, vc);
      nk_label(ctx, "Driver date:", NK_TEXT_RIGHT);
      nk_label_val(ctx, g->drv_date[0] ? g->drv_date : "-", NK_TEXT_LEFT, vc);

      nk_layout_row_template_begin(ctx, 26);
      nk_layout_row_template_push_static(ctx, 140);
      nk_layout_row_template_push_dynamic(ctx);
      nk_layout_row_template_end(ctx);
      nk_label(ctx, mem_label, NK_TEXT_RIGHT);
      fmt_gpu_memory(buf, sizeof(buf), g, rt);
      nk_label_val(ctx, buf, NK_TEXT_CENTERED, vc);

      nk_layout_row_dynamic(ctx, 10, 1);
      nk_spacer(ctx);

      nk_layout_row_dynamic(ctx, 44, 1);
      nk_label_wrap(ctx,
                    "Detailed specifications come from the NVIDIA, AMD and Intel "
                    "driver libraries; none of them supports this adapter.");

      nk_group_end(ctx);
    } else {
      /* ── Full information (NVAPI / ADLX / IGCL) ──────────────────────── */
      nk_layout_row_template_begin(ctx, 26);
      nk_layout_row_template_push_static(ctx, 140);
      nk_layout_row_template_push_dynamic(ctx);
      nk_layout_row_template_end(ctx);

      nk_label(ctx, "Core clock:", NK_TEXT_RIGHT);
      if (g->clock_base_mhz && g->clock_boost_mhz)
        snprintf(buf, sizeof(buf), "Base %u MHz / Boost %u MHz",
                 g->clock_base_mhz, g->clock_boost_mhz);
      else if (g->clock_boost_mhz)
        snprintf(buf, sizeof(buf), "Max %u MHz", g->clock_boost_mhz);
      else
        snprintf(buf, sizeof(buf), "-");
      nk_label_val(ctx, buf, NK_TEXT_CENTERED, vc);

      nk_label(ctx, mem_label, NK_TEXT_RIGHT);
      fmt_gpu_memory(buf, sizeof(buf), g, rt);
      nk_label_val(ctx, buf, NK_TEXT_CENTERED, vc);

      nk_layout_row_template_begin(ctx, 26);
      nk_layout_row_template_push_dynamic(ctx);
      nk_layout_row_template_push_static(ctx, 70);
      nk_layout_row_template_push_dynamic(ctx);
      nk_layout_row_template_push_static(ctx, 95);
      nk_layout_row_template_push_static(ctx, 150);
      nk_layout_row_template_push_dynamic(ctx);
      nk_layout_row_template_end(ctx);

      nk_label(ctx, "Memory type:", NK_TEXT_RIGHT);
      nk_label_val(ctx, g->vram_type[0] ? g->vram_type : "-", NK_TEXT_LEFT, vc);
      nk_label(ctx, "Memory freq:", NK_TEXT_RIGHT);
      if (g->mem_mhz)
        snprintf(buf, sizeof(buf), "%u MHz", g->mem_mhz);
      else
        snprintf(buf, sizeof(buf), "-");
      nk_label_val(ctx, buf, NK_TEXT_LEFT, vc);
      nk_label(ctx, "Memory bandwidth: ", NK_TEXT_RIGHT);
      if (g->vram_bus_bits && g->mem_mhz)
        snprintf(buf, sizeof(buf), "%.0f GB/s",
                 2.0 * g->mem_mhz * g->vram_bus_bits / 8.0 / 1000.0);
      else
        snprintf(buf, sizeof(buf), "-");
      nk_label_val(ctx, buf, NK_TEXT_LEFT, vc);

      nk_label(ctx, "VRAM bus width:", NK_TEXT_RIGHT);
      if (g->vram_bus_bits)
        snprintf(buf, sizeof(buf), "%u-bit", g->vram_bus_bits);
      else
        snprintf(buf, sizeof(buf), "-");
      nk_label_val(ctx, buf, NK_TEXT_LEFT, vc);
      nk_label(ctx, "PCIe width:", NK_TEXT_RIGHT);
      if (g->pci_lanes)
        snprintf(buf, sizeof(buf), "%uX", g->pci_lanes);
      else
        snprintf(buf, sizeof(buf), "%s", g->is_integrated ? "Integrated" : "-");
      nk_label_val(ctx, buf, NK_TEXT_LEFT, vc);
      nk_spacing(ctx, 1);
      nk_spacing(ctx, 1);

      nk_label(ctx, "Driver version:", NK_TEXT_RIGHT);
      nk_label_val(ctx, g->drv_version[0] ? g->drv_version : "-", NK_TEXT_LEFT, vc);
      nk_label(ctx, "Driver date:", NK_TEXT_RIGHT);
      nk_label_val(ctx, g->drv_date[0] ? g->drv_date : "-", NK_TEXT_LEFT, vc);
      /* no trailing nk_spacing: completing the row would allocate an empty
         one before the features */

      /* feature flags are derived from NVIDIA product names only */
      if (g->is_nvidia) {
        static const char *feat_names[5] = {
          "CUDA", "Vulkan", "DirectX 12", "Ray Tracing", "DLSS"
        };
        const int feats[5] = {
          g->feat_cuda,
          g->feat_vulkan,
          g->feat_dx12,
          g->feat_ray_tracing,
          g->feat_dlss
        };

        int fi = 0;
        for (int row = 0; row < 2; row++) {
          nk_layout_row_template_begin(ctx, 22);
          nk_layout_row_template_push_static(ctx, 140);
          nk_layout_row_template_push_static(ctx, 22);
          nk_layout_row_template_push_dynamic(ctx);
          nk_layout_row_template_push_static(ctx, 22);
          nk_layout_row_template_push_dynamic(ctx);
          nk_layout_row_template_push_static(ctx, 22);
          nk_layout_row_template_push_dynamic(ctx);
          nk_layout_row_template_end(ctx);

          nk_label(ctx, row == 0 ? "GPU Features:" : "", NK_TEXT_RIGHT);
          for (int col = 0; col < 3; col++, fi++) {
            if (fi < 5) {
              if (feats[fi] && S->ok_ready)
                nk_image(ctx, S->icon_ok);
              else
                nk_spacing(ctx, 1);
              nk_label(ctx, feat_names[fi], NK_TEXT_LEFT);
            } else {
              nk_spacing(ctx, 1);
              nk_spacing(ctx, 1);
            }
          }
        }
      }

      nk_spacing(ctx, 1);

      nk_group_end(ctx);
    }
  }

  nk_layout_row_dynamic(ctx, usage_h, 1);

  if (nk_group_begin(ctx, "GPU sensors", NK_WINDOW_BORDER | NK_WINDOW_TITLE)) {
    if (g->source == GPU_SRC_BASIC && !g->has_luid) {
      nk_layout_row_dynamic(ctx, 26, 1);
      nk_label(ctx, "Sensor data is not available for this adapter",
               NK_TEXT_CENTERED);
      nk_group_end(ctx);
    } else {
      nk_layout_row_template_begin(ctx, 26);
      nk_layout_row_template_push_static(ctx, 140);
      nk_layout_row_template_push_dynamic(ctx);
      nk_layout_row_template_push_static(ctx, 140);
      nk_layout_row_template_push_dynamic(ctx);
      nk_layout_row_template_end(ctx);

      nk_label(ctx, "Core temp:", NK_TEXT_RIGHT);
      nk_label(ctx, fmt_sensor(buf, sizeof(buf), rt, GPU_RT_TEMP, "%.0f °C", rt->clock_temp),
               NK_TEXT_CENTERED);

      nk_label(ctx, "Core freq:", NK_TEXT_RIGHT);
      nk_label(ctx, fmt_sensor(buf, sizeof(buf), rt, GPU_RT_CORE_FREQ, "%.0f MHz", rt->curr_core_freq),
               NK_TEXT_CENTERED);

      nk_label(ctx, "Memory freq:", NK_TEXT_RIGHT);
      nk_label(ctx, fmt_sensor(buf, sizeof(buf), rt, GPU_RT_MEM_FREQ, "%.0f MHz", rt->curr_mem_freq),
               NK_TEXT_CENTERED);

      /* memory temperature where reported, else board power */
      if (rt->avail & GPU_RT_MEM_TEMP) {
        nk_label(ctx, "Memory temp:", NK_TEXT_RIGHT);
        snprintf(buf, sizeof(buf), "%d °C", rt->mem_temp);
        nk_label(ctx, buf, NK_TEXT_CENTERED);
      } else if (rt->avail & GPU_RT_POWER) {
        nk_label(ctx, "Power:", NK_TEXT_RIGHT);
        snprintf(buf, sizeof(buf), "%.1f W", rt->power_w);
        nk_label(ctx, buf, NK_TEXT_CENTERED);
      } else {
        nk_spacer(ctx);
        nk_spacer(ctx);
      }

      nk_layout_row_template_begin(ctx, 26);
      nk_layout_row_template_push_static(ctx, 140);
      nk_layout_row_template_push_static(ctx, 175);
      nk_layout_row_template_push_dynamic(ctx);
      nk_layout_row_template_end(ctx);

      nk_label(ctx, "Core load:", NK_TEXT_RIGHT);
      nk_label(ctx, fmt_sensor(buf, sizeof(buf), rt, GPU_RT_LOAD, "%.1f %%", rt->core_load),
               NK_TEXT_CENTERED);

      nk_size load_percent = (rt->avail & GPU_RT_LOAD) ? (nk_size)(rt->core_load + 0.5) : 0;
      nk_progress(ctx, &load_percent, 100, nk_false);
      nk_group_end(ctx);
    }
  }
}
