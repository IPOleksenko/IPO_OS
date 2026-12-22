#include <driver/usb/usb_hid.h>
#include <driver/input/keyboard.h>
#include <driver/input/mouse.h>
#include <stdbool.h>
#include <string.h>

typedef struct {
    uint8_t set1;
    uint8_t e0;
} usb_sc_entry_t;

/* USB HID Usage Page 0x07 (Keyboard/Keypad) -> PS/2 Set 1 make code */
static const usb_sc_entry_t s_hid_to_set1[0x66] = {
    [0x04] = {0x1E, 0}, [0x05] = {0x30, 0}, [0x06] = {0x2E, 0}, [0x07] = {0x20, 0}, /* A-D */
    [0x08] = {0x12, 0}, [0x09] = {0x21, 0}, [0x0A] = {0x22, 0}, [0x0B] = {0x23, 0}, /* E-H */
    [0x0C] = {0x17, 0}, [0x0D] = {0x24, 0}, [0x0E] = {0x25, 0}, [0x0F] = {0x26, 0}, /* I-L */
    [0x10] = {0x32, 0}, [0x11] = {0x31, 0}, [0x12] = {0x18, 0}, [0x13] = {0x19, 0}, /* M-P */
    [0x14] = {0x10, 0}, [0x15] = {0x13, 0}, [0x16] = {0x1F, 0}, [0x17] = {0x14, 0}, /* Q-T */
    [0x18] = {0x16, 0}, [0x19] = {0x2F, 0}, [0x1A] = {0x11, 0}, [0x1B] = {0x2D, 0}, /* U-X */
    [0x1C] = {0x15, 0}, [0x1D] = {0x2C, 0},                                         /* Y-Z */
    [0x1E] = {0x02, 0}, [0x1F] = {0x03, 0}, [0x20] = {0x04, 0}, [0x21] = {0x05, 0}, /* 1-4 */
    [0x22] = {0x06, 0}, [0x23] = {0x07, 0}, [0x24] = {0x08, 0}, [0x25] = {0x09, 0}, /* 5-8 */
    [0x26] = {0x0A, 0}, [0x27] = {0x0B, 0},                                         /* 9-0 */
    [0x28] = {0x1C, 0}, [0x29] = {0x01, 0}, [0x2A] = {0x0E, 0}, [0x2B] = {0x0F, 0}, /* Ent,Esc,Bksp,Tab */
    [0x2C] = {0x39, 0}, [0x2D] = {0x0C, 0}, [0x2E] = {0x0D, 0}, [0x2F] = {0x1A, 0}, /* Space,-,=,[ */
    [0x30] = {0x1B, 0}, [0x31] = {0x2B, 0}, [0x32] = {0x2B, 0}, [0x33] = {0x27, 0}, /* ],\,\,; */
    [0x34] = {0x28, 0}, [0x35] = {0x29, 0}, [0x36] = {0x33, 0}, [0x37] = {0x34, 0}, /* ',`,,,. */
    [0x38] = {0x35, 0}, [0x39] = {0x3A, 0},                                         /* /,Caps */
    [0x3A] = {0x3B, 0}, [0x3B] = {0x3C, 0}, [0x3C] = {0x3D, 0}, [0x3D] = {0x3E, 0}, /* F1-F4 */
    [0x3E] = {0x3F, 0}, [0x3F] = {0x40, 0}, [0x40] = {0x41, 0}, [0x41] = {0x42, 0}, /* F5-F8 */
    [0x42] = {0x43, 0}, [0x43] = {0x44, 0}, [0x44] = {0x57, 0}, [0x45] = {0x58, 0}, /* F9-F12 */
    [0x47] = {0x46, 0},                                                             /* ScrollLock */
    [0x49] = {0x52, 1}, [0x4A] = {0x47, 1}, [0x4B] = {0x49, 1}, [0x4C] = {0x53, 1}, /* Ins,Home,PgUp,Del */
    [0x4D] = {0x4F, 1}, [0x4E] = {0x51, 1},                                         /* End,PgDn */
    [0x4F] = {0x4D, 1}, [0x50] = {0x4B, 1}, [0x51] = {0x50, 1}, [0x52] = {0x48, 1}, /* R,L,D,U */
    [0x53] = {0x45, 0}, [0x54] = {0x35, 1}, [0x55] = {0x37, 0}, [0x56] = {0x4A, 0}, /* Num,KP/,KP*,KP- */
    [0x57] = {0x4E, 0}, [0x58] = {0x1C, 1},                                         /* KP+,KPEnt */
    [0x59] = {0x4F, 0}, [0x5A] = {0x50, 0}, [0x5B] = {0x51, 0}, [0x5C] = {0x4B, 0}, /* KP1-4 */
    [0x5D] = {0x4C, 0}, [0x5E] = {0x4D, 0}, [0x5F] = {0x47, 0}, [0x60] = {0x48, 0}, /* KP5-8 */
    [0x61] = {0x49, 0}, [0x62] = {0x52, 0}, [0x63] = {0x53, 0}, [0x64] = {0x56, 0}, /* KP9,0,.,non-US\ */
    [0x65] = {0x5D, 1}                                                              /* App */
};

static const usb_sc_entry_t s_mod_to_set1[8] = {
    {0x1D, 0}, /* bit 0: LCtrl */
    {0x2A, 0}, /* bit 1: LShift */
    {0x38, 0}, /* bit 2: LAlt */
    {0x5B, 1}, /* bit 3: LGUI */
    {0x1D, 1}, /* bit 4: RCtrl */
    {0x36, 0}, /* bit 5: RShift */
    {0x38, 1}, /* bit 6: RAlt */
    {0x5C, 1}  /* bit 7: RGUI */
};

static void emit_key(uint8_t sc, uint8_t e0, bool pressed) {
    if (sc == 0u) return;
    uint8_t code = pressed ? sc : (uint8_t)(sc | 0x80u);
    if (e0) keyboard_inject_hw_pair(0xE0u, code);
    else keyboard_inject_hw_byte(code);
}

static bool key_in_arr(const uint8_t *arr, uint8_t k) {
    for (int i = 0; i < 6; i++) {
        if (arr[i] == k) return true;
    }
    return false;
}

void usb_hid_process_kbd_report(usb_hid_kbd_state_t *st, const uint8_t *rep, size_t len) {
    if (!st || !rep || len < 8u) return;
    /* Ignore rollover error reports (0x01 in any key slot 2..7) */
    for (int i = 2; i < 8; i++) {
        if (rep[i] == 0x01u) return;
    }

    uint8_t mods = rep[0];
    uint8_t diff = (uint8_t)(mods ^ st->prev_mods);
    for (int b = 0; b < 8; b++) {
        if (diff & (1u << b)) {
            emit_key(s_mod_to_set1[b].set1, s_mod_to_set1[b].e0, (mods & (1u << b)) != 0u);
        }
    }

    const uint8_t *keys = rep + 2;
    /* Released keys first */
    for (int i = 0; i < 6; i++) {
        uint8_t k = st->prev_keys[i];
        if (k >= 0x04u && k < sizeof(s_hid_to_set1) / sizeof(s_hid_to_set1[0]) && !key_in_arr(keys, k)) {
            emit_key(s_hid_to_set1[k].set1, s_hid_to_set1[k].e0, false);
        }
    }
    /* Newly pressed keys */
    for (int i = 0; i < 6; i++) {
        uint8_t k = keys[i];
        if (k >= 0x04u && k < sizeof(s_hid_to_set1) / sizeof(s_hid_to_set1[0]) && !key_in_arr(st->prev_keys, k)) {
            emit_key(s_hid_to_set1[k].set1, s_hid_to_set1[k].e0, true);
        }
    }

    st->prev_mods = mods;
    memcpy(st->prev_keys, keys, 6u);
}

void usb_hid_process_mouse_report(const uint8_t *rep, size_t len) {
    if (!rep || len < 3u) return;
    uint32_t btns = 0u;
    if (rep[0] & 0x01u) btns |= (uint32_t)MOUSE_BTN_LEFT;
    if (rep[0] & 0x02u) btns |= (uint32_t)MOUSE_BTN_RIGHT;
    if (rep[0] & 0x04u) btns |= (uint32_t)MOUSE_BTN_MIDDLE;
    if (rep[0] & 0x08u) btns |= (1u << 3);
    if (rep[0] & 0x10u) btns |= (1u << 4);
    int32_t dx = (int32_t)(int8_t)rep[1];
    int32_t dy = (int32_t)(int8_t)rep[2];
    int32_t dz = (len >= 4u) ? (int32_t)(int8_t)rep[3] : 0;
    mouse_inject_event(dx, dy, dz, btns, false);
}
