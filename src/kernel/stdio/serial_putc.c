#include <stdio.h>
#include <ioport.h>
#include <kernel/smp.h>

static volatile uint32_t s_serial_owner_cpu = 0xFFFFFFFFu;
static volatile int32_t  s_serial_depth = 0;
static ipo_reg_t         s_serial_saved_flags = 0;

ipo_reg_t serial_lock_acquire(void) {
    ipo_reg_t flags = irq_save();
    uint32_t cpu = smp_get_current_cpu_id();
    if (__atomic_load_n(&s_serial_owner_cpu, __ATOMIC_ACQUIRE) == cpu) {
        __atomic_add_fetch(&s_serial_depth, 1, __ATOMIC_RELAXED);
        return flags;
    }
    for (;;) {
        uint32_t expected = 0xFFFFFFFFu;
        if (__atomic_compare_exchange_n(&s_serial_owner_cpu, &expected, cpu,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&s_serial_depth, 1, __ATOMIC_RELEASE);
            s_serial_saved_flags = flags;
            return flags;
        }
        irq_restore(flags);
        arch_cpu_pause();
        flags = irq_save();
    }
}

void serial_lock_release(ipo_reg_t prev_flags) {
    ipo_reg_t cur_flags = irq_save();
    uint32_t cpu = smp_get_current_cpu_id();
    if (__atomic_load_n(&s_serial_owner_cpu, __ATOMIC_ACQUIRE) == cpu) {
        int32_t depth = __atomic_sub_fetch(&s_serial_depth, 1, __ATOMIC_ACQ_REL);
        if (depth <= 0) {
            ipo_reg_t saved = s_serial_saved_flags;
            __atomic_store_n(&s_serial_depth, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_serial_owner_cpu, 0xFFFFFFFFu, __ATOMIC_RELEASE);
            irq_restore(saved);
            return;
        }
        irq_restore(prev_flags);
        return;
    }
    irq_restore(cur_flags);
}

void serial_init(void) {
    outb(0x3F9, 0x00);    // IER: disable interrupts
    outb(0x3FB, 0x80);    // LCR: enable DLAB for divisor latch
    outb(0x3F8, 0x01);    // DLL: 115200 baud (divisor = 1)
    outb(0x3F9, 0x00);    // DLM: divisor high byte
    outb(0x3FB, 0x03);    // LCR: 8N1, clear DLAB
    outb(0x3FA, 0xC7);    // FCR: enable/clear FIFOs, 14-byte threshold
    outb(0x3FC, 0x0B);    // MCR: DTR, RTS, OUT2
}

void serial_putc_raw(char c) {
    uint32_t timeout = 10000;
    while (!(inb(0x3FD) & 0x20) && timeout > 0) {
        timeout--;
    }
    if (timeout > 0) {
        outb(0x3F8, (uint8_t)c);
    }
}

void serial_putc(char c) {
    ipo_reg_t flags = serial_lock_acquire();
    serial_putc_raw(c);
    serial_lock_release(flags);
}

int serial_getc(void) {
    /* LSR (Line Status Register) bit 0 = Data Ready */
    if (inb(0x3FD) & 0x01) {
        return (int)(uint8_t)inb(0x3F8);
    }
    return -1;
}