#include <driver/input/keyboard.h>
#include <driver/input/mouse.h>
#include <driver/input/virtio_input.h>
#include <driver/usb/usb_xhci.h>
#include <vga.h>
#include <ioport.h>
#include <driver/input/keymap/keymap.h>
#include <kernel/process.h>
#include <system/state.h>
#include <wm.h>
#include <stdio.h>
#include <kernel/driver.h>
#include <kernel/kmod.h>
#include <kernel/input_ext.h>
#include <kernel/irq.h>
#include <kernel/smp.h>
#include <arch/cpu_regs.h>
#include <memory/kmalloc.h>
#include <system/timer.h>
#include <types.h>

#define KEYBOARD_QUEUE_INITIAL 32u

typedef struct {
    uint8_t status;
    uint8_t data;
} hw_ps2_sample_t;

static hw_ps2_sample_t *s_hw_ring = NULL;
static size_t s_hw_ring_cap = 0u;
static volatile size_t s_hw_head = 0u;
static volatile size_t s_hw_tail = 0u;
static volatile bool s_kbd_wakeup_pending = false;
static volatile bool s_kbd_ctrl_c_preempt = false;
static volatile bool s_irq_lctrl_down = false;
static volatile bool s_irq_rctrl_down = false;
static volatile uint8_t s_irq_ext_state = 0u;
static volatile bool s_phys_lctrl = false;
static volatile bool s_phys_rctrl = false;
static volatile bool s_phys_lshift = false;
static volatile bool s_phys_rshift = false;
static volatile bool s_phys_lalt = false;
static volatile bool s_phys_ralt = false;
static volatile uint8_t s_phys_ext_state = 0u;
static spinlock_t s_kbd_hw_lock = {0};
static spinlock_t s_kbd_poll_lock = {0};
static bool s_kbd_irq_registered = false;

static volatile bool s_kbd_decoder_reset_pending = false;
static spinlock_t s_kbd_queue_lock = {0};

struct keyboard_queue {
    uint8_t  *data;
    uint32_t  cap;
    uint32_t  head;
    uint32_t  tail;
};

static struct keyboard_queue shell_queue = { NULL, 0, 0, 0 };
static struct keyboard_queue app_queue   = { NULL, 0, 0, 0 };
static volatile bool keyboard_app_input_mode = false;

static void keyboard_queue_ensure_init(struct keyboard_queue *queue) {
    if (queue->data == NULL) {
        queue->data = (uint8_t *)kmalloc(KEYBOARD_QUEUE_INITIAL);
        if (queue->data) {
            queue->cap  = KEYBOARD_QUEUE_INITIAL;
            queue->head = 0;
            queue->tail = 0;
        }
    }
}

static uint32_t keyboard_queue_len(const struct keyboard_queue *queue) {
    if (queue->cap == 0) return 0u;
    return (queue->head - queue->tail + queue->cap) % queue->cap;
}

/* Pre-grow queue outside irqsave lock so kmalloc never nests under s_kbd_queue_lock */
static void keyboard_queue_reserve_outside_irq(struct keyboard_queue *queue, uint32_t add_bytes) {
    ipo_reg_t flags = spin_lock_irqsave(&s_kbd_queue_lock);
    uint32_t cap = queue->cap;
    uint32_t len = keyboard_queue_len(queue);
    bool need_grow = (queue->data == NULL || len + add_bytes + 1u >= cap);
    spin_unlock_irqrestore(&s_kbd_queue_lock, flags);
    if (!need_grow) return;

    uint32_t new_cap = (cap == 0u) ? KEYBOARD_QUEUE_INITIAL : cap;
    while (new_cap <= len + add_bytes + 1u && new_cap <= UINT32_MAX / 2u) {
        new_cap *= 2u;
    }
    uint8_t *new_data = (uint8_t *)kmalloc(new_cap);
    if (!new_data) return;

    flags = spin_lock_irqsave(&s_kbd_queue_lock);
    if (queue->cap < new_cap) {
        uint32_t cur_len = keyboard_queue_len(queue);
        if (cur_len < new_cap) {
            for (uint32_t i = 0; i < cur_len; i++) {
                new_data[i] = queue->data[(queue->tail + i) % queue->cap];
            }
            uint8_t *old = queue->data;
            queue->data = new_data;
            queue->tail = 0u;
            queue->head = cur_len;
            queue->cap  = new_cap;
            spin_unlock_irqrestore(&s_kbd_queue_lock, flags);
            if (old) kfree(old);
            return;
        }
    }
    spin_unlock_irqrestore(&s_kbd_queue_lock, flags);
    kfree(new_data);
}

static void keyboard_queue_push_locked(struct keyboard_queue *queue, uint8_t scancode) {
    if (scancode == 0x00u || queue->data == NULL || queue->cap == 0u) {
        return;
    }
    if ((queue->head + 1u) % queue->cap == queue->tail) {
        queue->tail = (queue->tail + 1u) % queue->cap;
    }
    queue->data[queue->head] = scancode;
    queue->head = (queue->head + 1u) % queue->cap;
}

static uint8_t keyboard_queue_pop(struct keyboard_queue *queue) {
    if (queue->data == NULL || queue->cap == 0 || queue->head == queue->tail) {
        return 0x00u;
    }

    uint8_t scancode = queue->data[queue->tail];
    queue->tail = (queue->tail + 1u) % queue->cap;
    return scancode;
}

static inline bool is_background_batch(void) {
    return process_is_batch_active() && !process_is_foreground();
}

static ipo_key_decoder_t s_kbd_decoder = {0};

static void kbd_track_irq_ctrl_byte(uint8_t data) {
    if (s_irq_ext_state == 0u) {
        if (data == 0xE0u) {
            s_irq_ext_state = 1u;
        } else if (data == 0xE1u) {
            s_irq_ext_state = 2u;
        } else if (data == 0x1Du) {
            s_irq_lctrl_down = true;
        } else if (data == 0x9Du) {
            s_irq_lctrl_down = false;
        }
    } else if (s_irq_ext_state == 1u) {
        if (data == 0x1Du) s_irq_rctrl_down = true;
        else if (data == 0x9Du) s_irq_rctrl_down = false;
        s_irq_ext_state = 0u;
    } else {
        s_irq_ext_state++;
        if (s_irq_ext_state >= 4u) s_irq_ext_state = 0u;
    }
}

static void kbd_track_phys_mods_byte(uint8_t data) {
    if (data == 0x00u) return;
    if (s_phys_ext_state == 0u) {
        if (data == 0xE0u) {
            s_phys_ext_state = 1u;
        } else if (data == 0xE1u) {
            s_phys_ext_state = 2u;
        } else if (data == 0x1Du) {
            s_phys_lctrl = true;
        } else if (data == 0x9Du) {
            s_phys_lctrl = false;
        } else if (data == 0x2Au) {
            s_phys_lshift = true;
        } else if (data == 0xAAu) {
            s_phys_lshift = false;
        } else if (data == 0x36u) {
            s_phys_rshift = true;
        } else if (data == 0xB6u) {
            s_phys_rshift = false;
        } else if (data == 0x38u) {
            s_phys_lalt = true;
        } else if (data == 0xB8u) {
            s_phys_lalt = false;
        }
    } else if (s_phys_ext_state == 1u) {
        if (data == 0x1Du)      s_phys_rctrl = true;
        else if (data == 0x9Du) s_phys_rctrl = false;
        else if (data == 0x38u) s_phys_ralt = true;
        else if (data == 0xB8u) s_phys_ralt = false;
        s_phys_ext_state = 0u;
    } else {
        s_phys_ext_state++;
        if (s_phys_ext_state >= 4u) s_phys_ext_state = 0u;
    }
}

static void kbd_flush_hw_internal(void) {
    ipo_reg_t flags = spin_lock_irqsave(&s_kbd_hw_lock);
    if (s_hw_ring && s_hw_ring_cap > 0u) {
        while (s_hw_tail != s_hw_head) {
            hw_ps2_sample_t smp = s_hw_ring[s_hw_tail];
            s_hw_tail = (s_hw_tail + 1u) % s_hw_ring_cap;
            if ((smp.status & 0x20u) == 0u && smp.data != 0x00u) {
                kbd_track_irq_ctrl_byte(smp.data);
                kbd_track_phys_mods_byte(smp.data);
            }
        }
    }
    s_hw_head = 0u;
    s_hw_tail = 0u;
    s_kbd_wakeup_pending = false;
    for (int guard = 0; guard < 64; guard++) {
        uint8_t status = inb(KBD_STATUS_PORT);
        if (status == 0xFFu || !(status & KBD_STATUS_OUTPUT_BUFFER)) break;
        uint8_t data = inb(KBD_DATA_PORT);
        if ((status & 0x20u) == 0u && data != 0x00u) {
            kbd_track_irq_ctrl_byte(data);
            kbd_track_phys_mods_byte(data);
        }
    }
    spin_unlock_irqrestore(&s_kbd_hw_lock, flags);
}

static inline void hw_ring_push_locked(uint8_t status, uint8_t data) {
    if (!s_hw_ring || s_hw_ring_cap == 0u) {
        return;
    }
    size_t next = (s_hw_head + 1u) % s_hw_ring_cap;
    if (next == s_hw_tail) {
        /* Avoid heap allocation in IRQ context: drop oldest buffered sample */
        s_hw_tail = (s_hw_tail + 1u) % s_hw_ring_cap;
    }
    s_hw_ring[s_hw_head].status = status;
    s_hw_ring[s_hw_head].data = data;
    s_hw_head = next;
    if ((status & 0x20u) == 0u && data != 0x00u) {
        s_kbd_wakeup_pending = true;
        if (s_irq_ext_state == 0u) {
            if (data == 0xE0u) {
                s_irq_ext_state = 1u;
            } else if (data == 0xE1u) {
                s_irq_ext_state = 2u;
            } else {
                if (data == 0x1Du) {
                    s_irq_lctrl_down = true;
                } else if (data == 0x9Du) {
                    s_irq_lctrl_down = false;
                } else if (data == 0x2Eu && (s_irq_lctrl_down || s_irq_rctrl_down)) {
                    process_t *fg = process_get_foreground();
                    bool app_wants_ctrl_c = (fg && (fg->hotkey_mode & IPO_HOTKEY_MODE_INCLUDE_CTRL_C) != 0u);
                    bool in_gfx = process_wm_has_focus() || vga_is_graphics_mode() ||
                                  (fg && (fg->is_wm_app || fg->wants_graphics));
                    if (!in_gfx && !app_wants_ctrl_c && (!process_is_batch_active() || fg != NULL)) {
                        system_request_interrupt();
                        __atomic_store_n(&s_kbd_ctrl_c_preempt, true, __ATOMIC_SEQ_CST);
                    }
                }
            }
        } else if (s_irq_ext_state == 1u) {
            if (data == 0x1Du) s_irq_rctrl_down = true;
            else if (data == 0x9Du) s_irq_rctrl_down = false;
            s_irq_ext_state = 0u;
        } else {
            s_irq_ext_state++;
            if (s_irq_ext_state >= 4u) s_irq_ext_state = 0u;
        }
    }
}

static void keyboard_capture_hw_locked(void) {
    for (int guard = 0; guard < 64; guard++) {
        uint8_t status = inb(KBD_STATUS_PORT);
        if (status == 0xFFu || (status & KBD_STATUS_OUTPUT_BUFFER) == 0u) {
            break;
        }
        uint8_t data = inb(KBD_DATA_PORT);
        hw_ring_push_locked(status, data);
    }
}

void keyboard_capture_ps2_hw(void) {
    ipo_reg_t flags = spin_lock_irqsave(&s_kbd_hw_lock);
    keyboard_capture_hw_locked();
    spin_unlock_irqrestore(&s_kbd_hw_lock, flags);
}

void keyboard_inject_hw_byte(uint8_t scancode) {
    if (scancode == 0x00u) return;
    ipo_reg_t flags = spin_lock_irqsave(&s_kbd_hw_lock);
    hw_ring_push_locked(KBD_STATUS_OUTPUT_BUFFER, scancode);
    spin_unlock_irqrestore(&s_kbd_hw_lock, flags);
}

void keyboard_inject_hw_pair(uint8_t prefix, uint8_t scancode) {
    if (prefix == 0x00u && scancode == 0x00u) return;
    ipo_reg_t flags = spin_lock_irqsave(&s_kbd_hw_lock);
    if (prefix != 0x00u) hw_ring_push_locked(KBD_STATUS_OUTPUT_BUFFER, prefix);
    if (scancode != 0x00u) hw_ring_push_locked(KBD_STATUS_OUTPUT_BUFFER, scancode);
    spin_unlock_irqrestore(&s_kbd_hw_lock, flags);
}

bool keyboard_consume_ctrl_c_preempt(void) {
    return __atomic_exchange_n(&s_kbd_ctrl_c_preempt, false, __ATOMIC_SEQ_CST);
}

static void keyboard_irq1_handler(uint8_t irq, void *ctx) {
    (void)irq;
    (void)ctx;
    keyboard_capture_ps2_hw();
}

static bool kbd_wait_ibf_clear(void) {
    uint32_t t0 = timer_millis();
    while (timer_elapsed_ms(t0) < 50u) {
        uint8_t st = inb(KBD_STATUS_PORT);
        if (st == 0xFFu) return false;
        if ((st & KBD_STATUS_INPUT_BUFFER) == 0u) return true;
        io_wait();
    }
    return false;
}

static bool kbd_wait_obf_full(uint8_t *out_byte) {
    uint32_t t0 = timer_millis();
    while (timer_elapsed_ms(t0) < 50u) {
        uint8_t st = inb(KBD_STATUS_PORT);
        if (st == 0xFFu) return false;
        if (st & KBD_STATUS_OUTPUT_BUFFER) {
            *out_byte = inb(KBD_DATA_PORT);
            return true;
        }
        io_wait();
    }
    return false;
}

void keyboard_init(void) {
    if (!s_hw_ring) {
        size_t init_cap = 1024u;
        s_hw_ring = (hw_ps2_sample_t *)kmalloc(init_cap * sizeof(hw_ps2_sample_t));
        if (s_hw_ring) {
            s_hw_ring_cap = init_cap;
        }
    }
    keyboard_queue_ensure_init(&shell_queue);
    keyboard_queue_ensure_init(&app_queue);

    ipo_reg_t flags = irq_save();
    s_hw_head = 0u;
    s_hw_tail = 0u;
    s_kbd_wakeup_pending = false;
    s_irq_lctrl_down = false;
    s_irq_rctrl_down = false;
    s_irq_ext_state = 0u;
    s_phys_lctrl = false;
    s_phys_rctrl = false;
    s_phys_lshift = false;
    s_phys_rshift = false;
    s_phys_lalt = false;
    s_phys_ralt = false;
    s_phys_ext_state = 0u;
    uint8_t st0 = inb(KBD_STATUS_PORT);
    if (st0 != 0xFFu) {
        for (int guard = 0; guard < 64; guard++) {
            uint8_t st = inb(KBD_STATUS_PORT);
            if (st == 0xFFu || !(st & KBD_STATUS_OUTPUT_BUFFER)) break;
            (void)inb(KBD_DATA_PORT);
            io_wait();
        }

        if (kbd_wait_ibf_clear()) {
            outb(KBD_CMD_PORT, 0x20u);
            uint8_t cfg = 0u;
            if (kbd_wait_obf_full(&cfg)) {
                cfg |= 0x01u;  /* Enable PS/2 keyboard IRQ1 on OBF */
                cfg &= ~0x10u; /* Enable keyboard clock */
                if (kbd_wait_ibf_clear()) {
                    outb(KBD_CMD_PORT, 0x60u);
                    if (kbd_wait_ibf_clear()) {
                        outb(KBD_DATA_PORT, cfg);
                        (void)kbd_wait_ibf_clear();
                    }
                }
            }
        }
    } else {
        serial_printf("[kbd] No 8042 PS/2 controller detected (port 0x64=0xFF).\n");
    }

    if (!s_kbd_irq_registered) {
        if (irq_register_handler(1u, keyboard_irq1_handler, NULL, 0u) != 0u) {
            s_kbd_irq_registered = true;
        }
    }
    if (s_kbd_irq_registered) {
        irq_enable(1u);
    }
    ipo_key_decoder_reset(&s_kbd_decoder);
    irq_restore(flags);
}

bool keyboard_has_pending_input(void) {
    ipo_reg_t flags = spin_lock_irqsave(&s_kbd_hw_lock);
    uint8_t st = inb(KBD_STATUS_PORT);
    bool hw_has = (s_hw_head != s_hw_tail) ||
                  (st != 0xFFu && (st & KBD_STATUS_OUTPUT_BUFFER) != 0u);
    spin_unlock_irqrestore(&s_kbd_hw_lock, flags);
    if (hw_has) return true;
    ipo_reg_t qflags = spin_lock_irqsave(&s_kbd_queue_lock);
    bool q_has = (app_queue.data != NULL && app_queue.head != app_queue.tail) ||
                 (shell_queue.data != NULL && shell_queue.head != shell_queue.tail);
    spin_unlock_irqrestore(&s_kbd_queue_lock, qflags);
    return q_has;
}

bool keyboard_consume_wakeup(void) {
    ipo_reg_t flags = spin_lock_irqsave(&s_kbd_hw_lock);
    bool w = s_kbd_wakeup_pending;
    s_kbd_wakeup_pending = false;
    spin_unlock_irqrestore(&s_kbd_hw_lock, flags);
    return w;
}

void keyboard_poll(void) {
    virtio_input_poll();
    usb_xhci_poll();
    if (!vga_is_graphics_mode()) {
        vga_cursor_blink_tick();
    }
    smp_preempt_disable();
    if (!spin_trylock(&s_kbd_poll_lock)) {
        smp_preempt_enable();
        keyboard_capture_ps2_hw();
        return;
    }
    if (__atomic_exchange_n(&s_kbd_decoder_reset_pending, false, __ATOMIC_ACQ_REL)) {
        ipo_key_decoder_reset(&s_kbd_decoder);
    }
    ipo_key_event_t kev = {0};
    int pending_ws_step = 0;

    for (;;) {
        hw_ps2_sample_t smp = {0, 0};
        bool have_smp = false;
        ipo_reg_t flags = spin_lock_irqsave(&s_kbd_hw_lock);
        keyboard_capture_hw_locked();
        if (s_hw_ring && s_hw_ring_cap > 0u && s_hw_tail != s_hw_head) {
            smp = s_hw_ring[s_hw_tail];
            s_hw_tail = (s_hw_tail + 1u) % s_hw_ring_cap;
            have_smp = true;
        }
        spin_unlock_irqrestore(&s_kbd_hw_lock, flags);
        if (!have_smp) {
            break;
        }

        {
            uint8_t status = smp.status;
            uint8_t data = smp.data;

            if (status & 0x20u) {
                /* Mouse byte; 0x00 is a valid delta. */
                if (!ipo_ps2_dispatch_byte(true, data)) {
                    mouse_handle_byte(data);
                }
            } else {
                kbd_track_phys_mods_byte(data);
                if (ipo_ps2_dispatch_byte(false, data)) {
                    continue;
                }
                if (data == 0x00u) continue;
                uint8_t scancode = data;
                if (!vga_is_graphics_mode()) {
                    vga_cursor_reset_blink();
                }
                update_hot_key_state(scancode);

                if (!ipo_key_decoder_feed(&s_kbd_decoder, scancode, &kev)) {
                    continue;
                }

                bool is_break = (kev.flags & IPO_KEY_FLAG_BREAK) != 0;
                bool is_e0 = (kev.flags & IPO_KEY_FLAG_EXT_E0) != 0;
                bool is_e1 = (kev.flags & IPO_KEY_FLAG_EXT_E1) != 0;
                uint8_t sc_low = (uint8_t)(kev.keycode & 0x7Fu);

                process_t *cur_fg = process_get_foreground();
                bool wm_focused = process_wm_has_focus();
                bool app_hotkey_override = process_hotkey_os_suppressed(
                    IPO_HOTKEY_MODE_DISABLE_OS | IPO_HOTKEY_MODE_OVERRIDE_APP);
                bool app_suppress_ctrl_c = process_hotkey_os_suppressed(
                    IPO_HOTKEY_MODE_INCLUDE_CTRL_C);

                if (!app_hotkey_override) {
                    if (kmod_dispatch_key(sc_low, is_break) || driver_dispatch_key(sc_low, is_break)) {
                        continue;
                    }

                    if (!wm_focused) {
                        bool consumed = false;
                        uint32_t fg_pid = cur_fg ? cur_fg->pid : 0u;
                        (void)ipo_input_process_key_event(&kev, 0u, fg_pid, false, &consumed);
                        if (consumed) {
                            continue;
                        }
                    }
                } else if (!wm_focused) {
                    /* Even when OS hotkeys are overridden, keep input_ext key state updated for app subscribers */
                    bool dummy_consumed = false;
                    uint32_t fg_pid = cur_fg ? cur_fg->pid : 0u;
                    (void)ipo_input_process_key_event(&kev, 0u, fg_pid, false, &dummy_consumed);
                }

                /* Keep hotkey polling non-blocking; avoid UART logging in key hot path. */

                bool gfx_active_and_focused = wm_focused || vga_is_graphics_mode() ||
                                              (cur_fg && ((cur_fg->is_wm_app && wm_session_active() && cur_fg->wants_graphics) ||
                                                          (!cur_fg->is_wm_app && cur_fg->wants_graphics)));
                if (gfx_active_and_focused && process_is_batch_active()) {
                    if (process_get_separate_windows()) {
                        if (cur_fg && !(cur_fg->is_wm_app && cur_fg->wants_graphics) && !cur_fg->wants_graphics && !vga_is_graphics_mode()) {
                            gfx_active_and_focused = false;
                        }
                    } else if (!wm_focused && !vga_is_graphics_mode()) {
                        gfx_active_and_focused = false;
                    }
                }
                if (!is_e0 && !is_e1 && !is_break && sc_low == 0x2Eu &&
                    keyboard_is_ctrl_pressed() && !gfx_active_and_focused &&
                    !app_suppress_ctrl_c && (!process_is_batch_active() || cur_fg != NULL)) {
                    system_request_interrupt();
                    __atomic_store_n(&s_kbd_ctrl_c_preempt, true, __ATOMIC_SEQ_CST);
                    /* Consume Ctrl+C when an app/batch job runs; let the shell prompt handle ^C line clearing. */
                    if (keyboard_app_input_mode || process_is_batch_active()) {
                        continue;
                    }
                }

                /* Ctrl+PageUp/PageDown: switch foreground tab/process (unless disabled/overridden by active app) */
                if (!app_hotkey_override && !is_e1 && (sc_low == 0x49u || sc_low == 0x51u) &&
                    keyboard_is_ctrl_pressed() && process_is_batch_active()) {
                    if (!is_break) {
                        pending_ws_step = (sc_low == 0x49u) ? -1 : 1;
                        break;
                    }
                    continue;
                }

                bool app_mode = __atomic_load_n(&keyboard_app_input_mode, __ATOMIC_ACQUIRE);
                struct keyboard_queue *q = (app_mode || wm_focused) ? &app_queue : &shell_queue;
                keyboard_queue_reserve_outside_irq(q, kev.raw_len);
                ipo_reg_t qflags = spin_lock_irqsave(&s_kbd_queue_lock);
                for (uint32_t bi = 0u; bi < kev.raw_len; bi++) {
                    keyboard_queue_push_locked(q, kev.raw_bytes[bi]);
                }
                spin_unlock_irqrestore(&s_kbd_queue_lock, qflags);
            }
        }
    }
    if (kev.raw_bytes) {
        kfree(kev.raw_bytes);
    }
    spin_unlock(&s_kbd_poll_lock);
    smp_preempt_enable();
    if (pending_ws_step != 0) {
        if (smp_get_current_cpu_id() != 0u || wm_is_locked_by_current_cpu() ||
            process_in_process_context() || process_in_ws_switch()) {
            process_request_ws_switch(pending_ws_step);
        } else if (pending_ws_step < 0) {
            process_switch_foreground_prev();
        } else {
            process_switch_foreground_next();
        }
    }
}

void keyboard_flush_hardware(void) {
    if (is_background_batch()) return;
    kbd_flush_hw_internal();
}

void keyboard_reset_for_ws_switch(void) {
    keyboard_clear_key_state_force();
    kbd_flush_hw_internal();
    ipo_reg_t qflags = spin_lock_irqsave(&s_kbd_queue_lock);
    shell_queue.head = 0;
    shell_queue.tail = 0;
    app_queue.head   = 0;
    app_queue.tail   = 0;
    spin_unlock_irqrestore(&s_kbd_queue_lock, qflags);
    __atomic_store_n(&s_kbd_decoder_reset_pending, true, __ATOMIC_RELEASE);
    keyboard_set_held_modifiers(s_phys_lctrl, s_phys_rctrl,
                                s_phys_lshift, s_phys_rshift,
                                s_phys_lalt, s_phys_ralt);
}

void keyboard_flush_queue(void) {
    if (is_background_batch()) return;
    ipo_reg_t qflags = spin_lock_irqsave(&s_kbd_queue_lock);
    shell_queue.head = 0;
    shell_queue.tail = 0;
    app_queue.head   = 0;
    app_queue.tail   = 0;
    spin_unlock_irqrestore(&s_kbd_queue_lock, qflags);
    __atomic_store_n(&s_kbd_decoder_reset_pending, true, __ATOMIC_RELEASE);
}

void keyboard_flush_app_queue(void) {
    if (is_background_batch()) return;
    ipo_reg_t qflags = spin_lock_irqsave(&s_kbd_queue_lock);
    app_queue.head = 0;
    app_queue.tail = 0;
    spin_unlock_irqrestore(&s_kbd_queue_lock, qflags);
}

void keyboard_set_app_input_mode(bool enabled) {
    if (is_background_batch()) return;
    if (__atomic_exchange_n(&keyboard_app_input_mode, enabled, __ATOMIC_ACQ_REL) == enabled) {
        return;
    }
    if (enabled) {
        keyboard_flush_hardware();
        keyboard_flush_queue();
        keyboard_flush_app_queue();
        keyboard_clear_key_state();
        keyboard_set_held_modifiers(s_phys_lctrl, s_phys_rctrl,
                                    s_phys_lshift, s_phys_rshift,
                                    s_phys_lalt, s_phys_ralt);
    }
}

bool keyboard_is_app_input_mode(void) {
    return __atomic_load_n(&keyboard_app_input_mode, __ATOMIC_ACQUIRE);
}

void keyboard_enqueue_scancode(uint8_t scancode) {
    bool app_mode = __atomic_load_n(&keyboard_app_input_mode, __ATOMIC_ACQUIRE);
    struct keyboard_queue *q = app_mode ? &app_queue : &shell_queue;
    keyboard_queue_reserve_outside_irq(q, 1u);
    ipo_reg_t qflags = spin_lock_irqsave(&s_kbd_queue_lock);
    keyboard_queue_push_locked(q, scancode);
    spin_unlock_irqrestore(&s_kbd_queue_lock, qflags);
}

uint8_t keyboard_get_scancode_raw(void) {
    if (is_background_batch()) {
        return 0x00u;
    }

    keyboard_poll();
    if (process_has_pending_ws_switch()) {
        return 0x00u;
    }
    bool wm_focused = process_wm_has_focus();
    ipo_reg_t qflags = spin_lock_irqsave(&s_kbd_queue_lock);
    struct keyboard_queue *q = (keyboard_app_input_mode || wm_focused) ? &app_queue : &shell_queue;
    uint8_t sc = keyboard_queue_pop(q);
    if (sc == 0x00u && wm_focused) {
        sc = keyboard_queue_pop(&shell_queue);
    }
    spin_unlock_irqrestore(&s_kbd_queue_lock, qflags);
    return sc;
}

uint8_t keyboard_get_scancode(void) {
    if (is_background_batch()) {
        return 0x00u;
    }

    return keyboard_get_scancode_raw();
}

uint8_t keyboard_wait_scancode(void) {
    keyboard_set_app_input_mode(true);
    while (1) {
        if (system_is_interrupted()) {
            return 0x00u;
        }
        if (!process_is_foreground()) {
            process_yield();
            continue;
        }

        uint8_t scancode = keyboard_get_scancode();
        if (scancode != 0x00u) {
            return scancode;
        }
        if (process_is_batch_active()) {
            process_yield();
            io_wait();
        } else if (!keyboard_has_pending_input() && arch_irq_is_enabled()) {
            arch_cpu_halt();
        } else {
            io_wait();
        }
    }
}
