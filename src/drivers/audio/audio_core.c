#include <driver/audio_core.h>
#include <driver/audio_fp.h>
#include <ipo/audio.h>
#include <arch/cpu_regs.h>
#include <driver/sound.h>
#include <kernel/irq.h>
#include <kernel/smp.h>
#include <memory/kmalloc.h>
#include <memory/memory_map.h>
#include <memory/address_space.h>
#include <kernel/process.h>
#include <system/timer.h>
#include <stdio.h>
#include <ioport.h>
#include <string.h>
#include "audio_hw.h"

#define SB16_BASE_PORT        0x220u
#define SB16_MIXER_ADDR       (SB16_BASE_PORT + 0x04u)
#define SB16_MIXER_DATA       (SB16_BASE_PORT + 0x05u)
#define SB16_RESET_PORT       (SB16_BASE_PORT + 0x06u)
#define SB16_READ_DATA_PORT   (SB16_BASE_PORT + 0x0Au)
#define SB16_WRITE_DATA_PORT  (SB16_BASE_PORT + 0x0Cu)
#define SB16_READ_STATUS      (SB16_BASE_PORT + 0x0Eu)
#define SB16_ACK_16BIT        (SB16_BASE_PORT + 0x0Fu)

/* Continuous ISA DMA Ch 5 ring buffer (64 KiB < 16 MiB, non-crossing 128 KiB boundary) */
static int16_t *s_sb16_ring = NULL;
static uint32_t s_sb16_ring_phys = 0u;
#define SB16_SAMPLE_RATE      44100u
#define SB16_RING_FRAMES      16384u
#define SB16_RING_MASK        (SB16_RING_FRAMES - 1u)
#define SB16_RING_BYTES       (SB16_RING_FRAMES * 4u)
#define SB16_RING_WORDS       (SB16_RING_BYTES / 2u)
#define SB16_RING_WORDS_MASK  (SB16_RING_WORDS - 1u)
#define SB16_PERIOD_FRAMES    1024u
#define SB16_PERIOD_WORDS     (SB16_PERIOD_FRAMES * 2u)

#define AUDIO_VOL_DEN         65536u
#define AUDIO_STREAM_INTERNAL_MAGIC 0x41554449u

static uint8_t s_kernel_master_vol_l = 255u;
static uint8_t s_kernel_master_vol_r = 255u;

static int g_active_backend = AUDIO_BACKEND_NONE;
static const audio_hw_ops_t *s_hw_ops = NULL;
static uint32_t s_hw_sample_rate = 44100u;
static uint32_t s_hw_ring_frames = SB16_RING_FRAMES;
static uint32_t s_hw_period_frames = SB16_PERIOD_FRAMES;

static audio_stream_t *g_stream_list = NULL;

static audio_fp_config_t s_fp_config;
static bool s_fp_config_initialized = false;
static bool s_fp_config_customized = false;

static volatile bool     s_hw_running = false;
static volatile bool     s_sb16_rate_configured = false;
static volatile int      s_audio_lock = 0;
static volatile int      s_audio_work_pending = 0;
static volatile uint32_t s_capture_active_count = 0;
static volatile uint32_t s_irq_count = 0;
static volatile uint32_t s_timer_poll_calls = 0;
static volatile uint32_t s_total_refills = 0;
static volatile uint32_t s_underrun_count = 0;
static volatile uint32_t s_overrun_count = 0;
static volatile uint32_t s_last_fill_frames = 0;

static uint32_t s_hw_last_frame = 0;
static uint64_t s_hw_total_frames = 0;
static uint64_t s_hw_write_total_frames = 0;
static uint32_t s_last_hw_service_ms = 0;
static uint32_t s_pcspk_last_ms = 0;
static void    *s_audio_tramp_stack_top = NULL;

/* Preallocated / safely grown mixing accumulators */
static audio_fp_t *s_mix_acc_l = NULL;
static size_t      s_mix_acc_l_cap = 0u;
static audio_fp_t *s_mix_acc_r = NULL;
static size_t      s_mix_acc_r_cap = 0u;

/* Per-process isolated audio config (master volume & FP format defaults) */
typedef struct audio_proc_cfg {
    void                 *owner;
    uint8_t               master_vol_l;
    uint8_t               master_vol_r;
    bool                  has_custom_fp;
    audio_fp_config_t     fp_config;
    struct audio_proc_cfg *next;
} audio_proc_cfg_t;

static audio_proc_cfg_t *s_proc_cfgs = NULL;

typedef struct {
    audio_stream_t    pub;
    uint32_t          magic;
    uint64_t          pos_frame;
    uint64_t          last_mix_hw_frame;
    audio_fp_t        pos_phase;
    audio_fp_format_t pos_phase_fmt;
    uint32_t          pos_frac_q24;
    uint32_t          bresenham_rem;
    uint32_t          vol_num;
    uint32_t          cached_vol_bits;
    bool              has_custom_fp;
    audio_fp_config_t fp_config;
} audio_stream_internal_t;

static void hw_playback_service_locked(void);
static void hw_playback_stop_locked(void);
static void pcspk_service_locked(void);
static void capture_service_locked(void);
static void audio_cleanup_handles_for_owner_locked(void *owner, void ***out_freelist, size_t *out_fcnt, size_t *out_fcap);
static void audio_service_pending_locked(void);

static inline void ensure_fp_config_init(void) {
    if (!s_fp_config_initialized) {
        audio_fp_default_config(&s_fp_config);
        s_fp_config_initialized = true;
    }
}

static bool fp_format_eq(const audio_fp_format_t *a, const audio_fp_format_t *b) {
    return a->total_bits == b->total_bits &&
           a->int_bits == b->int_bits &&
           a->frac_bits == b->frac_bits &&
           a->is_signed == b->is_signed &&
           a->round_mode == b->round_mode &&
           a->overflow_mode == b->overflow_mode;
}

static bool fp_config_is_default(const audio_fp_config_t *cfg) {
    audio_fp_config_t def;
    audio_fp_default_config(&def);
    return fp_format_eq(&cfg->pos_format, &def.pos_format) &&
           fp_format_eq(&cfg->mix_format, &def.mix_format);
}

static inline audio_stream_internal_t *audio_stream_priv(audio_stream_t *s) {
    if (!s) return NULL;
    audio_stream_internal_t *p = (audio_stream_internal_t *)s;
    return (p->magic == AUDIO_STREAM_INTERNAL_MAGIC) ? p : NULL;
}

static inline uint32_t float_bits(float f) {
    union { float f; uint32_t u; } v;
    v.f = f;
    return v.u;
}

static inline double bits_to_f64(uint64_t bits) {
    union { double d; uint64_t u; } v;
    v.u = bits;
    return v.d;
}

static inline uint64_t f64_bits(double d) {
    union { double d; uint64_t u; } v;
    v.d = d;
    return v.u;
}

static float sanitize_volume_f32(float volume) {
    uint32_t bits = float_bits(volume);
    if ((bits & 0x7FFFFFFFu) > 0x7F800000u) return 0.0f; /* NaN (either sign) -> mute */
    if (bits & 0x80000000u) return 0.0f;                  /* < 0 or -Inf -> 0 */
    if (bits > 0x3F800000u) return 1.0f;                  /* > 1.0 or +Inf -> 1.0 */
    return volume;
}

static uint32_t volume_bits_to_num(uint32_t ieee_bits) {
    if ((ieee_bits & 0x7FFFFFFFu) > 0x7F800000u) return 0u; /* NaN -> mute */
    if ((ieee_bits & 0x80000000u) || (ieee_bits & 0x7FFFFFFFu) == 0u) {
        return 0u;
    }
    audio_fp_format_t u1_16 = audio_fp_format_make(1u, 16u, false,
                                                   AUDIO_FP_ROUND_HALF_EVEN,
                                                   AUDIO_FP_OVERFLOW_SATURATE);
    audio_fp_t g = audio_fp_from_f32_bits(&u1_16, ieee_bits, NULL);
    if (g.raw > AUDIO_VOL_DEN) return AUDIO_VOL_DEN;
    return (uint32_t)g.raw;
}

static inline uint32_t sync_stream_vol(audio_stream_t *s, audio_stream_internal_t *priv) {
    uint32_t bits = float_bits(s->volume);
    if (!priv) return volume_bits_to_num(bits);
    if (bits != priv->cached_vol_bits) {
        priv->cached_vol_bits = bits;
        priv->vol_num = volume_bits_to_num(bits);
    }
    return priv->vol_num;
}

static volatile int32_t s_audio_lock_owner = -1;

static inline void audio_lock(void) {
    for (;;) {
        smp_preempt_disable();
        if (!__sync_lock_test_and_set(&s_audio_lock, 1)) {
            __atomic_store_n(&s_audio_lock_owner, (int32_t)smp_get_current_cpu_id(), __ATOMIC_RELEASE);
            return;
        }
        smp_preempt_enable();
        __asm__ volatile("pause" ::: "memory");
    }
}

static inline void audio_unlock(void) {
    __atomic_store_n(&s_audio_lock_owner, -1, __ATOMIC_RELEASE);
    __sync_lock_release(&s_audio_lock);
    smp_preempt_enable();
}

void audio_force_unlock(void) {
    int32_t self = (int32_t)smp_get_current_cpu_id();
    if (__atomic_load_n(&s_audio_lock_owner, __ATOMIC_ACQUIRE) == self) {
        __atomic_store_n(&s_audio_lock_owner, -1, __ATOMIC_RELEASE);
        __sync_lock_release(&s_audio_lock);
        smp_preempt_enable();
    }
}

static inline void audio_mark_work_pending(void) {
    __sync_lock_test_and_set(&s_audio_work_pending, 1);
}

void audio_notify_irq_work(void) {
    __sync_fetch_and_add(&s_irq_count, 1u);
    audio_mark_work_pending();
}

void audio_timer_tick_irq(void) {
    if (g_active_backend == AUDIO_BACKEND_NONE || (!g_stream_list && s_capture_active_count == 0u)) return;
    static uint32_t s_div = 0u;
    if ((++s_div & 3u) == 0u) {
        __sync_fetch_and_add(&s_timer_poll_calls, 1u);
        audio_mark_work_pending();
    }
}

bool audio_has_pending_work(void) {
    return s_audio_work_pending != 0;
}

bool audio_is_locked(void) {
    return s_audio_lock != 0;
}

uint32_t audio_get_refill_count(void) {
    return s_total_refills;
}

bool audio_is_running(void) {
    return s_hw_running;
}

static audio_proc_cfg_t *find_proc_cfg_locked(void *owner) {
    if (!owner) return NULL;
    for (audio_proc_cfg_t *c = s_proc_cfgs; c; c = c->next) {
        if (c->owner == owner) return c;
    }
    return NULL;
}

static audio_proc_cfg_t *ensure_proc_cfg_locked(void *owner, audio_proc_cfg_t **scratch_node) {
    audio_proc_cfg_t *c = find_proc_cfg_locked(owner);
    if (c) return c;
    if (!scratch_node || !*scratch_node) return NULL;
    c = *scratch_node;
    *scratch_node = NULL;
    memset(c, 0, sizeof(*c));
    c->owner = owner;
    c->master_vol_l = 255u;
    c->master_vol_r = 255u;
    c->fp_config = s_fp_config;
    c->has_custom_fp = false;
    c->next = s_proc_cfgs;
    s_proc_cfgs = c;
    return c;
}

/* =========================================================================
 * Built-in Sound Blaster 16 ISA DMA Backend
 * ========================================================================= */
static void sb16_dsp_write(uint8_t val) {
    uint32_t t0 = timer_millis();
    while ((uint32_t)(timer_millis() - t0) < 50u) {
        if ((inb(SB16_WRITE_DATA_PORT) & 0x80u) == 0u) {
            outb(SB16_WRITE_DATA_PORT, val);
            return;
        }
        io_wait();
    }
}

static bool sb16_ensure_dma_buffer(void) {
    if (s_sb16_ring && s_sb16_ring_phys != 0u) return true;
    void *buf = memory_map_alloc_low(SB16_RING_BYTES, SB16_RING_BYTES, 0x01000000ULL, 131072u);
    if (!buf) return false;
    ipo_paddr_t pa = address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)buf, false);
    if (pa == 0u || pa + SB16_RING_BYTES > 0x01000000ULL) return false;
    memset(buf, 0, SB16_RING_BYTES);
    s_sb16_ring = (int16_t *)buf;
    s_sb16_ring_phys = (uint32_t)pa;
    return true;
}

static bool sb16_reset(void) {
    if (!sb16_ensure_dma_buffer()) {
        return false;
    }
    outb(SB16_RESET_PORT, 1u);
    io_wait(); io_wait(); io_wait(); io_wait();
    outb(SB16_RESET_PORT, 0u);

    uint32_t t0 = timer_millis();
    while ((uint32_t)(timer_millis() - t0) < 50u) {
        if (inb(SB16_READ_STATUS) & 0x80u) {
            if (inb(SB16_READ_DATA_PORT) == 0xAAu) {
                return true;
            }
        }
        io_wait();
    }
    return false;
}

static inline uint8_t sb16_read_irq_status(void) {
    outb(SB16_MIXER_ADDR, 0x82u);
    return inb(SB16_MIXER_DATA);
}

static uint32_t sb16_hw_read_frame(void) {
    if (!s_sb16_ring_phys) return 0u;
    uint16_t base_word = (uint16_t)((s_sb16_ring_phys >> 1) & 0xFFFFu);
    uint16_t w1 = 0u, w2 = 0u;
    ipo_reg_t eflags = arch_irq_save_regs();
    for (int attempt = 0; attempt < 4; attempt++) {
        outb(0xD8u, 0x00u);
        uint8_t lo1 = inb(0xC4u);
        uint8_t hi1 = inb(0xC4u);
        w1 = (uint16_t)lo1 | ((uint16_t)hi1 << 8);

        outb(0xD8u, 0x00u);
        uint8_t lo2 = inb(0xC4u);
        uint8_t hi2 = inb(0xC4u);
        w2 = (uint16_t)lo2 | ((uint16_t)hi2 << 8);

        uint16_t diff = (uint16_t)((w2 - w1) & SB16_RING_WORDS_MASK);
        if (diff <= 8u) break;
    }
    arch_irq_restore_regs(eflags);

    uint32_t rel_word = (uint32_t)((w2 - base_word) & SB16_RING_WORDS_MASK);
    return (rel_word >> 1) & SB16_RING_MASK;
}

static void sb16_irq_handler(uint8_t irq, void *ctx) {
    (void)irq; (void)ctx;
    uint8_t status = sb16_read_irq_status();
    if (status & 0x02u) (void)inb(SB16_ACK_16BIT);
    if (status & 0x01u) (void)inb(SB16_READ_STATUS);
    if ((status & 0x03u) != 0u || s_hw_running) {
        audio_notify_irq_work();
    }
}

static int16_t *sb16_hw_get_ring(void) {
    return s_sb16_ring;
}

static bool sb16_hw_start(void) {
    if (!sb16_ensure_dma_buffer()) return false;
    uint32_t phys = s_sb16_ring_phys;
    uint16_t word_addr = (uint16_t)((phys >> 1) & 0xFFFFu);
    uint16_t ring_word_len = (uint16_t)(SB16_RING_WORDS - 1u);
    uint16_t period_word_len = (uint16_t)(SB16_PERIOD_WORDS - 1u);

    outb(0xD4u, 0x05u);
    outb(0xD8u, 0x00u);
    outb(0xD6u, 0x59u);
    outb(0xC4u, (uint8_t)(word_addr & 0xFFu));
    outb(0xC4u, (uint8_t)((word_addr >> 8) & 0xFFu));
    outb(0x8Bu, (uint8_t)((phys >> 16) & 0xFEu));
    outb(0xC6u, (uint8_t)(ring_word_len & 0xFFu));
    outb(0xC6u, (uint8_t)((ring_word_len >> 8) & 0xFFu));
    outb(0xD4u, 0x01u);

    if (!s_sb16_rate_configured) {
        sb16_dsp_write(0x41u);
        sb16_dsp_write((uint8_t)(SB16_SAMPLE_RATE >> 8));
        sb16_dsp_write((uint8_t)(SB16_SAMPLE_RATE & 0xFFu));
        s_sb16_rate_configured = true;
    }

    uint8_t st = sb16_read_irq_status();
    if (st & 0x02u) (void)inb(SB16_ACK_16BIT);
    if (st & 0x01u) (void)inb(SB16_READ_STATUS);

    sb16_dsp_write(0xB6u);
    sb16_dsp_write(0x30u);
    sb16_dsp_write((uint8_t)(period_word_len & 0xFFu));
    sb16_dsp_write((uint8_t)((period_word_len >> 8) & 0xFFu));
    return true;
}

static void sb16_hw_stop(void) {
    outb(0xD4u, 0x05u);
    sb16_dsp_write(0xD5u);
    sb16_dsp_write(0xD9u);
    uint8_t st = sb16_read_irq_status();
    if (st & 0x02u) (void)inb(SB16_ACK_16BIT);
    if (st & 0x01u) (void)inb(SB16_READ_STATUS);
}

static void sb16_hw_set_master_vol(uint8_t left, uint8_t right) {
    uint8_t lr = (uint8_t)(((left >> 4) << 4) | (right >> 4));
    outb(SB16_MIXER_ADDR, 0x22u);
    outb(SB16_MIXER_DATA, lr);
    outb(SB16_MIXER_ADDR, 0x04u);
    outb(SB16_MIXER_DATA, lr);
}

static const audio_hw_ops_t s_sb16_ops = {
    .backend_id = AUDIO_BACKEND_SB16,
    .name = "Sound Blaster 16 (Event-Driven Continuous DMA)",
    .dev_info_name = "Sound Blaster 16 (Auto-Init DMA, IRQ5)",
    .supports_irq = true,
    .supports_dma = true,
    .supports_capture = false,
    .sample_rate = SB16_SAMPLE_RATE,
    .capture_rate = SB16_SAMPLE_RATE,
    .ring_frames = SB16_RING_FRAMES,
    .period_frames = SB16_PERIOD_FRAMES,
    .get_dma_ring = sb16_hw_get_ring,
    .get_hw_frame = sb16_hw_read_frame,
    .start = sb16_hw_start,
    .stop = sb16_hw_stop,
    .commit_frames = NULL,
    .set_master_vol = sb16_hw_set_master_vol,
    .capture_start = NULL,
    .capture_stop = NULL,
    .capture_poll_s16 = NULL,
};

static bool pcspk_probe_hw(void) {
    uint8_t p61 = inb(0x61u);
    if (p61 == 0xFFu) return false;
    return true;
}

static void hw_playback_stop_locked(void) {
    if (s_hw_ops && s_hw_running) {
        if (s_hw_ops->stop) s_hw_ops->stop();
        s_hw_running = false;
    }
    for (audio_stream_t *s = g_stream_list; s; s = s->next) {
        audio_stream_internal_t *priv = audio_stream_priv(s);
        if (priv) priv->last_mix_hw_frame = 0ULL;
    }
    s_hw_last_frame = 0u;
    s_hw_total_frames = 0ULL;
    s_hw_write_total_frames = 0ULL;
    __sync_lock_release(&s_audio_work_pending);
}

void sb16_stop(void) {
    audio_lock();
    hw_playback_stop_locked();
    audio_unlock();
}

void audio_stop_all(void) {
    audio_lock();
    for (audio_stream_t *s = g_stream_list; s; s = s->next) {
        s->is_playing = false;
        s->cursor = 0;
        s->fractional_pos = 0.0;
        audio_stream_internal_t *priv = audio_stream_priv(s);
        if (priv) {
            priv->pos_frame = 0;
            priv->pos_phase = audio_fp_zero();
            priv->bresenham_rem = 0;
        }
    }
    hw_playback_stop_locked();
    sound_stop();
    audio_unlock();
}

static void audio_ensure_mix_accumulators(uint32_t needed_frames) {
    if (needed_frames == 0u) needed_frames = SB16_RING_FRAMES;
    if (s_mix_acc_l_cap < (size_t)needed_frames) {
        (void)kgrow_array((void **)&s_mix_acc_l, &s_mix_acc_l_cap,
                          (size_t)needed_frames, sizeof(audio_fp_t), 64u);
    }
    if (s_mix_acc_r_cap < (size_t)needed_frames) {
        (void)kgrow_array((void **)&s_mix_acc_r, &s_mix_acc_r_cap,
                          (size_t)needed_frames, sizeof(audio_fp_t), 64u);
    }
}

bool audio_init(void) {
    ensure_fp_config_init();
    if (g_active_backend != AUDIO_BACKEND_NONE) {
        return true;
    }

    if (!s_audio_tramp_stack_top) {
        s_audio_tramp_stack_top = address_space_get_audio_tramp_stack_top();
    }

    const audio_hw_ops_t *ops = virtio_sound_probe();
    if (!ops) ops = hda_probe();
    if (!ops) ops = ac97_probe();
    if (!ops) ops = es1370_probe();

    if (ops) {
        s_hw_ops = ops;
        g_active_backend = ops->backend_id;
        s_hw_sample_rate = ops->sample_rate ? ops->sample_rate : 44100u;
        s_hw_ring_frames = ops->ring_frames ? ops->ring_frames : SB16_RING_FRAMES;
        s_hw_period_frames = ops->period_frames ? ops->period_frames : SB16_PERIOD_FRAMES;
        audio_ensure_mix_accumulators(s_hw_ring_frames);
        printf("[audio] %s initialized (%u Hz, capture=%s).\n",
               ops->name, s_hw_sample_rate, ops->supports_capture ? "yes" : "no");
        return true;
    }

    if (sb16_reset()) {
        s_sb16_rate_configured = false;
        s_hw_ops = &s_sb16_ops;
        g_active_backend = AUDIO_BACKEND_SB16;
        s_hw_sample_rate = SB16_SAMPLE_RATE;
        s_hw_ring_frames = SB16_RING_FRAMES;
        s_hw_period_frames = SB16_PERIOD_FRAMES;
        sb16_hw_set_master_vol(255u, 255u);
        irq_register_handler(5u, sb16_irq_handler, NULL, 0u);
        irq_enable(5u);
        audio_ensure_mix_accumulators(s_hw_ring_frames);
        printf("[audio] Sound Blaster 16 initialized (Event-Driven Auto-Init DMA, IRQ5).\n");
        return true;
    }

    if (pcspk_probe_hw()) {
        sound_init();
        s_hw_ops = NULL;
        g_active_backend = AUDIO_BACKEND_PC_SPEAKER;
        s_hw_sample_rate = SB16_SAMPLE_RATE;
        return true;
    }

    g_active_backend = AUDIO_BACKEND_NONE;
    return false;
}

int audio_get_active_backend(void) {
    if (g_active_backend == AUDIO_BACKEND_NONE) {
        (void)audio_init();
    }
    return g_active_backend;
}

const char *audio_get_backend_name(void) {
    int b = audio_get_active_backend();
    if (s_hw_ops && b == s_hw_ops->backend_id) return s_hw_ops->name;
    switch (b) {
        case AUDIO_BACKEND_SB16:       return "Sound Blaster 16 (Event-Driven Continuous DMA)";
        case AUDIO_BACKEND_AC97:       return "Intel AC97 PCI Audio";
        case AUDIO_BACKEND_ES1370:     return "Ensoniq AudioPCI (ES1370)";
        case AUDIO_BACKEND_HDA:        return "Intel High Definition Audio (HDA)";
        case AUDIO_BACKEND_VIRTIO_SND: return "VirtIO Sound Device";
        case AUDIO_BACKEND_PC_SPEAKER: return "PC Speaker PWM (Timer 2)";
        default:                       return "None";
    }
}

bool audio_set_fp_config(const audio_fp_config_t *cfg) {
    if (!cfg) return false;
    audio_fp_config_t norm;
    if (!audio_fp_format_normalize(&cfg->pos_format, &norm.pos_format)) return false;
    if (!audio_fp_format_normalize(&cfg->mix_format, &norm.mix_format)) return false;

    void *cur_owner = process_in_process_context() ? (void *)process_get_current() : NULL;
    audio_proc_cfg_t *scratch = cur_owner ? (audio_proc_cfg_t *)kmalloc(sizeof(audio_proc_cfg_t)) : NULL;

    audio_lock();
    ensure_fp_config_init();
    bool custom = !fp_config_is_default(&norm);
    if (!cur_owner) {
        s_fp_config = norm;
        s_fp_config_customized = custom;
    } else {
        audio_proc_cfg_t *pc = ensure_proc_cfg_locked(cur_owner, &scratch);
        if (pc) {
            pc->fp_config = norm;
            pc->has_custom_fp = custom;
        }
    }
    for (audio_stream_t *s = g_stream_list; s; s = s->next) {
        if (cur_owner && s->owner != cur_owner) continue;
        audio_stream_internal_t *priv = audio_stream_priv(s);
        if (priv) {
            priv->pos_phase = audio_fp_convert(priv->pos_phase, &priv->pos_phase_fmt,
                                               &norm.pos_format, NULL);
            priv->pos_phase_fmt = norm.pos_format;
            priv->fp_config = norm;
            priv->has_custom_fp = custom;
        }
    }
    audio_unlock();
    if (scratch) kfree(scratch);
    return true;
}

void audio_get_fp_config(audio_fp_config_t *out_cfg) {
    if (!out_cfg) return;
    ensure_fp_config_init();
    void *cur_owner = process_in_process_context() ? (void *)process_get_current() : NULL;
    audio_lock();
    *out_cfg = s_fp_config;
    if (cur_owner) {
        audio_proc_cfg_t *pc = find_proc_cfg_locked(cur_owner);
        if (pc && pc->has_custom_fp) {
            *out_cfg = pc->fp_config;
        }
        for (audio_stream_t *s = g_stream_list; s; s = s->next) {
            if (s->owner == cur_owner) {
                audio_stream_internal_t *priv = audio_stream_priv(s);
                if (priv && priv->has_custom_fp) {
                    *out_cfg = priv->fp_config;
                    break;
                }
            }
        }
    }
    audio_unlock();
}

void audio_get_stats(audio_stats_t *out_stats) {
    if (!out_stats) return;
    memset(out_stats, 0, sizeof(*out_stats));
    audio_lock();
    out_stats->irq_count = s_irq_count;
    out_stats->refill_count = s_total_refills;
    out_stats->timer_poll_calls = s_timer_poll_calls;
    out_stats->underrun_count = s_underrun_count;
    out_stats->overrun_count = s_overrun_count;
    out_stats->ring_frames = s_hw_ring_frames;
    out_stats->period_frames = s_hw_period_frames;
    out_stats->last_fill_frames = s_last_fill_frames;
    out_stats->sample_rate = s_hw_sample_rate;
    out_stats->running = s_hw_running ? 1u : 0u;
    out_stats->pending_work = s_audio_work_pending ? 1u : 0u;
    out_stats->backend = (uint8_t)g_active_backend;

    if (s_hw_running && s_hw_write_total_frames >= s_hw_total_frames) {
        out_stats->queued_frames = (uint32_t)(s_hw_write_total_frames - s_hw_total_frames);
    }
    audio_unlock();
}

static size_t get_bytes_per_sample(int format) {
    switch (format) {
        case AUDIO_FORMAT_U8:  return 1u;
        case AUDIO_FORMAT_S16: return 2u;
        case AUDIO_FORMAT_S24: return 3u;
        case AUDIO_FORMAT_S32:
        case AUDIO_FORMAT_F32: return 4u;
        case AUDIO_FORMAT_F64: return 8u;
        default:               return 2u;
    }
}

static audio_stream_t *audio_stream_alloc(int format, int channels, uint32_t sample_rate,
                                          const void *data, size_t data_size, size_t ring_size) {
    if (!data || channels <= 0 || sample_rate == 0) return NULL;
    if (format < AUDIO_FORMAT_U8 || format > AUDIO_FORMAT_F64) return NULL;
    ensure_fp_config_init();

    audio_stream_internal_t *priv = kmalloc(sizeof(audio_stream_internal_t));
    if (!priv) return NULL;
    memset(priv, 0, sizeof(audio_stream_internal_t));
    priv->magic = AUDIO_STREAM_INTERNAL_MAGIC;
    priv->cached_vol_bits = float_bits(1.0f);
    priv->vol_num = AUDIO_VOL_DEN;

    audio_stream_t *stream = &priv->pub;
    stream->format      = format;
    stream->channels    = channels;
    stream->sample_rate = sample_rate;
    stream->data        = (const uint8_t *)data;
    stream->data_size   = data_size;
    stream->volume      = 1.0f;
    stream->ring_size   = ring_size;
    stream->owner       = (void *)process_get_current();

    audio_lock();
    audio_proc_cfg_t *pc = find_proc_cfg_locked(stream->owner);
    if (pc && pc->has_custom_fp) {
        priv->has_custom_fp = true;
        priv->fp_config = pc->fp_config;
        priv->pos_phase_fmt = pc->fp_config.pos_format;
    } else {
        priv->has_custom_fp = s_fp_config_customized;
        priv->fp_config = s_fp_config;
        priv->pos_phase_fmt = s_fp_config.pos_format;
    }
    stream->next = g_stream_list;
    g_stream_list = stream;
    audio_unlock();

    return stream;
}

audio_stream_t *audio_stream_create(int format, int channels, uint32_t sample_rate, const void *data, size_t size) {
    if (size == 0) return NULL;
    return audio_stream_alloc(format, channels, sample_rate, data, size, 0u);
}

audio_stream_t *audio_stream_create_ring(int format, int channels, uint32_t sample_rate,
                                         const void *ring_buf, size_t ring_size_samples,
                                         size_t total_expected_samples) {
    if (ring_size_samples == 0 || channels <= 0) return NULL;
    size_t b_per_s = get_bytes_per_sample(format);
    size_t frame_bytes = b_per_s * (size_t)channels;
    size_t data_size = SIZE_MAX;
    if (total_expected_samples > 0u) {
        data_size = (frame_bytes > 0u && total_expected_samples <= (SIZE_MAX / frame_bytes))
            ? (total_expected_samples * frame_bytes)
            : SIZE_MAX;
    }
    return audio_stream_alloc(format, channels, sample_rate, ring_buf, data_size, ring_size_samples);
}

bool audio_stream_is_valid_for_owner(audio_stream_t *stream, void *owner) {
    if (!stream) return false;
    audio_lock();
    bool ok = false;
    for (audio_stream_t *s = g_stream_list; s; s = s->next) {
        if (s == stream) {
            ok = (!owner || s->owner == owner);
            break;
        }
    }
    audio_unlock();
    return ok;
}

void audio_stream_update_buffered(audio_stream_t *stream, size_t buffered_samples, bool is_eof) {
    if (!stream) return;
    audio_lock();
    bool found = false;
    for (audio_stream_t *s = g_stream_list; s; s = s->next) {
        if (s == stream) { found = true; break; }
    }
    if (found) {
        stream->buffered_samples = buffered_samples;
        stream->is_eof = is_eof;
        if (stream->is_playing) {
            audio_mark_work_pending();
            audio_service_pending_locked();
        }
    }
    audio_unlock();
}

static void audio_stop_if_idle_locked(void) {
    for (audio_stream_t *s = g_stream_list; s; s = s->next) {
        if (s->is_playing && s->data_size > 0u) return;
    }
    hw_playback_stop_locked();
    sound_stop();
}

void audio_stream_destroy(audio_stream_t *stream) {
    if (!stream) return;

    audio_lock();
    audio_stream_t **curr = &g_stream_list;
    bool found = false;
    while (*curr) {
        if (*curr == stream) {
            *curr = stream->next;
            found = true;
            break;
        }
        curr = &((*curr)->next);
    }
    if (found) {
        audio_stop_if_idle_locked();
    }
    audio_unlock();

    if (found) {
        kfree(stream);
    }
}

static void audio_cleanup_handles_for_owner_locked(void *owner, void ***out_freelist, size_t *out_fcnt, size_t *out_fcap);

void audio_cleanup_streams_for_owner(void *owner) {
    if (!owner) return;
    audio_stream_t *dead_streams = NULL;
    void **dead_bufs = NULL;
    size_t dead_cnt = 0u;
    size_t dead_cap = 0u;

    audio_lock();
    audio_cleanup_handles_for_owner_locked(owner, &dead_bufs, &dead_cnt, &dead_cap);

    audio_stream_t **curr = &g_stream_list;
    while (*curr) {
        if ((*curr)->owner == owner) {
            audio_stream_t *to_free = *curr;
            *curr = to_free->next;
            to_free->next = dead_streams;
            dead_streams = to_free;
        } else {
            curr = &((*curr)->next);
        }
    }

    audio_proc_cfg_t **pc_curr = &s_proc_cfgs;
    audio_proc_cfg_t *dead_cfg = NULL;
    while (*pc_curr) {
        if ((*pc_curr)->owner == owner) {
            dead_cfg = *pc_curr;
            *pc_curr = dead_cfg->next;
            break;
        }
        pc_curr = &((*pc_curr)->next);
    }

    audio_stop_if_idle_locked();
    audio_unlock();

    for (size_t i = 0u; i < dead_cnt; i++) {
        kfree(dead_bufs[i]);
    }
    if (dead_bufs) {
        kfree(dead_bufs);
    }
    while (dead_streams) {
        audio_stream_t *nxt = dead_streams->next;
        kfree(dead_streams);
        dead_streams = nxt;
    }
    if (dead_cfg) {
        kfree(dead_cfg);
    }
}

void audio_stream_play(audio_stream_t *stream) {
    if (!stream) return;
    audio_lock();
    stream->is_playing = true;
    audio_mark_work_pending();
    audio_service_pending_locked();
    audio_unlock();
}

void audio_stream_pause(audio_stream_t *stream) {
    if (!stream) return;
    audio_lock();
    stream->is_playing = false;
    audio_stop_if_idle_locked();
    audio_unlock();
}

void audio_stream_stop(audio_stream_t *stream) {
    if (!stream) return;
    audio_lock();
    stream->is_playing = false;
    stream->cursor = 0;
    stream->fractional_pos = 0.0;
    audio_stream_internal_t *priv = audio_stream_priv(stream);
    if (priv) {
        priv->pos_frame = 0;
        priv->last_mix_hw_frame = s_hw_running ? s_hw_total_frames : 0ULL;
        priv->pos_phase = audio_fp_zero();
        priv->pos_frac_q24 = 0u;
        priv->bresenham_rem = 0;
    }
    audio_stop_if_idle_locked();
    audio_unlock();
}

void audio_stream_set_volume(audio_stream_t *stream, float volume) {
    if (!stream) return;
    volume = sanitize_volume_f32(volume);
    audio_lock();
    stream->volume = volume;
    audio_stream_internal_t *priv = audio_stream_priv(stream);
    if (priv) {
        priv->cached_vol_bits = float_bits(volume);
        priv->vol_num = volume_bits_to_num(priv->cached_vol_bits);
    }
    audio_unlock();
}

void audio_stream_seek(audio_stream_t *stream, double progress_fraction) {
    if (!stream) return;
    ensure_fp_config_init();

    audio_lock();
    if (stream->data_size == 0 || stream->channels <= 0) {
        audio_unlock();
        return;
    }
    size_t b_per_s = get_bytes_per_sample(stream->format);
    size_t total_samples = stream->data_size / (b_per_s * (size_t)stream->channels);
    if (stream->ring_size > 0u && stream->data_size == SIZE_MAX) {
        total_samples = stream->buffered_samples;
    }
    if (total_samples == 0) {
        audio_unlock();
        return;
    }

    audio_stream_internal_t *priv = audio_stream_priv(stream);
    audio_fp_format_t target_fmt = priv ? priv->fp_config.pos_format : s_fp_config.pos_format;

    audio_fp_format_t frac_fmt = audio_fp_format_make(1u, 32u, false,
                                                      AUDIO_FP_ROUND_HALF_EVEN,
                                                      AUDIO_FP_OVERFLOW_SATURATE);
    audio_fp_t frac = audio_fp_from_f64_bits(&frac_fmt, f64_bits(progress_fraction), NULL);
    audio_fp_t one_frac = audio_fp_one(&frac_fmt, NULL);
    frac = audio_fp_clamp(&frac_fmt, frac, audio_fp_zero(), one_frac);

    audio_fp_t tot_fp = audio_fp_from_u64(&target_fmt, (uint64_t)total_samples, NULL);
    audio_fp_t pos_fp = audio_fp_mul_mixed(tot_fp, &target_fmt, frac, &frac_fmt, &target_fmt, NULL);

    uint64_t whole = audio_fp_to_u64(&target_fmt, pos_fp, AUDIO_FP_ROUND_TRUNC, NULL);
    if (whole > (uint64_t)total_samples) whole = (uint64_t)total_samples;

    if (priv) {
        priv->pos_frame = whole;
        priv->last_mix_hw_frame = s_hw_running ? s_hw_total_frames : 0ULL;
        priv->pos_phase = (whole >= (uint64_t)total_samples)
            ? audio_fp_zero()
            : audio_fp_frac_part(&target_fmt, pos_fp);
        priv->pos_phase_fmt = target_fmt;
        priv->pos_frac_q24 = 0u;
        priv->bresenham_rem = 0;
    }
    stream->cursor = (size_t)whole * b_per_s * (size_t)stream->channels;
    stream->fractional_pos = bits_to_f64(audio_fp_to_f64_bits(&target_fmt, pos_fp));
    audio_unlock();
}

double audio_stream_get_progress(audio_stream_t *stream) {
    if (!stream) return 0.0;
    ensure_fp_config_init();

    audio_lock();
    if (stream->data_size == 0 || stream->channels <= 0) {
        audio_unlock();
        return 0.0;
    }
    size_t b_per_s = get_bytes_per_sample(stream->format);
    size_t total_samples = stream->data_size / (b_per_s * (size_t)stream->channels);
    if (stream->ring_size > 0u && stream->data_size == SIZE_MAX) {
        total_samples = stream->buffered_samples;
    }
    audio_stream_internal_t *priv = audio_stream_priv(stream);
    if (!priv || total_samples == 0) {
        audio_unlock();
        return 0.0;
    }
    audio_fp_format_t pos_fmt = priv->fp_config.pos_format;
    uint64_t pf = priv->pos_frame;
    audio_unlock();

    audio_fp_t p = audio_fp_from_u_ratio(&pos_fmt, pf, (uint64_t)total_samples, NULL);
    audio_fp_t one = audio_fp_one(&pos_fmt, NULL);
    if (audio_fp_cmp(&pos_fmt, p, one) > 0) {
        p = one;
    }
    return bits_to_f64(audio_fp_to_f64_bits(&pos_fmt, p));
}

/* =========================================================================
 * Sample Conversion & Fixed-Point / Fast-Q24 Mixing
 * ========================================================================= */
static inline int32_t f32_bits_to_q24(uint32_t bits) {
    if ((bits & 0x7FFFFFFFu) > 0x7F800000u) return 0; /* NaN */
    uint32_t sign = bits >> 31;
    uint32_t exp = (bits >> 23) & 0xFFu;
    if (exp < 102u) return 0;
    if (exp >= 134u) return sign ? -2147483647 : 2147483647;
    uint32_t sig = (1u << 23) | (bits & 0x7FFFFFu);
    int64_t mag = (exp <= 126u)
        ? (int64_t)(sig >> (126u - exp))
        : ((int64_t)sig << (exp - 126u));
    if (mag > 2147483647LL) mag = 2147483647LL;
    return sign ? -(int32_t)mag : (int32_t)mag;
}

static inline int32_t f64_bits_to_q24(uint64_t bits) {
    if ((bits & 0x7FFFFFFFFFFFFFFFULL) > 0x7FF0000000000000ULL) return 0; /* NaN */
    uint32_t sign = (uint32_t)(bits >> 63);
    uint32_t exp = (uint32_t)((bits >> 52) & 0x7FFu);
    if (exp < 998u) return 0;
    if (exp >= 1030u) return sign ? -2147483647 : 2147483647;
    uint64_t sig = (1ULL << 52) | (bits & 0x000FFFFFFFFFFFFFULL);
    int64_t mag = (exp <= 1022u)
        ? (int64_t)(sig >> ((1023u - exp) + 28u))
        : (int64_t)(sig >> (28u - (exp - 1023u)));
    if (mag > 2147483647LL) mag = 2147483647LL;
    return sign ? -(int32_t)mag : (int32_t)mag;
}

static inline int32_t read_sample_q24(const uint8_t *buf, int format, size_t sample_index,
                                      size_t total_samples) {
    if (sample_index >= total_samples) return 0;
    switch (format) {
        case AUDIO_FORMAT_U8:
            return ((int32_t)buf[sample_index] - 128) << 17;
        case AUDIO_FORMAT_S16:
            return ((int32_t)((const int16_t *)buf)[sample_index]) << 9;
        case AUDIO_FORMAT_S24: {
            const uint8_t *p = &buf[sample_index * 3u];
            int32_t val = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
            if (val & 0x800000) val |= (int32_t)0xFF000000u;
            return val << 1;
        }
        case AUDIO_FORMAT_S32:
            return ((const int32_t *)buf)[sample_index] >> 7;
        case AUDIO_FORMAT_F32:
            return f32_bits_to_q24(((const uint32_t *)buf)[sample_index]);
        case AUDIO_FORMAT_F64:
            return f64_bits_to_q24(((const uint64_t *)buf)[sample_index]);
        default:
            return 0;
    }
}

static audio_fp_t read_sample_fp(const uint8_t *buf, int format, size_t sample_index,
                                 size_t total_samples, const audio_fp_format_t *dst_fmt) {
    if (sample_index >= total_samples) {
        return audio_fp_pcm_midpoint(dst_fmt);
    }

    switch (format) {
        case AUDIO_FORMAT_U8:
            return audio_fp_pcm_u8_to_fp(dst_fmt, buf[sample_index], NULL);
        case AUDIO_FORMAT_S16:
            return audio_fp_pcm_s16_to_fp(dst_fmt, ((const int16_t *)buf)[sample_index], NULL);
        case AUDIO_FORMAT_S24: {
            const uint8_t *p = &buf[sample_index * 3u];
            int32_t val = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
            if (val & 0x800000) val |= (int32_t)0xFF000000u;
            return audio_fp_pcm_s24_to_fp(dst_fmt, val, NULL);
        }
        case AUDIO_FORMAT_S32:
            return audio_fp_pcm_s32_to_fp(dst_fmt, ((const int32_t *)buf)[sample_index], NULL);
        case AUDIO_FORMAT_F32: {
            uint32_t bits = ((const uint32_t *)buf)[sample_index];
            if ((bits & 0x7FFFFFFFu) > 0x7F800000u) return audio_fp_pcm_midpoint(dst_fmt);
            if (dst_fmt->frac_bits > 0u && dst_fmt->int_bits >= 1u) {
                return audio_fp_from_f32_bits(dst_fmt, bits, NULL);
            }
            audio_fp_format_t s1_30 = audio_fp_format_make(1u, 30u, true,
                                                           AUDIO_FP_ROUND_HALF_EVEN,
                                                           AUDIO_FP_OVERFLOW_SATURATE);
            audio_fp_t v = audio_fp_from_f32_bits(&s1_30, bits, NULL);
            audio_fp_t max_one = audio_fp_one(&s1_30, NULL);
            audio_fp_t min_one = audio_fp_neg(&s1_30, max_one, NULL);
            v = audio_fp_clamp(&s1_30, v, min_one, max_one);
            int64_t s64 = ((int64_t)(int32_t)v.raw) << 1;
            if (s64 > 2147483647LL) s64 = 2147483647LL;
            if (s64 < -2147483648LL) s64 = -2147483648LL;
            return audio_fp_pcm_s32_to_fp(dst_fmt, (int32_t)s64, NULL);
        }
        case AUDIO_FORMAT_F64: {
            uint64_t bits = ((const uint64_t *)buf)[sample_index];
            if ((bits & 0x7FFFFFFFFFFFFFFFULL) > 0x7FF0000000000000ULL) return audio_fp_pcm_midpoint(dst_fmt);
            if (dst_fmt->frac_bits > 0u && dst_fmt->int_bits >= 1u) {
                return audio_fp_from_f64_bits(dst_fmt, bits, NULL);
            }
            audio_fp_format_t s1_30 = audio_fp_format_make(1u, 30u, true,
                                                           AUDIO_FP_ROUND_HALF_EVEN,
                                                           AUDIO_FP_OVERFLOW_SATURATE);
            audio_fp_t v = audio_fp_from_f64_bits(&s1_30, bits, NULL);
            audio_fp_t max_one = audio_fp_one(&s1_30, NULL);
            audio_fp_t min_one = audio_fp_neg(&s1_30, max_one, NULL);
            v = audio_fp_clamp(&s1_30, v, min_one, max_one);
            int64_t s64 = ((int64_t)(int32_t)v.raw) << 1;
            if (s64 > 2147483647LL) s64 = 2147483647LL;
            if (s64 < -2147483648LL) s64 = -2147483648LL;
            return audio_fp_pcm_s32_to_fp(dst_fmt, (int32_t)s64, NULL);
        }
        default:
            return audio_fp_pcm_midpoint(dst_fmt);
    }
}

static const uint8_t *audio_resolve_stream_data(audio_stream_t *s, address_space_t **out_space) {
    if (out_space) *out_space = NULL;
    if (!s || !s->data) return NULL;
    const uint8_t *stream_data = s->data;
    if (s->owner) {
        process_t *owner_proc = (process_t *)s->owner;
        if (!process_is_valid(owner_proc) || !owner_proc->is_running) {
            s->is_playing = false;
            return NULL;
        }
        uintptr_t d_addr = (uintptr_t)stream_data;
        if (owner_proc->binary_base && owner_proc->binary_size &&
            d_addr >= PROCESS_HEAP_START &&
            d_addr < PROCESS_HEAP_START + owner_proc->binary_size) {
            return (const uint8_t *)owner_proc->binary_base + (d_addr - PROCESS_HEAP_START);
        }
        address_space_t *as = owner_proc->address_space;
        if (!as) {
            s->is_playing = false;
            return NULL;
        }
        /* Validate current backing page/range BEFORE entering address_space_call_on_stack under lock */
        size_t b_per_s = get_bytes_per_sample(s->format);
        size_t frame_bytes = b_per_s * (size_t)s->channels;
        size_t check_bytes = (s->ring_size > 0u) ? (s->ring_size * frame_bytes) : s->data_size;
        if (check_bytes == 0u || check_bytes > (size_t)128u * 1024u * 1024u) {
            /* Bound validation per step to accessible window if linear/huge */
            audio_stream_internal_t *priv = audio_stream_priv(s);
            uint64_t f0 = priv ? priv->pos_frame : 0ULL;
            uint64_t win_bytes = (uint64_t)s_hw_ring_frames * (uint64_t)frame_bytes;
            if (win_bytes == 0u) win_bytes = 4096u;
            uint64_t off_bytes = f0 * (uint64_t)frame_bytes;
            if (off_bytes >= (uint64_t)s->data_size) off_bytes = 0ULL;
            if (win_bytes > (uint64_t)s->data_size - off_bytes) {
                win_bytes = (uint64_t)s->data_size - off_bytes;
            }
            uintptr_t va0 = (d_addr + (uintptr_t)off_bytes) & ~(uintptr_t)4095u;
            uintptr_t va1 = (d_addr + (uintptr_t)off_bytes + (uintptr_t)win_bytes + 4095u) & ~(uintptr_t)4095u;
            if (va1 > va0 && !address_space_range_mapped(as, (ipo_vaddr_t)va0, (ipo_size_t)(va1 - va0), true)) {
                s->is_playing = false;
                return NULL;
            }
        } else {
            uintptr_t va0 = d_addr & ~(uintptr_t)4095u;
            uintptr_t va1 = (d_addr + check_bytes + 4095u) & ~(uintptr_t)4095u;
            if (va1 <= va0 || !address_space_range_mapped(as, (ipo_vaddr_t)va0, (ipo_size_t)(va1 - va0), true)) {
                s->is_playing = false;
                return NULL;
            }
        }
        if (out_space) *out_space = as;
    }
    return stream_data;
}

static inline bool audio_fetch_sample_idx(audio_stream_t *s, uint64_t *pos_frame,
                                          audio_fp_t *pos_phase, uint32_t *brem,
                                          size_t total_samples, size_t *out_idx, bool commit_eof) {
    uint64_t idx64 = *pos_frame;
    if (s->ring_size > 0u) {
        if (idx64 >= (uint64_t)s->buffered_samples) {
            if (s->is_eof) {
                if (s->looping && total_samples > 0u) {
                    if (!commit_eof) return false;
                    *pos_frame = 0;
                    *pos_phase = audio_fp_zero();
                    if (brem) *brem = 0u;
                    idx64 = 0;
                } else {
                    if (commit_eof) s->is_playing = false;
                    return false;
                }
            } else {
                return false;
            }
        }
        if (total_samples > 0u && idx64 >= (uint64_t)total_samples && s->is_eof) {
            if (s->looping) {
                if (!commit_eof) return false;
                *pos_frame = 0;
                *pos_phase = audio_fp_zero();
                if (brem) *brem = 0u;
                idx64 = 0;
            } else {
                if (commit_eof) s->is_playing = false;
                return false;
            }
        }
        *out_idx = (size_t)(idx64 % s->ring_size);
        return true;
    }

    if (idx64 >= (uint64_t)total_samples) {
        if (s->looping && total_samples > 0u) {
            if (!commit_eof) return false;
            *pos_frame = 0;
            *pos_phase = audio_fp_zero();
            if (brem) *brem = 0u;
            idx64 = 0;
        } else {
            if (commit_eof) s->is_playing = false;
            return false;
        }
    }
    *out_idx = (size_t)idx64;
    return true;
}

static void fp_advance_pos(const audio_fp_format_t *pos_fmt, uint64_t *pos_frame,
                           audio_fp_t *pos_phase, uint32_t *bresenham_rem,
                           uint64_t whole_step, audio_fp_t frac_step,
                           uint32_t src_rate, uint32_t dst_rate) {
    if (pos_fmt->frac_bits == 0u) {
        uint64_t adv = whole_step;
        uint32_t rem = src_rate % dst_rate;
        if (rem > 0u) {
            *bresenham_rem += rem;
            if (*bresenham_rem >= dst_rate) {
                *bresenham_rem -= dst_rate;
                adv++;
            }
        }
        *pos_frame += adv;
        *pos_phase = audio_fp_zero();
        return;
    }

    if (pos_fmt->int_bits >= 1u) {
        audio_fp_t sum = audio_fp_add(pos_fmt, *pos_phase, frac_step, NULL);
        int64_t carry = audio_fp_to_i64(pos_fmt, sum, AUDIO_FP_ROUND_FLOOR, NULL);
        if (carry > 0) {
            audio_fp_t c_fp = audio_fp_from_i64(pos_fmt, carry, NULL);
            *pos_phase = audio_fp_sub(pos_fmt, sum, c_fp, NULL);
            *pos_frame += whole_step + (uint64_t)carry;
        } else {
            *pos_phase = sum;
            *pos_frame += whole_step;
        }
        return;
    }

    uint8_t calc_frac = (pos_fmt->frac_bits > 62u) ? 62u : pos_fmt->frac_bits;
    audio_fp_format_t calc_fmt = audio_fp_format_make(1u, calc_frac, pos_fmt->is_signed != 0u,
                                                      (audio_fp_round_t)pos_fmt->round_mode,
                                                      AUDIO_FP_OVERFLOW_SATURATE);
    audio_fp_t a = audio_fp_convert(*pos_phase, pos_fmt, &calc_fmt, NULL);
    audio_fp_t b = audio_fp_convert(frac_step, pos_fmt, &calc_fmt, NULL);
    audio_fp_t sum = audio_fp_add(&calc_fmt, a, b, NULL);
    int64_t carry = audio_fp_to_i64(&calc_fmt, sum, AUDIO_FP_ROUND_FLOOR, NULL);
    if (carry > 0) {
        sum = audio_fp_sub(&calc_fmt, sum, audio_fp_from_i64(&calc_fmt, carry, NULL), NULL);
    }
    *pos_phase = audio_fp_convert(sum, &calc_fmt, pos_fmt, NULL);
    *pos_frame += whole_step + (uint64_t)(carry > 0 ? carry : 0);
}

static audio_fp_t fp_lerp_sample(const audio_fp_format_t *mix_fmt, audio_fp_t s0, audio_fp_t s1,
                                 audio_fp_t alpha, const audio_fp_format_t *pos_fmt) {
    if (pos_fmt->frac_bits == 0u || alpha.raw == 0ULL) return s0;
    int c = audio_fp_cmp(mix_fmt, s1, s0);
    if (c == 0) return s0;
    if (c > 0) {
        audio_fp_t delta = audio_fp_sub(mix_fmt, s1, s0, NULL);
        audio_fp_t step = audio_fp_mul_mixed(delta, mix_fmt, alpha, pos_fmt, mix_fmt, NULL);
        return audio_fp_add(mix_fmt, s0, step, NULL);
    } else {
        audio_fp_t delta = audio_fp_sub(mix_fmt, s0, s1, NULL);
        audio_fp_t step = audio_fp_mul_mixed(delta, mix_fmt, alpha, pos_fmt, mix_fmt, NULL);
        return audio_fp_sub(mix_fmt, s0, step, NULL);
    }
}

typedef struct {
    audio_stream_t *s;
    const uint8_t  *stream_data;
    size_t          total_samples;
    uint32_t        batch_frames;
    uint32_t        dst_rate;
    uint64_t        whole_step;
    audio_fp_t      frac_step;
    uint32_t        vol_num_l;
    uint32_t        vol_num_r;
    audio_fp_format_t pos_fmt;
    audio_fp_format_t mix_fmt;
    audio_fp_format_t master_mix_fmt;
    bool            use_fast_q24;
    uint32_t        hw_frames_consumed;
} audio_mix_ctx_t;

static audio_mix_ctx_t s_mix_ctx;

static inline int32_t q24_sat_add32(int32_t a, int32_t b) {
    int64_t sum = (int64_t)a + (int64_t)b;
    if (sum > 2147483647LL) return 2147483647;
    if (sum < -2147483648LL) return -2147483647 - 1;
    return (int32_t)sum;
}

static inline int32_t q24_scale_vol(int32_t sample, uint32_t vol_num) {
    if (vol_num == AUDIO_VOL_DEN) return sample;
    return (int32_t)(((int64_t)sample * (int64_t)vol_num) >> 16);
}

static void mix_stream_fast_q24(audio_mix_ctx_t *ctx, audio_stream_internal_t *priv) {
    audio_stream_t *s = ctx->s;
    const uint8_t *stream_data = ctx->stream_data;
    size_t total_samples = ctx->total_samples;
    uint32_t frames = ctx->batch_frames;
    uint32_t src_rate = s->sample_rate;
    uint32_t dst_rate = ctx->dst_rate;
    uint32_t vol_l = ctx->vol_num_l;
    uint32_t vol_r = ctx->vol_num_r;
    uint64_t pos_frame = priv->pos_frame;
    uint32_t brem = priv->bresenham_rem;
    uint64_t whole_step = (uint64_t)src_rate / (uint64_t)dst_rate;
    uint32_t rem_step   = src_rate % dst_rate;
    size_t ch = (size_t)s->channels;
    size_t ch_l_cnt = (ch + 1u) >> 1;
    size_t ch_r_cnt = (ch >= 2u) ? (ch >> 1) : 1u;
    size_t ring_cap = (s->ring_size > 0u ? s->ring_size : total_samples) * ch;
    uint32_t consumed_hw = 0u;

    if (s->format == AUDIO_FORMAT_S16 && s->ring_size == 0u && src_rate == dst_rate && brem == 0u) {
        const int16_t *src = (const int16_t *)stream_data;
        uint32_t i = 0u;
        while (i < frames) {
            if (pos_frame >= (uint64_t)total_samples) {
                if (s->looping && total_samples > 0u) pos_frame = 0;
                else { s->is_playing = false; break; }
            }
            uint64_t avail = (uint64_t)total_samples - pos_frame;
            uint32_t run = frames - i;
            if (avail < (uint64_t)run) run = (uint32_t)avail;
            size_t base = (size_t)pos_frame;

            if (ch == 1u) {
                for (uint32_t k = 0u; k < run; k++) {
                    int32_t base_s = ((int32_t)src[base + k]) << 9;
                    int32_t sl = q24_scale_vol(base_s, vol_l);
                    int32_t sr = q24_scale_vol(base_s, vol_r);
                    s_mix_acc_l[i + k].raw = (uint64_t)(uint32_t)q24_sat_add32((int32_t)s_mix_acc_l[i + k].raw, sl);
                    s_mix_acc_r[i + k].raw = (uint64_t)(uint32_t)q24_sat_add32((int32_t)s_mix_acc_r[i + k].raw, sr);
                }
            } else {
                for (uint32_t k = 0u; k < run; k++) {
                    size_t si = (base + k) * ch;
                    int64_t sum_l = 0, sum_r = 0;
                    for (size_t c = 0u; c < ch; c++) {
                        int32_t sc = ((int32_t)src[si + c]) << 9;
                        if ((c & 1u) == 0u) sum_l += sc;
                        else sum_r += sc;
                    }
                    int32_t sl = q24_scale_vol((int32_t)(sum_l / (int64_t)ch_l_cnt), vol_l);
                    int32_t sr = q24_scale_vol((int32_t)(sum_r / (int64_t)ch_r_cnt), vol_r);
                    s_mix_acc_l[i + k].raw = (uint64_t)(uint32_t)q24_sat_add32((int32_t)s_mix_acc_l[i + k].raw, sl);
                    s_mix_acc_r[i + k].raw = (uint64_t)(uint32_t)q24_sat_add32((int32_t)s_mix_acc_r[i + k].raw, sr);
                }
            }
            pos_frame += (uint64_t)run;
            i += run;
            consumed_hw = i;
        }
    } else {
        audio_fp_t dummy_ph = audio_fp_zero();
        for (uint32_t i = 0u; i < frames; i++) {
            size_t idx = 0u;
            if (!audio_fetch_sample_idx(s, &pos_frame, &dummy_ph, &brem, total_samples, &idx, true)) {
                brem = 0u;
                break;
            }
            uint32_t frac_q24 = (uint32_t)(((uint64_t)brem << 24) / (uint64_t)dst_rate);
            int32_t sl = 0, sr = 0;

            if (whole_step >= 2ULL) {
                uint64_t tap_cnt = whole_step;
                int64_t sum_l = 0, sum_r = 0;
                uint64_t actual_taps = 0u;
                for (uint64_t tap = 0u; tap < tap_cnt; tap++) {
                    uint64_t f = pos_frame + tap;
                    audio_fp_t dph = dummy_ph;
                    size_t tidx = 0u;
                    if (!audio_fetch_sample_idx(s, &f, &dph, NULL, total_samples, &tidx, false)) break;
                    if (ch == 1u) {
                        int32_t v = read_sample_q24(stream_data, s->format, tidx, ring_cap);
                        sum_l += v; sum_r += v;
                    } else {
                        int64_t cl = 0, cr = 0;
                        for (size_t c = 0u; c < ch; c++) {
                            int32_t v = read_sample_q24(stream_data, s->format, tidx * ch + c, ring_cap);
                            if ((c & 1u) == 0u) cl += v;
                            else cr += v;
                        }
                        sum_l += cl / (int64_t)ch_l_cnt;
                        sum_r += cr / (int64_t)ch_r_cnt;
                    }
                    actual_taps++;
                }
                if (actual_taps > 1u) {
                    sum_l /= (int64_t)actual_taps;
                    sum_r /= (int64_t)actual_taps;
                }
                sl = (int32_t)sum_l;
                sr = (int32_t)sum_r;
            } else if (frac_q24 != 0u) {
                uint64_t nf = pos_frame + 1ULL;
                audio_fp_t dph = dummy_ph;
                size_t idx1 = idx;
                if (!audio_fetch_sample_idx(s, &nf, &dph, NULL, total_samples, &idx1, false)) idx1 = idx;
                if (ch == 1u) {
                    int32_t s0 = read_sample_q24(stream_data, s->format, idx, ring_cap);
                    int32_t s1 = read_sample_q24(stream_data, s->format, idx1, ring_cap);
                    sl = s0 + (int32_t)(((int64_t)(s1 - s0) * (int64_t)frac_q24) >> 24);
                    sr = sl;
                } else {
                    int64_t acc_l = 0, acc_r = 0;
                    for (size_t c = 0u; c < ch; c++) {
                        int32_t v0 = read_sample_q24(stream_data, s->format, idx * ch + c, ring_cap);
                        int32_t v1 = read_sample_q24(stream_data, s->format, idx1 * ch + c, ring_cap);
                        int32_t vc = v0 + (int32_t)(((int64_t)(v1 - v0) * (int64_t)frac_q24) >> 24);
                        if ((c & 1u) == 0u) acc_l += vc;
                        else acc_r += vc;
                    }
                    sl = (int32_t)(acc_l / (int64_t)ch_l_cnt);
                    sr = (int32_t)(acc_r / (int64_t)ch_r_cnt);
                }
            } else {
                if (ch == 1u) {
                    sl = read_sample_q24(stream_data, s->format, idx, ring_cap);
                    sr = sl;
                } else {
                    int64_t acc_l = 0, acc_r = 0;
                    for (size_t c = 0u; c < ch; c++) {
                        int32_t vc = read_sample_q24(stream_data, s->format, idx * ch + c, ring_cap);
                        if ((c & 1u) == 0u) acc_l += vc;
                        else acc_r += vc;
                    }
                    sl = (int32_t)(acc_l / (int64_t)ch_l_cnt);
                    sr = (int32_t)(acc_r / (int64_t)ch_r_cnt);
                }
            }

            if (vol_l != AUDIO_VOL_DEN) sl = q24_scale_vol(sl, vol_l);
            if (vol_r != AUDIO_VOL_DEN) sr = q24_scale_vol(sr, vol_r);
            s_mix_acc_l[i].raw = (uint64_t)(uint32_t)q24_sat_add32((int32_t)s_mix_acc_l[i].raw, sl);
            s_mix_acc_r[i].raw = (uint64_t)(uint32_t)q24_sat_add32((int32_t)s_mix_acc_r[i].raw, sr);
            consumed_hw = i + 1u;

            pos_frame += whole_step;
            brem += rem_step;
            if (brem >= dst_rate) {
                brem -= dst_rate;
                pos_frame++;
            }
        }
    }

    ctx->hw_frames_consumed = consumed_hw;
    priv->pos_frame = pos_frame;
    priv->bresenham_rem = brem;
    priv->pos_frac_q24 = (uint32_t)(((uint64_t)brem << 24) / (uint64_t)dst_rate);
    priv->pos_phase = audio_fp_from_u_ratio(&priv->fp_config.pos_format, (uint64_t)brem, (uint64_t)dst_rate, NULL);
    priv->pos_phase_fmt = priv->fp_config.pos_format;
    s->cursor = (size_t)pos_frame * get_bytes_per_sample(s->format) * ch;
}

static void mix_read_stereo_fp(const uint8_t *stream_data, int format, size_t frame_idx,
                               size_t ch, size_t ring_cap, const audio_fp_format_t *fmt,
                               audio_fp_t *out_l, audio_fp_t *out_r) {
    if (ch == 1u) {
        audio_fp_t v = read_sample_fp(stream_data, format, frame_idx, ring_cap, fmt);
        *out_l = v;
        *out_r = v;
        return;
    }
    if (ch == 2u) {
        *out_l = read_sample_fp(stream_data, format, frame_idx * 2u, ring_cap, fmt);
        *out_r = read_sample_fp(stream_data, format, frame_idx * 2u + 1u, ring_cap, fmt);
        return;
    }
    audio_fp_format_t sum_fmt = audio_fp_format_make(12u, fmt->frac_bits > 20u ? 20u : fmt->frac_bits,
                                                     true, AUDIO_FP_ROUND_HALF_EVEN,
                                                     AUDIO_FP_OVERFLOW_SATURATE);
    audio_fp_t sum_l = audio_fp_zero();
    audio_fp_t sum_r = audio_fp_zero();
    size_t cnt_l = (ch + 1u) >> 1;
    size_t cnt_r = ch >> 1;
    for (size_t c = 0u; c < ch; c++) {
        audio_fp_t v = read_sample_fp(stream_data, format, frame_idx * ch + c, ring_cap, &sum_fmt);
        if ((c & 1u) == 0u) sum_l = audio_fp_add(&sum_fmt, sum_l, v, NULL);
        else sum_r = audio_fp_add(&sum_fmt, sum_r, v, NULL);
    }
    if (cnt_l > 1u) sum_l = audio_fp_scale_ratio(&sum_fmt, sum_l, 1, (int64_t)cnt_l, NULL);
    if (cnt_r > 1u) sum_r = audio_fp_scale_ratio(&sum_fmt, sum_r, 1, (int64_t)cnt_r, NULL);
    *out_l = audio_fp_convert(sum_l, &sum_fmt, fmt, NULL);
    *out_r = audio_fp_convert(sum_r, &sum_fmt, fmt, NULL);
}

static void mix_stream_tramp(void *raw_ctx) {
    audio_mix_ctx_t *ctx = (audio_mix_ctx_t *)raw_ctx;
    audio_stream_t *s = ctx->s;
    audio_stream_internal_t *priv = audio_stream_priv(s);
    if (!priv) return;

    if (ctx->use_fast_q24) {
        mix_stream_fast_q24(ctx, priv);
        return;
    }

    const uint8_t *stream_data = ctx->stream_data;
    size_t total_samples = ctx->total_samples;
    uint32_t frames = ctx->batch_frames;
    uint32_t src_rate = s->sample_rate;
    uint32_t dst_rate = ctx->dst_rate;
    uint64_t whole_step = ctx->whole_step;
    audio_fp_t frac_step = ctx->frac_step;
    uint32_t vol_l = ctx->vol_num_l;
    uint32_t vol_r = ctx->vol_num_r;
    const audio_fp_format_t *pos_fmt = &ctx->pos_fmt;
    const audio_fp_format_t *mix_fmt = &ctx->mix_fmt;
    const audio_fp_format_t *master_fmt = &ctx->master_mix_fmt;
    bool convert_to_master = !fp_format_eq(mix_fmt, master_fmt);
    size_t ch = (size_t)s->channels;

    if (!fp_format_eq(&priv->pos_phase_fmt, pos_fmt)) {
        priv->pos_phase = audio_fp_convert(priv->pos_phase, &priv->pos_phase_fmt, pos_fmt, NULL);
        priv->pos_phase_fmt = *pos_fmt;
    }

    uint64_t pos_frame = priv->pos_frame;
    audio_fp_t pos_phase = priv->pos_phase;
    uint32_t brem = priv->bresenham_rem;

    bool exact_1_to_1 = (whole_step == 1ULL && frac_step.raw == 0ULL && pos_phase.raw == 0ULL);
    uint32_t consumed_hw = 0u;

    if (s->format == AUDIO_FORMAT_S16 && s->ring_size == 0u && ch <= 2u && exact_1_to_1) {
        const int16_t *src = (const int16_t *)stream_data;
        uint32_t i = 0;
        while (i < frames) {
            if (pos_frame >= (uint64_t)total_samples) {
                if (s->looping && total_samples > 0u) pos_frame = 0;
                else { s->is_playing = false; break; }
            }
            uint64_t avail = (uint64_t)total_samples - pos_frame;
            uint32_t run = frames - i;
            if (avail < (uint64_t)run) run = (uint32_t)avail;
            size_t base = (size_t)pos_frame;

            if (ch == 1u) {
                for (uint32_t k = 0; k < run; k++) {
                    audio_fp_t base_s = audio_fp_pcm_s16_to_fp(mix_fmt, src[base + k], NULL);
                    audio_fp_t sl = (vol_l != AUDIO_VOL_DEN) ? audio_fp_pcm_scale_vol(mix_fmt, base_s, vol_l, AUDIO_VOL_DEN, NULL) : base_s;
                    audio_fp_t sr = (vol_r != AUDIO_VOL_DEN) ? audio_fp_pcm_scale_vol(mix_fmt, base_s, vol_r, AUDIO_VOL_DEN, NULL) : base_s;
                    if (convert_to_master) {
                        sl = audio_fp_convert(sl, mix_fmt, master_fmt, NULL);
                        sr = audio_fp_convert(sr, mix_fmt, master_fmt, NULL);
                    }
                    s_mix_acc_l[i + k] = audio_fp_pcm_mix_add(master_fmt, s_mix_acc_l[i + k], sl, NULL);
                    s_mix_acc_r[i + k] = audio_fp_pcm_mix_add(master_fmt, s_mix_acc_r[i + k], sr, NULL);
                }
            } else {
                for (uint32_t k = 0; k < run; k++) {
                    size_t si = (base + k) * 2u;
                    audio_fp_t sl = audio_fp_pcm_s16_to_fp(mix_fmt, src[si], NULL);
                    audio_fp_t sr = audio_fp_pcm_s16_to_fp(mix_fmt, src[si + 1u], NULL);
                    if (vol_l != AUDIO_VOL_DEN) sl = audio_fp_pcm_scale_vol(mix_fmt, sl, vol_l, AUDIO_VOL_DEN, NULL);
                    if (vol_r != AUDIO_VOL_DEN) sr = audio_fp_pcm_scale_vol(mix_fmt, sr, vol_r, AUDIO_VOL_DEN, NULL);
                    if (convert_to_master) {
                        sl = audio_fp_convert(sl, mix_fmt, master_fmt, NULL);
                        sr = audio_fp_convert(sr, mix_fmt, master_fmt, NULL);
                    }
                    s_mix_acc_l[i + k] = audio_fp_pcm_mix_add(master_fmt, s_mix_acc_l[i + k], sl, NULL);
                    s_mix_acc_r[i + k] = audio_fp_pcm_mix_add(master_fmt, s_mix_acc_r[i + k], sr, NULL);
                }
            }
            pos_frame += (uint64_t)run;
            i += run;
            consumed_hw = i;
        }
    } else {
        size_t ring_cap = (s->ring_size > 0u ? s->ring_size : total_samples) * ch;
        for (uint32_t i = 0; i < frames; i++) {
            size_t idx = 0u;
            if (!audio_fetch_sample_idx(s, &pos_frame, &pos_phase, &brem, total_samples, &idx, true)) {
                break;
            }
            audio_fp_t sl, sr;

            if (whole_step >= 2ULL) {
                uint64_t tap_cnt = whole_step;
                audio_fp_format_t acc_fmt = audio_fp_format_make(10u, 21u, true,
                                                                 AUDIO_FP_ROUND_HALF_EVEN,
                                                                 AUDIO_FP_OVERFLOW_SATURATE);
                audio_fp_t sum_l = audio_fp_zero();
                audio_fp_t sum_r = audio_fp_zero();
                uint64_t actual_taps = 0u;
                for (uint64_t tap = 0u; tap < tap_cnt; tap++) {
                    uint64_t f = pos_frame + tap;
                    audio_fp_t dph = pos_phase;
                    size_t tidx = 0u;
                    if (!audio_fetch_sample_idx(s, &f, &dph, NULL, total_samples, &tidx, false)) break;
                    audio_fp_t vl, vr;
                    mix_read_stereo_fp(stream_data, s->format, tidx, ch, ring_cap, &acc_fmt, &vl, &vr);
                    sum_l = audio_fp_add(&acc_fmt, sum_l, vl, NULL);
                    sum_r = audio_fp_add(&acc_fmt, sum_r, vr, NULL);
                    actual_taps++;
                }
                if (actual_taps > 1u) {
                    sum_l = audio_fp_scale_ratio(&acc_fmt, sum_l, 1, (int64_t)actual_taps, NULL);
                    sum_r = audio_fp_scale_ratio(&acc_fmt, sum_r, 1, (int64_t)actual_taps, NULL);
                }
                sl = audio_fp_convert(sum_l, &acc_fmt, mix_fmt, NULL);
                sr = audio_fp_convert(sum_r, &acc_fmt, mix_fmt, NULL);
            } else if (pos_fmt->frac_bits > 0u && pos_phase.raw != 0ULL) {
                uint64_t next_frame = pos_frame + 1ULL;
                audio_fp_t dummy_phase = pos_phase;
                size_t idx1 = idx;
                if (!audio_fetch_sample_idx(s, &next_frame, &dummy_phase, NULL, total_samples, &idx1, false)) {
                    idx1 = idx;
                }
                audio_fp_t l0, r0, l1, r1;
                mix_read_stereo_fp(stream_data, s->format, idx, ch, ring_cap, mix_fmt, &l0, &r0);
                mix_read_stereo_fp(stream_data, s->format, idx1, ch, ring_cap, mix_fmt, &l1, &r1);
                sl = fp_lerp_sample(mix_fmt, l0, l1, pos_phase, pos_fmt);
                sr = fp_lerp_sample(mix_fmt, r0, r1, pos_phase, pos_fmt);
            } else {
                mix_read_stereo_fp(stream_data, s->format, idx, ch, ring_cap, mix_fmt, &sl, &sr);
            }

            if (vol_l != AUDIO_VOL_DEN) sl = audio_fp_pcm_scale_vol(mix_fmt, sl, vol_l, AUDIO_VOL_DEN, NULL);
            if (vol_r != AUDIO_VOL_DEN) sr = audio_fp_pcm_scale_vol(mix_fmt, sr, vol_r, AUDIO_VOL_DEN, NULL);
            if (convert_to_master) {
                sl = audio_fp_convert(sl, mix_fmt, master_fmt, NULL);
                sr = audio_fp_convert(sr, mix_fmt, master_fmt, NULL);
            }
            s_mix_acc_l[i] = audio_fp_pcm_mix_add(master_fmt, s_mix_acc_l[i], sl, NULL);
            s_mix_acc_r[i] = audio_fp_pcm_mix_add(master_fmt, s_mix_acc_r[i], sr, NULL);
            consumed_hw = i + 1u;

            fp_advance_pos(pos_fmt, &pos_frame, &pos_phase, &brem,
                           whole_step, frac_step, src_rate, dst_rate);
        }
    }

    ctx->hw_frames_consumed = consumed_hw;
    priv->pos_frame = pos_frame;
    priv->pos_phase = pos_phase;
    priv->bresenham_rem = brem;
    s->cursor = (size_t)pos_frame * get_bytes_per_sample(s->format) * ch;
}

static int mix_into_hw_ring_locked(uint64_t write_frame_start, uint32_t num_frames) {
    ensure_fp_config_init();
    if (!s_hw_ops || !s_hw_ops->get_dma_ring || num_frames == 0u) return 0;
    int16_t *dma_ring = s_hw_ops->get_dma_ring();
    if (!dma_ring) return 0;

    if (s_mix_acc_l_cap < (size_t)num_frames || s_mix_acc_r_cap < (size_t)num_frames) {
        return 0;
    }

    bool ring_is_pow2 = (s_hw_ring_frames > 0u && (s_hw_ring_frames & (s_hw_ring_frames - 1u)) == 0u);
    uint32_t ring_mask = ring_is_pow2 ? (s_hw_ring_frames - 1u) : 0u;
    uint32_t dst_rate = s_hw_sample_rate ? s_hw_sample_rate : 44100u;
    bool any_custom_fp = s_fp_config_customized;
    for (audio_stream_t *sc = g_stream_list; sc && !any_custom_fp; sc = sc->next) {
        if (!sc->is_playing) continue;
        audio_stream_internal_t *sc_priv = audio_stream_priv(sc);
        if (sc_priv && sc_priv->has_custom_fp) any_custom_fp = true;
    }
    audio_fp_t mid = audio_fp_pcm_midpoint(&s_fp_config.mix_format);
    for (uint32_t i = 0; i < num_frames; i++) {
        s_mix_acc_l[i] = mid;
        s_mix_acc_r[i] = mid;
    }

    int active_streams = 0;
    for (audio_stream_t *s = g_stream_list; s; s = s->next) {
        if (!s->is_playing || s->data_size == 0 || s->channels <= 0 || s->sample_rate == 0) {
            continue;
        }
        size_t b_per_s = get_bytes_per_sample(s->format);
        size_t total_samples = s->data_size / (b_per_s * (size_t)s->channels);
        if (total_samples == 0) continue;

        audio_stream_internal_t *priv = audio_stream_priv(s);
        if (!priv) continue;

        uint32_t vol_num = sync_stream_vol(s, priv);
        uint8_t mv_l = s_kernel_master_vol_l;
        uint8_t mv_r = s_kernel_master_vol_r;
        if (s->owner) {
            audio_proc_cfg_t *pc = find_proc_cfg_locked(s->owner);
            if (pc) {
                mv_l = pc->master_vol_l;
                mv_r = pc->master_vol_r;
            }
        }
        uint32_t eff_vol_l = (vol_num * (uint32_t)mv_l + 127u) / 255u;
        uint32_t eff_vol_r = (vol_num * (uint32_t)mv_r + 127u) / 255u;
        if (eff_vol_l == 0u && eff_vol_r == 0u) continue;

        address_space_t *target_space = NULL;
        const uint8_t *stream_data = audio_resolve_stream_data(s, &target_space);
        if (!stream_data) continue;

        active_streams++;
        const audio_fp_config_t *stream_fp = priv->has_custom_fp ? &priv->fp_config : &s_fp_config;

        s_mix_ctx.s = s;
        s_mix_ctx.stream_data = stream_data;
        s_mix_ctx.total_samples = total_samples;
        s_mix_ctx.batch_frames = num_frames;
        s_mix_ctx.dst_rate = dst_rate;
        s_mix_ctx.pos_fmt = stream_fp->pos_format;
        s_mix_ctx.mix_fmt = stream_fp->mix_format;
        s_mix_ctx.master_mix_fmt = s_fp_config.mix_format;
        s_mix_ctx.use_fast_q24 = (!any_custom_fp && !priv->has_custom_fp && !s_fp_config_customized);
        s_mix_ctx.whole_step = (uint64_t)s->sample_rate / (uint64_t)dst_rate;
        if (!s_mix_ctx.use_fast_q24) {
            uint32_t rem = s->sample_rate % dst_rate;
            s_mix_ctx.frac_step = audio_fp_from_u_ratio(
                &s_mix_ctx.pos_fmt, (uint64_t)rem, (uint64_t)dst_rate, NULL);
        } else {
            s_mix_ctx.frac_step = audio_fp_zero();
        }
        s_mix_ctx.vol_num_l = eff_vol_l;
        s_mix_ctx.vol_num_r = eff_vol_r;
        s_mix_ctx.hw_frames_consumed = 0u;

        if (target_space) {
            if (!s_audio_tramp_stack_top) {
                s_audio_tramp_stack_top = address_space_get_audio_tramp_stack_top();
            }
            address_space_call_on_stack(target_space, mix_stream_tramp,
                                        &s_mix_ctx, s_audio_tramp_stack_top);
        } else {
            mix_stream_tramp(&s_mix_ctx);
        }
        if (s_mix_ctx.hw_frames_consumed > 0u) {
            priv->last_mix_hw_frame = write_frame_start + (uint64_t)s_mix_ctx.hw_frames_consumed;
        }
    }

    if (!any_custom_fp) {
        for (uint32_t i = 0; i < num_frames; i++) {
            uint32_t ring_idx = ring_is_pow2
                ? (uint32_t)((write_frame_start + i) & ring_mask)
                : (uint32_t)((write_frame_start + i) % s_hw_ring_frames);
            int32_t al = ((int32_t)s_mix_acc_l[i].raw + 256) >> 9;
            int32_t ar = ((int32_t)s_mix_acc_r[i].raw + 256) >> 9;
            if (al > 32767) al = 32767; else if (al < -32768) al = -32768;
            if (ar > 32767) ar = 32767; else if (ar < -32768) ar = -32768;
            dma_ring[ring_idx * 2u]      = (int16_t)al;
            dma_ring[ring_idx * 2u + 1u] = (int16_t)ar;
        }
    } else {
        for (uint32_t i = 0; i < num_frames; i++) {
            uint32_t ring_idx = ring_is_pow2
                ? (uint32_t)((write_frame_start + i) & ring_mask)
                : (uint32_t)((write_frame_start + i) % s_hw_ring_frames);
            dma_ring[ring_idx * 2u]      = audio_fp_to_pcm_s16(&s_fp_config.mix_format, s_mix_acc_l[i], NULL);
            dma_ring[ring_idx * 2u + 1u] = audio_fp_to_pcm_s16(&s_fp_config.mix_format, s_mix_acc_r[i], NULL);
        }
    }

    if (s_hw_ops->commit_frames) {
        s_hw_ops->commit_frames(write_frame_start, num_frames);
    }
    return active_streams;
}

static inline uint32_t hw_target_lead_frames(void) {
    uint32_t lead = s_hw_period_frames * 2u;
    if (lead < 2048u) lead = 2048u;
    uint32_t half = s_hw_ring_frames / 2u;
    if (half > 0u && lead > half) lead = half;
    return lead;
}

static void hw_playback_start_locked(void) {
    if (s_hw_running || !s_hw_ops || !s_hw_ops->get_dma_ring) return;
    int16_t *dma_ring = s_hw_ops->get_dma_ring();
    if (!dma_ring) return;

    memset(dma_ring, 0, (size_t)s_hw_ring_frames * 4u);
    s_hw_last_frame = 0u;
    s_hw_total_frames = 0ULL;
    s_hw_write_total_frames = 0ULL;
    s_last_hw_service_ms = timer_millis();

    uint32_t target_lead = hw_target_lead_frames();
    if (s_hw_ops->start && !s_hw_ops->start()) {
        return;
    }
    s_hw_running = true;

    (void)mix_into_hw_ring_locked(0ULL, target_lead);
    s_hw_write_total_frames = (uint64_t)target_lead;
    s_last_fill_frames = target_lead;
    s_total_refills++;
}

static uint64_t read_live_hw_total_frames_locked(void) {
    if (!s_hw_ops || !s_hw_ops->get_hw_frame) return s_hw_total_frames;
    uint32_t mask = s_hw_ring_frames - 1u;
    uint32_t hw_ring = s_hw_ops->get_hw_frame() & mask;
    uint32_t delta_hw = (hw_ring - s_hw_last_frame) & mask;

    uint32_t now_ms = timer_millis();
    uint32_t dt_ms = now_ms - s_last_hw_service_ms;
    s_last_hw_service_ms = now_ms;

    uint64_t full_wraps = 0ULL;
    if (dt_ms > 150u && s_hw_ops->backend_id != AUDIO_BACKEND_VIRTIO_SND) {
        uint64_t expected_frames = ((uint64_t)dt_ms * (uint64_t)s_hw_sample_rate) / 1000ULL;
        if (expected_frames > (uint64_t)delta_hw + ((uint64_t)s_hw_ring_frames >> 1)) {
            uint64_t extra = (expected_frames - (uint64_t)delta_hw + ((uint64_t)s_hw_ring_frames >> 1)) /
                             (uint64_t)s_hw_ring_frames;
            full_wraps = extra * (uint64_t)s_hw_ring_frames;
        }
    }

    s_hw_last_frame = hw_ring;
    s_hw_total_frames += full_wraps + (uint64_t)delta_hw;
    return s_hw_total_frames;
}

static void hw_playback_service_locked(void) {
    bool any_playing = false;
    for (audio_stream_t *s = g_stream_list; s; s = s->next) {
        if (s->is_playing && s->data_size > 0u) {
            any_playing = true;
            break;
        }
    }

    if (!any_playing) {
        if (s_hw_running) hw_playback_stop_locked();
        return;
    }

    if (!s_hw_running) {
        hw_playback_start_locked();
        return;
    }

    uint32_t ring_mask = s_hw_ring_frames - 1u;
    uint32_t target_lead = hw_target_lead_frames();
    uint32_t max_safe_lead = s_hw_ring_frames - s_hw_period_frames;
    uint64_t live_hw = read_live_hw_total_frames_locked();
    int16_t *dma_ring = s_hw_ops->get_dma_ring();

    uint32_t queued = 0u;
    if (s_hw_write_total_frames < live_hw) {
        s_underrun_count++;
        if (dma_ring) {
            for (uint32_t i = 0u; i < s_hw_period_frames; i++) {
                uint32_t ridx = (uint32_t)((live_hw + (uint64_t)i) & ring_mask);
                dma_ring[ridx * 2u] = 0;
                dma_ring[ridx * 2u + 1u] = 0;
            }
        }
        s_hw_write_total_frames = live_hw + (uint64_t)s_hw_period_frames;
        queued = s_hw_period_frames;
    } else {
        uint64_t diff = s_hw_write_total_frames - live_hw;
        if (diff > (uint64_t)max_safe_lead) {
            s_overrun_count++;
            return;
        }
        queued = (uint32_t)diff;
    }

    if (queued < target_lead) {
        uint32_t to_fill = target_lead - queued;
        (void)mix_into_hw_ring_locked(s_hw_write_total_frames, to_fill);
        s_hw_write_total_frames += (uint64_t)to_fill;
        s_last_fill_frames = to_fill;
        s_total_refills++;
    }

    /* Check again in case stream hit non-looping EOF during mix */
    bool still_playing = false;
    for (audio_stream_t *s = g_stream_list; s; s = s->next) {
        if (s->is_playing && s->data_size > 0u) { still_playing = true; break; }
    }
    if (!still_playing) {
        hw_playback_stop_locked();
    }
}

/* =========================================================================
 * PC Speaker Fallback (Wall-Clock Advantaged Square Wave)
 * ========================================================================= */
typedef struct {
    audio_stream_t *s;
    const uint8_t  *stream_data;
    size_t          total_samples;
    uint32_t        test_pts;
    uint32_t        pt_stride;
    int32_t        *pts_q24;
    size_t          pts_cap;
} pcspk_ctx_t;

static pcspk_ctx_t s_pcspk_ctx;

static void pcspk_sample_tramp(void *raw_ctx) {
    pcspk_ctx_t *ctx = (pcspk_ctx_t *)raw_ctx;
    audio_stream_t *s = ctx->s;
    audio_stream_internal_t *priv = audio_stream_priv(s);
    if (!priv || !ctx->pts_q24) return;

    uint64_t frame = priv->pos_frame;
    uint32_t brem = priv->bresenham_rem;
    uint64_t step_frames = ((uint64_t)s->sample_rate * (uint64_t)ctx->pt_stride);
    uint64_t whole_adv = step_frames / SB16_SAMPLE_RATE;
    uint32_t rem_adv   = (uint32_t)(step_frames % SB16_SAMPLE_RATE);
    uint32_t vol_num = sync_stream_vol(s, priv);
    size_t ch = (size_t)s->channels;
    size_t ring_cap = (s->ring_size > 0u ? s->ring_size : ctx->total_samples) * ch;
    audio_fp_t dummy_ph = audio_fp_zero();

    for (uint32_t pt = 0; pt < ctx->test_pts; pt++) {
        size_t s_idx = 0u;
        if (!audio_fetch_sample_idx(s, &frame, &dummy_ph, &brem, ctx->total_samples, &s_idx, true)) {
            break;
        }
        int32_t v = read_sample_q24(ctx->stream_data, s->format, s_idx * ch, ring_cap);
        v = q24_scale_vol(v, vol_num);
        ctx->pts_q24[pt] = q24_sat_add32(ctx->pts_q24[pt], v);

        frame += whole_adv;
        brem += rem_adv;
        if (brem >= SB16_SAMPLE_RATE) {
            brem -= SB16_SAMPLE_RATE;
            frame++;
        }
    }

    priv->pos_frame = frame;
    priv->bresenham_rem = brem;
}

static void pcspk_service_locked(void) {
    static bool s_pcspk_hw_active = false;
    uint32_t now_ms = timer_millis();
    uint32_t dt_ms = (s_pcspk_last_ms == 0u) ? 6u : (now_ms - s_pcspk_last_ms);
    if (dt_ms == 0u) return;
    if (dt_ms > 50u) dt_ms = 50u;
    s_pcspk_last_ms = now_ms;

    if (!g_stream_list) {
        if (s_pcspk_hw_active) {
            sound_stop();
            s_pcspk_hw_active = false;
        }
        return;
    }

    uint32_t test_pts = 64u;
    uint32_t num_mixer_samples = (SB16_SAMPLE_RATE * dt_ms) / 1000u;
    if (num_mixer_samples < test_pts) num_mixer_samples = test_pts;
    uint32_t pt_stride = num_mixer_samples / test_pts;
    if (pt_stride == 0u) pt_stride = 1u;

    int active_count = 0;
    if (!kgrow_array((void **)&s_pcspk_ctx.pts_q24, &s_pcspk_ctx.pts_cap,
                     (size_t)test_pts, sizeof(int32_t), (size_t)test_pts)) {
        return;
    }
    memset(s_pcspk_ctx.pts_q24, 0, (size_t)test_pts * sizeof(int32_t));

    for (audio_stream_t *s = g_stream_list; s; s = s->next) {
        if (!s->is_playing || s->data_size == 0u || s->sample_rate == 0u || s->channels <= 0) {
            continue;
        }
        size_t b_per_s = get_bytes_per_sample(s->format);
        size_t total_samples = s->data_size / (b_per_s * (size_t)s->channels);
        if (total_samples == 0u) continue;

        address_space_t *target_space = NULL;
        const uint8_t *stream_data = audio_resolve_stream_data(s, &target_space);
        if (!stream_data) continue;

        active_count++;
        s_pcspk_ctx.s = s;
        s_pcspk_ctx.stream_data = stream_data;
        s_pcspk_ctx.total_samples = total_samples;
        s_pcspk_ctx.test_pts = test_pts;
        s_pcspk_ctx.pt_stride = pt_stride;

        if (target_space) {
            if (!s_audio_tramp_stack_top) {
                s_audio_tramp_stack_top = address_space_get_audio_tramp_stack_top();
            }
            address_space_call_on_stack(target_space, pcspk_sample_tramp,
                                        &s_pcspk_ctx, s_audio_tramp_stack_top);
        } else {
            pcspk_sample_tramp(&s_pcspk_ctx);
        }
    }

    int32_t prev_val = 0;
    int32_t peak_amp = 0;
    int zero_crossings = 0;
    for (uint32_t pt = 0; pt < test_pts; pt++) {
        int32_t v = s_pcspk_ctx.pts_q24[pt];
        int32_t av = (v < 0) ? -v : v;
        if (av > peak_amp) peak_amp = av;
        if ((prev_val < 0 && v >= 0) || (prev_val >= 0 && v < 0)) zero_crossings++;
        prev_val = v;
    }

    int32_t thresh = (1 << 24) / 50;
    if (active_count > 0 && peak_amp > thresh && zero_crossings > 0) {
        uint32_t eff_rate = SB16_SAMPLE_RATE / pt_stride;
        uint32_t freq = ((uint32_t)zero_crossings * eff_rate) / (2u * test_pts);
        if (freq > 0u) {
            sound_play(freq);
            s_pcspk_hw_active = true;
        } else if (s_pcspk_hw_active) {
            sound_stop();
            s_pcspk_hw_active = false;
        }
    } else if (s_pcspk_hw_active) {
        sound_stop();
        s_pcspk_hw_active = false;
    }
}

static void audio_service_pending_locked(void) {
    if (g_active_backend == AUDIO_BACKEND_NONE) return;
    ensure_fp_config_init();
    capture_service_locked();
    if (!s_audio_work_pending) return;

    for (int pass = 0; pass < 2; pass++) {
        __sync_lock_release(&s_audio_work_pending);
        if (s_hw_ops && g_active_backend == s_hw_ops->backend_id) {
            hw_playback_service_locked();
        } else if (g_active_backend == AUDIO_BACKEND_PC_SPEAKER) {
            pcspk_service_locked();
        }
        if (!s_audio_work_pending) break;
    }
}

void audio_service_pending(void) {
    if (g_active_backend == AUDIO_BACKEND_NONE) return;
    ensure_fp_config_init();
    if (!s_audio_work_pending) return;

    smp_preempt_disable();
    if (__sync_lock_test_and_set(&s_audio_lock, 1)) {
        smp_preempt_enable();
        return;
    }
    __atomic_store_n(&s_audio_lock_owner, (int32_t)smp_get_current_cpu_id(), __ATOMIC_RELEASE);
    audio_service_pending_locked();
    __atomic_store_n(&s_audio_lock_owner, -1, __ATOMIC_RELEASE);
    __sync_lock_release(&s_audio_lock);
    smp_preempt_enable();
}

void audio_poll(void) {
    audio_service_pending();
}

void audio_tick(void) {
    audio_mark_work_pending();
    audio_service_pending();
}

/* =========================================================================
 * Public Versioned Audio Platform API (<ipo/audio.h>) with Full Capture
 * ========================================================================= */
typedef struct {
    bool            used;
    bool            is_capture;
    void           *owner;
    audio_stream_t *stream;
    uint8_t        *ring_buf;
    size_t          ring_frames;
    size_t          frame_bytes;
    int32_t         format;
    int32_t         channels;
    uint64_t        written_frames;
    uint64_t        read_frames;
    uint32_t        sample_rate;
    uint32_t        resamp_rem;
    bool            paused;
    float           gain;
    uint64_t        cap_overruns;
} ipo_audio_slot_t;

static ipo_audio_slot_t *s_audio_handles = NULL;
static size_t            s_audio_handles_cap = 0u;
static int16_t          *s_cap_scratch = NULL;
static size_t            s_cap_scratch_frames_cap = 0u;

static void write_converted_s16_frame(uint8_t *dst_frame, int format, int channels,
                                      int16_t l, int16_t r) {
    int32_t mono = ((int32_t)l + (int32_t)r) >> 1;
    for (int c = 0; c < channels; c++) {
        int32_t s16 = (channels == 1) ? mono : (((c & 1) == 0) ? (int32_t)l : (int32_t)r);
        switch (format) {
            case AUDIO_FORMAT_U8:
                dst_frame[c] = (uint8_t)((s16 >> 8) + 128);
                break;
            case AUDIO_FORMAT_S16:
                ((int16_t *)dst_frame)[c] = (int16_t)s16;
                break;
            case AUDIO_FORMAT_S24: {
                int32_t s24 = s16 << 8;
                uint8_t *p = dst_frame + (size_t)c * 3u;
                p[0] = (uint8_t)(s24 & 0xFF);
                p[1] = (uint8_t)((s24 >> 8) & 0xFF);
                p[2] = (uint8_t)((s24 >> 16) & 0xFF);
                break;
            }
            case AUDIO_FORMAT_S32:
                ((int32_t *)dst_frame)[c] = s16 << 16;
                break;
            case AUDIO_FORMAT_F32: {
                float f = (float)s16 / 32768.0f;
                memcpy(dst_frame + (size_t)c * 4u, &f, 4u);
                break;
            }
            case AUDIO_FORMAT_F64: {
                double d = (double)s16 / 32768.0;
                memcpy(dst_frame + (size_t)c * 8u, &d, 8u);
                break;
            }
            default:
                break;
        }
    }
}

static void capture_service_locked(void) {
    if (!s_hw_ops || !s_hw_ops->supports_capture || !s_hw_ops->capture_poll_s16) return;
    bool any_cap = false;
    for (size_t i = 0u; i < s_audio_handles_cap; i++) {
        if (s_audio_handles[i].used && s_audio_handles[i].is_capture && !s_audio_handles[i].paused) {
            any_cap = true;
            break;
        }
    }
    if (!any_cap) return;

    uint32_t hw_rate = s_hw_ops->capture_rate ? s_hw_ops->capture_rate : 44100u;
    size_t want_frames = (s_hw_ops->period_frames > 1024u) ? (size_t)s_hw_ops->period_frames : 1024u;
    if (!s_cap_scratch || s_cap_scratch_frames_cap < want_frames) {
        int16_t *ns = (int16_t *)krealloc(s_cap_scratch, want_frames * 2u * sizeof(int16_t));
        if (!ns) return;
        s_cap_scratch = ns;
        s_cap_scratch_frames_cap = want_frames;
    }
    uint32_t got = s_hw_ops->capture_poll_s16(s_cap_scratch, (uint32_t)s_cap_scratch_frames_cap);
    if (got == 0u) return;

    for (size_t i = 0u; i < s_audio_handles_cap; i++) {
        ipo_audio_slot_t *sl = &s_audio_handles[i];
        if (!sl->used || !sl->is_capture || sl->paused || !sl->ring_buf) continue;
        uint32_t dst_rate = sl->sample_rate ? sl->sample_rate : hw_rate;
        uint64_t rem64 = (uint64_t)sl->resamp_rem;
        for (uint32_t f = 0u; f < got; f++) {
            rem64 += (uint64_t)dst_rate;
            while (rem64 >= (uint64_t)hw_rate) {
                rem64 -= (uint64_t)hw_rate;
                uint64_t used_cnt = sl->written_frames - sl->read_frames;
                if (used_cnt >= sl->ring_frames) {
                    sl->read_frames = sl->written_frames - (sl->ring_frames - 1u);
                    sl->cap_overruns++;
                }
                size_t wi = (size_t)(sl->written_frames % sl->ring_frames);
                write_converted_s16_frame(sl->ring_buf + wi * sl->frame_bytes,
                                          sl->format, sl->channels,
                                          s_cap_scratch[f * 2u], s_cap_scratch[f * 2u + 1u]);
                sl->written_frames++;
            }
        }
        sl->resamp_rem = (uint32_t)rem64;
    }
}

static void audio_cleanup_handles_for_owner_locked(void *owner, void ***out_freelist, size_t *out_fcnt, size_t *out_fcap) {
    bool any_cap_left = false;
    for (size_t i = 0u; i < s_audio_handles_cap; i++) {
        if (!s_audio_handles[i].used) continue;
        if (s_audio_handles[i].owner == owner) {
            if (s_audio_handles[i].stream) {
                s_audio_handles[i].stream->is_playing = false;
            }
            if (s_audio_handles[i].ring_buf && out_freelist && out_fcnt && out_fcap) {
                if (*out_fcnt >= *out_fcap) {
                    size_t ncap = (*out_fcap == 0u) ? 8u : (*out_fcap * 2u);
                    void **nl = (void **)krealloc(*out_freelist, ncap * sizeof(void *));
                    if (nl) {
                        *out_freelist = nl;
                        *out_fcap = ncap;
                    }
                }
                if (*out_fcnt < *out_fcap && *out_freelist) {
                    (*out_freelist)[(*out_fcnt)++] = s_audio_handles[i].ring_buf;
                } else {
                    kfree(s_audio_handles[i].ring_buf);
                }
            }
            memset(&s_audio_handles[i], 0, sizeof(s_audio_handles[i]));
        } else if (s_audio_handles[i].is_capture) {
            any_cap_left = true;
        }
    }
    if (!any_cap_left) {
        s_capture_active_count = 0u;
        if (s_hw_ops && s_hw_ops->capture_stop) s_hw_ops->capture_stop();
    }
}

uint32_t ipo_audio_api_version(void) {
    return IPO_AUDIO_API_VERSION;
}

int ipo_audio_get_device_count(void) {
    if (audio_get_active_backend() == AUDIO_BACKEND_NONE) return 0;
    return 1;
}

int ipo_audio_get_device_info(uint32_t device_id, ipo_audio_device_info_t *out_info) {
    if (!out_info || out_info->struct_size < sizeof(ipo_audio_device_info_t)) {
        return IPO_AUDIO_ERR_INVALID;
    }
    int backend = audio_get_active_backend();
    if (backend == AUDIO_BACKEND_NONE || device_id != 0u) {
        return IPO_AUDIO_ERR_NO_DEVICE;
    }

    char *caller_name = out_info->name;
    uint32_t caller_cap = out_info->name_cap;
    memset(out_info, 0, sizeof(*out_info));
    out_info->struct_size = sizeof(*out_info);
    out_info->device_id = 0u;
    out_info->backend = (uint32_t)backend;

    uint32_t all_fmts = IPO_AUDIO_FMT_MASK_U8 | IPO_AUDIO_FMT_MASK_S16 |
                        IPO_AUDIO_FMT_MASK_S24 | IPO_AUDIO_FMT_MASK_S32 |
                        IPO_AUDIO_FMT_MASK_F32 | IPO_AUDIO_FMT_MASK_F64;

    const char *src_name = "PC Speaker PWM (Timer 2)";
    if (s_hw_ops && backend == s_hw_ops->backend_id) {
        src_name = s_hw_ops->dev_info_name ? s_hw_ops->dev_info_name : "IPO Audio Device";
        out_info->caps_flags = IPO_AUDIO_CAP_PLAYBACK | IPO_AUDIO_CAP_MIXING | IPO_AUDIO_CAP_ARB_FP;
        if (s_hw_ops->supports_irq)     out_info->caps_flags |= IPO_AUDIO_CAP_IRQ_DRIVEN;
        if (s_hw_ops->supports_dma)     out_info->caps_flags |= IPO_AUDIO_CAP_DMA;
        if (s_hw_ops->supports_capture) out_info->caps_flags |= IPO_AUDIO_CAP_CAPTURE;
        out_info->pcm_formats_mask = all_fmts;
        out_info->native_sample_rate = s_hw_sample_rate;
        out_info->min_sample_rate = 1u;
        out_info->max_sample_rate = 0xFFFFFFFFu;
        out_info->max_channels = 0xFFFFu;
        out_info->fp_arbitrary_supported = 1u;
        out_info->capture_supported = s_hw_ops->supports_capture ? 1u : 0u;
        out_info->ring_frames = s_hw_ring_frames;
        out_info->period_frames = s_hw_period_frames;
    } else {
        /* Honest capabilities for PC Speaker monophonic PWM fallback */
        out_info->caps_flags = IPO_AUDIO_CAP_PLAYBACK;
        out_info->pcm_formats_mask = all_fmts;
        out_info->native_sample_rate = 11025u;
        out_info->min_sample_rate = 1u;
        out_info->max_sample_rate = 0xFFFFFFFFu;
        out_info->max_channels = 1u;
        out_info->fp_arbitrary_supported = 0u;
        out_info->capture_supported = 0u;
        out_info->ring_frames = 256u;
        out_info->period_frames = 64u;
    }

    size_t nlen = strlen(src_name);
    out_info->name_len = (uint32_t)nlen;
    static char *s_audio_dev_name_buf = NULL;
    static size_t s_audio_dev_name_cap = 0u;
    if (caller_name && caller_cap > 0u) {
        size_t copy_len = (nlen < (size_t)caller_cap - 1u) ? nlen : ((size_t)caller_cap - 1u);
        memcpy(caller_name, src_name, copy_len);
        caller_name[copy_len] = '\0';
        out_info->name = caller_name;
        out_info->name_cap = caller_cap;
    } else {
        audio_lock();
        if (kgrow_array((void **)&s_audio_dev_name_buf, &s_audio_dev_name_cap, nlen + 1u, sizeof(char), 64u)) {
            memcpy(s_audio_dev_name_buf, src_name, nlen + 1u);
            out_info->name = s_audio_dev_name_buf;
            out_info->name_cap = (uint32_t)s_audio_dev_name_cap;
        }
        audio_unlock();
    }
    return IPO_AUDIO_OK;
}

int ipo_audio_open(const ipo_audio_open_params_t *params, ipo_audio_handle_t *out_handle) {
    if (!params || !out_handle || params->struct_size < sizeof(ipo_audio_open_params_t)) {
        return IPO_AUDIO_ERR_INVALID;
    }
    if (params->device_id != 0u) return IPO_AUDIO_ERR_NO_DEVICE;
    bool is_capture = (params->direction == IPO_AUDIO_DIR_CAPTURE);
    if (!is_capture && params->direction != IPO_AUDIO_DIR_PLAYBACK) return IPO_AUDIO_ERR_INVALID;
    if (params->channels < 1) return IPO_AUDIO_ERR_INVALID;
    if (params->sample_rate == 0u) return IPO_AUDIO_ERR_INVALID;
    if (params->format < AUDIO_FORMAT_U8 || params->format > AUDIO_FORMAT_F64) {
        return IPO_AUDIO_ERR_INVALID;
    }

    if (!audio_init()) return IPO_AUDIO_ERR_NO_DEVICE;
    if (is_capture && (!s_hw_ops || !s_hw_ops->supports_capture)) {
        return IPO_AUDIO_ERR_UNSUPPORTED;
    }

    audio_fp_config_t norm_fp;
    if (params->use_fp_config) {
        if (!audio_fp_format_normalize(&params->fp_config.pos_format, &norm_fp.pos_format)) {
            return IPO_AUDIO_ERR_INVALID;
        }
        if (!audio_fp_format_normalize(&params->fp_config.mix_format, &norm_fp.mix_format)) {
            return IPO_AUDIO_ERR_INVALID;
        }
    }

    size_t b_per_s = get_bytes_per_sample(params->format);
    size_t frame_bytes = 0u;
    if (!ipo_size_mul_ok(b_per_s, (size_t)params->channels, &frame_bytes) || frame_bytes == 0u) {
        return IPO_AUDIO_ERR_NOMEM;
    }
    uint32_t cap_frames = params->buffer_frames ? params->buffer_frames : 32768u;
    size_t ring_bytes = 0u;
    if (!ipo_size_mul_ok((size_t)cap_frames, frame_bytes, &ring_bytes) || ring_bytes == 0u) {
        return IPO_AUDIO_ERR_NOMEM;
    }

    uint8_t *ring_buf = (uint8_t *)kmalloc(ring_bytes);
    if (!ring_buf) return IPO_AUDIO_ERR_NOMEM;
    memset(ring_buf, 0, ring_bytes);

    audio_stream_t *stream = NULL;
    if (!is_capture) {
        stream = audio_stream_alloc(params->format, params->channels,
                                    params->sample_rate, ring_buf,
                                    SIZE_MAX, (size_t)cap_frames);
        if (!stream) {
            kfree(ring_buf);
            return IPO_AUDIO_ERR_NOMEM;
        }
    }

    /* Pre-grow handle table OUTSIDE s_audio_lock */
    ipo_audio_slot_t *grown_table = NULL;
    size_t grown_cap = 0u;
    for (;;) {
        audio_lock();
        size_t free_idx = SIZE_MAX;
        for (size_t i = 0u; i < s_audio_handles_cap; i++) {
            if (!s_audio_handles[i].used) { free_idx = i; break; }
        }
        if (free_idx != SIZE_MAX) {
            if (grown_table) { audio_unlock(); kfree(grown_table); grown_table = NULL; audio_lock(); }
            break;
        }
        size_t need_cap = s_audio_handles_cap ? (s_audio_handles_cap * 2u) : 16u;
        if (grown_table && grown_cap >= need_cap) {
            if (s_audio_handles && s_audio_handles_cap > 0u) {
                memcpy(grown_table, s_audio_handles, s_audio_handles_cap * sizeof(ipo_audio_slot_t));
            }
            ipo_audio_slot_t *old_tbl = s_audio_handles;
            s_audio_handles = grown_table;
            s_audio_handles_cap = grown_cap;
            grown_table = NULL;
            audio_unlock();
            if (old_tbl) kfree(old_tbl);
            audio_lock();
            break;
        }
        audio_unlock();
        if (grown_table) kfree(grown_table);
        grown_table = (ipo_audio_slot_t *)kmalloc(need_cap * sizeof(ipo_audio_slot_t));
        if (!grown_table) {
            if (stream) audio_stream_destroy(stream);
            kfree(ring_buf);
            return IPO_AUDIO_ERR_NOMEM;
        }
        memset(grown_table, 0, need_cap * sizeof(ipo_audio_slot_t));
        grown_cap = need_cap;
    }

    size_t slot = SIZE_MAX;
    void *cur_owner = process_in_process_context() ? (void *)process_get_current() : NULL;
    for (size_t i = 0u; i < s_audio_handles_cap; i++) {
        if (!s_audio_handles[i].used) { slot = i; break; }
    }
    if (slot == SIZE_MAX) {
        audio_unlock();
        if (stream) audio_stream_destroy(stream);
        kfree(ring_buf);
        return IPO_AUDIO_ERR_NOMEM;
    }

    if (stream) {
        stream->buffered_samples = 0u;
        stream->is_eof = false;
        stream->is_playing = false;
        if (params->use_fp_config) {
            audio_stream_internal_t *priv = audio_stream_priv(stream);
            if (priv) {
                priv->fp_config = norm_fp;
                priv->pos_phase_fmt = norm_fp.pos_format;
                priv->has_custom_fp = !fp_config_is_default(&norm_fp);
            }
        }
    }

    s_audio_handles[slot].used = true;
    s_audio_handles[slot].is_capture = is_capture;
    s_audio_handles[slot].owner = cur_owner;
    s_audio_handles[slot].stream = stream;
    s_audio_handles[slot].ring_buf = ring_buf;
    s_audio_handles[slot].ring_frames = (size_t)cap_frames;
    s_audio_handles[slot].frame_bytes = frame_bytes;
    s_audio_handles[slot].format = params->format;
    s_audio_handles[slot].channels = params->channels;
    s_audio_handles[slot].written_frames = 0ULL;
    s_audio_handles[slot].read_frames = 0ULL;
    s_audio_handles[slot].sample_rate = params->sample_rate;
    s_audio_handles[slot].resamp_rem = 0u;
    s_audio_handles[slot].paused = false;
    s_audio_handles[slot].gain = 1.0f;
    s_audio_handles[slot].cap_overruns = 0ULL;

    if (is_capture && s_hw_ops && s_hw_ops->capture_start) {
        if (!s_hw_ops->capture_start()) {
            memset(&s_audio_handles[slot], 0, sizeof(s_audio_handles[slot]));
            audio_unlock();
            kfree(ring_buf);
            return IPO_AUDIO_ERR_UNSUPPORTED;
        }
        s_capture_active_count++;
    }

    *out_handle = (ipo_audio_handle_t)(slot + 1u);
    audio_unlock();
    return IPO_AUDIO_OK;
}

static ipo_audio_slot_t *get_audio_slot_locked(ipo_audio_handle_t handle) {
    if (handle == 0u || (size_t)handle > s_audio_handles_cap || !s_audio_handles) return NULL;
    ipo_audio_slot_t *sl = &s_audio_handles[handle - 1u];
    if (!sl->used) return NULL;
    if (process_in_process_context()) {
        void *cur_owner = (void *)process_get_current();
        if (sl->owner && sl->owner != cur_owner) return NULL;
    }
    return sl;
}

int ipo_audio_close(ipo_audio_handle_t handle) {
    audio_lock();
    ipo_audio_slot_t *sl = get_audio_slot_locked(handle);
    if (!sl) {
        audio_unlock();
        return IPO_AUDIO_ERR_INVALID;
    }
    audio_stream_t *st = sl->stream;
    uint8_t *rb = sl->ring_buf;
    bool was_cap = sl->is_capture;
    memset(sl, 0, sizeof(*sl));
    if (st) {
        audio_stream_t **curr = &g_stream_list;
        while (*curr) {
            if (*curr == st) { *curr = st->next; break; }
            curr = &((*curr)->next);
        }
        audio_stop_if_idle_locked();
    }
    if (was_cap) {
        bool any_cap = false;
        for (size_t i = 0u; i < s_audio_handles_cap; i++) {
            if (s_audio_handles[i].used && s_audio_handles[i].is_capture) { any_cap = true; break; }
        }
        if (!any_cap) {
            s_capture_active_count = 0u;
            if (s_hw_ops && s_hw_ops->capture_stop) s_hw_ops->capture_stop();
        }
    }
    audio_unlock();

    if (st) kfree(st);
    if (rb) kfree(rb);
    return IPO_AUDIO_OK;
}

int ipo_audio_write(ipo_audio_handle_t handle, const void *pcm_data, size_t byte_count) {
    if (!pcm_data) return IPO_AUDIO_ERR_INVALID;
    audio_lock();
    ipo_audio_slot_t *sl = get_audio_slot_locked(handle);
    if (!sl || sl->is_capture || !sl->stream || !sl->ring_buf || sl->frame_bytes == 0u) {
        audio_unlock();
        return IPO_AUDIO_ERR_INVALID;
    }
    size_t in_frames = byte_count / sl->frame_bytes;
    if (in_frames == 0u) {
        audio_unlock();
        return 0;
    }

    audio_stream_internal_t *priv = audio_stream_priv(sl->stream);
    uint64_t read_frame = priv ? priv->pos_frame : 0ULL;
    uint64_t free_frames = (sl->written_frames >= read_frame && sl->ring_frames > (size_t)(sl->written_frames - read_frame))
        ? ((uint64_t)sl->ring_frames - (sl->written_frames - read_frame))
        : 0ULL;

    size_t to_copy = in_frames;
    if ((uint64_t)to_copy > free_frames) to_copy = (size_t)free_frames;
    size_t max_ret_frames = (size_t)0x7FFFFFFFu / sl->frame_bytes;
    if (max_ret_frames == 0u) { audio_unlock(); return IPO_AUDIO_ERR_INVALID; }
    if (to_copy > max_ret_frames) to_copy = max_ret_frames;
    if (to_copy == 0u) {
        audio_unlock();
        return 0;
    }

    const uint8_t *src = (const uint8_t *)pcm_data;
    size_t w_idx = (size_t)(sl->written_frames % sl->ring_frames);
    size_t first = sl->ring_frames - w_idx;
    if (first > to_copy) first = to_copy;
    memcpy(sl->ring_buf + w_idx * sl->frame_bytes, src, first * sl->frame_bytes);
    if (to_copy > first) {
        memcpy(sl->ring_buf, src + first * sl->frame_bytes, (to_copy - first) * sl->frame_bytes);
    }

    sl->written_frames += (uint64_t)to_copy;
    sl->stream->buffered_samples = (size_t)sl->written_frames;
    if (!sl->paused) {
        sl->stream->is_playing = true;
        audio_mark_work_pending();
        audio_service_pending_locked();
    }
    size_t written_bytes = to_copy * sl->frame_bytes;
    audio_unlock();
    return (int)written_bytes;
}

int ipo_audio_read(ipo_audio_handle_t handle, void *out_buf, size_t max_bytes) {
    if (!out_buf) return IPO_AUDIO_ERR_INVALID;
    audio_lock();
    ipo_audio_slot_t *sl = get_audio_slot_locked(handle);
    if (!sl || !sl->is_capture || !sl->ring_buf || sl->frame_bytes == 0u) {
        audio_unlock();
        return IPO_AUDIO_ERR_INVALID;
    }
    capture_service_locked();

    size_t req_frames = max_bytes / sl->frame_bytes;
    if (req_frames == 0u) {
        audio_unlock();
        return 0;
    }
    uint64_t avail = sl->written_frames - sl->read_frames;
    if (avail == 0ULL) {
        audio_unlock();
        return 0;
    }
    size_t to_copy = (avail < (uint64_t)req_frames) ? (size_t)avail : req_frames;
    uint8_t *dst = (uint8_t *)out_buf;
    size_t r_idx = (size_t)(sl->read_frames % sl->ring_frames);
    size_t first = sl->ring_frames - r_idx;
    if (first > to_copy) first = to_copy;
    memcpy(dst, sl->ring_buf + r_idx * sl->frame_bytes, first * sl->frame_bytes);
    if (to_copy > first) {
        memcpy(dst + first * sl->frame_bytes, sl->ring_buf, (to_copy - first) * sl->frame_bytes);
    }
    sl->read_frames += (uint64_t)to_copy;
    size_t read_bytes = to_copy * sl->frame_bytes;
    audio_unlock();
    return (int)read_bytes;
}

int ipo_audio_pause(ipo_audio_handle_t handle, bool paused) {
    audio_lock();
    ipo_audio_slot_t *sl = get_audio_slot_locked(handle);
    if (!sl) {
        audio_unlock();
        return IPO_AUDIO_ERR_INVALID;
    }
    sl->paused = paused;
    if (sl->stream) {
        sl->stream->is_playing = !paused;
        if (paused) audio_stop_if_idle_locked();
        else {
            audio_mark_work_pending();
            audio_service_pending_locked();
        }
    }
    audio_unlock();
    return IPO_AUDIO_OK;
}

int ipo_audio_set_volume(ipo_audio_handle_t handle, float volume) {
    audio_lock();
    ipo_audio_slot_t *sl = get_audio_slot_locked(handle);
    if (!sl) {
        audio_unlock();
        return IPO_AUDIO_ERR_INVALID;
    }
    if (sl->is_capture) {
        sl->gain = sanitize_volume_f32(volume);
        audio_unlock();
        return IPO_AUDIO_OK;
    }
    audio_stream_t *st = sl->stream;
    audio_unlock();
    if (!st) return IPO_AUDIO_ERR_INVALID;
    audio_stream_set_volume(st, volume);
    return IPO_AUDIO_OK;
}

static int ipo_audio_get_stream_clock_locked(audio_stream_t *stream, ipo_audio_clock_t *out_clock) {
    if (!stream || !out_clock || out_clock->struct_size < sizeof(ipo_audio_clock_t)) {
        return IPO_AUDIO_ERR_INVALID;
    }
    audio_stream_internal_t *priv = audio_stream_priv(stream);
    if (!priv) return IPO_AUDIO_ERR_INVALID;

    uint64_t hw_queued_frames = 0ULL;
    uint32_t dst_rate = s_hw_sample_rate ? s_hw_sample_rate : SB16_SAMPLE_RATE;
    if (s_hw_running) {
        uint64_t live_hw = read_live_hw_total_frames_locked();
        if (priv->last_mix_hw_frame > live_hw) {
            hw_queued_frames = priv->last_mix_hw_frame - live_hw;
            if (s_hw_write_total_frames > live_hw) {
                uint64_t global_q = s_hw_write_total_frames - live_hw;
                if (hw_queued_frames > global_q) hw_queued_frames = global_q;
            }
        }
    }

    uint32_t srate = stream->sample_rate ? stream->sample_rate : dst_rate;
    uint64_t queued_src = (hw_queued_frames * (uint64_t)srate) / (uint64_t)dst_rate;
    uint64_t pos_src = priv->pos_frame;
    uint64_t played_src = (pos_src > queued_src) ? (pos_src - queued_src) : 0ULL;

    memset(out_clock, 0, sizeof(*out_clock));
    out_clock->struct_size = sizeof(*out_clock);
    out_clock->sample_rate = srate;
    out_clock->played_frames = played_src;
    out_clock->played_ms = (uint32_t)((played_src * 1000ULL) / (uint64_t)srate);
    if (stream->ring_size > 0u && stream->buffered_samples > played_src) {
        out_clock->queued_frames = (uint32_t)(stream->buffered_samples - played_src);
    } else {
        out_clock->queued_frames = (uint32_t)queued_src;
    }
    out_clock->latency_us = (uint32_t)((hw_queued_frames * 1000000ULL) / (uint64_t)dst_rate);
    out_clock->underruns = s_underrun_count;
    out_clock->overruns = s_overrun_count;
    out_clock->irq_count = s_irq_count;
    out_clock->running = s_hw_running ? 1u : 0u;
    out_clock->paused = stream->is_playing ? 0u : 1u;
    return IPO_AUDIO_OK;
}

int ipo_audio_get_stream_clock(audio_stream_t *stream, ipo_audio_clock_t *out_clock) {
    if (!stream || !out_clock || out_clock->struct_size < sizeof(ipo_audio_clock_t)) {
        return IPO_AUDIO_ERR_INVALID;
    }
    audio_lock();
    int rc = ipo_audio_get_stream_clock_locked(stream, out_clock);
    audio_unlock();
    return rc;
}

int ipo_audio_get_clock(ipo_audio_handle_t handle, ipo_audio_clock_t *out_clock) {
    if (!out_clock || out_clock->struct_size < sizeof(ipo_audio_clock_t)) {
        return IPO_AUDIO_ERR_INVALID;
    }
    audio_lock();
    ipo_audio_slot_t *sl = get_audio_slot_locked(handle);
    if (!sl) {
        audio_unlock();
        return IPO_AUDIO_ERR_INVALID;
    }
    if (sl->is_capture) {
        capture_service_locked();
        memset(out_clock, 0, sizeof(*out_clock));
        out_clock->struct_size = sizeof(*out_clock);
        out_clock->sample_rate = sl->sample_rate;
        out_clock->played_frames = sl->read_frames;
        out_clock->played_ms = sl->sample_rate ? (uint32_t)((sl->read_frames * 1000ULL) / sl->sample_rate) : 0u;
        out_clock->queued_frames = (uint32_t)(sl->written_frames - sl->read_frames);
        out_clock->overruns = (uint32_t)sl->cap_overruns;
        out_clock->running = 1u;
        out_clock->paused = sl->paused ? 1u : 0u;
        audio_unlock();
        return IPO_AUDIO_OK;
    }
    int rc = sl->stream ? ipo_audio_get_stream_clock_locked(sl->stream, out_clock) : IPO_AUDIO_ERR_INVALID;
    audio_unlock();
    return rc;
}

int ipo_audio_set_master_volume(uint8_t left_0_255, uint8_t right_0_255) {
    void *cur_owner = process_in_process_context() ? (void *)process_get_current() : NULL;
    audio_proc_cfg_t *scratch = cur_owner ? (audio_proc_cfg_t *)kmalloc(sizeof(audio_proc_cfg_t)) : NULL;

    audio_lock();
    if (!cur_owner) {
        s_kernel_master_vol_l = left_0_255;
        s_kernel_master_vol_r = right_0_255;
        if (s_hw_ops && s_hw_ops->set_master_vol) {
            s_hw_ops->set_master_vol(left_0_255, right_0_255);
        }
    } else {
        audio_proc_cfg_t *pc = ensure_proc_cfg_locked(cur_owner, &scratch);
        if (pc) {
            pc->master_vol_l = left_0_255;
            pc->master_vol_r = right_0_255;
        }
    }
    audio_unlock();
    if (scratch) kfree(scratch);
    return IPO_AUDIO_OK;
}

int ipo_audio_get_master_volume(uint8_t *out_left, uint8_t *out_right) {
    void *cur_owner = process_in_process_context() ? (void *)process_get_current() : NULL;
    uint8_t l = 255u, r = 255u;
    audio_lock();
    if (cur_owner) {
        audio_proc_cfg_t *pc = find_proc_cfg_locked(cur_owner);
        if (pc) {
            l = pc->master_vol_l;
            r = pc->master_vol_r;
        }
    } else {
        l = s_kernel_master_vol_l;
        r = s_kernel_master_vol_r;
    }
    audio_unlock();
    if (out_left) *out_left = l;
    if (out_right) *out_right = r;
    return IPO_AUDIO_OK;
}
