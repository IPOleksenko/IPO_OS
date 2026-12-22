#include <driver/input/mouse.h>
#include <driver/input/keyboard.h>
#include <ioport.h>
#include <stdio.h>
#include <string.h>
#include <memory/kmalloc.h>
#include <kernel/driver.h>
#include <kernel/process.h>
#include <kernel/irq.h>
#include <kernel/smp.h>
#include <system/timer.h>
#include <wm.h>
#include <vga.h>
#include <vga_gfx.h>

static spinlock_t s_mouse_lock = {0};
static bool s_mouse_irq_registered = false;

static void mouse_irq12_handler(uint8_t irq, void *ctx) {
    (void)irq;
    (void)ctx;
    keyboard_capture_ps2_hw();
}

#define KBD_DATA_PORT    0x60
#define KBD_STATUS_PORT  0x64
#define KBD_CMD_PORT     0x64

#define KBD_STATUS_OBF   0x01  /* Output Buffer Full */
#define KBD_STATUS_IBF   0x02  /* Input Buffer Full */
#define KBD_STATUS_AUX   0x20  /* Auxiliary (Mouse) data in 0x60 */

static mouse_state_t current_mouse_state = {
    .x = 0,
    .y = 0,
    .col = 0,
    .row = 0,
    .dx = 0,
    .dy = 0,
    .dz = 0,
    .scroll_pos = 0,
    .max_x = 0,
    .max_y = 0,
    .left_button = false,
    .right_button = false,
    .middle_button = false,
    .has_wheel = false,
    .buttons = 0,
    .event_count = 0
};

static int64_t cumulative_motion_x;
static int64_t cumulative_motion_y;
static uint8_t mouse_cycle = 0;
static uint8_t *mouse_packet = NULL;
static size_t mouse_packet_cap = 0;
static uint8_t mouse_packet_size = 3;
static uint8_t mouse_device_id = 0;
static bool mouse_has_wheel = false;
static bool mouse_initialized = false;

static bool mouse_packet_ensure_capacity(size_t needed) {
    if (needed <= mouse_packet_cap && mouse_packet != NULL) return true;
    size_t new_cap = (mouse_packet_cap == 0u) ? 8u : mouse_packet_cap;
    while (new_cap < needed) {
        size_t doubled = 0u;
        if (!ipo_size_mul_ok(new_cap, 2u, &doubled) || doubled <= new_cap) {
            new_cap = needed;
            break;
        }
        new_cap = doubled;
    }
    uint8_t *new_buf = (uint8_t *)krealloc(mouse_packet, new_cap);
    if (!new_buf) return false;
    mouse_packet = new_buf;
    mouse_packet_cap = new_cap;
    return true;
}

static inline void mouse_poll_if_unmanaged(void) {
    if (!wm_session_active()) {
        mouse_poll();
    }
}

static inline int32_t mouse_sign_extend_z4(uint8_t raw) {
    int8_t z4 = (int8_t)(raw & 0x0Fu);
    if (z4 & 0x08) {
        z4 |= (int8_t)0xF0;
    }
    return (int32_t)z4;
}

static bool mouse_wait_write(void) {
    uint32_t t0 = timer_millis();
    while (timer_elapsed_ms(t0) < 50u) {
        uint8_t st = inb(KBD_STATUS_PORT);
        if (st == 0xFFu) return false;
        if ((st & KBD_STATUS_IBF) == 0u) return true;
        io_wait();
    }
    return false;
}

static bool mouse_wait_read_ex(bool expect_aux, uint8_t *out_byte) {
    uint32_t t0 = timer_millis();
    while (timer_elapsed_ms(t0) < 50u) {
        uint8_t st = inb(KBD_STATUS_PORT);
        if (st == 0xFFu) return false;
        if (st & KBD_STATUS_OBF) {
            uint8_t data = inb(KBD_DATA_PORT);
            if (!expect_aux) {
                if (out_byte) *out_byte = data;
                return true;
            }
            if (st & 0x20u) {
                if (out_byte) *out_byte = data;
                return true;
            }
            /* Preserve keyboard bytes rather than discarding them during mouse init */
            if (data != 0x00u) keyboard_inject_hw_byte(data);
        }
        io_wait();
    }
    return false;
}

static bool mouse_read_ok(uint8_t *out_byte) {
    return mouse_wait_read_ex(true, out_byte);
}

static bool mouse_write(uint8_t byte) {
    if (!mouse_wait_write()) return false;
    outb(KBD_CMD_PORT, 0xD4); /* Route to auxiliary PS/2 port */
    if (!mouse_wait_write()) return false;
    outb(KBD_DATA_PORT, byte);
    return true;
}

static bool mouse_cmd_ack(uint8_t byte) {
    uint8_t ack = 0u;
    if (!mouse_write(byte)) return false;
    if (!mouse_read_ok(&ack)) return false;
    return (ack == 0xFAu);
}

static void mouse_flush(void) {
    for (int i = 0; i < 64; i++) {
        uint8_t st = inb(KBD_STATUS_PORT);
        if (st != 0xFFu && (st & KBD_STATUS_OBF)) {
            uint8_t b = inb(KBD_DATA_PORT);
            if ((st & 0x20u) == 0u && b != 0x00u) {
                keyboard_inject_hw_byte(b);
            }
            io_wait();
        } else {
            break;
        }
    }
}

static uint32_t s_latched_press_mask = 0u;
static int32_t  s_latched_press_x[5] = {0, 0, 0, 0, 0};
static int32_t  s_latched_press_y[5] = {0, 0, 0, 0, 0};

void mouse_init(void) {
    if (mouse_initialized) return;

    printf("[mouse] Initializing PS/2 mouse...\n");
    if (inb(KBD_STATUS_PORT) == 0xFFu) {
        printf("[mouse] No 8042 PS/2 controller detected; skipping PS/2 mouse init.\n");
        mouse_initialized = true;
        mouse_set_bounds_from_display();
        return;
    }

    mouse_flush();

    /* Enable auxiliary PS/2 port */
    if (!mouse_wait_write()) {
        mouse_initialized = true;
        mouse_set_bounds_from_display();
        return;
    }
    outb(KBD_CMD_PORT, 0xA8);

    /* Read controller config byte (comes from 8042 controller, NOT AUX bit 0x20!) */
    (void)mouse_wait_write();
    outb(KBD_CMD_PORT, 0x20);
    uint8_t status = 0u;
    (void)mouse_wait_read_ex(false, &status);

    /* Polled mode: mask IRQ12 (bit 1), preserve keyboard IRQ1/translation, enable mouse clock (clear bit 5) */
    status &= ~0x02;
    status &= ~0x20;
    status |= 0x01; /* ensure keyboard IRQ1 stays enabled */
    (void)mouse_wait_write();
    outb(KBD_CMD_PORT, 0x60);
    (void)mouse_wait_write();
    outb(KBD_DATA_PORT, status);

    /* Reset defaults (0xF6); abort probe early if no PS/2 mouse responds with ACK */
    bool ack_f6 = mouse_cmd_ack(0xF6);
    uint8_t dev_id = 0u;
    if (ack_f6) {
        /* Magic sample-rate sequence (200, 100, 80) to unlock IntelliMouse wheel ID 0x03/0x04 */
        if (mouse_cmd_ack(0xF3) && mouse_cmd_ack(200) &&
            mouse_cmd_ack(0xF3) && mouse_cmd_ack(100) &&
            mouse_cmd_ack(0xF3) && mouse_cmd_ack(80)) {
            if (mouse_cmd_ack(0xF2)) {
                (void)mouse_read_ok(&dev_id);
            }
        }
        /* Try IntelliMouse Explorer sequence (200, 200, 80) for buttons 4/5 if ID == 0x03 */
        if (dev_id == 0x03u) {
            if (mouse_cmd_ack(0xF3) && mouse_cmd_ack(200) &&
                mouse_cmd_ack(0xF3) && mouse_cmd_ack(200) &&
                mouse_cmd_ack(0xF3) && mouse_cmd_ack(80) &&
                mouse_cmd_ack(0xF2)) {
                (void)mouse_read_ok(&dev_id);
            }
        }
    }
    printf("[mouse] PS/2 Device ID: 0x%x\n", dev_id);
    mouse_device_id = dev_id;

    if (dev_id == 0x03 || dev_id == 0x04) {
        mouse_packet_size = 4;
        mouse_has_wheel = true;
        current_mouse_state.has_wheel = true;
        current_mouse_state.dev_id = dev_id;
        current_mouse_state.packet_size = 4;
        printf("[mouse] PS/2 extended protocol enabled (wheel, 4-byte packets, ID=0x%02x)\n",
               (unsigned int)dev_id);
    } else {
        mouse_packet_size = 3;
        mouse_has_wheel = false;
        current_mouse_state.has_wheel = false;
        current_mouse_state.dev_id = dev_id;
        current_mouse_state.packet_size = 3;
        printf("[mouse] Standard PS/2 mouse (3-byte packets, ID=0x%x)\n", dev_id);
    }

    if (ack_f6) {
        /* Set resolution (0xE8, level 3 = 8 counts/mm) */
        if (mouse_cmd_ack(0xE8)) (void)mouse_cmd_ack(0x03);
        /* Enable reporting (0xF4) */
        uint8_t ack_enable = 0u;
        if (mouse_write(0xF4)) (void)mouse_read_ok(&ack_enable);
        printf("[mouse] Data reporting enabled (ACK=0x%x)\n", ack_enable);
    }

    /* Drain stale bytes before starting packet framing */
    mouse_flush();

    (void)mouse_packet_ensure_capacity(16u);
    if (!current_mouse_state.raw_packet || current_mouse_state.raw_packet_len < 16u) {
        uint8_t *rb = (uint8_t *)krealloc(current_mouse_state.raw_packet, 16u);
        if (rb) {
            current_mouse_state.raw_packet = rb;
            current_mouse_state.raw_packet_len = 16u;
        }
    }

    mouse_cycle = 0;
    mouse_initialized = true;
    mouse_set_bounds_from_display();

    /* Enable PS/2 auxiliary IRQ12 after command-ACK handshake completes */
    if (ack_f6 && mouse_wait_write()) {
        outb(KBD_CMD_PORT, 0x20);
        if (mouse_wait_read_ex(false, &status)) {
            status |= 0x03; /* IRQ12 (bit 1) + keyboard IRQ1 (bit 0) */
            status &= ~0x20;
            if (mouse_wait_write()) {
                outb(KBD_CMD_PORT, 0x60);
                if (mouse_wait_write()) outb(KBD_DATA_PORT, status);
            }
        }
        if (!s_mouse_irq_registered) {
            if (irq_register_handler(12u, mouse_irq12_handler, NULL, 0u) != 0u) {
                s_mouse_irq_registered = true;
                irq_enable(12u);
            }
        }
    }
    printf("[mouse] PS/2 mouse initialization complete.\n");
}

static void mouse_clamp_and_update_cells(void) {
    if (current_mouse_state.max_x <= 0) current_mouse_state.max_x = VGA_GFX_WIDTH;
    if (current_mouse_state.max_y <= 0) current_mouse_state.max_y = VGA_GFX_HEIGHT;
    if (current_mouse_state.x < 0) current_mouse_state.x = 0;
    if (current_mouse_state.x >= current_mouse_state.max_x) current_mouse_state.x = current_mouse_state.max_x - 1;
    if (current_mouse_state.y < 0) current_mouse_state.y = 0;
    if (current_mouse_state.y >= current_mouse_state.max_y) current_mouse_state.y = current_mouse_state.max_y - 1;

    int32_t vga_w = (int32_t)VGA_WIDTH;
    int32_t vga_h = (int32_t)VGA_HEIGHT;
    if (vga_w <= 0) vga_w = 1;
    if (vga_h <= 0) vga_h = 1;
    current_mouse_state.col = (current_mouse_state.x * vga_w) / current_mouse_state.max_x;
    current_mouse_state.row = (current_mouse_state.y * vga_h) / current_mouse_state.max_y;
    if (current_mouse_state.col < 0) current_mouse_state.col = 0;
    if (current_mouse_state.col >= vga_w) current_mouse_state.col = vga_w - 1;
    if (current_mouse_state.row < 0) current_mouse_state.row = 0;
    if (current_mouse_state.row >= vga_h) current_mouse_state.row = vga_h - 1;
}

static void mouse_process_packet(void) {
    uint8_t flags = mouse_packet[0];
    if (flags & 0xC0) {
        return;
    }

    int32_t dx = (int32_t)mouse_packet[1];
    if (flags & 0x10) {
        dx -= 256;
    }

    int32_t raw_dy = (int32_t)mouse_packet[2];
    if (flags & 0x20) {
        raw_dy -= 256;
    }

    /* PS/2 Y increases upward, screen Y increases downward. */
    int32_t dy = -raw_dy;

    int32_t dz = 0;
    if (mouse_packet_size >= 4 && mouse_has_wheel) {
        if (mouse_device_id != 0x04) {
            dz = (int32_t)(int8_t)mouse_packet[3];
        } else {
            dz = mouse_sign_extend_z4(mouse_packet[3]);
        }
        /* Flip wheel sign so positive scrolls up */
        dz = -dz;
    }

    current_mouse_state.dx = dx;
    current_mouse_state.dy = dy;
    cumulative_motion_x += dx;
    cumulative_motion_y += dy;
    current_mouse_state.dz = dz;
    current_mouse_state.scroll_pos += dz;

    current_mouse_state.x += dx;
    current_mouse_state.y += dy;

    mouse_clamp_and_update_cells();

    uint32_t prev_buttons = current_mouse_state.buttons;
    uint32_t new_buttons = (uint32_t)(flags & 0x07u);
    if (mouse_packet_size >= 4 && mouse_device_id == 0x04u) {
        if (mouse_packet[3] & 0x10u) new_buttons |= (1u << 3);
        if (mouse_packet[3] & 0x20u) new_buttons |= (1u << 4);
    }
    current_mouse_state.left_button = (new_buttons & 0x01u) != 0u;
    current_mouse_state.right_button = (new_buttons & 0x02u) != 0u;
    current_mouse_state.middle_button = (new_buttons & 0x04u) != 0u;
    current_mouse_state.buttons = new_buttons;
    current_mouse_state.has_wheel = mouse_has_wheel;
    current_mouse_state.dev_id = mouse_device_id;
    current_mouse_state.packet_size = mouse_packet_size;
    /* Never call krealloc under spin_lock_irqsave; reuse pre-allocated raw_packet buffer */
    if (current_mouse_state.raw_packet && mouse_packet &&
        current_mouse_state.raw_packet_len >= mouse_packet_size) {
        memcpy(current_mouse_state.raw_packet, mouse_packet, mouse_packet_size);
    }
    current_mouse_state.event_count++;
    {
        uint32_t rising = new_buttons & ~prev_buttons;
        for (int i = 0; i < 5; i++) {
            uint32_t bit = (1u << i);
            if (rising & bit) {
                s_latched_press_mask |= bit;
                s_latched_press_x[i] = current_mouse_state.x;
                s_latched_press_y[i] = current_mouse_state.y;
            }
        }
    }
}

void mouse_handle_byte(uint8_t data) {
    ipo_reg_t flags = spin_lock_irqsave(&s_mouse_lock);
    if (!mouse_packet || (size_t)mouse_cycle >= mouse_packet_cap) {
        spin_unlock_irqrestore(&s_mouse_lock, flags);
        return;
    }

    if (mouse_cycle == 0) {
        /* Byte 0 sync check: bit 3 must be set and overflow bits (6..7) clear */
        if ((data & 0x08) == 0 || (data & 0xC0) != 0) {
            spin_unlock_irqrestore(&s_mouse_lock, flags);
            return;
        }
        mouse_packet[0] = data;
        mouse_cycle = 1;
    } else if (mouse_cycle == 1) {
        mouse_packet[1] = data;
        mouse_cycle = 2;
    } else if (mouse_cycle == 2) {
        mouse_packet[2] = data;
        if (mouse_packet_size == 3) {
            mouse_cycle = 0;
            mouse_process_packet();
        } else {
            mouse_cycle = 3;
        }
    } else if (mouse_cycle == 3) {
        mouse_packet[3] = data;
        mouse_cycle = 0;
        mouse_process_packet();
    }
    spin_unlock_irqrestore(&s_mouse_lock, flags);
}

void mouse_poll(void) {
    keyboard_poll();
}

void mouse_get_state(mouse_state_t *out_state) {
    if (!out_state) return;
    mouse_poll_if_unmanaged();
    ipo_reg_t flags = spin_lock_irqsave(&s_mouse_lock);
    *out_state = current_mouse_state;
    spin_unlock_irqrestore(&s_mouse_lock, flags);
}

void mouse_get_cumulative_motion(int64_t *out_x, int64_t *out_y) {
    mouse_poll_if_unmanaged();
    ipo_reg_t flags = spin_lock_irqsave(&s_mouse_lock);
    if (out_x) *out_x = cumulative_motion_x;
    if (out_y) *out_y = cumulative_motion_y;
    spin_unlock_irqrestore(&s_mouse_lock, flags);
}

static void mouse_get_display_bounds(int *out_w, int *out_h) {
    int w = 0;
    int h = 0;
    if (process_wm_has_focus()) {
        wm_get_screen_bounds(&w, &h);
    } else if (vga_is_graphics_mode()) {
        vga_gfx_get_screen_bounds(&w, &h);
    } else {
        w = (int)VGA_TEXT_PIXEL_WIDTH;
        h = (int)VGA_TEXT_PIXEL_HEIGHT;
    }
    if (w <= 0) w = VGA_GFX_WIDTH;
    if (h <= 0) h = VGA_GFX_HEIGHT;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
}

void mouse_set_bounds(int32_t max_x, int32_t max_y) {
    if (max_x <= 0 || max_y <= 0) {
        int w = 0, h = 0;
        mouse_get_display_bounds(&w, &h);
        if (max_x <= 0) max_x = w;
        if (max_y <= 0) max_y = h;
    }

    ipo_reg_t flags = spin_lock_irqsave(&s_mouse_lock);
    int32_t old_max_x = current_mouse_state.max_x;
    int32_t old_max_y = current_mouse_state.max_y;

    current_mouse_state.max_x = max_x;
    current_mouse_state.max_y = max_y;

    if (old_max_x > 0 && old_max_y > 0) {
        current_mouse_state.x = (int32_t)(((int64_t)current_mouse_state.x * max_x) / old_max_x);
        current_mouse_state.y = (int32_t)(((int64_t)current_mouse_state.y * max_y) / old_max_y);
    } else {
        current_mouse_state.x = max_x / 2;
        current_mouse_state.y = max_y / 2;
    }

    mouse_clamp_and_update_cells();
    int32_t sx = current_mouse_state.x, sy = current_mouse_state.y;
    int32_t scol = current_mouse_state.col, srow = current_mouse_state.row;
    spin_unlock_irqrestore(&s_mouse_lock, flags);

    serial_printf("[mouse] bounds updated: %dx%d (pos: %d,%d, cell: %d,%d)\n",
                  (int)max_x, (int)max_y, (int)sx, (int)sy, (int)scol, (int)srow);
}

void mouse_set_bounds_from_display(void) {
    int w = 0;
    int h = 0;
    mouse_get_display_bounds(&w, &h);
    mouse_set_bounds(w, h);
}

void mouse_get_bounds(int32_t *out_x, int32_t *out_y) {
    ipo_reg_t flags = spin_lock_irqsave(&s_mouse_lock);
    if (out_x) *out_x = current_mouse_state.max_x;
    if (out_y) *out_y = current_mouse_state.max_y;
    spin_unlock_irqrestore(&s_mouse_lock, flags);
}

void mouse_get_position(int32_t *out_x, int32_t *out_y) {
    mouse_poll_if_unmanaged();
    ipo_reg_t flags = spin_lock_irqsave(&s_mouse_lock);
    if (out_x) *out_x = current_mouse_state.x;
    if (out_y) *out_y = current_mouse_state.y;
    spin_unlock_irqrestore(&s_mouse_lock, flags);
}

bool mouse_is_pressed(int button) {
    mouse_poll_if_unmanaged();
    ipo_reg_t flags = spin_lock_irqsave(&s_mouse_lock);
    bool down = false;
    if (button == MOUSE_BTN_LEFT) down = current_mouse_state.left_button;
    else if (button == MOUSE_BTN_RIGHT) down = current_mouse_state.right_button;
    else if (button == MOUSE_BTN_MIDDLE) down = current_mouse_state.middle_button;
    else down = (current_mouse_state.buttons & (uint32_t)button) != 0;
    spin_unlock_irqrestore(&s_mouse_lock, flags);
    return down;
}

bool mouse_is_in_region(int32_t x, int32_t y, int32_t w, int32_t h) {
    if (w <= 0 || h <= 0) return false;
    mouse_poll_if_unmanaged();
    int32_t mx = current_mouse_state.x;
    int32_t my = current_mouse_state.y;
    return (mx >= x && (mx - x) < w && my >= y && (my - y) < h);
}

bool mouse_is_clicked_in_region(int32_t x, int32_t y, int32_t w, int32_t h, int button) {
    return mouse_is_in_region(x, y, w, h) && mouse_is_pressed(button);
}

bool mouse_check_click(int32_t x, int32_t y, int32_t w, int32_t h) {
    return mouse_is_clicked_in_region(x, y, w, h, MOUSE_BTN_LEFT);
}

bool mouse_peek_latched_press(int button, int32_t *out_x, int32_t *out_y) {
    uint32_t bit = (uint32_t)button & 0x1Fu;
    if (bit == 0u) return false;
    ipo_reg_t flags = spin_lock_irqsave(&s_mouse_lock);
    bool hit = (s_latched_press_mask & bit) != 0u;
    if (hit) {
        for (int i = 0; i < 5; i++) {
            if ((bit & (1u << i)) && (s_latched_press_mask & (1u << i))) {
                if (out_x) *out_x = s_latched_press_x[i];
                if (out_y) *out_y = s_latched_press_y[i];
                break;
            }
        }
    }
    spin_unlock_irqrestore(&s_mouse_lock, flags);
    return hit;
}

bool mouse_consume_latched_press(int button, int32_t *out_x, int32_t *out_y) {
    uint32_t bit = (uint32_t)button & 0x1Fu;
    if (bit == 0u) return false;
    ipo_reg_t flags = spin_lock_irqsave(&s_mouse_lock);
    bool hit = (s_latched_press_mask & bit) != 0u;
    if (hit) {
        bool wrote = false;
        for (int i = 0; i < 5; i++) {
            uint32_t mask = (1u << i);
            if ((bit & mask) && (s_latched_press_mask & mask)) {
                if (!wrote) {
                    if (out_x) *out_x = s_latched_press_x[i];
                    if (out_y) *out_y = s_latched_press_y[i];
                    wrote = true;
                }
                s_latched_press_mask &= ~mask;
            }
        }
    }
    spin_unlock_irqrestore(&s_mouse_lock, flags);
    return hit;
}

void mouse_inject_event(int32_t dx_or_x, int32_t dy_or_y, int32_t dz,
                        uint32_t buttons_mask, bool is_absolute) {
    ipo_reg_t flags = spin_lock_irqsave(&s_mouse_lock);
    uint32_t prev_buttons = current_mouse_state.buttons;
    int32_t prev_x = current_mouse_state.x;
    int32_t prev_y = current_mouse_state.y;
    if (is_absolute) {
        current_mouse_state.x = dx_or_x;
        current_mouse_state.y = dy_or_y;
    } else {
        current_mouse_state.x += dx_or_x;
        current_mouse_state.y += dy_or_y;
    }
    mouse_clamp_and_update_cells();

    int32_t eff_dx = is_absolute ? (current_mouse_state.x - prev_x) : dx_or_x;
    int32_t eff_dy = is_absolute ? (current_mouse_state.y - prev_y) : dy_or_y;
    current_mouse_state.dx = eff_dx;
    current_mouse_state.dy = eff_dy;
    cumulative_motion_x += eff_dx;
    cumulative_motion_y += eff_dy;
    current_mouse_state.dz = dz;
    current_mouse_state.scroll_pos += dz;
    current_mouse_state.left_button = (buttons_mask & (uint32_t)MOUSE_BTN_LEFT) != 0u;
    current_mouse_state.right_button = (buttons_mask & (uint32_t)MOUSE_BTN_RIGHT) != 0u;
    current_mouse_state.middle_button = (buttons_mask & (uint32_t)MOUSE_BTN_MIDDLE) != 0u;
    current_mouse_state.buttons = buttons_mask;
    {
        uint32_t rising = buttons_mask & ~prev_buttons;
        for (int i = 0; i < 5; i++) {
            uint32_t bit = (1u << i);
            if (rising & bit) {
                s_latched_press_mask |= bit;
                s_latched_press_x[i] = current_mouse_state.x;
                s_latched_press_y[i] = current_mouse_state.y;
            }
        }
    }
    current_mouse_state.event_count++;
    spin_unlock_irqrestore(&s_mouse_lock, flags);
}
