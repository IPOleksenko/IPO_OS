#include <kernel/terminal.h>

#include <vga.h>
#include <vga_gfx.h>
#include <driver/input/keyboard.h>
#include <driver/input/keymap/keymap.h>
#include <driver/input/keymap/dynamic_keymap.h>
#include <kernel/driver.h>
#include <file_system/ipo_fs.h>
#include <kernel/process.h>
#include <memory/kmalloc.h>
#include <system/timer.h>
#include <system/rtc.h>
#include <kernel/async.h>
#include <system/state.h>
#include <driver/sound.h>
#include <driver/ata/ata.h>
#include <ioport.h>
#include <system/run_cmd.h>
#include <wm.h>

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include <kernel/device.h>
#include <kernel/smp.h>
#include <memory/memory_map.h>
#include <driver/pci.h>
#include <driver/storage/block_dev.h>
#include <storage/storage_pool.h>
#include <driver/storage/partition.h>
#include <kernel/kmod.h>
#include <kernel/cpu_info.h>
#include <driver/virtio_gpu.h>
#include <driver/vbe_bga.h>

static bool terminal_input_locked = false;

void terminal_lock_input(void) {
    terminal_input_locked = true;
    serial_printf("[terminal] input locked\n");
}

void terminal_unlock_input(void) {
    terminal_input_locked = false;
    serial_printf("[terminal] input unlocked\n");
}

bool terminal_is_input_locked(void) {
    return terminal_input_locked;
}

#define SC_PAGE_UP   0x49
#define SC_PAGE_DOWN 0x51
#define SC_ARROW_UP  0x48
#define SC_ARROW_DOWN 0x50
#define SC_ARROW_LEFT 0x4B
#define SC_ARROW_RIGHT 0x4D
#define SC_HOME      0x47
#define SC_END       0x4F
#define SC_DELETE    0x53

#define PROMPT_FG VGA_COLOR_LIGHT_GREEN
#define INPUT_FG VGA_COLOR_LIGHT_GREY

static char *input_buf = NULL;
static size_t input_capacity = 0;
static size_t input_len = 0;
static size_t cursor_pos = 0;
static bool prompt_shown = false;
static int32_t prompt_start_cursor = 0;
static int32_t prompt_origin = 0;
static int32_t input_start_cursor = 0;
static bool terminal_suppress_external_hook = false;

#define TERMINAL_COMMAND_HISTORY_MAX 128

static char **command_history = NULL;
static int command_history_capacity = 0;
static int command_history_count = 0;
static int command_history_index = -1;
static uint32_t s_terminal_init_count = 0;
static char *s_serial_cmd_buf = NULL;
static size_t s_serial_cmd_cap = 0;
static size_t s_serial_cmd_len = 0;
static char *pending_terminal_input = NULL;
static bool pending_terminal_auto_exec = false;
static char *current_input_snapshot = NULL;
static size_t current_input_snapshot_cap = 0;

static char *terminal_cwd = NULL;

/* Keep old terminal_cwd if allocation fails. */
static void terminal_cwd_set(const char *path) {
    if (!path || !*path) path = "/";
    size_t len = strlen(path);
    char *buf = kmalloc(len + 1u);
    if (!buf) return;
    memcpy(buf, path, len + 1u);
    kfree(terminal_cwd);
    terminal_cwd = buf;
}

static void terminal_cwd_init(void) {
    if (!terminal_cwd) terminal_cwd_set("/");
}
static uint16_t *terminal_top_buffer = NULL;
static size_t terminal_top_cap = 0;
static uint16_t *terminal_bottom_buffer = NULL;
static size_t terminal_bottom_cap = 0;

static int top_buffer_count = 0;
static int bottom_buffer_count = 0;

static void init_scroll_buffer(uint16_t *buf, size_t lines) {
    if (!buf || lines == 0) return;
    uint16_t blank = vga_entry(' ', VGA_COLOR_LIGHT_GREY, VGA_COLOR_BLACK);
    for (size_t i = 0; i < lines * (size_t)VGA_WIDTH; i++) {
        buf[i] = blank;
    }
}

static inline process_t *active_separate_fg(void) {
    if (process_is_batch_active() && process_get_separate_windows()) {
        return process_get_foreground();
    }
    return NULL;
}

/* Terminal scrollback is the single intentionally bounded ring buffer:
 * once full, the oldest line is evicted so new lines are always preserved. */
#define TERMINAL_SCROLLBACK_MAX_LINES 2048u

static bool ensure_active_scroll_capacity(bool top, int needed_lines) {
    if (needed_lines <= 0) {
        return false;
    }
    if ((size_t)needed_lines > TERMINAL_SCROLLBACK_MAX_LINES) {
        return false; /* caller evicts oldest line in-place */
    }
    const size_t row_bytes = (size_t)VGA_WIDTH * sizeof(uint16_t);
    size_t max_lines = TERMINAL_SCROLLBACK_MAX_LINES;
    process_t *fg = active_separate_fg();
    if (fg) {
        if ((size_t)needed_lines > max_lines) return false;
        uint16_t **bufp = top ? &fg->scroll_top_buffer : &fg->scroll_bottom_buffer;
        int *capp = top ? &fg->scroll_top_capacity : &fg->scroll_bottom_capacity;
        if (*bufp && needed_lines <= *capp) return true;
        /* Shared workspace siblings alias *bufp, so only reallocate when unshared. */
        if (*bufp && (fg->text_screen_shared ||
            (fg->window_id > 0 && process_workspace_get_proc_count(fg->window_id) > 1))) {
            return false;
        }
        size_t old_cap = (*capp > 0) ? (size_t)*capp : 0u;
        size_t new_cap = (old_cap > 0u) ? old_cap : 128u;
        while (new_cap < (size_t)needed_lines) {
            if (new_cap > max_lines / 2u) {
                new_cap = max_lines;
                break;
            }
            new_cap *= 2u;
        }
        size_t bytes = 0u;
        if (!ipo_size_mul_ok(new_cap, row_bytes, &bytes)) return false;
        uint16_t *new_buf = *bufp ? (uint16_t *)krealloc(*bufp, bytes)
                                  : (uint16_t *)kmalloc(bytes);
        if (!new_buf) return false;
        init_scroll_buffer(new_buf + old_cap * (size_t)VGA_WIDTH, new_cap - old_cap);
        *bufp = new_buf;
        *capp = (int)new_cap;
        return true;
    }

    if ((size_t)needed_lines > max_lines) return false;
    uint16_t **bufp = top ? &terminal_top_buffer : &terminal_bottom_buffer;
    size_t *capp = top ? &terminal_top_cap : &terminal_bottom_cap;
    if (*bufp && (size_t)needed_lines <= *capp) return true;

    size_t old_cap = *capp;
    size_t new_cap = old_cap ? old_cap : 128u;
    while (new_cap < (size_t)needed_lines) {
        if (new_cap > max_lines / 2u) {
            new_cap = max_lines;
            break;
        }
        new_cap *= 2u;
    }
    size_t bytes = 0u;
    if (!ipo_size_mul_ok(new_cap, row_bytes, &bytes)) return false;
    uint16_t *new_buf = *bufp ? (uint16_t *)krealloc(*bufp, bytes)
                              : (uint16_t *)kmalloc(bytes);
    if (!new_buf) return false;
    init_scroll_buffer(new_buf + old_cap * (size_t)VGA_WIDTH, new_cap - old_cap);
    *bufp = new_buf;
    *capp = new_cap;
    return true;
}

static inline uint16_t *active_top_buffer(void) {
    process_t *fg = active_separate_fg();
    if (fg) {
        if (!fg->scroll_top_buffer) {
            ensure_active_scroll_capacity(true, 1);
        }
        return fg->scroll_top_buffer;
    }
    if (!terminal_top_buffer) {
        ensure_active_scroll_capacity(true, 1);
    }
    return terminal_top_buffer;
}

static inline int *active_top_count(void) {
    process_t *fg = active_separate_fg();
    return fg ? &fg->scroll_top_count : &top_buffer_count;
}

static inline uint16_t *active_bottom_buffer(void) {
    process_t *fg = active_separate_fg();
    if (fg) {
        if (!fg->scroll_bottom_buffer) {
            ensure_active_scroll_capacity(false, 1);
        }
        return fg->scroll_bottom_buffer;
    }
    if (!terminal_bottom_buffer) {
        ensure_active_scroll_capacity(false, 1);
    }
    return terminal_bottom_buffer;
}

static inline int *active_bottom_count(void) {
    process_t *fg = active_separate_fg();
    return fg ? &fg->scroll_bottom_count : &bottom_buffer_count;
}

void terminal_scroll_up(void);
void terminal_scroll_down(void);

static inline uint16_t terminal_top_row(void) {
    uint16_t w = VGA_WIDTH;
    return (w > 0u) ? (uint16_t)(VGA_START_CURSOR_POSITION / w) : 0u;
}

static inline uint16_t terminal_rows(void) {
    uint16_t h = VGA_HEIGHT;
    uint16_t top = terminal_top_row();
    return (h > top) ? (uint16_t)(h - top) : 0u;
}

void print_header_row(volatile uint16_t *row, size_t width) {
    if (!row || width == 0u) return;

    const char *os_name = "IPO_OS";
    const char *created_by = "Created by IPOleksenko";
    size_t os_len = strlen(os_name);
    size_t cr_len = strlen(created_by);

    for (size_t i = 0; i < os_len && i < width; i++) {
        row[i] = vga_entry(os_name[i], VGA_COLOR_LIGHT_GREEN, VGA_COLOR_BLACK);
    }

    if (width > cr_len) {
        for (size_t i = os_len; i < width - cr_len; i++) {
            row[i] = vga_entry(' ', VGA_COLOR_LIGHT_GREEN, VGA_COLOR_BLACK);
        }
        for (size_t i = 0; i < cr_len; i++) {
            row[width - cr_len + i] = vga_entry(created_by[i], VGA_COLOR_LIGHT_GREEN, VGA_COLOR_BLACK);
        }
    }
}

void print_header(void) {
    print_header_row(VGA_MEMORY, VGA_WIDTH);
    terminal_render_language_bar();
}

static uint32_t lang_bar_offset = 0;
static uint32_t lang_bar_last_tick_ms = 0;

static void render_bar_string_to_vga(uint16_t row_start, const char *str, size_t str_len) {
    vga_cursor_erase();
    volatile uint16_t *vga = VGA_MEMORY;
    size_t col = 0;
    size_t i = 0;
    while (i < str_len && col < (size_t)VGA_WIDTH) {
        size_t bytes = 1;
        uint8_t glyph = utf8_to_vga_glyph(&str[i], str_len - i, &bytes);
        vga[row_start + col] = vga_entry(glyph, VGA_COLOR_LIGHT_CYAN, VGA_COLOR_BLACK);
        col++;
        i += bytes;
    }
    while (col < (size_t)VGA_WIDTH) {
        vga[row_start + col] = vga_entry(' ', VGA_COLOR_LIGHT_CYAN, VGA_COLOR_BLACK);
        col++;
    }
}

void terminal_render_language_bar(void) {
    uint32_t count = dynamic_keymap_get_enabled_count();
    uint16_t row1_start = VGA_WIDTH;

    if (count <= 1) {
        vga_cursor_erase();
    volatile uint16_t *vga = VGA_MEMORY;
        for (size_t col = 0; col < (size_t)VGA_WIDTH; col++) {
            vga[row1_start + col] = vga_entry(' ', VGA_COLOR_LIGHT_CYAN, VGA_COLOR_BLACK);
        }
        return;
    }

    const char *lang_name = dynamic_keymap_get_name();
    if (lang_name == NULL || lang_name[0] == '\0') {
        lang_name = default_keymap_name;
    }
    size_t len = strlen(lang_name);

    if (len + 12 <= (size_t)VGA_WIDTH) {
        size_t bar_cap = len + 32u;
        char *bar_text = (char *)kmalloc(bar_cap);
        if (bar_text) {
            int prefix_len = snprintf(bar_text, bar_cap, "Keyboard Layout: %s", lang_name);
            if (prefix_len < 0) prefix_len = 0;
            render_bar_string_to_vga(row1_start, bar_text, (size_t)prefix_len);
            kfree(bar_text);
        }
    } else {
        /* Scroll long layout names as a marquee */
        const char *sep = "   ***   ";
        size_t sep_len = strlen(sep);
        size_t loop_len = len + sep_len;

        char *marquee_buf = (char *)kmalloc(VGA_WIDTH + 1);
        if (marquee_buf) {
            size_t col = 0;
            for (col = 0; col < (size_t)VGA_WIDTH; col++) {
                size_t idx = (lang_bar_offset + col) % loop_len;
                if (idx < len) {
                    marquee_buf[col] = lang_name[idx];
                } else {
                    marquee_buf[col] = sep[idx - len];
                }
            }
            marquee_buf[col] = '\0';
            render_bar_string_to_vga(row1_start, marquee_buf, col);
            kfree(marquee_buf);
        }
    }
}

void terminal_language_bar_tick(void) {
    if (vga_is_graphics_mode()) {
        return;
    }
    if (dynamic_keymap_get_enabled_count() <= 1) {
        return;
    }

    const char *lang_name = dynamic_keymap_get_name();
    if (lang_name == NULL) return;
    size_t len = strlen(lang_name);

    if (len + 12 <= (size_t)VGA_WIDTH) {
        return;
    }

    uint32_t now = timer_millis();
    if (now - lang_bar_last_tick_ms < 180u) {
        return;
    }
    lang_bar_last_tick_ms = now;

    const char *sep = "   ***   ";
    size_t loop_len = len + strlen(sep);
    lang_bar_offset = (lang_bar_offset + 1u) % (uint32_t)loop_len;

    terminal_render_language_bar();
}

static void read_line_from_vga(uint16_t row, uint16_t *buffer) {
    volatile uint16_t* vga = VGA_MEMORY;
    uint16_t offset = row * VGA_WIDTH;
    
    for (uint16_t col = 0; col < VGA_WIDTH; col++) {
        uint16_t val = vga[offset + col];
        uint8_t ch = val & 0xFF;
        uint8_t attr = (uint8_t)(val >> 8);
        if (ch == VGA_CURSOR_GLYPH_SLOT || ch == 0x00) {
            ch = ' ';
        }
        if (attr == 0 || (attr & 0x0F) == ((attr >> 4) & 0x0F)) {
            attr = 0x07;
        }
        buffer[col] = ((uint16_t)attr << 8) | ch;
    }
}

static void write_line_to_vga(uint16_t row, const uint16_t *buffer) {
    volatile uint16_t* vga = VGA_MEMORY;
    uint16_t offset = row * VGA_WIDTH;
    
    for (uint16_t col = 0; col < VGA_WIDTH; col++) {
        uint16_t val = buffer[col];
        uint8_t ch = val & 0xFF;
        uint8_t attr = (uint8_t)(val >> 8);
        if (ch == VGA_CURSOR_GLYPH_SLOT || ch == 0x00) {
            ch = ' ';
        }
        if (attr == 0 || (attr & 0x0F) == ((attr >> 4) & 0x0F)) {
            attr = 0x07;
        }
        vga[offset + col] = ((uint16_t)attr << 8) | ch;
    }
}

static size_t previous_rendered_vis_len = 0;

static size_t terminal_visual_offset(size_t index) {
    return terminal_visual_offset_range(input_buf, input_len, index);
}

size_t terminal_visual_offset_range(const char *buf, size_t len, size_t index) {
    size_t vcol = 0;
    for (size_t i = 0; i < index && i < len; i++) {
        unsigned char uc = (unsigned char)buf[i];
        if ((uc & 0xC0) == 0x80) {
            continue;
        }
        if (buf[i] == '\t') {
            size_t tab_spaces = 4 - (vcol % 4);
            if (tab_spaces == 0) tab_spaces = 4;
            vcol += tab_spaces;
        } else {
            vcol += 1;
        }
    }
    return vcol;
}

void terminal_render_text_line(int32_t *start_cursor_ptr,
                               const char *buf, size_t len,
                               uint8_t fg_color, size_t *prev_vis_len_ptr,
                               size_t cursor_pos, uint16_t *mirror_vram,
                               bool mirror_proc_cursor) {
    size_t vis_cursor = terminal_visual_offset_range(buf, len, cursor_pos);
    size_t vis_len = terminal_visual_offset_range(buf, len, len);
    int32_t *base_ptr = start_cursor_ptr ? start_cursor_ptr : &input_start_cursor;

    while (*base_ptr + (int32_t)vis_cursor >= VGA_WIDTH * VGA_HEIGHT ||
           *base_ptr + (int32_t)vis_len >= VGA_WIDTH * VGA_HEIGHT) {
        terminal_auto_scroll();
        if (base_ptr != &input_start_cursor) {
            *base_ptr -= VGA_WIDTH;
        }
    }

    vga_cursor_erase();
    volatile uint16_t *vga = VGA_MEMORY;
    size_t vcol = 0;
    size_t i = 0;
    while (i < len) {
        if (buf[i] == '\t') {
            size_t tab_spaces = 4 - (vcol % 4);
            if (tab_spaces == 0) tab_spaces = 4;
            for (size_t s = 0; s < tab_spaces; s++) {
                int32_t off = *base_ptr + (int32_t)(vcol + s);
                if (off >= VGA_START_CURSOR_POSITION && off < VGA_WIDTH * VGA_HEIGHT) {
                    uint16_t entry = vga_entry(' ', fg_color, VGA_COLOR_BLACK);
                    vga[off] = entry;
                    if (mirror_vram) mirror_vram[off] = entry;
                }
            }
            vcol += tab_spaces;
            i++;
        } else {
            size_t bytes = 1;
            uint8_t glyph = utf8_to_vga_glyph(&buf[i], len - i, &bytes);
            int32_t off = *base_ptr + (int32_t)vcol;
            if (off >= VGA_START_CURSOR_POSITION && off < VGA_WIDTH * VGA_HEIGHT) {
                uint16_t entry = vga_entry(glyph, fg_color, VGA_COLOR_BLACK);
                vga[off] = entry;
                if (mirror_vram) mirror_vram[off] = entry;
            }
            vcol += 1;
            i += bytes;
        }
    }

    size_t prev_vis_len = prev_vis_len_ptr ? *prev_vis_len_ptr : 0u;
    for (size_t col = vcol; col < prev_vis_len; col++) {
        int32_t off = *base_ptr + (int32_t)col;
        if (off >= VGA_START_CURSOR_POSITION && off < VGA_WIDTH * VGA_HEIGHT) {
            uint16_t entry = vga_entry(' ', fg_color, VGA_COLOR_BLACK);
            vga[off] = entry;
            if (mirror_vram) mirror_vram[off] = entry;
        }
    }
    if (prev_vis_len_ptr) {
        *prev_vis_len_ptr = vcol;
    }

    int32_t cur = *base_ptr + (int32_t)vis_cursor;
    if (cur < VGA_START_CURSOR_POSITION) cur = VGA_START_CURSOR_POSITION;
    if (cur >= VGA_WIDTH * VGA_HEIGHT) cur = VGA_WIDTH * VGA_HEIGHT - 1;
    vga_set_cursor((uint16_t)cur);
    vga_show_cursor();
    if (mirror_proc_cursor) {
        process_t *proc = process_get_current();
        if (proc) {
            proc->text_cursor_pos = (uint16_t)cur;
            proc->text_cursor_visible = true;
        }
    }
}

static void render_input_line(size_t previous_len) {
    (void)previous_len;

    /* Draw prompt BEFORE rendering input text & placing the cursor so cursor_pos == 0
     * (which places VGA_CURSOR_GLYPH_SLOT on input_start_cursor - 1) is not overwritten. */
    vga_cursor_erase();
    volatile uint16_t *vga = VGA_MEMORY;
    size_t cwd_len = strlen(terminal_cwd);
    int32_t p_cur = prompt_start_cursor;
    for (size_t i = 0; i < cwd_len; i++) {
        if (p_cur >= VGA_START_CURSOR_POSITION && p_cur < VGA_WIDTH * VGA_HEIGHT) {
            vga[p_cur] = vga_entry((unsigned char)terminal_cwd[i], PROMPT_FG, VGA_COLOR_BLACK);
        }
        p_cur++;
    }
    if (p_cur >= VGA_START_CURSOR_POSITION && p_cur < VGA_WIDTH * VGA_HEIGHT) {
        vga[p_cur] = vga_entry('>', PROMPT_FG, VGA_COLOR_BLACK);
    }
    p_cur++;
    if (p_cur >= VGA_START_CURSOR_POSITION && p_cur < VGA_WIDTH * VGA_HEIGHT) {
        vga[p_cur] = vga_entry(' ', PROMPT_FG, VGA_COLOR_BLACK);
    }

    terminal_render_text_line(&input_start_cursor, input_buf, input_len,
                              INPUT_FG, &previous_rendered_vis_len,
                              cursor_pos, NULL, false);
}

void terminal_on_external_output(void) {
    if (!prompt_shown || terminal_suppress_external_hook) {
        return;
    }

    vga_cursor_erase();
    volatile uint16_t *vga = VGA_MEMORY;
    uint16_t blank = vga_entry(' ', VGA_COLOR_LIGHT_GREY, VGA_COLOR_BLACK);

    int32_t start_clear = prompt_start_cursor >= VGA_START_CURSOR_POSITION ? prompt_start_cursor : VGA_START_CURSOR_POSITION;
    int32_t vis_extra = (int32_t)(previous_rendered_vis_len > input_len ? previous_rendered_vis_len : input_len);
    int32_t end_clear = input_start_cursor + vis_extra + 1;
    for (int32_t p = start_clear; p <= end_clear && p < VGA_WIDTH * VGA_HEIGHT; p++) {
        vga[p] = blank;
    }

    if (prompt_start_cursor >= VGA_START_CURSOR_POSITION && prompt_start_cursor < VGA_WIDTH * VGA_HEIGHT) {
        vga_set_cursor((uint16_t)prompt_start_cursor);
    } else {
        vga_set_cursor(VGA_START_CURSOR_POSITION);
    }
    prompt_shown = false;
}

static void ensure_input_buffer(size_t needed) {
    if (needed >= SIZE_MAX) return;
    size_t req = needed + 1u;
    if (input_buf == NULL || input_capacity < req) {
        size_t new_capacity = input_capacity ? input_capacity : 256u;
        while (new_capacity < req) {
            if (new_capacity > SIZE_MAX / 2u) {
                new_capacity = req;
                break;
            }
            new_capacity *= 2u;
        }
        char *new_buf = kmalloc(new_capacity);
        if (new_buf == NULL) {
            return;
        }
        memset(new_buf, 0, new_capacity);
        if (input_buf != NULL) {
            memcpy(new_buf, input_buf, input_len + 1u);
            kfree(input_buf);
        }
        input_buf = new_buf;
        input_capacity = new_capacity;
    }
}

void terminal_clear_command_history(void) {
    if (command_history != NULL) {
        for (int i = 0; i < command_history_count; i++) {
            if (command_history[i] != NULL) {
                kfree(command_history[i]);
                command_history[i] = NULL;
            }
        }
        kfree(command_history);
        command_history = NULL;
        command_history_capacity = 0;
    }
    command_history_count = 0;
    command_history_index = -1;
}

static void ensure_history_storage(void) {
    if (command_history != NULL) {
        return;
    }

    command_history_capacity = 16;
    command_history = (char **)kmalloc(command_history_capacity * sizeof(char *));
    if (command_history == NULL) {
        command_history_capacity = 0;
        return;
    }

    memset(command_history, 0, command_history_capacity * sizeof(char *));
}

static void reset_command_history(void) {
    ensure_history_storage();
    command_history_index = -1;
}

static void push_command_history(const char *cmd) {
    if (!cmd || !cmd[0]) {
        return;
    }

    ensure_history_storage();
    if (!command_history) {
        return;
    }

    if (command_history_count >= TERMINAL_COMMAND_HISTORY_MAX) {
        /* Evict oldest command so history stays bounded without dropping new entries */
        if (command_history[0] != NULL) {
            kfree(command_history[0]);
        }
        if (TERMINAL_COMMAND_HISTORY_MAX > 1) {
            memmove(&command_history[0],
                    &command_history[1],
                    (size_t)(TERMINAL_COMMAND_HISTORY_MAX - 1) * sizeof(char *));
        }
        command_history_count = TERMINAL_COMMAND_HISTORY_MAX - 1;
        command_history[command_history_count] = NULL;
    } else if (command_history_count >= command_history_capacity) {
        int new_cap = (command_history_capacity == 0) ? 16 : (command_history_capacity * 2);
        if (new_cap > TERMINAL_COMMAND_HISTORY_MAX) {
            new_cap = TERMINAL_COMMAND_HISTORY_MAX;
        }
        char **new_history = (char **)kmalloc((size_t)new_cap * sizeof(char *));
        if (!new_history) {
            return;
        }
        if (command_history && command_history_count > 0) {
            memcpy(new_history, command_history, (size_t)command_history_count * sizeof(char *));
            kfree(command_history);
        }
        memset(new_history + command_history_count, 0, (size_t)(new_cap - command_history_count) * sizeof(char *));
        command_history = new_history;
        command_history_capacity = new_cap;
    }

    size_t len = strlen(cmd);
    char *entry = (char *)kmalloc(len + 1u);
    if (!entry) {
        return;
    }
    memcpy(entry, cmd, len + 1u);

    command_history[command_history_count++] = entry;
    command_history_index = -1;
}

static void restore_snapshot_input(void);

static void load_history_command(int index) {
    if (index < 0 || index >= command_history_count) {
        return;
    }

    size_t old_len = input_len;
    ensure_input_buffer(strlen(command_history[index]));
    if (input_buf != NULL) {
        strcpy(input_buf, command_history[index]);
        input_len = strlen(input_buf);
        cursor_pos = input_len;
        render_input_line(old_len);
    }
}

static void apply_history_position(void) {
    if (command_history_index < 0) {
        restore_snapshot_input();
        return;
    }

    load_history_command(command_history_index);
}

static void restore_snapshot_input(void) {
    size_t old_len = input_len;
    if (current_input_snapshot == NULL) {
        input_len = 0;
        cursor_pos = 0;
        if (input_buf != NULL) {
            input_buf[0] = '\0';
        }
        render_input_line(old_len);
        return;
    }
    ensure_input_buffer(strlen(current_input_snapshot));
    if (input_buf != NULL) {
        strcpy(input_buf, current_input_snapshot);
        input_len = strlen(input_buf);
        cursor_pos = input_len;
        render_input_line(old_len);
    }
}

static void save_top_line(uint16_t row) {
    int *top_cnt = active_top_count();
    if (!top_cnt) return;
    if (!ensure_active_scroll_capacity(true, *top_cnt + 1)) {
        /* Buffer full (or ungrowable/shared): evict oldest line and overwrite tail */
        uint16_t *top_buf = active_top_buffer();
        if (!top_buf || *top_cnt <= 0) return;
        size_t row_bytes = (size_t)VGA_WIDTH * sizeof(uint16_t);
        if (*top_cnt > 1) {
            memmove(top_buf, top_buf + (size_t)VGA_WIDTH,
                    (size_t)(*top_cnt - 1) * row_bytes);
        }
        read_line_from_vga(row, top_buf + (size_t)(*top_cnt - 1) * (size_t)VGA_WIDTH);
        return;
    }
    uint16_t *top_buf = active_top_buffer();
    if (!top_buf) return;

    read_line_from_vga(row, top_buf + (size_t)(*top_cnt) * (size_t)VGA_WIDTH);
    (*top_cnt)++;
}

void terminal_scroll_down(void) {
    int *bot_cnt = active_bottom_count();
    int *top_cnt = active_top_count();
    uint16_t *bot_buf = active_bottom_buffer();
    uint16_t vga_w = VGA_WIDTH;

    if (!bot_buf || !bot_cnt || !top_cnt || *bot_cnt == 0) {
        return;
    }

    vga_cursor_erase();
    volatile uint16_t *vga = VGA_MEMORY;

    vga_cursor_erase();

    uint16_t top = terminal_top_row();
    uint16_t rows = terminal_rows();

    if (rows <= 1) {
        return;
    }

    if (prompt_shown) {
        prompt_start_cursor -= vga_w;
        input_start_cursor -= vga_w;
    }

    if (ensure_active_scroll_capacity(true, *top_cnt + 1)) {
        uint16_t *top_buf = active_top_buffer();
        if (top_buf) {
            read_line_from_vga(top, top_buf + (size_t)(*top_cnt) * (size_t)vga_w);
            (*top_cnt)++;
        }
    } else if (*top_cnt > 0) {
        uint16_t *top_buf = active_top_buffer();
        if (top_buf) {
            if (*top_cnt > 1) {
                memmove(top_buf, top_buf + (size_t)vga_w,
                        (size_t)(*top_cnt - 1) * (size_t)vga_w * sizeof(uint16_t));
            }
            read_line_from_vga(top, top_buf + (size_t)(*top_cnt - 1) * (size_t)vga_w);
        }
    }

    for (uint16_t r = 0; r < rows - 1; r++) {
        uint16_t src_offset = (top + r + 1) * vga_w;
        uint16_t dst_offset = (top + r) * vga_w;

        for (uint16_t c = 0; c < vga_w; c++) {
            uint16_t val = vga[src_offset + c];
            if ((val & 0xFF) == VGA_CURSOR_GLYPH_SLOT) {
                val = ((val >> 8) << 8) | ' ';
            }
            vga[dst_offset + c] = val;
        }
    }

    write_line_to_vga(top + rows - 1, bot_buf + (size_t)(*bot_cnt - 1) * (size_t)vga_w);
    (*bot_cnt)--;

    if (process_is_batch_active() && process_get_separate_windows()) {
        process_t *fg = process_get_foreground();
        if (fg && fg->text_vram_backup) {
            memcpy(fg->text_vram_backup, (const void *)vga, (size_t)vga_w * (size_t)VGA_HEIGHT * sizeof(uint16_t));
        }
    }

    if (*bot_cnt == 0) {
        vga_show_cursor();
    }
}

/* Scroll bottom history down to live view */
void terminal_return_to_present(void) {
    while (*active_bottom_count() > 0) {
        terminal_scroll_down();
    }
    vga_show_cursor();
}

int terminal_get_top_buffer_count(void) {
    return *active_top_count();
}

int terminal_get_bottom_buffer_count(void) {
    return *active_bottom_count();
}

void terminal_scroll_up(void) {
    int *top_cnt = active_top_count();
    int *bot_cnt = active_bottom_count();
    uint16_t *top_buf = active_top_buffer();
    uint16_t *bot_buf = active_bottom_buffer();
    uint16_t vga_w = VGA_WIDTH;

    if (!top_buf || !bot_buf || !top_cnt || !bot_cnt || *top_cnt == 0) {
        return;
    }

    vga_cursor_erase();
    volatile uint16_t *vga = VGA_MEMORY;

    vga_cursor_erase();

    uint16_t top = terminal_top_row();
    uint16_t rows = terminal_rows();

    if (rows <= 1) {
        return;
    }

    if (prompt_shown) {
        prompt_start_cursor += vga_w;
        input_start_cursor += vga_w;
    }

    vga_hide_cursor();

    if (ensure_active_scroll_capacity(false, *bot_cnt + 1)) {
        bot_buf = active_bottom_buffer();
        if (bot_buf) {
            read_line_from_vga(top + rows - 1, bot_buf + (size_t)(*bot_cnt) * (size_t)vga_w);
            (*bot_cnt)++;
        }
    }

    for (uint16_t r = rows - 1; r > 0; r--) {
        uint16_t src_offset = (top + r - 1) * vga_w;
        uint16_t dst_offset = (top + r) * vga_w;

        for (uint16_t c = 0; c < vga_w; c++) {
            uint16_t val = vga[src_offset + c];
            if ((val & 0xFF) == VGA_CURSOR_GLYPH_SLOT) {
                val = ((val >> 8) << 8) | ' ';
            }
            vga[dst_offset + c] = val;
        }
    }

    write_line_to_vga(top, top_buf + (size_t)(*top_cnt - 1) * (size_t)vga_w);
    (*top_cnt)--;

    if (process_is_batch_active() && process_get_separate_windows()) {
        process_t *fg = process_get_foreground();
        if (fg && fg->text_vram_backup) {
            memcpy(fg->text_vram_backup, (const void *)vga, (size_t)vga_w * (size_t)VGA_HEIGHT * sizeof(uint16_t));
        }
    }
}

const char *terminal_get_cwd(void) {
    if (!terminal_cwd) terminal_cwd_init();
    return terminal_cwd ? terminal_cwd : "/";
}

int terminal_set_cwd(const char *path) {
    if (!path || !*path) return -1;
    char *target = fs_make_absolute_path(path, NULL);
    if (!target) return -1;
    uint64_t ino;
    struct ipo_inode st;
    ipo_fs_lock();
    bool ok = (path_resolve(target, &ino) >= 0 && ipo_fs_stat(target, &st) &&
               (st.mode & IPO_INODE_TYPE_DIR) != 0);
    ipo_fs_unlock();
    if (!ok) {
        kfree(target);
        return -1;
    }
    terminal_cwd_set(target);
    kfree(target);
    return 0;
}

char* resolve_command_path(const char *cmd) {
    if (!cmd || !cmd[0]) return NULL;

    struct ipo_inode stat;
    bool explicit_path = cmd[0] == '/' || cmd[0] == '.' || fs_path_find_last_sep(cmd) != NULL;
    char *candidate = fs_make_absolute_path(cmd, NULL);
    ipo_fs_lock();
    if (explicit_path) {
        if (candidate && ipo_fs_stat(candidate, &stat) &&
            (stat.mode & IPO_INODE_TYPE_DIR) == 0) {
            ipo_fs_unlock();
            return candidate;
        }
        ipo_fs_unlock();
        if (candidate) kfree(candidate);
        return NULL;
    }
    if (candidate && ipo_fs_stat(candidate, &stat) &&
        (stat.mode & IPO_INODE_TYPE_DIR) == 0) {
        ipo_fs_unlock();
        return candidate;
    }
    if (candidate) kfree(candidate);

    candidate = fs_make_absolute_path(cmd, "/applications");
    if (candidate && ipo_fs_stat(candidate, &stat) &&
        (stat.mode & IPO_INODE_TYPE_DIR) == 0) {
        ipo_fs_unlock();
        return candidate;
    }
    if (candidate) kfree(candidate);

    candidate = fs_make_absolute_path(cmd, "/drivers");
    if (candidate && ipo_fs_stat(candidate, &stat) &&
        (stat.mode & IPO_INODE_TYPE_DIR) == 0) {
        ipo_fs_unlock();
        return candidate;
    }
    ipo_fs_unlock();
    if (candidate) kfree(candidate);
    return NULL;
}

bool terminal_is_builtin(const char *name) {
    if (!name || !*name) return false;
    static const char * const builtins[] = {
        "help",
        "clear",
        "pwd",
        "cd",
        "ls",
        "cat",
        "touch",
        "mkdir",
        "rm",
        "cp",
        "mv",
        "stat",
        "reboot",
        "shutdown",
        "reinstall_fs",
        "ps",
        "kill",
        "killall",
        "run",
        "df",
        "free",
        "drivers",
        "kernel_modules",
        "kernel_symbols",
        "storage",
        "keymap",
        "return",
        "rtc",
        "hardware",
        "cpuinfo",
        "startwm",
        "stopwm",
        "resolution",
        "cursor",
        NULL
    };
    for (int i = 0; builtins[i] != NULL; i++) {
        if (strcmp(name, builtins[i]) == 0) return true;
    }
    return false;
}

static void builtin_help(void) {
    printf("======================= IPO_OS SYSTEM HELP =======================\n");
    printf("\n");
    printf("1. BUILTIN SHELL COMMANDS & SYNTAX\n");
    printf("  [Navigation & Paths]\n");
    printf("    pwd\n");
    printf("      - Print absolute path of current working directory.\n");
    printf("    cd [path]\n");
    printf("      - Change working directory to target path.\n");
    printf("\n");
    printf("  [File & Directory Operations]\n");
    printf("    ls [path]\n");
    printf("      - List directory contents showing item type and file size.\n");
    printf("    cat <file...>\n");
    printf("      - Display contents of one or multiple files sequentially.\n");
    printf("    touch <file...>\n");
    printf("      - Create one or multiple new empty files.\n");
    printf("    mkdir <dir...>\n");
    printf("      - Create one or multiple new directories.\n");
    printf("    rm <path...>\n");
    printf("      - Delete one or multiple files or empty directories.\n");
    printf("    cp <src> <dst>\n");
    printf("      - Copy file to destination path or into destination directory.\n");
    printf("    mv <src> <dst>\n");
    printf("      - Move or rename a file or directory.\n");
    printf("    stat <path...>\n");
    printf("      - Display inode number, type, size, protection and extents info.\n");
    printf("\n");
    printf("  [Process & Task Management]\n");
    printf("    ps\n");
    printf("      - List all active and background processes with PID, state, memory.\n");
    printf("    kill <pid>\n");
    printf("      - Terminate a running or background process and free its resources.\n");
    printf("    killall\n");
    printf("      - Terminate all active processes and stop background async tasks.\n");
    printf("    run <prog> [args] [OP <prog> [args] ...]\n");
    printf("      - Launch executables with multitasking batch operators:\n");
    printf("          &   - run each program in a separate workspace\n");
    printf("                (separate text buffers / separate startwm workspaces).\n");
    printf("          &&  - run programs asynchronously in a single shared workspace\n");
    printf("                (main terminal / same startwm desktop with all windows open).\n");
    printf("          |   - wait for left program to complete and pass return code to right.\n");
    printf("          ;   - wait until program completes, then run next program.\n");
    printf("        Switch workspaces: Ctrl + Page Up / Ctrl + Page Down; exit: Ctrl + C.\n");
    printf("\n");
    printf("  [Graphics & Display]\n");
    printf("    startwm\n");
    printf("      - Start the WM session.\n");
    printf("    stopwm\n");
    printf("      - Stop the WM session.\n");
    printf("    resolution <show | default | set <width> <height>>\n");
    printf("      - Use 'show' to display the current graphics output resolution.\n");
    printf("        Use 'default' to restore the default resolution, or\n");
    printf("        'set <width> <height>' to choose a resolution in pixels.\n");
    printf("        width, height - Horizontal and vertical resolution in pixels (>= 1).\n");
    printf("    cursor <show | default | set <width> <height>>\n");
    printf("      - Use 'show' to display the current WM mouse cursor size.\n");
    printf("        Use 'default' to restore the automatic size (11 x 16), or\n");
    printf("        'set <width> <height>' to specify a size in pixels.\n");
    printf("        width, height - Horizontal and vertical cursor size in pixels (>= 1).\n");
    printf("  [Drivers & Kernel Modules]\n");
    printf("    drivers [list | status | info <pid|name> | unload <pid|name>]\n");
    printf("      - View and stop active drivers (run a driver app to add it; one app may provide multiple drivers):\n");
    printf("          list (default)     : Show all running drivers with their PID, name, app, capabilities, and description.\n");
    printf("          status             : Show how many drivers and driver apps are currently running.\n");
    printf("          info <pid|name>    : Show full details for a driver by name or for all drivers of the given PID.\n");
    printf("          unload <pid|name>  : Stop a driver by name, or stop all drivers belonging to the given PID.\n");
    printf("    kernel_modules [list | status | info <id|name> | unload <id|name> | symbols [filter]]\n");
    printf("      - View and unload active kernel modules (run a module app to add it; one app may provide multiple modules):\n");
    printf("          list (default)     : Show all loaded kernel modules with their ID, name, author, size, and status.\n");
    printf("          status             : Show how many kernel modules are loaded and how many kernel symbols are available.\n");
    printf("          info <id|name>     : Show full details for a kernel module by its ID or name.\n");
    printf("          unload <id|name>   : Disable and remove a loaded kernel module by its ID or name.\n");
    printf("          symbols [filter]   : Show available kernel symbols, optionally filtered by text.\n");
    printf("    kernel_symbols [filter]\n");
    printf("      - Alias for 'kernel_modules symbols [filter]': show available kernel symbols.\n");
    printf("\n");
    printf("  [Hardware Resources & Infrastructure]\n");
    printf("    hardware [overview | list | cpu | memory | pci | storage | network | usb | refresh | info <id> | status]\n");
    printf("      - Inspect hardware resources scanned directly from hardware buses & tables:\n");
    printf("          overview (default): Summary of CPU, memory, PCI devices, ATA/IDE storage, network interfaces, and device registry statistics.\n");
    printf("          list               : Table of all discovered hardware & ACPI devices with IDs and resources.\n");
    printf("          cpu                : CPU vendor/brand/features, logical cores table, and SMP status.\n");
    printf("          memory             : BIOS E820 physical memory map and managed memory pools.\n");
    printf("          pci                : Enumerated PCI bus devices (B:S.F, Vendor:Device, Class:Subclass, IRQ).\n");
    printf("          storage            : Detected ATA/IDE drives (model, serial, bios, capacity) and pool size.\n");
    printf("          network            : Physical PCI network controllers and hardware resources.\n");
    printf("          usb                : Discovered PCI USB host controllers and resources.\n");
    printf("          refresh            : Re-enumerate hardware buses (SMP, E820, PCI, ATA, ACPI) and rebuild registry.\n");
    printf("          info <id>          : Detailed hardware resource report for device <id> from 'hardware list'.\n");
    printf("          status             : System hardware health and device count breakdown by state and type.\n");
    printf("    cpuinfo\n");
    printf("      - Display detailed CPU vendor, brand, cache, and instruction feature flags.\n");
    printf("    storage [list | status | usage | check | create [uuid] [dev] | add <dev> | recover | save]\n");
    printf("      - Manage multi-disk storage pool, block devices, partitions, superblocks, and WAL journal:\n");
    printf("          list (default)     : Show storage pool configuration, member disks, transaction journal statistics, physical block devices, and partition tables.\n");
    printf("          status             : Show unified storage pool state, superblock LBAs, WAL journal, and members.\n");
    printf("          usage              : Show volume space usage, active filesystem stats, and member drive breakdown.\n");
    printf("          check              : Verify sector 0, primary/backup superblock CRCs, partitions, and WAL journal.\n");
    printf("          create [uuid] [dev]: Create a persistent storage pool with optional UUID on target block device.\n");
    printf("          add <dev>          : Attach a physical block device (by hardware serial/name or index) to the pool.\n");
    printf("          recover            : Scan on-disk WAL journal and resolve uncommitted/interrupted transactions.\n");
    printf("          save               : Synchronize primary and backup superblock metadata to all online member disks.\n");
    printf("\n");
    printf("  [Disk & Memory Info]\n");
    printf("    df\n");
    printf("      - Show storage pool, block size, blocks, space, inodes, and partition information.\n");
    printf("    free\n");
    printf("      - Show kernel heap start, total, used, available, allocated, freed, free space, overhead, and block statistics.\n");
    printf("    keymap [list | on <id/name> | off <id/name> | rm <id/name>]\n");
    printf("      - Manage keyboard layouts: list registered layouts, enable (on), disable (off), or remove (rm).\n");
    printf("    return [on | off]\n");
    printf("      - Toggle display of process exit return value.\n");
    printf("    rtc [status | resync | fmt <format> | timefmt <format> | datefmt <format> | show <format> | set <spec> | set ns <N> | set ms <N> | set sec <N> | set days <N> | add <unit> <amount>]\n");
    printf("      - Manage hardware MC146818 CMOS RTC and IRQ8 real-time clock and calendar:\n");
    printf("          (no arguments)     : Show live date, time, active formats, total counters, and CMOS/IRQ8 status.\n");
    printf("          status             : Show hardware CMOS registers, battery state (VRT), resolution, and IRQ8 counters.\n");
    printf("          resync             : Force an immediate UIP-safe re-read from hardware CMOS RTC registers.\n");
    printf("          fmt <format>       : Set StartWM top-line and shell time format using any tokens, order, and '...' text.\n");
    printf("          timefmt <format>   : Set StartWM top-line and shell time format using any tokens, order, and '...' text.\n");
    printf("          datefmt <format>   : Set StartWM bottom-line and shell date format using any tokens, order, and '...' text.\n");
    printf("          show <format>      : Format live RTC once with any custom pattern without saving it.\n");
    printf("          set <spec>         : Write date/time to CMOS RTC ('YYYY-MM-DD HH:MM:SS.nnnnnnnnn', 'DD.MM.YYYY', 'HH:MM:SS').\n");
    printf("          set ns <N>         : Set hardware RTC from total nanoseconds since year 0.\n");
    printf("          set ms <N>         : Set hardware RTC from total milliseconds since year 0.\n");
    printf("          set sec <N>        : Set hardware RTC from total seconds since year 0.\n");
    printf("          set days <N>       : Set hardware RTC calendar date from total days since year 0.\n");
    printf("          add <unit> <amount>: Shift hardware RTC by +/- ns, us, ms, sec, min, hour, day, week, month, or year.\n");
    printf("          Format tokens      :\n");
    printf("            Y / YYYY / YY    : Full year / year padded to >=4 digits / 2-digit year (00..99).\n");
    printf("            M / MO / MM      : Month (1..12) / 2-digit month (01..12) / 2-digit month or minute (by context).\n");
    printf("            D / DD           : Day of month without padding (1..31) / 2-digit day of month (01..31).\n");
    printf("            H / HH           : 24-hour clock hour without padding (0..23) / 2-digit 24-hour (00..23).\n");
    printf("            h / hh           : 12-hour clock hour without padding (1..12) / 2-digit 12-hour (01..12).\n");
    printf("            S / SS           : Seconds without padding (0..59) / 2-digit seconds (00..59).\n");
    printf("            Ms / MsMs        : Milliseconds without padding (0..999) / 3-digit zero-padded milliseconds (000..999).\n");
    printf("            Ns / NsNs        : Nanoseconds without padding (0..999999999) / 9-digit zero-padded nanoseconds.\n");
    printf("            AM / PM / TT     : 12-hour period indicator ('AM' or 'PM').\n");
    printf("            TS / TM / TH / TD: Total seconds / minutes / hours / days since year 0.\n");
    printf("            TMS / TNS        : Total milliseconds / total nanoseconds since year 0.\n");
    printf("            '...'            : Literal quoted text (use '' for a single quote character).\n");
    printf("\n");
    printf("  [System & Power Controls]\n");
    printf("    clear\n");
    printf("      - Clear terminal screen and reset VGA scrollback buffer.\n");
    printf("    reboot\n");
    printf("      - Reboot hardware via 8042 controller, port 0x92 or triple fault.\n");
    printf("    shutdown\n");
    printf("      - Power off machine via ACPI/APM or halt CPU execution safely.\n");
    printf("    reinstall_fs\n");
    printf("      - Completely reinstall filesystem on disk (wipes FS and resets to defaults).\n");
    printf("    help\n");
    printf("      - Display this full system documentation and command reference.\n");
    printf("\n");
    printf("2. FILE & DIRECTORY PATH SYNTAX\n");
    printf("  IPO_OS uses unified path resolution across all shell commands and applications:\n");
    printf("  - Absolute paths : Start with '/'.\n");
    printf("  - Relative paths : Relative to current working directory.\n");
    printf("  - Current dir    : '.' refers to current directory.\n");
    printf("  - Parent dir     : '..' ascends to parent directory.\n");
    printf("  - Root           : '~' represents the root directory '/'.\n");
    printf("  - Redundant '/'  : Multiple slashes '//', '///' are automatically collapsed to a single '/'.\n");
    printf("  - Paths w/spaces : Wrap path in quotes or escape with '\\'.\n");
    printf("\n");
    printf("3. RUNNING COMMANDS AND APPLICATIONS\n");
    printf("  Run built-in system commands or executable applications in three ways:\n");
    printf("  - Built-in system commands take priority over applications with the same name.\n");
    printf("    Use an explicit path to run an application that has a built-in command name.\n");
    printf("  [Method 1: Direct Name (Directory Search)]\n");
    printf("    Syntax: <command> [arguments...]\n");
    printf("    - Searches the current directory, then /applications.\n");
    printf("  [Method 2: Explicit Path]\n");
    printf("    Syntax: <path/to/command-or-application> [arguments...]\n");
    printf("    - Run a command or application by specifying its path.\n");
    printf("  [Method 3: Batch Startup Script]\n");
    printf("    - Reads commands line-by-line from '/autorun' during kernel boot.\n");
    printf("\n");
    printf("4. TERMINAL SHORTCUTS & KEYBOARD CONTROLS\n");
    printf("   - Ctrl + Page Up         : Switch to previous multitasking workspace.\n");
    printf("   - Ctrl + Page Down       : Switch to next multitasking workspace.\n");
    printf("   - Ctrl + Left/Right Shift: Cycle keyboard layout backwards / forwards.\n");
    printf("   - Alt + Left/Right Shift : Cycle keyboard layout backwards / forwards.\n");
    printf("   - Ctrl + C               : Interrupt active task or exit a finished workspace.\n");
    printf("   - Page Up / Page Down    : Scroll terminal output up / down.\n");
    printf("   - Up / Down Arrows       : Command history navigation.\n");
    printf("   - Left / Right Arrows    : Move cursor across current line.\n");
    printf("   - Home / End             : Move cursor to beginning / end of line.\n");
    printf("\n");
    printf("5. WINDOW MANAGER SHORTCUTS & CONTROLS\n");
    printf("   - Ctrl + Tab             : Switch focus to next window.\n");
    printf("   - Ctrl + Shift + Tab     : Switch focus to previous window.\n");
    printf("   - F11                    : Toggle fullscreen on focused window.\n");
    printf("   - Ctrl + Arrow Keys      : Move focused window.\n");
    printf("   - Ctrl + Page Up         : Switch to previous multitasking workspace.\n");
    printf("   - Ctrl + Page Down       : Switch to next multitasking workspace.\n");
    printf("   - F2                     : Cycle active keyboard layout.\n");
    printf("   - Ctrl + Left/Right Shift: Cycle keyboard layout backwards / forwards.\n");
    printf("   - Alt + Left/Right Shift : Cycle keyboard layout backwards / forwards.\n");
    printf("   - Window Controls:\n");
    printf("        [+]                 : Toggle fullscreen mode without borders or taskbar.\n");
    printf("        [_]                 : Minimize the window while keeping its tab on the taskbar.\n");
    printf("        [^]                 : Maximize the window to fill the desktop work area.\n");
    printf("        [v]                 : Restore a maximized window to its previous size and position.\n");
    printf("        [X]                 : Close the window and remove its tab from the taskbar.\n");
    printf("   - Titlebar Double-Click  : Maximize the window to fill the desktop work area, or restore its previous size.\n");
    printf("   - Titlebar Drag          : Move window (automatically restores if maximized).\n");
    printf("   - Window Border Drag     : Resize window using its outer edges or corners.\n");
    printf("   - Window Click           : Focus and raise an unfocused window.\n");
    printf("   - Taskbar Tabs           : Click to focus, minimize if active, or restore a window; click [x] or right-click to close.\n");
    printf("   - Taskbar < / >          : Scroll taskbar tabs left / right.\n");
    printf("   - Taskbar [Close]        : Close focused workspace or exit window manager mode.\n");
    printf("   - Taskbar Language Box   : Left-click: next layout; right-click: previous layout.\n");
    printf("\n");
    printf("6. SYSTEM STATUS & LANGUAGE BAR\n");
    printf("  [Top Language Bar Operation]\n");
    printf("    - Status bar displays currently active keyboard layout below system header.\n");
    printf("    - Automatically hidden when only one layout is enabled in the system.\n");
    printf("    - Automatically visible when two or more layouts are enabled.\n");
    printf("    - Updates dynamically in real time upon switching or enabling/disabling layouts.\n");
}

void builtin_clear(void) {
    vga_clear(
        VGA_COLOR_WHITE,
        VGA_COLOR_BLACK,
        true,
        VGA_START_CURSOR_POSITION
    );
    print_header();

    init_scroll_buffer(terminal_top_buffer, terminal_top_cap);
    init_scroll_buffer(terminal_bottom_buffer, terminal_bottom_cap);

    process_t *fg = active_separate_fg();
    if (fg) {
        if (fg->scroll_top_buffer && fg->scroll_top_capacity > 0) {
            init_scroll_buffer(fg->scroll_top_buffer, (size_t)fg->scroll_top_capacity);
        }
        if (fg->scroll_bottom_buffer && fg->scroll_bottom_capacity > 0) {
            init_scroll_buffer(fg->scroll_bottom_buffer, (size_t)fg->scroll_bottom_capacity);
        }
    }

    *active_top_count() = 0;
    *active_bottom_count() = 0;
    top_buffer_count = 0;
    bottom_buffer_count = 0;
    input_start_cursor = VGA_START_CURSOR_POSITION;
    prompt_start_cursor = VGA_START_CURSOR_POSITION;
    cursor_pos = 0;
    previous_rendered_vis_len = 0;
}

void terminal_clear_buffer(void) {
    builtin_clear();
    prompt_shown = false;
    input_len = 0;
    cursor_pos = 0;
    if (input_buf != NULL) {
        input_buf[0] = '\0';
    }
}

static void builtin_pwd(void) {
    printf("%s\n", terminal_cwd);
}

static bool parse_resolution_dimension(const char *text, int *out_value,
                                      bool *out_of_range) {
    if (out_of_range) *out_of_range = false;
    if (!text || !*text || !out_value) return false;
    uint32_t value = 0;
    for (const char *p = text; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        uint32_t digit = (uint32_t)(*p - '0');
        if (value > (0x7FFFFFFFu - digit) / 10u) {
            if (out_of_range) *out_of_range = true;
            return false;
        }
        value = value * 10u + digit;
    }
    *out_value = (int)value;
    return true;
}

static const char *normalize_positive_decimal(const char *text, bool *out_zero) {
    if (out_zero) *out_zero = false;
    if (!text || !*text) return NULL;
    for (const char *p = text; *p; p++) {
        if (*p < '0' || *p > '9') return NULL;
    }
    while (*text == '0' && text[1] != '\0') text++;
    if (*text == '0') {
        if (out_zero) *out_zero = true;
        return NULL;
    }
    return text;
}

static void builtin_resolution(int argc, char **argv) {
    const char *vw_str = NULL;
    const char *vh_str = NULL;
    if (argc == 1) {
        printf("resolution: missing argument; use 'show', 'default', or 'set <width> <height>'\n");
        return;
    }

    if (argc == 2 && strcmp(argv[1], "show") == 0) {
        udt_val_t aw, ah;
        udt_val_init(&aw, UDT_KIND_UINT);
        udt_val_init(&ah, UDT_KIND_UINT);
        vga_gfx_get_resolution(&aw, &ah);
        size_t alw = udt_to_dec_str(aw, NULL, 0u);
        size_t alh = udt_to_dec_str(ah, NULL, 0u);
        char *awb = (char *)kmalloc(alw + 1u);
        char *ahb = (char *)kmalloc(alh + 1u);
        if (awb) udt_to_dec_str(aw, awb, alw + 1u);
        if (ahb) udt_to_dec_str(ah, ahb, alh + 1u);
        printf("Selected graphics output: %s x %s\n", awb ? awb : "?", ahb ? ahb : "?");
        if (awb) kfree(awb);
        if (ahb) kfree(ahb);
        udt_val_destroy(&aw);
        udt_val_destroy(&ah);
        return;
    } else if (argc == 2 && strcmp(argv[1], "default") == 0) {
        vga_gfx_reset_default_resolution();
        udt_val_t aw, ah;
        udt_val_init(&aw, UDT_KIND_UINT);
        udt_val_init(&ah, UDT_KIND_UINT);
        vga_gfx_get_resolution(&aw, &ah);
        size_t alw = udt_to_dec_str(aw, NULL, 0u);
        size_t alh = udt_to_dec_str(ah, NULL, 0u);
        char *awb = (char *)kmalloc(alw + 1u);
        char *ahb = (char *)kmalloc(alh + 1u);
        if (awb) udt_to_dec_str(aw, awb, alw + 1u);
        if (ahb) udt_to_dec_str(ah, ahb, alh + 1u);
        printf("Graphics output reset to terminal size: %s x %s\n", awb ? awb : "?", ahb ? ahb : "?");
        if (awb) kfree(awb);
        if (ahb) kfree(ahb);
        udt_val_destroy(&aw);
        udt_val_destroy(&ah);
        return;
    } else if (argc == 2 && strcmp(argv[1], "set") == 0) {
        printf("resolution: missing argument; use 'show', 'default', or 'set <width> <height>'\n");
        return;
    } else if (argc == 4 && strcmp(argv[1], "set") == 0) {
        bool wz = false, hz = false;
        vw_str = normalize_positive_decimal(argv[2], &wz);
        vh_str = normalize_positive_decimal(argv[3], &hz);
        if (!vw_str || !vh_str) {
            if (wz || hz) {
                printf("resolution: width and height must be positive integers (>= 1)\n");
            } else {
                printf("Usage: resolution <show | default | set <width> <height>>\n");
            }
            return;
        }
    } else {
        printf("Usage: resolution <show | default | set <width> <height>>\n");
        return;
    }

    udt_val_t req_w = udt_from_dec_str(UDT_KIND_UINT, vw_str);
    udt_val_t req_h = udt_from_dec_str(UDT_KIND_UINT, vh_str);
    udt_hw_result_t hw_res;
    udt_hw_result_init(&hw_res);
    bool applied = vga_gfx_set_resolution(&req_w, &req_h, &hw_res);
    if (!applied) {
        udt_val_t aw, ah;
        udt_val_init(&aw, UDT_KIND_UINT);
        udt_val_init(&ah, UDT_KIND_UINT);
        vga_gfx_get_resolution(&aw, &ah);
        size_t wlen = udt_to_dec_str(req_w, NULL, 0u) + 1u;
        size_t hlen = udt_to_dec_str(req_h, NULL, 0u) + 1u;
        size_t awlen = udt_to_dec_str(aw, NULL, 0u) + 1u;
        size_t ahlen = udt_to_dec_str(ah, NULL, 0u) + 1u;
        char *w_full = (char *)kmalloc(wlen);
        char *h_full = (char *)kmalloc(hlen);
        char *aw_full = (char *)kmalloc(awlen);
        char *ah_full = (char *)kmalloc(ahlen);
        if (w_full && h_full) {
            udt_to_dec_str(req_w, w_full, wlen);
            udt_to_dec_str(req_h, h_full, hlen);
            if (aw_full) udt_to_dec_str(aw, aw_full, awlen);
            if (ah_full) udt_to_dec_str(ah, ah_full, ahlen);
            printf("resolution: device '%s' (%u-bit protocol, status=%d) did not apply %s x %s; active output is %s x %s\n",
                   hw_res.device_name ? hw_res.device_name : "unknown",
                   hw_res.protocol_bits, (int)hw_res.status,
                   w_full, h_full, aw_full ? aw_full : "?", ah_full ? ah_full : "?");
        }
        if (w_full) kfree(w_full);
        if (h_full) kfree(h_full);
        if (aw_full) kfree(aw_full);
        if (ah_full) kfree(ah_full);
        udt_val_destroy(&aw);
        udt_val_destroy(&ah);
        udt_hw_result_destroy(&hw_res);
        udt_val_destroy(&req_w);
        udt_val_destroy(&req_h);
        return;
    }
    udt_hw_result_destroy(&hw_res);
    udt_val_destroy(&req_w);
    udt_val_destroy(&req_h);
    udt_val_t aw, ah;
    udt_val_init(&aw, UDT_KIND_UINT);
    udt_val_init(&ah, UDT_KIND_UINT);
    vga_gfx_get_resolution(&aw, &ah);
    size_t alw = udt_to_dec_str(aw, NULL, 0u);
    size_t alh = udt_to_dec_str(ah, NULL, 0u);
    char *awb = (char *)kmalloc(alw + 1u);
    char *ahb = (char *)kmalloc(alh + 1u);
    if (awb) udt_to_dec_str(aw, awb, alw + 1u);
    if (ahb) udt_to_dec_str(ah, ahb, alh + 1u);
    printf("Selected graphics output: %s x %s\n", awb ? awb : "?", ahb ? ahb : "?");
    if (awb) kfree(awb);
    if (ahb) kfree(ahb);
    udt_val_destroy(&aw);
    udt_val_destroy(&ah);
}

static void builtin_cursor(int argc, char **argv) {
    if (argc == 1) {
        printf("cursor: missing argument; use 'show', 'default', or 'set <width> <height>'\n");
        return;
    }
    if (argc == 2 && strcmp(argv[1], "show") == 0) {
        udt_val_t aw, ah;
        udt_val_init(&aw, UDT_KIND_UINT64);
        udt_val_init(&ah, UDT_KIND_UINT64);
        wm_get_cursor_scale(&aw, &ah);
        size_t alw = udt_to_dec_str(aw, NULL, 0u);
        size_t alh = udt_to_dec_str(ah, NULL, 0u);
        char *awb = (char *)kmalloc(alw + 1u);
        char *ahb = (char *)kmalloc(alh + 1u);
        if (awb) udt_to_dec_str(aw, awb, alw + 1u);
        if (ahb) udt_to_dec_str(ah, ahb, alh + 1u);
        printf("Selected cursor size: %s x %s\n", awb ? awb : "?", ahb ? ahb : "?");
        if (awb) kfree(awb);
        if (ahb) kfree(ahb);
        udt_val_destroy(&aw);
        udt_val_destroy(&ah);
        return;
    }
    if (argc == 2 && strcmp(argv[1], "default") == 0) {
        udt_val_t dw = udt_make_u64(UDT_KIND_UINT64, 11u);
        udt_val_t dh = udt_make_u64(UDT_KIND_UINT64, 16u);
        wm_set_cursor_scale(&dw, &dh, NULL);
        udt_val_destroy(&dw);
        udt_val_destroy(&dh);
        udt_val_t aw, ah;
        udt_val_init(&aw, UDT_KIND_UINT64);
        udt_val_init(&ah, UDT_KIND_UINT64);
        wm_get_cursor_scale(&aw, &ah);
        size_t alw = udt_to_dec_str(aw, NULL, 0u);
        size_t alh = udt_to_dec_str(ah, NULL, 0u);
        char *awb = (char *)kmalloc(alw + 1u);
        char *ahb = (char *)kmalloc(alh + 1u);
        if (awb) udt_to_dec_str(aw, awb, alw + 1u);
        if (ahb) udt_to_dec_str(ah, ahb, alh + 1u);
        printf("Cursor size reset to default: %s x %s\n", awb ? awb : "11", ahb ? ahb : "16");
        if (awb) kfree(awb);
        if (ahb) kfree(ahb);
        udt_val_destroy(&aw);
        udt_val_destroy(&ah);
        return;
    }
    if (argc == 2 && strcmp(argv[1], "set") == 0) {
        printf("cursor: missing argument; use 'show', 'default', or 'set <width> <height>'\n");
        return;
    }
    if (argc == 4 && strcmp(argv[1], "set") == 0) {
        bool wz = false, hz = false;
        const char *nw = normalize_positive_decimal(argv[2], &wz);
        const char *nh = normalize_positive_decimal(argv[3], &hz);
        if (!nw || !nh) {
            if (wz || hz) {
                printf("cursor: width and height must be positive integers (>= 1)\n");
            } else {
                printf("Usage: cursor <show | default | set <width> <height>>\n");
            }
            return;
        }
        udt_val_t wu = udt_from_dec_str(UDT_KIND_UINT64, nw);
        udt_val_t hu = udt_from_dec_str(UDT_KIND_UINT64, nh);
        udt_hw_result_t hw_res;
        udt_hw_result_init(&hw_res);
        bool ok = wm_set_cursor_scale(&wu, &hu, &hw_res);
        udt_val_t aw, ah;
        udt_val_init(&aw, UDT_KIND_UINT64);
        udt_val_init(&ah, UDT_KIND_UINT64);
        wm_get_cursor_scale(&aw, &ah);
        size_t wl = udt_to_dec_str(wu, NULL, 0u);
        size_t hl = udt_to_dec_str(hu, NULL, 0u);
        size_t alw = udt_to_dec_str(aw, NULL, 0u);
        size_t alh = udt_to_dec_str(ah, NULL, 0u);
        char *wb = (char *)kmalloc(wl + 1u);
        char *hb = (char *)kmalloc(hl + 1u);
        char *awb = (char *)kmalloc(alw + 1u);
        char *ahb = (char *)kmalloc(alh + 1u);
        if (wb) udt_to_dec_str(wu, wb, wl + 1u);
        if (hb) udt_to_dec_str(hu, hb, hl + 1u);
        if (awb) udt_to_dec_str(aw, awb, alw + 1u);
        if (ahb) udt_to_dec_str(ah, ahb, alh + 1u);
        if (!ok) {
            printf("cursor: device '%s' (%u-bit protocol, status=%d) failed to apply %s x %s (active: %s x %s)\n",
                   hw_res.device_name ? hw_res.device_name : "WM-Cursor",
                   (unsigned)hw_res.protocol_bits, (int)hw_res.status,
                   wb ? wb : nw, hb ? hb : nh, awb ? awb : "?", ahb ? ahb : "?");
        } else {
            printf("Selected cursor size: %s x %s\n", awb ? awb : nw, ahb ? ahb : nh);
        }
        if (wb) kfree(wb);
        if (hb) kfree(hb);
        if (awb) kfree(awb);
        if (ahb) kfree(ahb);
        udt_hw_result_destroy(&hw_res);
        udt_val_destroy(&wu);
        udt_val_destroy(&hu);
        udt_val_destroy(&aw);
        udt_val_destroy(&ah);
        return;
    }
    printf("Usage: cursor <show | default | set <width> <height>>\n");
}

static void builtin_cd(int argc, char **argv) {
    if (argc < 2) {
        terminal_cwd_set("/");
        return;
    }
    char *combined_arg = NULL;
    const char *path_arg = argv[1];
    if (argc > 2) {
        size_t total_len = 0;
        bool len_ok = true;
        for (int i = 1; i < argc; i++) {
            size_t part = strlen(argv[i]);
            if (part > SIZE_MAX - 2u || total_len > SIZE_MAX - 2u - part) {
                len_ok = false;
                break;
            }
            total_len += part + 1u;
        }
        if (!len_ok) {
            printf("cd: path too long\n");
            return;
        }
        combined_arg = (char *)kmalloc(total_len + 1u);
        if (!combined_arg) {
            printf("cd: out of memory\n");
            return;
        }
        combined_arg[0] = '\0';
        for (int i = 1; i < argc; i++) {
            if (i > 1) strcat(combined_arg, " ");
            strcat(combined_arg, argv[i]);
        }
        path_arg = combined_arg;
    }
    char *target = fs_make_absolute_path(path_arg, NULL);
    if (!target) {
        if (combined_arg) kfree(combined_arg);
        printf("cd: out of memory\n");
        return;
    }
    struct ipo_inode stat;
    ipo_fs_lock();
    bool ok = ipo_fs_stat(target, &stat);
    ipo_fs_unlock();
    if (!ok) {
        printf("cd: %s: No such directory\n", path_arg);
        if (combined_arg) kfree(combined_arg);
        kfree(target);
        return;
    }
    if ((stat.mode & IPO_INODE_TYPE_DIR) == 0) {
        printf("cd: %s: Not a directory\n", path_arg);
        if (combined_arg) kfree(combined_arg);
        kfree(target);
        return;
    }
    terminal_cwd_set(target);
    if (combined_arg) kfree(combined_arg);
    kfree(target);
}

static void builtin_ls(int argc, char **argv) {
    char *target;
    if (argc >= 2) {
        target = fs_make_absolute_path(argv[1], NULL);
    } else {
        target = fs_make_absolute_path(terminal_cwd ? terminal_cwd : "/", NULL);
    }
    if (!target) { printf("ls: out of memory\n"); return; }

    ipo_fs_lock();
    uint64_t ino;
    if (path_resolve(target, &ino) < 0) {
        ipo_fs_unlock();
        printf("ls: cannot access '%s': No such file or directory\n", target);
        kfree(target);
        return;
    }
    struct ipo_inode din;
    if (!read_inode(ino, &din)) {
        ipo_fs_unlock();
        printf("ls: cannot read inode for '%s'\n", target);
        kfree(target);
        return;
    }
    if ((din.mode & IPO_INODE_TYPE_DIR) == 0) {
        ipo_fs_unlock();
        printf("  [FILE] %s  (%llu B)\n", target, (unsigned long long)din.size);
        kfree(target);
        return;
    }
    kfree(target);

    uint64_t offset = 0;
    while (offset < din.size) {
        struct ipo_dir_entry hdr;
        if (inode_read_bytes(&din, &hdr, sizeof(hdr), offset) != (int)sizeof(hdr)) break;
        if (hdr.rec_len < sizeof(hdr)) break;
        uint64_t entry_ino = dir_entry_get_inode(&hdr);
        if (entry_ino != 0) {
            char *name = (char *)kmalloc(hdr.name_len + 1);
            if (name) {
                if (inode_read_bytes(&din, name, hdr.name_len, offset + sizeof(hdr)) == (int)hdr.name_len) {
                    name[hdr.name_len] = '\0';
                    struct ipo_inode ein;
                    uint64_t fsize = 0;
                    if (read_inode(entry_ino, &ein)) {
                        fsize = ein.size;
                    }
                    if (hdr.type == IPO_INODE_TYPE_DIR) {
                        printf("  [DIR]  %s/\n", name);
                    } else {
                        printf("  [FILE] %s  (%llu B)\n", name, (unsigned long long)fsize);
                    }
                }
                kfree(name);
            }
        }
        offset += hdr.rec_len;
    }
    ipo_fs_unlock();
}

static void builtin_cat(int argc, char **argv) {
    if (argc < 2) {
        printf("Usage: cat <file>\n");
        return;
    }
    for (int a = 1; a < argc; a++) {
        char *target = fs_make_absolute_path(argv[a], NULL);
        if (!target) continue;

        ipo_fs_lock();
        struct ipo_inode stat;
        if (!ipo_fs_stat(target, &stat)) {
            ipo_fs_unlock();
            printf("cat: %s: No such file or directory\n", argv[a]);
            kfree(target);
            continue;
        }
        if ((stat.mode & IPO_INODE_TYPE_DIR) != 0) {
            ipo_fs_unlock();
            printf("cat: %s: Is a directory\n", argv[a]);
            kfree(target);
            continue;
        }

        int fd = ipo_fs_open(target);
        if (fd < 0) {
            ipo_fs_unlock();
            printf("cat: %s: Failed to open\n", argv[a]);
            kfree(target);
            continue;
        }

        size_t chunk_cap = 4096;
        char *chunk = (char *)kmalloc(chunk_cap + 1);
        if (!chunk) {
            ipo_fs_close(fd);
            ipo_fs_unlock();
            kfree(target);
            continue;
        }

        uint64_t offset = 0;
        while (offset < stat.size) {
            uint32_t to_read = (uint32_t)chunk_cap;
            if ((uint64_t)to_read > stat.size - offset) {
                to_read = (uint32_t)(stat.size - offset);
            }
            int read_bytes = ipo_fs_read64(fd, chunk, to_read, offset);
            if (read_bytes <= 0) break;
            chunk[read_bytes] = '\0';
            for (int i = 0; i < read_bytes; i++) {
                putchar(chunk[i]);
            }
            offset += (uint64_t)read_bytes;
        }
        kfree(chunk);
        ipo_fs_close(fd);
        ipo_fs_unlock();
        kfree(target);
    }
}

static void builtin_touch(int argc, char **argv) {
    if (argc < 2) {
        printf("Usage: touch <file>\n");
        return;
    }
    for (int a = 1; a < argc; a++) {
        char *target = fs_make_absolute_path(argv[a], NULL);
        if (!target) continue;

        ipo_fs_lock();
        struct ipo_inode stat;
        if (ipo_fs_stat(target, &stat)) {
            ipo_fs_unlock();
            kfree(target);
            continue;
        }

        int64_t ino = ipo_fs_create(target, IPO_INODE_TYPE_FILE);
        ipo_fs_unlock();
        if (ino < 0) {
            printf("touch: cannot create '%s'\n", argv[a]);
        }
        kfree(target);
    }
}

static void builtin_mkdir(int argc, char **argv) {
    if (argc < 2) {
        printf("Usage: mkdir <directory>\n");
        return;
    }
    for (int a = 1; a < argc; a++) {
        char *target = fs_make_absolute_path(argv[a], NULL);
        if (!target) continue;

        ipo_fs_lock();
        int64_t ino = ipo_fs_create(target, IPO_INODE_TYPE_DIR);
        ipo_fs_unlock();
        if (ino < 0) {
            printf("mkdir: cannot create directory '%s'\n", argv[a]);
        }
        kfree(target);
    }
}

static void builtin_rm(int argc, char **argv) {
    if (argc < 2) {
        printf("Usage: rm <path>\n");
        return;
    }
    for (int a = 1; a < argc; a++) {
        char *target = fs_make_absolute_path(argv[a], NULL);
        if (!target) continue;

        ipo_fs_lock();
        struct ipo_inode stat;
        if (!ipo_fs_stat(target, &stat)) {
            ipo_fs_unlock();
            printf("rm: cannot remove '%s': No such file or directory\n", argv[a]);
            kfree(target);
            continue;
        }

        bool deleted = ipo_fs_delete(target);
        ipo_fs_unlock();
        if (!deleted) {
            printf("rm: cannot remove '%s': Protected or non-empty directory\n", argv[a]);
        }
        kfree(target);
    }
}

static void builtin_cp(int argc, char **argv) {
    if (argc < 3) {
        printf("Usage: cp <source> <dest>\n");
        return;
    }
    char *src = fs_make_absolute_path(argv[1], NULL);
    char *dst = fs_make_absolute_path(argv[2], NULL);
    if (!src || !dst) {
        if (src) kfree(src);
        if (dst) kfree(dst);
        return;
    }

    ipo_fs_lock();
    struct ipo_inode src_stat;
    if (!ipo_fs_stat(src, &src_stat)) {
        ipo_fs_unlock();
        printf("cp: cannot stat '%s': No such file\n", argv[1]);
        kfree(src);
        kfree(dst);
        return;
    }
    if ((src_stat.mode & IPO_INODE_TYPE_DIR) != 0) {
        ipo_fs_unlock();
        printf("cp: copying directories is not supported\n");
        kfree(src);
        kfree(dst);
        return;
    }

    struct ipo_inode dst_stat;
    if (ipo_fs_stat(dst, &dst_stat) && (dst_stat.mode & IPO_INODE_TYPE_DIR) != 0) {
        const char *slash = fs_path_find_last_sep(src);
        const char *filename = slash ? (slash + 1) : src;
        char *expanded_dst = fs_make_absolute_path(filename, dst);
        if (expanded_dst) {
            kfree(dst);
            dst = expanded_dst;
        }
    }

    if (strcmp(src, dst) == 0) {
        ipo_fs_unlock();
        printf("cp: '%s' and '%s' are the same file\n", argv[1], argv[2]);
        kfree(src);
        kfree(dst);
        return;
    }

    int src_fd = ipo_fs_open(src);
    if (src_fd < 0) {
        ipo_fs_unlock();
        printf("cp: cannot open source '%s'\n", argv[1]);
        kfree(src);
        kfree(dst);
        return;
    }

    if (ipo_fs_stat(dst, &dst_stat)) {
        if (!ipo_fs_delete(dst)) {
            ipo_fs_close(src_fd);
            ipo_fs_unlock();
            printf("cp: cannot overwrite destination '%s'\n", argv[2]);
            kfree(src);
            kfree(dst);
            return;
        }
    }

    int64_t dst_ino = ipo_fs_create(dst, IPO_INODE_TYPE_FILE);
    if (dst_ino < 0) {
        ipo_fs_close(src_fd);
        ipo_fs_unlock();
        printf("cp: cannot create destination '%s'\n", argv[2]);
        kfree(src);
        kfree(dst);
        return;
    }

    int dst_fd = ipo_fs_open(dst);
    if (dst_fd < 0) {
        ipo_fs_close(src_fd);
        ipo_fs_unlock();
        printf("cp: cannot open destination '%s'\n", argv[2]);
        kfree(src);
        kfree(dst);
        return;
    }

    size_t chunk_cap = 4096;
    uint8_t *chunk = (uint8_t *)kmalloc(chunk_cap);
    if (!chunk) {
        ipo_fs_close(src_fd);
        ipo_fs_close(dst_fd);
        ipo_fs_unlock();
        kfree(src);
        kfree(dst);
        return;
    }

    uint64_t offset = 0;
    while (offset < src_stat.size) {
        uint32_t to_copy = (uint32_t)chunk_cap;
        if ((uint64_t)to_copy > src_stat.size - offset) to_copy = (uint32_t)(src_stat.size - offset);
        int rb = ipo_fs_read64(src_fd, chunk, to_copy, offset);
        if (rb <= 0) break;
        int wb = ipo_fs_write64(dst_fd, chunk, (uint32_t)rb, offset);
        if (wb != rb) {
            printf("cp: error writing destination '%s'\n", argv[2]);
            break;
        }
        offset += (uint64_t)rb;
    }

    kfree(chunk);
    ipo_fs_close(src_fd);
    ipo_fs_close(dst_fd);
    ipo_fs_unlock();
    kfree(src);
    kfree(dst);
}

static void builtin_mv(int argc, char **argv) {
    if (argc < 3) {
        printf("Usage: mv <source> <dest>\n");
        return;
    }
    char *src = fs_make_absolute_path(argv[1], NULL);
    char *dst = fs_make_absolute_path(argv[2], NULL);
    if (!src || !dst) {
        if (src) kfree(src);
        if (dst) kfree(dst);
        return;
    }

    ipo_fs_lock();
    struct ipo_inode dst_stat;
    if (ipo_fs_stat(dst, &dst_stat) && (dst_stat.mode & IPO_INODE_TYPE_DIR) != 0) {
        const char *slash = fs_path_find_last_sep(src);
        const char *filename = slash ? (slash + 1) : src;
        char *expanded_dst = fs_make_absolute_path(filename, dst);
        if (expanded_dst) {
            kfree(dst);
            dst = expanded_dst;
        }
    }

    bool ok = ipo_fs_rename(src, dst);
    ipo_fs_unlock();
    if (!ok) {
        printf("mv: failed to move '%s' to '%s'\n", argv[1], argv[2]);
    }

    kfree(src);
    kfree(dst);
}

static void builtin_stat(int argc, char **argv) {
    if (argc < 2) {
        printf("Usage: stat <path>\n");
        return;
    }
    for (int a = 1; a < argc; a++) {
        char *target = fs_make_absolute_path(argv[a], NULL);
        if (!target) continue;

        ipo_fs_lock();
        uint64_t inode_num = 0;
        if (path_resolve(target, &inode_num) < 0) {
            ipo_fs_unlock();
            printf("stat: cannot resolve '%s'\n", argv[a]);
            kfree(target);
            continue;
        }

        struct ipo_inode st;
        if (!read_inode(inode_num, &st)) {
            ipo_fs_unlock();
            printf("stat: cannot read inode %llu\n", inode_num);
            kfree(target);
            continue;
        }
        ipo_fs_unlock();

        printf("  Path:      %s\n", target);
        printf("  Inode:     %llu\n", inode_num);
        printf("  Protected: %s\n", (st.mode & IPO_INODE_FLAG_PROTECTED) ? "Yes" : "No");
        printf("  Size:      %llu bytes\n", (unsigned long long)st.size);
        printf("  Links:     %u\n", st.links_count);
        kfree(target);
    }
}

static void builtin_reboot(void) {
    printf("Rebooting system...\n");
    for (volatile int i = 0; i < 500000; i++) io_wait();

    /* 8042 controller reset */
    while (inb(0x64) & 0x02) io_wait();
    outb(0x64, 0xFE);

    /* Fast reset through port 0x92 */
    uint8_t temp = inb(0x92);
    outb(0x92, (temp | 0x01));

    /* Fallback: triple fault with a null IDT */
    struct { uint16_t limit; uint32_t base; } __attribute__((packed)) null_idt = { 0, 0 };
    __asm__ volatile("lidt %0; int3" : : "m"(null_idt));

    for (;;) {
        __asm__ volatile("hlt");
    }
}

static void builtin_shutdown(void) {
    printf("Shutting down...\n");

    /* ACPI PM1a shutdown port (0x604) */
    outw(0x604, 0x2000);
    /* Alternate ACPI PM1a shutdown port (0xB004) */
    outw(0xB004, 0x2000);
    /* Alternate ACPI shutdown port (0x4004) */
    outw(0x4004, 0x3400);
    /* APM shutdown */
    outw(0x5307, 0x0001);

    printf("System halted. You may safely turn off your computer.\n");
    for (;;) {
        __asm__ volatile("cli; hlt");
    }
}

static void builtin_reinstall_fs(void) {
    if (!fs_mounted) {
        printf("reinstall_fs: no filesystem mounted\n");
        return;
    }

    printf("=== Reinstalling Filesystem ===\n");

    printf("[1/4] Terminating all processes...\n");
    process_kill_all();

    ipo_fs_lock();
    printf("[2/4] Resetting filesystem state...\n");
    ipo_fs_reset_state();

    printf("[3/4] Wiping storage devices...\n");
    ipo_fs_wipe_storage();

    printf("[4/4] Formatting & mounting fresh filesystem...\n");
    if (!ipo_fs_install()) {
        ipo_fs_unlock();
        printf("reinstall_fs: installation FAILED\n");
        printf("WARNING: Filesystem is unmounted. Reboot recommended.\n");
        return;
    }
    ipo_fs_unlock();

    terminal_cwd_set("/");

    printf("\n=== Filesystem Reinstallation Complete ===\n");
}

static void builtin_ps(void) {
    process_list_print();
}

static void builtin_kill(int argc, char **argv) {
    if (argc < 2) {
        printf("Usage: kill <pid>\n");
        return;
    }
    bool is_zero = false;
    const char *norm = normalize_positive_decimal(argv[1], &is_zero);
    if (!norm) {
        printf("kill: invalid PID '%s'\n", argv[1]);
        return;
    }
    udt_val_t pid_udt = udt_from_dec_str(UDT_KIND_UINT32, norm);
    if (pid_udt.oom_error) {
        udt_val_destroy(&pid_udt);
        printf("kill: out of memory parsing PID\n");
        return;
    }
    uint32_t pid = 0u;
    udt_hw_status_t st = udt_hw_encode_u32(&pid_udt, &pid);
    if (st != UDT_HW_OK || pid == 0u) {
        size_t plen = udt_to_dec_str(pid_udt, NULL, 0u);
        char *pbuf = (char *)kmalloc(plen + 1u);
        if (pbuf) udt_to_dec_str(pid_udt, pbuf, plen + 1u);
        printf("kill: process table (status=%d) cannot address PID %s\n",
               (int)st, pbuf ? pbuf : norm);
        if (pbuf) kfree(pbuf);
        udt_val_destroy(&pid_udt);
        return;
    }
    udt_val_destroy(&pid_udt);
    process_kill_by_pid(pid);
}

static void builtin_killall(void) {
    process_kill_all();
}

static void fs_count_blocks(uint32_t *out_used, uint32_t *out_total) {
    *out_total = 0;
    *out_used  = 0;
    if (!fs_mounted) return;

    /* data_blocks_start is the first LBA of data area;
       total data blocks = fs_size_blocks - data_blocks_start */
    uint64_t data_start = sb.data_blocks_start;
    uint64_t total = (sb.fs_size_blocks > data_start)
                     ? (sb.fs_size_blocks - data_start) : 0ULL;
    *out_total = (total > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)total;
    if (total == 0ULL) return;

    uint32_t used = bitmap_count_set(sb.block_bitmap_start, *out_total);
    *out_used = used;
}

static void fs_count_inodes(uint32_t *out_used, uint32_t *out_total) {
    uint64_t total = 0, used = 0, free_ino = 0, dyn_chunks = 0;
    if (ipo_fs_get_inode_stats(&total, &used, &free_ino, &dyn_chunks)) {
        *out_total = (uint32_t)total;
        *out_used  = (uint32_t)used;
    } else {
        *out_total = 0;
        *out_used  = 0;
    }
}

static void builtin_df(void) {
    ipo_fs_lock();
    if (!fs_mounted) {
        ipo_fs_unlock();
        printf("df: no filesystem mounted\n");
        return;
    }

    uint32_t blk_used, blk_total;
    fs_count_blocks(&blk_used, &blk_total);

    uint64_t total_ino = 0, used_ino = 0, free_ino = 0, dyn_chunks = 0;
    ipo_fs_get_inode_stats(&total_ino, &used_ino, &free_ino, &dyn_chunks);

    uint64_t blk_free = (blk_total >= blk_used) ? (uint64_t)(blk_total - blk_used) : 0ULL;

    uint64_t bs       = (uint64_t)sb.block_size;
    uint64_t used_kb  = ((uint64_t)blk_used  * bs) / 1024ULL;
    uint64_t free_kb  = (blk_free            * bs) / 1024ULL;
    uint64_t total_kb = ((uint64_t)blk_total * bs) / 1024ULL;
    uint32_t used_pct = blk_total ? (uint32_t)(((uint64_t)blk_used * 100ULL) / (uint64_t)blk_total) : 0u;

    uint64_t pool_cap = storage_pool_get_capacity();
    if (pool_cap == 0) pool_cap = ata_get_pool_capacity();
    uint32_t dev_cnt = 0;
    for (block_device_t *d = block_dev_get_list(); d; d = d->next) dev_cnt++;
    if (dev_cnt == 0) dev_cnt = ata_get_device_count();
    uint64_t dyn_ino_cnt = sb.dynamic_inodes_count;
    uint64_t part_start = fs_start_lba;
    uint64_t part_blocks = sb.fs_size_blocks;
    ipo_fs_unlock();

    printf("Storage Pool : %u block drive(s), %llu sectors pool capacity\n",
           dev_cnt, (unsigned long long)pool_cap);
    printf("Block size   : %llu bytes\n", (unsigned long long)bs);
    printf("Blocks       : %u total, %u used, %llu free\n",
           blk_total, blk_used, (unsigned long long)blk_free);
    printf("Space        : %llu KiB total, %llu KiB used, %llu KiB free  (%u%% used)\n",
           (unsigned long long)total_kb, (unsigned long long)used_kb,
           (unsigned long long)free_kb, used_pct);
    printf("Inodes       : %llu total, %llu used, %llu free",
           total_ino, used_ino, free_ino);
    if (dyn_chunks > 0) {
        printf("  (Dynamic: %llu chunks, %llu inodes)\n",
               dyn_chunks, dyn_ino_cnt);
    } else {
        printf("\n");
    }
    printf("Partition    : Start LBA %llu, Total %llu blocks (%llu KiB)\n",
           (unsigned long long)part_start, (unsigned long long)part_blocks,
           (unsigned long long)((part_blocks * bs) / 1024ULL));
}

static void builtin_keymap(int argc, char **argv) {
    if (argc < 2) {
        printf("Usage: keymap [list | on <id/name> | off <id/name> | rm <id/name>]\n");
        return;
    }

    if (strcmp(argv[1], "list") == 0) {
        uint32_t total = dynamic_keymap_get_count();
        uint32_t active = dynamic_keymap_get_active_index();
        printf("=== Registered Keyboard Layouts (%u) ===\n", total);
        for (uint32_t i = 0; i < total; i++) {
            const char *name = dynamic_keymap_get_slot_name(i);
            bool en = dynamic_keymap_is_slot_enabled(i);
            bool is_act = (i == active);
            printf("  [%u] %s [%s]%s\n",
                   i,
                   name ? name : "Unknown",
                   en ? "enabled" : "disabled",
                   is_act ? " (active)" : "");
        }
        return;
    }

    const char *action = argv[1];
    if (argc < 3) {
        printf("Usage: keymap [list | on <id/name> | off <id/name> | rm <id/name>]\n");
        return;
    }

    const char *target = argv[2];
    if (strcmp(action, "off") == 0) {
        int res = dynamic_keymap_disable(target);
        if (res == 0) {
            printf("Layout '%s' disabled.\n", target);
        } else {
            printf("Failed to disable layout '%s' (not found).\n", target);
        }
    } else if (strcmp(action, "on") == 0) {
        int res = dynamic_keymap_enable(target);
        if (res == 0) {
            printf("Layout '%s' enabled.\n", target);
        } else {
            printf("Failed to enable layout '%s' (not found).\n", target);
        }
    } else if (strcmp(action, "rm") == 0) {
        int res = dynamic_keymap_remove(target);
        if (res == 0) {
            printf("Layout '%s' removed.\n", target);
        } else {
            printf("Failed to remove layout '%s' (not found or base layout).\n", target);
        }
    } else {
        printf("Unknown action '%s'. Usage: keymap [list | on <id/name> | off <id/name> | rm <id/name>]\n", action);
    }
}

static void builtin_meminfo(void) {
    kmalloc_stats_t st;
    kmalloc_get_stats(&st);

    size_t heap_avail  = (st.heap_total > st.heap_used)
                         ? st.heap_total - st.heap_used : 0;
    size_t real_free   = st.free_bytes + heap_avail;
    size_t header_overhead = (st.alloc_blocks + st.free_blocks) * st.block_header;

    char *tot_kib   = format_size_kib_exact_dynamic((uint64_t)st.heap_total);
    char *tot_mib   = format_size_mib_exact_dynamic((uint64_t)st.heap_total);
    char *used_kib  = format_size_kib_exact_dynamic((uint64_t)st.heap_used);
    char *used_pct  = format_pct_dynamic((uint64_t)st.heap_used, (uint64_t)st.heap_total);
    char *avail_kib = format_size_kib_exact_dynamic((uint64_t)heap_avail);
    char *alloc_kib = format_size_kib_exact_dynamic((uint64_t)st.alloc_bytes);
    char *freed_kib = format_size_kib_exact_dynamic((uint64_t)st.free_bytes);
    char *free_kib  = format_size_kib_exact_dynamic((uint64_t)real_free);

    uint64_t phys_ram = memory_map_get_total_ram();
    char *phys_mib  = format_size_mib_exact_dynamic(phys_ram);

    printf("=== Memory (Physical RAM & Kernel Heap) ===\n");
    printf("Usable RAM : %s  (%llu bytes)\n",
           phys_mib ? phys_mib : "0 MiB", (unsigned long long)phys_ram);
    printf("Heap start : 0x%x\n", (uint32_t)KMALLOC_HEAP_START);
    printf("Heap total : %s  (%s)\n",
           tot_kib ? tot_kib : "0 KiB", tot_mib ? tot_mib : "0 MiB");
    printf("Heap used  : %s  (watermark, %s of capacity)\n",
           used_kib ? used_kib : "0 KiB", used_pct ? used_pct : "0%");
    printf("Heap avail : %s  (never-touched tail)\n",
           avail_kib ? avail_kib : "0 KiB");
    printf("\n");
    printf("Alloc'd    : %s  in %u block(s)\n",
           alloc_kib ? alloc_kib : "0 KiB", (uint32_t)st.alloc_blocks);
    printf("Freed      : %s  in %u block(s)\n",
           freed_kib ? freed_kib : "0 KiB", (uint32_t)st.free_blocks);
    printf("Total free : %s  (freed blocks + untouched tail)\n",
           free_kib ? free_kib : "0 KiB");
    printf("Overhead   : %u bytes  (%u block headers)\n",
           (uint32_t)header_overhead,
           (uint32_t)(st.alloc_blocks + st.free_blocks));
    printf("Block hdr  : %u bytes\n", (uint32_t)st.block_header);

    if (phys_mib)  kfree(phys_mib);
    if (tot_kib)   kfree(tot_kib);
    if (tot_mib)   kfree(tot_mib);
    if (used_kib)  kfree(used_kib);
    if (used_pct)  kfree(used_pct);
    if (avail_kib) kfree(avail_kib);
    if (alloc_kib) kfree(alloc_kib);
    if (freed_kib) kfree(freed_kib);
    if (free_kib)  kfree(free_kib);
}

static bool terminal_show_return_value = true;

static void builtin_show_return(int argc, char **argv) {
    if (argc >= 2) {
        if (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "1") == 0 || strcmp(argv[1], "enable") == 0) {
            terminal_show_return_value = true;
        } else if (strcmp(argv[1], "off") == 0 || strcmp(argv[1], "0") == 0 || strcmp(argv[1], "disable") == 0) {
            terminal_show_return_value = false;
        } else {
            terminal_show_return_value = !terminal_show_return_value;
        }
    } else {
        terminal_show_return_value = !terminal_show_return_value;
    }
    printf("Return value display: %s\n", terminal_show_return_value ? "ON" : "OFF");
}

bool terminal_get_show_return_value(void) {
    return terminal_show_return_value;
}

static char *rtc_join_args(int argc, char **argv, int start_idx) {
    if (start_idx >= argc) return NULL;
    size_t total = 1u;
    for (int i = start_idx; i < argc; i++) {
        size_t part = strlen(argv[i]);
        if (part > SIZE_MAX - 1u || total > SIZE_MAX - 1u - part) return NULL;
        total += part + 1u;
    }
    char *out = (char *)kmalloc(total);
    if (!out) return NULL;
    out[0] = '\0';
    for (int i = start_idx; i < argc; i++) {
        if (i > start_idx) strcat(out, " ");
        strcat(out, argv[i]);
    }
    return out;
}

static void rtc_print_field(const char *label, char *value, rtc_status_t err) {
    if (value) {
        printf("%s%s\n", label, value);
        kfree(value);
    } else {
        printf("%s<error: %s>\n", label, rtc_status_str(err));
    }
}

static void rtc_print_status_block(void) {
    rtc_info_t info;
    rtc_get_info(&info);
    printf("RTC HW:     %s (%s)\n",
           info.hw_ready ? "READY" : "ERROR",
           rtc_status_str(info.last_error));
    printf("IRQ8:       %s (registered=%s, total=%u, PF=%u, UF=%u, ticks=%u)\n",
           info.irq8_active ? "ACTIVE" : "INACTIVE",
           info.irq8_registered ? "yes" : "no",
           info.irq8_total_count,
           info.irq8_pf_count,
           info.irq8_uf_count,
           info.pi_ticks_in_sec);
    printf("Resolution: %s\n",
           info.subsecond_available ? "1024 Hz (IRQ8 PIE subsecond active)"
                                    : "1 s (IRQ8 PIE inactive, Ms unavailable)");
    printf("CMOS regs:  A=0x%02x B=0x%02x C=0x%02x D=0x%02x (%s, %s, VRT=%s, stopped=%s, CenReg=0x%02x %s)\n",
           info.reg_a, info.reg_b, info.reg_c, info.reg_d,
           info.bcd_mode ? "BCD" : "BIN",
           info.hour24_mode ? "24h" : "12h",
           info.battery_ok ? "OK" : "BAD",
           info.hw_stopped ? "yes" : "no",
           info.century_reg,
           info.century_from_fadt ? "ACPI-FADT" : "default");
    if (info.epoch_offset_active) {
        printf("CMOS base:  %04u-%02u-%02u %02u:%02u:%02u (HW anchor + BigInt epoch offset)\n",
               info.hw_year, info.hw_month, info.hw_day,
               info.hw_hour, info.hw_minute, info.hw_second);
    }
}

static void builtin_rtc(int argc, char **argv) {
    rtc_poll();

    if (argc < 2) {
        rtc_info_t info;
        rtc_get_info(&info);

        rtc_status_t err = RTC_OK;
        char *d_str = rtc_format_date_alloc(NULL, &err);
        rtc_print_field("Date:       ", d_str, err);

        err = RTC_OK;
        char *t_str = rtc_format_time_alloc(NULL, &err);
        rtc_print_field("Time:       ", t_str, err);

        err = RTC_OK;
        const char *full_pat = info.subsecond_available ? "YYYY-MM-DD HH:MM:SS:MsMs"
                                                        : "YYYY-MM-DD HH:MM:SS";
        char *iso = rtc_format_alloc(full_pat, NULL, &err);
        rtc_print_field("ISO 8601:   ", iso, err);

        char *tfmt = rtc_get_time_format_alloc();
        char *dfmt = rtc_get_date_format_alloc();
        printf("Formats:    time=\"%s\" date=\"%s\"\n",
               tfmt ? tfmt : "<err>", dfmt ? dfmt : "<err>");
        if (tfmt) kfree(tfmt);
        if (dfmt) kfree(dfmt);

        err = RTC_OK;
        char *tsec = rtc_get_total_sec_alloc(&err);
        rtc_print_field("Total sec:  ", tsec, err);

        err = RTC_OK;
        char *tms = rtc_get_total_ms_alloc(&err);
        rtc_print_field("Total ms:   ", tms, err);

        err = RTC_OK;
        char *tns = rtc_get_total_ns_alloc(&err);
        rtc_print_field("Total ns:   ", tns, err);

        err = RTC_OK;
        char *tdays = rtc_get_total_days_alloc(&err);
        rtc_print_field("Total days: ", tdays, err);

        rtc_print_status_block();
        return;
    }

    const char *sub = argv[1];

    if (strcmp(sub, "status") == 0) {
        rtc_print_status_block();
        return;
    }

    if (strcmp(sub, "resync") == 0) {
        bool ok = rtc_resync_hw();
        printf("rtc resync: %s\n", ok ? "OK" : rtc_status_str(rtc_last_error()));
        rtc_print_status_block();
        return;
    }

    if (strcmp(sub, "fmt") == 0 || strcmp(sub, "format") == 0 || strcmp(sub, "timefmt") == 0) {
        if (argc < 3) {
            char *fmt = rtc_get_time_format_alloc();
            printf("Time format: %s\n", fmt ? fmt : "<err>");
            if (fmt) kfree(fmt);
            return;
        }
        char *joined = rtc_join_args(argc, argv, 2);
        if (!joined || !rtc_set_time_format(joined)) {
            printf("rtc: invalid time format '%s'\n", joined ? joined : "");
            if (joined) kfree(joined);
            return;
        }
        rtc_status_t err = RTC_OK;
        char *now = rtc_format_time_alloc(NULL, &err);
        if (now) {
            printf("Time format set to '%s' -> %s\n", joined, now);
            kfree(now);
        } else {
            printf("Time format set to '%s' (preview error: %s)\n", joined, rtc_status_str(err));
        }
        kfree(joined);
        return;
    }

    if (strcmp(sub, "datefmt") == 0) {
        if (argc < 3) {
            char *fmt = rtc_get_date_format_alloc();
            printf("Date format: %s\n", fmt ? fmt : "<err>");
            if (fmt) kfree(fmt);
            return;
        }
        char *joined = rtc_join_args(argc, argv, 2);
        if (!joined || !rtc_set_date_format(joined)) {
            printf("rtc: invalid date format '%s'\n", joined ? joined : "");
            if (joined) kfree(joined);
            return;
        }
        rtc_status_t err = RTC_OK;
        char *now = rtc_format_date_alloc(NULL, &err);
        if (now) {
            printf("Date format set to '%s' -> %s\n", joined, now);
            kfree(now);
        } else {
            printf("Date format set to '%s' (preview error: %s)\n", joined, rtc_status_str(err));
        }
        kfree(joined);
        return;
    }

    if (strcmp(sub, "show") == 0) {
        if (argc < 3) {
            printf("Usage: rtc show <format>\n");
            return;
        }
        char *joined = rtc_join_args(argc, argv, 2);
        rtc_status_t err = RTC_OK;
        char *out = joined ? rtc_format_alloc(joined, NULL, &err) : NULL;
        if (out) {
            printf("%s\n", out);
            kfree(out);
        } else {
            printf("rtc show error: %s\n", rtc_status_str(err));
        }
        if (joined) kfree(joined);
        return;
    }

    if (strcmp(sub, "set") == 0) {
        if (argc < 3) {
            printf("Usage: rtc set <YYYY-MM-DD HH:MM:SS | YYYY-MM-DD | HH:MM:SS | ns <N> | ms <N> | sec <N> | days <N>>\n");
            return;
        }
        rtc_status_t err = RTC_OK;
        bool ok = false;
        if (argc >= 4 && (strcmp(argv[2], "ns") == 0 || strcmp(argv[2], "total_ns") == 0)) {
            ok = rtc_set_spec(argv[3], RTC_SET_NS, &err);
        } else if (argc >= 4 && (strcmp(argv[2], "ms") == 0 || strcmp(argv[2], "total_ms") == 0)) {
            ok = rtc_set_spec(argv[3], RTC_SET_MS, &err);
        } else if (argc >= 4 && (strcmp(argv[2], "sec") == 0 || strcmp(argv[2], "s") == 0)) {
            ok = rtc_set_spec(argv[3], RTC_SET_SEC, &err);
        } else if (argc >= 4 && (strcmp(argv[2], "days") == 0 || strcmp(argv[2], "d") == 0)) {
            ok = rtc_set_spec(argv[3], RTC_SET_DAYS, &err);
        } else {
            char *joined = rtc_join_args(argc, argv, 2);
            if (joined) {
                ok = rtc_set_spec(joined, RTC_SET_AUTO, &err);
                kfree(joined);
            } else {
                err = RTC_ERR_NOMEM;
            }
        }
        if (!ok) {
            printf("rtc set failed: %s\n", rtc_status_str(err));
            return;
        }
        rtc_status_t ferr = RTC_OK;
        char *iso = rtc_format_alloc("YYYY-MM-DD HH:MM:SS", NULL, &ferr);
        rtc_print_field("RTC set -> ", iso, ferr);
        return;
    }

    if (strcmp(sub, "add") == 0) {
        if (argc < 4) {
            printf("Usage: rtc add <ns|us|ms|sec|min|hour|day|week|month|year> <amount>\n");
            return;
        }
        rtc_status_t err = RTC_OK;
        if (!rtc_add_unit_dec(argv[2], argv[3], &err)) {
            printf("rtc add failed: %s\n", rtc_status_str(err));
            return;
        }
        rtc_status_t ferr = RTC_OK;
        char *iso = rtc_format_alloc("YYYY-MM-DD HH:MM:SS", NULL, &ferr);
        rtc_print_field("RTC updated -> ", iso, ferr);
        return;
    }

    printf("Usage: rtc [status | resync | fmt <format> | timefmt <format> | datefmt <format> | show <format> | set <spec> | add <unit> <amount>]\n");
}

void terminal_initialize(void) {
    s_terminal_init_count++;
    terminal_cwd_init();

    vga_init_font_cache();

    builtin_clear();

    /* Flush any scancodes accumulated during boot */
    keyboard_flush_hardware();
    keyboard_flush_queue();
    keyboard_flush_app_queue();
    keyboard_clear_key_state();

    input_len = 0;
    cursor_pos = 0;
    prompt_shown = false;
    prompt_start_cursor = 0;
    terminal_suppress_external_hook = false;

    ensure_input_buffer(0);
    if (input_buf != NULL) {
        memset(input_buf, 0, input_capacity);
    }

    input_start_cursor = 0;

    terminal_clear_command_history();

    if (!terminal_top_buffer) {
        terminal_top_cap = 128u;
        terminal_top_buffer = (uint16_t *)kmalloc(terminal_top_cap * (size_t)VGA_WIDTH * sizeof(uint16_t));
        if (!terminal_top_buffer) terminal_top_cap = 0u;
    }
    init_scroll_buffer(terminal_top_buffer, terminal_top_cap);

    if (!terminal_bottom_buffer) {
        terminal_bottom_cap = 128u;
        terminal_bottom_buffer = (uint16_t *)kmalloc(terminal_bottom_cap * (size_t)VGA_WIDTH * sizeof(uint16_t));
        if (!terminal_bottom_buffer) terminal_bottom_cap = 0u;
    }
    init_scroll_buffer(terminal_bottom_buffer, terminal_bottom_cap);

    top_buffer_count = 0;
    bottom_buffer_count = 0;

    if (current_input_snapshot == NULL) {
        current_input_snapshot = kmalloc(256u);
        if (current_input_snapshot != NULL) {
            current_input_snapshot_cap = 256u;
        }
    }
    if (current_input_snapshot != NULL) {
        memset(current_input_snapshot, 0, current_input_snapshot_cap);
    }

    if (pending_terminal_input != NULL) {
        kfree(pending_terminal_input);
        pending_terminal_input = NULL;
    }
    pending_terminal_auto_exec = false;

    s_serial_cmd_len = 0;
    if (s_serial_cmd_buf != NULL) {
        s_serial_cmd_buf[0] = '\0';
    }

    reset_command_history();
    printf("[terminal] Terminal interface initialized (call #%u, VGA 80x25 text mode, font cache ready).\n", s_terminal_init_count);
}

static void print_prompt(void) {
    terminal_suppress_external_hook = true;
    vga_hide_cursor();

    if (VGA_WIDTH == 0u || VGA_HEIGHT == 0u || !VGA_MEMORY) {
        for (const char *p = terminal_cwd; *p; p++) {
            putchar_color(*p, PROMPT_FG, VGA_COLOR_BLACK);
        }
        putchar_color('>', PROMPT_FG, VGA_COLOR_BLACK);
        putchar(' ');
        prompt_shown = true;
        previous_rendered_vis_len = 0;
        input_len = 0;
        cursor_pos = 0;
        return;
    }

    uint16_t cur_pos = vga_get_cursor_position();
    if ((cur_pos % VGA_WIDTH) != 0) {
        /* External output didn't end with a newline; start prompt on next line */
        putchar('\n');
    }

    prompt_origin = (int32_t)vga_get_cursor_position();
    if (prompt_origin < VGA_START_CURSOR_POSITION || prompt_origin >= VGA_WIDTH * VGA_HEIGHT) {
        prompt_origin = VGA_START_CURSOR_POSITION;
        vga_set_cursor((uint16_t)prompt_origin);
    }
    prompt_start_cursor = prompt_origin;
    for (const char *p = terminal_cwd; *p; p++) {
        putchar_color(*p, PROMPT_FG, VGA_COLOR_BLACK);
    }
    putchar_color('>', PROMPT_FG, VGA_COLOR_BLACK);
    putchar(' ');
    prompt_shown = true;
    input_start_cursor = (int32_t)vga_get_cursor_position();
    previous_rendered_vis_len = 0;

    /* Clear trailing cells on prompt line */
    vga_cursor_erase();
    volatile uint16_t *vga = VGA_MEMORY;
    int32_t line_end = ((input_start_cursor / VGA_WIDTH) + 1) * VGA_WIDTH;
    if (line_end > VGA_WIDTH * VGA_HEIGHT) {
        line_end = VGA_WIDTH * VGA_HEIGHT;
    }
    for (int32_t off = input_start_cursor; off < line_end; off++) {
        vga[off] = vga_entry(' ', INPUT_FG, VGA_COLOR_BLACK);
    }

    if (input_buf != NULL && input_len > 0) {
        render_input_line(0);
    } else {
        input_len = 0;
        cursor_pos = 0;
        if (input_buf != NULL) {
            input_buf[0] = '\0';
        }
        vga_set_cursor((uint16_t)input_start_cursor);
        vga_show_cursor();
    }
    terminal_suppress_external_hook = false;
    terminal_apply_pending_input();
}

void terminal_inject_input(const char *text, bool auto_execute) {
    if (pending_terminal_input != NULL) {
        kfree(pending_terminal_input);
        pending_terminal_input = NULL;
    }
    if (text != NULL) {
        size_t len = strlen(text);
        pending_terminal_input = kmalloc(len + 1u);
        if (pending_terminal_input != NULL) {
            memcpy(pending_terminal_input, text, len + 1u);
            pending_terminal_auto_exec = auto_execute;
        }
    }
}

void terminal_apply_pending_input(void) {
    if (pending_terminal_input == NULL || !prompt_shown) {
        return;
    }
    char *text = pending_terminal_input;
    bool auto_exec = pending_terminal_auto_exec;
    pending_terminal_input = NULL;

    size_t len = strlen(text);
    ensure_input_buffer(len + 1u);
    if (input_buf != NULL) {
        memcpy(input_buf, text, len + 1u);
        input_len = len;
        cursor_pos = len;
        render_input_line(0);

        if (auto_exec) {
            terminal_suppress_external_hook = true;
            uint16_t cur_end = input_start_cursor + (uint16_t)terminal_visual_offset(input_len);
            if (cur_end >= VGA_WIDTH * VGA_HEIGHT) {
                cur_end = VGA_WIDTH * VGA_HEIGHT - 1;
            }
            vga_set_cursor(cur_end);
            vga_hide_cursor();
            putchar('\n');

            push_command_history(input_buf);
            int exec = try_execute_command(input_buf);
            if (exec == 0) {
                printf("Command not found: %s\n", input_buf);
            } else if (exec < 0) {
                if (process_get_exit_code() != 126) {
                    printf("Execution failed (error %d): %s\n", exec, input_buf);
                }
            } else if (exec != 1000) {
                if (terminal_show_return_value) {
                    process_print_last_return_value();
                }
            }

            input_len = 0;
            cursor_pos = 0;
            input_buf[0] = '\0';
            if (current_input_snapshot != NULL) {
                current_input_snapshot[0] = '\0';
            }
            command_history_index = -1;
            prompt_shown = false;
            terminal_suppress_external_hook = false;
            print_prompt();
        }
    }
    kfree(text);
}

static void builtin_hardware(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "overview") == 0) {
        printf("================ IPO_OS Hardware Resources Overview ================\n");
        char *vendor = smp_get_cpu_vendor_dyn();
        char *brand = smp_get_cpu_brand_dyn();
        printf("  CPU:       %u core(s) detected (%u active online)\n",
               smp_get_cpu_count(), smp_get_active_cpu_count());
        printf("             Vendor: %s, Model: %s\n",
               (vendor && vendor[0]) ? vendor : "Unknown",
               (brand && brand[0]) ? brand : "Unknown");
        if (vendor) kfree(vendor);
        if (brand) kfree(brand);

        uint64_t total_ram = memory_map_get_total_ram();
        char *size_buf = format_size_mib_exact_dynamic(total_ram);
        printf("  Memory:    Total RAM: %s (%u usable regions)\n",
               size_buf ? size_buf : "Unknown", memory_map_get_region_count());
        if (size_buf) kfree(size_buf);

        char *pool_mib = format_size_mib_exact_dynamic(ata_get_pool_capacity() * 512ULL);
        printf("  PCI:       %u PCI device(s) detected on bus\n", pci_get_count());
        printf("  Storage:   %u ATA/IDE drive(s) present, pool capacity: %s\n",
               ata_get_device_count(), pool_mib ? pool_mib : "0 MiB");
        if (pool_mib) kfree(pool_mib);

        uint32_t active_net = 0;
        for (const device_node_t *dn = device_get_list(); dn; dn = dn->next) {
            if (dn->type == DEVICE_TYPE_NETWORK && dn->state == DEVICE_STATE_ACTIVE &&
                dn->driver_name && dn->driver_name[0]) {
                active_net++;
            }
        }
        printf("  Network:   %u active interface(s) (%u PCI controller(s) discovered)\n",
               active_net, device_get_count_by_type(DEVICE_TYPE_NETWORK));

        printf("  Registry:  Total devices: %u (ACTIVE: %u, INITIALIZED: %u)\n",
               device_get_count(),
               device_get_count_by_state(DEVICE_STATE_ACTIVE),
               device_get_count_by_state(DEVICE_STATE_INITIALIZED));
        return;
    }

    if (strcmp(argv[1], "list") == 0) {
        printf(" ID  TYPE     STATE        NAME         RESOURCES            DESCRIPTION\n");
        printf(" -----------------------------------------------------------------------------\n");
        const device_node_t *curr = device_get_list();
        while (curr) {
            printf(" %2u  ", curr->id);
            print_padded(device_type_to_string(curr->type), 9);
            print_padded(device_state_to_string(curr->state), 13);
            print_padded((curr->name && curr->name[0]) ? curr->name : "Unknown", 13);

            size_t res_size = 64;
            char *res_str = (char *)kmalloc(res_size);
            if (res_str) {
                if (curr->res.bus_type == BUS_TYPE_PCI) {
                    snprintf(res_str, res_size, "PCI %02x:%02x.%x",
                             curr->res.pci_bus, curr->res.pci_slot, curr->res.pci_func);
                } else if (curr->res.io_base != 0) {
                    if (curr->res.irq > 0 && curr->res.irq < 255) {
                        snprintf(res_str, res_size, "IO 0x%x, IRQ %u", curr->res.io_base, curr->res.irq);
                    } else {
                        snprintf(res_str, res_size, "IO 0x%x", curr->res.io_base);
                    }
                } else if (curr->res.mmio_base != 0) {
                    snprintf(res_str, res_size, "MMIO 0x%llx", (unsigned long long)curr->res.mmio_base);
                } else if (curr->res.irq > 0 && curr->res.irq < 255) {
                    snprintf(res_str, res_size, "IRQ %u", curr->res.irq);
                } else {
                    snprintf(res_str, res_size, "-");
                }
                print_padded(res_str, 21);
                kfree(res_str);
            } else {
                print_padded("-", 21);
            }

            printf("%s\n", (curr->description && curr->description[0]) ? curr->description : "Unknown");
            curr = curr->next;
        }
        return;
    }

    if (strcmp(argv[1], "cpu") == 0) {
        printf("=== Central Processing Unit (CPU & SMP) ===\n");
        char *vendor = smp_get_cpu_vendor_dyn();
        char *brand = smp_get_cpu_brand_dyn();
        char *features = smp_get_cpu_features_str_dyn();
        uint32_t fam = 0, mod = 0, step = 0;
        smp_get_cpu_model_info(&fam, &mod, &step);

        printf("  Vendor:           %s\n", (vendor && vendor[0]) ? vendor : "Unknown");
        printf("  Model / Brand:    %s\n", (brand && brand[0]) ? brand : "Unknown");
        printf("  Family/Model/Stp: Family %u, Model %u, Stepping %u\n", fam, mod, step);
        printf("  Detected Cores:   %u logical core(s)\n", smp_get_cpu_count());
        printf("  Active Cores:     %u online core(s)\n", smp_get_active_cpu_count());
        printf("  CPUID Features:   %s\n", (features && features[0]) ? features : "Unknown");
        if (vendor) kfree(vendor);
        if (brand) kfree(brand);
        if (features) kfree(features);

        printf("\n  Logical Cores Table:\n");
        printf("  CORE  LAPIC  ROLE     STATUS   TICKS       STACK TOP           STACK BASE\n");
        printf("  ------------------------------------------------------------------------------\n");
        for (uint32_t i = 0; i < smp_get_cpu_count(); i++) {
            const cpu_info_t *c = smp_get_cpu_info(i);
            if (!c) continue;
            printf("  %-4u  %-5u  %-7s  %-7s  %-10u  0x%016llx  0x%016llx\n",
                   c->cpu_id, c->lapic_id,
                   c->is_bsp ? "BSP" : "AP",
                   c->is_online ? "ONLINE" : "OFFLINE",
                   c->ticks,
                   (unsigned long long)c->stack_top,
                   (unsigned long long)c->stack_base);
        }

        cpu_info_print_report();

        const smp_architecture_status_t *as = smp_get_architecture_status();
        printf("\n  SMP Architectural Components Status:\n");
        #define SMP_STAT_STR(s) ((s) == SMP_STATUS_ACTIVE ? "ACTIVE" : ((s) == SMP_STATUS_INACTIVE ? "INACTIVE" : "BLOCKED"))
        printf("    CPUID Capability Detection:    %s\n", SMP_STAT_STR(as->cpu_capability_detection));
        printf("    ACPI MADT Enumeration:         %s\n", SMP_STAT_STR(as->acpi_madt_enumeration));
        printf("    MP Table Discovery Fallback:   %s\n", SMP_STAT_STR(as->mp_table_fallback));
        printf("    Per-CPU Stacks & Structures:   %s\n", SMP_STAT_STR(as->per_cpu_structures));
        printf("    Atomic Bus-Locked Spinlocks:   %s\n", SMP_STAT_STR(as->atomic_spinlocks));
        printf("    AP Startup Sequence (ICR):     %s\n", SMP_STAT_STR(as->ap_boot_sequence));
        printf("    Driver Subsystem Reentrancy:   %s\n", SMP_STAT_STR(as->driver_reentrancy));
        printf("    IPI Cross-Core Rescheduling:   %s\n", SMP_STAT_STR(as->ipi_cross_core_reschedule));
        printf("    Preemptive Multi-Core Sched:   %s\n", SMP_STAT_STR(as->cross_core_scheduler));
        #undef SMP_STAT_STR
        return;
    }

    if (strcmp(argv[1], "memory") == 0) {
        printf("=== Physical Memory & Address Map (BIOS E820) ===\n");
        uint64_t total = memory_map_get_total_ram();
        char *size_buf = format_size_mib_exact_dynamic(total);
        printf("  Total Detected RAM: %s (%llu bytes)\n", size_buf ? size_buf : "Unknown", total);
        if (size_buf) kfree(size_buf);

        uint32_t raw_e820_count = memory_map_get_raw_e820_count();
        if (raw_e820_count > 0) {
            printf("\n  Raw BIOS E820 Memory Map (%u entries):\n", raw_e820_count);
            printf("  #   BASE ADDRESS              LENGTH          TYPE\n");
            printf("  --------------------------------------------------------------\n");
            for (uint32_t i = 0; i < raw_e820_count; i++) {
                const e820_entry_t *e = memory_map_get_raw_e820_entry(i);
                if (!e) continue;
                char *esize = format_size_dynamic(e->length);
                size_t range_cap = 48;
                char *range_str = (char *)kmalloc(range_cap);
                printf("  %-2u  ", i);
                if (range_str) {
                    snprintf(range_str, range_cap, "0x%08llx - 0x%08llx", e->base, e->base + e->length);
                    print_padded(range_str, 26);
                    kfree(range_str);
                } else {
                    printf("0x%08llx - 0x%08llx  ", e->base, e->base + e->length);
                }
                printf("%-14s  %s\n",
                       esize ? esize : "Unknown",
                       memory_map_e820_type_name(e->type));
                if (esize) kfree(esize);
            }
        }

        printf("\n  Allocatable & Managed Memory Pools (%u pools):\n", memory_map_get_region_count());
        printf("  #   BASE ADDRESS  POOL SIZE     RESERVED      STATUS\n");
        printf("  ---------------------------------------------------------\n");
        for (uint32_t i = 0; i < memory_map_get_region_count(); i++) {
            const memory_region_t *r = memory_map_get_region(i);
            if (!r) continue;
            char *rsize = format_size_dynamic((uint64_t)r->size);
            char *used_str = format_size_dynamic((uint64_t)r->used);
            printf("  %-2u  0x%08llx    %-12s  %-12s  %s\n",
                   i, (unsigned long long)r->base, rsize ? rsize : "Unknown",
                   used_str ? used_str : "Unknown",
                   r->is_usable ? "ACTIVE" : "INITIALIZED");
            if (rsize) kfree(rsize);
            if (used_str) kfree(used_str);
        }
        return;
    }

    if (strcmp(argv[1], "pci") == 0) {
        printf("=== Peripheral Component Interconnect (PCI Bus) ===\n");
        uint32_t count = pci_get_count();
        printf("  Discovered %u PCI device(s):\n\n", count);
        printf("  B:S.F   VENDOR:DEV   VENDOR                  DEVICE / MODEL [CLASS:SUB]\n");
        printf("  -------------------------------------------------------------------------\n");
        for (uint32_t i = 0; i < count; i++) {
            const pci_device_t *p = pci_get_device(i);
            if (!p) continue;
            printf("  %02x:%02x.%x  %04x:%04x     ", p->bus, p->slot, p->func, p->vendor_id, p->device_id);
            print_padded((p->vendor_name && p->vendor_name[0]) ? p->vendor_name : "Unknown", 24);
            printf("%s [%02x:%02x]",
                   (p->device_name && p->device_name[0]) ? p->device_name : "Unknown",
                   p->class_code, p->subclass);
            if (p->irq > 0 && p->irq < 255) {
                printf(" (IRQ %u)", p->irq);
            }
            putchar('\n');
        }
        return;
    }

    if (strcmp(argv[1], "storage") == 0) {
        printf("=== ATA/IDE Storage Subsystem ===\n");
        uint32_t count = ata_get_device_count();
        printf("  Detected ATA Drive(s): %u\n", count);
        uint64_t pool_sec = ata_get_pool_capacity();
        uint32_t def_sec_sz = 512u;
        if (count > 0 && ata_get_device(0) && ata_get_device(0)->sector_size > 0) {
            def_sec_sz = ata_get_device(0)->sector_size;
        }
        char *pool_sz = format_size_dynamic(pool_sec * (uint64_t)def_sec_sz);
        printf("  Multi-Drive Storage Pool Capacity: %s (%llu sectors)\n\n", pool_sz ? pool_sz : "Unknown", pool_sec);
        if (pool_sz) kfree(pool_sz);

        printf("  DRIVE  CHANNEL  ROLE    MODEL                     SERIAL           BIOS       CAPACITY\n");
        printf("  ---------------------------------------------------------------------------------------\n");
        for (uint32_t i = 0; i < count; i++) {
            ata_device_t *d = ata_get_device(i);
            if (!d || !d->present) continue;
            uint32_t sec_sz = d->sector_size ? d->sector_size : def_sec_sz;
            char *cap_buf = format_size_dynamic(d->capacity_sectors * (uint64_t)sec_sz);
            printf("  %-5u  %-7u  %-6s  ", i, d->channel, d->drive ? "Slave" : "Master");
            print_padded((d->model && d->model[0]) ? d->model : "Unknown", 26);
            print_padded((d->serial && d->serial[0]) ? d->serial : "Unknown", 17);
            print_padded((d->bios && d->bios[0]) ? d->bios : "Unknown", 11);
            printf("%s\n", cap_buf ? cap_buf : "Unknown");
            if (cap_buf) kfree(cap_buf);
        }
        return;
    }

    if (strcmp(argv[1], "network") == 0) {
        printf("=== Network Hardware Controllers ===\n");
        uint32_t net_pci_count = 0;
        uint32_t count = pci_get_count();
        for (uint32_t i = 0; i < count; i++) {
            const pci_device_t *p = pci_get_device(i);
            if (!p || p->class_code != 0x02) continue;
            net_pci_count++;
            printf("  Controller #%u: %s [0x%04X:0x%04X], Class 0x%02X:0x%02X, ProgIF 0x%02X, Rev 0x%02X\n",
                   net_pci_count,
                   (p->device_name && p->device_name[0]) ? p->device_name : "Unknown",
                   p->vendor_id, p->device_id, p->class_code, p->subclass, p->prog_if, p->revision_id);
            printf("     Vendor:    %s (Subsys 0x%04X:0x%04X)\n",
                   (p->vendor_name && p->vendor_name[0]) ? p->vendor_name : "Unknown",
                   p->subsys_vendor_id, p->subsys_id);
            printf("     Location:  PCI %02x:%02x.%x, IRQ: %u\n",
                   p->bus, p->slot, p->func, p->irq);
            for (size_t b = 0; b < p->bar_count; b++) {
                if (p->bar[b] == 0) continue;
                if (p->bar[b] & 1) {
                    printf("     BAR[%u]:    I/O Port 0x%x\n", (unsigned)b, (unsigned int)(p->bar[b] & ~3u));
                } else {
                    printf("     BAR[%u]:    MMIO 0x%08x\n", (unsigned)b, (unsigned int)(p->bar[b] & ~0xFu));
                }
            }
            uint16_t pci_cmd = pci_read_word(p->bus, p->slot, p->func, 0x04);
            printf("     PCI State: %s (Cmd=0x%04X)\n",
                   (pci_cmd & 0x07u) ? "ACTIVE" : "INITIALIZED",
                   pci_cmd);
        }
        if (net_pci_count == 0) {
            printf("  No physical PCI network controllers detected.\n");
        }
        return;
    }

    if (strcmp(argv[1], "usb") == 0) {
        printf("=== Universal Serial Bus (USB Subsystem) ===\n");
        uint32_t count = pci_get_count();
        int usb_found = 0;
        for (uint32_t i = 0; i < count; i++) {
            const pci_device_t *p = pci_get_device(i);
            if (!p) continue;
            if (p->class_code == 0x0C && p->subclass == 0x03) {
                usb_found++;
                printf("  Controller #%d: %s [0x%04X:0x%04X], Class 0x%02X:0x%02X, ProgIF 0x%02X\n",
                       usb_found,
                       (p->device_name && p->device_name[0]) ? p->device_name : "Unknown",
                       p->vendor_id, p->device_id, p->class_code, p->subclass, p->prog_if);
                printf("    Location:  PCI %02x:%02x.%x\n", p->bus, p->slot, p->func);
                printf("    Vendor:    %s\n", (p->vendor_name && p->vendor_name[0]) ? p->vendor_name : "Unknown");
                printf("    IRQ:       %u\n", p->irq);
                for (size_t b = 0; b < p->bar_count; b++) {
                    if (p->bar[b] == 0) continue;
                    if (p->bar[b] & 1) {
                        printf("    BAR[%u]:    0x%08x (I/O Port 0x%x)\n", (unsigned)b, p->bar[b], (unsigned)(p->bar[b] & ~3u));
                    } else {
                        printf("    BAR[%u]:    0x%08x (MMIO 0x%08x)\n", (unsigned)b, p->bar[b], (unsigned)(p->bar[b] & ~0xFu));
                    }
                }
                uint16_t pci_cmd = pci_read_word(p->bus, p->slot, p->func, 0x04);
                printf("    Status:    %s\n", (pci_cmd & 0x07u) ? "ACTIVE" : "INITIALIZED");
            }
        }
        if (usb_found == 0) {
            printf("  No USB host controllers detected on PCI bus.\n");
        }
        return;
    }

    if (strcmp(argv[1], "refresh") == 0) {
        printf("[hardware] Rescanning hardware buses...\n");
        int total = device_rescan();
        printf("[hardware] Rescan complete. Registry updated: %d registered devices (ACTIVE: %u, INITIALIZED: %u).\n",
               total,
               device_get_count_by_state(DEVICE_STATE_ACTIVE),
               device_get_count_by_state(DEVICE_STATE_INITIALIZED));
        return;
    }

    if (strcmp(argv[1], "info") == 0) {
        if (argc < 3) {
            printf("Usage: hardware info <device_id>\n");
            return;
        }
        const char *str = argv[2];
        if (!str || *str == '\0') {
            printf("Usage: hardware info <device_id>\n");
            return;
        }
        for (const char *p = str; *p; p++) {
            if (*p < '0' || *p > '9') {
                printf("hardware: invalid device ID '%s'\n", argv[2]);
                return;
            }
        }
        udt_val_t id_udt = udt_from_dec_str(UDT_KIND_UINT32, str);
        if (id_udt.oom_error) {
            udt_val_destroy(&id_udt);
            printf("hardware: out of memory parsing device ID\n");
            return;
        }
        uint32_t id = 0u;
        udt_hw_status_t st = udt_hw_encode_u32(&id_udt, &id);
        if (st != UDT_HW_OK) {
            size_t ilen = udt_to_dec_str(id_udt, NULL, 0u);
            char *ibuf = (char *)kmalloc(ilen + 1u);
            if (ibuf) udt_to_dec_str(id_udt, ibuf, ilen + 1u);
            printf("hardware: device registry (32-bit ID, status=%d) cannot address device %s\n",
                   (int)st, ibuf ? ibuf : str);
            if (ibuf) kfree(ibuf);
            udt_val_destroy(&id_udt);
            return;
        }
        udt_val_destroy(&id_udt);
        const device_node_t *dev = device_find_by_id(id);
        if (!dev) {
            printf("hardware: device ID %u not found. Run 'hardware list' for available IDs.\n", id);
            return;
        }
        printf("=== Hardware Device Detail: ID %u ===\n", dev->id);
        printf("  Canonical Name:     %s\n", (dev->name && dev->name[0]) ? dev->name : "Unknown");
        printf("  Category / Type:    %s\n", device_type_to_string(dev->type));
        printf("  Operational State:  %s\n", device_state_to_string(dev->state));
        printf("  Vendor:             %s\n", (dev->vendor && dev->vendor[0]) ? dev->vendor : "Unknown");
        printf("  Model:              %s\n", (dev->model && dev->model[0]) ? dev->model : "Unknown");
        printf("  Description:        %s\n", (dev->description && dev->description[0]) ? dev->description : "Unknown");
        printf("  Bus Interface:      %s\n", bus_type_to_string(dev->res.bus_type));
        printf("  Associated Driver:  %s\n", (dev->driver_name && dev->driver_name[0]) ? dev->driver_name : "Unknown");
        if (dev->res.bus_type == BUS_TYPE_PCI) {
            printf("  PCI Coordinates:    Bus %u, Slot %u, Func %u\n",
                   dev->res.pci_bus, dev->res.pci_slot, dev->res.pci_func);
            printf("  PCI IDs:            Vendor 0x%04x, Device 0x%04x\n",
                   dev->res.vendor_id, dev->res.device_id);
            printf("  PCI Class:          0x%02x, Subclass 0x%02x, ProgIF 0x%02x\n",
                   dev->res.pci_class, dev->res.pci_subclass, dev->res.pci_progif);
            for (size_t b = 0; b < dev->res.bar_count; b++) {
                if (dev->res.bar[b] != 0) {
                    printf("  BAR[%u]:             0x%08x\n", (uint32_t)b, dev->res.bar[b]);
                }
            }
        }
        if (dev->res.io_base != 0) {
            printf("  I/O Base Port:      0x%x\n", dev->res.io_base);
        }
        if (dev->res.mmio_base != 0) {
            printf("  MMIO Base Address:  0x%08x (Size: %u bytes)\n",
                   dev->res.mmio_base, dev->res.mmio_size);
        }
        if (dev->res.irq > 0 && dev->res.irq < 255) {
            printf("  IRQ Line:           %u\n", dev->res.irq);
        }
        if (dev->res.size_bytes != 0 && dev->type != DEVICE_TYPE_CPU) {
            char *sz = format_size_dynamic(dev->res.size_bytes);
            printf("  Capacity / Size:    %s (%llu bytes)\n", sz ? sz : "Unknown", dev->res.size_bytes);
            if (sz) kfree(sz);
        }
        return;
    }

    if (strcmp(argv[1], "status") == 0) {
        printf("=== Hardware Health & Subsystem Status ===\n");
        uint32_t err_count = device_get_count_by_state(DEVICE_STATE_ERROR);
        uint32_t dis_count = device_get_count_by_state(DEVICE_STATE_DISABLED);
        uint32_t cpus_online = smp_get_active_cpu_count();
        uint32_t cpus_total = smp_get_cpu_count();

        const char *health_str = "HEALTHY";
        if (err_count > 0) {
            health_str = "ERROR (Hardware errors present)";
        } else if (cpus_online < cpus_total) {
            health_str = "DEGRADED (Secondary CPU core(s) offline)";
        } else if (dis_count > 0) {
            health_str = "DEGRADED (Disabled devices present)";
        }
        printf("  System Hardware Status: %s\n", health_str);
        printf("  Total Registered:       %u devices\n", device_get_count());
        printf("    - ACTIVE:             %u\n", device_get_count_by_state(DEVICE_STATE_ACTIVE));
        printf("    - INITIALIZED:        %u\n", device_get_count_by_state(DEVICE_STATE_INITIALIZED));
        printf("    - DISCOVERED:         %u\n", device_get_count_by_state(DEVICE_STATE_DISCOVERED));
        printf("    - DISABLED:           %u\n", device_get_count_by_state(DEVICE_STATE_DISABLED));
        printf("    - ERROR:              %u\n", device_get_count_by_state(DEVICE_STATE_ERROR));
        printf("  Subsystem Device Counts:\n");
        printf("    - CPU Cores:          %u\n", device_get_count_by_type(DEVICE_TYPE_CPU));
        printf("    - Memory Pools:       %u\n", device_get_count_by_type(DEVICE_TYPE_MEMORY));
        printf("    - PCI Devices:        %u\n", device_get_count_by_type(DEVICE_TYPE_PCI));
        printf("    - Storage Drives:     %u\n", device_get_count_by_type(DEVICE_TYPE_STORAGE));
        printf("    - Network Adapters:   %u\n", device_get_count_by_type(DEVICE_TYPE_NETWORK));
        printf("    - Input Devices:      %u\n", device_get_count_by_type(DEVICE_TYPE_INPUT));
        printf("    - Audio Devices:      %u\n", device_get_count_by_type(DEVICE_TYPE_AUDIO));
        printf("    - Video Adapters:     %u\n", device_get_count_by_type(DEVICE_TYPE_VIDEO));
        printf("    - System Controllers: %u\n", device_get_count_by_type(DEVICE_TYPE_SYSTEM));
        printf("    - USB Controllers:    %u\n", device_get_count_by_type(DEVICE_TYPE_USB));
        printf("    - Unknown / Other:    %u\n", device_get_count_by_type(DEVICE_TYPE_UNKNOWN));
        return;
    }

    printf("hardware: unknown subcommand '%s'.\n", argv[1]);
    printf("Usage: hardware [overview | list | cpu | memory | pci | storage | network | usb | refresh | info <id> | status]\n");
}

static void builtin_storage(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "list") == 0) {
        storage_pool_print_status();
        printf("\n=== Physical Block Devices & Partitions ===\n");
        block_device_t *bdev = block_dev_get_list();
        if (!bdev) {
            printf("  No block devices registered in system.\n");
        } else {
            while (bdev) {
                partition_table_t ptable;
                partition_scan(bdev, &ptable);
                partition_print_table(&ptable);
                partition_free_table(&ptable);
                bdev = bdev->next;
            }
        }
        return;
    }

    if (strcmp(argv[1], "status") == 0) {
        storage_pool_print_status();
        return;
    }

    if (strcmp(argv[1], "usage") == 0) {
        storage_pool_print_usage();
        return;
    }

    if (strcmp(argv[1], "check") == 0) {
        storage_pool_check();
        return;
    }

    if (strcmp(argv[1], "create") == 0) {
        const char *uuid = (argc > 2) ? argv[2] : NULL;
        const char *dev = (argc > 3) ? argv[3] : NULL;
        if (dev) {
            printf("Creating persistent storage pool '%s' on device '%s'...\n", uuid ? uuid : "default", dev);
        } else if (uuid) {
            printf("Creating persistent storage pool '%s'...\n", uuid);
        } else {
            printf("Creating persistent storage pool...\n");
        }
        int res = storage_pool_create_ex(uuid, dev);
        if (res == 0) {
            printf("Storage pool successfully created and persisted to disk.\n");
        } else if (res == -2) {
            printf("Failed to create storage pool: target block device not found or empty.\n");
        } else {
            printf("Failed to create storage pool (error %d).\n", res);
        }
        return;
    }

    if (strcmp(argv[1], "add") == 0) {
        if (argc < 3) {
            printf("Usage: storage add <block_device>\n");
            return;
        }
        block_device_t *bdev = block_dev_get(argv[2]);
        if (!bdev) {
            printf("storage: block device '%s' not found.\n", argv[2]);
            return;
        }
        int res = storage_pool_add_device(bdev);
        if (res == 0) {
            printf("Successfully attached '%s' to storage pool.\n", bdev->name ? bdev->name : argv[2]);
        } else {
            printf("Failed to add '%s' to storage pool (error %d).\n", argv[2], res);
        }
        return;
    }

    if (strcmp(argv[1], "recover") == 0) {
        printf("Executing manual storage pool crash recovery...\n");
        int count = storage_pool_recover();
        if (count >= 0) {
            printf("Recovery finished: %d interrupted transaction(s) resolved.\n", count);
        } else {
            printf("Recovery failed (primary member unavailable).\n");
        }
        return;
    }

    if (strcmp(argv[1], "save") == 0) {
        int res = storage_pool_save_metadata();
        if (res == 0) {
            printf("Storage pool metadata successfully synchronized to disk.\n");
        } else {
            printf("Failed to save storage pool metadata.\n");
        }
        return;
    }

    printf("storage: unknown subcommand '%s'.\n", argv[1]);
    printf("Usage: storage [list | status | usage | check | create [uuid] [dev] | add <dev> | recover | save]\n");
}

static void builtin_kernel_symbols(int argc, char **argv) {
    const char *filter = (argc >= 2) ? argv[1] : NULL;
    size_t count = 0;
    const kernel_sym_entry_t *syms = kmod_get_symbols(&count);
    if (!syms || count == 0) {
        printf("kernel_symbols: No kernel symbols found.\n");
        return;
    }
    printf("=== Kernel Symbols (%u total) ===\n", (uint32_t)count);
    size_t shown = 0;
    for (size_t i = 0; i < count; i++) {
        if (!filter || strstr(syms[i].name, filter)) {
            printf("  %p  %s\n", syms[i].addr, syms[i].name);
            shown++;
        }
    }
    if (filter) {
        printf("Found %u symbol(s) matching '%s'.\n", (uint32_t)shown, filter);
    }
}

static bool parse_strict_u32(const char *s, uint32_t *out) {
    if (!s || !s[0] || !out) return false;
    uint32_t val = 0u;
    for (int i = 0; s[i] != '\0'; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        uint32_t digit = (uint32_t)(s[i] - '0');
        if (val > (0xFFFFFFFFu - digit) / 10u) return false;
        val = val * 10u + digit;
    }
    *out = val;
    return true;
}

static void builtin_driver_print_one(const driver_t *d) {
    if (!d) return;
    printf("=== Driver: %s ===\n", (d->name && d->name[0]) ? d->name : "Unknown");
    printf("  Description: %s\n", (d->description && d->description[0]) ? d->description : "Unknown");
    if (d->owner && process_is_valid((process_t *)d->owner)) {
        process_t *p = (process_t *)d->owner;
        printf("  Owner PID:   %u (%s)\n", p->pid, (p->name && p->name[0]) ? p->name : "Unknown");
    } else if (d->flags & DRIVER_FLAG_KERNEL) {
        printf("  Owner:       Kernel Core\n");
    }
    printf("  Flags:       0x%08x (%s)\n",
           d->flags, (d->flags & DRIVER_FLAG_ACTIVE) ? "ACTIVE" : "REGISTERED");
    printf("  Hooks:       ");
    bool any = false;
    if (d->on_tick) { printf("Timer "); any = true; }
    if (d->on_key) { printf("Keyboard "); any = true; }
    if (d->on_command) { printf("Command "); any = true; }
    if (d->on_char_output) { printf("CharOut "); any = true; }
    if (d->read || d->write) { printf("I/O "); any = true; }
    if (!any) printf("-");
    putchar('\n');
}

static void builtin_drivers(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "list") == 0) {
        uint32_t total = driver_count_user() + driver_count_kernel();
        printf("=== Drivers ===\n");
        printf("  Active Drivers:  %u (%u process(es))\n\n",
               total, driver_count_owner_pids());
        driver_print_list();
        return;
    }

    if (strcmp(argv[1], "status") == 0) {
        uint32_t user_cnt = driver_count_user();
        uint32_t kern_cnt = driver_count_kernel();
        printf("=== Driver Subsystem Status ===\n");
        printf("  Active Drivers:   %u\n", user_cnt + kern_cnt);
        printf("  Owner Processes:  %u\n", driver_count_owner_pids());
        if (kern_cnt > 0u) {
            printf("  Core Drivers:     %u\n", kern_cnt);
        }
        return;
    }

    if (strcmp(argv[1], "info") == 0) {
        if (argc < 3) {
            printf("Usage: drivers info <pid|name>\n");
            return;
        }
        uint32_t pid = 0u;
        if (parse_strict_u32(argv[2], &pid) && pid > 0u) {
            uint32_t found = 0u;
            for (driver_t *d = driver_get_list(); d != NULL; d = d->next) {
                if (d->owner && process_is_valid((process_t *)d->owner) &&
                    ((process_t *)d->owner)->pid == pid) {
                    builtin_driver_print_one(d);
                    found++;
                }
            }
            if (found == 0u) {
                printf("drivers: No drivers owned by PID %u.\n", pid);
            }
            return;
        }

        driver_t *d = driver_find(argv[2]);
        if (d) {
            builtin_driver_print_one(d);
            return;
        }

        printf("drivers: Driver '%s' not found.\n", argv[2]);
        return;
    }

    if (strcmp(argv[1], "unload") == 0) {
        if (argc < 3) {
            printf("Usage: drivers unload <pid|name>\n");
            return;
        }
        uint32_t pid = 0u;
        if (parse_strict_u32(argv[2], &pid) && pid > 0u) {
            int removed = driver_unregister_by_pid(pid);
            if (removed > 0) {
                printf("drivers: Stopped %d driver(s) for PID %u.\n", removed, pid);
            } else {
                printf("drivers: No removable drivers found for PID %u.\n", pid);
            }
            return;
        }

        int res = driver_unregister(argv[2]);
        if (res == 0) {
            printf("drivers: Stopped driver '%s'.\n", argv[2]);
        } else {
            printf("drivers: Failed to stop driver '%s' (error code %d).\n", argv[2], res);
        }
        return;
    }

    printf("drivers: unknown subcommand '%s'.\n", argv[1]);
    printf("Usage: drivers [list | status | info <pid|name> | unload <pid|name>]\n");
}

static void builtin_kernel_modules(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "list") == 0) {
        kmod_print_list();
        return;
    }

    if (strcmp(argv[1], "status") == 0) {
        size_t ksym_cnt = 0;
        kmod_get_symbols(&ksym_cnt);
        printf("=== Kernel Module Subsystem Status ===\n");
        printf("  Loaded Modules:  %u\n", kmod_count());
        printf("  Kernel Symbols:  %u entries\n", (uint32_t)ksym_cnt);
        return;
    }

    if (strcmp(argv[1], "symbols") == 0) {
        builtin_kernel_symbols(argc - 1, argv + 1);
        return;
    }

    if (strcmp(argv[1], "info") == 0) {
        if (argc < 3) {
            printf("Usage: kernel_modules info <id|name>\n");
            return;
        }
        uint32_t id = 0u;
        kmod_t *mod = (parse_strict_u32(argv[2], &id) && id > 0u)
                    ? kmod_find_by_id(id)
                    : kmod_find_by_name(argv[2]);
        if (mod) {
            uint32_t hmask = kmod_get_hook_mask_for_mod(mod->id);
            printf("=== Kernel Module: %s ===\n", (mod->name && mod->name[0]) ? mod->name : "Unknown");
            printf("  Module ID:   %u\n", mod->id);
            printf("  Author:      %s\n", (mod->author && mod->author[0]) ? mod->author : "Unknown");
            printf("  Description: %s\n", (mod->description && mod->description[0]) ? mod->description : "Unknown");
            printf("  Memory Base: %p (%u bytes)\n", mod->image_base, (uint32_t)mod->image_size);
            printf("  References:  %u\n", mod->ref_count);
            printf("  Status:      %s\n", (mod->flags & KMOD_FLAG_ACTIVE) ? "ACTIVE" : "LOADED");
            printf("  Hooks:       ");
            if (hmask == 0u) {
                printf("-");
            } else {
                if (hmask & (1u << 0)) printf("Timer ");
                if (hmask & (1u << 1)) printf("Keyboard ");
                if (hmask & (1u << 2)) printf("Command ");
                if (hmask & (1u << 3)) printf("CharOut ");
            }
            putchar('\n');
            return;
        }
        printf("kernel_modules: Module '%s' not found.\n", argv[2]);
        return;
    }

    if (strcmp(argv[1], "unload") == 0) {
        if (argc < 3) {
            printf("Usage: kernel_modules unload <id|name>\n");
            return;
        }
        uint32_t id = 0u;
        int res = (parse_strict_u32(argv[2], &id) && id > 0u)
                ? kmod_unload(id)
                : kmod_unload_by_name(argv[2]);
        if (res == 0) {
            printf("kernel_modules: Successfully unloaded module '%s'.\n", argv[2]);
        } else {
            printf("kernel_modules: Failed to unload module '%s' (error code %d).\n", argv[2], res);
        }
        return;
    }

    printf("kernel_modules: unknown subcommand '%s'.\n", argv[1]);
    printf("Usage: kernel_modules [list | status | info <id|name> | unload <id|name> | symbols [filter]]\n");
}

static void builtin_perf(void) {
    uint32_t ncpu = smp_get_cpu_count();
    uint32_t act = smp_get_active_cpu_count();
    uint32_t wm_svc = wm_get_service_cpu_id();
    uint64_t total_sched = 0ULL, total_strips = 0ULL, total_wakes = 0ULL;
    for (uint32_t i = 0u; i < ncpu; i++) {
        const cpu_info_t *ci = smp_get_cpu_info(i);
        if (!ci) continue;
        total_sched += ci->sched_threads_run;
        total_strips += ci->parallel_strips_run;
        total_wakes += ci->idle_wake_ipis;
    }
    ipo_gpu_telemetry_t gt;
    virtio_gpu_get_telemetry(&gt);
    const char *bname = (gt.backend_mode == 2u) ? "VIRGL3D"
                      : (gt.backend_mode == 1u) ? "VIRTIO2D"
                      : (vbe_bga_is_primary_active() ? "BGA" : "VGA13H");
    printf("[perf] cpus=%u active=%u wm_svc_cpu=%u sched_threads=%llu parallel_strips=%llu idle_wake_ipis=%llu\n",
           (unsigned)ncpu, (unsigned)act, (unsigned)wm_svc,
           (unsigned long long)total_sched, (unsigned long long)total_strips,
           (unsigned long long)total_wakes);
    printf("[perf] gpu=%s bga_primary=%u vgpu_wm=%u cursorq=%u dblbuf=%u blits3d=%llu readbacks=%llu xfers2d=%llu flushes=%llu cur_moves=%llu inflight_peak=%llu timeouts=%llu oom_fb=%llu wm_comp=%llu\n",
           bname,
           vbe_bga_is_primary_active() ? 1u : 0u,
           (unsigned)gt.wm_active,
           (unsigned)gt.cursorq_active,
           (unsigned)gt.double_buffered,
           (unsigned long long)gt.blits_gpu_to_gpu,
           (unsigned long long)gt.readbacks_cpu,
           (unsigned long long)gt.xfers_2d,
           (unsigned long long)gt.flushes,
           (unsigned long long)gt.cursor_moves,
           (unsigned long long)gt.inflight_peak,
           (unsigned long long)gt.timeouts,
           (unsigned long long)gt.oom_fallbacks,
           (unsigned long long)wm_get_composites_count());
    serial_printf("[perf] cpus=%u active=%u wm_svc_cpu=%u sched_threads=%llu parallel_strips=%llu idle_wake_ipis=%llu\n",
                  (unsigned)ncpu, (unsigned)act, (unsigned)wm_svc,
                  (unsigned long long)total_sched, (unsigned long long)total_strips,
                  (unsigned long long)total_wakes);
    serial_printf("[perf] gpu=%s bga_primary=%u vgpu_wm=%u cursorq=%u dblbuf=%u blits3d=%llu readbacks=%llu xfers2d=%llu flushes=%llu cur_moves=%llu inflight_peak=%llu timeouts=%llu oom_fb=%llu wm_comp=%llu\n",
                  bname,
                  vbe_bga_is_primary_active() ? 1u : 0u,
                  (unsigned)gt.wm_active,
                  (unsigned)gt.cursorq_active,
                  (unsigned)gt.double_buffered,
                  (unsigned long long)gt.blits_gpu_to_gpu,
                  (unsigned long long)gt.readbacks_cpu,
                  (unsigned long long)gt.xfers_2d,
                  (unsigned long long)gt.flushes,
                  (unsigned long long)gt.cursor_moves,
                  (unsigned long long)gt.inflight_peak,
                  (unsigned long long)gt.timeouts,
                  (unsigned long long)gt.oom_fallbacks,
                  (unsigned long long)wm_get_composites_count());
}

int try_execute_command(const char *cmdline) {
    if (!cmdline) return -1;

    int argc = 0;
    char **argv = NULL;
    if (cmdline_split(cmdline, &argc, &argv) <= 0 || argc == 0 || !argv || !argv[0]) {
        if (argv) cmdline_free_args(argc, argv);
        return 0;
    }
    const char *name = argv[0];

    int builtin_handled = 0;
    if (strcmp(name, "help") == 0) {
        builtin_help();
        builtin_handled = 1;
    } else if (strcmp(name, "clear") == 0) {
        builtin_clear();
        builtin_handled = 1;
    } else if (strcmp(name, "pwd") == 0) {
        builtin_pwd();
        builtin_handled = 1;
    } else if (strcmp(name, "cd") == 0) {
        builtin_cd(argc, argv);
        builtin_handled = 1;
    } else if (strcmp(name, "ls") == 0) {
        builtin_ls(argc, argv);
        builtin_handled = 1;
    } else if (strcmp(name, "cat") == 0) {
        builtin_cat(argc, argv);
        builtin_handled = 1;
    } else if (strcmp(name, "touch") == 0) {
        builtin_touch(argc, argv);
        builtin_handled = 1;
    } else if (strcmp(name, "mkdir") == 0) {
        builtin_mkdir(argc, argv);
        builtin_handled = 1;
    } else if (strcmp(name, "rm") == 0) {
        builtin_rm(argc, argv);
        builtin_handled = 1;
    } else if (strcmp(name, "cp") == 0) {
        builtin_cp(argc, argv);
        builtin_handled = 1;
    } else if (strcmp(name, "mv") == 0) {
        builtin_mv(argc, argv);
        builtin_handled = 1;
    } else if (strcmp(name, "stat") == 0) {
        builtin_stat(argc, argv);
        builtin_handled = 1;
    } else if (strcmp(name, "reboot") == 0) {
        builtin_reboot();
        builtin_handled = 1;
    } else if (strcmp(name, "shutdown") == 0) {
        builtin_shutdown();
        builtin_handled = 1;
    } else if (strcmp(name, "reinstall_fs") == 0) {
        builtin_reinstall_fs();
        builtin_handled = 1;
    } else if (strcmp(name, "ps") == 0) {
        builtin_ps();
        builtin_handled = 1;
    } else if (strcmp(name, "perf") == 0) {
        builtin_perf();
        builtin_handled = 1;
    } else if (strcmp(name, "kill") == 0) {
        builtin_kill(argc, argv);
        builtin_handled = 1;
    } else if (strcmp(name, "killall") == 0) {
        builtin_killall();
        builtin_handled = 1;
    } else if (strcmp(name, "df") == 0) {
        builtin_df();
        builtin_handled = 1;
    } else if (strcmp(name, "free") == 0) {
        builtin_meminfo();
        builtin_handled = 1;
    } else if (strcmp(name, "drivers") == 0) {
        builtin_drivers(argc, argv);
        builtin_handled = 1;
    } else if (strcmp(name, "kernel_modules") == 0) {
        builtin_kernel_modules(argc, argv);
        builtin_handled = 1;
    } else if (strcmp(name, "kernel_symbols") == 0) {
        builtin_kernel_symbols(argc, argv);
        builtin_handled = 1;
    } else if (strcmp(name, "storage") == 0) {
        builtin_storage(argc, argv);
        builtin_handled = 1;
    } else if (strcmp(name, "keymap") == 0) {
        builtin_keymap(argc, argv);
        builtin_handled = 1;
    } else if (strcmp(name, "return") == 0) {
        builtin_show_return(argc, argv);
        builtin_handled = 1;
    } else if (strcmp(name, "rtc") == 0) {
        builtin_rtc(argc, argv);
        builtin_handled = 1;
    } else if (strcmp(name, "hardware") == 0) {
        builtin_hardware(argc, argv);
        builtin_handled = 1;
    } else if (strcmp(name, "cpuinfo") == 0) {
        cpu_info_print_report();
        builtin_handled = 1;
    } else if (strcmp(name, "run") == 0) {
        const char *run_args = cmdline;
        while (*run_args == ' ' || *run_args == '\t') run_args++;
        if (strncmp(run_args, "run", 3) == 0) run_args += 3;
        while (*run_args == ' ' || *run_args == '\t') run_args++;
        int res = run_cmd_execute(run_args);
        cmdline_free_args(argc, argv);
        if (res < 0) return res;
        process_set_last_exit_code(res);
        return 1000;
    } else if (strcmp(name, "startwm") == 0) {
        wm_session_start();
        builtin_handled = 1;
    } else if (strcmp(name, "stopwm") == 0) {
        wm_session_stop();
        builtin_handled = 1;
    } else if (strcmp(name, "resolution") == 0) {
        builtin_resolution(argc, argv);
        builtin_handled = 1;
    } else if (strcmp(name, "cursor") == 0) {
        builtin_cursor(argc, argv);
        builtin_handled = 1;
    } else if (kmod_dispatch_command(name, argc, argv) == 0 ||
               driver_dispatch_command(name, argc, argv) == 0) {
        builtin_handled = 1;
    }

    if (builtin_handled) {
        process_set_last_exit_code(0);
        cmdline_free_args(argc, argv);
        return 1000; /* builtin handled */
    }

    char *path = resolve_command_path(name);
    if (!path) {
        cmdline_free_args(argc, argv);
        return 0; /* not found */
    }

    int result = universal_process_execute(path, argc, argv);

    cmdline_free_args(argc, argv);
    kfree(path);
    return result;
}

void terminal_poll_serial_commands(void) {
    static bool serial_polling = false;
    if (serial_polling) return;
    serial_polling = true;

    static bool serial_wm_prompt_shown = false;

    /* Emit one serial prompt per input cycle while WM is active */
    if (wm_session_active() && !serial_wm_prompt_shown && s_serial_cmd_len == 0) {
        serial_printf("> ");
        serial_wm_prompt_shown = true;
    }
    if (!wm_session_active()) {
        serial_wm_prompt_shown = false;
    }

    int ch;
    while ((ch = serial_getc()) >= 0) {
        if (ch == '\n' || ch == '\r') {
            serial_putc('\n');
            if (s_serial_cmd_len > 0 && s_serial_cmd_buf != NULL) {
                s_serial_cmd_buf[s_serial_cmd_len] = '\0';
                serial_printf("[serial] exec: %s\n", s_serial_cmd_buf);

                push_command_history(s_serial_cmd_buf);

                int exec = try_execute_command(s_serial_cmd_buf);
                if (exec == 0) {
                    if (!wm_session_active()) {
                        printf("Command not found: %s\n", s_serial_cmd_buf);
                    }
                } else if (exec < 0) {
                    if (process_get_exit_code() != 126) {
                        serial_printf("Execution failed (error %d): %s\n", exec, s_serial_cmd_buf);
                        if (!wm_session_active()) {
                            printf("Execution failed (error %d): %s\n", exec, s_serial_cmd_buf);
                        }
                    }
                } else if (exec != 1000) {
                    if (terminal_get_show_return_value()) {
                        if (!wm_session_active()) {
                            process_print_last_return_value();
                        }
                    }
                }

                s_serial_cmd_len = 0;
                if (s_serial_cmd_buf != NULL) {
                    s_serial_cmd_buf[0] = '\0';
                }
                serial_wm_prompt_shown = false;

                if (!wm_session_active()) {
                    print_prompt();
                }
            } else {
                serial_wm_prompt_shown = false;
                if (!wm_session_active()) {
                    print_prompt();
                }
            }
        } else if (ch == 0x08 || ch == 0x7F) {
            /* Backspace / DEL */
            if (s_serial_cmd_len > 0) {
                s_serial_cmd_len--;
                if (s_serial_cmd_buf != NULL) {
                    s_serial_cmd_buf[s_serial_cmd_len] = '\0';
                }
                serial_putc('\b');
                serial_putc(' ');
                serial_putc('\b');
            }
        } else if (ch == 0x03) {
            /* Ctrl+C over serial */
            serial_printf("^C\n");
            sound_stop();
            system_request_interrupt();
            if (wm_session_active()) {
                wm_session_stop();
                print_prompt();
            }
            s_serial_cmd_len = 0;
            if (s_serial_cmd_buf) s_serial_cmd_buf[0] = '\0';
            serial_wm_prompt_shown = false;
        } else if (ch >= 0x20 || ch == '\t') {
            if (s_serial_cmd_buf == NULL || s_serial_cmd_len + 2u > s_serial_cmd_cap) {
                if (s_serial_cmd_cap > SIZE_MAX / 2u) {
                    continue;
                }
                size_t new_cap = (s_serial_cmd_cap == 0) ? 256u : s_serial_cmd_cap * 2u;
                char *new_buf = (char *)kmalloc(new_cap);
                if (new_buf != NULL) {
                    if (s_serial_cmd_buf != NULL && s_serial_cmd_len > 0) {
                        memcpy(new_buf, s_serial_cmd_buf, s_serial_cmd_len);
                        kfree(s_serial_cmd_buf);
                    }
                    s_serial_cmd_buf = new_buf;
                    s_serial_cmd_cap = new_cap;
                }
            }
            if (s_serial_cmd_buf != NULL && s_serial_cmd_len + 1u < s_serial_cmd_cap) {
                s_serial_cmd_buf[s_serial_cmd_len++] = (char)ch;
                s_serial_cmd_buf[s_serial_cmd_len] = '\0';
                serial_putc((char)ch); /* echo */
            }
        }
    }

    serial_polling = false;
}

static void terminal_handle_scancode(uint8_t scancode) {
    if (scancode == 0x00) {
        return;
    }

    update_hot_key_state(scancode);

    bool is_break_code = (scancode & 0x80) != 0;

    if (kmod_dispatch_key(scancode, is_break_code) ||
        driver_dispatch_key(scancode, is_break_code)) {
        return;
    }

    /* Ctrl+C clears current input line */
    if (!is_break_code && keyboard_is_ctrl_pressed() && scancode == 0x2E) {
        sound_stop();
        system_clear_interrupt();
        terminal_return_to_present();
        printf("^C\n");
        input_len = 0;
        cursor_pos = 0;
        if (input_buf) input_buf[0] = '\0';
        print_prompt();
        return;
    }

    if (!is_break_code) {
        if (scancode == SC_PAGE_UP) {
            if (*active_top_count() > 0) {
                terminal_scroll_up();
            }
            return;
        }
        if (scancode == SC_PAGE_DOWN) {
            if (*active_bottom_count() > 0) {
                terminal_scroll_down();
            }
            return;
        }
        if (scancode == SC_ARROW_UP) {
            terminal_return_to_present();
            if (cursor_pos >= VGA_WIDTH) {
                cursor_pos -= VGA_WIDTH;
                render_input_line(input_len);
                return;
            }
            if (command_history_count > 0) {
                if (command_history_index < 0) {
                    size_t snapshot_len = input_buf ? strlen(input_buf) : 0u;
                    if (current_input_snapshot == NULL || current_input_snapshot_cap < snapshot_len + 1u) {
                        size_t new_cap = current_input_snapshot_cap ? current_input_snapshot_cap : 256u;
                        if (snapshot_len >= SIZE_MAX) return;
                        while (new_cap < snapshot_len + 1u) {
                            if (new_cap > SIZE_MAX / 2u) {
                                new_cap = snapshot_len + 1u;
                                break;
                            }
                            new_cap *= 2u;
                        }
                        char *new_snapshot = kmalloc(new_cap);
                        if (new_snapshot == NULL) {
                            return;
                        }
                        kfree(current_input_snapshot);
                        current_input_snapshot = new_snapshot;
                        current_input_snapshot_cap = new_cap;
                    }
                    if (input_buf != NULL) {
                        strcpy(current_input_snapshot, input_buf);
                    } else {
                        current_input_snapshot[0] = '\0';
                    }
                    command_history_index = command_history_count - 1;
                } else if (command_history_index > 0) {
                    command_history_index--;
                }

                apply_history_position();
            }
            return;
        }
        if (scancode == SC_ARROW_DOWN) {
            terminal_return_to_present();
            if (cursor_pos + VGA_WIDTH <= input_len) {
                cursor_pos += VGA_WIDTH;
                render_input_line(input_len);
                return;
            }
            if (command_history_index >= 0) {
                if (command_history_index < command_history_count - 1) {
                    command_history_index++;
                    apply_history_position();
                } else {
                    command_history_index = -1;
                    restore_snapshot_input();
                    if (current_input_snapshot != NULL) {
                        current_input_snapshot[0] = '\0';
                    }
                }
            }
            return;
        }
        if (scancode == SC_ARROW_LEFT) {
            terminal_return_to_present();
            if (cursor_pos > 0) {
                size_t step = 1;
                while (cursor_pos >= step + 1u &&
                       ((unsigned char)input_buf[cursor_pos - step] & 0xC0) == 0x80) {
                    step++;
                }
                cursor_pos -= step;
                render_input_line(input_len);
            }
            return;
        }
        if (scancode == SC_ARROW_RIGHT) {
            terminal_return_to_present();
            if (cursor_pos < input_len) {
                size_t step = 1;
                while (cursor_pos + step < input_len &&
                       ((unsigned char)input_buf[cursor_pos + step] & 0xC0) == 0x80) {
                    step++;
                }
                cursor_pos += step;
                render_input_line(input_len);
            }
            return;
        }
        if (scancode == SC_HOME) {
            terminal_return_to_present();
            cursor_pos = 0;
            render_input_line(input_len);
            return;
        }
        if (scancode == SC_END) {
            terminal_return_to_present();
            cursor_pos = input_len;
            render_input_line(input_len);
            return;
        }
        if (scancode == SC_DELETE) {
            terminal_return_to_present();
            if (cursor_pos < input_len) {
                size_t del_bytes = 1;
                while (cursor_pos + del_bytes < input_len &&
                       ((unsigned char)input_buf[cursor_pos + del_bytes] & 0xC0) == 0x80) {
                    del_bytes++;
                }
                size_t old_len = input_len;
                memmove(&input_buf[cursor_pos], &input_buf[cursor_pos + del_bytes], input_len - (cursor_pos + del_bytes) + 1);
                input_len -= del_bytes;
                input_buf[input_len] = '\0';
                render_input_line(old_len);
            }
            return;
        }
    }

    if (!is_break_code) {
        const char *out_str = keyboard_get_key_string(scancode);
        if (out_str != NULL && out_str[0] != '\0') {
            terminal_return_to_present();
            
            if (out_str[0] == '\n' || out_str[0] == '\r') {
                terminal_suppress_external_hook = true;
                size_t vis_end = terminal_visual_offset(input_len);
                uint16_t cur_end = input_start_cursor + (uint16_t)vis_end;
                if (cur_end >= VGA_WIDTH * VGA_HEIGHT) {
                    cur_end = VGA_WIDTH * VGA_HEIGHT - 1;
                }
                vga_set_cursor(cur_end);
                vga_hide_cursor();
                putchar('\n');

                if (input_buf != NULL) {
                    input_buf[input_len] = '\0';
                }

                if (input_len > 0 && input_buf != NULL) {
                    push_command_history(input_buf);
                    keyboard_flush_hardware();
                    keyboard_flush_queue();
                    keyboard_flush_app_queue();
                    keyboard_clear_key_state();
                    int exec = try_execute_command(input_buf);
                    if (exec == 0) {
                        printf("Command not found: %s\n", input_buf);
                    } else if (exec < 0) {
                        if (process_get_exit_code() != 126) {
                            printf("Execution failed (error %d): %s\n", exec, input_buf);
                        }
                    } else if (exec != 1000) {
                        if (terminal_show_return_value) {
                            process_print_last_return_value();
                        }
                    }
                }

                input_len = 0;
                cursor_pos = 0;
                if (input_buf != NULL) {
                    input_buf[0] = '\0';
                }
                if (current_input_snapshot != NULL) {
                    current_input_snapshot[0] = '\0';
                }
                command_history_index = -1;
                prompt_shown = false;
                terminal_suppress_external_hook = false;
                /* Skip prompt if the command switched to graphics mode */
                if (!wm_session_active()) {
                    print_prompt();
                }
            }
            /* UTF-8 aware backspace */
            else if (out_str[0] == '\b' || out_str[0] == 127) {
                if (cursor_pos > 0 && input_buf != NULL) {
                    size_t del_bytes = 1;
                    while (cursor_pos >= del_bytes + 1u &&
                           ((unsigned char)input_buf[cursor_pos - del_bytes] & 0xC0) == 0x80) {
                        del_bytes++;
                    }
                    size_t old_len = input_len;
                    memmove(&input_buf[cursor_pos - del_bytes], &input_buf[cursor_pos], input_len - cursor_pos + 1);
                    cursor_pos -= del_bytes;
                    input_len -= del_bytes;
                    input_buf[input_len] = '\0';
                    render_input_line(old_len);
                }
            }
            else if (out_str[0] == '\t') {
                ensure_input_buffer(input_len + 1u);
                if (input_buf != NULL) {
                    size_t old_len = input_len;
                    memmove(&input_buf[cursor_pos + 1], &input_buf[cursor_pos], input_len - cursor_pos + 1);
                    input_buf[cursor_pos] = '\t';
                    cursor_pos++;
                    input_len++;
                    input_buf[input_len] = '\0';
                    render_input_line(old_len);
                }
            }
            else {
                size_t slen = strlen(out_str);
                ensure_input_buffer(input_len + slen + 1u);
                if (input_buf != NULL) {
                    size_t old_len = input_len;
                    memmove(&input_buf[cursor_pos + slen], &input_buf[cursor_pos], input_len - cursor_pos + 1);
                    memcpy(&input_buf[cursor_pos], out_str, slen);
                    cursor_pos += slen;
                    input_len += slen;
                    input_buf[input_len] = '\0';
                    render_input_line(old_len);
                }
            }
        }
    }
}

void terminal_console(void){
    /* Poll serial even when WM is active */
    terminal_poll_serial_commands();

    if (terminal_input_locked || system_is_input_state() || system_get_state() == SYSTEM_STATE_PROCESS_RUNNING) {
        return;
    }

    if (process_get_current() == NULL &&
        system_get_state() != SYSTEM_STATE_TERMINAL_IDLE &&
        system_get_state() != SYSTEM_STATE_BOOT) {
        system_set_state(SYSTEM_STATE_TERMINAL_IDLE);
    }

    /* Run WM compositor before text-mode ticks so cursor blink or language bar
       updates do not touch VGA memory or CRTC registers in Mode 13h. */
    if (wm_session_active()) {
        wm_compositor_tick();
        return;
    }

    terminal_language_bar_tick();
    kmod_dispatch_tick();
    driver_dispatch_tick();

    if (!prompt_shown) print_prompt();
    terminal_apply_pending_input();

    while (!wm_session_active() &&
           !terminal_input_locked &&
           !system_is_input_state() &&
           system_get_state() != SYSTEM_STATE_PROCESS_RUNNING) {
        uint8_t scancode = keyboard_get_scancode();
        if (scancode == 0x00) {
            break;
        }
        terminal_handle_scancode(scancode);
    }
}

void terminal_auto_scroll(void) {
    vga_cursor_erase();
    volatile uint16_t *vga = VGA_MEMORY;

    vga_cursor_erase();

    if (prompt_shown) {
        prompt_start_cursor -= VGA_WIDTH;
        input_start_cursor -= VGA_WIDTH;
    }

    uint16_t top = terminal_top_row();
    uint16_t rows = terminal_rows();

    if (rows <= 1) {
        return;
    }

    save_top_line(top);
    *active_bottom_count() = 0;

    static uint16_t *s_scroll_buf = NULL;
    static size_t s_scroll_cap = 0u;
    uint16_t width = VGA_WIDTH;
    size_t copy_cells = (size_t)(rows - 1u) * (size_t)width;
    size_t total_cells = (size_t)rows * (size_t)width;

    if (total_cells > s_scroll_cap) {
        uint16_t *nbuf = (uint16_t *)kmalloc(total_cells * sizeof(uint16_t));
        if (nbuf) {
            if (s_scroll_buf) kfree(s_scroll_buf);
            s_scroll_buf = nbuf;
            s_scroll_cap = total_cells;
        }
    }

    uint16_t blank = vga_entry(' ', VGA_COLOR_LIGHT_GREY, VGA_COLOR_BLACK);

    if (s_scroll_buf && s_scroll_cap >= total_cells) {
        uint32_t src_base = (uint32_t)(top + 1u) * (uint32_t)width;
        const volatile uint32_t *src32 = (const volatile uint32_t *)(uintptr_t)&vga[src_base];
        uint32_t *dst32 = (uint32_t *)(uintptr_t)s_scroll_buf;
        size_t dwords = copy_cells / 2u;
        for (size_t i = 0u; i < dwords; i++) {
            dst32[i] = src32[i];
        }
        if (copy_cells & 1u) {
            s_scroll_buf[copy_cells - 1u] = vga[src_base + copy_cells - 1u];
        }
        for (size_t i = 0u; i < copy_cells; i++) {
            if ((s_scroll_buf[i] & 0xFFu) == VGA_CURSOR_GLYPH_SLOT) {
                s_scroll_buf[i] = (uint16_t)((s_scroll_buf[i] & 0xFF00u) | ' ');
            }
        }
        for (size_t i = copy_cells; i < total_cells; i++) {
            s_scroll_buf[i] = blank;
        }
        uint32_t dst_base = (uint32_t)top * (uint32_t)width;
        volatile uint32_t *vga32 = (volatile uint32_t *)(uintptr_t)&vga[dst_base];
        size_t total_dwords = total_cells / 2u;
        for (size_t i = 0u; i < total_dwords; i++) {
            vga32[i] = dst32[i];
        }
        if (total_cells & 1u) {
            vga[dst_base + total_cells - 1u] = s_scroll_buf[total_cells - 1u];
        }
    } else {
        for (uint16_t r = 0; r < rows - 1; r++) {
            uint16_t src_offset = (top + r + 1) * width;
            uint16_t dst_offset = (top + r) * width;

            for (uint16_t c = 0; c < width; c++) {
                uint16_t val = vga[src_offset + c];
                if ((val & 0xFF) == VGA_CURSOR_GLYPH_SLOT) {
                    val = ((val >> 8) << 8) | ' ';
                }
                vga[dst_offset + c] = val;
            }
        }

        uint16_t bottom_offset = (top + rows - 1) * width;
        for (uint16_t c = 0; c < width; c++) {
            vga[bottom_offset + c] = blank;
        }
    }

    if (process_is_batch_active() && process_get_separate_windows()) {
        process_t *fg = process_get_displayed_foreground();
        if (!fg) fg = process_get_foreground();
        if (fg && fg->text_vram_backup) {
            memcpy(fg->text_vram_backup, (const void *)vga, (size_t)VGA_WIDTH * (size_t)VGA_HEIGHT * sizeof(uint16_t));
        }
    }
}