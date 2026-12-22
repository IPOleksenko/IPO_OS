/* VGA Mode 13h and DISPI linear framebuffer graphics driver. */

#include <vga_gfx.h>
#include <stdio.h>
#include <vga.h>
#include <ioport.h>
#include <string.h>
#include <syscall.h>
#include <memory/kmalloc.h>
#include <driver/input/keymap/dynamic_keymap.h>
#include <kernel/process.h>
#include <kernel/smp.h>
#include <file_system/ipo_fs.h>
#include <arch/cpu_regs.h>
#include <driver/vbe_bga.h>
#include <driver/virtio_gpu.h>
#include <driver/input/mouse.h>
#include <kernel/terminal.h>
#include <system/timer.h>
#include <wm.h>

extern volatile uint8_t g_x86_has_sse2;

static __attribute__((target("sse2"), noinline))
void vga_sse2_copy_u32(uint32_t *dst, const uint32_t *src, int count) {
    int i = 0;
    for (; i + 4 <= count; i += 4) {
        const uint32_t *sp = src + i;
        uint32_t *dp = dst + i;
        __asm__ volatile(
            "movdqu (%1), %%xmm0\n\t"
            "movdqu %%xmm0, (%0)"
            :: "r"(dp), "r"(sp) : "xmm0", "memory");
    }
    for (; i < count; i++) dst[i] = src[i];
}

static __attribute__((target("sse2"), noinline))
bool vga_sse2_diff_copy_u32(uint32_t *shrow, const uint32_t *srow, int count, int *out_dx0, int *out_dx1) {
    int dx0 = 0;
    while (dx0 + 4 <= count) {
        uint32_t mask = 0u;
        const uint32_t *sp = srow + dx0;
        const uint32_t *dp = shrow + dx0;
        __asm__ volatile(
            "movdqu (%1), %%xmm0\n\t"
            "movdqu (%2), %%xmm1\n\t"
            "pcmpeqd %%xmm1, %%xmm0\n\t"
            "pmovmskb %%xmm0, %0"
            : "=r"(mask) : "r"(sp), "r"(dp) : "xmm0", "xmm1");
        if (mask != 0xFFFFu) break;
        dx0 += 4;
    }
    while (dx0 < count && srow[dx0] == shrow[dx0]) dx0++;
    if (dx0 >= count) return false;
    int dx1 = count - 1;
    while (dx1 - 3 >= dx0) {
        uint32_t mask = 0u;
        const uint32_t *sp = srow + (dx1 - 3);
        const uint32_t *dp = shrow + (dx1 - 3);
        __asm__ volatile(
            "movdqu (%1), %%xmm0\n\t"
            "movdqu (%2), %%xmm1\n\t"
            "pcmpeqd %%xmm1, %%xmm0\n\t"
            "pmovmskb %%xmm0, %0"
            : "=r"(mask) : "r"(sp), "r"(dp) : "xmm0", "xmm1");
        if (mask != 0xFFFFu) break;
        dx1 -= 4;
    }
    while (dx1 > dx0 && srow[dx1] == shrow[dx1]) dx1--;
    vga_sse2_copy_u32(shrow + dx0, srow + dx0, dx1 - dx0 + 1);
    *out_dx0 = dx0;
    *out_dx1 = dx1;
    return true;
}

#define VGA_VRAM_ADDR 0xA0000

typedef struct {
    uint8_t *data;
    size_t count;
    size_t capacity;
} vga_dynbuf8_t;

typedef struct {
    uint16_t *data;
    size_t count;
    size_t capacity;
} vga_dynbuf16_t;

typedef struct {
    uint8_t (*data)[3];
    size_t count;
    size_t capacity;
} vga_dyndac_t;

static bool vga_dyn_reserve(void **data,
                            size_t *cap,
                            size_t count,
                            size_t elem_size,
                            size_t min_cap,
                            size_t init_cap,
                            size_t pad) {
    if (*cap >= min_cap) {
        return true;
    }
    size_t new_cap = *cap ? *cap : init_cap;
    while (new_cap < min_cap) {
        if (new_cap > (SIZE_MAX - pad) / 2u) {
            new_cap = min_cap;
            break;
        }
        new_cap = (new_cap * 3u) / 2u + pad;
    }
    if (new_cap > SIZE_MAX / elem_size) {
        return false;
    }
    uint8_t *new_data = (uint8_t *)kmalloc(new_cap * elem_size);
    if (!new_data) {
        return false;
    }
    if (*data && count > 0) {
        memcpy(new_data, *data, count * elem_size);
    }
    if (new_cap > count) {
        memset(new_data + count * elem_size, 0, (new_cap - count) * elem_size);
    }
    if (*data) {
        kfree(*data);
    }
    *data = new_data;
    *cap = new_cap;
    return true;
}

static void vga_dynbuf8_set(vga_dynbuf8_t *buf, size_t index, uint8_t val) {
    if (index >= buf->capacity &&
        !vga_dyn_reserve((void **)&buf->data, &buf->capacity, buf->count,
                         sizeof(uint8_t), index + 1u, 16u, 8u)) {
        return;
    }
    buf->data[index] = val;
    if (index + 1u > buf->count) {
        buf->count = index + 1u;
    }
}

static uint8_t vga_dynbuf8_get(const vga_dynbuf8_t *buf, size_t index, uint8_t def_val) {
    if (!buf->data || index >= buf->count) {
        return def_val;
    }
    return buf->data[index];
}

static void vga_dynbuf16_set(vga_dynbuf16_t *buf, size_t index, uint16_t val) {
    if (index >= buf->capacity &&
        !vga_dyn_reserve((void **)&buf->data, &buf->capacity, buf->count,
                         sizeof(uint16_t), index + 1u, 64u, 16u)) {
        return;
    }
    buf->data[index] = val;
    if (index + 1u > buf->count) {
        buf->count = index + 1u;
    }
}

static uint16_t vga_dynbuf16_get(const vga_dynbuf16_t *buf, size_t index, uint16_t def_val) {
    if (!buf->data || index >= buf->count) {
        return def_val;
    }
    return buf->data[index];
}

static void vga_dyndac_set(vga_dyndac_t *buf, size_t index, uint8_t r, uint8_t g, uint8_t b) {
    if (index >= buf->capacity &&
        !vga_dyn_reserve((void **)&buf->data, &buf->capacity, buf->count,
                         sizeof(uint8_t[3]), index + 1u, 32u, 16u)) {
        return;
    }
    buf->data[index][0] = r;
    buf->data[index][1] = g;
    buf->data[index][2] = b;
    if (index + 1u > buf->count) {
        buf->count = index + 1u;
    }
}

static void vga_dyndac_get(const vga_dyndac_t *buf, size_t index, uint8_t *r, uint8_t *g, uint8_t *b) {
    if (!buf->data || index >= buf->count) {
        if (r) *r = 0;
        if (g) *g = 0;
        if (b) *b = 0;
        return;
    }
    if (r) *r = buf->data[index][0];
    if (g) *g = buf->data[index][1];
    if (b) *b = buf->data[index][2];
}

static uint8_t saved_misc = 0x67;
static vga_dynbuf8_t saved_seq = {0};
static vga_dynbuf8_t saved_crtc = {0};
static vga_dynbuf8_t saved_gc = {0};
static vga_dynbuf8_t saved_ac = {0};
static vga_dyndac_t saved_dac = {0};
static vga_dynbuf8_t saved_font_plane2 = {0};
static vga_dynbuf16_t saved_text_vram = {0};
static uint16_t saved_cursor_pos = 0;
static bool saved_cursor_visible = false;
static bool has_saved_text_vram = false;
static bool text_state_saved = false;
static bool is_gfx = false;

bool vga_gfx_has_saved_text(void) {
    return has_saved_text_vram && saved_text_vram.data != NULL && saved_text_vram.count > 0;
}

bool vga_gfx_get_saved_text_buffer(uint16_t **out_vram, size_t *out_cells, uint16_t **out_cursor_pos) {
    if (!vga_gfx_has_saved_text()) {
        return false;
    }
    if (out_vram) *out_vram = saved_text_vram.data;
    if (out_cells) *out_cells = saved_text_vram.count;
    if (out_cursor_pos) *out_cursor_pos = &saved_cursor_pos;
    return true;
}

void vga_gfx_scroll_saved_text(void) {
    if (!vga_gfx_has_saved_text()) {
        return;
    }
    uint16_t w = VGA_WIDTH;
    uint16_t h = VGA_HEIGHT;
    if (w == 0 || h <= 1) {
        return;
    }
    size_t needed = (size_t)w * (size_t)h;
    if (saved_text_vram.count < needed) {
        return;
    }
    uint16_t top = (uint16_t)(VGA_START_CURSOR_POSITION / w);
    if (top + 1u >= h) {
        return;
    }
    uint16_t rows = (uint16_t)(h - top);
    for (uint16_t r = 0; r + 1u < rows; r++) {
        uint16_t src = (uint16_t)((top + r + 1u) * w);
        uint16_t dst = (uint16_t)((top + r) * w);
        for (uint16_t c = 0; c < w; c++) {
            uint16_t val = saved_text_vram.data[src + c];
            if ((val & 0xFFu) == VGA_CURSOR_GLYPH_SLOT) {
                val = (uint16_t)((val & 0xFF00u) | ' ');
            }
            saved_text_vram.data[dst + c] = val;
        }
    }
    uint16_t blank = vga_entry(' ', VGA_COLOR_LIGHT_GREY, VGA_COLOR_BLACK);
    uint16_t bottom = (uint16_t)((top + rows - 1u) * w);
    for (uint16_t c = 0; c < w; c++) {
        saved_text_vram.data[bottom + c] = blank;
    }
}
static int  s_init_screen_width = 0;
static int  s_init_screen_height = 0;
static int  requested_gfx_width = 0;
static int  requested_gfx_height = 0;
static int  requested_gfx_bpp = 32;
static bool s_resolution_configured = false;
static bool s_user_locked_resolution = false;
static char *s_res_w_str = NULL;
static char *s_res_h_str = NULL;
static char *s_res_w_buf = NULL;
static size_t s_res_w_buf_cap = 0;
static char *s_res_h_buf = NULL;
static size_t s_res_h_buf_cap = 0;
static bool s_gfx_initialized = false;
static int  s_vga_gfx_hw_width = 0;
static int  s_vga_gfx_hw_height = 0;
static bool s_vga_gfx_hw_probed = false;
static uint32_t *g_vga_palette_xrgb8888 = NULL;
static size_t   g_vga_palette_cap = 0u;
static bool s_palette32_inited = false;

static bool vga_ensure_palette32_cap(size_t min_cap) {
    if (min_cap < 256u) min_cap = 256u;
    if (g_vga_palette_xrgb8888 && g_vga_palette_cap >= min_cap) return true;
    size_t ncap = (g_vga_palette_cap == 0u) ? 256u : g_vga_palette_cap;
    while (ncap < min_cap) {
        if (ncap > SIZE_MAX / (2u * sizeof(uint32_t))) return false;
        ncap *= 2u;
    }
    uint32_t *np = (uint32_t *)krealloc(g_vga_palette_xrgb8888, ncap * sizeof(uint32_t));
    if (!np) return false;
    memset(np + g_vga_palette_cap, 0, (ncap - g_vga_palette_cap) * sizeof(uint32_t));
    g_vga_palette_xrgb8888 = np;
    g_vga_palette_cap = ncap;
    return true;
}

static uint32_t *s_vgpu_shadow_fb = NULL;
static size_t    s_vgpu_shadow_cap = 0u;
static int       s_vgpu_w = 0, s_vgpu_h = 0;
static bool      s_vgpu_active = false;

static uint32_t *s_hw_shadow32 = NULL;
static uint8_t  *s_hw_shadow_row_ok = NULL;
static size_t    s_hw_shadow32_cap = 0u;
static size_t    s_hw_shadow_row_cap = 0u;
static int       s_hw_shadow_w = 0, s_hw_shadow_h = 0, s_hw_shadow_bpp = 0;
static const volatile void *s_hw_shadow_fb = NULL;

static inline void vga_gfx_invalidate_hw_shadow(void) {
    if (s_hw_shadow_row_ok && s_hw_shadow_h > 0) {
        memset(s_hw_shadow_row_ok, 0, (size_t)s_hw_shadow_h);
    }
    s_hw_shadow_w = 0;
    s_hw_shadow_h = 0;
    s_hw_shadow_fb = NULL;
}

static volatile uint32_t s_vga_owner_cpu = 0xFFFFFFFFu;
static volatile int32_t  s_vga_lock_depth = 0;
static uint32_t *s_headless_fb = NULL;
static size_t    s_headless_cap = 0u;
static int       s_headless_w = 0, s_headless_h = 0;
static bool      s_headless_active = false;

static void vga_gfx_lock(void) {
    for (;;) {
        ipo_reg_t flags = irq_save();
        uint32_t cpu = smp_get_current_cpu_id();
        if (__atomic_load_n(&s_vga_owner_cpu, __ATOMIC_ACQUIRE) == cpu) {
            __atomic_add_fetch(&s_vga_lock_depth, 1, __ATOMIC_RELAXED);
            irq_restore(flags);
            return;
        }
        uint32_t expected = 0xFFFFFFFFu;
        if (__atomic_compare_exchange_n(&s_vga_owner_cpu, &expected, cpu,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&s_vga_lock_depth, 1, __ATOMIC_RELEASE);
            smp_preempt_disable();
            irq_restore(flags);
            return;
        }
        irq_restore(flags);
        if (arch_irq_is_enabled() && process_get_current() != NULL &&
            !smp_is_preempt_disabled() && !wm_is_locked_by_current_cpu() &&
            !putchar_is_locked() && !ipo_fs_is_locked() && !process_in_ws_switch()) {
            process_yield_kernel();
        } else {
            __asm__ volatile("pause" ::: "memory");
        }
    }
}

static void vga_gfx_unlock(void) {
    ipo_reg_t flags = irq_save();
    uint32_t cpu = smp_get_current_cpu_id();
    if (__atomic_load_n(&s_vga_owner_cpu, __ATOMIC_ACQUIRE) == cpu) {
        int32_t depth = __atomic_sub_fetch(&s_vga_lock_depth, 1, __ATOMIC_ACQ_REL);
        if (depth <= 0) {
            __atomic_store_n(&s_vga_lock_depth, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_vga_owner_cpu, 0xFFFFFFFFu, __ATOMIC_RELEASE);
            smp_preempt_enable();
        }
    }
    irq_restore(flags);
}

void vga_gfx_invalidate_hw_shadow_ext(void) {
    vga_gfx_lock();
    vga_gfx_invalidate_hw_shadow();
    vga_gfx_unlock();
}

void vga_gfx_force_unlock_self(void) {
    ipo_reg_t flags = irq_save();
    uint32_t cpu = smp_get_current_cpu_id();
    if (__atomic_load_n(&s_vga_owner_cpu, __ATOMIC_ACQUIRE) == cpu) {
        bool was_locked = (__atomic_load_n(&s_vga_lock_depth, __ATOMIC_ACQUIRE) > 0);
        __atomic_store_n(&s_vga_lock_depth, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_vga_owner_cpu, 0xFFFFFFFFu, __ATOMIC_RELEASE);
        if (was_locked) {
            smp_preempt_enable();
        }
    }
    irq_restore(flags);
}

static bool vga_legacy_hw_present(void) {
    if (inb(0x3CC) == 0xFFu) return false;
    outb(0x3CE, 0x06);
    return inb(0x3CF) != 0xFFu;
}

static bool vga_probe_gfx_hardware(void) {
    if (vbe_bga_is_enabled()) {
        return false;
    }
    if (!vbe_bga_is_primary_active() && virtio_gpu_scanout_has_display()) {
        return false;
    }

    if (inb(0x3CC) == 0xFFu) return false;
    outb(0x3CE, 0x06);
    uint8_t gc6 = inb(0x3CF);
    if (gc6 == 0xFFu || (gc6 & 0x01u) == 0u) {
        return false;
    }

    uint16_t crtc_idx = (inb(0x3CC) & 0x01u) ? 0x3D4u : 0x3B4u;
    uint16_t crtc_dat = (uint16_t)(crtc_idx + 1u);

    outb(crtc_idx, 0x01u);
    uint32_t cols = (uint32_t)inb(crtc_dat) + 1u;

    outb(0x3C4u, 0x01u);
    uint8_t seq1 = inb(0x3C5u);
    uint32_t dot_w = (seq1 & 0x01u) ? 8u : 9u;

    inb(0x3DAu);
    outb(0x3C0u, 0x10u | 0x20u);
    uint8_t ac10 = inb(0x3C1u);
    inb(0x3DAu);
    outb(0x3C0u, 0x20u);

    uint32_t px_w = cols * dot_w;
    if (seq1 & 0x08u) px_w /= 2u;
    if (ac10 & 0x40u) px_w /= 2u;

    outb(crtc_idx, 0x12u);
    uint8_t vde_lo = inb(crtc_dat);
    outb(crtc_idx, 0x07u);
    uint8_t ovf = inb(crtc_dat);
    uint32_t total_scanlines = (uint32_t)vde_lo
                             | (((uint32_t)ovf & 0x02u) << 7)
                             | (((uint32_t)ovf & 0x40u) << 3);
    total_scanlines += 1u;

    outb(crtc_idx, 0x09u);
    uint8_t msl = inb(crtc_dat);
    uint32_t px_h = total_scanlines;
    if (msl & 0x80u) px_h /= 2u;
    uint32_t repeat = (uint32_t)(msl & 0x1Fu) + 1u;
    if (repeat > 1u) px_h /= repeat;

    if (px_w > 0u && px_h > 0u) {
        s_vga_gfx_hw_width = (int)px_w;
        s_vga_gfx_hw_height = (int)px_h;
        s_vga_gfx_hw_probed = true;
        return true;
    }
    return false;
}

static void vga_gfx_calc_wm_size_from_terminal(int *out_w, int *out_h) {
    if (!vbe_bga_is_enabled() && !s_vgpu_active && !s_headless_active) {
        vga_probe_text_hardware();
    }
    int term_cols = (int)vga_get_width();
    int term_rows = (int)vga_get_height();
    int cell_w = (int)vga_get_char_width();
    int cell_h = (int)vga_get_char_height();

    int wm_w = (term_cols > 0 && cell_w > 0) ? (term_cols * cell_w) : (int)vga_get_pixel_width();
    int wm_h = (term_rows > 0 && cell_h > 0) ? (term_rows * cell_h) : (int)vga_get_pixel_height();
    if (wm_w <= 0) wm_w = (int)vga_get_pixel_width();
    if (wm_h <= 0) wm_h = (int)vga_get_pixel_height();
    if (wm_w <= 0 || wm_h <= 0) {
        uint32_t mw = virtio_gpu_get_max_width();
        uint32_t mh = virtio_gpu_get_max_height();
        if (mw >= 1024u && mh >= 768u) {
            wm_w = 1024;
            wm_h = 768;
        } else if (mw >= 320u && mh >= 200u) {
            wm_w = (int)mw;
            wm_h = (int)mh;
        } else {
            wm_w = 800;
            wm_h = 600;
        }
    }
    if (out_w) *out_w = wm_w;
    if (out_h) *out_h = wm_h;
}

static void vga_gfx_reset_requested_to_terminal(void) {
    vga_gfx_calc_wm_size_from_terminal(&requested_gfx_width, &requested_gfx_height);
    requested_gfx_bpp = 32;
    s_resolution_configured = false;
}

void vga_gfx_init(void) {
    if (s_gfx_initialized) return;
    vga_probe_text_hardware();
    vga_gfx_calc_wm_size_from_terminal(&s_init_screen_width, &s_init_screen_height);

    if (!s_resolution_configured &&
        (requested_gfx_width <= 0 || requested_gfx_height <= 0)) {
        requested_gfx_width = s_init_screen_width;
        requested_gfx_height = s_init_screen_height;
    }
    s_gfx_initialized = true;
}

void vga_gfx_refresh_virtio_display(void) {
    if (s_resolution_configured || vbe_bga_is_primary_active() || !virtio_gpu_scanout_has_display()) {
        return;
    }
    s_gfx_initialized = false;
    requested_gfx_width = 0;
    requested_gfx_height = 0;
    vga_gfx_init();
    mouse_set_bounds_from_display();
}

int vga_gfx_get_init_width(void) {
    if (!s_gfx_initialized) vga_gfx_init();
    return s_init_screen_width;
}

int vga_gfx_get_init_height(void) {
    if (!s_gfx_initialized) vga_gfx_init();
    return s_init_screen_height;
}

int vga_gfx_get_mode13h_width(void) {
    if (!s_vga_gfx_hw_probed) vga_probe_gfx_hardware();
    return s_vga_gfx_hw_width;
}

int vga_gfx_get_mode13h_height(void) {
    if (!s_vga_gfx_hw_probed) vga_probe_gfx_hardware();
    return s_vga_gfx_hw_height;
}

static inline void crtc_write(uint8_t index, uint8_t val) {
    outb(0x3D4, index);
    outb(0x3D5, val);
}

static inline void seq_write(uint8_t index, uint8_t val) {
    outb(0x3C4, index);
    outb(0x3C5, val);
}

static inline void gc_write(uint8_t index, uint8_t val) {
    outb(0x3CE, index);
    outb(0x3CF, val);
}

static inline void ac_write(uint8_t index, uint8_t val) {
    inb(0x3DA);
    outb(0x3C0, index);
    outb(0x3C0, val);
}

void vga_save_text_state(void) {
    /* Do not read 0xB8000 in graphics mode or after saving; Mode 13h unmaps it
     * so reads return floating bus data. */
    if (vga_is_graphics_mode() || has_saved_text_vram) {
        return;
    }

    vga_probe_text_hardware();
    int text_cells = (int)VGA_WIDTH * (int)VGA_HEIGHT;
    if (text_cells > 0) {
        (void)vga_dyn_reserve((void **)&saved_text_vram.data, &saved_text_vram.capacity,
                              saved_text_vram.count, sizeof(uint16_t),
                              (size_t)text_cells, 64u, 16u);
    }

    ipo_reg_t out_flags = putchar_acquire_lock();
    if (vga_is_graphics_mode() || has_saved_text_vram) {
        putchar_release_lock(out_flags);
        return;
    }

    saved_cursor_pos = vga_get_cursor_position();
    saved_cursor_visible = vga_is_cursor_visible();

    /* Remove software cursor glyph before snapshotting text VRAM */
    vga_hide_cursor();

    volatile uint16_t *text_vram = VGA_MEMORY;
    for (int i = 0; i < text_cells; i++) {
        uint16_t entry = text_vram[i];
        if ((entry & 0xFF) == VGA_CURSOR_GLYPH_SLOT) {
            entry = (entry & 0xFF00) | ' ';
        }
        vga_dynbuf16_set(&saved_text_vram, i, entry);
    }
    has_saved_text_vram = true;
    putchar_release_lock(out_flags);

    if (text_state_saved || (!vbe_bga_is_primary_active() && virtio_gpu_scanout_has_display())) return;

    saved_misc = inb(0x3CC);

    for (uint8_t i = 0; i < 5; i++) {
        outb(0x3C4, i);
        vga_dynbuf8_set(&saved_seq, i, inb(0x3C5));
    }

    for (uint8_t i = 0; i < 25; i++) {
        outb(0x3D4, i);
        vga_dynbuf8_set(&saved_crtc, i, inb(0x3D5));
    }

    for (uint8_t i = 0; i < 9; i++) {
        outb(0x3CE, i);
        vga_dynbuf8_set(&saved_gc, i, inb(0x3CF));
    }

    for (uint8_t i = 0; i < 21; i++) {
        inb(0x3DA);
        outb(0x3C0, i);
        vga_dynbuf8_set(&saved_ac, i, inb(0x3C1));
    }
    inb(0x3DA);
    outb(0x3C0, 0x20);

    for (int i = 0; i < 256; i++) {
        outb(0x3C7, (uint8_t)i);
        uint8_t r = inb(0x3C9);
        uint8_t g = inb(0x3C9);
        uint8_t b = inb(0x3C9);
        vga_dyndac_set(&saved_dac, i, r, g, b);
    }

    /* Save Plane 2 font (8 KiB: 256 glyphs * 32 B) */
    ipo_reg_t font_flags = vga_plane2_font_enter();
    volatile uint8_t *font_vram = (volatile uint8_t *)0xA0000;
    for (int i = 0; i < 8192; i++) {
        vga_dynbuf8_set(&saved_font_plane2, i, font_vram[i]);
    }
    vga_plane2_font_exit(font_flags);

    text_state_saved = true;
    serial_printf("[vga] Text mode hardware state saved (cursor_pos=%u, visible=%d).\n", saved_cursor_pos, (int)saved_cursor_visible);
}

static int vga_select_target_bga_bpp(void) {
    uint32_t mask = vbe_bga_get_supported_bpp_mask();
    static const int order[] = { 32, 24, 16, 15, 8 };
    if (requested_gfx_bpp == 8) return 8;
    if (requested_gfx_bpp == 15 && (mask & (1u << 1))) return 15;
    if (requested_gfx_bpp == 16 && (mask & (1u << 2))) return 16;
    if (requested_gfx_bpp == 24 && (mask & (1u << 3))) return 24;
    if (requested_gfx_bpp == 32 && (mask & (1u << 4))) return 32;
    for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
        int b = order[i];
        uint32_t bit = (b == 8) ? (1u << 0) : (b == 15) ? (1u << 1) : (b == 16) ? (1u << 2) : (b == 24) ? (1u << 3) : (1u << 4);
        if (mask & bit) return b;
    }
    return 8;
}

static bool vga_bga_matches_request(int req_w, int req_h) {
    int want_bpp = vga_select_target_bga_bpp();
    if (!vbe_bga_is_enabled() || vbe_bga_get_bpp() != want_bpp || vbe_bga_get_height() != req_h) {
        return false;
    }
    int actual_w = vbe_bga_get_width();
    return actual_w == req_w || (req_w >= 8 && actual_w == (req_w & ~7));
}

static void vga_set_mode_13h_hardware_locked(void) {
    if (!s_gfx_initialized || requested_gfx_width <= 0 || requested_gfx_height <= 0) {
        vga_gfx_init();
    }
    vga_gfx_invalidate_hw_shadow();
    serial_printf("[vga] 13h hardware mode set (is_gfx=%d)\n", (int)is_gfx);
    /* Snapshot text DAC, Plane 2 font, and VRAM before any mode switch;
     * DISPI mode switches otherwise wipe palette and font RAM. */
    vga_save_text_state();
    bool bga_attempted = false;
    if (vbe_bga_is_primary_active()) {
        if (vga_bga_matches_request(requested_gfx_width, requested_gfx_height)) {
            is_gfx = true;
            return;
        }
        bga_attempted = true;
        int try_bpps[] = { requested_gfx_bpp, 32, 24, 16, 8 };
        int best_clamped_bpp = 0;
        uint64_t best_clamped_area = 0u;
        for (size_t i = 0; i < sizeof(try_bpps) / sizeof(try_bpps[0]); i++) {
            int b = try_bpps[i];
            if (b != 8 && b != 15 && b != 16 && b != 24 && b != 32) continue;
            bool dup = false;
            for (size_t j = 0; j < i; j++) { if (try_bpps[j] == b) { dup = true; break; } }
            if (dup) continue;
            if (vbe_bga_set_mode(requested_gfx_width, requested_gfx_height, b)) {
                is_gfx = true;
                vga_gfx_init_default_palette();
                mouse_set_bounds_from_display();
                return;
            }
            if (vbe_bga_is_enabled()) {
                uint64_t area = (uint64_t)(uint32_t)vbe_bga_get_width() *
                                (uint64_t)(uint32_t)vbe_bga_get_height();
                if (area > best_clamped_area) {
                    best_clamped_area = area;
                    best_clamped_bpp = b;
                }
            }
        }
        if (best_clamped_bpp > 0 && (!vbe_bga_is_enabled() || vbe_bga_get_bpp() != best_clamped_bpp)) {
            (void)vbe_bga_set_mode(requested_gfx_width, requested_gfx_height, best_clamped_bpp);
        }
        if (vbe_bga_is_enabled()) {
            is_gfx = true;
            vga_gfx_init_default_palette();
            mouse_set_bounds_from_display();
            serial_printf("[vga] keeping device-applied mode %dx%d (%d bpp)\n",
                          vbe_bga_get_width(), vbe_bga_get_height(), vbe_bga_get_bpp());
            return;
        }
        serial_printf("[vga] requested BGA mode %dx%d unavailable; using Mode 13h\n",
                      requested_gfx_width, requested_gfx_height);
        vga_save_text_state();
    }

    if (vbe_bga_is_enabled()) {
        vbe_bga_disable();
    }
    if (!vbe_bga_is_primary_active() && virtio_gpu_scanout_has_display()) {
        int tw = requested_gfx_width;
        int th = requested_gfx_height;
        if (tw <= 0 || th <= 0) {
            vga_gfx_calc_wm_size_from_terminal(&tw, &th);
        }
        size_t need = 0u;
        size_t need_bytes = 0u;
        if (tw > 0 && th > 0 &&
            ipo_size_mul_ok((size_t)tw, (size_t)th, &need) &&
            ipo_size_mul_ok(need, sizeof(uint32_t), &need_bytes)) {
            if (need > s_vgpu_shadow_cap) {
                uint32_t *nf = (uint32_t *)krealloc(s_vgpu_shadow_fb, need_bytes);
                if (nf) {
                    s_vgpu_shadow_fb = nf;
                    s_vgpu_shadow_cap = need;
                }
            }
            if (s_vgpu_shadow_fb && s_vgpu_shadow_cap >= need) {
                if (!s_vgpu_active || s_vgpu_w != tw || s_vgpu_h != th) {
                    memset(s_vgpu_shadow_fb, 0, need_bytes);
                    s_vgpu_w = tw;
                    s_vgpu_h = th;
                    s_vgpu_active = true;
                    is_gfx = true;
                    vga_gfx_init_default_palette();
                    virtio_gpu_scanout_present_xrgb8888(s_vgpu_shadow_fb, tw, th, tw, 0, 0, tw, th);
                } else {
                    is_gfx = true;
                }
                mouse_set_bounds_from_display();
                return;
            }
        }
    }
    if (!vbe_bga_is_primary_active() && !virtio_gpu_scanout_has_display() && !vga_legacy_hw_present()) {
        int tw = requested_gfx_width;
        int th = requested_gfx_height;
        if (tw <= 0 || th <= 0) {
            vga_gfx_calc_wm_size_from_terminal(&tw, &th);
        }
        size_t need = 0u;
        size_t need_bytes = 0u;
        if (tw > 0 && th > 0 &&
            ipo_size_mul_ok((size_t)tw, (size_t)th, &need) &&
            ipo_size_mul_ok(need, sizeof(uint32_t), &need_bytes)) {
            if (need > s_headless_cap) {
                uint32_t *nf = (uint32_t *)krealloc(s_headless_fb, need_bytes);
                if (nf) {
                    s_headless_fb = nf;
                    s_headless_cap = need;
                }
            }
            if (s_headless_fb && s_headless_cap >= need) {
                memset(s_headless_fb, 0, need_bytes);
                s_headless_w = tw;
                s_headless_h = th;
                s_headless_active = true;
                is_gfx = true;
                vga_gfx_init_default_palette();
                mouse_set_bounds_from_display();
            }
        }
        return;
    }
    /* Do not skip Mode 13h programming after a failed DISPI attempt,
     * which leaves GC[6] and CRTC registers dirty. */
    if (!bga_attempted && is_gfx && vga_is_graphics_mode()) {
        return;
    }


    /* Misc Output */
    outb(0x3C2, 0x63);

    /* Sequencer */
    seq_write(0x00, 0x03);
    seq_write(0x01, 0x01);
    seq_write(0x02, 0x0F);
    seq_write(0x03, 0x00);
    seq_write(0x04, 0x0E); /* Chain-4 */

    /* Unlock CRTC registers */
    outb(0x3D4, 0x03);
    outb(0x3D5, inb(0x3D5) | 0x80);
    outb(0x3D4, 0x11);
    outb(0x3D5, inb(0x3D5) & ~0x80);

    /* CRTC registers */
    crtc_write(0x00, 0x5F);
    crtc_write(0x01, 0x4F);
    crtc_write(0x02, 0x50);
    crtc_write(0x03, 0x82);
    crtc_write(0x04, 0x54);
    crtc_write(0x05, 0x80);
    crtc_write(0x06, 0xBF);
    crtc_write(0x07, 0x1F);
    crtc_write(0x08, 0x00);
    crtc_write(0x09, 0x41);
    crtc_write(0x0A, 0x00);
    crtc_write(0x0B, 0x00);
    crtc_write(0x0C, 0x00);
    crtc_write(0x0D, 0x00);
    crtc_write(0x0E, 0x00);
    crtc_write(0x0F, 0x00);
    crtc_write(0x10, 0x9C);
    crtc_write(0x11, 0x0E);
    crtc_write(0x12, 0x8F);
    crtc_write(0x13, 0x28);
    crtc_write(0x14, 0x40);
    crtc_write(0x15, 0x96);
    crtc_write(0x16, 0xB9);
    crtc_write(0x17, 0xA3);
    crtc_write(0x18, 0xFF);

    /* Graphics Controller */
    gc_write(0x00, 0x00);
    gc_write(0x01, 0x00);
    gc_write(0x02, 0x00);
    gc_write(0x03, 0x00);
    gc_write(0x04, 0x00);
    gc_write(0x05, 0x40); /* 256 colors */
    gc_write(0x06, 0x05); /* 0xA0000 64 KiB */
    gc_write(0x07, 0x0F);
    gc_write(0x08, 0xFF);

    /* Attribute Controller */
    for (uint8_t i = 0; i < 16; i++) {
        ac_write(i, i);
    }
    ac_write(0x10, 0x41); /* 8-bit color */
    ac_write(0x11, 0x00);
    ac_write(0x12, 0x0F);
    ac_write(0x13, 0x00);
    ac_write(0x14, 0x00);

    /* Unblank video */
    inb(0x3DA);
    outb(0x3C0, 0x20);

    vga_probe_gfx_hardware();
    vga_gfx_init_default_palette();
    int hw_w = vga_gfx_get_mode13h_width();
    int hw_h = vga_gfx_get_mode13h_height();
    if (hw_w > 0 && hw_h > 0 && (size_t)hw_w <= SIZE_MAX / (size_t)hw_h) {
        size_t total = (size_t)hw_w * (size_t)hw_h;
        volatile uint8_t *vram = (volatile uint8_t *)(uintptr_t)VGA_VRAM_ADDR;
        for (size_t zi = 0u; zi < total; zi++) vram[zi] = 0u;
    }
    is_gfx = true;
    mouse_set_bounds_from_display();
}

void vga_set_mode_13h_hardware(void) {
    vga_gfx_lock();
    vga_set_mode_13h_hardware_locked();
    vga_gfx_unlock();
}

static void vga_set_mode_text_hardware_locked(void) {
    vga_gfx_invalidate_hw_shadow();
    bool was_gfx = is_gfx || vbe_bga_is_enabled() || s_vgpu_active || s_headless_active;
    serial_printf("[vga] text hardware mode set (is_gfx=%d)\n", (int)is_gfx);
    virtio_gpu_scanout_disable();
    if ((!vbe_bga_is_primary_active() && s_vgpu_active) || s_headless_active) {
        ipo_reg_t out_flags = putchar_acquire_lock();
        uint16_t active_cursor = has_saved_text_vram ? saved_cursor_pos : vga_get_cursor_position();
        bool active_visible = has_saved_text_vram ? saved_cursor_visible : vga_is_cursor_visible();
        if (has_saved_text_vram) {
            volatile uint16_t *text_vram = VGA_MEMORY;
            size_t hw_cells = (size_t)VGA_WIDTH * (size_t)VGA_HEIGHT;
            size_t text_count = saved_text_vram.count ? saved_text_vram.count : hw_cells;
            if (text_count > hw_cells) text_count = hw_cells;
            for (size_t i = 0; i < text_count; i++) {
                uint16_t entry = vga_dynbuf16_get(&saved_text_vram, i, 0x0720);
                if ((entry & 0xFF) == VGA_CURSOR_GLYPH_SLOT) {
                    entry = (entry & 0xFF00) | ' ';
                }
                text_vram[i] = entry;
            }
        }
        s_vgpu_active = false;
        s_headless_active = false;
        is_gfx = false;
        has_saved_text_vram = false;
        vga_probe_text_hardware();
        vga_set_cursor(active_cursor);
        if (active_visible) {
            vga_show_cursor();
        } else {
            vga_hide_cursor();
        }
        putchar_release_lock(out_flags);
        if (!s_user_locked_resolution && !process_is_batch_active() && !wm_session_active()) {
            vga_gfx_reset_requested_to_terminal();
        }
        mouse_set_bounds_from_display();
        return;
    }
    s_vgpu_active = false;
    s_headless_active = false;
    vbe_bga_disable();

    /* Misc Output */
    outb(0x3C2, 0x67);

    /* Sequencer (Mode 03h) */
    static const uint8_t *text_seq = (const uint8_t *)"\x03\x00\x03\x00\x02";
    for (uint8_t i = 0; i < 5; i++) {
        seq_write(i, text_seq[i]);
    }

    /* Unlock CRTC */
    outb(0x3D4, 0x11);
    outb(0x3D5, inb(0x3D5) & ~0x80);

    uint16_t saved_cur_pos = has_saved_text_vram ? saved_cursor_pos : vga_get_cursor_position();

    /* CRTC (80x25 text mode) */
    static const uint8_t *text_crtc = (const uint8_t *)
        "\x5F\x4F\x50\x82\x55\x81\xBF\x1F"
        "\x00\x4F\x0D\x0E\x00\x00\x00\x00"
        "\x9C\x8E\x8F\x28\x1F\x96\xB9\xA3\xFF";
    for (uint8_t i = 0; i < 25; i++) {
        if (i == 0x0E) {
            crtc_write(i, (saved_cur_pos >> 8) & 0xFF);
        } else if (i == 0x0F) {
            crtc_write(i, saved_cur_pos & 0xFF);
        } else {
            crtc_write(i, text_crtc[i]);
        }
    }

    /* Graphics Controller */
    static const uint8_t *text_gc = (const uint8_t *)"\x00\x00\x00\x00\x00\x10\x0E\x00\xFF";
    for (uint8_t i = 0; i < 9; i++) {
        gc_write(i, text_gc[i]);
    }

    /* Attribute Controller */
    static const uint8_t *text_ac = (const uint8_t *)
        "\x00\x01\x02\x03\x04\x05\x14\x07"
        "\x38\x39\x3A\x3B\x3C\x3D\x3E\x3F"
        "\x0C\x00\x0F\x08\x00";
    for (uint8_t i = 0; i < 21; i++) {
        ac_write(i, text_ac[i]);
    }
    inb(0x3DA);
    outb(0x3C0, 0x20);

    /* DAC palette */
    size_t dac_count = saved_dac.count;
    for (size_t i = 0; i < dac_count; i++) {
        uint8_t r = 0, g = 0, b = 0;
        vga_dyndac_get(&saved_dac, i, &r, &g, &b);
        outb(0x3C8, (uint8_t)i);
        outb(0x3C9, r);
        outb(0x3C9, g);
        outb(0x3C9, b);
    }

    /* Plane 2 font */
    ipo_reg_t font_flags = vga_plane2_font_enter();
    volatile uint8_t *dest = (volatile uint8_t *)0xA0000;
    size_t font_count = saved_font_plane2.count;
    for (size_t i = 0; i < font_count; i++) {
        dest[i] = vga_dynbuf8_get(&saved_font_plane2, i, 0);
    }
    vga_plane2_font_exit(font_flags);

    /* Re-upload custom glyphs over any Mode 13h Plane 2 corruption */
    vga_font_reapply_active();
    dynamic_keymap_reapply_fonts();

    vga_probe_text_hardware();

    ipo_reg_t out_flags = putchar_acquire_lock();
    uint16_t active_cursor = has_saved_text_vram ? saved_cursor_pos : vga_get_cursor_position();
    bool active_visible = has_saved_text_vram ? saved_cursor_visible : vga_is_cursor_visible();

    if (has_saved_text_vram) {
        volatile uint16_t *text_vram = VGA_MEMORY;
        size_t hw_cells = (size_t)VGA_WIDTH * (size_t)VGA_HEIGHT;
        size_t text_count = saved_text_vram.count ? saved_text_vram.count : hw_cells;
        if (text_count > hw_cells) text_count = hw_cells;
        for (size_t i = 0; i < text_count; i++) {
            uint16_t entry = vga_dynbuf16_get(&saved_text_vram, i, 0x0720);
            uint8_t ch = (uint8_t)(entry & 0xFF);
            if (ch == 0x00) {
                entry = 0x0720;
            } else if (ch == VGA_CURSOR_GLYPH_SLOT) {
                entry = (entry & 0xFF00) | ' ';
            }
            text_vram[i] = entry;
        }
    } else if (was_gfx) {
        volatile uint16_t *text_vram = VGA_MEMORY;
        size_t text_count = (size_t)VGA_WIDTH * (size_t)VGA_HEIGHT;
        for (size_t i = 0; i < text_count; i++) {
            text_vram[i] = 0x0720;
        }
        print_header_row(VGA_MEMORY, VGA_WIDTH);
        if (active_cursor < (uint16_t)(VGA_WIDTH * 2)) {
            active_cursor = (uint16_t)(VGA_WIDTH * 2);
        }
        active_visible = true;
    }

    is_gfx = false;
    has_saved_text_vram = false;

    vga_set_cursor(active_cursor);
    if (active_visible) {
        vga_show_cursor();
    } else {
        vga_hide_cursor();
    }

    vga_sanitize_text_vram();
    putchar_release_lock(out_flags);
    if (!s_user_locked_resolution && !process_is_batch_active() && !wm_session_active()) {
        vga_gfx_reset_requested_to_terminal();
    }
    mouse_set_bounds_from_display();
}

void vga_set_mode_text_hardware(void) {
    vga_gfx_lock();
    vga_set_mode_text_hardware_locked();
    vga_gfx_unlock();
}

bool vga_is_graphics_mode(void) {
    if (vbe_bga_is_enabled() || s_vgpu_active || s_headless_active) return true;
    return is_gfx;
}

void vga_gfx_get_screen_bounds(int *out_w, int *out_h) {
    if (!s_gfx_initialized) vga_gfx_init();
    int w = s_init_screen_width;
    int h = s_init_screen_height;
    bool graphics_mode = is_gfx || vga_is_graphics_mode();

    if (vbe_bga_is_primary_active() && vbe_bga_is_enabled()) {
        int bga_w = vbe_bga_get_width();
        int bga_h = vbe_bga_get_height();
        w = bga_w;
        h = bga_h;
    } else if (s_vgpu_active && s_vgpu_w > 0 && s_vgpu_h > 0) {
        w = s_vgpu_w;
        h = s_vgpu_h;
    } else if (s_headless_active && s_headless_w > 0 && s_headless_h > 0) {
        w = s_headless_w;
        h = s_headless_h;
    } else if (graphics_mode) {
        w = vga_gfx_get_mode13h_width();
        h = vga_gfx_get_mode13h_height();
    } else if ((vbe_bga_is_primary_active() || virtio_gpu_scanout_has_display()) &&
               requested_gfx_width > 0 && requested_gfx_height > 0) {
        w = requested_gfx_width;
        h = requested_gfx_height;
    }

    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
}

int vga_gfx_get_width(void) {
    int w = 0, h = 0;
    vga_gfx_get_screen_bounds(&w, &h);
    return w;
}

int vga_gfx_get_height(void) {
    int w = 0, h = 0;
    vga_gfx_get_screen_bounds(&w, &h);
    return h;
}

static bool vga_wm_has_foreign_windows(void) {
    if (!wm_session_active()) return false;
    process_t *cur = process_get_current();
    uint32_t cur_pid = cur ? cur->pid : 0u;
    int total = wm_get_window_count();
    int mine = (cur_pid != 0u) ? wm_get_window_count_for_pid(cur_pid) : 0;
    return total > mine;
}

static void vga_gfx_clear_res_strs(void) {
    if (s_res_w_str) { kfree(s_res_w_str); s_res_w_str = NULL; }
    if (s_res_h_str) { kfree(s_res_h_str); s_res_h_str = NULL; }
}

static char *vga_gfx_dup_str(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *d = (char *)kmalloc(n + 1u);
    if (!d) return NULL;
    memcpy(d, s, n);
    d[n] = '\0';
    return d;
}

static bool vga_gfx_parse_dec_u64_sat(const char *s, uint64_t *out_val) {
    if (!s || !*s || !out_val) return false;
    uint64_t val = 0u;
    bool nonzero = false;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        uint64_t d = (uint64_t)(*p - '0');
        if (d != 0u) nonzero = true;
        if (val <= (UINT64_MAX - d) / 10u) {
            val = val * 10u + d;
        } else {
            val = UINT64_MAX;
        }
    }
    if (!nonzero) return false;
    *out_val = val;
    return true;
}

void vga_gfx_reset_default_resolution(void) {
    if (!s_gfx_initialized) vga_gfx_init();
    bool output_was_active = vga_is_graphics_mode() || vbe_bga_is_enabled();
    bool notify_wm = false;
    vga_gfx_lock();
    s_user_locked_resolution = false;
    vga_gfx_clear_res_strs();
    vga_gfx_reset_requested_to_terminal();
    if (output_was_active && process_is_foreground()) {
        vga_set_mode_13h_hardware();
        notify_wm = wm_session_active();
    }
    vga_gfx_unlock();
    if (notify_wm) {
        wm_on_resolution_changed();
    }
}

static bool vga_gfx_apply_resolution_common(const char *w_str, const char *h_str,
                                            uint64_t vw, uint64_t vh) {
    if (!s_gfx_initialized) vga_gfx_init();
    bool from_user = process_in_process_context();
    if (from_user && (s_user_locked_resolution || wm_session_active() || vga_wm_has_foreign_windows())) {
        return true;
    }

    int hw_w = (vw > 0x7FFFFFFFULL) ? 0x7FFFFFFF : (int)vw;
    int hw_h = (vh > 0x7FFFFFFFULL) ? 0x7FFFFFFF : (int)vh;

    bool output_was_active = vga_is_graphics_mode() || vbe_bga_is_enabled();
    vga_gfx_lock();
    requested_gfx_width = hw_w;
    requested_gfx_height = hw_h;
    /* Use actual BGA VRAM or VirtIO-GPU capacity instead of hardcoded 16 MiB cutoff */
    uint64_t avail_vram = 0ULL;
    if (vbe_bga_is_primary_active()) avail_vram = (uint64_t)vbe_bga_get_vram_bytes();
    if (avail_vram == 0ULL && virtio_gpu_scanout_has_display()) avail_vram = 256ULL * 1024ULL * 1024ULL;
    requested_gfx_bpp = ((hw_w > VGA_GFX_WIDTH || hw_h > VGA_GFX_HEIGHT) &&
                         (uint64_t)hw_w * (uint64_t)hw_h * 4ULL <= avail_vram &&
                         (vbe_bga_is_primary_active() || virtio_gpu_scanout_has_display()))
                        ? 32 : 8;
    s_resolution_configured = true;
    if (!from_user) {
        s_user_locked_resolution = true;
    }

    vga_gfx_clear_res_strs();
    s_res_w_str = vga_gfx_dup_str(w_str);
    s_res_h_str = vga_gfx_dup_str(h_str);

    if (output_was_active && process_is_foreground()) {
        vga_set_mode_13h_hardware();
        bool ok = vbe_bga_is_enabled() || s_vgpu_active || s_headless_active ||
                  (hw_w == vga_gfx_get_mode13h_width() &&
                   hw_h == vga_gfx_get_mode13h_height());
        bool notify_wm = wm_session_active();
        vga_gfx_unlock();
        if (notify_wm) {
            wm_on_resolution_changed();
        }
        return ok;
    }
    vga_gfx_unlock();
    return true;
}

static char *vga_gfx_fmt_int_dyn(char **buf, size_t *cap, int val) {
    if (!*buf || *cap < 32u) {
        char *nb = (char *)krealloc(*buf, 32u);
        if (!nb) return "";
        *buf = nb;
        *cap = 32u;
    }
    snprintf(*buf, *cap, "%d", val);
    return *buf;
}

static udt_val_t s_req_w_udt = { .kind = UDT_KIND_UINT, .cell_bytes = 4u, .cell_count = 0u };
static udt_val_t s_req_h_udt = { .kind = UDT_KIND_UINT, .cell_bytes = 4u, .cell_count = 0u };

void vga_gfx_get_requested_resolution_udt(udt_val_t *out_w, udt_val_t *out_h) {
    vga_gfx_lock();
    if (out_w) {
        if (s_req_w_udt.cells) udt_assign(out_w, s_req_w_udt);
        else udt_assign(out_w, udt_make_u64(UDT_KIND_UINT, (uint64_t)(uint32_t)requested_gfx_width));
    }
    if (out_h) {
        if (s_req_h_udt.cells) udt_assign(out_h, s_req_h_udt);
        else udt_assign(out_h, udt_make_u64(UDT_KIND_UINT, (uint64_t)(uint32_t)requested_gfx_height));
    }
    vga_gfx_unlock();
}

bool vga_gfx_set_resolution(const udt_val_t *w_udt, const udt_val_t *h_udt, udt_hw_result_t *out_res) {
    if (!s_gfx_initialized) vga_gfx_init();
    if (!w_udt || !h_udt || w_udt->oom_error || h_udt->oom_error || !w_udt->cells || !h_udt->cells) {
        if (out_res) out_res->status = UDT_HW_ERR_INVALID;
        return false;
    }

    /* Preserve full UDT representation without truncation */
    vga_gfx_lock();
    udt_assign(&s_req_w_udt, *w_udt);
    udt_assign(&s_req_h_udt, *h_udt);
    if (out_res) {
        udt_assign(&out_res->preserved_value, *w_udt);
    }

    const char *dev_name = "VGA-Text/Mode13h";
    uint32_t proto_bits = 16u;
    if (vbe_bga_is_primary_active()) {
        dev_name = "BGA/VBE";
        proto_bits = 16u;
    } else if (virtio_gpu_scanout_has_display()) {
        dev_name = "VirtIO-GPU";
        proto_bits = 32u;
    }
    if (out_res) {
        out_res->device_name = dev_name;
        out_res->protocol_bits = proto_bits;
    }

    /* Hardware interface encoding check */
    uint32_t enc_w = 0u, enc_h = 0u;
    udt_hw_status_t st_w, st_h;
    if (proto_bits == 16u) {
        uint16_t w16 = 0u, h16 = 0u;
        st_w = udt_hw_encode_u16(w_udt, &w16);
        st_h = udt_hw_encode_u16(h_udt, &h16);
        enc_w = (uint32_t)w16;
        enc_h = (uint32_t)h16;
    } else {
        st_w = udt_hw_encode_u32(w_udt, &enc_w);
        st_h = udt_hw_encode_u32(h_udt, &enc_h);
    }

    if (st_w != UDT_HW_OK || st_h != UDT_HW_OK || enc_w == 0u || enc_h == 0u) {
        if (out_res) out_res->status = (st_w != UDT_HW_OK) ? st_w : st_h;
        vga_gfx_unlock();
        return false;
    }

    size_t wb_cap = 32u, hb_cap = 32u;
    char *wb = (char *)kmalloc(wb_cap);
    char *hb = (char *)kmalloc(hb_cap);
    if (!wb || !hb) {
        if (wb) kfree(wb);
        if (hb) kfree(hb);
        if (out_res) out_res->status = UDT_HW_ERR_OOM;
        vga_gfx_unlock();
        return false;
    }
    udt_to_dec_str(*w_udt, wb, wb_cap);
    udt_to_dec_str(*h_udt, hb, hb_cap);
    vga_gfx_unlock();

    bool ok = vga_gfx_apply_resolution_common(wb, hb, (uint64_t)enc_w, (uint64_t)enc_h);
    kfree(wb);
    kfree(hb);
    if (out_res) out_res->status = ok ? UDT_HW_OK : UDT_HW_ERR_DEVICE_REJECTED;
    return ok;
}

static void vga_gfx_get_resolution_raw(int *out_w, int *out_h);

void vga_gfx_get_resolution(udt_val_t *out_w, udt_val_t *out_h) {
    int w = 0, h = 0;
    vga_gfx_get_resolution_raw(&w, &h);
    vga_gfx_lock();
    char *ws = s_res_w_str ? vga_gfx_dup_str(s_res_w_str) : NULL;
    char *hs = s_res_h_str ? vga_gfx_dup_str(s_res_h_str) : NULL;
    vga_gfx_unlock();
    if (out_w) {
        udt_val_t v = ws
            ? udt_from_dec_str(UDT_KIND_UINT, ws)
            : udt_make_u64(UDT_KIND_UINT, (uint64_t)(uint32_t)(w > 0 ? w : 0));
        udt_assign(out_w, v);
        udt_val_destroy(&v);
    }
    if (out_h) {
        udt_val_t v = hs
            ? udt_from_dec_str(UDT_KIND_UINT, hs)
            : udt_make_u64(UDT_KIND_UINT, (uint64_t)(uint32_t)(h > 0 ? h : 0));
        udt_assign(out_h, v);
        udt_val_destroy(&v);
    }
    if (ws) kfree(ws);
    if (hs) kfree(hs);
}

static void vga_gfx_get_resolution_raw(int *out_w, int *out_h) {
    if (!s_gfx_initialized) vga_gfx_init();
    if (vbe_bga_is_enabled()) {
        if (out_w) *out_w = vbe_bga_get_width();
        if (out_h) *out_h = vbe_bga_get_height();
        return;
    }
    if (s_vgpu_active && s_vgpu_w > 0 && s_vgpu_h > 0) {
        if (out_w) *out_w = s_vgpu_w;
        if (out_h) *out_h = s_vgpu_h;
        return;
    }

    if (vga_is_graphics_mode()) {
        vga_gfx_get_screen_bounds(out_w, out_h);
        return;
    }

    if (out_w) *out_w = requested_gfx_width;
    if (out_h) *out_h = requested_gfx_height;
}

void vga_set_mode_13h(void) {
    process_t *cur = process_in_process_context() ? process_get_current() : NULL;
    if (cur) cur->wants_graphics = true;
    process_maybe_auto_focus_gfx(cur);
    if (process_is_foreground() && !is_gfx) {
        vga_set_mode_13h_hardware();
    }
}

void vga_set_mode_text(void) {
    process_t *cur = process_in_process_context() ? process_get_current() : NULL;
    if (cur) cur->wants_graphics = false;
    if (process_is_foreground() && vga_is_graphics_mode()) {
        vga_set_mode_text_hardware();
    }
}

static inline uint32_t vga_dac6_to_xrgb8888(uint8_t r6, uint8_t g6, uint8_t b6) {
    uint32_t r = (uint32_t)(r6 & 0x3Fu); r = (r << 2) | (r >> 4);
    uint32_t g = (uint32_t)(g6 & 0x3Fu); g = (g << 2) | (g >> 4);
    uint32_t b = (uint32_t)(b6 & 0x3Fu); b = (b << 2) | (b >> 4);
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void vga_dac_write_entry(uint8_t idx, uint8_t r, uint8_t g, uint8_t b) {
    if (vga_ensure_palette32_cap((size_t)idx + 1u)) {
        g_vga_palette_xrgb8888[idx] = vga_dac6_to_xrgb8888(r, g, b);
    }
    s_palette32_inited = true;
    if (!s_headless_active && inb(0x3CC) != 0xFFu) {
        outb(0x3C8, idx);
        outb(0x3C9, r & 0x3F);
        outb(0x3C9, g & 0x3F);
        outb(0x3C9, b & 0x3F);
    }
}

void vga_gfx_restore_palette(const uint8_t *dac768) {
    if (!dac768) {
        vga_gfx_init_default_palette();
        return;
    }
    vga_gfx_lock();
    for (int i = 0; i < 256; i++) {
        vga_dac_write_entry((uint8_t)i, dac768[i * 3 + 0], dac768[i * 3 + 1], dac768[i * 3 + 2]);
    }
    vga_gfx_unlock();
}

const uint32_t *vga_gfx_get_palette_xrgb8888(void) {
    if (!s_palette32_inited) {
        vga_gfx_init_default_palette();
    }
    return g_vga_palette_xrgb8888;
}

void vga_gfx_set_palette(uint8_t idx, uint8_t r, uint8_t g, uint8_t b) {
    process_t *cur = process_in_process_context() ? process_get_current() : NULL;
    uint32_t xrgb = vga_dac6_to_xrgb8888(r, g, b);
    if (cur) {
        if (!cur->gfx_palette_backup) {
            cur->gfx_palette_backup = (uint8_t *)kmalloc(768);
            if (cur->gfx_palette_backup) {
                memset(cur->gfx_palette_backup, 0, 768);
            }
        }
        if (cur->gfx_palette_backup) {
            cur->gfx_palette_backup[idx * 3 + 0] = r & 0x3F;
            cur->gfx_palette_backup[idx * 3 + 1] = g & 0x3F;
            cur->gfx_palette_backup[idx * 3 + 2] = b & 0x3F;
        }
        if (cur->pid != 0u && wm_has_windows_for_pid(cur->pid)) {
            wm_set_pid_palette_entry(cur->pid, idx, xrgb);
            if (vga_gfx_get_active_bpp() >= 15) {
                return;
            }
        }
    }
    if (!process_is_foreground()) return;
    if (wm_session_active() && cur && cur->is_wm_app) return;
    vga_gfx_lock();
    if (process_is_foreground()) {
        vga_dac_write_entry(idx, r, g, b);
    }
    vga_gfx_unlock();
}

void vga_gfx_init_default_palette(void) {
    vga_gfx_lock();
    /* 16 standard colors */
    vga_dac_write_entry(0,  0,  0,  0);
    vga_dac_write_entry(1,  0,  0, 42);
    vga_dac_write_entry(2,  0, 42,  0);
    vga_dac_write_entry(3,  0, 42, 42);
    vga_dac_write_entry(4, 42,  0,  0);
    vga_dac_write_entry(5, 42,  0, 42);
    vga_dac_write_entry(6, 42, 21,  0);
    vga_dac_write_entry(7, 42, 42, 42);
    vga_dac_write_entry(8, 21, 21, 21);
    vga_dac_write_entry(9, 21, 21, 63);
    vga_dac_write_entry(10, 21, 63, 21);
    vga_dac_write_entry(11, 21, 63, 63);
    vga_dac_write_entry(12, 63, 21, 21);
    vga_dac_write_entry(13, 63, 21, 63);
    vga_dac_write_entry(14, 63, 63, 21);
    vga_dac_write_entry(15, 63, 63, 63);

    /* 16..31: 16-level grayscale ramp */
    for (int i = 0; i < 16; i++) {
        uint8_t v = (uint8_t)(i * 63 / 15);
        vga_dac_write_entry((uint8_t)(16 + i), v, v, v);
    }

    /* 32..247: 6x6x6 RGB color cube (216 colors) */
    int idx = 32;
    for (int r = 0; r < 6; r++) {
        for (int g = 0; g < 6; g++) {
            for (int b = 0; b < 6; b++) {
                vga_dac_write_entry((uint8_t)idx++,
                                    (uint8_t)(r * 63 / 5),
                                    (uint8_t)(g * 63 / 5),
                                    (uint8_t)(b * 63 / 5));
            }
        }
    }
    vga_gfx_unlock();
}

static void vga_mmio_write_row(volatile uint8_t *dst, const uint8_t *src, size_t len) {
    size_t i = 0;
    while (i < len && (((uintptr_t)(dst + i) & 3u) != 0u)) {
        dst[i] = src[i];
        i++;
    }
    size_t dwords = (len - i) >> 2;
    volatile uint32_t *dst32 = (volatile uint32_t *)(dst + i);
    const uint8_t *s = src + i;
    if (((uintptr_t)s & 3u) == 0u) {
        const uint32_t *src32 = (const uint32_t *)s;
        for (size_t d = 0; d < dwords; d++) {
            dst32[d] = src32[d];
        }
    } else {
        for (size_t d = 0; d < dwords; d++) {
            uint32_t v = (uint32_t)s[0] |
                         ((uint32_t)s[1] << 8) |
                         ((uint32_t)s[2] << 16) |
                         ((uint32_t)s[3] << 24);
            dst32[d] = v;
            s += 4;
        }
    }
    i += dwords << 2;
    while (i < len) {
        dst[i] = src[i];
        i++;
    }
}

static void vga_mmio_write_row32(volatile uint32_t *dst, const uint32_t *src, size_t pixels) {
    if (pixels == 0u) return;
    void *d = (void *)(uintptr_t)dst;
    const void *s = (const void *)src;
    size_t n = pixels;
    __asm__ volatile(
        "cld\n\t"
        "rep movsl"
        : "+D"(d), "+S"(s), "+c"(n)
        :
        : "memory"
    );
}

static inline uint32_t vga_pack_xrgb_to_hw(uint32_t xrgb, int bpp) {
    if (bpp == 32) return xrgb;
    uint32_t r = (xrgb >> 16) & 0xFFu;
    uint32_t g = (xrgb >> 8)  & 0xFFu;
    uint32_t b = xrgb & 0xFFu;
    if (bpp == 16) return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
    if (bpp == 15) return ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3);
    return xrgb;
}

static void vga_write_xrgb_span_to_hw(volatile uint8_t *hw_row, int dst_x,
                                      const uint32_t *src_xrgb, int count, int hw_bpp) {
    if (count <= 0) return;
    if (hw_bpp == 32) {
        vga_mmio_write_row32((volatile uint32_t *)hw_row + dst_x, src_xrgb, (size_t)count);
    } else if (hw_bpp == 24) {
        /* Pack in RAM first so WC/MMIO writes issue aligned 32-bit bursts instead of single bytes */
        static uint8_t *s_row24 = NULL;
        static size_t s_row24_cap = 0u;
        size_t bytes = (size_t)count * 3u;
        if (kgrow_array((void **)&s_row24, &s_row24_cap, bytes, 1u, 256u)) {
            for (int x = 0; x < count; x++) {
                uint32_t c = src_xrgb[x];
                s_row24[x * 3 + 0] = (uint8_t)(c & 0xFFu);
                s_row24[x * 3 + 1] = (uint8_t)((c >> 8) & 0xFFu);
                s_row24[x * 3 + 2] = (uint8_t)((c >> 16) & 0xFFu);
            }
            vga_mmio_write_row(hw_row + (size_t)dst_x * 3u, s_row24, bytes);
        } else {
            volatile uint8_t *d = hw_row + (size_t)dst_x * 3u;
            for (int x = 0; x < count; x++) {
                uint32_t c = src_xrgb[x];
                d[x * 3 + 0] = (uint8_t)(c & 0xFFu);
                d[x * 3 + 1] = (uint8_t)((c >> 8) & 0xFFu);
                d[x * 3 + 2] = (uint8_t)((c >> 16) & 0xFFu);
            }
        }
    } else if (hw_bpp == 16 || hw_bpp == 15) {
        /* Pack pairs of 16-bit pixels into aligned 32-bit WC/MMIO writes */
        static uint16_t *s_row16 = NULL;
        static size_t s_row16_cap = 0u;
        if (kgrow_array((void **)&s_row16, &s_row16_cap, (size_t)count, sizeof(uint16_t), 256u)) {
            for (int x = 0; x < count; x++) {
                s_row16[x] = (uint16_t)vga_pack_xrgb_to_hw(src_xrgb[x], hw_bpp);
            }
            vga_mmio_write_row(hw_row + (size_t)dst_x * 2u, (const uint8_t *)s_row16, (size_t)count * 2u);
        } else {
            volatile uint16_t *d = (volatile uint16_t *)hw_row + dst_x;
            for (int x = 0; x < count; x++) {
                d[x] = (uint16_t)vga_pack_xrgb_to_hw(src_xrgb[x], hw_bpp);
            }
        }
    }
}

static void vga_scale_8bpp(volatile uint8_t *dst_buf,
                           int dst_w,
                           int dst_h,
                           const uint8_t *src_buf,
                           int src_w,
                           int src_h,
                           bool dst_is_mmio) {
    if (!dst_buf || !src_buf || dst_w <= 0 || dst_h <= 0 || src_w <= 0 || src_h <= 0) {
        return;
    }
    if ((size_t)dst_w > SIZE_MAX / (size_t)dst_h) {
        return;
    }

    if (src_w == dst_w && src_h == dst_h) {
        if (dst_is_mmio) {
            vga_mmio_write_row(dst_buf, src_buf, (size_t)dst_w * (size_t)dst_h);
        } else {
            memcpy((void *)dst_buf, src_buf, (size_t)dst_w * (size_t)dst_h);
        }
        return;
    }

    static volatile int s_scale_lock = 0;
    static uint32_t *s_x_lut = NULL;
    static size_t s_x_lut_cap = 0;
    static int s_x_lut_dst_w = 0;
    static int s_x_lut_src_w = 0;
    static uint8_t *s_row_buf = NULL;
    static size_t s_row_cap = 0;

    if (__sync_lock_test_and_set(&s_scale_lock, 1) == 0) {
        if ((size_t)dst_w > s_x_lut_cap) {
            size_t new_cap = s_x_lut_cap ? s_x_lut_cap : 256u;
            while (new_cap < (size_t)dst_w) {
                if (new_cap > SIZE_MAX / 2u) { new_cap = (size_t)dst_w; break; }
                new_cap *= 2u;
            }
            size_t bytes = 0u;
            if (ipo_size_mul_ok(new_cap, sizeof(uint32_t), &bytes)) {
                uint32_t *nlut = (uint32_t *)krealloc(s_x_lut, bytes);
                if (nlut) {
                    s_x_lut = nlut;
                    s_x_lut_cap = new_cap;
                    s_x_lut_dst_w = 0;
                }
            }
        }
        if ((size_t)dst_w > s_row_cap) {
            size_t alloc_w = s_row_cap ? s_row_cap : 256u;
            while (alloc_w < (size_t)dst_w) {
                if (alloc_w > SIZE_MAX / 2u) { alloc_w = (size_t)dst_w; break; }
                alloc_w *= 2u;
            }
            if (alloc_w <= SIZE_MAX - 15u) alloc_w = (alloc_w + 15u) & ~(size_t)15u;
            uint8_t *nrow = (uint8_t *)krealloc(s_row_buf, alloc_w);
            if (nrow) {
                s_row_buf = nrow;
                s_row_cap = alloc_w;
            }
        }

        if (s_x_lut && s_x_lut_cap >= (size_t)dst_w && s_row_buf && s_row_cap >= (size_t)dst_w) {
            if (s_x_lut_dst_w != dst_w || s_x_lut_src_w != src_w) {
                for (int x = 0; x < dst_w; x++) {
                    s_x_lut[x] = (uint32_t)(((uint64_t)(uint32_t)x * (uint64_t)(uint32_t)src_w) / (uint64_t)(uint32_t)dst_w);
                }
                s_x_lut_dst_w = dst_w;
                s_x_lut_src_w = src_w;
            }

            const uint32_t *xlut = s_x_lut;
            uint8_t *row_buf = s_row_buf;
            int prev_sy = -1;
            for (int y = 0; y < dst_h; y++) {
                int sy = (int)(((uint64_t)(uint32_t)y * (uint64_t)(uint32_t)src_h) / (uint64_t)(uint32_t)dst_h);
                if (sy != prev_sy) {
                    const uint8_t *src = src_buf + (size_t)sy * (size_t)src_w;
                    int x = 0;
                    for (; x + 4 <= dst_w; x += 4) {
                        row_buf[x + 0] = src[xlut[x + 0]];
                        row_buf[x + 1] = src[xlut[x + 1]];
                        row_buf[x + 2] = src[xlut[x + 2]];
                        row_buf[x + 3] = src[xlut[x + 3]];
                    }
                    for (; x < dst_w; x++) {
                        row_buf[x] = src[xlut[x]];
                    }
                    prev_sy = sy;
                }
                volatile uint8_t *dst = dst_buf + (size_t)y * (size_t)dst_w;
                if (dst_is_mmio) {
                    vga_mmio_write_row(dst, row_buf, (size_t)dst_w);
                } else {
                    memcpy((void *)dst, row_buf, (size_t)dst_w);
                }
            }
            __sync_lock_release(&s_scale_lock);
            return;
        }
        __sync_lock_release(&s_scale_lock);
    }

    for (int y = 0; y < dst_h; y++) {
        int sy = (int)(((uint64_t)(uint32_t)y * (uint64_t)(uint32_t)src_h) / (uint64_t)(uint32_t)dst_h);
        volatile uint8_t *dst = dst_buf + (size_t)y * (size_t)dst_w;
        const uint8_t *src = src_buf + (size_t)sy * (size_t)src_w;
        for (int x = 0; x < dst_w; x++) {
            dst[x] = src[((uint64_t)(uint32_t)x * (uint64_t)(uint32_t)src_w) / (uint64_t)(uint32_t)dst_w];
        }
    }
}

static void vga_gfx_blit_8bpp_target(volatile uint8_t *dst_fb,
                                     int dst_w,
                                     int dst_h,
                                     const uint8_t *buf,
                                     int source_width,
                                     int source_height,
                                     bool scale_to_display) {
    if (!dst_fb || dst_w <= 0 || dst_h <= 0) return;
    if ((size_t)dst_w > SIZE_MAX / (size_t)dst_h) return;

    size_t total = (size_t)dst_w * (size_t)dst_h;
    if (source_width == dst_w && source_height == dst_h) {
        vga_mmio_write_row(dst_fb, buf, total);
        return;
    }

    if (scale_to_display && source_width > 0 && source_height > 0) {
        vga_scale_8bpp(dst_fb, dst_w, dst_h, buf, source_width, source_height, true);
        return;
    }

    int copy_width = dst_w < source_width ? dst_w : source_width;
    int copy_height = dst_h < source_height ? dst_h : source_height;
    int source_x = (source_width - copy_width) / 2;
    int source_y = (source_height - copy_height) / 2;
    int target_x = (dst_w - copy_width) / 2;
    int target_y = (dst_h - copy_height) / 2;

    for (size_t zi = 0u; zi < total; zi++) dst_fb[zi] = 0u;
    for (int y = 0; y < copy_height; y++) {
        vga_mmio_write_row(dst_fb + (size_t)(target_y + y) * (size_t)dst_w + target_x,
                           buf + (size_t)(source_y + y) * (size_t)source_width + source_x,
                           (size_t)copy_width);
    }
}

bool vga_gfx_get_hw_fb_info_ex(volatile void **out_fb, int *out_w, int *out_h,
                               int *out_bpp, uint32_t *out_pitch_bytes) {
    if (vbe_bga_is_enabled()) {
        int bpp = vbe_bga_get_bpp();
        int w = vbe_bga_get_width();
        int h = vbe_bga_get_height();
        volatile void *fb = (volatile void *)vbe_bga_get_framebuffer();
        if (!fb || w <= 0 || h <= 0 || bpp < 8) return false;
        uint32_t bpp_bytes = (uint32_t)((bpp + 7) / 8);
        if (out_fb) *out_fb = fb;
        if (out_w) *out_w = w;
        if (out_h) *out_h = h;
        if (out_bpp) *out_bpp = bpp;
        if (out_pitch_bytes) *out_pitch_bytes = (uint32_t)w * bpp_bytes;
        return true;
    }
    if (s_vgpu_active && s_vgpu_shadow_fb && s_vgpu_w > 0 && s_vgpu_h > 0) {
        if (out_fb) *out_fb = (volatile void *)s_vgpu_shadow_fb;
        if (out_w) *out_w = s_vgpu_w;
        if (out_h) *out_h = s_vgpu_h;
        if (out_bpp) *out_bpp = 32;
        if (out_pitch_bytes) *out_pitch_bytes = (uint32_t)s_vgpu_w * 4u;
        return true;
    }
    if (s_headless_active && s_headless_fb && s_headless_w > 0 && s_headless_h > 0) {
        if (out_fb) *out_fb = (volatile void *)s_headless_fb;
        if (out_w) *out_w = s_headless_w;
        if (out_h) *out_h = s_headless_h;
        if (out_bpp) *out_bpp = 32;
        if (out_pitch_bytes) *out_pitch_bytes = (uint32_t)s_headless_w * 4u;
        return true;
    }
    if (!vga_is_graphics_mode() || !vga_legacy_hw_present()) return false;
    int w = vga_gfx_get_mode13h_width();
    int h = vga_gfx_get_mode13h_height();
    if (w <= 0 || h <= 0) return false;
    if (out_fb) *out_fb = (volatile void *)(uintptr_t)VGA_VRAM_ADDR;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    if (out_bpp) *out_bpp = 8;
    if (out_pitch_bytes) *out_pitch_bytes = (uint32_t)w;
    return true;
}

bool vga_gfx_get_hw_fb_info(volatile uint8_t **out_fb, int *out_w, int *out_h) {
    volatile void *fb = NULL;
    int bpp = 0;
    if (!vga_gfx_get_hw_fb_info_ex(&fb, out_w, out_h, &bpp, NULL) || bpp != 8) {
        return false;
    }
    if (out_fb) *out_fb = (volatile uint8_t *)fb;
    return true;
}

int vga_gfx_get_active_bpp(void) {
    if (vbe_bga_is_enabled()) return vbe_bga_get_bpp();
    if (s_vgpu_active || s_headless_active) return 32;
    return vga_is_graphics_mode() ? 8 : 0;
}

int vga_gfx_get_requested_bpp(void) {
    return requested_gfx_bpp;
}

bool vga_gfx_set_mode_ex(int width, int height, int bpp) {
    if (width <= 0 || height <= 0) return false;
    if (bpp != 8 && bpp != 15 && bpp != 16 && bpp != 24 && bpp != 32) return false;
    if (!s_gfx_initialized) vga_gfx_init();
    if (process_in_process_context() &&
        (s_user_locked_resolution || wm_session_active() || vga_wm_has_foreign_windows())) {
        int cur_w = 0, cur_h = 0, cur_bpp = vga_gfx_get_active_bpp();
        vga_gfx_get_screen_bounds(&cur_w, &cur_h);
        if (cur_bpp <= 0) cur_bpp = (vbe_bga_is_primary_active() || virtio_gpu_scanout_has_display()) ? requested_gfx_bpp : 8;
        if (width == cur_w && height == cur_h && bpp == cur_bpp) {
            return true;
        }
        return false;
    }
    vga_gfx_lock();
    vga_gfx_clear_res_strs();
    requested_gfx_width = width;
    requested_gfx_height = height;
    requested_gfx_bpp = bpp;
    s_resolution_configured = true;
    bool notify_wm = false;
    bool ok = true;
    if ((vga_is_graphics_mode() || vbe_bga_is_enabled()) && process_is_foreground()) {
        vga_set_mode_13h_hardware();
        ok = vbe_bga_is_enabled() || s_vgpu_active || s_headless_active ||
             (width == vga_gfx_get_mode13h_width() && height == vga_gfx_get_mode13h_height());
        notify_wm = wm_session_active();
    }
    vga_gfx_unlock();
    if (notify_wm) {
        wm_on_resolution_changed();
    }
    return ok;
}

static void vga_gfx_blit_8bpp_rect_target(volatile uint8_t *dst_fb,
                                          int dst_w,
                                          int dst_h,
                                          const uint8_t *buf,
                                          int source_width,
                                          int source_height,
                                          bool scale_to_display,
                                          int src_x,
                                          int src_y,
                                          int src_w,
                                          int src_h) {
    if (!dst_fb || !buf || dst_w <= 0 || dst_h <= 0 ||
        source_width <= 0 || source_height <= 0 ||
        src_w <= 0 || src_h <= 0) {
        return;
    }
    if (src_x < 0) { if (src_w <= -src_x) return; src_w += src_x; src_x = 0; }
    if (src_y < 0) { if (src_h <= -src_y) return; src_h += src_y; src_y = 0; }
    if (src_x >= source_width || src_y >= source_height) return;
    if (src_w > source_width - src_x) src_w = source_width - src_x;
    if (src_h > source_height - src_y) src_h = source_height - src_y;
    if (src_w <= 0 || src_h <= 0) return;

    if (source_width == dst_w && source_height == dst_h) {
        for (int r = 0; r < src_h; r++) {
            int y = src_y + r;
            vga_mmio_write_row(dst_fb + (size_t)y * (size_t)dst_w + (size_t)src_x,
                               buf + (size_t)y * (size_t)source_width + (size_t)src_x,
                               (size_t)src_w);
        }
        return;
    }

    if (!scale_to_display) {
        vga_gfx_blit_8bpp_target(dst_fb, dst_w, dst_h, buf, source_width, source_height, false);
        return;
    }

    uint64_t sx1_64 = (uint64_t)(uint32_t)src_x + (uint64_t)(uint32_t)src_w;
    uint64_t sy1_64 = (uint64_t)(uint32_t)src_y + (uint64_t)(uint32_t)src_h;
    int dx0 = (int)(((uint64_t)(uint32_t)src_x * (uint64_t)(uint32_t)dst_w) / (uint64_t)(uint32_t)source_width);
    int dx1 = (int)((sx1_64 * (uint64_t)(uint32_t)dst_w + (uint64_t)(uint32_t)source_width - 1ULL) / (uint64_t)(uint32_t)source_width);
    int dy0 = (int)(((uint64_t)(uint32_t)src_y * (uint64_t)(uint32_t)dst_h) / (uint64_t)(uint32_t)source_height);
    int dy1 = (int)((sy1_64 * (uint64_t)(uint32_t)dst_h + (uint64_t)(uint32_t)source_height - 1ULL) / (uint64_t)(uint32_t)source_height);
    if (dx0 < 0) dx0 = 0;
    if (dy0 < 0) dy0 = 0;
    if (dx1 > dst_w) dx1 = dst_w;
    if (dy1 > dst_h) dy1 = dst_h;
    int dw_span = dx1 - dx0;
    if (dw_span <= 0 || dy1 <= dy0) return;

    static uint8_t *s_row_scratch = NULL;
    static size_t s_row_scratch_cap = 0u;
    size_t need_bytes = (size_t)dw_span;
    if (need_bytes > s_row_scratch_cap) {
        size_t new_cap = s_row_scratch_cap ? s_row_scratch_cap : 256u;
        while (new_cap < need_bytes) {
            if (new_cap > SIZE_MAX / 2u) { new_cap = need_bytes; break; }
            new_cap *= 2u;
        }
        uint8_t *nb = (uint8_t *)krealloc(s_row_scratch, new_cap);
        if (nb) {
            s_row_scratch = nb;
            s_row_scratch_cap = new_cap;
        }
    }
    for (int y = dy0; y < dy1; y++) {
        int sy = (int)(((uint64_t)(uint32_t)y * (uint64_t)(uint32_t)source_height) / (uint64_t)(uint32_t)dst_h);
        if (sy >= source_height) sy = source_height - 1;
        const uint8_t *srow = buf + (size_t)sy * (size_t)source_width;
        volatile uint8_t *drow = dst_fb + (size_t)y * (size_t)dst_w + (size_t)dx0;
        if (s_row_scratch && need_bytes <= s_row_scratch_cap) {
            for (int i = 0; i < dw_span; i++) {
                int sx = (int)(((uint64_t)(uint32_t)(dx0 + i) * (uint64_t)(uint32_t)source_width) / (uint64_t)(uint32_t)dst_w);
                if (sx >= source_width) sx = source_width - 1;
                s_row_scratch[i] = srow[sx];
            }
            vga_mmio_write_row(drow, s_row_scratch, need_bytes);
        } else {
            for (int i = 0; i < dw_span; i++) {
                int sx = (int)(((uint64_t)(uint32_t)(dx0 + i) * (uint64_t)(uint32_t)source_width) / (uint64_t)(uint32_t)dst_w);
                if (sx >= source_width) sx = source_width - 1;
                drow[i] = srow[sx];
            }
        }
    }
}

static void vga_gfx_blit_8bpp_to_truecolor(volatile void *dst_fb, int dst_w, int dst_h,
                                          int hw_bpp, uint32_t hw_pitch,
                                          const uint8_t *buf, int src_w, int src_h,
                                          bool scale_to_display,
                                          int dx0, int dy0, int dx1, int dy1) {
    const uint32_t *pal = vga_gfx_get_palette_xrgb8888();
    if (!pal) return;
    static uint32_t *s_xrgb_row = NULL;
    static size_t s_xrgb_row_cap = 0u;
    static uint32_t *s_xlut = NULL;
    static size_t s_xlut_cap = 0u;
    static int s_xlut_dw = 0, s_xlut_sw = 0;

    if (!scale_to_display && (src_w != dst_w || src_h != dst_h)) {
        size_t clr_bytes = 0u;
        if (!ipo_size_mul_ok((size_t)dst_h, (size_t)hw_pitch, &clr_bytes)) return;
        volatile uint8_t *zb = (volatile uint8_t *)dst_fb;
        for (size_t zi = 0u; zi < clr_bytes; zi++) zb[zi] = 0u;
        int cw = dst_w < src_w ? dst_w : src_w;
        int ch = dst_h < src_h ? dst_h : src_h;
        if (cw <= 0 || ch <= 0) return;
        if (!kgrow_array((void **)&s_xrgb_row, &s_xrgb_row_cap, (size_t)cw, sizeof(uint32_t), 64u)) return;
        int sx0 = (src_w - cw) / 2, sy0 = (src_h - ch) / 2;
        int tx0 = (dst_w - cw) / 2, ty0 = (dst_h - ch) / 2;
        for (int y = 0; y < ch; y++) {
            const uint8_t *srow = buf + (size_t)(sy0 + y) * (size_t)src_w + sx0;
            volatile uint8_t *drow = (volatile uint8_t *)dst_fb + (size_t)(ty0 + y) * (size_t)hw_pitch;
            for (int x = 0; x < cw; x++) s_xrgb_row[x] = pal[srow[x]];
            vga_write_xrgb_span_to_hw(drow, tx0, s_xrgb_row, cw, hw_bpp);
        }
        return;
    }

    int span_w = dx1 - dx0;
    if (span_w <= 0 || dy1 <= dy0) return;
    if (!kgrow_array((void **)&s_xrgb_row, &s_xrgb_row_cap, (size_t)span_w, sizeof(uint32_t), 64u)) return;

    if (src_w == dst_w && src_h == dst_h) {
        for (int y = dy0; y < dy1; y++) {
            const uint8_t *srow = buf + (size_t)y * (size_t)src_w + dx0;
            volatile uint8_t *drow = (volatile uint8_t *)dst_fb + (size_t)y * (size_t)hw_pitch;
            for (int x = 0; x < span_w; x++) s_xrgb_row[x] = pal[srow[x]];
            vga_write_xrgb_span_to_hw(drow, dx0, s_xrgb_row, span_w, hw_bpp);
        }
        return;
    }

    if (!kgrow_array((void **)&s_xlut, &s_xlut_cap, (size_t)dst_w, sizeof(uint32_t), 64u)) return;
    if (s_xlut_dw != dst_w || s_xlut_sw != src_w) {
        for (int x = 0; x < dst_w; x++) {
            int sx = (int)(((uint64_t)x * (uint64_t)src_w) / (uint64_t)dst_w);
            if (sx >= src_w) sx = src_w - 1;
            s_xlut[x] = (uint32_t)sx;
        }
        s_xlut_dw = dst_w;
        s_xlut_sw = src_w;
    }

    int prev_sy = -1;
    for (int y = dy0; y < dy1; y++) {
        int sy = (int)(((uint64_t)y * (uint64_t)src_h) / (uint64_t)dst_h);
        if (sy >= src_h) sy = src_h - 1;
        volatile uint8_t *drow = (volatile uint8_t *)dst_fb + (size_t)y * (size_t)hw_pitch;
        if (sy != prev_sy) {
            const uint8_t *srow = buf + (size_t)sy * (size_t)src_w;
            for (int i = 0; i < span_w; i++) {
                s_xrgb_row[i] = pal[srow[s_xlut[dx0 + i]]];
            }
            prev_sy = sy;
        }
        vga_write_xrgb_span_to_hw(drow, dx0, s_xrgb_row, span_w, hw_bpp);
    }
}

void vga_gfx_blit_hardware(const uint8_t *buf,
                           bool scale_to_display,
                           int source_width,
                           int source_height) {
    if (!buf) return;
    if (source_width <= 0 || source_height <= 0 ||
        (size_t)source_width > SIZE_MAX / (size_t)source_height) {
        return;
    }
    volatile void *dst_fb = NULL;
    int dst_w = 0, dst_h = 0, hw_bpp = 8;
    uint32_t pitch = 0;
    if (vga_gfx_get_hw_fb_info_ex(&dst_fb, &dst_w, &dst_h, &hw_bpp, &pitch)) {
        vga_gfx_lock();
        if (vga_gfx_get_hw_fb_info_ex(&dst_fb, &dst_w, &dst_h, &hw_bpp, &pitch)) {
            vga_gfx_invalidate_hw_shadow();
            if (hw_bpp == 8) {
                vga_gfx_blit_8bpp_target((volatile uint8_t *)dst_fb, dst_w, dst_h,
                                         buf, source_width, source_height, scale_to_display);
            } else {
                vga_gfx_blit_8bpp_to_truecolor(dst_fb, dst_w, dst_h, hw_bpp, pitch,
                                               buf, source_width, source_height,
                                               scale_to_display, 0, 0, dst_w, dst_h);
                if (s_vgpu_active && dst_fb == (volatile void *)s_vgpu_shadow_fb) {
                    virtio_gpu_scanout_present_xrgb8888(s_vgpu_shadow_fb, dst_w, dst_h, dst_w, 0, 0, dst_w, dst_h);
                }
            }
        }
        vga_gfx_unlock();
    }
}

void vga_gfx_blit_hardware_rect(const uint8_t *buf,
                                bool scale_to_display,
                                int source_width,
                                int source_height,
                                int src_x,
                                int src_y,
                                int src_w,
                                int src_h) {
    if (!buf) return;
    if (source_width <= 0 || source_height <= 0 ||
        (size_t)source_width > SIZE_MAX / (size_t)source_height ||
        src_w <= 0 || src_h <= 0) {
        return;
    }
    volatile void *dst_fb = NULL;
    int dst_w = 0, dst_h = 0, hw_bpp = 8;
    uint32_t pitch = 0;
    if (!vga_gfx_get_hw_fb_info_ex(&dst_fb, &dst_w, &dst_h, &hw_bpp, &pitch)) return;
    vga_gfx_lock();
    if (!vga_gfx_get_hw_fb_info_ex(&dst_fb, &dst_w, &dst_h, &hw_bpp, &pitch)) {
        vga_gfx_unlock();
        return;
    }
    vga_gfx_invalidate_hw_shadow();
    if (hw_bpp == 8) {
        vga_gfx_blit_8bpp_rect_target((volatile uint8_t *)dst_fb, dst_w, dst_h,
                                      buf, source_width, source_height, scale_to_display,
                                      src_x, src_y, src_w, src_h);
        vga_gfx_unlock();
        return;
    }
    if (src_x < 0) { if (src_w <= -src_x) { vga_gfx_unlock(); return; } src_w += src_x; src_x = 0; }
    if (src_y < 0) { if (src_h <= -src_y) { vga_gfx_unlock(); return; } src_h += src_y; src_y = 0; }
    if (src_x >= source_width || src_y >= source_height) { vga_gfx_unlock(); return; }
    if (src_w > source_width - src_x) src_w = source_width - src_x;
    if (src_h > source_height - src_y) src_h = source_height - src_y;
    if (src_w <= 0 || src_h <= 0) {
        vga_gfx_unlock();
        return;
    }

    uint64_t sx1_64 = (uint64_t)(uint32_t)src_x + (uint64_t)(uint32_t)src_w;
    uint64_t sy1_64 = (uint64_t)(uint32_t)src_y + (uint64_t)(uint32_t)src_h;
    int dx0 = (int)(((uint64_t)(uint32_t)src_x * (uint64_t)(uint32_t)dst_w) / (uint64_t)(uint32_t)source_width);
    int dx1 = (int)((sx1_64 * (uint64_t)(uint32_t)dst_w + (uint64_t)(uint32_t)source_width - 1ULL) / (uint64_t)(uint32_t)source_width);
    int dy0 = (int)(((uint64_t)(uint32_t)src_y * (uint64_t)(uint32_t)dst_h) / (uint64_t)(uint32_t)source_height);
    int dy1 = (int)((sy1_64 * (uint64_t)(uint32_t)dst_h + (uint64_t)(uint32_t)source_height - 1ULL) / (uint64_t)(uint32_t)source_height);
    if (dx0 < 0) dx0 = 0;
    if (dy0 < 0) dy0 = 0;
    if (dx1 > dst_w) dx1 = dst_w;
    if (dy1 > dst_h) dy1 = dst_h;
    vga_gfx_blit_8bpp_to_truecolor(dst_fb, dst_w, dst_h, hw_bpp, pitch,
                                   buf, source_width, source_height,
                                   scale_to_display, dx0, dy0, dx1, dy1);
    if (s_vgpu_active && dst_fb == (volatile void *)s_vgpu_shadow_fb && dx1 > dx0 && dy1 > dy0) {
        virtio_gpu_scanout_present_xrgb8888(s_vgpu_shadow_fb, dst_w, dst_h, dst_w,
                                            dx0, dy0, dx1 - dx0, dy1 - dy0);
    }
    vga_gfx_unlock();
}

typedef struct {
    const uint32_t *buf;
    int stride_pixels;
    int dst_w;
    int src_x;
    int src_y;
    int src_w;
    bool use_shadow;
    int *row_dx0;
    int *row_dx1;
} vga_blit_par_ctx_t;

static void vga_blit_diff_strip(uint32_t start, uint32_t end, uint32_t cpu_id, void *raw_ctx) {
    (void)cpu_id;
    vga_blit_par_ctx_t *p = (vga_blit_par_ctx_t *)raw_ctx;
    for (uint32_t r = start; r < end; r++) {
        int y = p->src_y + (int)r;
        const uint32_t *srow = p->buf + (size_t)y * (size_t)p->stride_pixels + p->src_x;
        int dx0 = 0, dx1 = p->src_w - 1;
        if (p->use_shadow && s_hw_shadow_row_ok[y]) {
            uint32_t *shrow = s_hw_shadow32 + (size_t)y * (size_t)p->dst_w + p->src_x;
            if (g_x86_has_sse2) {
                if (!vga_sse2_diff_copy_u32(shrow, srow, p->src_w, &dx0, &dx1)) {
                    p->row_dx0[y] = 1;
                    p->row_dx1[y] = 0;
                    continue;
                }
            } else {
                while (dx0 < p->src_w && srow[dx0] == shrow[dx0]) dx0++;
                if (dx0 >= p->src_w) {
                    p->row_dx0[y] = 1;
                    p->row_dx1[y] = 0;
                    continue;
                }
                while (dx1 > dx0 && srow[dx1] == shrow[dx1]) dx1--;
                memcpy(shrow + dx0, srow + dx0, (size_t)(dx1 - dx0 + 1) * sizeof(uint32_t));
            }
        } else if (p->use_shadow) {
            uint32_t *shrow = s_hw_shadow32 + (size_t)y * (size_t)p->dst_w + p->src_x;
            if (g_x86_has_sse2) {
                vga_sse2_copy_u32(shrow, srow, p->src_w);
            } else {
                memcpy(shrow, srow, (size_t)p->src_w * sizeof(uint32_t));
            }
            if (p->src_x == 0 && p->src_w == p->dst_w) s_hw_shadow_row_ok[y] = 1u;
        }
        p->row_dx0[y] = dx0;
        p->row_dx1[y] = dx1;
    }
}

void vga_gfx_blit_xrgb8888_rect(const uint32_t *buf,
                                int source_width,
                                int source_height,
                                int stride_pixels,
                                bool scale_to_display,
                                int src_x,
                                int src_y,
                                int src_w,
                                int src_h) {
    if (!buf || source_width <= 0 || source_height <= 0 || stride_pixels < source_width ||
        src_w <= 0 || src_h <= 0) {
        return;
    }
    volatile void *dst_fb = NULL;
    int dst_w = 0, dst_h = 0, hw_bpp = 8;
    uint32_t pitch = 0;
    vga_gfx_lock();
    if (!vga_gfx_get_hw_fb_info_ex(&dst_fb, &dst_w, &dst_h, &hw_bpp, &pitch) || hw_bpp == 8) {
        vga_gfx_unlock();
        return;
    }

    if (src_x < 0) { if (src_w <= -src_x) { vga_gfx_unlock(); return; } src_w += src_x; src_x = 0; }
    if (src_y < 0) { if (src_h <= -src_y) { vga_gfx_unlock(); return; } src_h += src_y; src_y = 0; }
    if (src_x >= source_width || src_y >= source_height) { vga_gfx_unlock(); return; }
    if (src_w > source_width - src_x) src_w = source_width - src_x;
    if (src_h > source_height - src_y) src_h = source_height - src_y;
    if (src_w <= 0 || src_h <= 0) {
        vga_gfx_unlock();
        return;
    }

    if (source_width == dst_w && source_height == dst_h) {
        size_t full_px = 0u;
        if (!ipo_size_mul_ok((size_t)dst_w, (size_t)dst_h, &full_px)) {
            vga_gfx_unlock();
            return;
        }
        bool use_shadow = kgrow_array((void **)&s_hw_shadow32, &s_hw_shadow32_cap,
                                      full_px, sizeof(uint32_t), full_px) &&
                          kgrow_array((void **)&s_hw_shadow_row_ok, &s_hw_shadow_row_cap,
                                      (size_t)dst_h, 1u, (size_t)dst_h);
        if (use_shadow && (s_hw_shadow_w != dst_w || s_hw_shadow_h != dst_h ||
                           s_hw_shadow_bpp != hw_bpp || s_hw_shadow_fb != dst_fb)) {
            memset(s_hw_shadow_row_ok, 0, (size_t)dst_h);
            s_hw_shadow_w = dst_w;
            s_hw_shadow_h = dst_h;
            s_hw_shadow_bpp = hw_bpp;
            s_hw_shadow_fb = dst_fb;
        }
        bool is_vgpu_scan = (hw_bpp == 32 && !vbe_bga_is_primary_active() && virtio_gpu_scanout_has_display());
        int ux0 = src_x + src_w, uy0 = src_y + src_h, ux1 = src_x - 1, uy1 = src_y - 1;

        static int *s_par_dx0 = NULL, *s_par_dx1 = NULL;
        static size_t s_par_dx0_cap = 0u, s_par_dx1_cap = 0u;
        bool do_par = ((uint64_t)src_w * (uint64_t)src_h >= 16384ULL && src_h >= 8 &&
                       smp_get_active_cpu_count() > 1u &&
                       kgrow_array((void **)&s_par_dx0, &s_par_dx0_cap, (size_t)dst_h, sizeof(int), 64u) &&
                       kgrow_array((void **)&s_par_dx1, &s_par_dx1_cap, (size_t)dst_h, sizeof(int), 64u));

        if (do_par) {
            vga_blit_par_ctx_t pctx = {
                .buf = buf,
                .stride_pixels = stride_pixels,
                .dst_w = dst_w,
                .src_x = src_x,
                .src_y = src_y,
                .src_w = src_w,
                .use_shadow = use_shadow,
                .row_dx0 = s_par_dx0,
                .row_dx1 = s_par_dx1
            };
            smp_parallel_for((uint32_t)src_h, 4u, vga_blit_diff_strip, &pctx);
            for (int r = 0; r < src_h; r++) {
                int y = src_y + r;
                int dx0 = s_par_dx0[y], dx1 = s_par_dx1[y];
                if (dx1 < dx0) continue;
                int gx0 = src_x + dx0, gx1 = src_x + dx1;
                if (gx0 < ux0) ux0 = gx0;
                if (gx1 > ux1) ux1 = gx1;
                if (y < uy0) uy0 = y;
                if (y > uy1) uy1 = y;
                if (!is_vgpu_scan) {
                    const uint32_t *srow = buf + (size_t)y * (size_t)stride_pixels + src_x;
                    volatile uint8_t *drow = (volatile uint8_t *)dst_fb + (size_t)y * (size_t)pitch;
                    vga_write_xrgb_span_to_hw(drow, gx0, srow + dx0, dx1 - dx0 + 1, hw_bpp);
                }
            }
        } else {
            for (int r = 0; r < src_h; r++) {
                int y = src_y + r;
                const uint32_t *srow = buf + (size_t)y * (size_t)stride_pixels + src_x;
                int dx0 = 0, dx1 = src_w - 1;
                if (use_shadow && s_hw_shadow_row_ok[y]) {
                    uint32_t *shrow = s_hw_shadow32 + (size_t)y * (size_t)dst_w + src_x;
                    if (g_x86_has_sse2) {
                        if (!vga_sse2_diff_copy_u32(shrow, srow, src_w, &dx0, &dx1)) continue;
                    } else {
                        while (dx0 < src_w && srow[dx0] == shrow[dx0]) dx0++;
                        if (dx0 >= src_w) continue;
                        while (dx1 > dx0 && srow[dx1] == shrow[dx1]) dx1--;
                        memcpy(shrow + dx0, srow + dx0, (size_t)(dx1 - dx0 + 1) * sizeof(uint32_t));
                    }
                } else if (use_shadow) {
                    uint32_t *shrow = s_hw_shadow32 + (size_t)y * (size_t)dst_w + src_x;
                    if (g_x86_has_sse2) {
                        vga_sse2_copy_u32(shrow, srow, src_w);
                    } else {
                        memcpy(shrow, srow, (size_t)src_w * sizeof(uint32_t));
                    }
                    if (src_x == 0 && src_w == dst_w) s_hw_shadow_row_ok[y] = 1u;
                }
                int gx0 = src_x + dx0, gx1 = src_x + dx1;
                if (gx0 < ux0) ux0 = gx0;
                if (gx1 > ux1) ux1 = gx1;
                if (y < uy0) uy0 = y;
                if (y > uy1) uy1 = y;
                if (!is_vgpu_scan) {
                    volatile uint8_t *drow = (volatile uint8_t *)dst_fb + (size_t)y * (size_t)pitch;
                    vga_write_xrgb_span_to_hw(drow, gx0, srow + dx0, dx1 - dx0 + 1, hw_bpp);
                }
            }
        }
        if (is_vgpu_scan && ux1 >= ux0 && uy1 >= uy0) {
            if (!virtio_gpu_scanout_present_xrgb8888(buf, source_width, source_height,
                                                     stride_pixels, ux0, uy0,
                                                     ux1 - ux0 + 1, uy1 - uy0 + 1)) {
                /* Failed present: invalidate shadow rows so next frame retries them */
                if (use_shadow) memset(s_hw_shadow_row_ok, 0, (size_t)dst_h);
            }
        }
        vga_gfx_unlock();
        return;
    }

    /* Scaled blit invalidates direct-blit shadow cache */
    if (s_hw_shadow_row_ok && s_hw_shadow_h > 0) {
        memset(s_hw_shadow_row_ok, 0, (size_t)s_hw_shadow_h);
    }

    static uint32_t *s_scale_row = NULL;
    static size_t s_scale_row_cap = 0u;
    int64_t sx1_64 = (int64_t)src_x + (int64_t)src_w;
    int64_t sy1_64 = (int64_t)src_y + (int64_t)src_h;
    int dx0 = scale_to_display ? (int)(((uint64_t)src_x * (uint64_t)dst_w) / (uint64_t)source_width) : 0;
    int dx1 = scale_to_display ? (int)(((uint64_t)sx1_64 * (uint64_t)dst_w + (uint64_t)source_width - 1ULL) / (uint64_t)source_width) : dst_w;
    int dy0 = scale_to_display ? (int)(((uint64_t)src_y * (uint64_t)dst_h) / (uint64_t)source_height) : 0;
    int dy1 = scale_to_display ? (int)(((uint64_t)sy1_64 * (uint64_t)dst_h + (uint64_t)source_height - 1ULL) / (uint64_t)source_height) : dst_h;
    if (dx0 < 0) dx0 = 0;
    if (dy0 < 0) dy0 = 0;
    if (dx1 > dst_w) dx1 = dst_w;
    if (dy1 > dst_h) dy1 = dst_h;
    int span_w = dx1 - dx0;
    if (span_w <= 0 || dy1 <= dy0) {
        vga_gfx_unlock();
        return;
    }
    if (!kgrow_array((void **)&s_scale_row, &s_scale_row_cap, (size_t)span_w, sizeof(uint32_t), 64u)) {
        vga_gfx_unlock();
        return;
    }

    /* Fixed-point 16.16 DDA stepping with 64-bit accumulators prevents overflow at any resolution */
    uint64_t x_step = (dst_w > 0) ? (((uint64_t)source_width << 16) / (uint64_t)dst_w) : 0ULL;
    uint64_t y_step = (dst_h > 0) ? (((uint64_t)source_height << 16) / (uint64_t)dst_h) : 0ULL;
    uint64_t sy_fp = (uint64_t)dy0 * y_step;
    int prev_sy = -1;
    for (int y = dy0; y < dy1; y++, sy_fp += y_step) {
        int sy = (int)(sy_fp >> 16);
        if (sy >= source_height) sy = source_height - 1;
        volatile uint8_t *drow = (volatile uint8_t *)dst_fb + (size_t)y * (size_t)pitch;
        if (sy != prev_sy) {
            const uint32_t *srow = buf + (size_t)sy * (size_t)stride_pixels;
            uint64_t sx_fp = (uint64_t)dx0 * x_step;
            for (int i = 0; i < span_w; i++, sx_fp += x_step) {
                int sx = (int)(sx_fp >> 16);
                if (sx >= source_width) sx = source_width - 1;
                s_scale_row[i] = srow[sx];
            }
            prev_sy = sy;
        }
        vga_write_xrgb_span_to_hw(drow, dx0, s_scale_row, span_w, hw_bpp);
    }
    if (s_vgpu_active && dst_fb == (volatile void *)s_vgpu_shadow_fb && span_w > 0 && dy1 > dy0) {
        virtio_gpu_scanout_present_xrgb8888(s_vgpu_shadow_fb, dst_w, dst_h, dst_w,
                                            dx0, dy0, span_w, dy1 - dy0);
    }
    vga_gfx_unlock();
}

void vga_gfx_blit_xrgb8888_hardware(const uint32_t *buf,
                                    int source_width,
                                    int source_height,
                                    int stride_pixels,
                                    bool scale_to_display) {
    if (!buf || source_width <= 0 || source_height <= 0) return;
    vga_gfx_blit_xrgb8888_rect(buf, source_width, source_height,
                               stride_pixels > 0 ? stride_pixels : source_width,
                               scale_to_display, 0, 0, source_width, source_height);
}

static inline void vga_gfx_yield_if_due(void) {
    static uint32_t s_last_yield_ms = 0u;
    if (!process_is_foreground()) {
        process_yield();
        return;
    }
    if (process_is_batch_active()) {
        uint32_t now = timer_millis();
        uint32_t prev = __atomic_load_n(&s_last_yield_ms, __ATOMIC_RELAXED);
        if ((uint32_t)(now - prev) >= 10u) {
            if (__atomic_compare_exchange_n(&s_last_yield_ms, &prev, now, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                process_yield();
            }
        }
    }
}

static void vga_gfx_present(const uint8_t *buf,
                            bool scale_to_display,
                            int source_width,
                            int source_height) {
    if (!buf) {
        process_yield();
        return;
    }
    if (source_width <= 0 || source_height <= 0 ||
        (size_t)source_width > SIZE_MAX / (size_t)source_height) {
        process_yield();
        return;
    }

    process_t *cur = process_in_process_context() ? process_get_current() : NULL;

    if (cur && process_get_separate_windows() && !cur->is_wm_app) {
        int bw = vbe_bga_is_enabled() ? vbe_bga_get_width()
                 : (s_vgpu_active ? s_vgpu_w : vga_gfx_get_mode13h_width());
        int bh = vbe_bga_is_enabled() ? vbe_bga_get_height()
                 : (s_vgpu_active ? s_vgpu_h : vga_gfx_get_mode13h_height());
        if (bw > 0 && bh > 0 && (size_t)bw <= SIZE_MAX / (size_t)bh) {
            size_t bsz = (size_t)bw * (size_t)bh;
            if (!cur->gfx_vram_backup ||
                cur->gfx_vram_backup_w != bw ||
                cur->gfx_vram_backup_h != bh) {
                uint8_t *nb = (uint8_t *)krealloc(cur->gfx_vram_backup, bsz);
                if (nb) {
                    cur->gfx_vram_backup = nb;
                    cur->gfx_vram_backup_w = bw;
                    cur->gfx_vram_backup_h = bh;
                }
            }
            if (cur->gfx_vram_backup &&
                cur->gfx_vram_backup_w == bw &&
                cur->gfx_vram_backup_h == bh) {
                vga_scale_8bpp(cur->gfx_vram_backup, bw, bh, buf, source_width, source_height, false);
                process_sync_workspace_text_state(cur);
            }
        }
    }
    if (process_in_process_context() && !process_is_foreground()) {
        process_yield();
        return;
    }
    if (wm_session_active()) {
        uint32_t pid = cur ? cur->pid : 0u;
        int wid = cur ? cur->window_id : 0;
        bool is_wm_app = cur ? cur->is_wm_app : false;
        if (!wm_allows_direct_hw_present(pid, wid, is_wm_app)) {
            if (is_wm_app) {
                wm_present_app_window_8bpp(pid, wid, buf, source_width, source_height);
            }
            vga_gfx_yield_if_due();
            return;
        }
        if (scale_to_display) {
            volatile uint8_t *hw_fb = NULL;
            int hw_w = 0, hw_h = 0;
            if (vga_gfx_get_hw_fb_info(&hw_fb, &hw_w, &hw_h) &&
                source_width == hw_w && source_height == hw_h &&
                wm_present_direct_hw_1to1(hw_fb, hw_w, hw_h, buf)) {
                vga_gfx_yield_if_due();
                return;
            }
        }
    }
    vga_gfx_blit_hardware(buf, scale_to_display, source_width, source_height);
    if (wm_session_active()) {
        wm_on_direct_hw_present(buf, scale_to_display, source_width, source_height);
    }
    vga_gfx_yield_if_due();
}

void vga_gfx_flip(const uint8_t *buf) {
    vga_gfx_present(buf, true, VGA_GFX_WIDTH, VGA_GFX_HEIGHT);
}

void vga_gfx_flip_desktop(const uint8_t *buf) {
    vga_gfx_present(buf, true, VGA_GFX_WIDTH, VGA_GFX_HEIGHT);
}

void vga_gfx_flip_scaled_buffer(const uint8_t *buf,
                                int source_width,
                                int source_height) {
    vga_gfx_present(buf, true, source_width, source_height);
}
