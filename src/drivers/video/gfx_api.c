#include <ipo/gfx.h>
#include <driver/vbe_bga.h>
#include <driver/virtio_gpu.h>
#include <vga_gfx.h>
#include <vga.h>
#include <wm.h>
#include <kernel/process.h>
#include <kernel/smp.h>
#include <file_system/ipo_fs.h>
#include <stdio.h>
#include <arch/cpu_regs.h>
#include <memory/kmalloc.h>
#include <string.h>

static spinlock_t s_scr_lock = {0};
static uint64_t s_gfx_frames_presented = 0u;
static uint64_t s_gfx_direct_blits = 0u;
static uint64_t s_gfx_pixels_converted = 0u;

static void gfx_scr_lock(void) {
    for (;;) {
        smp_preempt_disable();
        if (spin_trylock(&s_scr_lock)) {
            return;
        }
        smp_preempt_enable();
        if (arch_irq_is_enabled() && process_get_current() != NULL &&
            !smp_is_preempt_disabled() && !wm_is_locked_by_current_cpu() &&
            !putchar_is_locked() && !ipo_fs_is_locked()) {
            process_yield_kernel();
        } else {
            arch_cpu_pause();
        }
    }
}

static void gfx_scr_unlock(void) {
    spin_unlock(&s_scr_lock);
    smp_preempt_enable();
}

static ipo_color_format_id_t bpp_to_fmt_id(int bpp) {
    switch (bpp) {
        case 32: return IPO_COLOR_FMT_XRGB8888;
        case 24: return IPO_COLOR_FMT_RGB888;
        case 16: return IPO_COLOR_FMT_RGB565;
        case 15: return IPO_COLOR_FMT_RGB555;
        default: return IPO_COLOR_FMT_INDEX8;
    }
}

int ipo_gfx_k_get_caps(ipo_gfx_caps_t *out_caps) {
    if (!out_caps) return -1;
    memset(out_caps, 0, sizeof(*out_caps));
    out_caps->struct_size = (uint32_t)sizeof(*out_caps);
    out_caps->api_version = IPO_GFX_API_VERSION;

    bool bga_avail = vbe_bga_is_primary_active();
    bool vgpu_disp = (!bga_avail && virtio_gpu_scanout_has_display());
    out_caps->hw_bga_available = bga_avail ? 1u : 0u;
    out_caps->hw_available = 1u;

    if (bga_avail) {
        out_caps->hw_bpp_mask = vbe_bga_get_supported_bpp_mask();
        out_caps->vram_bytes = (uint64_t)vbe_bga_get_vram_bytes();
        out_caps->lfb_wc_enabled = vbe_bga_is_wc_enabled() ? 1u : 0u;
        /* DISPI hardware supports up to 16-bit XRES/YRES bounded by VRAM */
        out_caps->max_hw_width = 0xFFFFu;
        out_caps->max_hw_height = 0xFFFFu;
    } else if (vgpu_disp) {
        uint32_t mw = virtio_gpu_get_max_width();
        uint32_t mh = virtio_gpu_get_max_height();
        out_caps->hw_bpp_mask = (1u << 4) | (1u << 3) | (1u << 2) | (1u << 1) | (1u << 0);
        out_caps->max_hw_width = (mw >= 320u) ? mw : 1280u;
        out_caps->max_hw_height = (mh >= 200u) ? mh : 800u;
        out_caps->vram_bytes = (uint64_t)out_caps->max_hw_width * (uint64_t)out_caps->max_hw_height * 4ULL;
        out_caps->lfb_wc_enabled = 0u;
    } else {
        out_caps->hw_bpp_mask = (1u << 0); /* 8 bpp Mode 13h only */
        out_caps->vram_bytes = 64u * 1024u;
        out_caps->lfb_wc_enabled = 0u;
        out_caps->max_hw_width = 320u;
        out_caps->max_hw_height = 200u;
    }

    int act_w = 0, act_h = 0, act_bpp = 0;
    vga_gfx_get_screen_bounds(&act_w, &act_h);
    act_bpp = vga_gfx_get_active_bpp();
    if (act_bpp <= 0) {
        act_bpp = (bga_avail || vgpu_disp) ? vga_gfx_get_requested_bpp() : 8;
    }

    out_caps->active_hw_bpp = (uint32_t)act_bpp;
    out_caps->active_hw_fmt_id = (uint32_t)bpp_to_fmt_id(act_bpp);
    out_caps->active_width = (uint32_t)act_w;
    out_caps->active_height = (uint32_t)act_h;
    out_caps->sw_pipeline_max_fmt_id = IPO_COLOR_FMT_RGBA256EXT;
    out_caps->sw_pipeline_max_bpp = 1024u;
    out_caps->supports_hdr_compositor = 1u;
    out_caps->supports_arbitrary_bpp = 1u;
    return 0;
}

typedef struct { uint16_t w, h; } gfx_res_pair_t;

static const gfx_res_pair_t s_std_res[] = {
    { 320u,  200u  },
    { 640u,  480u  },
    { 800u,  600u  },
    { 1024u, 768u  },
    { 1280u, 720u  },
    { 1280u, 1024u },
    { 1600u, 900u  },
    { 1920u, 1080u },
    { 2560u, 1440u },
    { 3840u, 2160u }
};

static const int s_std_bpps[] = { 32, 24, 16, 15, 8 };

int ipo_gfx_k_enum_modes(uint32_t index, ipo_gfx_mode_info_t *out_mode) {
    if (!out_mode) return -1;
    bool bga = vbe_bga_is_primary_active();
    bool vgpu_disp = (!bga && virtio_gpu_scanout_has_display());
    int cur_hw_w = 0, cur_hw_h = 0, cur_hw_bpp = 8;
    bool have_cur_hw = vga_gfx_get_hw_fb_info_ex(NULL, &cur_hw_w, &cur_hw_h, &cur_hw_bpp, NULL);
    uint32_t mask = bga ? vbe_bga_get_supported_bpp_mask()
                        : (vgpu_disp ? ((1u << 4) | (1u << 3) | (1u << 2) | (1u << 1) | (1u << 0))
                                     : (have_cur_hw && cur_hw_bpp == 32 ? (1u << 4) : (1u << 0)));
    uint32_t cur_idx = 0u;
    uint32_t max_w = bga ? 16384u : (vgpu_disp ? (virtio_gpu_get_max_width() >= 320u ? virtio_gpu_get_max_width() : 1920u) : 320u);
    uint32_t max_h = bga ? 16384u : (vgpu_disp ? (virtio_gpu_get_max_height() >= 200u ? virtio_gpu_get_max_height() : 1200u) : 200u);
    if (have_cur_hw && (uint32_t)cur_hw_w > max_w) max_w = (uint32_t)cur_hw_w;
    if (have_cur_hw && (uint32_t)cur_hw_h > max_h) max_h = (uint32_t)cur_hw_h;
    uint64_t vram = bga ? (uint64_t)vbe_bga_get_vram_bytes()
                        : (vgpu_disp ? ((uint64_t)max_w * (uint64_t)max_h * 4ULL)
                                     : (have_cur_hw && cur_hw_bpp == 32 ? ((uint64_t)max_w * (uint64_t)max_h * 4ULL)
                                                                        : (64u * 1024u)));

    for (size_t ri = 0; ri < sizeof(s_std_res) / sizeof(s_std_res[0]); ri++) {
        if (!bga && !vgpu_disp && s_std_res[ri].w != 320u) continue;
        if (s_std_res[ri].w > max_w || s_std_res[ri].h > max_h) continue;
        for (int bi = 0; bi < 5; bi++) {
            int b = s_std_bpps[bi];
            uint32_t bit = (b == 8) ? (1u << 0) : (b == 15) ? (1u << 1) : (b == 16) ? (1u << 2) : (b == 24) ? (1u << 3) : (1u << 4);
            if (!(mask & bit)) continue;
            uint32_t bpr = (uint32_t)s_std_res[ri].w * (uint32_t)((b + 7) / 8);
            uint64_t need = (uint64_t)bpr * (uint64_t)s_std_res[ri].h;
            if (need > vram) continue;
            if (cur_idx == index) {
                memset(out_mode, 0, sizeof(*out_mode));
                out_mode->struct_size = (uint32_t)sizeof(*out_mode);
                out_mode->width = s_std_res[ri].w;
                out_mode->height = s_std_res[ri].h;
                out_mode->bpp = (uint32_t)b;
                out_mode->format_id = (uint32_t)bpp_to_fmt_id(b);
                out_mode->bytes_per_row = bpr;
                out_mode->hw_supported = 1u;
                out_mode->lfb_wc = (bga && vbe_bga_is_wc_enabled()) ? 1u : 0u;
                return 0;
            }
            cur_idx++;
        }
    }
    return -1;
}

int ipo_gfx_k_set_mode(uint32_t width, uint32_t height, uint32_t bpp) {
    if (width == 0u || height == 0u) return -1;
    if (bpp == 0u) bpp = 32u;
    if (bpp != 8u && bpp != 15u && bpp != 16u && bpp != 24u && bpp != 32u) return -1;
    if (wm_session_active() && process_in_process_context()) {
        return -1;
    }
    return vga_gfx_set_mode_ex((int)width, (int)height, (int)bpp) ? 0 : -1;
}

int ipo_gfx_k_get_mode(ipo_gfx_mode_info_t *out_mode) {
    if (!out_mode) return -1;
    memset(out_mode, 0, sizeof(*out_mode));
    out_mode->struct_size = (uint32_t)sizeof(*out_mode);
    int w = 0, h = 0, bpp = vga_gfx_get_active_bpp();
    vga_gfx_get_screen_bounds(&w, &h);
    if (bpp <= 0) bpp = (vbe_bga_is_primary_active() || virtio_gpu_scanout_has_display()) ? vga_gfx_get_requested_bpp() : 8;
    out_mode->width = (uint32_t)w;
    out_mode->height = (uint32_t)h;
    out_mode->bpp = (uint32_t)bpp;
    out_mode->format_id = (uint32_t)bpp_to_fmt_id(bpp);
    out_mode->bytes_per_row = (uint32_t)w * (uint32_t)((bpp + 7) / 8);
    out_mode->hw_supported = 1u;
    out_mode->lfb_wc = (vbe_bga_is_primary_active() && vbe_bga_is_wc_enabled()) ? 1u : 0u;
    return 0;
}

int ipo_gfx_k_present_window(struct wm_window *win, const ipo_gfx_surface_desc_t *surf) {
    if (!win || !surf) return -1;
    process_t *cur = process_in_process_context() ? process_get_current() : NULL;
    uint32_t caller_pid = cur ? cur->pid : 0u;
    if (!wm_window_owned_by_pid(win, caller_pid)) return -1;
    if (!wm_present_window_surface(win, surf)) return -1;
    __atomic_add_fetch(&s_gfx_frames_presented, 1ULL, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_gfx_pixels_converted,
                       (uint64_t)surf->width * (uint64_t)surf->height, __ATOMIC_RELAXED);
    return 0;
}

int ipo_gfx_k_present_screen(const ipo_gfx_surface_desc_t *surf) {
    if (!surf || !surf->pixels || surf->width == 0u || surf->height == 0u) {
        return -1;
    }

    process_t *cur = process_in_process_context() ? process_get_current() : NULL;
    if (cur) cur->wants_graphics = true;

    if (wm_session_active()) {
        wm_window_t *target = cur
            ? wm_find_window_for_proc(cur->pid, cur->window_id)
            : wm_get_focused();
        if (target) {
            return ipo_gfx_k_present_window(target, surf);
        }
        if (process_wm_has_focus()) {
            if (process_in_process_context() && !process_is_foreground()) {
                process_yield();
                return 0;
            }
            return -1;
        }
    }

    if (process_in_process_context() && !process_is_foreground()) {
        process_yield();
        return 0;
    }

    if (surf->width == 0u || surf->height == 0u ||
        surf->width > 0x7FFFFFFFu || surf->height > 0x7FFFFFFFu) {
        return -1;
    }
    int w = (int)surf->width;
    int h = (int)surf->height;
    size_t px = 0u;
    if (!ipo_size_mul_ok((size_t)w, (size_t)h, &px) || px > (SIZE_MAX / sizeof(uint32_t))) return -1;

    ipo_pixel_format_t src_fmt, xrgb_fmt;
    if (surf->format_id == IPO_COLOR_FMT_CUSTOM && surf->custom_format) {
        src_fmt = *surf->custom_format;
    } else {
        ipo_color_format_from_id((ipo_color_format_id_t)surf->format_id, &src_fmt);
    }
    if (!ipo_color_format_is_valid(&src_fmt)) return -1;
    ipo_color_format_from_id(IPO_COLOR_FMT_XRGB8888, &xrgb_fmt);

    size_t min_stride = 0u;
    if (!ipo_size_mul_ok((size_t)w, (size_t)src_fmt.bytes_per_pixel, &min_stride) ||
        min_stride > 0xFFFFFFFFu) {
        return -1;
    }
    uint32_t stride = surf->stride_bytes;
    if (stride == 0u) stride = (uint32_t)min_stride;
    if (stride < (uint32_t)min_stride) return -1;

    gfx_scr_lock();
    if (!vga_is_graphics_mode()) {
        vga_set_mode_13h_hardware();
    }

    double exposure = (surf->exposure > 0.0) ? surf->exposure : 1.0;
    const uint32_t *xrgb_src = NULL;
    static uint32_t *s_scr_xrgb = NULL;
    static size_t s_scr_xrgb_cap = 0u;

    /* Fast path: source is already XRGB8888 with no tonemap/exposure — blit directly without copy
     * (only when not in user process context, so AP parallel strips never dereference a user VA). */
    if (!process_in_process_context() &&
        exposure == 1.0 &&
        surf->tonemap_op == IPO_TONEMAP_NONE &&
        surf->format_id == IPO_COLOR_FMT_XRGB8888 &&
        (stride & 3u) == 0u) {
        volatile void *hw_fb = NULL;
        int hw_w = 0, hw_h = 0, hw_bpp = 8;
        if (vga_gfx_get_hw_fb_info_ex(&hw_fb, &hw_w, &hw_h, &hw_bpp, NULL) && hw_bpp >= 15) {
            vga_gfx_blit_xrgb8888_hardware((const uint32_t *)surf->pixels, w, h, (int)(stride >> 2), true);
            gfx_scr_unlock();
            __atomic_add_fetch(&s_gfx_frames_presented, 1ULL, __ATOMIC_RELAXED);
            __atomic_add_fetch(&s_gfx_direct_blits, 1ULL, __ATOMIC_RELAXED);
            __atomic_add_fetch(&s_gfx_pixels_converted, (uint64_t)px, __ATOMIC_RELAXED);
            return 0;
        }
        xrgb_src = (const uint32_t *)surf->pixels;
    }

    if (!xrgb_src) {
        if (!s_scr_xrgb || s_scr_xrgb_cap < px) {
            gfx_scr_unlock();
            uint32_t *nb = (uint32_t *)kmalloc(px * sizeof(uint32_t));
            if (!nb) return -1;
            gfx_scr_lock();
            if (s_scr_xrgb_cap < px) {
                uint32_t *old = s_scr_xrgb;
                s_scr_xrgb = nb;
                s_scr_xrgb_cap = px;
                gfx_scr_unlock();
                if (old) kfree(old);
                gfx_scr_lock();
            } else {
                gfx_scr_unlock();
                kfree(nb);
                gfx_scr_lock();
            }
        }

        const uint32_t *pal32 = vga_gfx_get_palette_xrgb8888();
        const uint8_t *src_bytes = (const uint8_t *)surf->pixels;
        if (exposure != 1.0) {
            ipo_pixel_format_t hdr_fmt;
            ipo_color_format_from_id(IPO_COLOR_FMT_RGBA64F, &hdr_fmt);
            static ipo_rgba64f_t *s_scr_64f = NULL;
            static size_t s_scr_64f_cap = 0u;
            if (!kgrow_array((void **)&s_scr_64f, &s_scr_64f_cap, (size_t)w, sizeof(ipo_rgba64f_t), 64u)) {
                gfx_scr_unlock();
                return -1;
            }
            for (int y = 0; y < h; y++) {
                const uint8_t *srow = src_bytes + (size_t)y * stride;
                uint32_t *drow = s_scr_xrgb + (size_t)y * (size_t)w;
                ipo_color_convert_scanline(&src_fmt, srow, &hdr_fmt, s_scr_64f, (uint32_t)w,
                                           IPO_TONEMAP_NONE, pal32);
                for (int i = 0; i < w; i++) {
                    s_scr_64f[i].r *= exposure;
                    s_scr_64f[i].g *= exposure;
                    s_scr_64f[i].b *= exposure;
                }
                ipo_color_convert_scanline(&hdr_fmt, s_scr_64f, &xrgb_fmt, drow, (uint32_t)w,
                                           (ipo_tonemap_op_t)surf->tonemap_op, pal32);
            }
        } else {
            for (int y = 0; y < h; y++) {
                const void *srow = src_bytes + (size_t)y * stride;
                uint32_t *drow = s_scr_xrgb + (size_t)y * (size_t)w;
                ipo_color_convert_scanline(&src_fmt, srow, &xrgb_fmt, drow, (size_t)w,
                                           (ipo_tonemap_op_t)surf->tonemap_op, pal32);
            }
        }
        xrgb_src = s_scr_xrgb;
    }

    volatile void *hw_fb = NULL;
    int hw_w = 0, hw_h = 0, hw_bpp = 8;
    if (!vga_gfx_get_hw_fb_info_ex(&hw_fb, &hw_w, &hw_h, &hw_bpp, NULL)) {
        gfx_scr_unlock();
        return -1;
    }

    if (hw_bpp >= 15) {
        vga_gfx_blit_xrgb8888_hardware(xrgb_src, w, h, w, true);
    } else {
        /* 8-bpp fallback quantization via nearest 6x6x6 cube */
        static uint8_t *s_scr_8 = NULL;
        static size_t s_scr_8_cap = 0u;
        if (!s_scr_8 || s_scr_8_cap < px) {
            gfx_scr_unlock();
            uint8_t *nb8 = (uint8_t *)kmalloc(px);
            if (!nb8) return -1;
            gfx_scr_lock();
            if (s_scr_8_cap < px) {
                uint8_t *old8 = s_scr_8;
                s_scr_8 = nb8;
                s_scr_8_cap = px;
                gfx_scr_unlock();
                if (old8) kfree(old8);
                gfx_scr_lock();
            } else {
                gfx_scr_unlock();
                kfree(nb8);
                gfx_scr_lock();
            }
        }
        for (size_t i = 0; i < px; i++) {
            uint32_t c = xrgb_src[i];
            int r = (int)(((c >> 16) & 0xFFu) * 5u + 127u) / 255u;
            int g = (int)(((c >> 8) & 0xFFu) * 5u + 127u) / 255u;
            int b = (int)((c & 0xFFu) * 5u + 127u) / 255u;
            s_scr_8[i] = (uint8_t)(32 + r * 36 + g * 6 + b);
        }
        vga_gfx_blit_hardware(s_scr_8, true, w, h);
    }
    gfx_scr_unlock();

    __atomic_add_fetch(&s_gfx_frames_presented, 1ULL, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_gfx_direct_blits, 1ULL, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_gfx_pixels_converted, (uint64_t)px, __ATOMIC_RELAXED);
    return 0;
}

int ipo_gfx_k_get_stats(ipo_gfx_stats_t *out_stats) {
    if (!out_stats) return -1;
    memset(out_stats, 0, sizeof(*out_stats));
    uint64_t wm_comp = 0u, wm_dirty = 0u, wm_px = 0u;
    wm_get_perf_stats(&wm_comp, &wm_dirty, &wm_px);
    out_stats->struct_size = (uint32_t)sizeof(*out_stats);
    out_stats->frames_presented = __atomic_load_n(&s_gfx_frames_presented, __ATOMIC_RELAXED);
    out_stats->direct_blits = __atomic_load_n(&s_gfx_direct_blits, __ATOMIC_RELAXED);
    out_stats->wm_composites = wm_comp;
    out_stats->dirty_rect_updates = wm_dirty;
    out_stats->pixels_converted =
        __atomic_load_n(&s_gfx_pixels_converted, __ATOMIC_RELAXED) + wm_px;
    out_stats->active_hw_bpp = (uint32_t)vga_gfx_get_active_bpp();
    out_stats->active_render_fmt_id = IPO_COLOR_FMT_RGBA64F;
    out_stats->lfb_wc_active = (vbe_bga_is_primary_active() && vbe_bga_is_wc_enabled()) ? 1u : 0u;
    return 0;
}

int ipo_gfx_k_get_palette32(uint32_t *out_xrgb256) {
    if (!out_xrgb256) return -1;
    const uint32_t *pal = vga_gfx_get_palette_xrgb8888();
    if (!pal) return -1;
    memcpy(out_xrgb256, pal, 256u * sizeof(uint32_t));
    return 0;
}
