#ifndef _USB_HID_H
#define _USB_HID_H

#include <stdint.h>
#include <stddef.h>

typedef struct {
    uint8_t prev_mods;
    uint8_t prev_keys[6];
} usb_hid_kbd_state_t;

void usb_hid_process_kbd_report(usb_hid_kbd_state_t *st, const uint8_t *rep, size_t len);
void usb_hid_process_mouse_report(const uint8_t *rep, size_t len);

#endif
