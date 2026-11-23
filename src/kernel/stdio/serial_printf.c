#include <stdio.h>
#include <kernel/smp.h>

static void serial_emit_ch(void *ctx, char ch) {
    (void)ctx;
    serial_putc_raw(ch);
}

int serial_printf(const char *format, ...) {
    ipo_reg_t flags = serial_lock_acquire();

    va_list args;
    va_start(args, format);
    int count = stdio_vformat(serial_emit_ch, NULL, format, args);
    va_end(args);

    serial_lock_release(flags);
    return count;
}
