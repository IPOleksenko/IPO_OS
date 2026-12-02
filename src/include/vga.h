#ifndef ARCH_I386_VGA_H
#define ARCH_I386_VGA_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <kernel/utf.h>

enum vga_color {
    VGA_COLOR_BLACK = 0,
    VGA_COLOR_BLUE = 1,
    VGA_COLOR_GREEN = 2,
    VGA_COLOR_CYAN = 3,
    VGA_COLOR_RED = 4,
    VGA_COLOR_MAGENTA = 5,
    VGA_COLOR_BROWN = 6,
    VGA_COLOR_LIGHT_GREY = 7,
    VGA_COLOR_DARK_GREY = 8,
    VGA_COLOR_LIGHT_BLUE = 9,
    VGA_COLOR_LIGHT_GREEN = 10,
    VGA_COLOR_LIGHT_CYAN = 11,
    VGA_COLOR_LIGHT_RED = 12,
    VGA_COLOR_LIGHT_MAGENTA = 13,
    VGA_COLOR_LIGHT_BROWN = 14,
    VGA_COLOR_WHITE = 15,
};

void vga_probe_text_hardware(void);
uint16_t vga_get_width(void);
uint16_t vga_get_height(void);
uint16_t vga_get_pixel_width(void);
uint16_t vga_get_pixel_height(void);
volatile uint16_t *vga_get_memory(void);
uint8_t vga_get_char_width(void);
uint8_t vga_get_char_height(void);
void vga_get_text_mode_info(uint16_t *out_w, uint16_t *out_h, uint32_t *out_vram_addr);

#define VGA_WIDTH  (vga_get_width())
#define VGA_HEIGHT (vga_get_height())
#define VGA_MEMORY (vga_get_memory())

#define VGA_START_CURSOR_POSITION (VGA_WIDTH * 2)

static inline uint16_t vga_entry(unsigned char c, enum vga_color fg, enum vga_color bg) {
    return (uint16_t)c | ((bg << 4 | fg) << 8);
}

/* offset = row * VGA_WIDTH + col */
void vga_set_cursor(uint16_t offset);

void vga_show_cursor(void);

void vga_hide_cursor(void);

void vga_clear(enum vga_color fg, enum vga_color bg, bool show_cursor, int cursor_position);

/* Scrub 0xB8000 text VRAM to drop stale boot/unmapped bus artifacts */
void vga_sanitize_text_vram(void);

#define VGA_CURSOR_GLYPH_SLOT 0x1F

uint16_t vga_get_cursor_position(void);
bool vga_is_cursor_visible(void);
bool vga_is_graphics_mode(void);

uint16_t vga_increment_cursor_position(void);

uint16_t vga_decrement_cursor_position(void);

void vga_cursor_erase(void);

void vga_cursor_blink_tick(void);

void vga_cursor_reset_blink(void);

void vga_cursor_reset(void);
void vga_invalidate_cursor_glyph_cache(void);

const uint8_t *vga_default_font_get_glyph(uint8_t char_code);
void vga_default_font_copy_all(uint8_t *dst_4096);
const uint8_t* vga_font_get_cached_glyph(uint8_t char_code);
const uint8_t* vga_font_get_cached_glyph_ex(uint32_t char_code, size_t *out_w, size_t *out_h, size_t *out_len);
void vga_init_font_cache(void);

size_t vga_font_get_glyph_width(void);
size_t vga_font_get_glyph_height(void);
size_t vga_font_get_glyph_row_bytes(void);
size_t vga_font_get_glyph_bytes(void);
bool vga_font_set_glyph_dimensions(size_t width, size_t height);

typedef struct {
    uint32_t codepoint;
    uint32_t width;
    uint32_t height;
    const uint8_t *bitmap; /* 1-bit packed bitmap */
} dynamic_glyph_def_t;

void vga_load_font(uint8_t start_code, uint32_t count, const uint8_t *glyphs);
void vga_load_font_sized(uint32_t start_code, uint32_t count, size_t glyph_w, size_t glyph_h, const uint8_t *glyphs);
#include <types.h>

ipo_reg_t vga_plane2_font_enter(void);
void vga_plane2_font_exit(ipo_reg_t saved_flags);
int vga_font_load(const char *path);
int vga_load_cyrillic_font(const char *path);
int vga_font_load_database(const char *path);
void vga_font_clear_registry(void);
int vga_font_register_glyph(uint32_t codepoint, const uint8_t *bitmap);
int vga_font_register_glyph_sized(uint32_t codepoint, size_t glyph_w, size_t glyph_h, const uint8_t *bitmap);
void vga_font_apply_glyphs(const dynamic_glyph_def_t *glyphs, uint32_t count);
void vga_font_set_app_mode(bool is_app);
void vga_font_reapply_active(void);
void vga_font_reset_registry(void);
uint8_t utf8_to_vga_glyph(const char *str, size_t str_len, size_t *out_bytes);
int vga_font_get_info(char *name_buf, size_t name_size, uint32_t *out_count);
const char* vga_font_get_current_name(void);
const char* vga_font_get_current_path(void);
uint32_t vga_font_get_glyph_count(void);

#endif
