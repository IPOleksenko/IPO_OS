#ifndef _KEYBOARD_H
#define _KEYBOARD_H

#include <stdint.h>
#include <stdbool.h>

#define KBD_DATA_PORT 0x60
#define KBD_STATUS_PORT 0x64
#define KBD_CMD_PORT 0x64
#define KBD_STATUS_OUTPUT_BUFFER 0x01
#define KBD_STATUS_INPUT_BUFFER  0x02

void keyboard_init(void);

void keyboard_poll(void);

/* Capture pending i8042 hardware bytes into the PS/2 ring buffer (IRQ-safe). */
void keyboard_capture_ps2_hw(void);
void keyboard_inject_hw_byte(uint8_t scancode);
void keyboard_inject_hw_pair(uint8_t prefix, uint8_t scancode);

bool keyboard_consume_ctrl_c_preempt(void);

bool keyboard_has_pending_input(void);

bool keyboard_consume_wakeup(void);

/* Non-blocking pop from active queue; returns 0 if empty */
uint8_t keyboard_get_scancode(void);

/* Direct queue pop bypassing WM per-window routing (avoids compositor recursion) */
uint8_t keyboard_get_scancode_raw(void);

uint8_t keyboard_wait_scancode(void);

void keyboard_enqueue_scancode(uint8_t scancode);

void keyboard_flush_queue(void);

void keyboard_flush_app_queue(void);

/* Drain pending scancodes directly from the controller I/O port */
void keyboard_flush_hardware(void);

/* Reset keyboard queues/state across workspace switch while keeping held modifiers */
void keyboard_reset_for_ws_switch(void);

/* Route incoming scancodes to app_queue when enabled */
void keyboard_set_app_input_mode(bool enabled);

bool keyboard_is_app_input_mode(void);

#endif
