#include <wm.h>
#include <vga_gfx.h>
#include <driver/vbe_bga.h>
#include <driver/virtio_gpu.h>
#include <driver/color.h>
#include <ipo/gfx.h>
#include <vga.h>
#include <memory/kmalloc.h>
#include <memory/address_space.h>
#include <driver/input/keyboard.h>
#include <driver/input/keymap/keymap.h>
#include <driver/input/keymap/dynamic_keymap.h>
#include <driver/input/mouse.h>
#include <system/timer.h>
#include <system/rtc.h>
#include <system/state.h>
#include <ioport.h>
#include <kernel/terminal.h>
#include <kernel/utf.h>
#include <kernel/input_ext.h>
#include <kernel/smp.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#define WM_FONT_W 6
#define WM_FONT_H 8
#define WM_SMALL_FONT_W 4
#define WM_SMALL_FONT_H 5
#define WM_SMALL_FONT_ADV 5
#define TITLEBAR_H 11
#define TASKBAR_H  20

typedef struct {
    int y;
    int close_x;
    int close_w;
    int scroll_l_x;
    int scroll_w;
    int tabs_x0;
    int tabs_x1;
    int tab_w;
    int tab_stride;
    int max_tabs;
    int scroll_r_x;
    int lang_x;
    int lang_w;
    int clock_x;
    int clock_w;
} wm_taskbar_layout_t;

static int s_wm_logical_w = VGA_GFX_WIDTH;
static int s_wm_logical_h = VGA_GFX_HEIGHT;

static void wm_get_dims(int *out_w, int *out_h) {
    if (out_w) *out_w = (s_wm_logical_w > 0) ? s_wm_logical_w : VGA_GFX_WIDTH;
    if (out_h) *out_h = (s_wm_logical_h > 0) ? s_wm_logical_h : VGA_GFX_HEIGHT;
}

typedef struct wm_retired_fb {
    void                 *ptr;
    struct wm_retired_fb *next;
} wm_retired_fb_t;

static void wm_retire_fb(wm_window_t *win, void *old_fb) {
    /* All framebuf readers execute under wm_lock, so freeing immediately avoids unbounded resize leaks */
    (void)win;
    if (old_fb) kfree(old_fb);
}

static void wm_free_retired_fbs(wm_window_t *win) {
    wm_retired_fb_t *it = (wm_retired_fb_t *)win->retired_fbs;
    while (it) {
        wm_retired_fb_t *nx = it->next;
        if (it->ptr) kfree(it->ptr);
        kfree(it);
        it = nx;
    }
    win->retired_fbs = NULL;
}

static inline int wm_taskbar_y(int sh) { int y = sh - TASKBAR_H; return y > 0 ? y : 0; }
static inline int wm_max_win_w(int sw) { int w = sw - 4; return w > 1 ? w : (sw > 0 ? sw : 1); }
static inline int wm_max_win_h(int sh) { int h = sh - TASKBAR_H - TITLEBAR_H - 4; return h > 1 ? h : (sh > 0 ? sh : 1); }

static char *s_tb_time_text = NULL;
static size_t s_tb_time_len = 0u;
static char *s_tb_date_text = NULL;
static size_t s_tb_date_len = 0u;
static uint32_t s_time_marquee_off = 0u;
static uint32_t s_date_marquee_off = 0u;
static uint32_t s_clock_marquee_last_tick = 0u;
static bool s_tb_time_overflow = false;
static bool s_tb_date_overflow = false;
static bool s_tb_tabs_overflow = false;

#define WM_CLOCK_BOX_W 60

static int wm_calc_taskbar_clock_w(int sw) {
    int cw = WM_CLOCK_BOX_W;
    int max_cw = sw - 160;
    if (max_cw >= 40 && cw > max_cw) cw = max_cw;
    return cw;
}

static int wm_count_visible_windows(void);

static void wm_get_taskbar_layout(int sw, int sh, wm_taskbar_layout_t *out) {
    out->y = wm_taskbar_y(sh);
    out->close_x = 2;
    out->close_w = 40;
    out->scroll_l_x = 44;
    out->scroll_w = 9;
    out->clock_w = wm_calc_taskbar_clock_w(sw);
    out->clock_x = sw - out->clock_w - 2;
    out->lang_w = 85;
    int min_lang_x = 54 + out->scroll_w + 4;
    out->lang_x = out->clock_x - out->lang_w - 2;
    if (out->lang_x < min_lang_x) {
        int shrink = min_lang_x - out->lang_x;
        if (out->lang_w > shrink + 20) {
            out->lang_w -= shrink;
            out->lang_x = min_lang_x;
        } else {
            out->lang_w = 20;
            out->lang_x = (out->clock_x > 22) ? (out->clock_x - 22) : 0;
        }
    }
    out->scroll_r_x = out->lang_x - out->scroll_w - 2;
    if (out->scroll_r_x < out->scroll_l_x + out->scroll_w) {
        out->scroll_r_x = out->scroll_l_x + out->scroll_w;
    }
    out->tabs_x0 = 54;
    out->tabs_x1 = out->scroll_r_x - 2;
    if (out->tabs_x1 < out->tabs_x0) out->tabs_x1 = out->tabs_x0;
    int span = out->tabs_x1 - out->tabs_x0;
    int gap = 3;
    int min_tab_w = 40;
    int fit_max = (span > 0) ? ((span + gap) / (min_tab_w + gap)) : 1;
    if (fit_max < 1) fit_max = 1;
    int vis_count = wm_count_visible_windows();
    if (vis_count <= 0 || span <= 0) {
        out->tab_w = min_tab_w;
        out->tab_stride = min_tab_w + gap;
        out->max_tabs = fit_max;
    } else {
        int slots = (vis_count < fit_max) ? vis_count : fit_max;
        int w = (span - gap * (slots - 1)) / slots;
        if (w < min_tab_w) w = min_tab_w;
        out->tab_w = w;
        out->tab_stride = w + gap;
        out->max_tabs = fit_max;
    }
}

/* Built-in 6x8 bitmap font for printable ASCII 0x20..0x7E */
static const uint8_t *wm_font_data = (const uint8_t *)(
/*sp*/"\x00\x00\x00\x00\x00\x00\x00\x00"
/* ! */"\x20\x20\x20\x20\x00\x20\x00\x00"
/* " */"\x50\x50\x00\x00\x00\x00\x00\x00"
/* # */"\x50\xF8\x50\x50\xF8\x50\x00\x00"
/* $ */"\x20\x78\xA0\x70\x28\xF0\x20\x00"
/* % */"\xC0\xC8\x10\x20\x40\x98\x18\x00"
/* & */"\x40\xA0\xA0\x40\xA8\x90\x68\x00"
/* ' */"\x20\x40\x00\x00\x00\x00\x00\x00"
/* ( */"\x10\x20\x40\x40\x40\x20\x10\x00"
/* ) */"\x40\x20\x10\x10\x10\x20\x40\x00"
/* * */"\x00\x20\xA8\x70\xA8\x20\x00\x00"
/* + */"\x00\x20\x20\xF8\x20\x20\x00\x00"
/* , */"\x00\x00\x00\x00\x00\x20\x40\x00"
/* - */"\x00\x00\x00\xF8\x00\x00\x00\x00"
/* . */"\x00\x00\x00\x00\x00\x60\x60\x00"
/* / */"\x08\x10\x10\x20\x40\x40\x80\x00"
/* 0 */"\x70\x88\x88\x88\x88\x88\x70\x00"
/* 1 */"\x20\x60\x20\x20\x20\x20\x70\x00"
/* 2 */"\x70\x88\x08\x30\x40\x80\xF8\x00"
/* 3 */"\xF8\x08\x10\x30\x08\x88\x70\x00"
/* 4 */"\x10\x30\x50\x90\xF8\x10\x10\x00"
/* 5 */"\xF8\x80\xF0\x08\x08\x88\x70\x00"
/* 6 */"\x38\x40\x80\xF0\x88\x88\x70\x00"
/* 7 */"\xF8\x08\x10\x20\x20\x40\x40\x00"
/* 8 */"\x70\x88\x88\x70\x88\x88\x70\x00"
/* 9 */"\x70\x88\x88\x78\x08\x10\xE0\x00"
/* : */"\x00\x60\x60\x00\x60\x60\x00\x00"
/* ; */"\x00\x20\x00\x20\x20\x40\x00\x00"
/* < */"\x10\x20\x40\x80\x40\x20\x10\x00"
/* = */"\x00\x00\xF8\x00\xF8\x00\x00\x00"
/* > */"\x80\x40\x20\x10\x20\x40\x80\x00"
/* ? */"\x70\x88\x10\x20\x20\x00\x20\x00"
/* @ */"\x70\x88\xA8\xB8\xB0\x80\x70\x00"
/* A */"\x20\x50\x88\x88\xF8\x88\x88\x00"
/* B */"\xF0\x88\x88\xF0\x88\x88\xF0\x00"
/* C */"\x70\x88\x80\x80\x80\x88\x70\x00"
/* D */"\xE0\x90\x88\x88\x88\x90\xE0\x00"
/* E */"\xF8\x80\x80\xF0\x80\x80\xF8\x00"
/* F */"\xF8\x80\x80\xF0\x80\x80\x80\x00"
/* G */"\x70\x88\x80\xB8\x88\x88\x70\x00"
/* H */"\x88\x88\x88\xF8\x88\x88\x88\x00"
/* I */"\x70\x20\x20\x20\x20\x20\x70\x00"
/* J */"\x38\x10\x10\x10\x10\x90\x60\x00"
/* K */"\x88\x90\xA0\xC0\xA0\x90\x88\x00"
/* L */"\x80\x80\x80\x80\x80\x80\xF8\x00"
/* M */"\x88\xD8\xA8\xA8\x88\x88\x88\x00"
/* N */"\x88\xC8\xA8\x98\x88\x88\x88\x00"
/* O */"\x70\x88\x88\x88\x88\x88\x70\x00"
/* P */"\xF0\x88\x88\xF0\x80\x80\x80\x00"
/* Q */"\x70\x88\x88\x88\xA8\x90\x68\x00"
/* R */"\xF0\x88\x88\xF0\xA0\x90\x88\x00"
/* S */"\x70\x88\x80\x70\x08\x88\x70\x00"
/* T */"\xF8\x20\x20\x20\x20\x20\x20\x00"
/* U */"\x88\x88\x88\x88\x88\x88\x70\x00"
/* V */"\x88\x88\x88\x50\x50\x20\x20\x00"
/* W */"\x88\x88\x88\xA8\xA8\xD8\x88\x00"
/* X */"\x88\x88\x50\x20\x50\x88\x88\x00"
/* Y */"\x88\x88\x50\x20\x20\x20\x20\x00"
/* Z */"\xF8\x08\x10\x20\x40\x80\xF8\x00"
/* [ */"\x70\x40\x40\x40\x40\x40\x70\x00"
/* \ */"\x80\x40\x40\x20\x10\x10\x08\x00"
/* ] */"\x70\x10\x10\x10\x10\x10\x70\x00"
/* ^ */"\x20\x50\x88\x00\x00\x00\x00\x00"
/* _ */"\x00\x00\x00\x00\x00\x00\xF8\x00"
/* ` */"\x40\x20\x00\x00\x00\x00\x00\x00"
/* a */"\x00\x00\x70\x08\x78\x88\x78\x00"
/* b */"\x80\x80\xF0\x88\x88\x88\xF0\x00"
/* c */"\x00\x00\x70\x88\x80\x88\x70\x00"
/* d */"\x08\x08\x78\x88\x88\x88\x78\x00"
/* e */"\x00\x00\x70\x88\xF8\x80\x70\x00"
/* f */"\x30\x48\x40\xF0\x40\x40\x40\x00"
/* g */"\x00\x00\x78\x88\x78\x08\x70\x00"
/* h */"\x80\x80\xF0\x88\x88\x88\x88\x00"
/* i */"\x20\x00\x60\x20\x20\x20\x70\x00"
/* j */"\x10\x00\x30\x10\x10\x90\x60\x00"
/* k */"\x80\x80\x90\xA0\xC0\xA0\x90\x00"
/* l */"\x60\x20\x20\x20\x20\x20\x70\x00"
/* m */"\x00\x00\xD8\xA8\xA8\xA8\xA8\x00"
/* n */"\x00\x00\xF0\x88\x88\x88\x88\x00"
/* o */"\x00\x00\x70\x88\x88\x88\x70\x00"
/* p */"\x00\x00\xF0\x88\x88\xF0\x80\x00"
/* q */"\x00\x00\x78\x88\x88\x78\x08\x00"
/* r */"\x00\x00\xB0\xC8\x80\x80\x80\x00"
/* s */"\x00\x00\x78\x80\x70\x08\xF0\x00"
/* t */"\x40\x40\xF0\x40\x40\x48\x30\x00"
/* u */"\x00\x00\x88\x88\x88\x88\x78\x00"
/* v */"\x00\x00\x88\x88\x50\x50\x20\x00"
/* w */"\x00\x00\x88\x88\xA8\xA8\x50\x00"
/* x */"\x00\x00\x88\x50\x20\x50\x88\x00"
/* y */"\x00\x00\x88\x88\x78\x08\x70\x00"
/* z */"\x00\x00\xF8\x10\x20\x40\xF8\x00"
/* { */"\x18\x20\x20\x60\x20\x20\x18\x00"
/* | */"\x20\x20\x20\x00\x20\x20\x20\x00"
/* } */"\xC0\x20\x20\x30\x20\x20\xC0\x00"
/* ~ */"\x48\x90\x00\x00\x00\x00\x00\x00"
);

static void wm_buf_put_pixel(uint8_t *buf, uint16_t bw, uint16_t bh, int x, int y, uint8_t c) {
    if (!buf || x < 0 || y < 0 || x >= (int)bw || y >= (int)bh) return;
    buf[(size_t)y * bw + (size_t)x] = c;
}

static void wm_buf_draw_line(uint8_t *buf, uint16_t bw, uint16_t bh, int x0, int y0, int x1, int y1, uint8_t c) {
    if (!buf) return;
    if (y0 == y1) {
        if (y0 < 0 || y0 >= (int)bh) return;
        int lx0 = (x0 < x1) ? x0 : x1;
        int lx1 = (x0 < x1) ? x1 : x0;
        if (lx1 < 0 || lx0 >= (int)bw) return;
        if (lx0 < 0) lx0 = 0;
        if (lx1 >= (int)bw) lx1 = (int)bw - 1;
        memset(buf + (size_t)y0 * (size_t)bw + (size_t)lx0, c, (size_t)(lx1 - lx0 + 1));
        return;
    }
    if (x0 == x1) {
        if (x0 < 0 || x0 >= (int)bw) return;
        int ly0 = (y0 < y1) ? y0 : y1;
        int ly1 = (y0 < y1) ? y1 : y0;
        if (ly1 < 0 || ly0 >= (int)bh) return;
        if (ly0 < 0) ly0 = 0;
        if (ly1 >= (int)bh) ly1 = (int)bh - 1;
        uint8_t *p = buf + (size_t)ly0 * (size_t)bw + (size_t)x0;
        for (int y = ly0; y <= ly1; y++) {
            *p = c;
            p += (size_t)bw;
        }
        return;
    }
    int dx = (x1 >= x0) ? (x1 - x0) : (x0 - x1);
    int dy = (y1 >= y0) ? (y1 - y0) : (y0 - y1);
    int sx = (x0 < x1) ? 1 : -1;
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx - dy;
    while (1) {
        wm_buf_put_pixel(buf, bw, bh, x0, y0, c);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 > -dy) { err -= dy; x0 += sx; }
        if (e2 < dx)  { err += dx; y0 += sy; }
    }
}

static void wm_buf_fill_rect(uint8_t *buf, uint16_t bw, uint16_t bh, int x, int y, int w, int h, uint8_t c) {
    if (!buf || w <= 0 || h <= 0) return;
    int x1 = x < 0 ? 0 : x;
    int y1 = y < 0 ? 0 : y;
    int64_t x2_64 = (int64_t)x + (int64_t)w;
    int64_t y2_64 = (int64_t)y + (int64_t)h;
    int x2 = (x2_64 > (int64_t)bw) ? (int)bw : (int)x2_64;
    int y2 = (y2_64 > (int64_t)bh) ? (int)bh : (int)y2_64;
    if (x2 <= x1 || y2 <= y1) return;
    for (int cy = y1; cy < y2; cy++) {
        memset(buf + (size_t)cy * bw + (size_t)x1, c, (size_t)(x2 - x1));
    }
}

static void wm_buf_draw_rect(uint8_t *buf, uint16_t bw, uint16_t bh, int x, int y, int w, int h, uint8_t c) {
    if (!buf || w <= 0 || h <= 0) return;
    int x_end = (int)((int64_t)x + (int64_t)w - 1);
    int y_end = (int)((int64_t)y + (int64_t)h - 1);
    wm_buf_draw_line(buf, bw, bh, x, y, x_end, y, c);
    wm_buf_draw_line(buf, bw, bh, x, y_end, x_end, y_end, c);
    wm_buf_draw_line(buf, bw, bh, x, y, x, y_end, c);
    wm_buf_draw_line(buf, bw, bh, x_end, y, x_end, y_end, c);
}

/* Draw a single VGA font slot at 6x8, using the built-in ASCII table for
 * 0x20..0x7E and sampling arbitrary-sized cached VGA glyphs for extended slots. */
static void wm_buf_draw_glyph_impl(uint8_t *buf, uint16_t bw, uint16_t bh,
                                   int x, int y, uint8_t slot,
                                   uint8_t fg, uint8_t bg, bool draw_bg) {
    if (!buf) return;
    bool use_ascii = (slot >= 0x20u && slot <= 0x7Eu);
    size_t gw = WM_FONT_W;
    size_t gh = WM_FONT_H;
    size_t glen = 0u;
    const uint8_t *bmp = use_ascii
        ? (wm_font_data + (size_t)(slot - 0x20u) * WM_FONT_H)
        : vga_font_get_cached_glyph_ex(slot, &gw, &gh, &glen);
    if (!bmp || (!use_ascii && (gw == 0u || gh == 0u))) {
        if (draw_bg) wm_buf_fill_rect(buf, bw, bh, x, y, WM_FONT_W, WM_FONT_H, bg);
        return;
    }

    if (use_ascii) {
        for (int row = 0; row < WM_FONT_H; row++) {
            uint8_t bits = bmp[row];
            for (int col = 0; col < WM_FONT_W; col++) {
                bool set = (bits & (0x80u >> col)) != 0;
                if (set) {
                    wm_buf_put_pixel(buf, bw, bh, x + col, y + row, fg);
                } else if (draw_bg) {
                    wm_buf_put_pixel(buf, bw, bh, x + col, y + row, bg);
                }
            }
        }
        return;
    }

    size_t row_bytes = (gw + 7u) / 8u;
    if (row_bytes == 0u) row_bytes = 1u;
    size_t eff_w = (gw > 1u) ? (gw - 1u) : gw;
    for (int row = 0; row < WM_FONT_H; row++) {
        size_t sy0 = ((size_t)row * gh) / (size_t)WM_FONT_H;
        size_t sy1 = ((size_t)(row + 1) * gh) / (size_t)WM_FONT_H;
        if (sy1 <= sy0) sy1 = sy0 + 1u;
        if (sy1 > gh) sy1 = gh;
        for (int col = 0; col < WM_FONT_W; col++) {
            size_t sx = (gw == 8u && WM_FONT_W == 6)
                ? (size_t)(col + 1)
                : (((size_t)col * eff_w) / (size_t)WM_FONT_W);
            if (sx >= gw) sx = gw - 1u;
            size_t byte_off = sx >> 3;
            uint8_t bit_mask = (uint8_t)(0x80u >> (sx & 7u));
            bool set = false;
            for (size_t sy = sy0; sy < sy1; sy++) {
                size_t idx = sy * row_bytes + byte_off;
                if (idx < glen && (bmp[idx] & bit_mask) != 0u) {
                    set = true;
                    break;
                }
            }
            if (set) {
                wm_buf_put_pixel(buf, bw, bh, x + col, y + row, fg);
            } else if (draw_bg) {
                wm_buf_put_pixel(buf, bw, bh, x + col, y + row, bg);
            }
        }
    }
}

static void wm_buf_draw_char(uint8_t *buf, uint16_t bw, uint16_t bh, int x, int y, char ch, uint8_t c) {
    wm_buf_draw_glyph_impl(buf, bw, bh, x, y, (uint8_t)ch, c, 0, false);
}

static void wm_buf_draw_char_bg(uint8_t *buf, uint16_t bw, uint16_t bh, int x, int y, char ch, uint8_t fg, uint8_t bg) {
    wm_buf_draw_glyph_impl(buf, bw, bh, x, y, (uint8_t)ch, fg, bg, true);
}

static void wm_buf_draw_string_impl(uint8_t *buf, uint16_t bw, uint16_t bh,
                                    int x, int y, const char *str,
                                    uint8_t fg, uint8_t bg, bool draw_bg) {
    if (!str || !buf) return;
    int cx = x;
    size_t len = strlen(str);
    size_t i = 0;
    while (i < len) {
        if (str[i] == '\n') {
            cx = x;
            y += WM_FONT_H;
            i++;
            continue;
        }
        if (str[i] == '\t') {
            int tab_step = WM_FONT_W * 4;
            int rel = cx - x;
            int next_cx = x + ((rel / tab_step) + 1) * tab_step;
            if (draw_bg) {
                wm_buf_fill_rect(buf, bw, bh, cx, y, next_cx - cx, WM_FONT_H, bg);
            }
            cx = next_cx;
            i++;
            continue;
        }
        size_t bytes = 0;
        uint8_t slot = utf8_to_vga_glyph(&str[i], len - i, &bytes);
        if (bytes == 0) {
            i++;
            continue;
        }
        wm_buf_draw_glyph_impl(buf, bw, bh, cx, y, slot, fg, bg, draw_bg);
        cx += WM_FONT_W;
        i += bytes;
    }
}

static void wm_buf_draw_string(uint8_t *buf, uint16_t bw, uint16_t bh, int x, int y, const char *str, uint8_t c) {
    wm_buf_draw_string_impl(buf, bw, bh, x, y, str, c, 0, false);
}

static void wm_buf_draw_string_bg(uint8_t *buf, uint16_t bw, uint16_t bh, int x, int y, const char *str, uint8_t fg, uint8_t bg) {
    wm_buf_draw_string_impl(buf, bw, bh, x, y, str, fg, bg, true);
}

#include <kernel/process.h>

static wm_window_t *wm_head  = NULL;
static wm_window_t *wm_tail  = NULL;
static int          wm_count = 0;
static volatile uint32_t s_wm_owner_cpu = 0xFFFFFFFFu;
static volatile int32_t  s_wm_lock = 0;

static inline void wm_lock(void) {
    for (;;) {
        ipo_reg_t flags = irq_save();
        uint32_t cpu = smp_get_current_cpu_id();
        if (__atomic_load_n(&s_wm_owner_cpu, __ATOMIC_ACQUIRE) == cpu) {
            __atomic_add_fetch(&s_wm_lock, 1, __ATOMIC_RELAXED);
            irq_restore(flags);
            return;
        }
        uint32_t expected = 0xFFFFFFFFu;
        if (__atomic_compare_exchange_n(&s_wm_owner_cpu, &expected, cpu,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&s_wm_lock, 1, __ATOMIC_RELEASE);
            smp_preempt_disable();
            irq_restore(flags);
            return;
        }
        irq_restore(flags);
        arch_cpu_pause();
    }
}

static inline void wm_unlock(void) {
    ipo_reg_t flags = irq_save();
    uint32_t cpu = smp_get_current_cpu_id();
    if (__atomic_load_n(&s_wm_owner_cpu, __ATOMIC_ACQUIRE) == cpu) {
        int32_t depth = __atomic_sub_fetch(&s_wm_lock, 1, __ATOMIC_ACQ_REL);
        if (depth <= 0) {
            __atomic_store_n(&s_wm_lock, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_wm_owner_cpu, 0xFFFFFFFFu, __ATOMIC_RELEASE);
            smp_preempt_enable();
        }
    }
    irq_restore(flags);
}

void wm_ext_lock(void) { wm_lock(); }
void wm_ext_unlock(void) { wm_unlock(); }

bool wm_is_locked(void) {
    return __atomic_load_n(&s_wm_lock, __ATOMIC_ACQUIRE) != 0;
}

bool wm_is_locked_by_current_cpu(void) {
    return __atomic_load_n(&s_wm_lock, __ATOMIC_ACQUIRE) != 0 &&
           __atomic_load_n(&s_wm_owner_cpu, __ATOMIC_ACQUIRE) == smp_get_current_cpu_id();
}

void wm_force_unlock_self(void) {
    ipo_reg_t flags = irq_save();
    uint32_t cpu = smp_get_current_cpu_id();
    if (__atomic_load_n(&s_wm_owner_cpu, __ATOMIC_ACQUIRE) == cpu) {
        bool was_locked = (__atomic_load_n(&s_wm_lock, __ATOMIC_ACQUIRE) > 0);
        __atomic_store_n(&s_wm_lock, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_wm_owner_cpu, 0xFFFFFFFFu, __ATOMIC_RELEASE);
        if (was_locked) {
            smp_preempt_enable();
        }
    }
    irq_restore(flags);
}

void wm_acquire_lock(void) {
    wm_lock();
}

void wm_release_lock(void) {
    wm_unlock();
}

static inline bool wm_trylock(void) {
    ipo_reg_t flags = irq_save();
    uint32_t cpu = smp_get_current_cpu_id();
    if (__atomic_load_n(&s_wm_owner_cpu, __ATOMIC_ACQUIRE) == cpu) {
        __atomic_add_fetch(&s_wm_lock, 1, __ATOMIC_RELAXED);
        irq_restore(flags);
        return true;
    }
    uint32_t expected = 0xFFFFFFFFu;
    if (__atomic_compare_exchange_n(&s_wm_owner_cpu, &expected, cpu,
                                    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&s_wm_lock, 1, __ATOMIC_RELEASE);
        smp_preempt_disable();
        irq_restore(flags);
        return true;
    }
    irq_restore(flags);
    return false;
}

static bool wm_sess_active = false;
static bool wm_prev_left   = false;
static bool wm_prev_right  = false;
static bool wm_prev_middle = false;
static int  s_prev_ev_mx   = -1;
static int  s_prev_ev_my   = -1;
static bool s_close_loop_prev_left = false;
static bool s_ptr_grab_active = false;
static uint32_t s_ptr_grab_pid = 0u;
static volatile bool s_wm_async_close_requested = false;
static volatile uint32_t s_wm_last_service_ms = 0u;
static uint8_t *wm_backbuf = NULL;
static size_t wm_backbuf_cap = 0;

static bool wm_surface_dirty = true;
static bool s_taskbar_dirty = true;
static bool s_marquee_dirty = false;
static int s_last_rendered_sw = 0;
static int s_last_rendered_sh = 0;
static int s_last_cursor_x = -1;
static int s_last_cursor_y = -1;
static bool s_last_cursor_hidden = false;
static bool s_cursor_patch_valid = false;
static int s_cursor_patch_x = 0;
static int s_cursor_patch_y = 0;
static int s_cursor_patch_w = 0;
static int s_cursor_patch_h = 0;
static int s_cursor_w = 11;
static int s_cursor_h = 16;
static uint64_t s_cursor_w_u64 = 11u;
static uint64_t s_cursor_h_u64 = 16u;
static bool s_cursor_virt_active = false;
static char *s_cursor_w_heap = NULL;
static size_t s_cursor_w_cap = 0;
static char *s_cursor_h_heap = NULL;
static size_t s_cursor_h_cap = 0;
static const char *s_cursor_w_str = "11";
static const char *s_cursor_h_str = "16";
static double s_cursor_geom_w = 11.0;
static double s_cursor_geom_h = 16.0;
static uint8_t *s_cursor_dyn_bmp = NULL;
static size_t s_cursor_dyn_cap = 0;
static int s_cursor_dyn_w = 0;
static int s_cursor_dyn_h = 0;
static uint8_t *s_cursor_patch = NULL;
static size_t s_cursor_patch_cap = 0;
static bool s_hw_direct_active = false;
static bool s_hw_patch_valid = false;
static int s_hw_patch_x = 0;
static int s_hw_patch_y = 0;
static int s_hw_patch_w = 0;
static int s_hw_patch_h = 0;
static uint8_t *s_hw_patch = NULL;
static size_t s_hw_patch_cap = 0;
static uint32_t s_last_slow_check_ms = 0;
static uint32_t s_last_clock_check_ms = 0;
static uint32_t s_last_clock_gen = 0;
static char *s_last_lang_name = NULL;
static size_t s_last_lang_cap = 0;
static uint32_t s_last_title_marquee_tick = 0;
static int s_prev_fg_wid = -1;
static bool s_prev_gfx_mode = false;

static uint32_t *s_wm_backbuf32 = NULL;
static size_t    s_wm_backbuf32_cap = 0u;
static int       s_wm_backbuf32_w = 0;
static int       s_wm_backbuf32_h = 0;
static uint32_t *s_cursor_patch32 = NULL;
static size_t    s_cursor_patch32_cap = 0u;
static int       s_cursor_patch32_x = 0;
static int       s_cursor_patch32_y = 0;
static int       s_cursor_patch32_w = 0;
static int       s_cursor_patch32_h = 0;
static bool      s_cursor_patch32_valid = false;
static uint64_t  s_wm_composites = 0u;
static uint64_t  s_wm_dirty_updates = 0u;
static uint64_t  s_wm_pixels_converted = 0u;


static void wm_set_lang_name(const char *src) {
    if (!src) src = "";
    size_t len = strlen(src);
    if (!s_last_lang_name || len + 1u > s_last_lang_cap) {
        size_t ncap = (s_last_lang_cap > 0u) ? s_last_lang_cap : 32u;
        while (ncap < len + 1u) {
            if (ncap > SIZE_MAX / 2u) { ncap = len + 1u; break; }
            ncap *= 2u;
        }
        char *nb = (char *)krealloc(s_last_lang_name, ncap);
        if (!nb) return;
        s_last_lang_name = nb;
        s_last_lang_cap = ncap;
    }
    memcpy(s_last_lang_name, src, len + 1u);
}

static void list_append(wm_window_t *w) {
    w->prev = wm_tail;
    w->next = NULL;
    if (wm_tail) wm_tail->next = w; else wm_head = w;
    wm_tail = w;
    wm_count++;
    wm_surface_dirty = true;
}

void wm_set_logical_size(int lw, int lh) {
    if (lw < 160 || lh < 100) return;
    wm_lock();
    s_wm_logical_w = lw;
    s_wm_logical_h = lh;
    wm_surface_dirty = true;
    wm_unlock();
}

void wm_set_pid_palette_entry(uint32_t pid, uint8_t idx, uint32_t xrgb) {
    if (pid == 0u) return;
    wm_lock();
    const uint32_t *gpal = vga_gfx_get_palette_xrgb8888();
    for (wm_window_t *w = wm_head; w; w = w->next) {
        if (w->owner_pid != pid) continue;
        size_t need_cap = (size_t)idx + 1u;
        if (need_cap < 256u) need_cap = 256u;
        if (!kgrow_array((void **)&w->palette_xrgb, &w->palette_xrgb_cap, need_cap, sizeof(uint32_t), 256u)) {
            continue;
        }
        if (!w->has_custom_palette && gpal) {
            memcpy(w->palette_xrgb, gpal, 256u * sizeof(uint32_t));
        }
        w->palette_xrgb[idx] = xrgb;
        w->has_custom_palette = true;
        w->client8_dirty = true;
        wm_surface_dirty = true;
    }
    wm_unlock();
}

static void list_remove(wm_window_t *w) {
    if (w->prev) w->prev->next = w->next; else wm_head = w->next;
    if (w->next) w->next->prev = w->prev; else wm_tail = w->prev;
    w->prev = w->next = NULL;
    wm_count--;
    wm_surface_dirty = true;
}

static void list_front(wm_window_t *w) {
    if (wm_tail == w) return;
    list_remove(w);
    list_append(w);
}

static uint8_t *wm_get_backbuf(int sw, int sh) {
    if (sw <= 0 || sh <= 0) return NULL;
    size_t need = 0u;
    if (!ipo_size_mul_ok((size_t)sw, (size_t)sh, &need)) return NULL;
    if (!wm_backbuf || wm_backbuf_cap < need) {
        uint8_t *nb = (uint8_t *)kmalloc(need);
        if (!nb) return wm_backbuf;
        if (wm_backbuf) kfree(wm_backbuf);
        wm_backbuf = nb;
        wm_backbuf_cap = need;
    }
    return wm_backbuf;
}

static bool wm_window_is_visible_for_fg(const wm_window_t *w) {
    if (!w) return false;
    if (!process_is_batch_active()) return true;
    if (!process_get_separate_windows()) return true;
    process_t *fg = process_get_displayed_foreground();
    if (!fg) return false;
    if (w->owner_pid != 0) {
        process_t *owner = process_find_by_pid(w->owner_pid);
        int wid = owner ? owner->window_id : w->window_id;
        return (wid == fg->window_id);
    }
    return (w->window_id == fg->window_id);
}

static int wm_count_visible_windows(void) {
    int count = 0;
    for (wm_window_t *w = wm_head; w; w = w->next) {
        if (wm_window_is_visible_for_fg(w)) count++;
    }
    return count;
}

void wm_init(void) {
    wm_lock();
    wm_head = wm_tail = NULL;
    wm_count = 0;
    wm_unlock();
}

wm_window_t *wm_create_window(const wm_window_options_t *opts) {
    if (!opts) return NULL;

    wm_lock();
    process_t *cur_proc = process_get_current();

    int sw = 0, sh = 0;
    wm_get_dims(&sw, &sh);
    int max_ww = wm_max_win_w(sw);
    int max_wh = wm_max_win_h(sh);
    int tb_y = wm_taskbar_y(sh);

    wm_window_t *win = kmalloc(sizeof(wm_window_t));
    if (!win) {
        wm_unlock();
        return NULL;
    }
    memset(win, 0, sizeof(wm_window_t));

    if (opts->fullscreen) {
        win->x=0; win->y=0; win->w=(uint16_t)sw; win->h=(uint16_t)sh; win->fullscreen=true;
        int def_w = (max_ww * 3) / 4;
        int def_h = (max_wh * 3) / 4;
        if (def_w < 80) def_w = max_ww;
        if (def_h < 50) def_h = max_wh;
        win->fullscreen_saved_x = 16;
        win->fullscreen_saved_y = TITLEBAR_H + 8;
        win->fullscreen_saved_w = (uint16_t)def_w;
        win->fullscreen_saved_h = (uint16_t)def_h;
    } else {
        win->w = opts->w>0 ? opts->w : 80;
        win->h = opts->h>0 ? opts->h : 50;
        if ((int)win->w > max_ww) win->w = (uint16_t)max_ww;
        if ((int)win->h > max_wh) win->h = (uint16_t)max_wh;

        int16_t req_x = opts->x;
        int16_t req_y = opts->y;
        int16_t min_y = (opts->decor_style != WM_DECOR_NONE) ? (TITLEBAR_H + 2) : 0;
        int16_t max_x = (int16_t)(sw - 2 - win->w);
        int16_t max_y = (int16_t)(tb_y - 2 - win->h);
        if (max_x < 2) max_x = 2;
        if (max_y < min_y) max_y = min_y;

        if (req_x < 2) req_x = 2;
        if (req_x > max_x) req_x = max_x;
        if (req_y < min_y) req_y = min_y;
        if (req_y > max_y) req_y = max_y;

        win->x = req_x;
        win->y = req_y;
    }

    win->saved_x = win->x;
    win->saved_y = win->y;
    win->saved_w = win->w;
    win->saved_h = win->h;
    win->maximized = false;

    if (opts->title && *opts->title) {
        size_t tl=strlen(opts->title);
        win->title=kmalloc(tl+1);
        if(win->title) memcpy(win->title,opts->title,tl+1);
    }

    win->decor_style  = opts->decor_style;
    win->bg_color     = opts->bg_color;
    win->border_color = opts->border_color ? opts->border_color : 15;
    win->title_bg     = opts->title_bg;
    win->title_fg     = opts->title_fg ? opts->title_fg : 15;
    win->shape_mask   = opts->shape_mask;
    win->mask_w       = opts->mask_w;
    win->mask_h       = opts->mask_h;
    win->user_data    = opts->user_data;
    win->owner_pid    = cur_proc ? cur_proc->pid : 0;
    win->window_id    = cur_proc ? cur_proc->window_id : 0;
    win->event_head   = 0;
    win->event_tail   = 0;
    win->close_requested_ms = 0;

    /* Copy shape mask to kernel heap so it outlives the caller's address space. */
    if (opts->shape_mask && opts->mask_w > 0 && opts->mask_h > 0) {
        size_t msz = (size_t)opts->mask_w * opts->mask_h;
        uint8_t *mask_copy = kmalloc(msz);
        if (mask_copy) {
            memcpy(mask_copy, opts->shape_mask, msz);
            win->shape_mask       = mask_copy;
            win->mask_w           = opts->mask_w;
            win->mask_h           = opts->mask_h;
            win->shape_mask_owned = true;
        } else {
            win->shape_mask       = NULL;
            win->mask_w           = 0;
            win->mask_h           = 0;
            win->shape_mask_owned = false;
        }
    }

    size_t fsz = (size_t)win->w * win->h;
    win->framebuf = kmalloc(fsz);
    if (!win->framebuf) {
        if (win->shape_mask_owned && win->shape_mask) kfree((void *)win->shape_mask);
        if (win->title) kfree(win->title);
        kfree(win);
        wm_unlock();
        return NULL;
    }
    win->framebuf_owned = true;
    win->framebuf_cap   = fsz;
    if (opts->framebuf) {
        memcpy(win->framebuf, opts->framebuf, fsz);
    } else {
        memset(win->framebuf, win->bg_color, fsz);
    }

    if (cur_proc) {
        cur_proc->is_wm_app = true;
        cur_proc->wants_graphics = true;
    }
    list_append(win);

    /* Ensure wm_sess_active and window visibility are established before notifying
     * process scheduler or inspecting workspace focus. */
    if (!wm_sess_active) {
        wm_session_start();
    }
    process_on_wm_window_created(cur_proc);
    if (wm_sess_active && !vga_is_graphics_mode() && process_wm_has_focus()) {
        vga_set_mode_13h_hardware();
        vga_gfx_init_default_palette();
        mouse_set_bounds_from_display();
        wm_invalidate_all();
    }

    wm_unlock();
    return win;
}

enum {
    DRAG_NONE = 0,
    DRAG_MOVE,
    DRAG_RESIZE_BR,
    DRAG_RESIZE_R,
    DRAG_RESIZE_B,
    DRAG_RESIZE_BL,
    DRAG_RESIZE_L
};

static wm_window_t *drag_win = NULL;
static int drag_mode = DRAG_NONE;
static wm_window_t *last_title_click_win = NULL;
static uint32_t last_title_click_time = 0;

static volatile uint32_t s_wm_service_cpu_id = 0xFFFFFFFFu;
static bool s_hw_cursor_active = false;
static uint32_t s_hw_cursor_w = 0u, s_hw_cursor_h = 0u;
static int s_hw_cursor_sw = 0, s_hw_cursor_sh = 0, s_hw_cursor_hw_w = 0, s_hw_cursor_hw_h = 0;

static void wm_free_window(wm_window_t *win) {
    if (!win) return;
    if (drag_win == win) {
        drag_win = NULL;
        drag_mode = DRAG_NONE;
    }
    if (last_title_click_win == win) {
        last_title_click_win = NULL;
    }
    if (win->gpu_res_id != 0u) {
        virtio_gpu_release_window_resource(win->gpu_res_id);
        win->gpu_res_id = 0u;
        win->gpu_ctx_id = 0u;
        win->gpu_res_valid = false;
        win->gpu_dirty = false;
    }
    if (win->framebuf_owned && win->framebuf) kfree(win->framebuf);
    wm_free_retired_fbs(win);
    if (win->surf_xrgb) kfree(win->surf_xrgb);
    if (win->surf_hdr) kfree(win->surf_hdr);
    if (win->shape_mask_owned && win->shape_mask) kfree((void *)win->shape_mask);
    if (win->title) kfree(win->title);
    if (win->event_queue) kfree(win->event_queue);
    if (win->palette_xrgb) kfree(win->palette_xrgb);
    kfree(win);
}

static void wm_push_event(wm_window_t *win, uint32_t type, uint32_t data) {
    if (!win) return;
    if (type == WM_EVENT_MOUSE_MOVE && win->event_queue && win->event_cap > 0u &&
        win->event_head != win->event_tail) {
        size_t last = (win->event_head + win->event_cap - 1u) % win->event_cap;
        if (win->event_queue[last].type == WM_EVENT_MOUSE_MOVE) {
            win->event_queue[last].data = data;
            return;
        }
    }
    if (!win->event_queue || win->event_cap == 0u) {
        size_t init_cap = 16u;
        win->event_queue = (wm_event_t *)kmalloc(init_cap * sizeof(wm_event_t));
        if (!win->event_queue) return;
        win->event_cap = init_cap;
        win->event_head = 0u;
        win->event_tail = 0u;
    }
    size_t next = (win->event_head + 1u) % win->event_cap;
    if (next == win->event_tail) {
        size_t old_cap = win->event_cap;
        size_t new_cap = 0u;
        size_t alloc_bytes = 0u;
        bool grew = false;
        if (ipo_size_mul_ok(old_cap, 2u, &new_cap) &&
            new_cap > old_cap &&
            ipo_size_mul_ok(new_cap, sizeof(wm_event_t), &alloc_bytes)) {
            wm_event_t *new_q = (wm_event_t *)kmalloc(alloc_bytes);
            if (new_q) {
                size_t count = (win->event_head + old_cap - win->event_tail) % old_cap;
                for (size_t i = 0u; i < count; i++) {
                    new_q[i] = win->event_queue[(win->event_tail + i) % old_cap];
                }
                kfree(win->event_queue);
                win->event_queue = new_q;
                win->event_cap = new_cap;
                win->event_tail = 0u;
                win->event_head = count;
                next = (win->event_head + 1u) % win->event_cap;
                grew = true;
            }
        }
        if (!grew) {
            win->event_tail = (win->event_tail + 1u) % win->event_cap;
        }
    }
    win->event_queue[win->event_head].type = type;
    win->event_queue[win->event_head].data = data;
    win->event_head = next;
}

void wm_notify_window_event(wm_window_t *win, uint32_t type, uint32_t data) {
    wm_lock();
    if (wm_is_window_valid(win)) {
        wm_push_event(win, type, data);
    }
    wm_unlock();
}

static bool wm_pump_keyboard_events(void);

bool wm_poll_event(wm_window_t *win, wm_event_t *out) {
    if (!win || !out) return false;
    wm_lock();
    bool ok = false;
    if (!wm_is_window_valid(win)) goto out_unlock;
    process_t *cur = process_in_process_context() ? process_get_current() : NULL;
    if (cur && win->owner_pid != 0u && win->owner_pid != cur->pid) {
        goto out_unlock;
    }
    (void)wm_pump_keyboard_events();
    if (!wm_is_window_valid(win)) {
        goto out_unlock;
    }
    if (win->event_queue && win->event_cap != 0u && win->event_tail != win->event_head) {
        *out = win->event_queue[win->event_tail];
        win->event_tail = (win->event_tail + 1u) % win->event_cap;
        ok = true;
    }
out_unlock:
    wm_unlock();
    return ok;
}

bool wm_is_window_valid(wm_window_t *win) {
    if (!win) return false;
    wm_lock();
    bool found = false;
    for (wm_window_t *w = wm_head; w; w = w->next) {
        if (w == win) { found = true; break; }
    }
    wm_unlock();
    return found;
}

bool wm_window_owned_by_pid(wm_window_t *win, uint32_t pid) {
    if (!win) return false;
    wm_lock();
    bool ok = false;
    for (wm_window_t *w = wm_head; w; w = w->next) {
        if (w == win) {
            ok = (pid == 0u || w->owner_pid == pid);
            break;
        }
    }
    wm_unlock();
    return ok;
}

uint32_t wm_get_service_cpu_id(void) {
    return __atomic_load_n(&s_wm_service_cpu_id, __ATOMIC_ACQUIRE);
}

uint64_t wm_get_composites_count(void) {
    return __atomic_load_n(&s_wm_composites, __ATOMIC_RELAXED);
}

static void wm_handle_window_list_changed(void) {
    if (!wm_sess_active) {
        return;
    }
    if (wm_count == 0 && process_is_batch_active() &&
        process_batch_has_terminal_procs() && !process_get_batch_wm_was_active()) {
        wm_session_stop();
    } else {
        wm_invalidate_all();
    }
}

void wm_destroy_window(wm_window_t *win) {
    if (!win) return;
    wm_lock();
    if (!wm_is_window_valid(win)) {
        wm_unlock();
        return;
    }
    uint32_t owner_pid = win->owner_pid;
    if (s_ptr_grab_active && owner_pid != 0u && s_ptr_grab_pid == owner_pid) {
        s_ptr_grab_active = false;
        s_ptr_grab_pid = 0u;
    }
    list_remove(win);
    wm_free_window(win);

    if (owner_pid != 0 && !wm_has_windows_for_pid(owner_pid)) {
        process_t *owner = process_find_by_pid(owner_pid);
        if (owner) {
            if (owner->is_wm_app) {
                owner->wants_graphics = false;
            }
            if (!process_in_process_context()) {
                owner->is_running = 0;
                owner->completed_and_acknowledged = true;
            }
        }
    }

    wm_handle_window_list_changed();
    wm_unlock();
}

void wm_destroy_windows_for_pid(uint32_t pid) {
    if (pid == 0) return;
    wm_lock();
    if (s_ptr_grab_active && s_ptr_grab_pid == pid) {
        s_ptr_grab_active = false;
        s_ptr_grab_pid = 0u;
    }
    wm_window_t *w = wm_head;
    while (w) {
        wm_window_t *next = w->next;
        if (w->owner_pid == pid) {
            list_remove(w);
            wm_free_window(w);
        }
        w = next;
    }
    process_t *owner = process_find_by_pid(pid);
    if (owner && owner->is_wm_app && !wm_has_windows_for_pid(pid)) {
        owner->wants_graphics = false;
    }
    wm_handle_window_list_changed();
    wm_unlock();
}

static void wm_force_close_window(wm_window_t *win) {
    if (!win || !wm_is_window_valid(win)) return;
    uint32_t owner_pid = win->owner_pid;
    wm_destroy_window(win);
    if (owner_pid != 0u && !wm_has_windows_for_pid(owner_pid)) {
        process_t *owner = process_find_by_pid(owner_pid);
        if (owner) {
            process_mark_dead_nonblocking(owner);
        }
    }
    if (wm_sess_active && wm_count == 0 && process_is_batch_active() &&
        !process_get_batch_wm_was_active() && !process_batch_has_live_work()) {
        wm_session_stop();
    }
}

static void wm_close_window_by_user(wm_window_t *win) {
    if (!win || !wm_is_window_valid(win)) return;
    if (win->owner_pid == 0u || !process_is_alive(win->owner_pid) || win->close_requested_ms != 0u) {
        wm_force_close_window(win);
        return;
    }
    uint32_t now = timer_millis();
    win->close_requested_ms = now ? now : 1u;
    wm_push_event(win, WM_EVENT_CLOSE, 0);
}

int          wm_get_window_count(void) { return __atomic_load_n(&wm_count, __ATOMIC_ACQUIRE); }

int          wm_get_window_count_for_pid(uint32_t pid) {
    if (pid == 0) return 0;
    wm_lock();
    int c = 0;
    for (wm_window_t *w = wm_head; w; w = w->next) {
        if (w->owner_pid == pid) c++;
    }
    wm_unlock();
    return c;
}

bool         wm_has_windows_for_pid(uint32_t pid) {
    if (pid == 0) return false;
    wm_lock();
    bool found = false;
    for (wm_window_t *w = wm_head; w; w = w->next) {
        if (w->owner_pid == pid) { found = true; break; }
    }
    wm_unlock();
    return found;
}

wm_window_t *wm_get_window_list(void)  { return wm_head; }
wm_window_t *wm_get_focused(void) {
    wm_lock();
    wm_window_t *fw = NULL;
    for (wm_window_t *w = wm_tail; w; w = w->prev) {
        if (wm_window_is_visible_for_fg(w) && !w->minimized) {
            fw = w;
            break;
        }
    }
    wm_unlock();
    return fw;
}

void wm_set_focus(wm_window_t *win) {
    if (!win) return;
    wm_lock();
    if (!wm_is_window_valid(win)) {
        wm_unlock();
        return;
    }
    if (process_is_batch_active() && process_get_separate_windows() &&
        !wm_window_is_visible_for_fg(win)) {
        int win_wid = win->window_id;
        if (win->owner_pid != 0u) {
            process_t *owner = process_find_by_pid(win->owner_pid);
            if (owner) win_wid = owner->window_id;
        }
        wm_window_t *old_ws = NULL;
        for (wm_window_t *w = wm_tail; w; w = w->prev) {
            int wid = w->window_id;
            if (w->owner_pid != 0u) {
                process_t *o = process_find_by_pid(w->owner_pid);
                if (o) wid = o->window_id;
            }
            if (wid == win_wid && !w->minimized) {
                old_ws = w;
                break;
            }
        }
        if (old_ws != win) {
            bool prev_dirty = wm_surface_dirty;
            if (old_ws) {
                old_ws->dirty = true;
                wm_push_event(old_ws, WM_EVENT_FOCUS_OUT, 0);
            }
            list_front(win);
            wm_surface_dirty = prev_dirty;
            win->dirty = true;
            wm_push_event(win, WM_EVENT_FOCUS_IN, 0);
        }
        wm_unlock();
        return;
    }
    if (wm_tail != win) {
        wm_window_t *old = wm_tail;
        if (old) {
            old->dirty = true;
            wm_push_event(old, WM_EVENT_FOCUS_OUT, 0);
        }
        list_front(win);
        win->dirty = true;
        wm_push_event(win, WM_EVENT_FOCUS_IN, 0);
    }
    if (win->owner_pid) {
        process_t *owner = process_find_by_pid(win->owner_pid);
        if (owner) {
            process_set_foreground(owner);
        }
    }
    wm_unlock();
}

void wm_focus_window_for_pid(uint32_t pid) {
    if (pid == 0) return;
    wm_lock();
    for (wm_window_t *w = wm_tail; w; w = w->prev) {
        if (w->owner_pid == pid && !w->minimized) {
            wm_set_focus(w);
            wm_unlock();
            return;
        }
    }
    for (wm_window_t *w = wm_tail; w; w = w->prev) {
        if (w->owner_pid == pid) {
            w->minimized = false;
            wm_set_focus(w);
            wm_unlock();
            return;
        }
    }
    for (wm_window_t *w = wm_tail; w; w = w->prev) {
        if (wm_window_is_visible_for_fg(w) && !w->minimized) {
            wm_set_focus(w);
            wm_unlock();
            return;
        }
    }
    wm_unlock();
}
void wm_focus_next(void) {
    wm_lock();
    wm_window_t *cur = wm_get_focused();
    wm_window_t *start = cur ? cur->next : wm_head;
    for (wm_window_t *w = start; w; w = w->next) {
        if (wm_window_is_visible_for_fg(w) && !w->minimized) {
            wm_set_focus(w);
            wm_unlock();
            return;
        }
    }
    for (wm_window_t *w = wm_head; w && w != cur; w = w->next) {
        if (wm_window_is_visible_for_fg(w) && !w->minimized) {
            wm_set_focus(w);
            wm_unlock();
            return;
        }
    }
    wm_unlock();
}
void wm_focus_prev(void) {
    wm_lock();
    wm_window_t *cur = wm_get_focused();
    wm_window_t *start = cur ? cur->prev : wm_tail;
    for (wm_window_t *w = start; w; w = w->prev) {
        if (wm_window_is_visible_for_fg(w) && !w->minimized) {
            wm_set_focus(w);
            wm_unlock();
            return;
        }
    }
    for (wm_window_t *w = wm_tail; w && w != cur; w = w->prev) {
        if (wm_window_is_visible_for_fg(w) && !w->minimized) {
            wm_set_focus(w);
            wm_unlock();
            return;
        }
    }
    wm_unlock();
}

void wm_invalidate(wm_window_t *win) {
    if (!win) return;
    wm_lock();
    if (wm_is_window_valid(win)) {
        if (!win->surf_active && !win->shape_mask && !wm_surface_dirty &&
            vga_gfx_get_active_bpp() >= 15) {
            win->client8_dirty = true;
        } else {
            win->dirty = true;
            wm_surface_dirty = true;
        }
    }
    wm_unlock();
}
void wm_invalidate_all(void) {
    wm_lock();
    wm_surface_dirty = true;
    for (wm_window_t *w = wm_head; w; w = w->next) w->dirty = true;
    wm_unlock();
}

void wm_move(wm_window_t *win, int16_t nx, int16_t ny) {
    if (!win) return;
    wm_lock();
    if (!wm_is_window_valid(win) || win->fullscreen) {
        wm_unlock();
        return;
    }
    int sw = 0, sh = 0;
    wm_get_dims(&sw, &sh);
    int tb_y = wm_taskbar_y(sh);
    /* Keep titlebar reachable on screen */
    if (ny < TITLEBAR_H + 2) ny = TITLEBAR_H + 2;
    if (ny > (int16_t)(tb_y - 16)) ny = (int16_t)(tb_y - 16);
    if (nx < -(int16_t)win->w + 30) nx = -(int16_t)win->w + 30;
    if (nx > (int16_t)(sw - 30)) nx = (int16_t)(sw - 30);
    win->x = nx;
    win->y = ny;
    if (!win->maximized) {
        win->saved_x = nx;
        win->saved_y = ny;
    }
    win->dirty = true;
    uint32_t pos_data = (((uint32_t)(uint16_t)nx) << 16) | (uint32_t)(uint16_t)ny;
    wm_push_event(win, WM_EVENT_MOVE, pos_data);
    wm_unlock();
}

bool wm_resize(wm_window_t *win, uint16_t nw, uint16_t nh) {
    if (!win || nw == 0 || nh == 0) return false;
    wm_lock();
    bool ok = false;
    if (!wm_is_window_valid(win) || win->fullscreen) goto out_unlock;
    int sw = 0, sh = 0;
    wm_get_dims(&sw, &sh);
    int max_ww = wm_max_win_w(sw);
    int max_wh = wm_max_win_h(sh);
    if ((int)nw > max_ww) nw = (uint16_t)max_ww;
    if ((int)nh > max_wh) nh = (uint16_t)max_wh;
    if (win->w == nw && win->h == nh) {
        ok = true;
        goto out_unlock;
    }
    if ((size_t)nw > SIZE_MAX / (size_t)nh) goto out_unlock;

    size_t need = (size_t)nw * (size_t)nh;
    if (win->framebuf_owned) {
        uint8_t *old_fb = win->framebuf;
        if (old_fb && need <= win->framebuf_cap) {
            memset(old_fb, win->bg_color, need);
            win->w = nw;
            win->h = nh;
        } else {
            uint8_t *new_fb = (uint8_t *)kmalloc(need);
            if (!new_fb) goto out_unlock;
            memset(new_fb, win->bg_color, need);
            win->framebuf = new_fb;
            win->framebuf_cap = need;
            win->w = nw;
            win->h = nh;
            if (old_fb) wm_retire_fb(win, old_fb);
        }
    } else {
        /* Reject resize when caller owns the external framebuffer so WM never overruns it */
        goto out_unlock;
    }
    if (win->shape_mask_owned && win->shape_mask) {
        kfree((void *)win->shape_mask);
        win->shape_mask = NULL;
        win->shape_mask_owned = false;
        win->mask_w = 0;
        win->mask_h = 0;
    }
    win->dirty = true;
    wm_surface_dirty = true;
    if (!win->maximized) {
        win->saved_w = nw;
        win->saved_h = nh;
    }
    uint32_t dim_data = ((uint32_t)nw << 16) | (uint32_t)nh;
    wm_push_event(win, WM_EVENT_RESIZE, dim_data);
    ok = true;
out_unlock:
    wm_unlock();
    return ok;
}

void wm_minimize(wm_window_t *win) {
    if (!win) return;
    wm_lock();
    if (!wm_is_window_valid(win)) {
        wm_unlock();
        return;
    }
    win->minimized = true;
    wm_surface_dirty = true;
    for (wm_window_t *w = wm_tail; w; w = w->prev) {
        if (wm_window_is_visible_for_fg(w) && !w->minimized) {
            wm_set_focus(w);
            break;
        }
    }
    wm_unlock();
}

void wm_restore(wm_window_t *win) {
    if (!win) return;
    wm_lock();
    if (wm_is_window_valid(win)) {
        win->minimized = false;
        wm_surface_dirty = true;
        wm_set_focus(win);
    }
    wm_unlock();
}

void wm_toggle_maximize(wm_window_t *win) {
    if (!win) return;
    wm_lock();
    if (!wm_is_window_valid(win) || win->fullscreen) {
        wm_unlock();
        return;
    }
    if (win->maximized) {
        win->maximized = false;
        int16_t rx = win->saved_x >= 2 ? win->saved_x : 2;
        int16_t ry = win->saved_y >= (TITLEBAR_H + 2) ? win->saved_y : (TITLEBAR_H + 2);
        uint16_t rw = win->saved_w > 0 ? win->saved_w : 140;
        uint16_t rh = win->saved_h > 0 ? win->saved_h : 100;
        win->x = rx;
        win->y = ry;
        wm_resize(win, rw, rh);
    } else {
        int sw = 0, sh = 0;
        wm_get_dims(&sw, &sh);
        win->saved_x = win->x;
        win->saved_y = win->y;
        win->saved_w = win->w;
        win->saved_h = win->h;
        win->maximized = true;
        win->x = 2;
        win->y = TITLEBAR_H + 2;
        wm_resize(win, (uint16_t)wm_max_win_w(sw), (uint16_t)wm_max_win_h(sh));
    }
    wm_invalidate_all();
    wm_unlock();
}


void wm_set_title(wm_window_t *win, const char *title) {
    if (!win) return;
    wm_lock();
    if (!wm_is_window_valid(win)) {
        wm_unlock();
        return;
    }
    if (win->title && title && strcmp(win->title, title) == 0) {
        wm_unlock();
        return;
    }
    if (win->title) { kfree(win->title); win->title=NULL; }
    if (title && *title) {
        size_t tl=strlen(title);
        win->title=kmalloc(tl+1);
        if (win->title) memcpy(win->title, title, tl+1);
    }
    if (!wm_surface_dirty && vga_gfx_get_active_bpp() >= 15) {
        s_taskbar_dirty = true;
        s_marquee_dirty = true;
    } else {
        win->dirty = true;
    }
    wm_unlock();
}

void wm_set_shape(wm_window_t *win, const uint8_t *mask, uint16_t mw, uint16_t mh) {
    if (!win) return;
    wm_lock();
    if (!wm_is_window_valid(win)) {
        wm_unlock();
        return;
    }
    uint8_t *mask_copy = NULL;
    if (mask && mw > 0 && mh > 0) {
        size_t mask_size = (size_t)mw * mh;
        mask_copy = kmalloc(mask_size);
        if (!mask_copy) {
            wm_unlock();
            return;
        }
        memcpy(mask_copy, mask, mask_size);
    }
    if (win->shape_mask_owned && win->shape_mask) {
        kfree((void *)win->shape_mask);
    }
    win->shape_mask = mask_copy;
    win->mask_w = mask_copy ? mw : 0;
    win->mask_h = mask_copy ? mh : 0;
    win->shape_mask_owned = mask_copy != NULL;
    win->dirty = true;
    wm_unlock();
}

void wm_set_cursor_visible(wm_window_t *win, bool visible) {
    if (!win) return;
    wm_lock();
    if (wm_is_window_valid(win)) {
        bool hidden = !visible;
        win->cursor_hidden = hidden;
    }
    wm_unlock();
}

bool wm_get_cursor_visible(const wm_window_t *win) {
    if (!win) return true;
    wm_lock();
    bool vis = true;
    for (const wm_window_t *w = wm_head; w; w = w->next) {
        if (w == win) {
            vis = !w->cursor_hidden;
            break;
        }
    }
    wm_unlock();
    return vis;
}

void wm_set_fullscreen(wm_window_t *win, bool enable) {
    if (!win) return;
    wm_lock();
    if (!wm_is_window_valid(win) || win->fullscreen == enable) {
        wm_unlock();
        return;
    }
    if (enable) {
        int sw = 0, sh = 0;
        wm_get_dims(&sw, &sh);
        size_t fsz = (size_t)sw * (size_t)sh;
        uint8_t *old_fb = win->framebuf;
        if (win->framebuf_owned && old_fb && fsz <= win->framebuf_cap) {
            memset(old_fb, win->bg_color, fsz);
        } else {
            uint8_t *new_framebuf = kmalloc(fsz);
            if (!new_framebuf) {
                wm_unlock();
                return;
            }
            memset(new_framebuf, win->bg_color, fsz);
            if (win->framebuf_owned && old_fb) wm_retire_fb(win, old_fb);
            win->framebuf = new_framebuf;
            win->framebuf_owned = true;
            win->framebuf_cap = fsz;
        }
        win->fullscreen_saved_x = win->x;
        win->fullscreen_saved_y = win->y;
        win->fullscreen_saved_w = win->w;
        win->fullscreen_saved_h = win->h;
        win->x = 0;
        win->y = 0;
        win->w = (uint16_t)sw;
        win->h = (uint16_t)sh;
        win->minimized = false;
        win->fullscreen = true;
        wm_set_focus(win);
    } else {
        int sw = 0, sh = 0;
        wm_get_dims(&sw, &sh);
        int max_ww = wm_max_win_w(sw);
        int max_wh = wm_max_win_h(sh);
        uint16_t width = win->fullscreen_saved_w ? win->fullscreen_saved_w : 80;
        uint16_t height = win->fullscreen_saved_h ? win->fullscreen_saved_h : 50;
        if ((int)width > max_ww) width = (uint16_t)max_ww;
        if ((int)height > max_wh) height = (uint16_t)max_wh;
        size_t need = (size_t)width * height;
        uint8_t *old_fb = win->framebuf;
        if (win->framebuf_owned && old_fb && need <= win->framebuf_cap) {
            memset(old_fb, win->bg_color, need);
        } else {
            uint8_t *new_framebuf = kmalloc(need);
            if (!new_framebuf) {
                wm_unlock();
                return;
            }
            memset(new_framebuf, win->bg_color, need);
            if (win->framebuf_owned && old_fb) wm_retire_fb(win, old_fb);
            win->framebuf = new_framebuf;
            win->framebuf_owned = true;
            win->framebuf_cap = need;
        }
        win->x = win->fullscreen_saved_x;
        win->y = win->fullscreen_saved_y;
        win->w = width;
        win->h = height;
        win->fullscreen = false;
        s_hw_direct_active = false;
        s_hw_patch_valid = false;
    }
    win->dirty = true;
    uint32_t dim_data = ((uint32_t)win->w << 16) | (uint32_t)win->h;
    wm_push_event(win, WM_EVENT_RESIZE, dim_data);
    wm_invalidate_all();
    wm_unlock();
}

/* Classic desktop UI palette indices and 3D primitives */

#define WIN_CLR_DESKTOP        3    /* Teal / Cyan */
#define WIN_CLR_FACE           7    /* Light Gray */
#define WIN_CLR_HILIGHT        15   /* White */
#define WIN_CLR_SHADOW         8    /* Dark Gray */
#define WIN_CLR_DKSHADOW       0    /* Black */
#define WIN_CLR_ACTIVE_TITLE   1    /* Dark Blue / Navy */
#define WIN_CLR_ACTIVE_TEXT    15   /* White */
#define WIN_CLR_INACT_TITLE    8    /* Dark Gray */
#define WIN_CLR_INACT_TEXT     7    /* Light Gray */

static void draw_3d_box(uint8_t *bb, int bw, int bh, int x, int y, int w, int h, bool sunken) {
    if (w <= 0 || h <= 0) return;
    uint8_t topleft = sunken ? WIN_CLR_DKSHADOW : WIN_CLR_HILIGHT;
    uint8_t botright = sunken ? WIN_CLR_HILIGHT : WIN_CLR_DKSHADOW;
    wm_buf_fill_rect(bb, bw, bh, x, y, w, h, WIN_CLR_FACE);
    wm_buf_draw_line(bb, bw, bh, x, y, x + w - 1, y, topleft);
    wm_buf_draw_line(bb, bw, bh, x, y, x, y + h - 1, topleft);
    wm_buf_draw_line(bb, bw, bh, x, y + h - 1, x + w - 1, y + h - 1, botright);
    wm_buf_draw_line(bb, bw, bh, x + w - 1, y, x + w - 1, y + h - 1, botright);
}

static bool wm_window_has_close_button(const wm_window_t *win) {
    if (!win || win->decor_style != WM_DECOR_DEFAULT) {
        return false;
    }
    return true;
}

/* Default 11x16 desktop arrow pointer (0=transparent, 1=black outline, 2=white fill).
 * Top-left pixel (row=0, col=0) is strictly on the tip so clicks hit the exact top-left pixel. */
#define WM_CURSOR_DEFAULT_W     11
#define WM_CURSOR_DEFAULT_H     16

static const uint8_t wm_cursor_bmp_default[] = {
    1,0,0,0,0,0,0,0,0,0,0,
    1,1,0,0,0,0,0,0,0,0,0,
    1,2,1,0,0,0,0,0,0,0,0,
    1,2,2,1,0,0,0,0,0,0,0,
    1,2,2,2,1,0,0,0,0,0,0,
    1,2,2,2,2,1,0,0,0,0,0,
    1,2,2,2,2,2,1,0,0,0,0,
    1,2,2,2,2,2,2,1,0,0,0,
    1,2,2,2,2,2,2,2,1,0,0,
    1,2,2,2,2,2,2,2,2,1,0,
    1,2,2,2,2,2,1,1,1,1,1,
    1,2,2,1,2,2,1,0,0,0,0,
    1,2,1,0,1,2,2,1,0,0,0,
    1,1,0,0,1,2,2,1,0,0,0,
    0,0,0,0,0,1,2,2,1,0,0,
    0,0,0,0,0,1,1,1,1,0,0,
};

static const char *wm_cursor_parse_pos_dec(const char *text, size_t *out_len) {
    if (out_len) *out_len = 0u;
    if (!text || !*text) return NULL;
    for (const char *p = text; *p; p++) {
        if (*p < '0' || *p > '9') return NULL;
    }
    while (*text == '0' && text[1] != '\0') text++;
    if (*text == '0') return NULL;
    if (out_len) *out_len = strlen(text);
    return text;
}

static uint64_t wm_cursor_parse_u64_sat(const char *norm_dec) {
    if (!norm_dec) return 0u;
    uint64_t val = 0u;
    for (const char *p = norm_dec; *p; p++) {
        uint64_t d = (uint64_t)(*p - '0');
        if (val > (UINT64_MAX - d) / 10u) return UINT64_MAX;
        val = val * 10u + d;
    }
    return val;
}

static double wm_cursor_scaled_dec_to_double(const char *s, size_t len, size_t shift_digits) {
    size_t eff_len = (len > shift_digits) ? (len - shift_digits) : 0u;
    if (eff_len == 0u) return 1.0;
    if (eff_len > 100u) return 1.0e100;
    double v = 0.0;
    for (size_t i = 0u; i < eff_len; i++) {
        v = v * 10.0 + (double)(s[i] - '0');
    }
    return (v < 1.0) ? 1.0 : v;
}

static bool wm_assign_cursor_dim_str(const char *norm, size_t len,
                                     char **heap_buf, size_t *heap_cap,
                                     const char **active_ptr) {
    size_t need = len + 1u;
    if (!*heap_buf || need > *heap_cap) {
        size_t ncap = (*heap_cap == 0u) ? 16u : *heap_cap;
        while (ncap < need) {
            if (ncap > SIZE_MAX / 2u) {
                ncap = need;
                break;
            }
            ncap *= 2u;
        }
        char *nb = (char *)krealloc(*heap_buf, ncap);
        if (!nb) return false;
        *heap_buf = nb;
        *heap_cap = ncap;
    }
    memcpy(*heap_buf, norm, need);
    *active_ptr = *heap_buf;
    return true;
}

static const uint8_t *wm_get_cursor_bitmap(int *out_w, int *out_h) {
    if (s_cursor_virt_active || s_cursor_w_u64 == 0u || s_cursor_h_u64 == 0u ||
        s_cursor_w_u64 > (uint64_t)0x7FFFFFFFu || s_cursor_h_u64 > (uint64_t)0x7FFFFFFFu) {
        return NULL;
    }
    int w = (int)s_cursor_w_u64;
    int h = (int)s_cursor_h_u64;
    if (w < 1) w = 1;
    if (h < 1) h = 1;

    if (w == WM_CURSOR_DEFAULT_W && h == WM_CURSOR_DEFAULT_H) {
        if (out_w) *out_w = WM_CURSOR_DEFAULT_W;
        if (out_h) *out_h = WM_CURSOR_DEFAULT_H;
        return wm_cursor_bmp_default;
    }

    size_t need = 0u;
    if (!ipo_size_mul_ok((size_t)w, (size_t)h, &need) || need == 0u) {
        return NULL;
    }
    if (!kgrow_array((void **)&s_cursor_dyn_bmp, &s_cursor_dyn_cap, need, sizeof(uint8_t), need)) {
        return NULL;
    }

    if (s_cursor_dyn_w != w || s_cursor_dyn_h != h) {
        memset(s_cursor_dyn_bmp, 0, need);

        if (w == 1 && h == 1) {
            s_cursor_dyn_bmp[0] = 1u;
        } else {
            int wing_y = (h <= 2) ? (h - 1) : ((h * 62 + 50) / 100);
            if (wing_y < 1) wing_y = (h > 1) ? 1 : 0;
            if (wing_y >= h) wing_y = h - 1;
            if (h >= 7 && wing_y > h - 3) wing_y = h - 3;

            int corner_y = (h * 81 + 50) / 100;
            if (corner_y < wing_y) corner_y = wing_y;
            if (corner_y >= h) corner_y = h - 1;

            int notch_x = (w * 56 + 50) / 100;
            if (notch_x < 1) notch_x = (w > 1) ? 1 : 0;
            if (notch_x >= w) notch_x = w - 1;

            /* Pass 1: silhouette fill = 2 (head + optional lower-left barb + tail stem) */
            for (int y = 0; y <= wing_y; y++) {
                int rx = (wing_y > 0) ? ((y * (w - 1) + wing_y / 2) / wing_y) : (w - 1);
                if (rx >= w) rx = w - 1;
                for (int x = 0; x <= rx; x++) {
                    s_cursor_dyn_bmp[(size_t)y * (size_t)w + (size_t)x] = 2u;
                }
            }
            if (w >= 4 && h >= 5) {
                int barb_den = corner_y - wing_y;
                for (int y = wing_y + 1; y <= corner_y; y++) {
                    int rx = (barb_den > 0) ? ((notch_x * (corner_y - y) + barb_den / 2) / barb_den) : 0;
                    if (rx >= w) rx = w - 1;
                    for (int x = 0; x <= rx; x++) {
                        s_cursor_dyn_bmp[(size_t)y * (size_t)w + (size_t)x] = 2u;
                    }
                }
                int stem_w = (w * 28 + 50) / 100;
                if (stem_w < 3) stem_w = (w >= 3) ? 3 : w;
                if (stem_w > w) stem_w = w;

                int stem_x0 = (w * 34 + 50) / 100;
                if (stem_x0 < 1) stem_x0 = 1;

                int tail_x0 = stem_x0 + (w * 18 + 50) / 100;
                if (tail_x0 + stem_w > w) tail_x0 = w - stem_w;
                if (tail_x0 < 1 && w > stem_w) tail_x0 = 1;
                if (tail_x0 < 0) tail_x0 = 0;

                int tail_den = (h - 1 - wing_y > 0) ? (h - 1 - wing_y) : 1;
                for (int y = wing_y; y < h; y++) {
                    int lx = stem_x0 + ((tail_x0 - stem_x0) * (y - wing_y) + tail_den / 2) / tail_den;
                    int rx = lx + stem_w - 1;
                    if (lx < 0) lx = 0;
                    if (rx >= w) rx = w - 1;
                    for (int x = lx; x <= rx; x++) {
                        s_cursor_dyn_bmp[(size_t)y * (size_t)w + (size_t)x] = 2u;
                    }
                }
            } else {
                for (int y = wing_y + 1; y < h; y++) {
                    s_cursor_dyn_bmp[(size_t)y * (size_t)w] = 2u;
                }
            }

            /* Pass 2: convert 4-connected silhouette boundary pixels to 1px crisp black outline */
            for (int y = 0; y < h; y++) {
                for (int x = 0; x < w; x++) {
                    if (s_cursor_dyn_bmp[(size_t)y * (size_t)w + (size_t)x] == 0u) continue;
                    bool edge = (x == 0 || y == 0 || x == w - 1 || y == h - 1);
                    if (!edge) {
                        if (s_cursor_dyn_bmp[(size_t)(y - 1) * (size_t)w + (size_t)x] == 0u ||
                            s_cursor_dyn_bmp[(size_t)(y + 1) * (size_t)w + (size_t)x] == 0u ||
                            s_cursor_dyn_bmp[(size_t)y * (size_t)w + (size_t)(x - 1)] == 0u ||
                            s_cursor_dyn_bmp[(size_t)y * (size_t)w + (size_t)(x + 1)] == 0u) {
                            edge = true;
                        }
                    }
                    if (edge) {
                        s_cursor_dyn_bmp[(size_t)y * (size_t)w + (size_t)x] = 1u;
                    }
                }
            }
            s_cursor_dyn_bmp[0] = 1u;
        }

        s_cursor_dyn_w = w;
        s_cursor_dyn_h = h;
    }

    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return s_cursor_dyn_bmp;
}

static inline int32_t wm_dbl_clamp_px(double v) {
    if (!(v > 0.0)) return 0;
    if (v >= 1000000.0) return 1000000;
    return (int32_t)v;
}

typedef struct {
    double w, h;
    double wing_y, corner_y, notch_x;
    double stem_w, stem_x0, tail_x0;
    double inv_wing_y, inv_barb_den, inv_tail_den;
    bool has_stem;
} wm_cursor_large_params_t;

typedef struct {
    int n;
    size_t cap;
    int32_t *l;
    int32_t *r;
} wm_cursor_spans_t;

static void wm_cursor_spans_push(wm_cursor_spans_t *sp, int32_t l_val, int32_t r_val) {
    if (!sp) return;
    size_t need = (size_t)sp->n + 1u;
    if (need > sp->cap) {
        size_t lcap = sp->cap, rcap = sp->cap;
        if (!kgrow_array((void **)&sp->l, &lcap, need, sizeof(int32_t), 2u) ||
            !kgrow_array((void **)&sp->r, &rcap, need, sizeof(int32_t), 2u)) {
            return;
        }
        sp->cap = (lcap < rcap) ? lcap : rcap;
    }
    sp->l[sp->n] = l_val;
    sp->r[sp->n] = r_val;
    sp->n++;
}

static void wm_cursor_spans_free(wm_cursor_spans_t *sp) {
    if (!sp) return;
    if (sp->l) kfree(sp->l);
    if (sp->r) kfree(sp->r);
    memset(sp, 0, sizeof(*sp));
}

static void wm_cursor_large_init_params(wm_cursor_large_params_t *p) {
    double w = s_cursor_geom_w;
    double h = s_cursor_geom_h;
    p->w = w;
    p->h = h;
    double wing_y = (double)wm_dbl_clamp_px(h * 0.62 + 0.5);
    if (wing_y < 1.0) wing_y = (h > 1.0) ? 1.0 : 0.0;
    if (wing_y >= h) wing_y = h - 1.0;
    /* Keep true large wing_y if h > 1000000 so slope stays accurate for giant vertical cursors. */
    if (h >= 1000000.0) wing_y = h * 0.62;
    p->wing_y = wing_y;

    double corner_y = (h >= 1000000.0) ? (h * 0.81) : (double)wm_dbl_clamp_px(h * 0.81 + 0.5);
    if (corner_y < wing_y) corner_y = wing_y;
    if (corner_y >= h) corner_y = h - 1.0;
    p->corner_y = corner_y;

    double notch_x = (w >= 1000000.0) ? (w * 0.56) : (double)wm_dbl_clamp_px(w * 0.56 + 0.5);
    if (notch_x < 1.0) notch_x = (w > 1.0) ? 1.0 : 0.0;
    if (notch_x >= w) notch_x = w - 1.0;
    p->notch_x = notch_x;

    p->inv_wing_y = (wing_y > 0.0) ? (1.0 / wing_y) : 0.0;
    double barb_den = corner_y - wing_y;
    p->inv_barb_den = (barb_den > 0.0) ? (1.0 / barb_den) : 0.0;

    p->has_stem = (w >= 4.0 && h >= 5.0);
    if (p->has_stem) {
        double stem_w = (w >= 1000000.0) ? (w * 0.28) : (double)wm_dbl_clamp_px(w * 0.28 + 0.5);
        if (stem_w < 3.0) stem_w = (w >= 3.0) ? 3.0 : w;
        if (stem_w > w) stem_w = w;
        p->stem_w = stem_w;

        double stem_x0 = (w >= 1000000.0) ? (w * 0.34) : (double)wm_dbl_clamp_px(w * 0.34 + 0.5);
        if (stem_x0 < 1.0) stem_x0 = 1.0;
        p->stem_x0 = stem_x0;

        double tail_x0 = stem_x0 + ((w >= 1000000.0) ? (w * 0.18) : (double)wm_dbl_clamp_px(w * 0.18 + 0.5));
        if (tail_x0 + stem_w > w) tail_x0 = w - stem_w;
        if (tail_x0 < 1.0 && w > stem_w) tail_x0 = 1.0;
        if (tail_x0 < 0.0) tail_x0 = 0.0;
        p->tail_x0 = tail_x0;

        double tail_den = h - 1.0 - wing_y;
        p->inv_tail_den = (tail_den > 0.0) ? (1.0 / tail_den) : 0.0;
    } else {
        p->stem_w = p->stem_x0 = p->tail_x0 = p->inv_tail_den = 0.0;
    }
}

static void wm_cursor_large_row_spans(int row, const wm_cursor_large_params_t *p,
                                      wm_cursor_spans_t *out) {
    out->n = 0;
    if (row < 0 || (uint64_t)row >= s_cursor_h_u64) return;
    double dy = (double)row;
    int32_t cw_cap = (s_cursor_w_u64 > 1000000u) ? 1000000 : (int32_t)s_cursor_w_u64;

    bool has_a = false;
    int32_t la = 0, ra = -1;
    if (dy <= p->wing_y) {
        has_a = true;
        ra = (p->inv_wing_y > 0.0)
                 ? wm_dbl_clamp_px((dy * (p->w - 1.0) + p->wing_y * 0.5) * p->inv_wing_y)
                 : (cw_cap - 1);
        if (ra >= cw_cap) ra = cw_cap - 1;
    } else if (p->has_stem && dy <= p->corner_y) {
        has_a = true;
        ra = (p->inv_barb_den > 0.0)
                 ? wm_dbl_clamp_px((p->notch_x * (p->corner_y - dy) + (p->corner_y - p->wing_y) * 0.5) * p->inv_barb_den)
                 : 0;
        if (ra >= cw_cap) ra = cw_cap - 1;
    }

    bool has_b = false;
    int32_t lb = 0, rb = -1;
    if (p->has_stem && dy >= p->wing_y) {
        has_b = true;
        double slope_part = (p->inv_tail_den > 0.0)
                                ? (((p->tail_x0 - p->stem_x0) * (dy - p->wing_y) + (p->h - 1.0 - p->wing_y) * 0.5) * p->inv_tail_den)
                                : 0.0;
        lb = wm_dbl_clamp_px(p->stem_x0 + slope_part);
        rb = wm_dbl_clamp_px(p->stem_x0 + slope_part + p->stem_w - 1.0);
        if (rb >= cw_cap) rb = cw_cap - 1;
        if (lb > rb) has_b = false;
    } else if (!p->has_stem && dy > p->wing_y) {
        has_b = true;
        lb = 0;
        rb = 0;
    }

    if (has_a && has_b) {
        if (lb <= ra + 1) {
            wm_cursor_spans_push(out, (la < lb) ? la : lb, (ra > rb) ? ra : rb);
        } else {
            wm_cursor_spans_push(out, la, ra);
            wm_cursor_spans_push(out, lb, rb);
        }
    } else if (has_a) {
        wm_cursor_spans_push(out, la, ra);
    } else if (has_b) {
        wm_cursor_spans_push(out, lb, rb);
    }
}

static inline bool wm_spans_contain(const wm_cursor_spans_t *sp, int32_t col) {
    for (int i = 0; i < sp->n; i++) {
        if (col >= sp->l[i] && col <= sp->r[i]) return true;
    }
    return false;
}

static inline uint8_t wm_cursor_sample_from_spans(int col, int row,
                                                  const wm_cursor_spans_t *prev,
                                                  const wm_cursor_spans_t *cur,
                                                  const wm_cursor_spans_t *next) {
    if (!wm_spans_contain(cur, col)) return 0u;
    if (col == 0 || row == 0 ||
        (uint64_t)col + 1u == s_cursor_w_u64 ||
        (uint64_t)row + 1u == s_cursor_h_u64) {
        return 1u;
    }
    if (!wm_spans_contain(cur, col - 1) || !wm_spans_contain(cur, col + 1) ||
        !wm_spans_contain(prev, col) || !wm_spans_contain(next, col)) {
        return 1u;
    }
    return 2u;
}

static const uint8_t *wm_cursor_prepare_sampler(int *out_cw, int *out_ch) {
    const uint8_t *bmp = wm_get_cursor_bitmap(out_cw, out_ch);
    if (bmp) return bmp;
    if (out_cw) *out_cw = 0;
    if (out_ch) *out_ch = 0;
    return NULL;
}

static void wm_cursor_clipped_rect(int hx, int hy, int bound_w, int bound_h,
                                   int *out_x0, int *out_y0, int *out_w, int *out_h) {
    int x0 = (hx > 0) ? hx : 0;
    int y0 = (hy > 0) ? hy : 0;
    int x1 = x0;
    int y1 = y0;
    if (hx < bound_w && hy < bound_h) {
        int64_t max_w = (int64_t)bound_w - (int64_t)hx;
        int64_t max_h = (int64_t)bound_h - (int64_t)hy;
        if (max_w > 0 && max_h > 0) {
            x1 = (s_cursor_w_u64 >= (uint64_t)max_w)
                     ? bound_w
                     : (int)((int64_t)hx + (int64_t)s_cursor_w_u64);
            y1 = (s_cursor_h_u64 >= (uint64_t)max_h)
                     ? bound_h
                     : (int)((int64_t)hy + (int64_t)s_cursor_h_u64);
        }
    }
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    *out_x0 = x0;
    *out_y0 = y0;
    *out_w = x1 - x0;
    *out_h = y1 - y0;
}

static void draw_cursor(uint8_t *bb, int bw, int bh, int cx, int cy) {
    int x0 = 0, y0 = 0, pw = 0, ph = 0;
    wm_cursor_clipped_rect(cx, cy, bw, bh, &x0, &y0, &pw, &ph);
    if (pw <= 0 || ph <= 0) return;
    int cw = 0, ch = 0;
    const uint8_t *bmp = wm_cursor_prepare_sampler(&cw, &ch);
    if (bmp) {
        for (int py = y0; py < y0 + ph; py++) {
            int row = py - cy;
            uint8_t *drow = bb + (size_t)py * (size_t)bw;
            const uint8_t *srow = bmp + (size_t)row * (size_t)cw;
            for (int px = x0; px < x0 + pw; px++) {
                uint8_t v = srow[px - cx];
                if (!v) continue;
                drow[px] = (v == 1u) ? 0u : ((v == 2u) ? 15u : 7u);
            }
        }
        return;
    }
    wm_cursor_large_params_t lp;
    wm_cursor_large_init_params(&lp);
    wm_cursor_spans_t prev = {0}, cur = {0}, next = {0};
    for (int py = y0; py < y0 + ph; py++) {
        int row = py - cy;
        wm_cursor_large_row_spans(row - 1, &lp, &prev);
        wm_cursor_large_row_spans(row,     &lp, &cur);
        wm_cursor_large_row_spans(row + 1, &lp, &next);
        uint8_t *drow = bb + (size_t)py * (size_t)bw;
        for (int si = 0; si < cur.n; si++) {
            int sx0 = cx + (int)cur.l[si];
            int sx1 = cx + (int)cur.r[si] + 1;
            if (sx0 < x0) sx0 = x0;
            if (sx1 > x0 + pw) sx1 = x0 + pw;
            for (int px = sx0; px < sx1; px++) {
                uint8_t v = wm_cursor_sample_from_spans(px - cx, row, &prev, &cur, &next);
                if (v) drow[px] = (v == 1u) ? 0u : 15u;
            }
        }
    }
    wm_cursor_spans_free(&prev);
    wm_cursor_spans_free(&cur);
    wm_cursor_spans_free(&next);
}

static void wm_render_frame(int sw, int sh, int cursor_x, int cursor_y, bool blit_hw);

static void wm_apply_cursor_dims_locked(const char *w_norm, size_t w_len, uint64_t w_u64,
                                        const char *h_norm, size_t h_len, uint64_t h_u64) {
    const uint64_t int_max_u64 = 0x7FFFFFFFu;
    bool virt = (w_u64 > int_max_u64 || h_u64 > int_max_u64);
    int w_i = (w_u64 > int_max_u64) ? (int)0x7FFFFFFF : (int)w_u64;
    int h_i = (h_u64 > int_max_u64) ? (int)0x7FFFFFFF : (int)h_u64;

    bool changed = (s_cursor_w_u64 != w_u64 || s_cursor_h_u64 != h_u64 ||
                    s_cursor_virt_active != virt ||
                    strcmp(s_cursor_w_str, w_norm) != 0 ||
                    strcmp(s_cursor_h_str, h_norm) != 0);

    (void)wm_assign_cursor_dim_str(w_norm, w_len, &s_cursor_w_heap, &s_cursor_w_cap, &s_cursor_w_str);
    (void)wm_assign_cursor_dim_str(h_norm, h_len, &s_cursor_h_heap, &s_cursor_h_cap, &s_cursor_h_str);

    s_cursor_w = w_i;
    s_cursor_h = h_i;
    s_cursor_w_u64 = w_u64;
    s_cursor_h_u64 = h_u64;
    s_cursor_virt_active = virt;

    size_t min_len = (w_len < h_len) ? w_len : h_len;
    size_t shift = (min_len > 20u) ? (min_len - 20u) : 0u;
    s_cursor_geom_w = wm_cursor_scaled_dec_to_double(w_norm, w_len, shift);
    s_cursor_geom_h = wm_cursor_scaled_dec_to_double(h_norm, h_len, shift);

    if (changed) {
        s_cursor_patch_valid = false;
        s_hw_patch_valid = false;
        s_cursor_patch32_valid = false;
        wm_surface_dirty = true;
        if (wm_sess_active && vga_is_graphics_mode()) {
            int sw = 0, sh = 0;
            wm_get_dims(&sw, &sh);
            mouse_state_t ms;
            mouse_get_state(&ms);
            wm_render_frame(sw, sh, (int)ms.x, (int)ms.y, true);
        }
    }
}

bool wm_set_cursor_scale(const udt_val_t *w_udt, const udt_val_t *h_udt, udt_hw_result_t *out_res) {
    if (out_res) {
        udt_hw_result_init(out_res);
        out_res->device_name = "WM-Cursor";
        out_res->protocol_bits = 64u;
    }
    if (!w_udt || !h_udt || w_udt->oom_error || h_udt->oom_error || !w_udt->cells || !h_udt->cells) {
        if (out_res) {
            out_res->status = (w_udt && h_udt && (w_udt->oom_error || h_udt->oom_error))
                              ? UDT_HW_ERR_OOM : UDT_HW_ERR_INVALID;
        }
        return false;
    }
    udt_val_t zero = udt_make_u64(UDT_KIND_UINT64, 0u);
    bool non_pos = (udt_le(*w_udt, zero) || udt_le(*h_udt, zero));
    udt_val_destroy(&zero);
    if (non_pos) {
        if (out_res) {
            out_res->status = UDT_HW_ERR_INVALID;
            out_res->preserved_value = udt_clone(*w_udt);
        }
        return false;
    }

    size_t w_len = udt_to_dec_str(*w_udt, NULL, 0u);
    size_t h_len = udt_to_dec_str(*h_udt, NULL, 0u);
    char *w_buf = (char *)kmalloc(w_len + 1u);
    char *h_buf = (char *)kmalloc(h_len + 1u);
    if (!w_buf || !h_buf) {
        if (w_buf) kfree(w_buf);
        if (h_buf) kfree(h_buf);
        if (out_res) out_res->status = UDT_HW_ERR_OOM;
        return false;
    }
    udt_to_dec_str(*w_udt, w_buf, w_len + 1u);
    udt_to_dec_str(*h_udt, h_buf, h_len + 1u);

    uint64_t w_u64 = 0u, h_u64 = 0u;
    if (udt_hw_encode_u64(w_udt, &w_u64) != UDT_HW_OK) {
        w_u64 = 0xFFFFFFFFFFFFFFFFULL;
    }
    if (udt_hw_encode_u64(h_udt, &h_u64) != UDT_HW_OK) {
        h_u64 = 0xFFFFFFFFFFFFFFFFULL;
    }

    wm_lock();
    wm_apply_cursor_dims_locked(w_buf, w_len, w_u64, h_buf, h_len, h_u64);
    wm_unlock();

    kfree(w_buf);
    kfree(h_buf);
    if (out_res) {
        out_res->status = UDT_HW_OK;
        out_res->preserved_value = udt_clone(*w_udt);
    }
    return true;
}

bool wm_get_cursor_scale(udt_val_t *out_w, udt_val_t *out_h) {
    bool ok = true;
    wm_lock();
    if (out_w) {
        *out_w = udt_from_dec_str(UDT_KIND_UINT64, s_cursor_w_str ? s_cursor_w_str : "11");
        if (out_w->oom_error) ok = false;
    }
    if (out_h) {
        *out_h = udt_from_dec_str(UDT_KIND_UINT64, s_cursor_h_str ? s_cursor_h_str : "16");
        if (out_h->oom_error) ok = false;
    }
    wm_unlock();
    return ok;
}

/* Titlebar button 6x6 glyph bitmaps packed into scalar bitmasks */
#define WM_PACK_ICON6(r0, r1, r2, r3, r4, r5) \
    ((uint64_t)(r0) | ((uint64_t)(r1) << 8) | ((uint64_t)(r2) << 16) | \
     ((uint64_t)(r3) << 24) | ((uint64_t)(r4) << 32) | ((uint64_t)(r5) << 40))

#define WM_ICON_CLOSE      WM_PACK_ICON6(0x00u, 0x12u, 0x0Cu, 0x0Cu, 0x12u, 0x00u)
#define WM_ICON_MAX        WM_PACK_ICON6(0x00u, 0x08u, 0x14u, 0x22u, 0x22u, 0x00u)
#define WM_ICON_RESTORE    WM_PACK_ICON6(0x00u, 0x22u, 0x22u, 0x14u, 0x08u, 0x00u)
#define WM_ICON_MIN        WM_PACK_ICON6(0x00u, 0x00u, 0x00u, 0x00u, 0x1Eu, 0x00u)
#define WM_ICON_FULLSCREEN WM_PACK_ICON6(0x08u, 0x08u, 0x3Eu, 0x08u, 0x08u, 0x00u)

static void draw_titlebar_icon_btn(uint8_t *bb, int bw, int bh,
                                   int bx, int by, uint64_t icon_bits,
                                   uint8_t color) {
    draw_3d_box(bb, bw, bh, bx, by, 8, 8, false);
    for (int r = 0; r < 6; r++) {
        uint8_t bits = (uint8_t)((icon_bits >> (r * 8)) & 0xFFu);
        for (int c = 0; c < 6; c++) {
            if (bits & (0x20u >> c)) {
                wm_buf_put_pixel(bb, bw, bh, bx + 1 + c, by + 1 + r, color);
            }
        }
    }
}

static char *wm_dup_str(const char *s, size_t *out_len) {
    size_t len = s ? strlen(s) : 0u;
    char *copy = (char *)kmalloc(len + 1u);
    if (!copy) return NULL;
    if (len > 0u) memcpy(copy, s, len);
    copy[len] = '\0';
    if (out_len) *out_len = len;
    return copy;
}

static size_t wm_utf8_char_count(const char *src) {
    if (!src) return 0;
    size_t src_byte_len = strlen(src);
    size_t cp_count = 0;
    size_t pos = 0;
    while (pos < src_byte_len) {
        size_t cb = 0;
        utf8_to_vga_glyph(&src[pos], src_byte_len - pos, &cb);
        if (cb == 0) { pos++; continue; }
        pos += cb;
        cp_count++;
    }
    return cp_count;
}

static char *wm_make_marquee_alloc(const char *src, int vis_chars, uint32_t offset) {
    if (!src || vis_chars <= 0) {
        char *empty = (char *)kmalloc(1u);
        if (empty) empty[0] = '\0';
        return empty;
    }
    size_t slen = strlen(src);
    if (slen <= (size_t)vis_chars) {
        char *out = (char *)kmalloc(slen + 1u);
        if (!out) return NULL;
        if (slen > 0u) memcpy(out, src, slen);
        out[slen] = '\0';
        return out;
    }
    const char *sep = "       ";
    size_t seplen = 7u;
    size_t total = slen + seplen;
    size_t lim = (size_t)vis_chars;
    char *out = (char *)kmalloc(lim + 1u);
    if (!out) return NULL;
    for (size_t i = 0u; i < lim; i++) {
        size_t idx = ((size_t)offset + i) % total;
        out[i] = (idx < slen) ? src[idx] : sep[idx - slen];
    }
    out[lim] = '\0';
    return out;
}

static char *wm_make_marquee_utf8_alloc(const char *src, int vis_chars, uint32_t offset) {
    if (!src || vis_chars <= 0 || src[0] == '\0') {
        char *empty = (char *)kmalloc(1u);
        if (empty) empty[0] = '\0';
        return empty;
    }

    size_t src_byte_len = strlen(src);
    size_t cp_count = wm_utf8_char_count(src);
    if ((int)cp_count <= vis_chars) {
        char *out = (char *)kmalloc(src_byte_len + 1u);
        if (!out) return NULL;
        if (src_byte_len > 0u) memcpy(out, src, src_byte_len);
        out[src_byte_len] = '\0';
        return out;
    }

    const size_t sep_cp_count = 7u;
    size_t loop_cp_len = cp_count + sep_cp_count;
    const size_t pause_ticks = 12u;
    size_t cycle_len = loop_cp_len + pause_ticks;
    size_t phase = (size_t)offset % cycle_len;
    size_t eff_off = (phase < pause_ticks) ? 0u : (phase - pause_ticks);
    if (cp_count + 1u > SIZE_MAX / sizeof(size_t)) {
        return wm_make_marquee_alloc(src, vis_chars, (uint32_t)eff_off);
    }
    size_t *cp_pos = (size_t *)kmalloc((cp_count + 1u) * sizeof(size_t));
    if (!cp_pos) {
        return wm_make_marquee_alloc(src, vis_chars, (uint32_t)eff_off);
    }

    size_t p = 0u, ci = 0u;
    while (p < src_byte_len && ci < cp_count) {
        cp_pos[ci] = p;
        size_t cb = 0u;
        utf8_to_vga_glyph(&src[p], src_byte_len - p, &cb);
        if (cb == 0u) { p++; continue; }
        p += cb;
        ci++;
    }
    cp_pos[ci] = p;

    size_t out_cap = 64u;
    size_t out_len = 0u;
    char *out = (char *)kmalloc(out_cap);
    if (!out) {
        kfree(cp_pos);
        return NULL;
    }
    for (int c = 0; c < vis_chars; c++) {
        size_t cp_idx = (eff_off + (size_t)c) % loop_cp_len;
        if (cp_idx < cp_count) {
            size_t bstart = cp_pos[cp_idx];
            size_t bend = cp_pos[cp_idx + 1u];
            size_t need = bend - bstart;
            if (out_len + need + 1u > out_cap) {
                size_t new_cap = out_cap;
                while (new_cap < out_len + need + 1u) {
                    if (new_cap > SIZE_MAX / 2u) { new_cap = out_len + need + 1u; break; }
                    new_cap *= 2u;
                }
                char *nb = (char *)krealloc(out, new_cap);
                if (!nb) break;
                out = nb;
                out_cap = new_cap;
            }
            for (size_t b = bstart; b < bend; b++) {
                out[out_len++] = src[b];
            }
        } else {
            if (out_len + 2u > out_cap) {
                size_t new_cap = out_cap * 2u;
                char *nb = (char *)krealloc(out, new_cap);
                if (!nb) break;
                out = nb;
                out_cap = new_cap;
            }
            out[out_len++] = ' ';
        }
    }
    out[out_len] = '\0';
    kfree(cp_pos);
    return out;
}

static void wm_draw_window_titlebar(wm_window_t *win, uint8_t *bb, int bw, int bh, bool focused) {
    uint8_t tbg = focused ? WIN_CLR_ACTIVE_TITLE : WIN_CLR_INACT_TITLE;
    uint8_t tfg = focused ? WIN_CLR_ACTIVE_TEXT : WIN_CLR_INACT_TEXT;
    wm_buf_fill_rect(bb, bw, bh, (int)win->x, (int)win->y - TITLEBAR_H, (int)win->w, TITLEBAR_H, tbg);

    if (win->title) {
        int avail_w = (int)win->w - 40;
        int max_chars = avail_w > 0 ? avail_w / 6 : 0;
        if (max_chars > 0) {
            uint32_t now = timer_millis();
            char *disp_buf = wm_make_marquee_utf8_alloc(win->title, max_chars, now / 180u);
            if (disp_buf) {
                wm_buf_draw_string(bb, bw, bh, (int)win->x + 2, (int)win->y - TITLEBAR_H + 2, disp_buf, tfg);
                kfree(disp_buf);
            }
        }
    }

    int btn_y = (int)win->y - TITLEBAR_H + 1;

    /* Close [X] */
    if (wm_window_has_close_button(win)) {
        draw_titlebar_icon_btn(bb, bw, bh, (int)win->x + (int)win->w - 9, btn_y,
                               WM_ICON_CLOSE, WIN_CLR_DKSHADOW);
    }

    /* Maximize [^] / Restore [v] */
    draw_titlebar_icon_btn(bb, bw, bh, (int)win->x + (int)win->w - 18, btn_y,
                           win->maximized ? WM_ICON_RESTORE : WM_ICON_MAX, WIN_CLR_DKSHADOW);

    /* Minimize [_] */
    draw_titlebar_icon_btn(bb, bw, bh, (int)win->x + (int)win->w - 27, btn_y,
                           WM_ICON_MIN, WIN_CLR_DKSHADOW);

    /* Fullscreen [+] (covers taskbar and WM chrome) */
    if ((int)win->w >= 40) {
        draw_titlebar_icon_btn(bb, bw, bh, (int)win->x + (int)win->w - 36, btn_y,
                               WM_ICON_FULLSCREEN, WIN_CLR_DKSHADOW);
    }
}

static void draw_decorations(wm_window_t *win, uint8_t *bb, int bw, int bh) {
    if (win->fullscreen || win->minimized || win->decor_style == WM_DECOR_NONE) return;
    bool focused = (wm_get_focused() == win);

    if (win->decor_style == WM_DECOR_THIN) {
        wm_buf_draw_rect(bb, bw, bh, (int)win->x-1, (int)win->y-1, (int)win->w+2, (int)win->h+2,
                         focused ? WIN_CLR_HILIGHT : WIN_CLR_SHADOW);
        return;
    }

    /* Classic 3D beveled frame */
    int ox = (int)win->x - 2;
    int oy = (int)win->y - TITLEBAR_H - 2;
    int ow = (int)win->w + 4;
    int oh = (int)win->h + TITLEBAR_H + 4;

    /* Outer border */
    wm_buf_draw_line(bb, bw, bh, ox, oy, ox + ow - 1, oy, WIN_CLR_HILIGHT);
    wm_buf_draw_line(bb, bw, bh, ox, oy, ox, oy + oh - 1, WIN_CLR_HILIGHT);
    wm_buf_draw_line(bb, bw, bh, ox, oy + oh - 1, ox + ow - 1, oy + oh - 1, WIN_CLR_DKSHADOW);
    wm_buf_draw_line(bb, bw, bh, ox + ow - 1, oy, ox + ow - 1, oy + oh - 1, WIN_CLR_DKSHADOW);

    /* Inner border */
    wm_buf_draw_line(bb, bw, bh, ox + 1, oy + 1, ox + ow - 2, oy + 1, WIN_CLR_FACE);
    wm_buf_draw_line(bb, bw, bh, ox + 1, oy + 1, ox + 1, oy + oh - 2, WIN_CLR_FACE);
    wm_buf_draw_line(bb, bw, bh, ox + 1, oy + oh - 2, ox + ow - 2, oy + oh - 2, WIN_CLR_SHADOW);
    wm_buf_draw_line(bb, bw, bh, ox + ow - 2, oy + 1, ox + ow - 2, oy + oh - 2, WIN_CLR_SHADOW);

    /* Sunken border around client area */
    int cx = (int)win->x - 1;
    int cy = (int)win->y - 1;
    int cw = (int)win->w + 2;
    int ch = (int)win->h + 2;
    wm_buf_draw_line(bb, bw, bh, cx, cy, cx + cw - 1, cy, WIN_CLR_SHADOW);
    wm_buf_draw_line(bb, bw, bh, cx, cy, cx, cy + ch - 1, WIN_CLR_SHADOW);
    wm_buf_draw_line(bb, bw, bh, cx, cy + ch - 1, cx + cw - 1, cy + ch - 1, WIN_CLR_HILIGHT);
    wm_buf_draw_line(bb, bw, bh, cx + cw - 1, cy, cx + cw - 1, cy + ch - 1, WIN_CLR_HILIGHT);

    wm_draw_window_titlebar(win, bb, bw, bh, focused);
}

static char *s_last_time_fmt = NULL;
static char *s_last_date_fmt = NULL;

static bool wm_refresh_clock_text(void) {
    rtc_poll();
    size_t tlen = 0u;
    size_t dlen = 0u;
    rtc_status_t terr = RTC_OK;
    rtc_status_t derr = RTC_OK;

    char *tfmt = rtc_get_time_format_alloc();
    if (tfmt) {
        if (!s_last_time_fmt || strcmp(tfmt, s_last_time_fmt) != 0) {
            if (s_last_time_fmt) kfree(s_last_time_fmt);
            s_last_time_fmt = tfmt;
            s_time_marquee_off = 0u;
        } else {
            kfree(tfmt);
        }
    }
    char *dfmt = rtc_get_date_format_alloc();
    if (dfmt) {
        if (!s_last_date_fmt || strcmp(dfmt, s_last_date_fmt) != 0) {
            if (s_last_date_fmt) kfree(s_last_date_fmt);
            s_last_date_fmt = dfmt;
            s_date_marquee_off = 0u;
        } else {
            kfree(dfmt);
        }
    }

    char *fresh_t = rtc_format_time_alloc(&tlen, &terr);
    if (!fresh_t) {
        const char *msg = (terr == RTC_ERR_NO_SUBSECOND) ? "NO MS (1s)" : "RTC ERR";
        fresh_t = wm_dup_str(msg, &tlen);
    }
    char *fresh_d = rtc_format_date_alloc(&dlen, &derr);
    if (!fresh_d) {
        fresh_d = wm_dup_str("RTC ERR", &dlen);
    }

    bool changed = false;
    if (fresh_t) {
        if (!s_tb_time_text || strcmp(fresh_t, s_tb_time_text) != 0) {
            if (s_tb_time_text) kfree(s_tb_time_text);
            s_tb_time_text = fresh_t;
            s_tb_time_len = tlen;
            changed = true;
        } else {
            kfree(fresh_t);
        }
    }
    if (fresh_d) {
        if (!s_tb_date_text || strcmp(fresh_d, s_tb_date_text) != 0) {
            if (s_tb_date_text) kfree(s_tb_date_text);
            s_tb_date_text = fresh_d;
            s_tb_date_len = dlen;
            changed = true;
        } else {
            kfree(fresh_d);
        }
    }

    s_last_clock_gen = rtc_generation();
    return changed;
}

static uint32_t wm_small_glyph_bits(char ch) {
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - ('a' - 'A'));
    switch (ch) {
        case '0': return 0x69996u;
        case '1': return 0x26227u;
        case '2': return 0xE168Fu;
        case '3': return 0xE161Eu;
        case '4': return 0x99F11u;
        case '5': return 0xF8E1Eu;
        case '6': return 0x78E96u;
        case '7': return 0xF1244u;
        case '8': return 0x69696u;
        case '9': return 0x6971Eu;
        case '-': return 0x00E00u;
        case '+': return 0x04E40u;
        case '.': return 0x00004u;
        case ',': return 0x00048u;
        case ':': return 0x04040u;
        case '/': return 0x12248u;
        case '*': return 0x0A4A0u;
        case '!': return 0x44404u;
        case '?': return 0x61202u;
        case '(': return 0x24442u;
        case ')': return 0x42224u;
        case '[': return 0x64446u;
        case ']': return 0x62226u;
        case '_': return 0x0000Fu;
        case '=': return 0x0E0E0u;
        case 'A': return 0x69F99u;
        case 'B': return 0xE9E9Eu;
        case 'C': return 0x78887u;
        case 'D': return 0xE999Eu;
        case 'E': return 0xF8E8Fu;
        case 'F': return 0xF8E88u;
        case 'G': return 0x78B97u;
        case 'H': return 0x99F99u;
        case 'I': return 0xE444Eu;
        case 'J': return 0x11196u;
        case 'K': return 0x9ACA9u;
        case 'L': return 0x8888Fu;
        case 'M': return 0x9F999u;
        case 'N': return 0x9DB99u;
        case 'O': return 0x69996u;
        case 'P': return 0xE9E88u;
        case 'Q': return 0x699A5u;
        case 'R': return 0xE9EA9u;
        case 'S': return 0x7861Eu;
        case 'T': return 0xE4444u;
        case 'U': return 0x99996u;
        case 'V': return 0x99966u;
        case 'W': return 0x99BF9u;
        case 'X': return 0x99699u;
        case 'Y': return 0x99644u;
        case 'Z': return 0xF248Fu;
        default:  return 0x00000u;
    }
}

static void wm_buf_draw_small_string(uint8_t *buf, uint16_t bw, uint16_t bh,
                                     int x, int y, const char *str, uint8_t color) {
    if (!buf || !str) return;
    int cx = x;
    for (size_t i = 0u; str[i] != '\0'; i++) {
        uint32_t bits = wm_small_glyph_bits(str[i]);
        for (int r = 0; r < WM_SMALL_FONT_H; r++) {
            uint32_t row_bits = (bits >> ((WM_SMALL_FONT_H - 1 - r) * 4)) & 0x0Fu;
            for (int c = 0; c < WM_SMALL_FONT_W; c++) {
                if (row_bits & (0x08u >> c)) {
                    wm_buf_put_pixel(buf, bw, bh, cx + c, y + r, color);
                }
            }
        }
        cx += WM_SMALL_FONT_ADV;
    }
}

static int taskbar_scroll_offset = 0;
static uint32_t wm_lang_offset = 0;
static uint32_t wm_lang_last_tick = 0;

static void wm_draw_close_button(uint8_t *bb, int bw, int bh, int x, int y, int w, int h, bool pressed) {
    bool is_wm = wm_session_active();
    uint8_t clr_face      = is_wm ? WIN_CLR_FACE : 7;
    uint8_t clr_hilight   = is_wm ? WIN_CLR_HILIGHT : 15;
    uint8_t clr_shadow    = is_wm ? WIN_CLR_DKSHADOW : 0;
    uint8_t clr_text      = is_wm ? WIN_CLR_DKSHADOW : 0;

    uint8_t topleft = pressed ? clr_shadow : clr_hilight;
    uint8_t botright = pressed ? clr_hilight : clr_shadow;

    /* 3D button frame */
    wm_buf_fill_rect(bb, bw, bh, x, y, w, h, clr_face);
    wm_buf_draw_line(bb, bw, bh, x, y, x + w - 1, y, topleft);
    wm_buf_draw_line(bb, bw, bh, x, y, x, y + h - 1, topleft);
    wm_buf_draw_line(bb, bw, bh, x, y + h - 1, x + w - 1, y + h - 1, botright);
    wm_buf_draw_line(bb, bw, bh, x + w - 1, y, x + w - 1, y + h - 1, botright);

    const char *text = "Close";

    int text_width = 5 * WM_FONT_W;
    int text_height = WM_FONT_H;

    int tx = x + (w - text_width) / 2;
    int ty = y + (h - text_height) / 2;

    wm_buf_draw_string(bb, bw, bh, tx, ty, text, clr_text);
}

static void wm_handle_close_button_click(void) {
    if (wm_session_active()) {
        if (process_is_batch_active() && process_get_separate_windows()) {
            wm_lock();
            for (wm_window_t *w = wm_head; w; ) {
                if (!wm_sess_active) break;
                wm_window_t *next = w->next;
                if (w->owner_pid == 0 && wm_window_is_visible_for_fg(w)) {
                    wm_destroy_window(w);
                    if (!wm_sess_active) break;
                    w = wm_head;
                    continue;
                }
                w = next;
            }
            wm_unlock();
            if (process_close_current_workspace()) {
                return;
            }
        }
        /* Standalone WM session or shared workspace: exit WM mode and close all WM windows. */
        wm_lock();
        for (wm_window_t *w = wm_head; w; w = w->next) {
            if (w->owner_pid) {
                process_t *owner = process_find_by_pid(w->owner_pid);
                if (owner) {
                    owner->is_running = 0;
                    owner->completed_and_acknowledged = true;
                }
            }
        }
        wm_unlock();
        process_t *fg = process_get_displayed_foreground();
        bool kill_fg = (fg != NULL) &&
            (fg->is_wm_app || fg->wants_graphics ||
             (process_is_batch_active() && !process_get_separate_windows() &&
              !process_get_batch_wm_was_active()));
        if (kill_fg) {
            fg->is_running = 0;
            fg->completed_and_acknowledged = true;
        }
        wm_session_stop();
        if (kill_fg) {
            process_terminate_from_wm(fg);
        }
    } else {
        process_t *fg = process_get_displayed_foreground();
        if (!fg) fg = process_get_foreground();
        if (fg) {
            fg->is_running = 0;
            fg->completed_and_acknowledged = true;
        }
        if (!process_get_separate_windows()) {
            vga_set_mode_text_hardware();
            dynamic_keymap_reapply_fonts();
            mouse_set_bounds_from_display();
        }
        if (fg) {
            process_terminate_from_wm(fg);
        }
    }
}

static void wm_draw_minimized_tab_icon(uint8_t *bb, int bw, int bh, int ix, int iy) {
    /* Downward arrow indicating minimized-to-taskbar state */
    wm_buf_put_pixel(bb, bw, bh, ix + 3, iy + 0, WIN_CLR_DKSHADOW);
    wm_buf_put_pixel(bb, bw, bh, ix + 3, iy + 1, WIN_CLR_DKSHADOW);
    wm_buf_put_pixel(bb, bw, bh, ix + 1, iy + 2, WIN_CLR_DKSHADOW);
    wm_buf_put_pixel(bb, bw, bh, ix + 3, iy + 2, WIN_CLR_DKSHADOW);
    wm_buf_put_pixel(bb, bw, bh, ix + 5, iy + 2, WIN_CLR_DKSHADOW);
    wm_buf_put_pixel(bb, bw, bh, ix + 2, iy + 3, WIN_CLR_DKSHADOW);
    wm_buf_put_pixel(bb, bw, bh, ix + 3, iy + 3, WIN_CLR_DKSHADOW);
    wm_buf_put_pixel(bb, bw, bh, ix + 4, iy + 3, WIN_CLR_DKSHADOW);
    wm_buf_put_pixel(bb, bw, bh, ix + 3, iy + 4, WIN_CLR_DKSHADOW);

    /* Mini window emblem underneath the arrow */
    for (int x = 0; x < 7; x++) {
        uint8_t top_c = (x == 5) ? WIN_CLR_HILIGHT : WIN_CLR_ACTIVE_TITLE;
        wm_buf_put_pixel(bb, bw, bh, ix + x, iy + 6, top_c);
        uint8_t mid_c = (x == 0 || x == 6) ? WIN_CLR_DKSHADOW : WIN_CLR_HILIGHT;
        wm_buf_put_pixel(bb, bw, bh, ix + x, iy + 7, mid_c);
        wm_buf_put_pixel(bb, bw, bh, ix + x, iy + 8, WIN_CLR_DKSHADOW);
    }
}

static void draw_taskbar(uint8_t *bb, int bw, int bh) {
    (void)wm_refresh_clock_text();
    wm_taskbar_layout_t tb;
    wm_get_taskbar_layout(bw, bh, &tb);

    const int box_y = tb.y + 2;
    const int box_h = 17;
    const int text_y = box_y + 5;

    wm_buf_fill_rect(bb, bw, bh, 0, tb.y, bw, TASKBAR_H, WIN_CLR_FACE);
    wm_buf_draw_line(bb, bw, bh, 0, tb.y, bw - 1, tb.y, WIN_CLR_HILIGHT);

    wm_draw_close_button(bb, bw, bh, tb.close_x, box_y, tb.close_w, box_h, false);

    draw_3d_box(bb, bw, bh, tb.scroll_l_x, box_y, tb.scroll_w, box_h, false);
    wm_buf_draw_string(bb, bw, bh, tb.scroll_l_x + 2, text_y, "<", WIN_CLR_DKSHADOW);

    int win_idx = 0;
    int visible_tab = 0;
    int tab_w = tb.tab_w;
    int tab_h = box_h;
    s_tb_tabs_overflow = false;
    for (wm_window_t *w = wm_head; w; w = w->next) {
        if (!wm_window_is_visible_for_fg(w)) continue;
        if (win_idx < taskbar_scroll_offset) { win_idx++; continue; }
        win_idx++;
        if (visible_tab >= tb.max_tabs) break;

        int tx = tb.tabs_x0 + visible_tab * tb.tab_stride;
        int ty = box_y;
        bool is_active = (w == wm_get_focused() && !w->minimized);

        if (is_active) {
            draw_3d_box(bb, bw, bh, tx, ty, tab_w, tab_h, true);
            wm_buf_fill_rect(bb, bw, bh, tx + 1, ty + 1, tab_w - 2, tab_h - 2, WIN_CLR_ACTIVE_TITLE);
        } else {
            draw_3d_box(bb, bw, bh, tx, ty, tab_w, tab_h, false);
        }

        int close_pad = wm_window_has_close_button(w) ? 10 : 2;
        int avail_px = tab_w - 2 - close_pad;
        bool show_min_badge = (w->minimized && avail_px >= 16);
        int text_x = tx + 2;
        if (show_min_badge) {
            wm_draw_minimized_tab_icon(bb, bw, bh, tx + 2, ty + 4);
            text_x += 9;
            avail_px -= 9;
        }
        int max_tab_chars = avail_px / 6;
        if (max_tab_chars < 1) max_tab_chars = 1;
        const char *src_title = w->title ? w->title : "Win";
        uint8_t text_color = is_active ? WIN_CLR_ACTIVE_TEXT : (w->minimized ? WIN_CLR_SHADOW : WIN_CLR_DKSHADOW);

        size_t title_cp_cnt = wm_utf8_char_count(src_title);
        if ((int)title_cp_cnt > max_tab_chars) {
            s_tb_tabs_overflow = true;
        }

        uint32_t now = timer_millis();
        uint32_t tab_marquee_off = now / 180u;
        char *scrolled_title = wm_make_marquee_utf8_alloc(src_title, max_tab_chars, tab_marquee_off);
        if (scrolled_title) {
            wm_buf_draw_string(bb, bw, bh, text_x, ty + 5, scrolled_title, text_color);
            kfree(scrolled_title);
        }

        /* Per-tab [x] close button */
        if (wm_window_has_close_button(w)) {
            int close_btn_x = tx + tab_w - 9;
            int close_btn_y = ty + (tab_h - 8) / 2;
            draw_3d_box(bb, bw, bh, close_btn_x, close_btn_y, 8, 8, false);
            wm_buf_draw_string(bb, bw, bh, close_btn_x + 1, close_btn_y, "x", is_active ? 15 : WIN_CLR_DKSHADOW);
        }

        visible_tab++;
    }

    draw_3d_box(bb, bw, bh, tb.scroll_r_x, box_y, tb.scroll_w, box_h, false);
    wm_buf_draw_string(bb, bw, bh, tb.scroll_r_x + 2, text_y, ">", WIN_CLR_DKSHADOW);

    draw_3d_box(bb, bw, bh, tb.lang_x, box_y, tb.lang_w, box_h, true);
    const char *lang_name = dynamic_keymap_get_name();
    if (!lang_name || lang_name[0] == '\0') {
        lang_name = default_keymap_name;
    }
    int vis_chars = 13; /* (85 - 4) / 6 = 13 character cells */

    size_t lang_cp_count = wm_utf8_char_count(lang_name);
    if ((int)lang_cp_count > vis_chars) {
        size_t loop_cp_len = lang_cp_count + 7u;
        uint32_t now = timer_millis();
        if (now - wm_lang_last_tick >= 180u) {
            wm_lang_last_tick = now;
            wm_lang_offset = (wm_lang_offset + 1u) % (uint32_t)loop_cp_len;
        }
    }
    {
        char *disp_buf = wm_make_marquee_utf8_alloc(lang_name, vis_chars, wm_lang_offset);
        if (disp_buf) {
            wm_buf_draw_string(bb, bw, bh, tb.lang_x + 3, text_y, disp_buf, WIN_CLR_DKSHADOW);
            kfree(disp_buf);
        }
    }

    /* Hardware RTC two-line panel: larger time above compact date, with ticker on overflow. */
    draw_3d_box(bb, bw, bh, tb.clock_x, box_y, tb.clock_w, box_h, true);
    int inner_w = tb.clock_w - 6;
    if (inner_w < 6) inner_w = 6;
    int vis_time_chars = inner_w / WM_FONT_W;
    if (vis_time_chars < 1) vis_time_chars = 1;
    int vis_date_chars = (inner_w + 1) / WM_SMALL_FONT_ADV;
    if (vis_date_chars < 1) vis_date_chars = 1;

    s_tb_time_overflow = (s_tb_time_text && s_tb_time_len > (size_t)vis_time_chars);
    s_tb_date_overflow = (s_tb_date_text && s_tb_date_len > (size_t)vis_date_chars);

    if (s_tb_time_text && s_tb_time_len > 0u) {
        char *t_draw = wm_make_marquee_alloc(s_tb_time_text, vis_time_chars, s_time_marquee_off);
        if (t_draw) {
            int t_px = (int)strlen(t_draw) * WM_FONT_W;
            int draw_x = tb.clock_x + 3 + ((t_px < inner_w) ? ((inner_w - t_px) / 2) : 0);
            wm_buf_draw_string(bb, bw, bh, draw_x, box_y + 2, t_draw, WIN_CLR_DKSHADOW);
            kfree(t_draw);
        }
    }
    if (s_tb_date_text && s_tb_date_len > 0u) {
        char *d_draw = wm_make_marquee_alloc(s_tb_date_text, vis_date_chars, s_date_marquee_off);
        if (d_draw) {
            size_t d_cnt = strlen(d_draw);
            int d_px = (d_cnt > 0u) ? ((int)d_cnt * WM_SMALL_FONT_ADV - 1) : 0;
            int draw_x = tb.clock_x + 3 + ((d_px < inner_w) ? ((inner_w - d_px) / 2) : 0);
            wm_buf_draw_small_string(bb, bw, bh, draw_x, box_y + 10, d_draw, WIN_CLR_DKSHADOW);
            kfree(d_draw);
        }
    }
}

static inline uint8_t wm_quantize_xrgb_dither_8(uint32_t xrgb, int x, int y) {
    int d = ((y & 1) ? 1 : -1) * ((x & 1) ? -8 : 25);
    int r = (int)((xrgb >> 16) & 0xFFu) + d;
    int g = (int)((xrgb >> 8)  & 0xFFu) + d;
    int b = (int)(xrgb & 0xFFu) + d;
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    int ri = (r * 1285 + 32768) >> 16;
    int gi = (g * 1285 + 32768) >> 16;
    int bi = (b * 1285 + 32768) >> 16;
    return (uint8_t)(32 + (ri * 6 + gi) * 6 + bi);
}

static void wm_blit_win8_client(const wm_window_t *win, uint8_t *bb8, int bw, int bh, int max_y) {
    if (!win || !bb8) return;
    bool has_surf = (win->surf_active && win->surf_xrgb && win->surf_w > 0 && win->surf_h > 0);
    if (!has_surf && !win->framebuf) return;

    int win_w = (int)win->w;
    int win_h = (int)win->h;
    int win_x = (int)win->x;
    int win_y = (int)win->y;
    if (win_w <= 0 || win_h <= 0) return;

    int row_start = 0;
    int row_end = win_h;
    if (win_y < 0) row_start = -win_y;
    if (win_y + row_end > max_y) row_end = max_y - win_y;

    int col_start = 0;
    int col_end = win_w;
    if (win_x < 0) col_start = -win_x;
    if (win_x + col_end > bw) col_end = bw - win_x;

    int visible_width = col_end - col_start;
    if (visible_width <= 0 || row_start >= row_end) return;

    bool has_mask = (win->shape_mask && win->mask_w == win->w && win->mask_h == win->h);

    if (has_surf) {
        int sw = (int)win->surf_w;
        int sh = (int)win->surf_h;
        uint32_t u_step = (sw == win_w) ? 0u : (uint32_t)(((uint64_t)(uint32_t)sw << 16) / (uint32_t)win_w);
        uint32_t u_start = (sw == win_w) ? 0u : (uint32_t)(((uint64_t)(uint32_t)col_start * (uint64_t)sw << 16) / (uint32_t)win_w);
        for (int row = row_start; row < row_end; row++) {
            int sy = win_y + row;
            int src_y = (sh == win_h) ? row : (int)(((uint64_t)(uint32_t)row * (uint32_t)sh) / (uint32_t)win_h);
            if (src_y >= sh) src_y = sh - 1;
            const uint32_t *srow = win->surf_xrgb + (size_t)src_y * (size_t)sw;
            uint8_t *dst = &bb8[(size_t)sy * (size_t)bw + (size_t)win_x];
            const uint8_t *mrow = has_mask ? &win->shape_mask[(size_t)row * (size_t)win_w] : NULL;
            if (sw == win_w) {
                if (!has_mask) {
                    for (int col = col_start; col < col_end; col++) {
                        dst[col] = wm_quantize_xrgb_dither_8(srow[col], win_x + col, sy);
                    }
                } else {
                    for (int col = col_start; col < col_end; col++) {
                        if (mrow[col]) {
                            dst[col] = wm_quantize_xrgb_dither_8(srow[col], win_x + col, sy);
                        }
                    }
                }
            } else {
                uint32_t u = u_start;
                for (int col = col_start; col < col_end; col++) {
                    if (!has_mask || mrow[col]) {
                        int sx = (int)(u >> 16);
                        if (sx >= sw) sx = sw - 1;
                        dst[col] = wm_quantize_xrgb_dither_8(srow[sx], win_x + col, sy);
                    }
                    u += u_step;
                }
            }
        }
        return;
    }

    if (!has_mask) {
        if (visible_width == bw && win_w == bw && col_start == 0 && win_x == 0) {
            memcpy(&bb8[(size_t)(win_y + row_start) * (size_t)bw],
                   &win->framebuf[(size_t)row_start * (size_t)win_w],
                   (size_t)(row_end - row_start) * (size_t)bw);
        } else {
            for (int row = row_start; row < row_end; row++) {
                int sy = win_y + row;
                uint8_t *dst = &bb8[(size_t)sy * (size_t)bw + (size_t)(win_x + col_start)];
                const uint8_t *src = &win->framebuf[(size_t)row * (size_t)win_w + (size_t)col_start];
                memcpy(dst, src, (size_t)visible_width);
            }
        }
    } else {
        for (int row = row_start; row < row_end; row++) {
            int sy = win_y + row;
            size_t dst_base = (size_t)sy * (size_t)bw + (size_t)win_x;
            size_t src_base = (size_t)row * (size_t)win_w;
            for (int col = col_start; col < col_end; col++) {
                if (win->shape_mask[src_base + (size_t)col]) {
                    bb8[dst_base + (size_t)col] = win->framebuf[src_base + (size_t)col];
                }
            }
        }
    }
}

static void wm_compose_dims(uint8_t *backbuf, int bw, int bh) {
    wm_window_t *fw = wm_get_focused();
    bool top_fullscreen = (fw && fw->fullscreen && !fw->minimized && wm_window_is_visible_for_fg(fw));
    int max_y = top_fullscreen ? bh : wm_taskbar_y(bh);

    bool fw_has_client = (fw && (fw->framebuf || (fw->surf_active && fw->surf_xrgb && !fw->surf_has_alpha)));
    bool opaque_full_cover = (top_fullscreen && fw_has_client && !fw->shape_mask &&
                              fw->x <= 0 && fw->y <= 0 &&
                              (int)fw->w >= bw && (int)fw->h >= bh);
    if (!opaque_full_cover) {
        memset(backbuf, WIN_CLR_DESKTOP, (size_t)bw * (size_t)bh);
    }

    /* Composite visible windows back-to-front (or solo focused fullscreen) */
    for (wm_window_t *win = wm_head; win; win = win->next) {
        if (!wm_window_is_visible_for_fg(win)) continue;
        if (win->minimized) continue;
        if (top_fullscreen && win != fw) continue;
        if (!win->framebuf && !(win->surf_active && win->surf_xrgb)) continue;

        wm_blit_win8_client(win, backbuf, bw, bh, max_y);
        draw_decorations(win, backbuf, bw, bh);
    }

    if (!top_fullscreen) {
        draw_taskbar(backbuf, bw, bh);
    }
}

static void wm_compose(uint8_t *backbuf) {
    int sw = 0, sh = 0;
    wm_get_dims(&sw, &sh);
    wm_compose_dims(backbuf, sw, sh);
}

static bool wm_window_hides_cursor(const wm_window_t *win) {
    return win ? win->cursor_hidden : false;
}

static bool wm_is_cursor_hidden_at(int cx, int cy) {
    if (drag_mode != DRAG_NONE) return false;
    wm_window_t *fw = wm_get_focused();
    if (!fw || fw->minimized || !wm_window_hides_cursor(fw)) return false;
    return (cx >= (int)fw->x && cx < (int)fw->x + (int)fw->w &&
            cy >= (int)fw->y && cy < (int)fw->y + (int)fw->h);
}

static void wm_cursor_patch_restore(uint8_t *bb, int sw, int sh) {
    if (!s_cursor_patch_valid || !s_cursor_patch ||
        s_cursor_patch_w <= 0 || s_cursor_patch_h <= 0) {
        s_cursor_patch_valid = false;
        return;
    }
    for (int r = 0; r < s_cursor_patch_h; r++) {
        int py = s_cursor_patch_y + r;
        if (py < 0 || py >= sh) continue;
        for (int c = 0; c < s_cursor_patch_w; c++) {
            int px = s_cursor_patch_x + c;
            if (px < 0 || px >= sw) continue;
            bb[(size_t)py * (size_t)sw + (size_t)px] = s_cursor_patch[(size_t)r * (size_t)s_cursor_patch_w + (size_t)c];
        }
    }
    s_cursor_patch_valid = false;
}

static void wm_cursor_patch_save(const uint8_t *bb, int sw, int sh, int cx, int cy) {
    int px0 = 0, py0 = 0, pw = 0, ph = 0;
    wm_cursor_clipped_rect(cx, cy, sw, sh, &px0, &py0, &pw, &ph);
    if (pw <= 0 || ph <= 0) {
        s_cursor_patch_valid = false;
        return;
    }
    size_t need = (size_t)pw * (size_t)ph;
    if (!kgrow_array((void **)&s_cursor_patch, &s_cursor_patch_cap,
                     need, sizeof(uint8_t), need)) {
        s_cursor_patch_valid = false;
        return;
    }
    s_cursor_patch_x = px0;
    s_cursor_patch_y = py0;
    s_cursor_patch_w = pw;
    s_cursor_patch_h = ph;
    for (int r = 0; r < ph; r++) {
        memcpy(s_cursor_patch + (size_t)r * (size_t)pw,
               bb + (size_t)(py0 + r) * (size_t)sw + (size_t)px0,
               (size_t)pw);
    }
    s_cursor_patch_valid = true;
}

static void wm_hw_cursor_rect(int sw, int sh, int hw_w, int hw_h,
                              int cursor_x, int cursor_y,
                              int *out_hx, int *out_hy, int *out_sx, int *out_sy,
                              int *out_x0, int *out_y0, int *out_w, int *out_h) {
    /* Exact configured pixel size, completely independent of screen resolution. */
    int hx = (sw > 0) ? (cursor_x * hw_w) / sw : cursor_x;
    int hy = (sh > 0) ? (cursor_y * hw_h) / sh : cursor_y;
    wm_cursor_clipped_rect(hx, hy, hw_w, hw_h, out_x0, out_y0, out_w, out_h);
    *out_hx = hx;
    *out_hy = hy;
    *out_sx = 1;
    *out_sy = 1;
}

static void wm_hw_draw_scaled_block(volatile uint8_t *hw_fb, int hw_w, int hw_h,
                                    int bx, int by, int bw_px, int bh_px, uint8_t color) {
    int x0 = bx < 0 ? 0 : bx;
    int y0 = by < 0 ? 0 : by;
    int x1 = (bx + bw_px > hw_w) ? hw_w : (bx + bw_px);
    int y1 = (by + bh_px > hw_h) ? hw_h : (by + bh_px);
    if (x1 <= x0 || y1 <= y0) return;
    for (int y = y0; y < y1; y++) {
        volatile uint8_t *row = hw_fb + (size_t)y * (size_t)hw_w;
        for (int x = x0; x < x1; x++) {
            row[x] = color;
        }
    }
}

static void wm_hw_draw_cursor(volatile uint8_t *hw_fb, int hw_w, int hw_h,
                              int hx, int hy, int sx, int sy) {
    (void)sx; (void)sy;
    int x0 = 0, y0 = 0, pw = 0, ph = 0;
    wm_cursor_clipped_rect(hx, hy, hw_w, hw_h, &x0, &y0, &pw, &ph);
    if (pw <= 0 || ph <= 0) return;
    int cw = 0, ch = 0;
    const uint8_t *bmp = wm_cursor_prepare_sampler(&cw, &ch);
    if (bmp) {
        for (int py = y0; py < y0 + ph; py++) {
            int row = py - hy;
            volatile uint8_t *drow = hw_fb + (size_t)py * (size_t)hw_w;
            const uint8_t *srow = bmp + (size_t)row * (size_t)cw;
            for (int px = x0; px < x0 + pw; px++) {
                uint8_t v = srow[px - hx];
                if (!v) continue;
                drow[px] = (v == 1u) ? 0u : ((v == 2u) ? 15u : 7u);
            }
        }
        return;
    }
    wm_cursor_large_params_t lp;
    wm_cursor_large_init_params(&lp);
    wm_cursor_spans_t prev = {0}, cur = {0}, next = {0};
    for (int py = y0; py < y0 + ph; py++) {
        int row = py - hy;
        wm_cursor_large_row_spans(row - 1, &lp, &prev);
        wm_cursor_large_row_spans(row,     &lp, &cur);
        wm_cursor_large_row_spans(row + 1, &lp, &next);
        volatile uint8_t *drow = hw_fb + (size_t)py * (size_t)hw_w;
        for (int si = 0; si < cur.n; si++) {
            int sx0 = hx + (int)cur.l[si];
            int sx1 = hx + (int)cur.r[si] + 1;
            if (sx0 < x0) sx0 = x0;
            if (sx1 > x0 + pw) sx1 = x0 + pw;
            for (int px = sx0; px < sx1; px++) {
                uint8_t v = wm_cursor_sample_from_spans(px - hx, row, &prev, &cur, &next);
                if (v) drow[px] = (v == 1u) ? 0u : 15u;
            }
        }
    }
    wm_cursor_spans_free(&prev);
    wm_cursor_spans_free(&cur);
    wm_cursor_spans_free(&next);
}

static void wm_hw_patch_restore(volatile uint8_t *hw_fb, int hw_w, int hw_h) {
    if (!s_hw_patch_valid || !s_hw_patch || s_hw_patch_w <= 0 || s_hw_patch_h <= 0) {
        s_hw_patch_valid = false;
        return;
    }
    for (int r = 0; r < s_hw_patch_h; r++) {
        int py = s_hw_patch_y + r;
        if (py < 0 || py >= hw_h) continue;
        volatile uint8_t *drow = hw_fb + (size_t)py * (size_t)hw_w + (size_t)s_hw_patch_x;
        const uint8_t *srow = s_hw_patch + (size_t)r * (size_t)s_hw_patch_w;
        for (int c = 0; c < s_hw_patch_w; c++) {
            if (s_hw_patch_x + c < hw_w) drow[c] = srow[c];
        }
    }
    s_hw_patch_valid = false;
}

static void wm_hw_patch_save(volatile uint8_t *hw_fb, int hw_w, int hw_h,
                             const uint8_t *src_buf, bool scale_to_display,
                             int src_w, int src_h,
                             int px0, int py0, int pw, int ph) {
    if (pw <= 0 || ph <= 0) {
        s_hw_patch_valid = false;
        return;
    }
    size_t need = (size_t)pw * (size_t)ph;
    if (!kgrow_array((void **)&s_hw_patch, &s_hw_patch_cap, need, sizeof(uint8_t), need)) {
        s_hw_patch_valid = false;
        return;
    }
    s_hw_patch_x = px0;
    s_hw_patch_y = py0;
    s_hw_patch_w = pw;
    s_hw_patch_h = ph;
    if (src_buf && scale_to_display && src_w == hw_w && src_h == hw_h) {
        for (int r = 0; r < ph; r++) {
            memcpy(s_hw_patch + (size_t)r * (size_t)pw,
                   src_buf + (size_t)(py0 + r) * (size_t)src_w + (size_t)px0,
                   (size_t)pw);
        }
    } else {
        for (int r = 0; r < ph; r++) {
            volatile uint8_t *srow = hw_fb + (size_t)(py0 + r) * (size_t)hw_w + (size_t)px0;
            uint8_t *drow = s_hw_patch + (size_t)r * (size_t)pw;
            for (int c = 0; c < pw; c++) {
                drow[c] = srow[c];
            }
        }
    }
    s_hw_patch_valid = true;
}

static void wm_hw_draw_cursor_line(uint8_t *line, int hw_w, int y,
                                   int hx, int hy, int sx, int sy) {
    (void)sx; (void)sy;
    if (y < hy || (uint64_t)(y - hy) >= s_cursor_h_u64) return;
    int x0 = (hx > 0) ? hx : 0;
    int x1 = x0;
    if (hx < hw_w) {
        int64_t max_w = (int64_t)hw_w - (int64_t)hx;
        if (max_w > 0) {
            x1 = (s_cursor_w_u64 >= (uint64_t)max_w)
                     ? hw_w
                     : (int)((int64_t)hx + (int64_t)s_cursor_w_u64);
        }
    }
    if (x1 <= x0) return;
    int cw = 0, ch = 0;
    const uint8_t *bmp = wm_cursor_prepare_sampler(&cw, &ch);
    int row = y - hy;
    if (bmp) {
        const uint8_t *srow = bmp + (size_t)row * (size_t)cw;
        for (int px = x0; px < x1; px++) {
            uint8_t v = srow[px - hx];
            if (!v) continue;
            line[px] = (v == 1u) ? 0u : ((v == 2u) ? 15u : 7u);
        }
        return;
    }
    wm_cursor_large_params_t lp;
    wm_cursor_large_init_params(&lp);
    wm_cursor_spans_t prev = {0}, cur = {0}, next = {0};
    wm_cursor_large_row_spans(row - 1, &lp, &prev);
    wm_cursor_large_row_spans(row,     &lp, &cur);
    wm_cursor_large_row_spans(row + 1, &lp, &next);
    for (int si = 0; si < cur.n; si++) {
        int sx0 = hx + (int)cur.l[si];
        int sx1 = hx + (int)cur.r[si] + 1;
        if (sx0 < x0) sx0 = x0;
        if (sx1 > x1) sx1 = x1;
        for (int px = sx0; px < sx1; px++) {
            uint8_t v = wm_cursor_sample_from_spans(px - hx, row, &prev, &cur, &next);
            if (v) line[px] = (v == 1u) ? 0u : 15u;
        }
    }
    wm_cursor_spans_free(&prev);
    wm_cursor_spans_free(&cur);
    wm_cursor_spans_free(&next);
}

static bool wm_window_matches_proc(const wm_window_t *win, uint32_t pid, int window_id) {
    if (!win) return false;
    if (win->owner_pid != 0u && pid != 0u) {
        return win->owner_pid == pid;
    }
    if (pid == 0u) return true;
    return (window_id > 0 && win->window_id == window_id);
}

wm_window_t *wm_find_window_for_proc(uint32_t pid, int window_id) {
    if (!wm_sess_active || (pid == 0u && window_id <= 0)) return NULL;
    wm_lock();
    wm_window_t *found = NULL;
    wm_window_t *fw = wm_get_focused();
    if (fw && wm_is_window_valid(fw) && wm_window_matches_proc(fw, pid, window_id)) {
        found = fw;
    } else {
        for (wm_window_t *w = wm_tail; w; w = w->prev) {
            if (wm_is_window_valid(w) && wm_window_matches_proc(w, pid, window_id)) {
                found = w;
                break;
            }
        }
    }
    wm_unlock();
    return found;
}

bool wm_allows_direct_hw_present(uint32_t pid, int window_id, bool is_wm_app) {
    if (!wm_sess_active) return true;
    if (!process_wm_has_focus()) {
        return !is_wm_app;
    }
    if (is_wm_app) {
        wm_lock();
        wm_window_t *fw = wm_get_focused();
        bool ok = (fw && !fw->minimized && fw->fullscreen && wm_window_is_visible_for_fg(fw) &&
                   wm_window_matches_proc(fw, pid, window_id));
        wm_unlock();
        return ok;
    }
    return false;
}

static void wm_render_frame32(int sw, int sh, int hw_w, int hw_h,
                              int cursor_x, int cursor_y, bool blit_hw);

bool wm_present_app_window_8bpp(uint32_t pid,
                                int window_id,
                                const uint8_t *buf,
                                int src_w,
                                int src_h) {
    if (!wm_sess_active || !buf || src_w <= 0 || src_h <= 0) return false;

    wm_lock();
    bool ok = false;
    wm_window_t *target = wm_get_focused();
    if (!target || !wm_is_window_valid(target) ||
        !wm_window_matches_proc(target, pid, window_id)) {
        target = NULL;
        for (wm_window_t *w = wm_tail; w; w = w->prev) {
            if (wm_is_window_valid(w) && wm_window_matches_proc(w, pid, window_id)) {
                target = w;
                break;
            }
        }
    }
    if (!target || !target->framebuf || target->w == 0u || target->h == 0u) {
        goto out_unlock;
    }

    int dst_w = (int)target->w;
    int dst_h = (int)target->h;
    uint8_t *dst = target->framebuf;

    int draw_w = dst_w;
    int draw_h = (dst_w * src_h) / src_w;
    if (draw_h > dst_h) {
        draw_h = dst_h;
        draw_w = (dst_h * src_w) / src_h;
    }
    if (draw_w <= 0) draw_w = 1;
    if (draw_h <= 0) draw_h = 1;
    int off_x = (dst_w - draw_w) / 2;
    int off_y = (dst_h - draw_h) / 2;

    if (draw_w < dst_w || draw_h < dst_h) {
        memset(dst, target->bg_color, (size_t)dst_w * (size_t)dst_h);
    }

    for (int y = 0; y < draw_h; y++) {
        int sy = (int)(((uint32_t)y * (uint32_t)src_h) / (uint32_t)draw_h);
        if (sy >= src_h) sy = src_h - 1;
        const uint8_t *srow = buf + (size_t)sy * (size_t)src_w;
        uint8_t *drow = dst + (size_t)(off_y + y) * (size_t)dst_w + off_x;
        for (int x = 0; x < draw_w; x++) {
            int sx = (int)(((uint32_t)x * (uint32_t)src_w) / (uint32_t)draw_w);
            if (sx >= src_w) sx = src_w - 1;
            drow[x] = srow[sx];
        }
    }

    target->surf_active = false;
    target->surf_has_alpha = false;
    target->gpu_res_valid = false;
    target->gpu_dirty = false;
    if (!target->shape_mask && !wm_surface_dirty && vga_gfx_get_active_bpp() >= 15) {
        target->client8_dirty = true;
        if (process_is_foreground() && wm_window_is_visible_for_fg(target)) {
            volatile void *hw_fb = NULL;
            int hw_w = 0, hw_h = 0, hw_bpp = 8;
            if (vga_gfx_get_hw_fb_info_ex(&hw_fb, &hw_w, &hw_h, &hw_bpp, NULL) && hw_bpp >= 15) {
                int sw = 0, sh = 0;
                wm_get_dims(&sw, &sh);
                mouse_state_t ms;
                mouse_get_state(&ms);
                wm_render_frame32(sw, sh, hw_w, hw_h, (int)ms.x, (int)ms.y, true);
            }
        }
    } else {
        target->dirty = true;
        wm_surface_dirty = true;
    }
    ok = true;
out_unlock:
    wm_unlock();
    return ok;
}

bool wm_present_direct_hw_1to1(volatile uint8_t *hw_fb,
                               int hw_w,
                               int hw_h,
                               const uint8_t *buf) {
    if (!wm_sess_active || !hw_fb || !buf || hw_w <= 0 || hw_h <= 0) {
        return false;
    }

    wm_lock();
    static uint8_t *s_direct_line = NULL;
    static size_t s_direct_line_cap = 0u;
    if (!kgrow_array((void **)&s_direct_line, &s_direct_line_cap, (size_t)hw_w, sizeof(uint8_t), 64u)) {
        wm_unlock();
        return false;
    }

    int sw = 0, sh = 0;
    wm_get_dims(&sw, &sh);

    mouse_state_t ms;
    mouse_get_state(&ms);
    int cx = (int)ms.x;
    int cy = (int)ms.y;
    bool hide_cursor = wm_is_cursor_hidden_at(cx, cy);

    s_hw_direct_active = true;
    s_hw_patch_valid = false;
    s_last_cursor_x = cx;
    s_last_cursor_y = cy;
    s_last_cursor_hidden = hide_cursor;

    if (hide_cursor) {
        for (int y = 0; y < hw_h; y++) {
            volatile uint8_t *drow = hw_fb + (size_t)y * (size_t)hw_w;
            const uint8_t *srow = buf + (size_t)y * (size_t)hw_w;
            size_t zi = 0u;
            while (zi < (size_t)hw_w && (((uintptr_t)(drow + zi)) & 3u) != 0u) {
                drow[zi] = srow[zi];
                zi++;
            }
            while (zi + 4u <= (size_t)hw_w) {
                uint32_t v;
                memcpy(&v, srow + zi, 4u);
                *(volatile uint32_t *)(drow + zi) = v;
                zi += 4u;
            }
            while (zi < (size_t)hw_w) {
                drow[zi] = srow[zi];
                zi++;
            }
        }
        wm_unlock();
        return true;
    }

    int hx = 0, hy = 0, sx = 1, sy = 1, px0 = 0, py0 = 0, pw = 0, ph = 0;
    wm_hw_cursor_rect(sw, sh, hw_w, hw_h, cx, cy, &hx, &hy, &sx, &sy, &px0, &py0, &pw, &ph);
    wm_hw_patch_save(hw_fb, hw_w, hw_h, buf, true, hw_w, hw_h, px0, py0, pw, ph);

    int py1 = py0 + ph;
    for (int y = 0; y < hw_h; y++) {
        volatile uint8_t *drow = hw_fb + (size_t)y * (size_t)hw_w;
        const uint8_t *srow = buf + (size_t)y * (size_t)hw_w;
        const uint8_t *src_out = srow;
        if (y >= py0 && y < py1) {
            memcpy(s_direct_line, srow, (size_t)hw_w);
            wm_hw_draw_cursor_line(s_direct_line, hw_w, y, hx, hy, sx, sy);
            src_out = s_direct_line;
        }
        size_t zi = 0u;
        while (zi < (size_t)hw_w && (((uintptr_t)(drow + zi)) & 3u) != 0u) {
            drow[zi] = src_out[zi];
            zi++;
        }
        while (zi + 4u <= (size_t)hw_w) {
            uint32_t v;
            memcpy(&v, src_out + zi, 4u);
            *(volatile uint32_t *)(drow + zi) = v;
            zi += 4u;
        }
        while (zi < (size_t)hw_w) {
            drow[zi] = src_out[zi];
            zi++;
        }
    }
    wm_unlock();
    return true;
}

void wm_on_direct_hw_present(const uint8_t *buf,
                             bool scale_to_display,
                             int source_width,
                             int source_height) {
    if (!wm_sess_active) return;
    wm_lock();
    volatile uint8_t *hw_fb = NULL;
    int hw_w = 0, hw_h = 0;
    if (!vga_gfx_get_hw_fb_info(&hw_fb, &hw_w, &hw_h)) {
        wm_unlock();
        return;
    }

    int sw = 0, sh = 0;
    wm_get_dims(&sw, &sh);

    mouse_state_t ms;
    mouse_get_state(&ms);
    int cx = (int)ms.x;
    int cy = (int)ms.y;
    bool hide_cursor = wm_is_cursor_hidden_at(cx, cy);

    s_hw_direct_active = true;
    s_hw_patch_valid = false;
    s_last_cursor_x = cx;
    s_last_cursor_y = cy;
    s_last_cursor_hidden = hide_cursor;

    if (!hide_cursor) {
        int hx = 0, hy = 0, sx = 1, sy = 1, px0 = 0, py0 = 0, pw = 0, ph = 0;
        wm_hw_cursor_rect(sw, sh, hw_w, hw_h, cx, cy, &hx, &hy, &sx, &sy, &px0, &py0, &pw, &ph);
        wm_hw_patch_save(hw_fb, hw_w, hw_h, buf, scale_to_display, source_width, source_height,
                         px0, py0, pw, ph);
        wm_hw_draw_cursor(hw_fb, hw_w, hw_h, hx, hy, sx, sy);
    }
    wm_unlock();
}

static uint32_t *wm_get_backbuf32(int hw_w, int hw_h) {
    if (hw_w <= 0 || hw_h <= 0) return NULL;
    size_t px_count = 0u;
    size_t need = 0u;
    if (!ipo_size_mul_ok((size_t)hw_w, (size_t)hw_h, &px_count) ||
        !ipo_size_mul_ok(px_count, sizeof(uint32_t), &need)) {
        return NULL;
    }
    if (!s_wm_backbuf32 || s_wm_backbuf32_cap < need) {
        uint32_t *nb = (uint32_t *)kmalloc(need);
        if (!nb) return s_wm_backbuf32;
        if (s_wm_backbuf32) kfree(s_wm_backbuf32);
        s_wm_backbuf32 = nb;
        s_wm_backbuf32_cap = need;
    }
    return s_wm_backbuf32;
}

static inline int wm_log_to_phys_coord(int l, int s, int hw) {
    if (s <= 0) return l;
    if (l <= 0) return (int)(((int64_t)l * (int64_t)hw) / (int64_t)s);
    return (l * hw + s - 1) / s;
}

static void wm_logical_to_phys_rect(int lx, int ly, int lw, int lh,
                                    int sw, int sh, int hw_w, int hw_h,
                                    int *out_px, int *out_py, int *out_pw, int *out_ph) {
    if (sw <= 0 || sh <= 0) {
        *out_px = lx; *out_py = ly; *out_pw = lw; *out_ph = lh;
        return;
    }
    int px0 = wm_log_to_phys_coord(lx, sw, hw_w);
    int py0 = wm_log_to_phys_coord(ly, sh, hw_h);
    int px1 = wm_log_to_phys_coord(lx + lw, sw, hw_w);
    int py1 = wm_log_to_phys_coord(ly + lh, sh, hw_h);
    *out_px = px0;
    *out_py = py0;
    *out_pw = (px1 > px0) ? (px1 - px0) : 1;
    *out_ph = (py1 > py0) ? (py1 - py0) : 1;
}

typedef struct {
    const uint8_t  *bb8;
    int             sw;
    int             sh;
    uint32_t       *bb32;
    int             hw_w;
    int             hw_h;
    int             rx0;
    int             ry0;
    int             span_w;
    const uint32_t *pal;
    const uint32_t *xlut;
} wm_expand8_ctx_t;

static void wm_expand8_strip(uint32_t start, uint32_t end, uint32_t cpu_id, void *raw_ctx) {
    (void)cpu_id;
    wm_expand8_ctx_t *p = (wm_expand8_ctx_t *)raw_ctx;
    int prev_sy = -1;
    uint32_t *prev_dst = NULL;
    for (uint32_t r = start; r < end; r++) {
        int py = p->ry0 + (int)r;
        int sy = (int)(((uint64_t)py * (uint64_t)p->sh) / (uint64_t)p->hw_h);
        if (sy >= p->sh) sy = p->sh - 1;
        uint32_t *drow = p->bb32 + (size_t)py * (size_t)p->hw_w + (size_t)p->rx0;
        if (sy == prev_sy && prev_dst) {
            memcpy(drow, prev_dst, (size_t)p->span_w * sizeof(uint32_t));
            continue;
        }
        const uint8_t *srow = p->bb8 + (size_t)sy * (size_t)p->sw;
        if (p->xlut) {
            for (int i = 0; i < p->span_w; i++) {
                drow[i] = p->pal[srow[p->xlut[p->rx0 + i]]];
            }
        } else {
            for (int i = 0; i < p->span_w; i++) {
                int sx = (int)(((uint64_t)(p->rx0 + i) * (uint64_t)p->sw) / (uint64_t)p->hw_w);
                if (sx >= p->sw) sx = p->sw - 1;
                drow[i] = p->pal[srow[sx]];
            }
        }
        prev_sy = sy;
        prev_dst = drow;
    }
}

static void wm_expand_rect_8to32(const uint8_t *bb8, int sw, int sh,
                                 uint32_t *bb32, int hw_w, int hw_h,
                                 int rx0, int ry0, int rx1, int ry1) {
    if (!bb8 || !bb32 || sw <= 0 || sh <= 0 || hw_w <= 0 || hw_h <= 0) return;
    if (rx0 < 0) rx0 = 0;
    if (ry0 < 0) ry0 = 0;
    if (rx1 > hw_w) rx1 = hw_w;
    if (ry1 > hw_h) ry1 = hw_h;
    if (rx1 <= rx0 || ry1 <= ry0) return;

    const uint32_t *pal = vga_gfx_get_palette_xrgb8888();
    if (!pal) return;
    static uint32_t *s_xlut = NULL;
    static size_t s_xlut_cap = 0u;
    static int s_xlut_hw = 0, s_xlut_sw = 0;
    bool have_xlut = kgrow_array((void **)&s_xlut, &s_xlut_cap, (size_t)hw_w, sizeof(uint32_t), 64u);
    if (have_xlut && (s_xlut_hw != hw_w || s_xlut_sw != sw)) {
        for (int x = 0; x < hw_w; x++) {
            int sx = (int)(((uint64_t)x * (uint64_t)sw) / (uint64_t)hw_w);
            if (sx >= sw) sx = sw - 1;
            s_xlut[x] = (uint32_t)sx;
        }
        s_xlut_hw = hw_w;
        s_xlut_sw = sw;
    }

    int span_w = rx1 - rx0;
    int rows = ry1 - ry0;
    wm_expand8_ctx_t ctx = {
        .bb8 = bb8, .sw = sw, .sh = sh,
        .bb32 = bb32, .hw_w = hw_w, .hw_h = hw_h,
        .rx0 = rx0, .ry0 = ry0, .span_w = span_w,
        .pal = pal, .xlut = have_xlut ? s_xlut : NULL
    };
    if ((uint64_t)span_w * (uint64_t)rows >= 16384ULL && rows >= 8 && smp_get_active_cpu_count() > 1u) {
        smp_parallel_for((uint32_t)rows, 4u, wm_expand8_strip, &ctx);
    } else {
        wm_expand8_strip(0u, (uint32_t)rows, smp_get_current_cpu_id(), &ctx);
    }
}

static void wm_cursor_patch32_restore(uint32_t *bb32, int hw_w, int hw_h) {
    if (!s_cursor_patch32_valid || !s_cursor_patch32) return;
    int pw = s_cursor_patch32_w;
    int ph = s_cursor_patch32_h;
    int px0 = s_cursor_patch32_x;
    int py0 = s_cursor_patch32_y;
    for (int r = 0; r < ph; r++) {
        int py = py0 + r;
        if (py < 0 || py >= hw_h) continue;
        memcpy(bb32 + (size_t)py * (size_t)hw_w + (size_t)px0,
               s_cursor_patch32 + (size_t)r * (size_t)pw,
               (size_t)pw * sizeof(uint32_t));
    }
    s_cursor_patch32_valid = false;
}

static void wm_cursor_patch32_save_and_draw(uint32_t *bb32, int sw, int sh,
                                            int hw_w, int hw_h, int cx, int cy) {
    int hx = 0, hy = 0, sx = 1, sy = 1, px0 = 0, py0 = 0, pw = 0, ph = 0;
    wm_hw_cursor_rect(sw, sh, hw_w, hw_h, cx, cy, &hx, &hy, &sx, &sy, &px0, &py0, &pw, &ph);
    if (pw <= 0 || ph <= 0) {
        s_cursor_patch32_valid = false;
        return;
    }
    size_t need = (size_t)pw * (size_t)ph;
    if (!kgrow_array((void **)&s_cursor_patch32, &s_cursor_patch32_cap, need, sizeof(uint32_t), need)) {
        s_cursor_patch32_valid = false;
        return;
    }
    s_cursor_patch32_x = px0;
    s_cursor_patch32_y = py0;
    s_cursor_patch32_w = pw;
    s_cursor_patch32_h = ph;
    for (int r = 0; r < ph; r++) {
        memcpy(s_cursor_patch32 + (size_t)r * (size_t)pw,
               bb32 + (size_t)(py0 + r) * (size_t)hw_w + (size_t)px0,
               (size_t)pw * sizeof(uint32_t));
    }
    s_cursor_patch32_valid = true;

    int cw = 0, ch = 0;
    const uint8_t *bmp = wm_cursor_prepare_sampler(&cw, &ch);
    if (bmp) {
        for (int py = py0; py < py0 + ph; py++) {
            int row = py - hy;
            uint32_t *d = bb32 + (size_t)py * (size_t)hw_w;
            const uint8_t *srow = bmp + (size_t)row * (size_t)cw;
            for (int px = px0; px < px0 + pw; px++) {
                uint8_t v = srow[px - hx];
                if (!v) continue;
                d[px] = (v == 1u) ? 0xFF000000u : ((v == 2u) ? 0xFFFFFFFFu : 0xFFD4DCE6u);
            }
        }
        return;
    }
    wm_cursor_large_params_t lp;
    wm_cursor_large_init_params(&lp);
    wm_cursor_spans_t prev = {0}, cur = {0}, next = {0};
    for (int py = py0; py < py0 + ph; py++) {
        int row = py - hy;
        wm_cursor_large_row_spans(row - 1, &lp, &prev);
        wm_cursor_large_row_spans(row,     &lp, &cur);
        wm_cursor_large_row_spans(row + 1, &lp, &next);
        uint32_t *d = bb32 + (size_t)py * (size_t)hw_w;
        for (int si = 0; si < cur.n; si++) {
            int sx0 = hx + (int)cur.l[si];
            int sx1 = hx + (int)cur.r[si] + 1;
            if (sx0 < px0) sx0 = px0;
            if (sx1 > px0 + pw) sx1 = px0 + pw;
            for (int px = sx0; px < sx1; px++) {
                uint8_t v = wm_cursor_sample_from_spans(px - hx, row, &prev, &cur, &next);
                if (v) d[px] = (v == 1u) ? 0xFF000000u : 0xFFFFFFFFu;
            }
        }
    }
    wm_cursor_spans_free(&prev);
    wm_cursor_spans_free(&cur);
    wm_cursor_spans_free(&next);
}

static uint8_t *s_lin_to_srgb12 = NULL;
static uint8_t *s_hdr_aces_srgb_lut = NULL;
static double  *s_wm_srgb8_to_lin = NULL;
static bool    s_lin_to_srgb12_ready = false;

static void wm_ensure_srgb_lut(void);

static inline uint8_t wm_fast_srgb8_from_linear(double v) {
    if (!(v > 0.0)) return 0u;
    if (v >= 1.0) return 255u;
    if (__builtin_expect(!s_lin_to_srgb12_ready || !s_lin_to_srgb12, 0)) {
        double s = ipo_tf_from_linear(IPO_TF_SRGB, v, 100.0);
        int q = (int)(s * 255.0 + 0.5);
        return (uint8_t)(q < 0 ? 0 : (q > 255 ? 255 : q));
    }
    union { double d; uint64_t u64; } cv;
    cv.d = (v * 4096.0) + 6755399441055744.0;
    int idx = (int)(uint32_t)cv.u64;
    if (idx < 0) idx = 0;
    if (idx > 4096) idx = 4096;
    return s_lin_to_srgb12[idx];
}

static inline uint32_t wm_xrgb_blend_over(uint32_t bg, const ipo_rgba64f_t *src_lin_premul) {
    /* Blend linear premultiplied RGBA64F pixel over sRGB XRGB8888 pixel using LUTs */
    double a = src_lin_premul->a;
    if (!(a > 0.0)) return bg;
    if (a >= 1.0) {
        uint32_t ur = wm_fast_srgb8_from_linear(src_lin_premul->r);
        uint32_t ug = wm_fast_srgb8_from_linear(src_lin_premul->g);
        uint32_t ub = wm_fast_srgb8_from_linear(src_lin_premul->b);
        return 0xFF000000u | (ur << 16) | (ug << 8) | ub;
    }
    double inv_a = 1.0 - a;
    double br, bgc, bb;
    if (__builtin_expect(s_lin_to_srgb12_ready && s_wm_srgb8_to_lin != NULL, 1)) {
        br = s_wm_srgb8_to_lin[(bg >> 16) & 0xFFu];
        bgc = s_wm_srgb8_to_lin[(bg >> 8) & 0xFFu];
        bb = s_wm_srgb8_to_lin[bg & 0xFFu];
    } else {
        br = ipo_tf_to_linear(IPO_TF_SRGB, (double)((bg >> 16) & 0xFFu) / 255.0, 100.0);
        bgc = ipo_tf_to_linear(IPO_TF_SRGB, (double)((bg >> 8) & 0xFFu) / 255.0, 100.0);
        bb = ipo_tf_to_linear(IPO_TF_SRGB, (double)(bg & 0xFFu) / 255.0, 100.0);
    }
    uint32_t ur = wm_fast_srgb8_from_linear(src_lin_premul->r + br * inv_a);
    uint32_t ug = wm_fast_srgb8_from_linear(src_lin_premul->g + bgc * inv_a);
    uint32_t ub = wm_fast_srgb8_from_linear(src_lin_premul->b + bb * inv_a);
    return 0xFF000000u | (ur << 16) | (ug << 8) | ub;
}

typedef struct {
    const uint32_t      *src_xrgb;
    const ipo_rgba64f_t *src_hdr;
    uint32_t            *bb32;
    int                  surf_w, surf_h;
    int                  hw_w;
    int                  px, py, pw, ph;
    int                  dx0, dy0, span_w;
    bool                 same_size;
    const int32_t       *bx0, *bx1, *bwfx;
    int32_t              step_x, step_y;
    const int           *sx_lut;
} wm_comp_surf_ctx_t;

static void wm_comp_surf_hdr_strip(uint32_t start, uint32_t end, uint32_t cpu_id, void *raw_ctx) {
    (void)cpu_id;
    wm_comp_surf_ctx_t *p = (wm_comp_surf_ctx_t *)raw_ctx;
    for (uint32_t r = start; r < end; r++) {
        int y = p->dy0 + (int)r;
        int sy = p->same_size ? (y - p->py) : (int)(((int64_t)(y - p->py) * p->surf_h) / p->ph);
        if (sy >= p->surf_h) sy = p->surf_h - 1;
        uint32_t *drow = p->bb32 + (size_t)y * (size_t)p->hw_w + (size_t)p->dx0;
        const ipo_rgba64f_t *srow = p->src_hdr + (size_t)sy * (size_t)p->surf_w;
        for (int i = 0; i < p->span_w; i++) {
            int sx = p->same_size ? ((p->dx0 - p->px) + i)
                                  : (int)(((int64_t)((p->dx0 - p->px) + i) * p->surf_w) / p->pw);
            if (sx >= p->surf_w) sx = p->surf_w - 1;
            drow[i] = wm_xrgb_blend_over(drow[i], &srow[sx]);
        }
    }
}

static void wm_comp_surf_copy_strip(uint32_t start, uint32_t end, uint32_t cpu_id, void *raw_ctx) {
    (void)cpu_id;
    wm_comp_surf_ctx_t *p = (wm_comp_surf_ctx_t *)raw_ctx;
    int sx_off = p->dx0 - p->px;
    for (uint32_t r = start; r < end; r++) {
        int y = p->dy0 + (int)r;
        int sy = y - p->py;
        memcpy(p->bb32 + (size_t)y * (size_t)p->hw_w + (size_t)p->dx0,
               p->src_xrgb + (size_t)sy * (size_t)p->surf_w + (size_t)sx_off,
               (size_t)p->span_w * sizeof(uint32_t));
    }
}

static void wm_comp_surf_bilin_strip(uint32_t start, uint32_t end, uint32_t cpu_id, void *raw_ctx) {
    (void)cpu_id;
    wm_comp_surf_ctx_t *p = (wm_comp_surf_ctx_t *)raw_ctx;
    for (uint32_t r = start; r < end; r++) {
        int y = p->dy0 + (int)r;
        int32_t fy = (int32_t)(((int64_t)(y - p->py) * p->step_y) + (p->step_y >> 1) - 32768);
        if (fy < 0) fy = 0;
        int32_t iy0 = fy >> 16;
        int32_t iy1 = iy0 + 1;
        if (iy0 >= p->surf_h) iy0 = p->surf_h - 1;
        if (iy1 >= p->surf_h) iy1 = p->surf_h - 1;
        uint32_t wy1 = (uint32_t)((fy >> 8) & 255);
        uint32_t wy0 = 256u - wy1;
        const uint32_t *r0 = p->src_xrgb + (size_t)iy0 * (size_t)p->surf_w;
        const uint32_t *r1 = p->src_xrgb + (size_t)iy1 * (size_t)p->surf_w;
        uint32_t *drow = p->bb32 + (size_t)y * (size_t)p->hw_w + (size_t)p->dx0;
        for (int i = 0; i < p->span_w; i++) {
            int32_t x0i = p->bx0[i], x1i = p->bx1[i];
            uint32_t wx1 = (uint32_t)p->bwfx[i];
            uint32_t wx0 = 256u - wx1;
            uint32_t c00 = r0[x0i], c10 = r0[x1i], c01 = r1[x0i], c11 = r1[x1i];
            uint32_t rb0 = ((c00 & 0x00FF00FFu) * wx0 + (c10 & 0x00FF00FFu) * wx1) >> 8;
            uint32_t g0  = (((c00 >> 8) & 0xFFu) * wx0 + ((c10 >> 8) & 0xFFu) * wx1) >> 8;
            uint32_t rb1 = ((c01 & 0x00FF00FFu) * wx0 + (c11 & 0x00FF00FFu) * wx1) >> 8;
            uint32_t g1  = (((c01 >> 8) & 0xFFu) * wx0 + ((c11 >> 8) & 0xFFu) * wx1) >> 8;
            uint32_t rb  = (rb0 & 0x00FF00FFu) * wy0 + (rb1 & 0x00FF00FFu) * wy1;
            uint32_t gg  = g0 * wy0 + g1 * wy1;
            drow[i] = 0xFF000000u | ((rb >> 8) & 0x00FF00FFu) | (gg & 0x0000FF00u);
        }
    }
}

static void wm_comp_surf_nn_strip(uint32_t start, uint32_t end, uint32_t cpu_id, void *raw_ctx) {
    (void)cpu_id;
    wm_comp_surf_ctx_t *p = (wm_comp_surf_ctx_t *)raw_ctx;
    int prev_sy = -1;
    uint32_t *prev_drow = NULL;
    for (uint32_t r = start; r < end; r++) {
        int y = p->dy0 + (int)r;
        int sy = (int)(((int64_t)(y - p->py) * p->surf_h) / p->ph);
        if (sy >= p->surf_h) sy = p->surf_h - 1;
        uint32_t *drow = p->bb32 + (size_t)y * (size_t)p->hw_w + (size_t)p->dx0;
        if (sy == prev_sy && prev_drow) {
            memcpy(drow, prev_drow, (size_t)p->span_w * sizeof(uint32_t));
            continue;
        }
        const uint32_t *srow = p->src_xrgb + (size_t)sy * (size_t)p->surf_w;
        if (p->sx_lut) {
            for (int i = 0; i < p->span_w; i++) {
                drow[i] = srow[p->sx_lut[i]];
            }
        } else {
            for (int i = 0; i < p->span_w; i++) {
                int sx = (int)(((int64_t)((p->dx0 - p->px) + i) * p->surf_w) / p->pw);
                if (sx >= p->surf_w) sx = p->surf_w - 1;
                drow[i] = srow[sx];
            }
        }
        prev_sy = sy;
        prev_drow = drow;
    }
}

static void wm_composite_win_surface32(wm_window_t *win, uint32_t *bb32,
                                       int sw, int sh, int hw_w, int hw_h,
                                       int clip_x0, int clip_y0, int clip_x1, int clip_y1) {
    if (!win || !win->surf_active || !win->surf_xrgb || win->surf_w == 0u || win->surf_h == 0u) return;

    int px = 0, py = 0, pw = 0, ph = 0;
    wm_logical_to_phys_rect((int)win->x, (int)win->y, (int)win->w, (int)win->h,
                            sw, sh, hw_w, hw_h, &px, &py, &pw, &ph);
    if (pw <= 0 || ph <= 0) return;

    wm_window_t *fw = wm_get_focused();
    bool top_fs = (fw && fw->fullscreen && !fw->minimized && wm_window_is_visible_for_fg(fw));
    int max_py = top_fs ? hw_h : wm_log_to_phys_coord(wm_taskbar_y(sh), sh, hw_h);

    int dx0 = px < clip_x0 ? clip_x0 : px;
    int dy0 = py < clip_y0 ? clip_y0 : py;
    int dx1 = (px + pw > clip_x1) ? clip_x1 : (px + pw);
    int dy1 = (py + ph > clip_y1) ? clip_y1 : (py + ph);
    if (dy1 > max_py) dy1 = max_py;
    if (dx1 <= dx0 || dy1 <= dy0) return;

    int surf_w = (int)win->surf_w;
    int surf_h = (int)win->surf_h;
    int span_w = dx1 - dx0;
    int rows = dy1 - dy0;
    bool same_size = (surf_w == pw && surf_h == ph);
    bool do_par = ((uint64_t)span_w * (uint64_t)rows >= 16384ULL && rows >= 8 &&
                   smp_get_active_cpu_count() > 1u);

    wm_comp_surf_ctx_t ctx = {
        .src_xrgb = win->surf_xrgb,
        .src_hdr  = (const ipo_rgba64f_t *)win->surf_hdr,
        .bb32 = bb32,
        .surf_w = surf_w, .surf_h = surf_h,
        .hw_w = hw_w,
        .px = px, .py = py, .pw = pw, .ph = ph,
        .dx0 = dx0, .dy0 = dy0, .span_w = span_w,
        .same_size = same_size,
        .bx0 = NULL, .bx1 = NULL, .bwfx = NULL,
        .step_x = 0, .step_y = 0,
        .sx_lut = NULL
    };

    if (win->surf_has_alpha && win->surf_hdr) {
        wm_ensure_srgb_lut();
        if (do_par) smp_parallel_for((uint32_t)rows, 4u, wm_comp_surf_hdr_strip, &ctx);
        else wm_comp_surf_hdr_strip(0u, (uint32_t)rows, smp_get_current_cpu_id(), &ctx);
        return;
    }

    bool retro_up = (surf_w <= 640 && surf_h <= 500 &&
                     pw >= surf_w && ph >= surf_h &&
                     (pw * 4 >= surf_w * 5 || ph * 4 >= surf_h * 5));
    if (same_size) {
        if (do_par) smp_parallel_for((uint32_t)rows, 4u, wm_comp_surf_copy_strip, &ctx);
        else wm_comp_surf_copy_strip(0u, (uint32_t)rows, smp_get_current_cpu_id(), &ctx);
    } else if (win->surf_fmt_id != IPO_COLOR_FMT_INDEX8 && !retro_up &&
               surf_w >= 2 && surf_h >= 2 && pw > 0 && ph > 0) {
        /* Smooth bilinear 16.16 fixed-point resample when scaling 32bpp/HDR surfaces */
        static int32_t *s_bx0 = NULL, *s_bx1 = NULL, *s_bwfx = NULL;
        static size_t s_bx0_cap = 0u, s_bx1_cap = 0u, s_bfx_cap = 0u;
        bool use_bilin = kgrow_array((void **)&s_bx0, &s_bx0_cap, (size_t)span_w, sizeof(int32_t), 64u) &&
                         kgrow_array((void **)&s_bx1, &s_bx1_cap, (size_t)span_w, sizeof(int32_t), 64u) &&
                         kgrow_array((void **)&s_bwfx, &s_bfx_cap, (size_t)span_w, sizeof(int32_t), 64u);
        if (use_bilin) {
            int base_dx = dx0 - px;
            int32_t step_x = (int32_t)(((int64_t)surf_w << 16) / (int64_t)pw);
            int32_t step_y = (int32_t)(((int64_t)surf_h << 16) / (int64_t)ph);
            for (int i = 0; i < span_w; i++) {
                int32_t fx = (int32_t)(((int64_t)(base_dx + i) * step_x) + (step_x >> 1) - 32768);
                if (fx < 0) fx = 0;
                int32_t ix0 = fx >> 16;
                int32_t ix1 = ix0 + 1;
                if (ix0 >= surf_w) ix0 = surf_w - 1;
                if (ix1 >= surf_w) ix1 = surf_w - 1;
                s_bx0[i]  = ix0;
                s_bx1[i]  = ix1;
                s_bwfx[i] = (fx >> 8) & 255;
            }
            ctx.bx0 = s_bx0; ctx.bx1 = s_bx1; ctx.bwfx = s_bwfx;
            ctx.step_x = step_x; ctx.step_y = step_y;
            if (do_par) smp_parallel_for((uint32_t)rows, 4u, wm_comp_surf_bilin_strip, &ctx);
            else wm_comp_surf_bilin_strip(0u, (uint32_t)rows, smp_get_current_cpu_id(), &ctx);
        } else {
            if (do_par) smp_parallel_for((uint32_t)rows, 4u, wm_comp_surf_nn_strip, &ctx);
            else wm_comp_surf_nn_strip(0u, (uint32_t)rows, smp_get_current_cpu_id(), &ctx);
        }
    } else {
        static int *s_sx_lut = NULL;
        static size_t s_sx_lut_cap = 0u;
        bool use_lut = kgrow_array((void **)&s_sx_lut, &s_sx_lut_cap, (size_t)span_w, sizeof(int), 64u);
        if (use_lut) {
            int base_dx = dx0 - px;
            for (int i = 0; i < span_w; i++) {
                int sx = (int)(((int64_t)(base_dx + i) * surf_w) / pw);
                if (sx >= surf_w) sx = surf_w - 1;
                s_sx_lut[i] = sx;
            }
            ctx.sx_lut = s_sx_lut;
        }
        if (do_par) smp_parallel_for((uint32_t)rows, 4u, wm_comp_surf_nn_strip, &ctx);
        else wm_comp_surf_nn_strip(0u, (uint32_t)rows, smp_get_current_cpu_id(), &ctx);
    }
}

static void wm_expand_outside_client_8to32(const uint8_t *bb8, int sw, int sh,
                                           uint32_t *bb32, int hw_w, int hw_h,
                                           int ix0, int iy0, int ix1, int iy1,
                                           int cx0, int cy0, int cx1, int cy1) {
    if (!bb8 || ix1 <= ix0 || iy1 <= iy0) return;
    if (cx1 <= cx0 || cy1 <= cy0) {
        wm_expand_rect_8to32(bb8, sw, sh, bb32, hw_w, hw_h, ix0, iy0, ix1, iy1);
        return;
    }
    if (cy0 > iy0) {
        wm_expand_rect_8to32(bb8, sw, sh, bb32, hw_w, hw_h, ix0, iy0, ix1, cy0);
    }
    if (cy1 < iy1) {
        wm_expand_rect_8to32(bb8, sw, sh, bb32, hw_w, hw_h, ix0, cy1, ix1, iy1);
    }
    int mid_y0 = cy0 > iy0 ? cy0 : iy0;
    int mid_y1 = cy1 < iy1 ? cy1 : iy1;
    if (mid_y1 > mid_y0) {
        if (cx0 > ix0) {
            wm_expand_rect_8to32(bb8, sw, sh, bb32, hw_w, hw_h, ix0, mid_y0, cx0, mid_y1);
        }
        if (cx1 < ix1) {
            wm_expand_rect_8to32(bb8, sw, sh, bb32, hw_w, hw_h, cx1, mid_y0, ix1, mid_y1);
        }
    }
}

static void wm_win_decor_phys_rect(const wm_window_t *w, int sw, int sh, int hw_w, int hw_h,
                                   int *ox, int *oy, int *ow, int *oh) {
    int lx = (int)w->x;
    int ly = (int)w->y;
    int lw = (int)w->w;
    int lh = (int)w->h;
    if (!w->fullscreen && w->decor_style != WM_DECOR_NONE) {
        if (w->decor_style == WM_DECOR_THIN) {
            lx -= 1; ly -= 1; lw += 2; lh += 2;
        } else {
            lx -= 2; ly -= (TITLEBAR_H + 2); lw += 4; lh += (TITLEBAR_H + 4);
        }
    }
    wm_logical_to_phys_rect(lx, ly, lw, lh, sw, sh, hw_w, hw_h, ox, oy, ow, oh);
}

typedef struct {
    uint32_t *bb32;
    int       hw_w;
    int       rx0, ry0, rx1;
    uint32_t  c;
} wm_fill32_ctx_t;

static void wm_fill32_strip(uint32_t start, uint32_t end, uint32_t cpu_id, void *raw_ctx) {
    (void)cpu_id;
    wm_fill32_ctx_t *p = (wm_fill32_ctx_t *)raw_ctx;
    for (uint32_t r = start; r < end; r++) {
        uint32_t *row = p->bb32 + (size_t)(p->ry0 + (int)r) * (size_t)p->hw_w;
        for (int x = p->rx0; x < p->rx1; x++) {
            row[x] = p->c;
        }
    }
}

static void wm_fill_rect32(uint32_t *bb32, int hw_w, int hw_h,
                           int rx0, int ry0, int rx1, int ry1, uint32_t c) {
    if (rx0 < 0) rx0 = 0;
    if (ry0 < 0) ry0 = 0;
    if (rx1 > hw_w) rx1 = hw_w;
    if (ry1 > hw_h) ry1 = hw_h;
    if (rx1 <= rx0 || ry1 <= ry0) return;
    int rows = ry1 - ry0;
    wm_fill32_ctx_t ctx = { .bb32 = bb32, .hw_w = hw_w, .rx0 = rx0, .ry0 = ry0, .rx1 = rx1, .c = c };
    if ((uint64_t)(rx1 - rx0) * (uint64_t)rows >= 16384ULL && rows >= 8 && smp_get_active_cpu_count() > 1u) {
        smp_parallel_for((uint32_t)rows, 4u, wm_fill32_strip, &ctx);
    } else {
        wm_fill32_strip(0u, (uint32_t)rows, smp_get_current_cpu_id(), &ctx);
    }
}

static void wm_blit_win8_into_bb8(const wm_window_t *win, uint8_t *bb8, int bw, int bh, int max_y) {
    wm_blit_win8_client(win, bb8, bw, bh, max_y);
}

static void wm_composite_rect32(uint8_t *bb8, uint32_t *bb32,
                                int sw, int sh, int hw_w, int hw_h,
                                wm_window_t *start_win, bool clear_desktop,
                                int rx0, int ry0, int rx1, int ry1) {
    if (!bb8 || !bb32) return;
    wm_window_t *fw = wm_get_focused();
    bool top_fs = (fw && fw->fullscreen && !fw->minimized && wm_window_is_visible_for_fg(fw));
    int max_y8 = top_fs ? sh : wm_taskbar_y(sh);
    int max_py = top_fs ? hw_h : wm_log_to_phys_coord(max_y8, sh, hw_h);

    if (rx0 < 0) rx0 = 0;
    if (ry0 < 0) ry0 = 0;
    if (rx1 > hw_w) rx1 = hw_w;
    if (ry1 > max_py) ry1 = max_py;
    if (rx1 <= rx0 || ry1 <= ry0) return;

    const uint32_t *pal = vga_gfx_get_palette_xrgb8888();
    if (!pal) return;
    if (clear_desktop) {
        wm_fill_rect32(bb32, hw_w, hw_h, rx0, ry0, rx1, ry1, pal[WIN_CLR_DESKTOP]);
    }

    for (wm_window_t *w = start_win ? start_win : wm_head; w; w = w->next) {
        if (!wm_window_is_visible_for_fg(w) || w->minimized) continue;
        if (top_fs && w != fw) continue;

        int ox = 0, oy = 0, ow = 0, oh = 0;
        wm_win_decor_phys_rect(w, sw, sh, hw_w, hw_h, &ox, &oy, &ow, &oh);
        int ix0 = ox > rx0 ? ox : rx0;
        int iy0 = oy > ry0 ? oy : ry0;
        int ix1 = (ox + ow) < rx1 ? (ox + ow) : rx1;
        int iy1 = (oy + oh) < ry1 ? (oy + oh) : ry1;
        if (ix1 <= ix0 || iy1 <= iy0) continue;

        int px = 0, py = 0, pw = 0, ph = 0;
        wm_logical_to_phys_rect((int)w->x, (int)w->y, (int)w->w, (int)w->h,
                                sw, sh, hw_w, hw_h, &px, &py, &pw, &ph);
        int cx0 = px > ix0 ? px : ix0;
        int cy0 = py > iy0 ? py : iy0;
        int cx1 = (px + pw) < ix1 ? (px + pw) : ix1;
        int cy1 = (py + ph) < iy1 ? (py + ph) : iy1;

        bool has_decor_in_rect = (ix0 < cx0 || ix1 > cx1 || iy0 < cy0 || iy1 > cy1 ||
                                  cx1 <= cx0 || cy1 <= cy0);

        if (w->surf_active) {
            if (has_decor_in_rect) {
                draw_decorations(w, bb8, sw, sh);
                wm_expand_outside_client_8to32(bb8, sw, sh, bb32, hw_w, hw_h,
                                               ix0, iy0, ix1, iy1, cx0, cy0, cx1, cy1);
            }
            if (cx1 > cx0 && cy1 > cy0) {
                wm_composite_win_surface32(w, bb32, sw, sh, hw_w, hw_h, cx0, cy0, cx1, cy1);
            }
        } else {
            bool has_mask = (w->shape_mask && w->mask_w == w->w && w->mask_h == w->h);
            const uint32_t *wpal = w->has_custom_palette ? w->palette_xrgb : pal;
            if (has_mask || w->has_custom_palette) {
                if (has_decor_in_rect) {
                    draw_decorations(w, bb8, sw, sh);
                    wm_expand_outside_client_8to32(bb8, sw, sh, bb32, hw_w, hw_h,
                                                   ix0, iy0, ix1, iy1, cx0, cy0, cx1, cy1);
                }
                if (cx1 > cx0 && cy1 > cy0 && w->framebuf && w->w > 0 && w->h > 0 && pw > 0 && ph > 0) {
                    int lw_w = (int)w->w;
                    int lw_h = (int)w->h;
                    for (int y = cy0; y < cy1; y++) {
                        int sy = (int)(((int64_t)(y - py) * (int64_t)lw_h) / (int64_t)ph);
                        if (sy < 0) sy = 0;
                        if (sy >= lw_h) sy = lw_h - 1;
                        size_t sbase = (size_t)sy * (size_t)lw_w;
                        uint32_t *drow = bb32 + (size_t)y * (size_t)hw_w;
                        for (int x = cx0; x < cx1; x++) {
                            int sx = (int)(((int64_t)(x - px) * (int64_t)lw_w) / (int64_t)pw);
                            if (sx < 0) sx = 0;
                            if (sx >= lw_w) sx = lw_w - 1;
                            if (!has_mask || w->shape_mask[sbase + (size_t)sx]) {
                                drow[x] = wpal[w->framebuf[sbase + (size_t)sx]];
                            }
                        }
                    }
                }
            } else {
                wm_blit_win8_into_bb8(w, bb8, sw, sh, max_y8);
                if (has_decor_in_rect) {
                    draw_decorations(w, bb8, sw, sh);
                }
                wm_expand_rect_8to32(bb8, sw, sh, bb32, hw_w, hw_h, ix0, iy0, ix1, iy1);
            }
        }
    }
}

static inline double wm_aces_curve(double x) {
    if (x <= 0.0) return 0.0;
    double n = x * (2.51 * x + 0.03);
    double d = x * (2.43 * x + 0.59) + 0.14;
    double y = n / d;
    return (y < 0.0) ? 0.0 : ((y > 1.0) ? 1.0 : y);
}

static spinlock_t s_wm_lut_lock = {0};

static void wm_ensure_srgb_lut(void) {
    if (__atomic_load_n(&s_lin_to_srgb12_ready, __ATOMIC_ACQUIRE)) return;
    ipo_reg_t lfl = spin_lock_irqsave(&s_wm_lut_lock);
    if (s_lin_to_srgb12_ready) {
        spin_unlock_irqrestore(&s_wm_lut_lock, lfl);
        return;
    }
    if (!s_lin_to_srgb12) s_lin_to_srgb12 = (uint8_t *)kmalloc(4097u);
    if (!s_hdr_aces_srgb_lut) s_hdr_aces_srgb_lut = (uint8_t *)kmalloc(32u * 256u);
    if (!s_wm_srgb8_to_lin) s_wm_srgb8_to_lin = (double *)kmalloc(256u * sizeof(double));
    if (!s_lin_to_srgb12 || !s_hdr_aces_srgb_lut || !s_wm_srgb8_to_lin) {
        spin_unlock_irqrestore(&s_wm_lut_lock, lfl);
        return;
    }
    for (int i = 0; i < 256; i++) {
        s_wm_srgb8_to_lin[i] = ipo_tf_to_linear(IPO_TF_SRGB, (double)i / 255.0, 100.0);
    }
    for (int i = 0; i <= 4096; i++) {
        double lin = (double)i / 4096.0;
        double s = ipo_tf_from_linear(IPO_TF_SRGB, lin, 100.0);
        int q = (int)(s * 255.0 + 0.5);
        if (q < 0) q = 0;
        if (q > 255) q = 255;
        s_lin_to_srgb12[i] = (uint8_t)q;
    }
    /* Build 32-octave log-HDR ACES+sRGB LUT for IEEE 754 binary64 [2^-16 .. 2^15] */
    for (uint32_t e = 0u; e < 32u; e++) {
        uint64_t exp_bits = (uint64_t)(e + 1007u) << 52;
        for (uint32_t m = 0u; m < 256u; m++) {
            union { uint64_t u; double d; } cv;
            cv.u = exp_bits | ((uint64_t)m << 44) | (1ULL << 43);
            double tm = wm_aces_curve(cv.d);
            double sr = ipo_tf_from_linear(IPO_TF_SRGB, tm, 100.0);
            int q = (int)(sr * 255.0 + 0.5);
            if (q < 0) q = 0; else if (q > 255) q = 255;
            s_hdr_aces_srgb_lut[e * 256u + m] = (uint8_t)q;
        }
    }
    __atomic_store_n(&s_lin_to_srgb12_ready, true, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&s_wm_lut_lock, lfl);
}

static inline uint8_t wm_fast_aces_srgb8_f64_ptr(const double *px) {
    if (__builtin_expect(!s_lin_to_srgb12_ready || !s_hdr_aces_srgb_lut, 0)) {
        double v = *px;
        if (!(v > 0.0)) return 0u;
        if (v == (1.0 / 0.0)) return 255u;
        double tm = wm_aces_curve(v);
        double sr = ipo_tf_from_linear(IPO_TF_SRGB, tm, 100.0);
        int q = (int)(sr * 255.0 + 0.5);
        return (uint8_t)(q < 0 ? 0 : (q > 255 ? 255 : q));
    }
    const uint32_t *w = (const uint32_t *)(const void *)px;
    uint32_t hi = w[1];
    uint32_t idx = (hi >> 12) - (1007u << 8);
    if (__builtin_expect(idx < 8192u, 1)) {
        return ((const uint8_t *)s_hdr_aces_srgb_lut)[idx];
    }
    if ((hi & 0x80000000u) != 0u) return 0u;
    uint32_t exp = hi >> 20;
    if (exp < 1007u) return 0u;
    if (exp == 0x7FFu) {
        return ((hi & 0xFFFFFu) != 0u || w[0] != 0u) ? 0u : 255u;
    }
    return 255u;
}

static bool wm_sync_hw_cursor(int sw, int sh, int hw_w, int hw_h,
                              int cx, int cy, bool visible) {
    if (!virtio_gpu_cursor_supported() || sw <= 0 || sh <= 0 || hw_w <= 0 || hw_h <= 0) {
        s_hw_cursor_active = false;
        return false;
    }
    int cw = 0, ch = 0;
    const uint8_t *bmp = wm_cursor_prepare_sampler(&cw, &ch);
    if (!bmp || cw <= 0 || ch <= 0 || cw > 64 || ch > 64) {
        if (s_hw_cursor_active) {
            (void)virtio_gpu_cursor_move(0, 0, false);
            s_hw_cursor_active = false;
        }
        return false;
    }
    if (!s_hw_cursor_active || s_hw_cursor_w != (uint32_t)cw || s_hw_cursor_h != (uint32_t)ch ||
        s_hw_cursor_sw != sw || s_hw_cursor_sh != sh ||
        s_hw_cursor_hw_w != hw_w || s_hw_cursor_hw_h != hw_h) {
        static uint32_t s_cur_argb[64u * 64u];
        memset(s_cur_argb, 0, sizeof(s_cur_argb));
        for (int r = 0; r < ch; r++) {
            for (int c = 0; c < cw; c++) {
                uint8_t v = bmp[(size_t)r * (size_t)cw + (size_t)c];
                if (!v) continue;
                s_cur_argb[(size_t)r * 64u + (size_t)c] =
                    (v == 1u) ? 0xFF000000u : ((v == 2u) ? 0xFFFFFFFFu : 0xFFD4DCE6u);
            }
        }
        if (!virtio_gpu_cursor_set_image(s_cur_argb, 0u, 0u)) {
            s_hw_cursor_active = false;
            return false;
        }
        s_hw_cursor_w = (uint32_t)cw;
        s_hw_cursor_h = (uint32_t)ch;
        s_hw_cursor_sw = sw;
        s_hw_cursor_sh = sh;
        s_hw_cursor_hw_w = hw_w;
        s_hw_cursor_hw_h = hw_h;
        s_hw_cursor_active = true;
    }
    int px = wm_log_to_phys_coord(cx, sw, hw_w);
    int py = wm_log_to_phys_coord(cy, sh, hw_h);
    return virtio_gpu_cursor_move(px, py, visible);
}

static bool wm_try_present_3d_compositor(uint32_t *bb32, int hw_w, int hw_h, int max_py, bool top_fs) {
    if (!virtio_gpu_wm_3d_compositor_ready()) return false;
    bool any_3d = false;
    int vis_cap = 0;
    for (wm_window_t *w = wm_head; w; w = w->next) {
        if (!wm_window_is_visible_for_fg(w) || w->minimized) continue;
        if (top_fs && w != wm_get_focused()) continue;
        if (w->gpu_res_valid && w->gpu_res_id != 0u) any_3d = true;
        vis_cap++;
    }
    if (!any_3d || vis_cap <= 0) return false;
    static wm_window_t **s_vis_3d = NULL;
    static size_t s_vis_3d_cap = 0u;
    if (!kgrow_array((void **)&s_vis_3d, &s_vis_3d_cap, (size_t)vis_cap, sizeof(wm_window_t *), 16u)) {
        return false;
    }
    int vc = 0;
    for (wm_window_t *w = wm_head; w; w = w->next) {
        if (!wm_window_is_visible_for_fg(w) || w->minimized) continue;
        if (top_fs && w != wm_get_focused()) continue;
        s_vis_3d[vc++] = w;
    }
    return virtio_gpu_wm_present_3d_window(bb32, hw_w, hw_h, s_vis_3d, vc, max_py, top_fs);
}

static void wm_render_frame32(int sw, int sh, int hw_w, int hw_h,
                              int cursor_x, int cursor_y, bool blit_hw) {
    uint8_t *bb8 = wm_get_backbuf(sw, sh);
    uint32_t *bb32 = wm_get_backbuf32(hw_w, hw_h);
    if (!bb8 || !bb32) return;

    bool hide_cursor = wm_is_cursor_hidden_at(cursor_x, cursor_y);
    bool use_hw_cur = blit_hw && virtio_gpu_cursor_supported();
    if (sw != s_last_rendered_sw || sh != s_last_rendered_sh ||
        hw_w != s_wm_backbuf32_w || hw_h != s_wm_backbuf32_h) {
        wm_surface_dirty = true;
    }

    wm_window_t *fw = wm_get_focused();
    bool top_fs = (fw && fw->fullscreen && !fw->minimized && wm_window_is_visible_for_fg(fw));
    int max_y8 = top_fs ? sh : wm_taskbar_y(sh);
    int max_py = top_fs ? hw_h : wm_log_to_phys_coord(max_y8, sh, hw_h);

    if (wm_surface_dirty) {
        s_hw_direct_active = false;
        s_hw_patch_valid = false;
        s_cursor_patch_valid = false;
        s_cursor_patch32_valid = false;
        if (!top_fs) {
            memset(bb8, WIN_CLR_DESKTOP, (size_t)sw * (size_t)sh);
        }
        wm_composite_rect32(bb8, bb32, sw, sh, hw_w, hw_h, wm_head, true, 0, 0, hw_w, max_py);
        if (!top_fs) {
            draw_taskbar(bb8, sw, sh);
            wm_expand_rect_8to32(bb8, sw, sh, bb32, hw_w, hw_h, 0, max_py, hw_w, hw_h);
        }
        for (wm_window_t *w = wm_head; w; w = w->next) {
            w->surf_dirty_only = false;
            w->client8_dirty = false;
            w->gpu_dirty = false;
        }
        wm_surface_dirty = false;
        s_taskbar_dirty = false;
        s_marquee_dirty = false;
        s_last_rendered_sw = sw;
        s_last_rendered_sh = sh;
        s_wm_backbuf32_w = hw_w;
        s_wm_backbuf32_h = hw_h;
        s_wm_composites++;

        bool hw_cur_ok = use_hw_cur ? wm_sync_hw_cursor(sw, sh, hw_w, hw_h, cursor_x, cursor_y, !hide_cursor) : false;
        if (!hw_cur_ok && !hide_cursor) {
            wm_cursor_patch32_save_and_draw(bb32, sw, sh, hw_w, hw_h, cursor_x, cursor_y);
        }
        s_last_cursor_x = cursor_x;
        s_last_cursor_y = cursor_y;
        s_last_cursor_hidden = hide_cursor;
        if (blit_hw) {
            if (!wm_try_present_3d_compositor(bb32, hw_w, hw_h, max_py, top_fs)) {
                vga_gfx_blit_xrgb8888_hardware(bb32, hw_w, hw_h, hw_w, false);
            }
        }
        return;
    }

    /* Fast incremental window surface / client8 / taskbar update + cursor handling */
    bool had_old_cur32 = s_cursor_patch32_valid;
    int ox0 = s_cursor_patch32_x;
    int oy0 = s_cursor_patch32_y;
    int ox1 = ox0 + s_cursor_patch32_w;
    int oy1 = oy0 + s_cursor_patch32_h;

    bool any_surf_dirty = false;
    bool any_gpu_dirty = false;
    int ux0 = hw_w, uy0 = hw_h, ux1 = 0, uy1 = 0;
    for (wm_window_t *w = wm_head; w; w = w->next) {
        if (w->gpu_dirty) {
            w->gpu_dirty = false;
            if (wm_window_is_visible_for_fg(w) && !w->minimized && (!top_fs || w == fw)) {
                any_gpu_dirty = true;
            }
        }
        bool do_surf = w->surf_dirty_only;
        bool do_cli8 = w->client8_dirty;
        if (!do_surf && !do_cli8) continue;
        w->surf_dirty_only = false;
        w->client8_dirty = false;
        if (!wm_window_is_visible_for_fg(w) || w->minimized) continue;
        if (top_fs && w != fw) continue;

        int px = 0, py = 0, pw = 0, ph = 0;
        wm_logical_to_phys_rect((int)w->x, (int)w->y, (int)w->w, (int)w->h,
                                sw, sh, hw_w, hw_h, &px, &py, &pw, &ph);
        int sx0 = px, sy0 = py, sx1 = px + pw, sy1 = py + ph;
        if (do_surf && !do_cli8 && w->surf_active &&
            w->surf_w > 0u && w->surf_h > 0u &&
            w->surf_dirty_x1 > w->surf_dirty_x0 &&
            w->surf_dirty_y1 > w->surf_dirty_y0) {
            int sw_s = (int)w->surf_w;
            int sh_s = (int)w->surf_h;
            sx0 = px + (int)(((int64_t)w->surf_dirty_x0 * pw) / sw_s) - 2;
            sy0 = py + (int)(((int64_t)w->surf_dirty_y0 * ph) / sh_s) - 2;
            sx1 = px + (int)(((int64_t)w->surf_dirty_x1 * pw + sw_s - 1) / sw_s) + 2;
            sy1 = py + (int)(((int64_t)w->surf_dirty_y1 * ph + sh_s - 1) / sh_s) + 2;
            if (sx0 < px) sx0 = px;
            if (sy0 < py) sy0 = py;
            if (sx1 > px + pw) sx1 = px + pw;
            if (sy1 > py + ph) sy1 = py + ph;
        }
        int rx0 = sx0 < 0 ? 0 : sx0;
        int ry0 = sy0 < 0 ? 0 : sy0;
        int rx1 = (sx1 > hw_w) ? hw_w : sx1;
        int ry1 = (sy1 > max_py) ? max_py : sy1;
        if (rx1 <= rx0 || ry1 <= ry0) continue;

        if (!any_surf_dirty) {
            wm_cursor_patch32_restore(bb32, hw_w, hw_h);
            any_surf_dirty = true;
        }
        bool need_bg = (w->surf_active && w->surf_has_alpha) ||
                       (!w->surf_active && w->shape_mask != NULL);
        wm_composite_rect32(bb8, bb32, sw, sh, hw_w, hw_h,
                            need_bg ? wm_head : w, need_bg, rx0, ry0, rx1, ry1);
        if (rx0 < ux0) ux0 = rx0;
        if (ry0 < uy0) uy0 = ry0;
        if (rx1 > ux1) ux1 = rx1;
        if (ry1 > uy1) uy1 = ry1;
    }

    if (s_taskbar_dirty) {
        s_taskbar_dirty = false;
        if (!top_fs) {
            if (!any_surf_dirty) {
                wm_cursor_patch32_restore(bb32, hw_w, hw_h);
                any_surf_dirty = true;
            }
            int tb_py0 = max_py;
            if (tb_py0 < 0) tb_py0 = 0;
            if (tb_py0 < hw_h) {
                draw_taskbar(bb8, sw, sh);
                wm_expand_rect_8to32(bb8, sw, sh, bb32, hw_w, hw_h, 0, tb_py0, hw_w, hw_h);
                if (0 < ux0) ux0 = 0;
                if (tb_py0 < uy0) uy0 = tb_py0;
                if (hw_w > ux1) ux1 = hw_w;
                if (hw_h > uy1) uy1 = hw_h;
            }
        }
    }

    if (s_marquee_dirty) {
        s_marquee_dirty = false;
        if (!top_fs) {
            for (wm_window_t *w = wm_head; w; w = w->next) {
                if (!wm_window_is_visible_for_fg(w) || w->minimized || w->fullscreen || !w->title) continue;
                if (w->decor_style != WM_DECOR_DEFAULT) continue;
                if (!any_surf_dirty) {
                    wm_cursor_patch32_restore(bb32, hw_w, hw_h);
                    any_surf_dirty = true;
                }
                int rx0 = 0, ry0 = 0, rw = 0, rh = 0;
                wm_logical_to_phys_rect((int)w->x, (int)w->y - TITLEBAR_H, (int)w->w, TITLEBAR_H,
                                        sw, sh, hw_w, hw_h, &rx0, &ry0, &rw, &rh);
                int rx1 = rx0 + rw, ry1 = ry0 + rh;
                if (rx0 < 0) rx0 = 0;
                if (ry0 < 0) ry0 = 0;
                if (rx1 > hw_w) rx1 = hw_w;
                if (ry1 > max_py) ry1 = max_py;
                if (rx1 > rx0 && ry1 > ry0) {
                    wm_composite_rect32(bb8, bb32, sw, sh, hw_w, hw_h, w, false, rx0, ry0, rx1, ry1);
                    if (rx0 < ux0) ux0 = rx0;
                    if (ry0 < uy0) uy0 = ry0;
                    if (rx1 > ux1) ux1 = rx1;
                    if (ry1 > uy1) uy1 = ry1;
                }
            }
        }
    }

    bool cursor_moved = (cursor_x != s_last_cursor_x ||
                         cursor_y != s_last_cursor_y ||
                         hide_cursor != s_last_cursor_hidden);
    if (!any_surf_dirty && !any_gpu_dirty && !cursor_moved) return;

    if (!any_surf_dirty && !any_gpu_dirty && use_hw_cur && !had_old_cur32) {
        if (wm_sync_hw_cursor(sw, sh, hw_w, hw_h, cursor_x, cursor_y, !hide_cursor)) {
            s_last_cursor_x = cursor_x;
            s_last_cursor_y = cursor_y;
            s_last_cursor_hidden = hide_cursor;
            return;
        }
    }

    if (!any_surf_dirty && !any_gpu_dirty && hide_cursor && s_last_cursor_hidden) {
        s_last_cursor_x = cursor_x;
        s_last_cursor_y = cursor_y;
        return;
    }

    if (!any_surf_dirty && s_cursor_patch32_valid) {
        wm_cursor_patch32_restore(bb32, hw_w, hw_h);
    }

    bool hw_cur_ok = use_hw_cur ? wm_sync_hw_cursor(sw, sh, hw_w, hw_h, cursor_x, cursor_y, !hide_cursor) : false;
    int nx0 = 0, ny0 = 0, nx1 = 0, ny1 = 0;
    if (!hw_cur_ok && !hide_cursor) {
        wm_cursor_patch32_save_and_draw(bb32, sw, sh, hw_w, hw_h, cursor_x, cursor_y);
        if (s_cursor_patch32_valid) {
            nx0 = s_cursor_patch32_x;
            ny0 = s_cursor_patch32_y;
            nx1 = nx0 + s_cursor_patch32_w;
            ny1 = ny0 + s_cursor_patch32_h;
        }
    }

    s_last_cursor_x = cursor_x;
    s_last_cursor_y = cursor_y;
    s_last_cursor_hidden = hide_cursor;

    if (blit_hw) {
        if (wm_try_present_3d_compositor(bb32, hw_w, hw_h, max_py, top_fs)) {
            return;
        }
        if (ux0 < 0) ux0 = 0;
        if (uy0 < 0) uy0 = 0;
        if (ux1 > hw_w) ux1 = hw_w;
        if (uy1 > hw_h) uy1 = hw_h;
        bool has_u = (ux1 > ux0 && uy1 > uy0);
        if (has_u) {
            vga_gfx_blit_xrgb8888_rect(bb32, hw_w, hw_h, hw_w, false,
                                       ux0, uy0, ux1 - ux0, uy1 - uy0);
        }
        if (had_old_cur32 && (!has_u || ox0 < ux0 || oy0 < uy0 || ox1 > ux1 || oy1 > uy1)) {
            int bx0 = ox0 < 0 ? 0 : ox0, by0 = oy0 < 0 ? 0 : oy0;
            int bx1 = ox1 > hw_w ? hw_w : ox1, by1 = oy1 > hw_h ? hw_h : oy1;
            if (bx1 > bx0 && by1 > by0) {
                vga_gfx_blit_xrgb8888_rect(bb32, hw_w, hw_h, hw_w, false,
                                           bx0, by0, bx1 - bx0, by1 - by0);
            }
        }
        if (nx1 > nx0 && ny1 > ny0 && (!has_u || nx0 < ux0 || ny0 < uy0 || nx1 > ux1 || ny1 > uy1)) {
            int bx0 = nx0 < 0 ? 0 : nx0, by0 = ny0 < 0 ? 0 : ny0;
            int bx1 = nx1 > hw_w ? hw_w : nx1, by1 = ny1 > hw_h ? hw_h : ny1;
            if (bx1 > bx0 && by1 > by0) {
                vga_gfx_blit_xrgb8888_rect(bb32, hw_w, hw_h, hw_w, false,
                                           bx0, by0, bx1 - bx0, by1 - by0);
            }
        }
    }
}

typedef struct {
    const uint8_t      *src_bytes;
    uint32_t            stride;
    uint32_t           *dst_xrgb;
    ipo_rgba64f_t      *hdr_dst;
    int                 w;
    int                 conv_x0, conv_y0, conv_x1;
    uint32_t            tm;
    double              exposure;
    bool                has_alpha;
    uint8_t             alpha_mode;
    ipo_pixel_format_t  src_fmt;
    ipo_pixel_format_t  xrgb_fmt;
    const uint32_t     *pal32;
    volatile uint32_t   need_hdr;
    volatile uint32_t   any_translucent;
} wm_pres_ctx_t;

static void wm_pres_aces_strip(uint32_t start, uint32_t end, uint32_t cpu_id, void *raw_ctx) {
    (void)cpu_id;
    wm_pres_ctx_t *p = (wm_pres_ctx_t *)raw_ctx;
    for (uint32_t r = start; r < end; r++) {
        int y = p->conv_y0 + (int)r;
        const ipo_rgba64f_t *srow = (const ipo_rgba64f_t *)(p->src_bytes + (size_t)y * p->stride);
        uint32_t *drow = p->dst_xrgb + (size_t)y * (size_t)p->w;
        for (int x = p->conv_x0; x < p->conv_x1; x++) {
            if (p->has_alpha &&
                __builtin_expect(*(const uint64_t *)&srow[x].a != 0x3FF0000000000000ULL, 0) &&
                !(srow[x].a >= 0.999)) {
                __atomic_store_n(&p->need_hdr, 1u, __ATOMIC_RELEASE);
                return;
            }
            uint8_t ur = wm_fast_aces_srgb8_f64_ptr(&srow[x].r);
            uint8_t ug = wm_fast_aces_srgb8_f64_ptr(&srow[x].g);
            uint8_t ub = wm_fast_aces_srgb8_f64_ptr(&srow[x].b);
            drow[x] = 0xFF000000u | ((uint32_t)ur << 16) | ((uint32_t)ug << 8) | (uint32_t)ub;
        }
    }
}

static void wm_pres_f64_strip(uint32_t start, uint32_t end, uint32_t cpu_id, void *raw_ctx) {
    (void)cpu_id;
    wm_pres_ctx_t *p = (wm_pres_ctx_t *)raw_ctx;
    for (uint32_t r_idx = start; r_idx < end; r_idx++) {
        int y = p->conv_y0 + (int)r_idx;
        const ipo_rgba64f_t *srow = (const ipo_rgba64f_t *)(p->src_bytes + (size_t)y * p->stride);
        uint32_t *drow = p->dst_xrgb + (size_t)y * (size_t)p->w;
        for (int x = p->conv_x0; x < p->conv_x1; x++) {
            double r = srow[x].r * p->exposure;
            double g = srow[x].g * p->exposure;
            double b = srow[x].b * p->exposure;
            double a = srow[x].a;
            double ac = (a > 0.0) ? ((a >= 1.0) ? 1.0 : a) : 0.0;
            if (!p->hdr_dst && p->has_alpha &&
                __builtin_expect(*(const uint64_t *)&srow[x].a != 0x3FF0000000000000ULL, 0) &&
                !(ac >= 0.999)) {
                __atomic_store_n(&p->need_hdr, 1u, __ATOMIC_RELEASE);
                return;
            }
            if (p->alpha_mode == IPO_ALPHA_PREMULTIPLIED && ac > 1e-12 && ac < 1.0) {
                double inv_a = 1.0 / ac;
                r *= inv_a; g *= inv_a; b *= inv_a;
            }
            if (p->tm == IPO_TONEMAP_ACES) {
                r = wm_aces_curve(r);
                g = wm_aces_curve(g);
                b = wm_aces_curve(b);
            } else if (p->tm == IPO_TONEMAP_REINHARD) {
                r = (r > 0.0) ? (r / (1.0 + r)) : 0.0;
                g = (g > 0.0) ? (g / (1.0 + g)) : 0.0;
                b = (b > 0.0) ? (b / (1.0 + b)) : 0.0;
            } else if (p->tm == IPO_TONEMAP_CLAMP) {
                r = (r > 0.0) ? ((r < 1.0) ? r : 1.0) : 0.0;
                g = (g > 0.0) ? ((g < 1.0) ? g : 1.0) : 0.0;
                b = (b > 0.0) ? ((b < 1.0) ? b : 1.0) : 0.0;
            }
            if (p->hdr_dst) {
                size_t idx = (size_t)y * (size_t)p->w + (size_t)x;
                if (ac < 0.999) __atomic_store_n(&p->any_translucent, 1u, __ATOMIC_RELAXED);
                p->hdr_dst[idx].r = r * ac;
                p->hdr_dst[idx].g = g * ac;
                p->hdr_dst[idx].b = b * ac;
                p->hdr_dst[idx].a = ac;
            }
            uint8_t ur = wm_fast_srgb8_from_linear(r);
            uint8_t ug = wm_fast_srgb8_from_linear(g);
            uint8_t ub = wm_fast_srgb8_from_linear(b);
            drow[x] = 0xFF000000u | ((uint32_t)ur << 16) | ((uint32_t)ug << 8) | (uint32_t)ub;
        }
    }
}

static void wm_pres_copy32_strip(uint32_t start, uint32_t end, uint32_t cpu_id, void *raw_ctx) {
    (void)cpu_id;
    wm_pres_ctx_t *p = (wm_pres_ctx_t *)raw_ctx;
    size_t span_px = (size_t)(p->conv_x1 - p->conv_x0);
    for (uint32_t r = start; r < end; r++) {
        int y = p->conv_y0 + (int)r;
        const uint32_t *srow = (const uint32_t *)(p->src_bytes + (size_t)y * p->stride) + p->conv_x0;
        memcpy(p->dst_xrgb + (size_t)y * (size_t)p->w + (size_t)p->conv_x0,
               srow, span_px * sizeof(uint32_t));
    }
}

static void wm_pres_cvt_strip(uint32_t start, uint32_t end, uint32_t cpu_id, void *raw_ctx) {
    (void)cpu_id;
    wm_pres_ctx_t *p = (wm_pres_ctx_t *)raw_ctx;
    size_t src_x_off = (size_t)p->conv_x0 * p->src_fmt.bytes_per_pixel;
    int conv_w = p->conv_x1 - p->conv_x0;
    for (uint32_t r = start; r < end; r++) {
        int y = p->conv_y0 + (int)r;
        const uint8_t *srow = p->src_bytes + (size_t)y * p->stride + src_x_off;
        uint32_t *drow = p->dst_xrgb + (size_t)y * (size_t)p->w + (size_t)p->conv_x0;
        ipo_color_convert_scanline(&p->src_fmt, srow, &p->xrgb_fmt, drow, (size_t)conv_w,
                                   (ipo_tonemap_op_t)p->tm, p->pal32);
    }
}

bool wm_present_window_surface(wm_window_t *win, const void *surf_ptr) {
    const ipo_gfx_surface_desc_t *surf = (const ipo_gfx_surface_desc_t *)surf_ptr;
    if (!win || !surf || !surf->pixels ||
        surf->width == 0u || surf->height == 0u) {
        return false;
    }

    wm_lock();
    bool ok = false;
    if (!wm_is_window_valid(win)) goto out_unlock;

    if (surf->width > 0x7FFFFFFFu || surf->height > 0x7FFFFFFFu) goto out_unlock;
    int w = (int)surf->width;
    int h = (int)surf->height;
    size_t px_count = 0u;
    if (!ipo_size_mul_ok((size_t)w, (size_t)h, &px_count)) {
        goto out_unlock;
    }
    if (!kgrow_array((void **)&win->surf_xrgb, &win->surf_xrgb_cap,
                     px_count, sizeof(uint32_t), px_count)) {
        goto out_unlock;
    }

    ipo_pixel_format_t src_fmt;
    if (surf->format_id == IPO_COLOR_FMT_CUSTOM && surf->custom_format) {
        src_fmt = *surf->custom_format;
    } else {
        ipo_color_format_from_id((ipo_color_format_id_t)surf->format_id, &src_fmt);
    }
    if (!ipo_color_format_is_valid(&src_fmt)) goto out_unlock;

    size_t bpp_bytes = src_fmt.bytes_per_pixel ? (size_t)src_fmt.bytes_per_pixel
                                               : (((size_t)src_fmt.bpp + 7u) >> 3);
    if (bpp_bytes == 0u || bpp_bytes > 0xFFFFFFFFu) goto out_unlock;
    src_fmt.bytes_per_pixel = (uint32_t)bpp_bytes;
    size_t min_stride = 0u;
    if (!ipo_size_mul_ok((size_t)w, bpp_bytes, &min_stride) || min_stride > 0xFFFFFFFFu) {
        goto out_unlock;
    }
    uint32_t stride = surf->stride_bytes;
    if (stride == 0u) stride = (uint32_t)min_stride;
    if (stride < (uint32_t)min_stride) goto out_unlock;

    double exposure = (surf->exposure > 0.0) ? surf->exposure : 1.0;
    uint32_t tm = surf->tonemap_op;
    /* Avoid allocating a 32 B/pixel double RGBA64F HDR buffer for SDR 8-bit alpha formats
     * (ARGB8888 / RGBA8888); keep HDR buffer for any floating-point format (incl. RGBA128EXT/256EXT/custom). */
    bool is_float_hdr = (src_fmt.is_floating != 0u);
    bool keep_hdr = (src_fmt.has_alpha != 0u && is_float_hdr &&
                     surf->format_id != IPO_COLOR_FMT_RGBA64F);
    bool any_translucent = false;
    ipo_rgba64f_t *hdr_dst = NULL;
    if (keep_hdr) {
        if (kgrow_array(&win->surf_hdr, &win->surf_hdr_cap,
                        px_count, sizeof(ipo_rgba64f_t), px_count)) {
            hdr_dst = (ipo_rgba64f_t *)win->surf_hdr;
        }
    }

    wm_ensure_srgb_lut();
    const uint8_t *src_bytes = (const uint8_t *)surf->pixels;

    int conv_x0 = 0, conv_y0 = 0, conv_x1 = w, conv_y1 = h;
    bool partial_rect = false;
    if (surf->dst_w > 0u && surf->dst_h > 0u &&
        surf->format_id != IPO_COLOR_FMT_CUSTOM &&
        win->surf_active && win->surf_w == (uint32_t)w && win->surf_h == (uint32_t)h &&
        win->surf_fmt_id == surf->format_id &&
        (!win->surf_has_alpha || hdr_dst != NULL)) {
        int64_t dx0 = (int64_t)surf->dst_x;
        int64_t dy0 = (int64_t)surf->dst_y;
        int64_t dx1 = dx0 + (int64_t)surf->dst_w;
        int64_t dy1 = dy0 + (int64_t)surf->dst_h;
        if (dx0 < 0) dx0 = 0;
        if (dy0 < 0) dy0 = 0;
        if (dx1 > (int64_t)w) dx1 = (int64_t)w;
        if (dy1 > (int64_t)h) dy1 = (int64_t)h;
        if (dx1 > dx0 && dy1 > dy0) {
            conv_x0 = (int)dx0;
            conv_y0 = (int)dy0;
            conv_x1 = (int)dx1;
            conv_y1 = (int)dy1;
            partial_rect = true;
        }
    }

    wm_pres_ctx_t pctx;
    memset(&pctx, 0, sizeof(pctx));
    pctx.src_bytes = src_bytes;
    pctx.stride = stride;
    pctx.dst_xrgb = win->surf_xrgb;
    pctx.hdr_dst = hdr_dst;
    pctx.w = w;
    pctx.conv_x0 = conv_x0;
    pctx.conv_y0 = conv_y0;
    pctx.conv_x1 = conv_x1;
    pctx.tm = tm;
    pctx.exposure = exposure;
    pctx.has_alpha = (src_fmt.has_alpha != 0u);
    pctx.alpha_mode = src_fmt.alpha_mode;
    pctx.src_fmt = src_fmt;
    ipo_color_format_from_id(IPO_COLOR_FMT_XRGB8888, &pctx.xrgb_fmt);
    pctx.pal32 = win->has_custom_palette ? win->palette_xrgb : vga_gfx_get_palette_xrgb8888();

    int conv_w = conv_x1 - conv_x0;
    int conv_h = conv_y1 - conv_y0;
    bool do_par = (!process_in_process_context() &&
                   (uint64_t)conv_w * (uint64_t)conv_h >= 16384ULL && conv_h >= 8 &&
                   smp_get_active_cpu_count() > 1u);

    if (surf->format_id == IPO_COLOR_FMT_RGBA64F && tm == IPO_TONEMAP_ACES &&
        exposure == 1.0 && !hdr_dst) {
        if (do_par) smp_parallel_for((uint32_t)conv_h, 4u, wm_pres_aces_strip, &pctx);
        else wm_pres_aces_strip(0u, (uint32_t)conv_h, smp_get_current_cpu_id(), &pctx);
        if (__atomic_load_n(&pctx.need_hdr, __ATOMIC_ACQUIRE)) {
            if (kgrow_array(&win->surf_hdr, &win->surf_hdr_cap,
                            px_count, sizeof(ipo_rgba64f_t), px_count)) {
                hdr_dst = (ipo_rgba64f_t *)win->surf_hdr;
                any_translucent = false;
                conv_x0 = 0; conv_y0 = 0; conv_x1 = w; conv_y1 = h;
                conv_w = w; conv_h = h;
                partial_rect = false;
                pctx.hdr_dst = hdr_dst;
                pctx.conv_x0 = 0; pctx.conv_y0 = 0; pctx.conv_x1 = w;
                pctx.need_hdr = 0u; pctx.any_translucent = 0u;
                goto rgba64f_general;
            }
        }
    } else if (surf->format_id == IPO_COLOR_FMT_RGBA64F) {
rgba64f_general:
        if (do_par) smp_parallel_for((uint32_t)conv_h, 4u, wm_pres_f64_strip, &pctx);
        else wm_pres_f64_strip(0u, (uint32_t)conv_h, smp_get_current_cpu_id(), &pctx);
        if (!hdr_dst && __atomic_load_n(&pctx.need_hdr, __ATOMIC_ACQUIRE)) {
            if (kgrow_array(&win->surf_hdr, &win->surf_hdr_cap,
                            px_count, sizeof(ipo_rgba64f_t), px_count)) {
                hdr_dst = (ipo_rgba64f_t *)win->surf_hdr;
                any_translucent = false;
                conv_x0 = 0; conv_y0 = 0; conv_x1 = w; conv_y1 = h;
                conv_w = w; conv_h = h;
                partial_rect = false;
                pctx.hdr_dst = hdr_dst;
                pctx.conv_x0 = 0; pctx.conv_y0 = 0; pctx.conv_x1 = w;
                pctx.need_hdr = 0u; pctx.any_translucent = 0u;
                goto rgba64f_general;
            }
        }
        if (__atomic_load_n(&pctx.any_translucent, __ATOMIC_RELAXED)) {
            any_translucent = true;
        }
    } else if (surf->format_id == IPO_COLOR_FMT_XRGB8888 &&
               tm == IPO_TONEMAP_NONE && exposure == 1.0 && !hdr_dst) {
        if (do_par) smp_parallel_for((uint32_t)conv_h, 4u, wm_pres_copy32_strip, &pctx);
        else wm_pres_copy32_strip(0u, (uint32_t)conv_h, smp_get_current_cpu_id(), &pctx);
    } else {
        ipo_pixel_format_t hdr_fmt;
        ipo_color_format_from_id(IPO_COLOR_FMT_RGBA64F, &hdr_fmt);
        const uint32_t *pal32 = pctx.pal32;
        static ipo_rgba64f_t *s_row_64f = NULL;
        static size_t s_row_64f_cap = 0u;
        bool need_row_64f = (hdr_dst != NULL || exposure != 1.0);
        if (!need_row_64f) {
            if (do_par) smp_parallel_for((uint32_t)conv_h, 4u, wm_pres_cvt_strip, &pctx);
            else wm_pres_cvt_strip(0u, (uint32_t)conv_h, smp_get_current_cpu_id(), &pctx);
        } else {
            if (!kgrow_array((void **)&s_row_64f, &s_row_64f_cap, (size_t)w, sizeof(ipo_rgba64f_t), 64u)) {
                goto out_unlock;
            }
            size_t src_x_off = (size_t)conv_x0 * src_fmt.bytes_per_pixel;
            for (int y = conv_y0; y < conv_y1; y++) {
                const uint8_t *srow = src_bytes + (size_t)y * stride + src_x_off;
                uint32_t *drow = win->surf_xrgb + (size_t)y * (size_t)w + (size_t)conv_x0;
                ipo_rgba64f_t *hd_row = hdr_dst ? (hdr_dst + (size_t)y * (size_t)w + (size_t)conv_x0) : NULL;
                ipo_color_convert_scanline(&src_fmt, srow, &hdr_fmt, s_row_64f, (uint32_t)conv_w,
                                           IPO_TONEMAP_NONE, pal32);
                for (int i = 0; i < conv_w; i++) {
                    double r = s_row_64f[i].r * exposure;
                    double g = s_row_64f[i].g * exposure;
                    double b = s_row_64f[i].b * exposure;
                    if (tm == IPO_TONEMAP_ACES) {
                        r = wm_aces_curve(r);
                        g = wm_aces_curve(g);
                        b = wm_aces_curve(b);
                    } else if (tm == IPO_TONEMAP_REINHARD) {
                        r = (r > 0.0) ? (r / (1.0 + r)) : 0.0;
                        g = (g > 0.0) ? (g / (1.0 + g)) : 0.0;
                        b = (b > 0.0) ? (b / (1.0 + b)) : 0.0;
                    } else if (tm == IPO_TONEMAP_CLAMP) {
                        r = (r > 0.0) ? ((r < 1.0) ? r : 1.0) : 0.0;
                        g = (g > 0.0) ? ((g < 1.0) ? g : 1.0) : 0.0;
                        b = (b > 0.0) ? ((b < 1.0) ? b : 1.0) : 0.0;
                    }
                    if (hd_row) {
                        double a = s_row_64f[i].a;
                        double ac = (a > 0.0) ? ((a >= 1.0) ? 1.0 : a) : 0.0;
                        if (ac < 0.999) any_translucent = true;
                        hd_row[i].r = r * ac;
                        hd_row[i].g = g * ac;
                        hd_row[i].b = b * ac;
                        hd_row[i].a = ac;
                    }
                    uint8_t ur = wm_fast_srgb8_from_linear(r);
                    uint8_t ug = wm_fast_srgb8_from_linear(g);
                    uint8_t ub = wm_fast_srgb8_from_linear(b);
                    drow[i] = 0xFF000000u | ((uint32_t)ur << 16) |
                              ((uint32_t)ug << 8) | (uint32_t)ub;
                }
            }
        }
    }

    if (!win->surf_dirty_only || win->surf_w != (uint32_t)w || win->surf_h != (uint32_t)h) {
        win->surf_dirty_x0 = conv_x0;
        win->surf_dirty_y0 = conv_y0;
        win->surf_dirty_x1 = conv_x1;
        win->surf_dirty_y1 = conv_y1;
    } else {
        if (conv_x0 < win->surf_dirty_x0) win->surf_dirty_x0 = conv_x0;
        if (conv_y0 < win->surf_dirty_y0) win->surf_dirty_y0 = conv_y0;
        if (conv_x1 > win->surf_dirty_x1) win->surf_dirty_x1 = conv_x1;
        if (conv_y1 > win->surf_dirty_y1) win->surf_dirty_y1 = conv_y1;
    }
    win->surf_active = true;
    win->surf_w = (uint32_t)w;
    win->surf_h = (uint32_t)h;
    win->surf_fmt_id = surf->format_id;
    win->surf_tonemap = tm;
    win->surf_exposure = exposure;
    win->surf_has_alpha = (hdr_dst != NULL) && (any_translucent || (partial_rect && win->surf_has_alpha));
    win->surf_dirty_only = true;
    win->gpu_res_valid = false;
    win->gpu_dirty = false;
    s_wm_dirty_updates++;
    s_wm_pixels_converted += (uint64_t)(conv_x1 - conv_x0) * (uint64_t)(conv_y1 - conv_y0);

    if (wm_sess_active && !win->minimized &&
        process_is_foreground() && wm_window_is_visible_for_fg(win)) {
        volatile void *hw_fb = NULL;
        int hw_w = 0, hw_h = 0, hw_bpp = 8;
        if (vga_gfx_get_hw_fb_info_ex(&hw_fb, &hw_w, &hw_h, &hw_bpp, NULL) && hw_bpp >= 15) {
            win->client8_dirty = false;
            if (!wm_surface_dirty) {
                int sw = 0, sh = 0;
                wm_get_dims(&sw, &sh);
                mouse_state_t ms;
                mouse_get_state(&ms);
                wm_render_frame32(sw, sh, hw_w, hw_h, (int)ms.x, (int)ms.y, true);
            }
        } else if (!wm_surface_dirty && !win->shape_mask && !win->surf_has_alpha) {
            win->client8_dirty = true;
        } else {
            win->client8_dirty = false;
            win->dirty = true;
            wm_surface_dirty = true;
        }
    } else if (vga_gfx_get_active_bpp() < 15) {
        win->client8_dirty = false;
        win->dirty = true;
        wm_surface_dirty = true;
    } else {
        win->client8_dirty = false;
    }
    ok = true;
out_unlock:
    wm_unlock();
    return ok;
}

void wm_get_perf_stats(uint64_t *out_composites, uint64_t *out_dirty_updates,
                       uint64_t *out_pixels_converted) {
    if (out_composites) *out_composites = s_wm_composites;
    if (out_dirty_updates) *out_dirty_updates = s_wm_dirty_updates;
    if (out_pixels_converted) *out_pixels_converted = s_wm_pixels_converted;
}

static void wm_render_frame(int sw, int sh, int cursor_x, int cursor_y, bool blit_hw) {
    volatile void *hw_fb = NULL;
    int hw_w = 0, hw_h = 0, hw_bpp = 8;
    if (vga_gfx_get_hw_fb_info_ex(&hw_fb, &hw_w, &hw_h, &hw_bpp, NULL) && hw_bpp >= 15) {
        wm_render_frame32(sw, sh, hw_w, hw_h, cursor_x, cursor_y, blit_hw);
        return;
    }

    uint8_t *bb = wm_get_backbuf(sw, sh);
    if (!bb) return;

    bool hide_cursor = wm_is_cursor_hidden_at(cursor_x, cursor_y);
    if (sw != s_last_rendered_sw || sh != s_last_rendered_sh) {
        wm_surface_dirty = true;
    }

    volatile uint8_t *hw8_fb = NULL;
    int hw8_w = 0, hw8_h = 0;
    bool use_hw_cur = (blit_hw && vga_gfx_get_hw_fb_info(&hw8_fb, &hw8_w, &hw8_h));

    if (wm_surface_dirty) {
        s_hw_direct_active = false;
        s_hw_patch_valid = false;
        s_cursor_patch_valid = false;
        wm_compose_dims(bb, sw, sh);
        wm_surface_dirty = false;
        s_taskbar_dirty = false;
        s_marquee_dirty = false;
        for (wm_window_t *w = wm_head; w; w = w->next) {
            w->client8_dirty = false;
            w->surf_dirty_only = false;
        }
        s_last_rendered_sw = sw;
        s_last_rendered_sh = sh;
        if (use_hw_cur) {
            vga_gfx_blit_hardware(bb, true, sw, sh);
            if (!hide_cursor) {
                int hx = 0, hy = 0, sx = 1, sy = 1, px0 = 0, py0 = 0, pw = 0, ph = 0;
                wm_hw_cursor_rect(sw, sh, hw8_w, hw8_h, cursor_x, cursor_y,
                                  &hx, &hy, &sx, &sy, &px0, &py0, &pw, &ph);
                wm_hw_patch_save(hw8_fb, hw8_w, hw8_h, NULL, false, 0, 0, px0, py0, pw, ph);
                wm_hw_draw_cursor(hw8_fb, hw8_w, hw8_h, hx, hy, sx, sy);
            }
            s_hw_direct_active = true;
        } else {
            if (!hide_cursor) {
                wm_cursor_patch_save(bb, sw, sh, cursor_x, cursor_y);
                draw_cursor(bb, sw, sh, cursor_x, cursor_y);
            }
            if (blit_hw) {
                vga_gfx_blit_hardware(bb, true, sw, sh);
            }
        }
        s_last_cursor_x = cursor_x;
        s_last_cursor_y = cursor_y;
        s_last_cursor_hidden = hide_cursor;
        return;
    }

    bool had_old = s_cursor_patch_valid;
    int ox0 = s_cursor_patch_x;
    int oy0 = s_cursor_patch_y;
    int ox1 = ox0 + s_cursor_patch_w;
    int oy1 = oy0 + s_cursor_patch_h;

    bool any_inc_dirty = false;
    int ix0 = sw, iy0 = sh, ix1 = 0, iy1 = 0;
    wm_window_t *fw8 = wm_get_focused();
    bool top_fs8 = (fw8 && fw8->fullscreen && !fw8->minimized && wm_window_is_visible_for_fg(fw8));
    for (wm_window_t *w = wm_head; w; w = w->next) {
        if (!w->client8_dirty) continue;
        w->client8_dirty = false;
        if (!wm_window_is_visible_for_fg(w) || w->minimized) continue;
        if (top_fs8 && w != fw8) continue;
        if (!w->framebuf && !(w->surf_active && w->surf_xrgb)) continue;
        if (w->w == 0 || w->h == 0) continue;
        if (!any_inc_dirty) {
            wm_cursor_patch_restore(bb, sw, sh);
            any_inc_dirty = true;
        }
        int max_y8 = top_fs8 ? sh : wm_taskbar_y(sh);
        int wx0 = (int)w->x, wy0 = (int)w->y;
        int wx1 = wx0 + (int)w->w, wy1 = wy0 + (int)w->h;
        if (wx0 < 0) wx0 = 0;
        if (wy0 < 0) wy0 = 0;
        if (wx1 > sw) wx1 = sw;
        if (wy1 > max_y8) wy1 = max_y8;
        if (wx1 > wx0 && wy1 > wy0) {
            wm_blit_win8_into_bb8(w, bb, sw, sh, max_y8);
            for (wm_window_t *w2 = w->next; w2; w2 = w2->next) {
                if (!wm_window_is_visible_for_fg(w2) || w2->minimized) continue;
                if (top_fs8 && w2 != fw8) continue;
                wm_blit_win8_into_bb8(w2, bb, sw, sh, max_y8);
                draw_decorations(w2, bb, sw, sh);
            }
            if (wx0 < ix0) ix0 = wx0;
            if (wy0 < iy0) iy0 = wy0;
            if (wx1 > ix1) ix1 = wx1;
            if (wy1 > iy1) iy1 = wy1;
        }
    }
    if (s_taskbar_dirty) {
        s_taskbar_dirty = false;
        if (!top_fs8) {
            if (!any_inc_dirty) {
                wm_cursor_patch_restore(bb, sw, sh);
                any_inc_dirty = true;
            }
            int tb_y8 = wm_taskbar_y(sh);
            draw_taskbar(bb, sw, sh);
            if (0 < ix0) ix0 = 0;
            if (tb_y8 < iy0) iy0 = tb_y8;
            if (sw > ix1) ix1 = sw;
            if (sh > iy1) iy1 = sh;
        }
    }

    bool cursor_moved8 = (cursor_x != s_last_cursor_x ||
                          cursor_y != s_last_cursor_y ||
                          hide_cursor != s_last_cursor_hidden);
    if (!any_inc_dirty && !cursor_moved8) {
        return;
    }

    /* Hidden cursor moving inside a client window needs zero framebuffer writes */
    if (!any_inc_dirty && hide_cursor && s_last_cursor_hidden) {
        s_last_cursor_x = cursor_x;
        s_last_cursor_y = cursor_y;
        return;
    }

    if (!any_inc_dirty && s_hw_direct_active) {
        if (blit_hw) {
            volatile uint8_t *hw_fb = NULL;
            int hw_w = 0, hw_h = 0;
            if (vga_gfx_get_hw_fb_info(&hw_fb, &hw_w, &hw_h)) {
                wm_hw_patch_restore(hw_fb, hw_w, hw_h);
                if (!hide_cursor) {
                    int hx = 0, hy = 0, sx = 1, sy = 1, px0 = 0, py0 = 0, pw = 0, ph = 0;
                    wm_hw_cursor_rect(sw, sh, hw_w, hw_h, cursor_x, cursor_y,
                                      &hx, &hy, &sx, &sy, &px0, &py0, &pw, &ph);
                    wm_hw_patch_save(hw_fb, hw_w, hw_h, NULL, false, 0, 0, px0, py0, pw, ph);
                    wm_hw_draw_cursor(hw_fb, hw_w, hw_h, hx, hy, sx, sy);
                }
            }
        }
        s_last_cursor_x = cursor_x;
        s_last_cursor_y = cursor_y;
        s_last_cursor_hidden = hide_cursor;
        return;
    }

    if (use_hw_cur) {
        wm_hw_patch_restore(hw8_fb, hw8_w, hw8_h);
        if (ix0 < 0) ix0 = 0;
        if (iy0 < 0) iy0 = 0;
        if (ix1 > sw) ix1 = sw;
        if (iy1 > sh) iy1 = sh;
        if (ix1 > ix0 && iy1 > iy0) {
            vga_gfx_blit_hardware_rect(bb, true, sw, sh, ix0, iy0, ix1 - ix0, iy1 - iy0);
        }
        if (!hide_cursor) {
            int hx = 0, hy = 0, sx = 1, sy = 1, px0 = 0, py0 = 0, pw = 0, ph = 0;
            wm_hw_cursor_rect(sw, sh, hw8_w, hw8_h, cursor_x, cursor_y,
                              &hx, &hy, &sx, &sy, &px0, &py0, &pw, &ph);
            wm_hw_patch_save(hw8_fb, hw8_w, hw8_h, NULL, false, 0, 0, px0, py0, pw, ph);
            wm_hw_draw_cursor(hw8_fb, hw8_w, hw8_h, hx, hy, sx, sy);
        }
        s_hw_direct_active = true;
        s_last_cursor_x = cursor_x;
        s_last_cursor_y = cursor_y;
        s_last_cursor_hidden = hide_cursor;
        return;
    }

    if (!any_inc_dirty) {
        wm_cursor_patch_restore(bb, sw, sh);
    }

    if (!hide_cursor) {
        wm_cursor_patch_save(bb, sw, sh, cursor_x, cursor_y);
        draw_cursor(bb, sw, sh, cursor_x, cursor_y);
    }

    s_last_cursor_x = cursor_x;
    s_last_cursor_y = cursor_y;
    s_last_cursor_hidden = hide_cursor;

    if (blit_hw) {
        int rx0 = ix0, ry0 = iy0, rx1 = ix1, ry1 = iy1;
        if (had_old) {
            if (ox0 < rx0) rx0 = ox0;
            if (oy0 < ry0) ry0 = oy0;
            if (ox1 > rx1) rx1 = ox1;
            if (oy1 > ry1) ry1 = oy1;
        }
        if (!hide_cursor) {
            int nx0 = 0, ny0 = 0, nw = 0, nh = 0;
            wm_cursor_clipped_rect(cursor_x, cursor_y, sw, sh, &nx0, &ny0, &nw, &nh);
            int nx1 = nx0 + nw;
            int ny1 = ny0 + nh;
            if (nw > 0 && nh > 0) {
                if (nx0 < rx0) rx0 = nx0;
                if (ny0 < ry0) ry0 = ny0;
                if (nx1 > rx1) rx1 = nx1;
                if (ny1 > ry1) ry1 = ny1;
            }
        }
        if (rx0 < 0) rx0 = 0;
        if (ry0 < 0) ry0 = 0;
        if (rx1 > sw) rx1 = sw;
        if (ry1 > sh) ry1 = sh;
        if (rx1 > rx0 && ry1 > ry0) {
            vga_gfx_blit_hardware_rect(bb, true, sw, sh, rx0, ry0, rx1 - rx0, ry1 - ry0);
        }
    }
}

static int16_t drag_offset_x = 0, drag_offset_y = 0;
static uint16_t drag_start_w = 0, drag_start_h = 0;
static int16_t drag_start_x = 0, drag_start_y = 0;
static int32_t drag_start_mx = 0, drag_start_my = 0;

static void wm_cancel_mouse_interaction(void) {
    mouse_state_t ms;
    mouse_get_state(&ms);
    drag_win = NULL;
    drag_mode = DRAG_NONE;
    s_ptr_grab_active = false;
    s_ptr_grab_pid = 0u;
    wm_prev_left = ms.left_button;
    wm_prev_right = ms.right_button;
}

static uint32_t wm_hit_test_pointer_owner_locked(int mx, int my) {
    int sw = 0, sh = 0;
    wm_get_dims(&sw, &sh);
    wm_taskbar_layout_t tb;
    wm_get_taskbar_layout(sw, sh, &tb);

    wm_window_t *top_win = wm_get_focused();
    bool top_fullscreen = (top_win && top_win->fullscreen && !top_win->minimized);
    if (my >= tb.y && !top_fullscreen) {
        return 0u;
    }

    for (wm_window_t *w = wm_tail; w; w = w->prev) {
        if (!wm_window_is_visible_for_fg(w) || w->minimized) continue;
        if (w->fullscreen) {
            return w->owner_pid;
        }
        int wx0 = (int)w->x - 2;
        int wy0 = (int)w->y - TITLEBAR_H - 2;
        int wx1 = (int)w->x + (int)w->w + 2;
        int wy1 = (int)w->y + (int)w->h + 2;
        if (mx >= wx0 && mx < wx1 && my >= wy0 && my < wy1) {
            bool in_client = (mx >= (int)w->x && mx < (int)w->x + (int)w->w &&
                              my >= (int)w->y && my < (int)w->y + (int)w->h);
            return in_client ? w->owner_pid : 0u;
        }
    }
    return 0u;
}

bool wm_pid_has_pointer_focus(uint32_t pid) {
    if (pid == 0u) return false;
    wm_lock();
    if (!wm_sess_active || !process_wm_has_focus() || !vga_is_graphics_mode()) {
        wm_unlock();
        return false;
    }
    mouse_state_t ms;
    mouse_get_state(&ms);
    bool any_btn = ms.left_button || ms.right_button || ms.middle_button || (ms.buttons != 0u);
    if (!any_btn) {
        s_ptr_grab_active = false;
        s_ptr_grab_pid = 0u;
        wm_window_t *fw = wm_get_focused();
        bool ok = (drag_mode == DRAG_NONE) && fw && !fw->minimized &&
                  wm_window_is_visible_for_fg(fw) && (fw->owner_pid == pid);
        wm_unlock();
        return ok;
    }

    if (!s_ptr_grab_active) {
        s_ptr_grab_pid = wm_hit_test_pointer_owner_locked((int)ms.x, (int)ms.y);
        s_ptr_grab_active = true;
    }
    bool ok = (drag_mode == DRAG_NONE) && s_ptr_grab_active && (s_ptr_grab_pid == pid);
    wm_unlock();
    return ok;
}

bool wm_pid_has_keyboard_focus(uint32_t pid) {
    if (pid == 0u) return false;
    wm_lock();
    wm_window_t *fw = wm_get_focused();
    bool ok = wm_sess_active && process_wm_has_focus() && fw && !fw->minimized &&
              wm_window_is_visible_for_fg(fw) && (fw->owner_pid == pid);
    wm_unlock();
    return ok;
}

static void wm_restore_maximized_for_drag(wm_window_t *win, int32_t mouse_x, int32_t mouse_y) {
    if (!win || !win->maximized || win->w == 0 || win->h == 0) return;

    int32_t local_x = mouse_x - win->x;
    int32_t local_y = mouse_y - win->y;
    uint16_t restore_w = win->saved_w > 0 ? win->saved_w : 140;
    uint16_t restore_h = win->saved_h > 0 ? win->saved_h : 100;
    drag_offset_x = (int16_t)(local_x * restore_w / win->w);
    drag_offset_y = (int16_t)(local_y * restore_h / win->h);
    win->x = win->saved_x >= 2 ? win->saved_x : 2;
    win->y = win->saved_y >= TITLEBAR_H + 2 ? win->saved_y : TITLEBAR_H + 2;
    win->maximized = false;
    wm_resize(win, restore_w, restore_h);
}

static void wm_clamp_left_resize(int dx, int max_ww, int *out_nx, int *out_nw) {
    int nw = (int)drag_start_w - dx;
    int nx = (int)drag_start_x + dx;
    if (nw < 1) {
        nx = (int)drag_start_x + (int)drag_start_w - 1;
        nw = 1;
    }
    if (nw > max_ww) {
        nx = (int)drag_start_x + (int)drag_start_w - max_ww;
        nw = max_ww;
    }
    if (nx < 2) {
        nw -= (2 - nx);
        nx = 2;
        if (nw < 1) nw = 1;
    }
    *out_nx = nx;
    *out_nw = nw;
}

static ipo_key_decoder_t s_wm_decoder = {0};
static bool s_wm_decoder_armed = false;

static bool wm_pump_keyboard_events(void) {
    if (!wm_sess_active) {
        s_wm_decoder_armed = false;
        return false;
    }
    if (!s_wm_decoder_armed) {
        ipo_key_decoder_reset(&s_wm_decoder);
        s_wm_decoder_armed = true;
    }
    if (!process_wm_has_focus()) {
        return false;
    }

    uint8_t sc;
    ipo_key_event_t kev;
    memset(&kev, 0, sizeof(kev));
    while ((sc = keyboard_get_scancode_raw()) != 0) {
        update_hot_key_state(sc);
        if (!ipo_key_decoder_feed(&s_wm_decoder, sc, &kev)) {
            continue;
        }

        wm_window_t *fw = wm_get_focused();
        uint32_t fw_handle = fw ? (uint32_t)(uintptr_t)fw : 0u;
        uint32_t target_pid = fw ? fw->owner_pid : 0u;
        process_t *fw_owner = (target_pid != 0u) ? process_find_by_pid(target_pid) : NULL;
        bool app_overrides_hotkeys = (fw_owner != NULL) &&
            ((fw_owner->hotkey_mode & (IPO_HOTKEY_MODE_DISABLE_OS | IPO_HOTKEY_MODE_OVERRIDE_APP)) != 0u);

        bool consumed = false;
        (void)ipo_input_process_key_event(&kev, fw_handle, target_pid, true, &consumed);
        if (consumed) {
            continue;
        }

        bool is_break = (kev.flags & IPO_KEY_FLAG_BREAK) != 0;
        bool is_e0    = (kev.flags & IPO_KEY_FLAG_EXT_E0) != 0;
        bool is_e1    = (kev.flags & IPO_KEY_FLAG_EXT_E1) != 0;

        if (!app_overrides_hotkeys && !is_e1 && !is_break) {
            uint8_t make = (uint8_t)(kev.keycode & 0x7Fu);
            if (!is_e0 && make == 0x3Cu) { /* F2: cycle keymap */
                dynamic_keymap_cycle_next();
                continue;
            } else if (!is_e0 && make == 0x57u) { /* F11: toggle fullscreen */
                if (fw) wm_set_fullscreen(fw, !fw->fullscreen);
                continue;
            } else if (!is_e0 && make == 0x0Fu && keyboard_is_ctrl_pressed() && !keyboard_is_alt_pressed()) { /* Ctrl(+Shift)+Tab */
                if (keyboard_is_shift_pressed()) wm_focus_prev(); else wm_focus_next();
                continue;
            } else if (keyboard_is_ctrl_pressed() && (make == 0x49u || make == 0x51u)) {
                /* Ctrl+PageUp (0x49) / Ctrl+PageDown (0x51): defer batch workspace switch outside locks */
                if (process_is_batch_active()) {
                    process_request_ws_switch((make == 0x49u) ? -1 : 1);
                }
                if (kev.raw_bytes) kfree(kev.raw_bytes);
                return false;
            } else if (keyboard_is_ctrl_pressed() &&
                       (make == 0x48u || make == 0x50u || make == 0x4Bu || make == 0x4Du)) {
                if (fw) {
                    if (make == 0x48u) wm_move(fw, fw->x, (int16_t)(fw->y - 4));
                    else if (make == 0x50u) wm_move(fw, fw->x, (int16_t)(fw->y + 4));
                    else if (make == 0x4Bu) wm_move(fw, (int16_t)(fw->x - 4), fw->y);
                    else if (make == 0x4Du) wm_move(fw, (int16_t)(fw->x + 4), fw->y);
                }
                continue;
            }
        }

        if (fw) {
            uint32_t ext_data = (kev.keycode & 0x7FFFFFFFu) | (is_break ? 0x80000000u : 0u);
            wm_push_event(fw, WM_EVENT_KEY_EXT, ext_data);
            for (uint32_t bi = 0u; bi < kev.raw_len && kev.raw_bytes; bi++) {
                uint8_t b = kev.raw_bytes[bi];
                uint32_t ev_t = (b == 0xE0u || b == 0xE1u) ? WM_EVENT_KEY_DOWN
                                : ((b & 0x80u) ? WM_EVENT_KEY_UP : WM_EVENT_KEY_DOWN);
                wm_push_event(fw, ev_t, (uint32_t)b);
            }
        }
    }
    if (kev.raw_bytes) kfree(kev.raw_bytes);
    return true;
}

static bool wm_close_button_check_locked(bool from_ap) {
    if (!wm_sess_active || !process_wm_has_focus() || !vga_is_graphics_mode()) {
        s_close_loop_prev_left = false;
        return false;
    }

    int sw = 0, sh = 0;
    wm_get_dims(&sw, &sh);
    wm_taskbar_layout_t tb;
    wm_get_taskbar_layout(sw, sh, &tb);

    wm_window_t *top_win = wm_get_focused();
    bool top_fullscreen = (top_win && top_win->fullscreen && !top_win->minimized);

    mouse_state_t ms;
    mouse_get_state(&ms);
    bool left_now = ms.left_button;
    bool close_pressed = left_now && !s_close_loop_prev_left;
    const int box_y = tb.y + 2;
    const int box_h = 17;
    if (!close_pressed && !top_fullscreen) {
        int32_t lx = 0, ly = 0;
        if (mouse_peek_latched_press(MOUSE_BTN_LEFT, &lx, &ly) &&
            ly >= box_y && ly < box_y + box_h &&
            lx >= tb.close_x && lx < tb.close_x + tb.close_w) {
            close_pressed = true;
            ms.x = lx;
            ms.y = ly;
        }
    }
    s_close_loop_prev_left = left_now;

    if (close_pressed && !top_fullscreen &&
        ms.y >= box_y && ms.y < box_y + box_h &&
        ms.x >= tb.close_x && ms.x < tb.close_x + tb.close_w) {
        (void)mouse_consume_latched_press(MOUSE_BTN_LEFT, NULL, NULL);
        wm_prev_left = left_now;
        if (from_ap) {
            __atomic_store_n(&s_wm_async_close_requested, true, __ATOMIC_SEQ_CST);
        }
        return true;
    }
    return false;
}

static inline uint32_t wm_owner_cpu_id(void) {
    return process_is_batch_active() ? process_get_batch_owner_cpu() : 0u;
}

static inline bool wm_is_owner_context(void) {
    return (smp_get_current_cpu_id() == wm_owner_cpu_id()) &&
           !process_in_process_context();
}

bool wm_close_button_service_loop(void) {
    /* Separate loop polling hardware/mouse queue strictly for taskbar Close [X] exit */
    if (wm_is_owner_context() && wm_consume_async_close_request()) {
        wm_handle_close_button_click();
        return true;
    }
    for (int iter = 0; iter < 4; iter++) {
        if (!wm_trylock()) {
            return false;
        }
        keyboard_capture_ps2_hw();
        mouse_poll();
        bool from_ap = !wm_is_owner_context();
        bool closed = wm_close_button_check_locked(from_ap);
        wm_unlock();
        if (closed) {
            if (!from_ap) {
                wm_handle_close_button_click();
            }
            return true;
        }
        if ((inb(KBD_STATUS_PORT) & KBD_STATUS_OUTPUT_BUFFER) == 0u) {
            break;
        }
    }
    return false;
}

bool wm_consume_async_close_request(void) {
    return __atomic_exchange_n(&s_wm_async_close_requested, false, __ATOMIC_SEQ_CST);
}

void wm_cursor_service_tick(void) {
    if (!wm_sess_active) return;
    if (wm_close_button_service_loop()) {
        return;
    }
    if (!wm_trylock()) return;
    if (!wm_sess_active || !process_wm_has_focus() || !vga_is_graphics_mode()) {
        wm_unlock();
        return;
    }
    mouse_state_t ms;
    mouse_get_state(&ms);
    int sw = 0, sh = 0;
    wm_get_dims(&sw, &sh);
    __atomic_store_n(&s_wm_last_service_ms, timer_millis(), __ATOMIC_RELEASE);
    wm_render_frame(sw, sh, (int)ms.x, (int)ms.y, true);
    wm_unlock();
}

void wm_independent_service_tick_from_ap(void) {
    if (!wm_sess_active || !process_wm_has_focus()) return;
    if (!vga_is_graphics_mode() || vga_gfx_get_active_bpp() != 32) return;

    uint32_t my_cpu = smp_get_current_cpu_id();
    if (my_cpu == 0u) return;
    uint32_t svc = __atomic_load_n(&s_wm_service_cpu_id, __ATOMIC_ACQUIRE);
    if (svc != my_cpu) {
        if (svc == 0xFFFFFFFFu || svc >= smp_get_cpu_count() ||
            !smp_get_cpu_info(svc) || !smp_get_cpu_info(svc)->is_online) {
            if (!__atomic_compare_exchange_n(&s_wm_service_cpu_id, &svc, my_cpu,
                                             false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                return;
            }
        } else {
            return;
        }
    }

    uint32_t now = timer_millis();
    uint32_t last = __atomic_load_n(&s_wm_last_service_ms, __ATOMIC_ACQUIRE);
    if ((uint32_t)(now - last) < 6u) return;

    if (!wm_trylock()) return;
    keyboard_capture_ps2_hw();
    mouse_poll();
    if (!wm_sess_active || !process_wm_has_focus() || !vga_is_graphics_mode()) {
        wm_unlock();
        return;
    }
    if (wm_close_button_check_locked(true)) {
        wm_unlock();
        return;
    }
    mouse_state_t ms;
    mouse_get_state(&ms);
    if ((int)ms.x != s_last_cursor_x || (int)ms.y != s_last_cursor_y) {
        int sw = 0, sh = 0;
        wm_get_dims(&sw, &sh);
        __atomic_store_n(&s_wm_last_service_ms, timer_millis(), __ATOMIC_RELEASE);
        if (!s_cursor_patch32_valid && virtio_gpu_cursor_supported()) {
            volatile void *hw_fb = NULL;
            int hw_w = 0, hw_h = 0, hw_bpp = 8;
            if (vga_gfx_get_hw_fb_info_ex(&hw_fb, &hw_w, &hw_h, &hw_bpp, NULL) && hw_bpp >= 15) {
                bool hide_cur = wm_is_cursor_hidden_at((int)ms.x, (int)ms.y);
                if (wm_sync_hw_cursor(sw, sh, hw_w, hw_h, (int)ms.x, (int)ms.y, !hide_cur)) {
                    s_last_cursor_x = (int)ms.x;
                    s_last_cursor_y = (int)ms.y;
                    s_last_cursor_hidden = hide_cur;
                    wm_unlock();
                    return;
                }
            }
        }
        wm_render_frame(sw, sh, (int)ms.x, (int)ms.y, true);
    } else {
        __atomic_store_n(&s_wm_last_service_ms, now, __ATOMIC_RELEASE);
    }
    wm_unlock();
}

void wm_compositor_tick(void) {
    if (smp_get_current_cpu_id() == wm_owner_cpu_id()) {
        terminal_poll_serial_commands();
    }
    if (wm_is_owner_context() &&
        __atomic_exchange_n(&s_wm_async_close_requested, false, __ATOMIC_SEQ_CST)) {
        wm_lock();
        bool should_close = (wm_sess_active && process_wm_has_focus());
        wm_unlock();
        if (should_close) {
            wm_handle_close_button_click();
        }
        return;
    }
    wm_lock();
    if (!wm_sess_active) {
        s_wm_decoder_armed = false;
        s_close_loop_prev_left = false;
        wm_unlock();
        return;
    }
    __atomic_store_n(&s_wm_last_service_ms, timer_millis(), __ATOMIC_RELEASE);
    if (!process_wm_has_focus()) {
        wm_cancel_mouse_interaction();
        wm_unlock();
        return;
    }
    if (!wm_pump_keyboard_events() || process_has_pending_ws_switch()) {
        wm_unlock();
        if (process_has_pending_ws_switch()) {
            if (wm_is_owner_context() && !process_in_ws_switch()) {
                process_service_pending_ws_switch();
            } else if (process_in_process_context()) {
                process_yield_kernel();
            }
        }
        return;
    }
    if (!wm_sess_active) {
        wm_unlock();
        return;
    }
    if (!process_wm_has_focus()) {
        wm_cancel_mouse_interaction();
        wm_unlock();
        return;
    }

    mouse_poll();
    if (!wm_sess_active) {
        wm_unlock();
        return;
    }
    if (!process_wm_has_focus()) {
        wm_cancel_mouse_interaction();
        wm_unlock();
        return;
    }
    if (!vga_is_graphics_mode()) {
        wm_unlock();
        return;
    }

    {
        bool from_ap = !wm_is_owner_context();
        if (wm_close_button_check_locked(from_ap)) {
            wm_unlock();
            if (!from_ap) {
                wm_handle_close_button_click();
            }
            return;
        }
    }

    mouse_state_t ms;
    mouse_get_state(&ms);
    bool left_now = ms.left_button;
    bool right_now = ms.right_button;
    bool middle_now = ms.middle_button;
    bool left_pressed = left_now && !wm_prev_left;
    if (!left_pressed) {
        int32_t lx = 0, ly = 0;
        if (mouse_consume_latched_press(MOUSE_BTN_LEFT, &lx, &ly)) {
            left_pressed = true;
            if (!left_now) {
                ms.x = lx;
                ms.y = ly;
            }
        }
    } else {
        (void)mouse_consume_latched_press(MOUSE_BTN_LEFT, NULL, NULL);
    }
    bool left_released = !left_now && wm_prev_left;
    bool right_pressed = right_now && !wm_prev_right;
    if (!right_pressed) {
        int32_t rx = 0, ry = 0;
        if (mouse_consume_latched_press(MOUSE_BTN_RIGHT, &rx, &ry)) {
            right_pressed = true;
            if (!right_now) {
                ms.x = rx;
                ms.y = ry;
            }
        }
    } else {
        (void)mouse_consume_latched_press(MOUSE_BTN_RIGHT, NULL, NULL);
    }
    bool right_released = !right_now && wm_prev_right;
    bool middle_pressed = middle_now && !wm_prev_middle;
    bool middle_released = !middle_now && wm_prev_middle;
    wm_prev_left = left_now;
    wm_prev_right = right_now;
    wm_prev_middle = middle_now;

    int sw = 0, sh = 0;
    wm_get_dims(&sw, &sh);
    wm_taskbar_layout_t tb;
    wm_get_taskbar_layout(sw, sh, &tb);

    wm_window_t *top_win = wm_get_focused();
    bool top_fullscreen = (top_win && top_win->fullscreen && !top_win->minimized);

    const int tb_box_y = tb.y + 2;
    const int tb_box_h = 17;

    if (right_pressed) {
        if (ms.y >= tb_box_y && ms.y < tb_box_y + tb_box_h && !top_fullscreen) {
            if (ms.x >= tb.tabs_x0 && ms.x < tb.tabs_x1) {
                int rel_x = (int)ms.x - tb.tabs_x0;
                int tab_idx = rel_x / tb.tab_stride;
                if (tab_idx < tb.max_tabs && (rel_x % tb.tab_stride) < tb.tab_w) {
                    int target_idx = taskbar_scroll_offset + tab_idx;
                    int cur_idx = 0;
                    for (wm_window_t *w = wm_head; w; w = w->next) {
                        if (!wm_window_is_visible_for_fg(w)) continue;
                        if (cur_idx == target_idx) {
                            if (wm_window_has_close_button(w)) {
                                wm_close_window_by_user(w);
                                if (taskbar_scroll_offset > 0 && taskbar_scroll_offset >= wm_count) {
                                    taskbar_scroll_offset = wm_count > 0 ? wm_count - 1 : 0;
                                }
                            }
                            break;
                        }
                        cur_idx++;
                    }
                }
            }
            else if (ms.x >= tb.lang_x && ms.x < tb.lang_x + tb.lang_w) {
                dynamic_keymap_cycle_prev();
            }
        }
    }
    if (left_pressed) {
        bool handled = false;
        drag_win = NULL;
        drag_mode = DRAG_NONE;
        if (!s_ptr_grab_active) {
            s_ptr_grab_pid = wm_hit_test_pointer_owner_locked((int)ms.x, (int)ms.y);
            s_ptr_grab_active = true;
        }

        if (ms.y >= tb.y && !top_fullscreen) {
            bool in_tb_btn_y = (ms.y >= tb_box_y && ms.y < tb_box_y + tb_box_h);
            if (in_tb_btn_y && ms.x >= tb.close_x && ms.x < tb.close_x + tb.close_w) {
                bool from_ap = !wm_is_owner_context();
                if (from_ap) {
                    __atomic_store_n(&s_wm_async_close_requested, true, __ATOMIC_SEQ_CST);
                    wm_unlock();
                } else {
                    wm_unlock();
                    wm_handle_close_button_click();
                }
                return;
            }
            if (!handled && in_tb_btn_y && ms.x >= tb.scroll_l_x && ms.x < tb.scroll_l_x + tb.scroll_w) {
                if (taskbar_scroll_offset > 0) taskbar_scroll_offset--;
                handled = true;
            }
            if (!handled && in_tb_btn_y && ms.x >= tb.scroll_r_x && ms.x < tb.scroll_r_x + tb.scroll_w) {
                if (taskbar_scroll_offset + tb.max_tabs < wm_count_visible_windows()) taskbar_scroll_offset++;
                handled = true;
            }
            if (!handled && in_tb_btn_y && ms.x >= tb.tabs_x0 && ms.x < tb.tabs_x1) {
                int rel_x = (int)ms.x - tb.tabs_x0;
                int tab_idx = rel_x / tb.tab_stride;
                int tab_in_x = rel_x % tb.tab_stride;
                if (tab_idx < tb.max_tabs && tab_in_x < tb.tab_w) {
                    int target_idx = taskbar_scroll_offset + tab_idx;
                    int close_btn_in_x = tb.tab_w - 9;
                    int close_btn_y = tb_box_y + (tb_box_h - 8) / 2;
                    int cur_idx = 0;
                    for (wm_window_t *w = wm_head; w; w = w->next) {
                        if (!wm_window_is_visible_for_fg(w)) continue;
                        if (cur_idx == target_idx) {
                            if (wm_window_has_close_button(w) &&
                                tab_in_x >= close_btn_in_x && tab_in_x < close_btn_in_x + 8 &&
                                ms.y >= close_btn_y && ms.y < close_btn_y + 8) {
                                wm_close_window_by_user(w);
                                int vis_cnt = wm_count_visible_windows();
                                if (taskbar_scroll_offset > 0 && taskbar_scroll_offset >= vis_cnt) {
                                    taskbar_scroll_offset = vis_cnt > 0 ? vis_cnt - 1 : 0;
                                }
                                handled = true;
                                break;
                            }
                            if (w->minimized) {
                                w->minimized = false;
                                wm_surface_dirty = true;
                                s_taskbar_dirty = true;
                                wm_set_focus(w);
                            } else if (w != wm_get_focused()) {
                                wm_set_focus(w);
                            } else {
                                w->minimized = true;
                                wm_surface_dirty = true;
                                s_taskbar_dirty = true;
                                for (wm_window_t *pw = wm_tail; pw; pw = pw->prev) {
                                    if (wm_window_is_visible_for_fg(pw) && !pw->minimized) {
                                        wm_set_focus(pw);
                                        break;
                                    }
                                }
                            }
                            handled = true;
                            break;
                        }
                        cur_idx++;
                    }
                }
            }
            if (!handled && in_tb_btn_y && ms.x >= tb.lang_x && ms.x < tb.lang_x + tb.lang_w) {
                dynamic_keymap_cycle_next();
                handled = true;
            }
            handled = true;
        }

        if (!handled) {
            for (wm_window_t *w = wm_tail; w; w = w->prev) {
                if (!wm_window_is_visible_for_fg(w)) continue;
                if (w->minimized) continue;

                int wx0 = (int)w->x - 2;
                int wy0 = (int)w->y - TITLEBAR_H - 2;
                int wx1 = (int)w->x + (int)w->w + 2;
                int wy1 = (int)w->y + (int)w->h + 2;

                if (ms.x >= wx0 && ms.x < wx1 && ms.y >= wy0 && ms.y < wy1) {
                    wm_set_focus(w);
                    handled = true;

                    if (!w->fullscreen && w->decor_style == WM_DECOR_DEFAULT) {
                        if (ms.y < (int)w->y) {
                            int titlebar_button_y = (int)w->y - TITLEBAR_H + 1;
                            bool in_titlebar_button_y =
                                ms.y >= titlebar_button_y && ms.y < titlebar_button_y + 8;

                            /* Fullscreen [+] */
                            if (in_titlebar_button_y && (int)w->w >= 40 &&
                                ms.x >= (int)w->x + (int)w->w - 36 &&
                                ms.x < (int)w->x + (int)w->w - 28) {
                                wm_set_fullscreen(w, true);
                                break;
                            }

                            /* Close [X] */
                            if (wm_window_has_close_button(w) && in_titlebar_button_y &&
                                ms.x >= (int)w->x + (int)w->w - 9 &&
                                ms.x < (int)w->x + (int)w->w - 1) {
                                wm_close_window_by_user(w);
                                break;
                            }

                            /* Maximize [^] / Restore [v] */
                            if (in_titlebar_button_y &&
                                ms.x >= (int)w->x + (int)w->w - 18 &&
                                ms.x < (int)w->x + (int)w->w - 10) {
                                wm_toggle_maximize(w);
                                break;
                            }

                            /* Minimize [_] */
                            if (in_titlebar_button_y &&
                                ms.x >= (int)w->x + (int)w->w - 27 &&
                                ms.x < (int)w->x + (int)w->w - 19) {
                                wm_minimize(w);
                                break;
                            }

                            uint32_t now = timer_millis();
                            if (last_title_click_win == w && (now - last_title_click_time) < 400) {
                                last_title_click_win = NULL;
                                wm_toggle_maximize(w);
                                break;
                            }
                            last_title_click_win = w;
                            last_title_click_time = now;

                            drag_mode = DRAG_MOVE;
                            drag_win = w;
                            drag_offset_x = (int16_t)(ms.x - w->x);
                            drag_offset_y = (int16_t)(ms.y - w->y);
                            drag_start_x = w->x;
                            drag_start_y = w->y;
                            drag_start_mx = ms.x;
                            drag_start_my = ms.y;
                            break;
                        }

                        /* Restrict resize hit-testing to the outer frame so client-area
                         * clicks (including custom-cursor apps) never start a resize drag. */
                        bool on_outer_frame =
                            (ms.x < (int)w->x || ms.x >= (int)w->x + (int)w->w ||
                             ms.y >= (int)w->y + (int)w->h);

                        if (on_outer_frame &&
                            ms.x >= (int)w->x + (int)w->w - 4 && ms.x <= (int)w->x + (int)w->w + 3 &&
                            ms.y >= (int)w->y + (int)w->h - 4 && ms.y <= (int)w->y + (int)w->h + 3) {
                            drag_mode = DRAG_RESIZE_BR;
                            drag_win = w;
                            drag_start_w = w->w;
                            drag_start_h = w->h;
                            drag_start_x = w->x;
                            drag_start_y = w->y;
                            drag_start_mx = ms.x;
                            drag_start_my = ms.y;
                            break;
                        }

                        if (on_outer_frame &&
                            ms.x >= (int)w->x - 3 && ms.x <= (int)w->x + 4 &&
                            ms.y >= (int)w->y + (int)w->h - 4 && ms.y <= (int)w->y + (int)w->h + 3) {
                            drag_mode = DRAG_RESIZE_BL;
                            drag_win = w;
                            drag_start_w = w->w;
                            drag_start_h = w->h;
                            drag_start_x = w->x;
                            drag_start_y = w->y;
                            drag_start_mx = ms.x;
                            drag_start_my = ms.y;
                            break;
                        }

                        if (ms.x >= (int)w->x - 3 && ms.x < (int)w->x &&
                            ms.y >= (int)w->y && ms.y <= (int)w->y + (int)w->h + 2) {
                            drag_mode = DRAG_RESIZE_L;
                            drag_win = w;
                            drag_start_w = w->w;
                            drag_start_h = w->h;
                            drag_start_x = w->x;
                            drag_start_y = w->y;
                            drag_start_mx = ms.x;
                            drag_start_my = ms.y;
                            break;
                        }

                        if (ms.x >= (int)w->x + (int)w->w && ms.x <= (int)w->x + (int)w->w + 3 &&
                            ms.y >= (int)w->y && ms.y <= (int)w->y + (int)w->h + 2) {
                            drag_mode = DRAG_RESIZE_R;
                            drag_win = w;
                            drag_start_w = w->w;
                            drag_start_h = w->h;
                            drag_start_x = w->x;
                            drag_start_y = w->y;
                            drag_start_mx = ms.x;
                            drag_start_my = ms.y;
                            break;
                        }

                        if (ms.y >= (int)w->y + (int)w->h && ms.y <= (int)w->y + (int)w->h + 3 &&
                            ms.x >= (int)w->x && ms.x <= (int)w->x + (int)w->w + 2) {
                            drag_mode = DRAG_RESIZE_B;
                            drag_win = w;
                            drag_start_w = w->w;
                            drag_start_h = w->h;
                            drag_start_x = w->x;
                            drag_start_y = w->y;
                            drag_start_mx = ms.x;
                            drag_start_my = ms.y;
                            break;
                        }
                    }

                    if (ms.x >= (int)w->x && ms.x < (int)w->x + (int)w->w &&
                        ms.y >= (int)w->y && ms.y < (int)w->y + (int)w->h) {
                        if (w->owner_pid == 0 || process_is_alive(w->owner_pid)) {
                            uint32_t click_data =
                                (((uint32_t)(ms.x - w->x) & 0xFFFF) << 16) |
                                ((uint32_t)(ms.y - w->y) & 0xFFFF);
                            wm_push_event(w, WM_EVENT_CLICK, click_data);
                        }
                    }
                    break;
                }
            }
        }
    } else if (left_now && drag_win != NULL) {
        if (drag_mode == DRAG_MOVE) {
            if (drag_win->maximized) {
                int dx = (int)ms.x - (int)drag_start_mx;
                int dy = (int)ms.y - (int)drag_start_my;
                if (dx * dx + dy * dy > 9) {
                    wm_restore_maximized_for_drag(drag_win, drag_start_mx, drag_start_my);
                }
            }
            if (!drag_win->maximized) {
                int16_t nx = (int16_t)(ms.x - drag_offset_x);
                int16_t ny = (int16_t)(ms.y - drag_offset_y);
                if (ny < TITLEBAR_H + 2) ny = TITLEBAR_H + 2;
                if (ny > (int16_t)(tb.y - 16)) ny = (int16_t)(tb.y - 16);
                if (nx < -(int16_t)drag_win->w + 30) nx = -(int16_t)drag_win->w + 30;
                if (nx > (int16_t)(sw - 30)) nx = (int16_t)(sw - 30);
                wm_move(drag_win, nx, ny);
            }
        } else if (drag_mode == DRAG_RESIZE_BR) {
            int max_ww = wm_max_win_w(sw);
            int max_wh = wm_max_win_h(sh);
            int nw = (int)drag_start_w + ((int)ms.x - (int)drag_start_mx);
            int nh = (int)drag_start_h + ((int)ms.y - (int)drag_start_my);
            if (nw < 1) nw = 1;
            if (nw > max_ww) nw = max_ww;
            if (nh < 1) nh = 1;
            if (nh > max_wh) nh = max_wh;
            drag_win->maximized = false;
            wm_resize(drag_win, (uint16_t)nw, (uint16_t)nh);
        } else if (drag_mode == DRAG_RESIZE_R) {
            int max_ww = wm_max_win_w(sw);
            int nw = (int)drag_start_w + ((int)ms.x - (int)drag_start_mx);
            if (nw < 1) nw = 1;
            if (nw > max_ww) nw = max_ww;
            drag_win->maximized = false;
            wm_resize(drag_win, (uint16_t)nw, drag_win->h);
        } else if (drag_mode == DRAG_RESIZE_B) {
            int max_wh = wm_max_win_h(sh);
            int nh = (int)drag_start_h + ((int)ms.y - (int)drag_start_my);
            if (nh < 1) nh = 1;
            if (nh > max_wh) nh = max_wh;
            drag_win->maximized = false;
            wm_resize(drag_win, drag_win->w, (uint16_t)nh);
        } else if (drag_mode == DRAG_RESIZE_L) {
            int nx, nw;
            wm_clamp_left_resize((int)ms.x - (int)drag_start_mx, wm_max_win_w(sw), &nx, &nw);
            drag_win->maximized = false;
            drag_win->x = (int16_t)nx;
            wm_resize(drag_win, (uint16_t)nw, drag_win->h);
        } else if (drag_mode == DRAG_RESIZE_BL) {
            int max_wh = wm_max_win_h(sh);
            int nx, nw;
            wm_clamp_left_resize((int)ms.x - (int)drag_start_mx, wm_max_win_w(sw), &nx, &nw);
            int nh = (int)drag_start_h + ((int)ms.y - (int)drag_start_my);
            if (nh < 1) nh = 1;
            if (nh > max_wh) nh = max_wh;
            drag_win->maximized = false;
            drag_win->x = (int16_t)nx;
            wm_resize(drag_win, (uint16_t)nw, (uint16_t)nh);
        }
    } else if (left_released) {
        bool was_dragging = (drag_mode != DRAG_NONE);
        if (drag_win && (drag_mode == DRAG_RESIZE_BR || drag_mode == DRAG_RESIZE_R || drag_mode == DRAG_RESIZE_B || drag_mode == DRAG_RESIZE_L || drag_mode == DRAG_RESIZE_BL)) {
            drag_win->saved_w = drag_win->w;
            drag_win->saved_h = drag_win->h;
            drag_win->saved_x = drag_win->x;
            drag_win->saved_y = drag_win->y;
            drag_win->maximized = false;
        }
        drag_mode = DRAG_NONE;
        drag_win = NULL;
        if (!was_dragging && top_win && wm_window_is_visible_for_fg(top_win) && !top_win->minimized &&
            (top_fullscreen || ms.y < tb.y) &&
            ms.x >= (int)top_win->x && ms.x < (int)top_win->x + (int)top_win->w &&
            ms.y >= (int)top_win->y && ms.y < (int)top_win->y + (int)top_win->h &&
            (top_win->owner_pid == 0u || process_is_alive(top_win->owner_pid))) {
            uint32_t mdata = (((uint32_t)(ms.x - top_win->x) & 0xFFFFu) << 16) |
                             ((uint32_t)(ms.y - top_win->y) & 0xFFFFu);
            wm_push_event(top_win, WM_EVENT_MOUSE_UP, mdata);
        }
        if (!ms.left_button && !ms.right_button && !ms.middle_button && ms.buttons == 0u) {
            s_ptr_grab_active = false;
            s_ptr_grab_pid = 0u;
        }
    } else if (!left_now && !right_now && !ms.middle_button && ms.buttons == 0u) {
        s_ptr_grab_active = false;
        s_ptr_grab_pid = 0u;
    }

    top_win = wm_get_focused();
    top_fullscreen = (top_win && top_win->fullscreen && !top_win->minimized);
    if (drag_mode == DRAG_NONE && top_win && wm_window_is_visible_for_fg(top_win) &&
        !top_win->minimized && (top_fullscreen || ms.y < tb.y) &&
        (top_win->owner_pid == 0u || process_is_alive(top_win->owner_pid))) {
        bool in_client = (ms.x >= (int)top_win->x && ms.x < (int)top_win->x + (int)top_win->w &&
                          ms.y >= (int)top_win->y && ms.y < (int)top_win->y + (int)top_win->h);
        if (in_client) {
            uint32_t mdata = (((uint32_t)(ms.x - top_win->x) & 0xFFFFu) << 16) |
                             ((uint32_t)(ms.y - top_win->y) & 0xFFFFu);
            if ((int)ms.x != s_prev_ev_mx || (int)ms.y != s_prev_ev_my) {
                wm_push_event(top_win, WM_EVENT_MOUSE_MOVE, mdata);
                s_prev_ev_mx = (int)ms.x;
                s_prev_ev_my = (int)ms.y;
            }
            if (right_pressed)   wm_push_event(top_win, WM_EVENT_MOUSE_RIGHT_DOWN, mdata);
            if (right_released)  wm_push_event(top_win, WM_EVENT_MOUSE_RIGHT_UP, mdata);
            if (middle_pressed)  wm_push_event(top_win, WM_EVENT_MOUSE_MIDDLE_DOWN, mdata);
            if (middle_released) wm_push_event(top_win, WM_EVENT_MOUSE_MIDDLE_UP, mdata);
            if (ms.dz != 0)      wm_push_event(top_win, WM_EVENT_MOUSE_WHEEL, (uint32_t)ms.dz);
        } else {
            s_prev_ev_mx = (int)ms.x;
            s_prev_ev_my = (int)ms.y;
        }
    }

    if (!wm_sess_active || !process_wm_has_focus() || !vga_is_graphics_mode()) {
        s_prev_gfx_mode = false;
        wm_unlock();
        return;
    }
    if (!s_prev_gfx_mode) {
        wm_surface_dirty = true;
        s_prev_gfx_mode = true;
    }

    if (process_is_batch_active() && process_get_separate_windows()) {
        process_t *disp_fg = process_get_displayed_foreground();
        int fg_wid = disp_fg ? disp_fg->window_id : -1;
        if (fg_wid != s_prev_fg_wid) {
            s_prev_fg_wid = fg_wid;
            wm_surface_dirty = true;
        }
    }

    for (wm_window_t *w = wm_head; w; ) {
        wm_window_t *next = w->next;
        if (w->dirty) {
            w->dirty = false;
            if (wm_window_is_visible_for_fg(w) && !w->minimized) {
                wm_surface_dirty = true;
            }
        }
        if (w->close_requested_ms != 0u && timer_elapsed_ms(w->close_requested_ms) >= 500u) {
            w->close_requested_ms = 0u;
            wm_force_close_window(w);
            if (!wm_sess_active) break;
            w = wm_head;
            continue;
        }
        w = next;
    }

    rtc_poll();

    {
        uint32_t now = timer_millis();
        if ((s_tb_time_overflow || s_tb_date_overflow || s_tb_tabs_overflow) &&
            (uint32_t)(now - s_clock_marquee_last_tick) >= 180u) {
            s_clock_marquee_last_tick = now;
            if (s_tb_time_overflow && s_tb_time_len > 0u) {
                s_time_marquee_off = (s_time_marquee_off + 1u) % ((uint32_t)s_tb_time_len + 7u);
            }
            if (s_tb_date_overflow && s_tb_date_len > 0u) {
                s_date_marquee_off = (s_date_marquee_off + 1u) % ((uint32_t)s_tb_date_len + 7u);
            }
            wm_window_t *fw = wm_get_focused();
            bool top_fs = (fw && fw->fullscreen && !fw->minimized && wm_window_is_visible_for_fg(fw));
            if (!top_fs) s_taskbar_dirty = true;
        }
    }

    if (!wm_surface_dirty) {
        uint32_t now = timer_millis();
        uint32_t cgen = rtc_generation();
        uint32_t clock_period = rtc_time_format_uses_subsecond() ? 50u : 180u;
        if (cgen != s_last_clock_gen || (uint32_t)(now - s_last_clock_check_ms) >= clock_period) {
            s_last_clock_check_ms = now;
            wm_window_t *fw = wm_get_focused();
            bool top_fs = (fw && fw->fullscreen && !fw->minimized && wm_window_is_visible_for_fg(fw));
            if (!top_fs && wm_refresh_clock_text()) {
                s_taskbar_dirty = true;
            }
        }
        if ((uint32_t)(now - s_last_slow_check_ms) >= 180u) {
            s_last_slow_check_ms = now;
            wm_window_t *fw = wm_get_focused();
            bool top_fs = (fw && fw->fullscreen && !fw->minimized && wm_window_is_visible_for_fg(fw));
            if (!top_fs) {
                const char *cur_lang = dynamic_keymap_get_name();
                if (!cur_lang || !cur_lang[0]) cur_lang = default_keymap_name;
                if (!s_last_lang_name || strcmp(cur_lang, s_last_lang_name) != 0) {
                    wm_set_lang_name(cur_lang);
                    s_taskbar_dirty = true;
                }
                if (wm_utf8_char_count(cur_lang) > 13u || s_tb_tabs_overflow) {
                    s_taskbar_dirty = true;
                }
                uint32_t mtick = now / 180u;
                if (!wm_surface_dirty && mtick != s_last_title_marquee_tick) {
                    for (wm_window_t *w = wm_head; w; w = w->next) {
                        if (!wm_window_is_visible_for_fg(w) || w->minimized || w->fullscreen || !w->title) continue;
                        if (w->decor_style != WM_DECOR_DEFAULT) continue;
                        int max_chars = ((int)w->w - 40) / 6;
                        if (max_chars > 0 && (int)wm_utf8_char_count(w->title) > max_chars) {
                            s_last_title_marquee_tick = mtick;
                            s_marquee_dirty = true;
                            break;
                        }
                    }
                }
            }
        }
    }

    static int s_prev_taskbar_scroll = 0;
    if (taskbar_scroll_offset != s_prev_taskbar_scroll) {
        s_prev_taskbar_scroll = taskbar_scroll_offset;
        s_taskbar_dirty = true;
    }

    wm_render_frame(sw, sh, (int)ms.x, (int)ms.y, true);
    wm_unlock();
}

bool wm_session_active(void) { return wm_sess_active; }

void wm_get_screen_bounds(int *out_w, int *out_h) {
    wm_get_dims(out_w, out_h);
}

void wm_session_start(void) {
    wm_lock();
    if (wm_sess_active) {
        wm_unlock();
        return;
    }

    process_t *fg = process_get_foreground();
    process_t *cur_proc = process_get_current();

    int screen_w = 0, screen_h = 0;
    wm_get_dims(&screen_w, &screen_h);
    wm_sess_active = true;
    bool should_switch_hw = process_wm_has_focus() ||
                            (cur_proc && fg && fg->window_id == cur_proc->window_id);
    if (should_switch_hw) {
        if (!vga_is_graphics_mode()) {
            vga_set_mode_13h_hardware();
        }
        vga_gfx_init_default_palette();
        mouse_set_bounds(screen_w, screen_h);
        keyboard_flush_queue();
        keyboard_flush_hardware();
    }

    wm_prev_left   = false;
    drag_mode      = DRAG_NONE;
    drag_win       = NULL;
    taskbar_scroll_offset = 0;
    wm_surface_dirty = true;
    s_taskbar_dirty = true;
    s_cursor_patch_valid = false;
    s_cursor_patch32_valid = false;
    s_hw_direct_active = false;
    s_hw_patch_valid = false;
    s_last_rendered_sw = 0;
    s_last_rendered_sh = 0;
    s_prev_gfx_mode = should_switch_hw;

    mouse_state_t ms;
    mouse_get_state(&ms);
    wm_render_frame(screen_w, screen_h, (int)ms.x, (int)ms.y, should_switch_hw);
    wm_unlock();
}

void wm_session_stop(void) {
    wm_lock();
    if (!wm_sess_active) {
        wm_unlock();
        return;
    }
    wm_sess_active = false;
    drag_mode      = DRAG_NONE;
    drag_win       = NULL;
    taskbar_scroll_offset = 0;
    wm_surface_dirty = true;
    s_taskbar_dirty = true;
    s_cursor_patch_valid = false;
    s_cursor_patch32_valid = false;
    s_hw_direct_active = false;
    s_hw_patch_valid = false;
    s_last_rendered_sw = 0;
    s_last_rendered_sh = 0;
    s_wm_backbuf32_w = 0;
    s_wm_backbuf32_h = 0;
    s_prev_gfx_mode = false;
    while (wm_head) wm_destroy_window(wm_head);
    if (s_hw_patch) {
        kfree(s_hw_patch);
        s_hw_patch = NULL;
        s_hw_patch_cap = 0;
    }
    if (s_cursor_patch32) {
        kfree(s_cursor_patch32);
        s_cursor_patch32 = NULL;
        s_cursor_patch32_cap = 0;
    }
    if (s_wm_backbuf32) {
        kfree(s_wm_backbuf32);
        s_wm_backbuf32 = NULL;
        s_wm_backbuf32_cap = 0;
    }
    if (wm_backbuf) {
        kfree(wm_backbuf);
        wm_backbuf = NULL;
        wm_backbuf_cap = 0;
    }
    keyboard_flush_queue();
    if (vga_is_graphics_mode()) {
        vga_set_mode_text_hardware();
        dynamic_keymap_reapply_fonts();
    }
    mouse_set_bounds_from_display();
    process_on_wm_windows_empty();
    wm_unlock();
}

void wm_on_resolution_changed(void) {
    wm_lock();
    if (!wm_sess_active) {
        wm_unlock();
        return;
    }
    int sw = 0, sh = 0;
    wm_get_dims(&sw, &sh);
    mouse_set_bounds(sw, sh);
    int max_ww = wm_max_win_w(sw);
    int max_wh = wm_max_win_h(sh);
    int tb_y = wm_taskbar_y(sh);
    for (wm_window_t *w = wm_head; w; w = w->next) {
        if (w->fullscreen) {
            int16_t orig_x = w->fullscreen_saved_x;
            int16_t orig_y = w->fullscreen_saved_y;
            uint16_t orig_w = w->fullscreen_saved_w;
            uint16_t orig_h = w->fullscreen_saved_h;
            wm_set_fullscreen(w, false);
            wm_set_fullscreen(w, true);
            w->fullscreen_saved_x = orig_x;
            w->fullscreen_saved_y = orig_y;
            w->fullscreen_saved_w = orig_w;
            w->fullscreen_saved_h = orig_h;
        } else if (w->maximized) {
            w->x = 2;
            w->y = TITLEBAR_H + 2;
            wm_resize(w, (uint16_t)max_ww, (uint16_t)max_wh);
        } else {
            if ((int)w->w > max_ww || (int)w->h > max_wh) {
                uint16_t nw = (int)w->w > max_ww ? (uint16_t)max_ww : w->w;
                uint16_t nh = (int)w->h > max_wh ? (uint16_t)max_wh : w->h;
                wm_resize(w, nw, nh);
            }
            int16_t max_x = (int16_t)(sw - 30);
            int16_t max_y = (int16_t)(tb_y - 16);
            int16_t nx = w->x > max_x ? max_x : w->x;
            int16_t ny = w->y > max_y ? max_y : w->y;
            if (nx != w->x || ny != w->y) {
                wm_move(w, nx, ny);
            }
        }
    }
    wm_invalidate_all();
    if (vga_is_graphics_mode()) {
        mouse_state_t ms;
        mouse_get_state(&ms);
        wm_render_frame(sw, sh, (int)ms.x, (int)ms.y, true);
    }
    wm_unlock();
}

void wm_terminal_putc(char c, uint8_t fg, uint8_t bg) {
    /* Terminal apps render directly to VGA text mode behind the WM. */
    (void)c;
    (void)fg;
    (void)bg;
}
