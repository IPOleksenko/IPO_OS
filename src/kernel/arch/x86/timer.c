#include <system/timer.h>
#include <driver/audio_core.h>
#include <system/pit.h>
#include <system/state.h>
#include <kernel/terminal.h>
#include <kernel/process.h>
#include <kernel/ipc.h>
#include <kernel/smp.h>
#include <driver/input/keyboard.h>
#include <driver/audio_core.h>
#include <file_system/ipo_fs.h>
#include <wm.h>
#include <stdio.h>
#include <ioport.h>

#define PIT_CALIB_PORT61     0x61
#define PIT_CALIB_MS         10u
#define PIT_CALIB_TICKS      ((PIT_FREQUENCY * PIT_CALIB_MS) / 1000u)
#define PIT_CALIB_TRIALS     3u
#define TSC_FALLBACK_PER_MS  1000000ULL

static volatile uint32_t timer_ms = 0;
static volatile uint64_t timer_ms64 = 0ULL;
static volatile uint32_t timer_ticks = 0;
static uint64_t tsc_per_ms = TSC_FALLBACK_PER_MS;
static uint64_t last_tsc_value = 0ULL;
static uint32_t last_slice_yield_ms = 0;
static bool s_has_cpuid = false;
static bool s_has_tsc = false;
static spinlock_t s_timer_lock = {0};

static bool timer_probe_cpuid(void) {
#if defined(__i386__)
    uint32_t eflags_before = 0u, eflags_after = 0u;
    __asm__ volatile(
        "pushfl\n\t"
        "popl %0\n\t"
        "movl %0, %1\n\t"
        "xorl $0x00200000, %1\n\t"
        "pushl %1\n\t"
        "popfl\n\t"
        "pushfl\n\t"
        "popl %1\n\t"
        "pushl %0\n\t"
        "popfl"
        : "=&r"(eflags_before), "=&r"(eflags_after)
        :
        : "cc");
    return ((eflags_before ^ eflags_after) & 0x00200000u) != 0u;
#else
    return true;
#endif
}

uint64_t read_tsc(void) {
    if (!s_has_tsc) {
        return 0ULL;
    }
    uint32_t lo;
    uint32_t hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static inline void cpuid_query(uint32_t leaf, uint32_t *eax, uint32_t *ebx, uint32_t *ecx, uint32_t *edx) {
    __asm__ volatile("cpuid"
                     : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
                     : "a"(leaf), "c"(0));
}

static uint64_t calibrate_tsc_per_ms(void) {
    if (!s_has_cpuid || !s_has_tsc) {
        return TSC_FALLBACK_PER_MS;
    }
    uint32_t max_leaf = 0, ebx = 0, ecx = 0, edx = 0;
    cpuid_query(0, &max_leaf, &ebx, &ecx, &edx);

    /* Check CPUID leaf 0x15 for TSC / crystal clock ratio */
    if (max_leaf >= 0x15u) {
        uint32_t denom = 0, numer = 0, crystal_hz = 0, res = 0;
        cpuid_query(0x15u, &denom, &numer, &crystal_hz, &res);
        if (denom != 0u && numer != 0u && crystal_hz != 0u) {
            uint64_t tsc_hz = ((uint64_t)crystal_hz * (uint64_t)numer) / (uint64_t)denom;
            if (tsc_hz >= 1000u) {
                return tsc_hz / 1000ULL;
            }
        }
    }

    /* Check CPUID leaf 0x16 for base frequency in MHz */
    if (max_leaf >= 0x16u) {
        uint32_t base_mhz = 0, max_mhz = 0, bus_mhz = 0, res = 0;
        cpuid_query(0x16u, &base_mhz, &max_mhz, &bus_mhz, &res);
        base_mhz &= 0xFFFFu;
        if (base_mhz != 0u) {
            return (uint64_t)base_mhz * 1000ULL;
        }
    }

    /* Fallback: calibrate against PIT channel 2 using median of 3 runs */
    ipo_reg_t irq_flags = irq_save();

    uint8_t orig_gate = inb(PIT_CALIB_PORT61);
    uint64_t m0 = 0ULL, m1 = 0ULL, m2 = 0ULL;

    for (uint32_t trial = 0; trial < PIT_CALIB_TRIALS; trial++) {
        /* Keep GATE2 low and speaker disabled while programming Mode 0 count */
        outb(PIT_CALIB_PORT61, (uint8_t)(orig_gate & ~0x03u));
        io_wait();

        /* Channel 2, lobyte/hibyte, Mode 0 (Interrupt on Terminal Count), binary */
        outb(PIT_REG_COMMAND, PIT_SELECT_COUNTER_2 | PIT_WRITE_LSB_MSB | PIT_BINARY_MODE);
        io_wait();
        outb(PIT_REG_COUNTER_2, (uint8_t)(PIT_CALIB_TICKS & 0xFFu));
        io_wait();
        outb(PIT_REG_COUNTER_2, (uint8_t)((PIT_CALIB_TICKS >> 8) & 0xFFu));
        io_wait();

        /* Assert GATE2 high to start counting immediately */
        outb(PIT_CALIB_PORT61, (uint8_t)((orig_gate & ~0x02u) | 0x01u));
        uint64_t start_tsc = read_tsc();
        uint32_t max_polls = 20000000u;
        while ((inb(PIT_CALIB_PORT61) & 0x20u) == 0u && --max_polls > 0u) {
            __asm__ volatile("pause");
        }
        uint64_t end_tsc = read_tsc();

        uint64_t sample_ms = (end_tsc - start_tsc) / (uint64_t)PIT_CALIB_MS;
        if (trial == 0u) m0 = sample_ms;
        else if (trial == 1u) m1 = sample_ms;
        else m2 = sample_ms;
    }

    outb(PIT_CALIB_PORT61, orig_gate);
    irq_restore(irq_flags);

    if (m0 > m1) { uint64_t tmp = m0; m0 = m1; m1 = tmp; }
    if (m1 > m2) { uint64_t tmp = m1; m1 = m2; m2 = tmp; }
    if (m0 > m1) { uint64_t tmp = m0; m0 = m1; m1 = tmp; }

    uint64_t measured_per_ms = (m1 != 0ULL) ? m1 : ((m2 != 0ULL) ? m2 : m0);
    if (measured_per_ms == 0ULL) {
        measured_per_ms = TSC_FALLBACK_PER_MS;
    }
    return measured_per_ms;
}

uint64_t timer_get_tsc_per_ms(void) {
    return tsc_per_ms;
}

void timer_init(void) {
    ipo_reg_t irq_flags = spin_lock_irqsave(&s_timer_lock);
    s_has_cpuid = timer_probe_cpuid();
    s_has_tsc = false;
    if (s_has_cpuid) {
        uint32_t max_leaf = 0u, ebx = 0u, ecx = 0u, edx = 0u;
        cpuid_query(0u, &max_leaf, &ebx, &ecx, &edx);
        if (max_leaf >= 1u) {
            uint32_t eax1 = 0u;
            cpuid_query(1u, &eax1, &ebx, &ecx, &edx);
            s_has_tsc = (edx & (1u << 4)) != 0u;
        }
    }
    timer_ms = 0;
    timer_ms64 = 0ULL;
    timer_ticks = 0;
    tsc_per_ms = calibrate_tsc_per_ms();
    last_tsc_value = read_tsc();
    last_slice_yield_ms = 0;
    pit_init(1000u);
    spin_unlock_irqrestore(&s_timer_lock, irq_flags);
    if (s_has_tsc) {
        printf("[timer] PIT initialized at 1000 Hz, calibrated TSC: %u MHz (%u ticks/ms).\n",
               (uint32_t)(tsc_per_ms / 1000ULL), (uint32_t)tsc_per_ms);
    } else {
        printf("[timer] PIT initialized at 1000 Hz (no TSC detected; using PIT fallback).\n");
    }
}

static void timer_update_locked(void) {
    uint64_t now_tsc = read_tsc();
    if (last_tsc_value == 0ULL) {
        last_tsc_value = now_tsc;
        return;
    }
    if (now_tsc <= last_tsc_value) {
        return;
    }

    uint64_t delta_tsc = now_tsc - last_tsc_value;
    uint32_t delta_ms = (uint32_t)(delta_tsc / tsc_per_ms);
    if (delta_ms != 0u) {
        timer_ms += delta_ms;
        timer_ms64 += (uint64_t)delta_ms;
        timer_ticks += delta_ms;
        last_tsc_value += (uint64_t)delta_ms * tsc_per_ms;
    }
}

void timer_update(void) {
    ipo_reg_t irq_flags = spin_lock_irqsave(&s_timer_lock);
    timer_update_locked();
    spin_unlock_irqrestore(&s_timer_lock, irq_flags);
}

#define PROCESS_TIMESLICE_MS 10u

static void timer_preempt_if_due(void) {
    if (!process_is_batch_active()) {
        return;
    }
    uint32_t now = timer_ms;
    bool urgent = keyboard_consume_ctrl_c_preempt();
    bool due = urgent || ((uint32_t)(now - last_slice_yield_ms) >= PROCESS_TIMESLICE_MS);
    if (!due) {
        return;
    }

    if (smp_get_active_cpu_count() > 1u &&
        (process_ap_has_pending_work() || process_is_batch_active())) {
        smp_send_ap_preempt_ipi();
    }

    last_slice_yield_ms = now;
    if (process_in_process_context() && !smp_is_preempt_disabled() &&
        !putchar_is_locked() && !audio_is_locked() && !wm_is_locked_by_current_cpu() && !ipc_is_locked() && !ipo_fs_is_locked()) {
        process_yield_kernel();
    }
}

void timer_tick(void) {
    timer_update();
}

void timer_irq_handler(void) {
    ipo_reg_t irq_flags = spin_lock_irqsave(&s_timer_lock);
    uint64_t before_tsc = last_tsc_value;
    uint32_t prev_ms = timer_ms;
    timer_update_locked();
    if (!s_has_tsc || (timer_ms == prev_ms && read_tsc() == before_tsc)) {
        /* PIT 1000 Hz tick fallback when TSC is absent or stalled */
        timer_ms++;
        timer_ms64++;
        timer_ticks++;
    }
    spin_unlock_irqrestore(&s_timer_lock, irq_flags);

    audio_timer_tick_irq();
    timer_preempt_if_due();
}

uint64_t timer_millis(void) {
    ipo_reg_t irq_flags = spin_lock_irqsave(&s_timer_lock);
    timer_update_locked();
    uint64_t v = timer_ms64;
    spin_unlock_irqrestore(&s_timer_lock, irq_flags);
    return v;
}

uint64_t timer_nanos(void) {
    static volatile uint64_t s_last_ns = 0ULL;
    ipo_reg_t irq_flags = spin_lock_irqsave(&s_timer_lock);
    timer_update_locked();
    uint64_t base_ms = timer_ms64;
    uint64_t sub_ns = 0ULL;
    if (tsc_per_ms > 0ULL && last_tsc_value != 0ULL) {
        uint64_t now_tsc = read_tsc();
        if (now_tsc > last_tsc_value) {
            uint64_t dt = now_tsc - last_tsc_value;
            if (dt < tsc_per_ms) {
                sub_ns = (dt * 1000000ULL) / tsc_per_ms;
                if (sub_ns >= 1000000ULL) sub_ns = 999999ULL;
            }
        }
    }
    uint64_t ns = (base_ms * 1000000ULL) + sub_ns;
    if (ns < s_last_ns) ns = s_last_ns;
    else s_last_ns = ns;
    spin_unlock_irqrestore(&s_timer_lock, irq_flags);
    return ns;
}

uint32_t timer_seconds(void) {
    return timer_millis() / 1000u;
}

uint32_t timer_elapsed_ms(uint32_t start_ms) {
    return timer_millis() - start_ms;
}

int timer_after(uint32_t start_ms, uint32_t delay_ms) {
    return (int)(timer_millis() - start_ms >= delay_ms);
}
