#include <vga.h>
#include <vga_gfx.h>
#include <arch/cpu_regs.h>
#include <kernel/smp.h>
#include <driver/vbe_bga.h>
#include <driver/virtio_gpu.h>
#include <ioport.h>
#include <system/timer.h>
#include <system/state.h>
#include <memory/kmalloc.h>
#include <string.h>

static uint16_t s_vga_hw_width = 0;
static uint16_t s_vga_hw_height = 0;
static uint32_t s_vga_hw_vram_addr = 0;
static uint8_t  s_vga_hw_char_width = 0;
static uint8_t  s_vga_hw_char_height = 0;
static uint16_t s_vga_hw_pixel_width = 0;
static uint16_t s_vga_hw_pixel_height = 0;
static bool     s_vga_hw_probed = false;
static bool     s_hw_cursor_disabled = false;
static bool     s_cursor_hw_synced = false;

static uint8_t *s_cursor_glyph_buf = NULL;
static size_t   s_cursor_glyph_cap = 0;

static uint8_t *vga_ensure_cursor_glyph_buf(size_t need_bytes) {
    if (need_bytes == 0u) need_bytes = 1u;
    if (!s_cursor_glyph_buf || need_bytes > s_cursor_glyph_cap) {
        size_t new_cap = (s_cursor_glyph_cap == 0u) ? need_bytes : s_cursor_glyph_cap;
        while (new_cap < need_bytes) {
            if (new_cap > SIZE_MAX / 2u) {
                new_cap = need_bytes;
                break;
            }
            new_cap *= 2u;
        }
        uint8_t *nb = (uint8_t *)krealloc(s_cursor_glyph_buf, new_cap);
        if (!nb) return NULL;
        s_cursor_glyph_buf = nb;
        s_cursor_glyph_cap = new_cap;
    }
    return s_cursor_glyph_buf;
}

static void vga_load_cursor_bar_glyph(void) {
    size_t gw = vga_font_get_glyph_width();
    size_t gh = vga_font_get_glyph_height();
    size_t row_bytes = vga_font_get_glyph_row_bytes();
    size_t total_bytes = vga_font_get_glyph_bytes();
    uint8_t *glyph = vga_ensure_cursor_glyph_buf(total_bytes);
    if (!glyph) return;
    memset(glyph, 0, total_bytes);
    for (size_t row = 0; row < gh; row++) {
        glyph[row * row_bytes] = 0x80u;
    }
    vga_load_font_sized(VGA_CURSOR_GLYPH_SLOT, 1u, gw, gh, glyph);
}

static uint16_t vga_get_crtc_port(void) {
    return (inb(0x3CC) & 0x01u) ? 0x3D4u : 0x3B4u;
}

static void vga_disable_hw_cursor(void) {
    if (s_hw_cursor_disabled) return;
    if (inb(0x3CC) == 0xFFu) return;
    uint16_t crtc_idx = vga_get_crtc_port();
    uint16_t crtc_dat = (uint16_t)(crtc_idx + 1u);
    outb(crtc_idx, 0x0Au);
    uint8_t crtc_val = inb(crtc_dat);
    outb(crtc_dat, crtc_val | 0x20u);
    s_hw_cursor_disabled = true;
}

void vga_probe_text_hardware(void) {
    /* Miscellaneous Output Register (0x3CC): bit 0 selects CRTC address 0x3D4 vs 0x3B4 */
    uint16_t crtc_idx = vga_get_crtc_port();
    uint16_t crtc_dat = (uint16_t)(crtc_idx + 1u);

    /* Graphics Controller register 0x06: Miscellaneous Graphics Register */
    outb(0x3CE, 0x06);
    uint8_t gc6 = inb(0x3CF);

    /* Only sample text-mode geometry while hardware is in alphanumeric mode */
    if (gc6 == 0xFFu || (gc6 & 0x01u) != 0u || vbe_bga_is_enabled() ||
        (!vbe_bga_is_primary_active() && virtio_gpu_scanout_has_display())) {
        if (s_vga_hw_width == 0u) {
            s_vga_hw_width = 80u;
            s_vga_hw_height = 25u;
            s_vga_hw_vram_addr = 0xB8000u;
            s_vga_hw_char_width = 9u;
            s_vga_hw_char_height = 16u;
            s_vga_hw_pixel_width = 720u;
            s_vga_hw_pixel_height = 400u;
            s_vga_hw_probed = true;
        }
        return;
    }

    /* Bits 3..2 (Memory Map Select): 0/1 -> 0xA0000, 2 -> 0xB0000, 3 -> 0xB8000 */
    uint32_t aperture = 0u;
    switch ((gc6 >> 2) & 0x03u) {
        case 0:
        case 1: aperture = 0xA0000u; break;
        case 2: aperture = 0xB0000u; break;
        case 3:
        default: aperture = 0xB8000u; break;
    }

    /* CRTC 0x0C/0x0D: Display Start Address (in character words) */
    outb(crtc_idx, 0x0Cu);
    uint16_t start_hi = inb(crtc_dat);
    outb(crtc_idx, 0x0Du);
    uint16_t start_lo = inb(crtc_dat);
    uint16_t start_cell = (uint16_t)((start_hi << 8) | start_lo);

    /* CRTC 0x01: Horizontal Display End = columns - 1 */
    outb(crtc_idx, 0x01u);
    uint8_t hde = inb(crtc_dat);
    uint16_t cols = (uint16_t)hde + 1u;

    /* Sequencer 0x01: Clocking Mode bit 0 selects 8 (1) vs 9 (0) dots per character */
    outb(0x3C4u, 0x01u);
    uint8_t seq1 = inb(0x3C5u);
    uint32_t char_w = (seq1 & 0x01u) ? 8u : 9u;

    /* CRTC 0x12 (VDE low 8) + 0x07 (Overflow bits 1,6) + 0x09 (Max Scan Line) */
    outb(crtc_idx, 0x12u);
    uint8_t vde_lo = inb(crtc_dat);
    outb(crtc_idx, 0x07u);
    uint8_t ovf = inb(crtc_dat);
    uint32_t vde = (uint32_t)vde_lo
                 | (((uint32_t)ovf & 0x02u) << 7)
                 | (((uint32_t)ovf & 0x40u) << 3);

    outb(crtc_idx, 0x09u);
    uint8_t msl = inb(crtc_dat);
    uint32_t total_scanlines = vde + 1u;
    if (msl & 0x80u) {
        total_scanlines /= 2u;
    }
    uint32_t char_h = (uint32_t)(msl & 0x1Fu) + 1u;
    uint16_t rows = (char_h > 0u) ? (uint16_t)(total_scanlines / char_h) : 0u;
    uint32_t pixel_w = (uint32_t)cols * char_w;
    uint32_t pixel_h = (uint32_t)rows * char_h;

    if (cols >= 40u && rows >= 12u && char_h >= 8u &&
        pixel_w >= 320u && pixel_h >= 200u && aperture != 0u) {
        uint32_t vram_off = (uint32_t)start_cell * 2u;
        uint32_t ap_size = (aperture == 0xA0000u) ? 0x10000u : 0x8000u;
        uint32_t frame_bytes = (uint32_t)cols * (uint32_t)rows * 2u;
        if (vram_off + frame_bytes > ap_size) vram_off = 0u;
        s_vga_hw_width = cols;
        s_vga_hw_height = rows;
        s_vga_hw_vram_addr = aperture + vram_off;
        s_vga_hw_char_width = (uint8_t)char_w;
        s_vga_hw_char_height = (uint8_t)char_h;
        s_vga_hw_pixel_width = (uint16_t)pixel_w;
        s_vga_hw_pixel_height = (uint16_t)pixel_h;
        s_vga_hw_probed = true;
    } else if (s_vga_hw_width == 0u) {
        /* Fallback to standard 80x25 text defaults if CRTC registers are uninitialized */
        s_vga_hw_width = 80u;
        s_vga_hw_height = 25u;
        s_vga_hw_vram_addr = 0xB8000u;
        s_vga_hw_char_width = 9u;
        s_vga_hw_char_height = 16u;
        s_vga_hw_pixel_width = 720u;
        s_vga_hw_pixel_height = 400u;
        s_vga_hw_probed = true;
    }
}

uint16_t vga_get_width(void) {
    if (!s_vga_hw_probed) {
        vga_probe_text_hardware();
    }
    return s_vga_hw_width;
}

uint16_t vga_get_height(void) {
    if (!s_vga_hw_probed) {
        vga_probe_text_hardware();
    }
    return s_vga_hw_height;
}

uint16_t vga_get_pixel_width(void) {
    if (!s_vga_hw_probed) {
        vga_probe_text_hardware();
    }
    if (s_vga_hw_pixel_width > 0u) {
        return s_vga_hw_pixel_width;
    }
    return (uint16_t)(vga_get_width() * (uint16_t)vga_get_char_width());
}

uint16_t vga_get_pixel_height(void) {
    if (!s_vga_hw_probed) {
        vga_probe_text_hardware();
    }
    if (s_vga_hw_pixel_height > 0u) {
        return s_vga_hw_pixel_height;
    }
    return (uint16_t)(vga_get_height() * (uint16_t)vga_get_char_height());
}

volatile uint16_t *vga_get_memory(void) {
    if (!s_vga_hw_probed) {
        vga_probe_text_hardware();
    }
    return (volatile uint16_t *)(uintptr_t)s_vga_hw_vram_addr;
}

uint8_t vga_get_char_width(void) {
    if (!s_vga_hw_probed) {
        vga_probe_text_hardware();
    }
    return s_vga_hw_char_width;
}

uint8_t vga_get_char_height(void) {
    if (!s_vga_hw_probed) {
        vga_probe_text_hardware();
    }
    return s_vga_hw_char_height;
}

void vga_get_text_mode_info(uint16_t *out_w, uint16_t *out_h, uint32_t *out_vram_addr) {
    vga_probe_text_hardware();
    if (out_w) *out_w = s_vga_hw_width;
    if (out_h) *out_h = s_vga_hw_height;
    if (out_vram_addr) *out_vram_addr = s_vga_hw_vram_addr;
}

static uint16_t cursor_hw_offset = 0;
static bool cursor_is_visible = false;
static bool cursor_is_rendered = false;
static uint16_t cursor_rendered_offset = 0;
static uint16_t cursor_saved_vga_entry = 0;
static uint8_t cursor_saved_char = ' ';
static uint32_t cursor_last_blink_ms = 0;
static bool cursor_blink_on = true;
static bool s_cursor_glyph_valid = false;
static uint32_t s_cursor_glyph_cp = 0;
static bool s_cursor_glyph_right = false;
static size_t s_cursor_glyph_w = 0;
static size_t s_cursor_glyph_h = 0;

void vga_invalidate_cursor_glyph_cache(void) {
    s_cursor_glyph_valid = false;
}

static uint16_t vga_cursor_target_cell(uint16_t offset, bool *out_right_edge) {
    uint16_t w = VGA_WIDTH;
    if (w > 0u && (offset % w) != 0u) {
        if (out_right_edge) *out_right_edge = true;
        return (uint16_t)(offset - 1u);
    }
    if (out_right_edge) *out_right_edge = false;
    return offset;
}

static void vga_update_cursor_glyph(uint8_t src_char, bool right_edge) {
    size_t src_w = 0u, src_h = 0u, src_len = 0u;
    const uint8_t *src = (src_char == 0x00 || src_char == ' ' || src_char == VGA_CURSOR_GLYPH_SLOT)
        ? NULL
        : vga_font_get_cached_glyph_ex(src_char, &src_w, &src_h, &src_len);

    size_t gw = (src && src_w > 0u) ? src_w : vga_font_get_glyph_width();
    size_t gh = (src && src_h > 0u) ? src_h : vga_font_get_glyph_height();
    if (s_cursor_glyph_valid &&
        s_cursor_glyph_cp == (uint32_t)src_char &&
        s_cursor_glyph_right == right_edge &&
        s_cursor_glyph_w == gw &&
        s_cursor_glyph_h == gh) {
        return;
    }
    s_cursor_glyph_valid = true;
    s_cursor_glyph_cp = (uint32_t)src_char;
    s_cursor_glyph_right = right_edge;
    s_cursor_glyph_w = gw;
    s_cursor_glyph_h = gh;

    size_t row_bytes = (gw + 7u) / 8u;
    if (row_bytes == 0u) row_bytes = 1u;
    size_t total_bytes = 0u;
    if (!ipo_size_mul_ok(row_bytes, gh, &total_bytes) || total_bytes == 0u) return;

    /* Avoid calling krealloc() under IRQ-off cursor paths; use pre-grown buffer only when already big enough */
    uint8_t *cursor_glyph = (s_cursor_glyph_buf && s_cursor_glyph_cap >= total_bytes)
                            ? s_cursor_glyph_buf : NULL;
    if (!cursor_glyph) return;

    if (src && src_len > 0u) {
        size_t copy_len = (src_len < total_bytes) ? src_len : total_bytes;
        memcpy(cursor_glyph, src, copy_len);
        if (copy_len < total_bytes) {
            memset(cursor_glyph + copy_len, 0, total_bytes - copy_len);
        }
    } else {
        memset(cursor_glyph, 0, total_bytes);
    }

    /* Place the 1px vertical bar in the inter-character gap on the right edge (bit 0)
     * of the preceding cell so the character to the right of the cursor is untouched. */
    uint8_t right_mask = (uint8_t)(0x80u >> ((gw - 1u) & 7u));
    size_t right_byte = (gw - 1u) / 8u;
    for (size_t row = 0; row < gh; row++) {
        if (right_edge) {
            cursor_glyph[row * row_bytes + right_byte] |= right_mask;
        } else {
            cursor_glyph[row * row_bytes] |= 0x80u;
        }
    }
    vga_load_font_sized(VGA_CURSOR_GLYPH_SLOT, 1u, gw, gh, cursor_glyph);
}

static void vga_cursor_erase_locked(void) {
    if (vga_is_graphics_mode()) return;
    if (!cursor_is_rendered) return;
    volatile uint16_t *vga = VGA_MEMORY;
    if (cursor_rendered_offset < VGA_WIDTH * VGA_HEIGHT) {
        if ((vga[cursor_rendered_offset] & 0xFF) == VGA_CURSOR_GLYPH_SLOT) {
            vga[cursor_rendered_offset] = cursor_saved_vga_entry;
        }
    }
    cursor_is_rendered = false;
}

void vga_cursor_erase(void) {
    ipo_reg_t flags = arch_irq_save_regs();
    vga_cursor_erase_locked();
    arch_irq_restore_regs(flags);
}

static void vga_cursor_draw_locked(void) {
    if (vga_is_graphics_mode()) return;
    if (!cursor_is_visible) return;
    if (system_get_state() == SYSTEM_STATE_BOOT) return;
    if (cursor_hw_offset >= VGA_WIDTH * VGA_HEIGHT) return;

    bool right_edge = false;
    uint16_t target_offset = vga_cursor_target_cell(cursor_hw_offset, &right_edge);

    volatile uint16_t *vga = VGA_MEMORY;
    uint16_t cur_entry = vga[target_offset];
    uint8_t ch = cur_entry & 0xFF;
    uint8_t attr = (cur_entry >> 8) & 0xFF;

    if (ch != VGA_CURSOR_GLYPH_SLOT) {
        cursor_saved_vga_entry = cur_entry;
        cursor_saved_char = ch;
    } else if (!cursor_is_rendered || cursor_rendered_offset != target_offset) {
        cursor_saved_char = ' ';
        cursor_saved_vga_entry = ((uint16_t)attr << 8) | ' ';
    }

    uint8_t fg = attr & 0x0F;
    uint8_t bg = (attr >> 4) & 0x0F;
    if (cursor_saved_char == ' ' || cursor_saved_char == 0x00) {
        fg = (bg == VGA_COLOR_LIGHT_GREY) ? VGA_COLOR_WHITE : VGA_COLOR_LIGHT_GREY;
        attr = (bg << 4) | fg;
    } else if (fg == bg) {
        fg = (bg == VGA_COLOR_WHITE) ? VGA_COLOR_BLACK : VGA_COLOR_WHITE;
        attr = (bg << 4) | fg;
    }

    vga_update_cursor_glyph(cursor_saved_char, right_edge);

    vga[target_offset] = ((uint16_t)attr << 8) | VGA_CURSOR_GLYPH_SLOT;
    cursor_rendered_offset = target_offset;
    cursor_is_rendered = true;
}

void vga_set_cursor(uint16_t offset) {
    (void)vga_ensure_cursor_glyph_buf(vga_font_get_glyph_bytes());
    ipo_reg_t flags = arch_irq_save_regs();
    uint16_t max_cells = (uint16_t)(VGA_WIDTH * VGA_HEIGHT);
    if (max_cells > 0 && offset >= max_cells) {
        offset = max_cells - 1u;
    }

    s_cursor_hw_synced = true;
    if (vga_is_graphics_mode()) {
        cursor_hw_offset = offset;
        arch_irq_restore_regs(flags);
        return;
    }

    if (system_get_state() == SYSTEM_STATE_BOOT) {
        cursor_hw_offset = offset;
        vga_disable_hw_cursor();
        arch_irq_restore_regs(flags);
        return;
    }

    if (offset != cursor_hw_offset || !cursor_is_rendered) {
        uint16_t crtc_idx = vga_get_crtc_port();
        uint16_t crtc_dat = (uint16_t)(crtc_idx + 1u);
        outb(crtc_idx, 0x0E);
        outb(crtc_dat, (offset >> 8) & 0xFF);
        outb(crtc_idx, 0x0F);
        outb(crtc_dat, offset & 0xFF);
    }

    vga_disable_hw_cursor();

    if (cursor_is_visible) {
        uint16_t target_offset = vga_cursor_target_cell(offset, NULL);
        if (cursor_is_rendered && cursor_rendered_offset != target_offset) {
            vga_cursor_erase_locked();
        }
        cursor_hw_offset = offset;
        cursor_blink_on = true;
        cursor_last_blink_ms = timer_millis();
        vga_cursor_draw_locked();
    } else {
        cursor_hw_offset = offset;
    }
    arch_irq_restore_regs(flags);
}

void vga_show_cursor(void) {
    (void)vga_ensure_cursor_glyph_buf(vga_font_get_glyph_bytes());
    ipo_reg_t flags = arch_irq_save_regs();
    if (vga_is_graphics_mode()) {
        cursor_is_visible = true;
        arch_irq_restore_regs(flags);
        return;
    }
    s_hw_cursor_disabled = false;
    vga_disable_hw_cursor();

    cursor_is_visible = true;
    cursor_blink_on = true;
    cursor_last_blink_ms = timer_millis();
    vga_cursor_draw_locked();
    arch_irq_restore_regs(flags);
}

void vga_hide_cursor(void) {
    ipo_reg_t flags = arch_irq_save_regs();
    if (vga_is_graphics_mode()) {
        cursor_is_visible = false;
        arch_irq_restore_regs(flags);
        return;
    }
    vga_disable_hw_cursor();

    cursor_is_visible = false;
    vga_cursor_erase_locked();
    s_cursor_glyph_valid = false;
    arch_irq_restore_regs(flags);
}

void vga_cursor_reset(void) {
    /* Pre-allocate cursor glyph scratch buffer outside IRQ-off section */
    (void)vga_ensure_cursor_glyph_buf(vga_font_get_glyph_bytes());
    ipo_reg_t flags = arch_irq_save_regs();
    if (vga_is_graphics_mode()) {
        arch_irq_restore_regs(flags);
        return;
    }
    s_hw_cursor_disabled = false;
    s_cursor_hw_synced = false;
    vga_cursor_erase_locked();

    volatile uint16_t *vga = VGA_MEMORY;
    for (int i = 0; i < VGA_WIDTH * VGA_HEIGHT; i++) {
        if ((vga[i] & 0xFF) == VGA_CURSOR_GLYPH_SLOT) {
            uint8_t attr = (vga[i] >> 8) & 0xFF;
            vga[i] = ((uint16_t)attr << 8) | ' ';
        }
    }

    vga_load_cursor_bar_glyph();

    s_cursor_glyph_valid = false;
    cursor_saved_char = ' ';
    cursor_saved_vga_entry = vga_entry(' ', VGA_COLOR_LIGHT_GREY, VGA_COLOR_BLACK);
    cursor_is_rendered = false;
    cursor_is_visible = false;
    cursor_blink_on = true;
    cursor_last_blink_ms = timer_millis();

    vga_disable_hw_cursor();
    arch_irq_restore_regs(flags);
}

void vga_cursor_blink_tick(void) {
    ipo_reg_t flags = arch_irq_save_regs();
    /* Never touch text-mode VRAM or CRTC registers while in graphics mode */
    if (vga_is_graphics_mode() || !cursor_is_visible) {
        arch_irq_restore_regs(flags);
        return;
    }

    uint32_t now = timer_millis();
    if (now - cursor_last_blink_ms < 500) {
        arch_irq_restore_regs(flags);
        return;
    }
    cursor_last_blink_ms = now;
    cursor_blink_on = !cursor_blink_on;

    if (cursor_blink_on) {
        vga_cursor_draw_locked();
    } else {
        vga_cursor_erase_locked();
    }
    arch_irq_restore_regs(flags);
}

void vga_cursor_reset_blink(void) {
    ipo_reg_t flags = arch_irq_save_regs();
    if (vga_is_graphics_mode() || !cursor_is_visible) {
        arch_irq_restore_regs(flags);
        return;
    }
    cursor_blink_on = true;
    cursor_last_blink_ms = timer_millis();
    vga_cursor_draw_locked();
    arch_irq_restore_regs(flags);
}

void vga_clear(enum vga_color fg, enum vga_color bg, bool show_cursor, int cursor_position) {
    vga_hide_cursor();

    volatile uint16_t* vga = VGA_MEMORY;
    if (fg == bg) {
        fg = VGA_COLOR_LIGHT_GREY;
        bg = VGA_COLOR_BLACK;
    }
    uint16_t blank = vga_entry(' ', fg, bg);

    for (int i = 0; i < VGA_WIDTH * VGA_HEIGHT; i++) {
        vga[i] = blank;
    }

    if (show_cursor) {
        vga_set_cursor(cursor_position < 0 ? 0 : (uint16_t)cursor_position);
        vga_show_cursor();
    }
}

uint16_t vga_get_cursor_position(void) {
    ipo_reg_t flags = arch_irq_save_regs();
    if (vga_is_graphics_mode() || s_cursor_hw_synced) {
        uint16_t ret = cursor_hw_offset;
        arch_irq_restore_regs(flags);
        return ret;
    }
    uint16_t crtc_idx = vga_get_crtc_port();
    uint16_t crtc_dat = (uint16_t)(crtc_idx + 1u);
    outb(crtc_idx, 0x0E);
    uint16_t pos = ((uint16_t)inb(crtc_dat)) << 8;
    outb(crtc_idx, 0x0F);
    pos |= (uint16_t)inb(crtc_dat);
    if (pos < VGA_WIDTH * VGA_HEIGHT) {
        cursor_hw_offset = pos;
    }
    s_cursor_hw_synced = true;
    uint16_t ret = cursor_hw_offset;
    arch_irq_restore_regs(flags);
    return ret;
}

bool vga_is_cursor_visible(void) {
    return cursor_is_visible;
}

uint16_t vga_increment_cursor_position(void) {
    uint16_t cursor = cursor_hw_offset;
    cursor++;
    if (cursor >= VGA_WIDTH * VGA_HEIGHT) {
        cursor = VGA_WIDTH * VGA_HEIGHT - 1;
    }
    vga_set_cursor(cursor);
    return cursor;
}

uint16_t vga_decrement_cursor_position(void) {
    uint16_t cursor = cursor_hw_offset;
    if (cursor > 0) {
        cursor--;
    }
    vga_set_cursor(cursor);
    return cursor;
}

void vga_sanitize_text_vram(void) {
    ipo_reg_t flags = arch_irq_save_regs();
    volatile uint16_t *vga = VGA_MEMORY;
    for (int i = 0; i < VGA_WIDTH * VGA_HEIGHT; i++) {
        uint16_t entry = vga[i];
        uint8_t ch = (uint8_t)(entry & 0xFF);
        uint8_t attr = (uint8_t)(entry >> 8);
        uint8_t fg = attr & 0x0F;
        uint8_t bg_attr = (attr >> 4) & 0x0F;

        if (ch == 0x00) {
            vga[i] = (attr != 0 && fg != bg_attr) ? (((uint16_t)attr << 8) | ' ') : 0x0720;
        } else if (entry == 0xFFFF || attr == 0xFF || fg == bg_attr) {
            vga[i] = 0x0720;
        } else if (ch == VGA_CURSOR_GLYPH_SLOT && (!cursor_is_rendered || i != cursor_rendered_offset)) {
            vga[i] = ((uint16_t)attr << 8) | ' ';
        }
    }
    arch_irq_restore_regs(flags);
}