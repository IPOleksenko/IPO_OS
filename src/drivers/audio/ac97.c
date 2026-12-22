#include "audio_hw.h"
#include <driver/pci.h>
#include <memory/memory_map.h>
#include <memory/address_space.h>
#include <kernel/irq.h>
#include <system/timer.h>
#include <ioport.h>
#include <stdio.h>
#include <string.h>

#define AC97_RING_FRAMES     16384u
#define AC97_PERIOD_FRAMES   512u
#define AC97_BDL_ENTRIES     32u /* 32 * 512 = 16384 frames */

#define AC97_NAM_RESET       0x00u
#define AC97_NAM_MASTER_VOL  0x02u
#define AC97_NAM_AUX_VOL     0x04u
#define AC97_NAM_MONO_VOL    0x06u
#define AC97_NAM_PCM_VOL     0x18u
#define AC97_NAM_REC_SEL     0x1Au
#define AC97_NAM_REC_GAIN    0x1Cu
#define AC97_NAM_EXT_ID      0x28u
#define AC97_NAM_EXT_CTRL    0x2Au
#define AC97_NAM_DAC_RATE    0x2Cu
#define AC97_NAM_ADC_RATE    0x32u

#define AC97_NABM_PI_BASE    0x00u
#define AC97_NABM_PO_BASE    0x10u
#define AC97_NABM_GLOB_CNT   0x2Cu
#define AC97_NABM_GLOB_STA   0x30u

#define AC97_CH_BDBAR        0x00u
#define AC97_CH_CIV          0x04u
#define AC97_CH_LVI          0x05u
#define AC97_CH_SR           0x06u
#define AC97_CH_PICB         0x08u
#define AC97_CH_CR           0x0Bu

typedef struct __attribute__((packed)) {
    uint32_t addr;
    uint16_t samples; /* Number of 16-bit samples */
    uint16_t flags;   /* bit 15: IOC */
} ac97_bdl_entry_t;

typedef struct {
    bool initialized;
    pci_device_t pdev;
    bool nam_is_io;
    uint16_t nam_io;
    volatile uint8_t *nam_mmio;
    bool nabm_is_io;
    uint16_t nabm_io;
    volatile uint8_t *nabm_mmio;

    ac97_bdl_entry_t *po_bdl;
    int16_t *po_ring;
    bool po_running;

    ac97_bdl_entry_t *pi_bdl;
    int16_t *pi_ring;
    bool pi_running;
    uint32_t pi_last_frame;
} ac97_state_t;

static ac97_state_t s_ac97 = {0};

static inline uint16_t ac97_nam_rd16(uint16_t reg) {
    if (s_ac97.nam_is_io) return inw((uint16_t)(s_ac97.nam_io + reg));
    return *(volatile uint16_t *)(s_ac97.nam_mmio + reg);
}

static inline void ac97_nam_wr16(uint16_t reg, uint16_t val) {
    if (s_ac97.nam_is_io) outw((uint16_t)(s_ac97.nam_io + reg), val);
    else *(volatile uint16_t *)(s_ac97.nam_mmio + reg) = val;
}

static inline uint8_t ac97_nabm_rd8(uint16_t reg) {
    if (s_ac97.nabm_is_io) return inb((uint16_t)(s_ac97.nabm_io + reg));
    return *(volatile uint8_t *)(s_ac97.nabm_mmio + reg);
}

static inline uint16_t ac97_nabm_rd16(uint16_t reg) {
    if (s_ac97.nabm_is_io) return inw((uint16_t)(s_ac97.nabm_io + reg));
    return *(volatile uint16_t *)(s_ac97.nabm_mmio + reg);
}

static inline uint32_t ac97_nabm_rd32(uint16_t reg) {
    if (s_ac97.nabm_is_io) return inl((uint16_t)(s_ac97.nabm_io + reg));
    return *(volatile uint32_t *)(s_ac97.nabm_mmio + reg);
}

static inline void ac97_nabm_wr8(uint16_t reg, uint8_t val) {
    if (s_ac97.nabm_is_io) outb((uint16_t)(s_ac97.nabm_io + reg), val);
    else *(volatile uint8_t *)(s_ac97.nabm_mmio + reg) = val;
}

static inline void ac97_nabm_wr16(uint16_t reg, uint16_t val) {
    if (s_ac97.nabm_is_io) outw((uint16_t)(s_ac97.nabm_io + reg), val);
    else *(volatile uint16_t *)(s_ac97.nabm_mmio + reg) = val;
}

static inline void ac97_nabm_wr32(uint16_t reg, uint32_t val) {
    if (s_ac97.nabm_is_io) outl((uint16_t)(s_ac97.nabm_io + reg), val);
    else *(volatile uint32_t *)(s_ac97.nabm_mmio + reg) = val;
}

static void ac97_reset_channel(uint16_t base) {
    ac97_nabm_wr8((uint16_t)(base + AC97_CH_CR), 0x02u);
    uint32_t t0 = timer_millis();
    while ((ac97_nabm_rd8((uint16_t)(base + AC97_CH_CR)) & 0x02u) != 0u &&
           timer_elapsed_ms(t0) < 50u) {
        __asm__ volatile("pause");
    }
    ac97_nabm_wr16((uint16_t)(base + AC97_CH_SR), 0x1Cu);
}

static void ac97_wait_halt(uint16_t base) {
    uint32_t t0 = timer_millis();
    while ((ac97_nabm_rd16((uint16_t)(base + AC97_CH_SR)) & 0x01u) == 0u &&
           timer_elapsed_ms(t0) < 50u) {
        __asm__ volatile("pause");
    }
}

static void ac97_irq_handler(uint8_t irq, void *ctx) {
    (void)irq;
    (void)ctx;
    if (!s_ac97.initialized) return;
    uint16_t po_st = ac97_nabm_rd16(AC97_NABM_PO_BASE + AC97_CH_SR);
    uint16_t pi_st = ac97_nabm_rd16(AC97_NABM_PI_BASE + AC97_CH_SR);
    bool ours = false;
    if (po_st & 0x1Cu) {
        ac97_nabm_wr16(AC97_NABM_PO_BASE + AC97_CH_SR, (uint16_t)(po_st & 0x1Cu));
        ours = true;
    }
    if (pi_st & 0x1Cu) {
        ac97_nabm_wr16(AC97_NABM_PI_BASE + AC97_CH_SR, (uint16_t)(pi_st & 0x1Cu));
        ours = true;
    }
    if (ours) {
        audio_notify_irq_work();
    }
}

static int16_t *ac97_get_dma_ring(void) {
    return s_ac97.po_ring;
}

static uint32_t ac97_get_hw_frame(void) {
    if (!s_ac97.initialized || !s_ac97.po_running) return 0u;
    uint8_t civ1 = 0u, civ2 = 1u;
    uint16_t picb = 0u;
    for (uint32_t tries = 0u; tries < 64u; tries++) {
        civ1 = ac97_nabm_rd8(AC97_NABM_PO_BASE + AC97_CH_CIV) & 31u;
        picb = ac97_nabm_rd16(AC97_NABM_PO_BASE + AC97_CH_PICB);
        civ2 = ac97_nabm_rd8(AC97_NABM_PO_BASE + AC97_CH_CIV) & 31u;
        if (civ1 == civ2) break;
    }
    uint32_t max_samp = AC97_PERIOD_FRAMES * 2u;
    if ((uint32_t)picb > max_samp) picb = (uint16_t)max_samp;
    uint32_t done = (max_samp - (uint32_t)picb) >> 1;
    return ((uint32_t)civ1 * AC97_PERIOD_FRAMES + done) & (AC97_RING_FRAMES - 1u);
}

static bool ac97_start(void) {
    if (!s_ac97.initialized || s_ac97.po_running) return s_ac97.po_running;
    uint64_t bdl_pa = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)s_ac97.po_bdl, false);
    if (bdl_pa == 0u || bdl_pa >= 0x100000000ULL) return false;
    ac97_reset_channel(AC97_NABM_PO_BASE);
    ac97_nabm_wr32(AC97_NABM_PO_BASE + AC97_CH_BDBAR, (uint32_t)bdl_pa);
    ac97_nabm_wr8(AC97_NABM_PO_BASE + AC97_CH_LVI, 24u);
    ac97_nabm_wr16(AC97_NABM_PO_BASE + AC97_CH_SR, 0x1Cu);
    s_ac97.po_running = true;
    ac97_nabm_wr8(AC97_NABM_PO_BASE + AC97_CH_CR, 0x11u); /* RPBM | IOCE */
    return true;
}

static void ac97_stop(void) {
    if (!s_ac97.initialized || !s_ac97.po_running) return;
    ac97_nabm_wr8(AC97_NABM_PO_BASE + AC97_CH_CR, 0x00u);
    ac97_wait_halt(AC97_NABM_PO_BASE);
    ac97_nabm_wr16(AC97_NABM_PO_BASE + AC97_CH_SR, 0x1Cu);
    s_ac97.po_running = false;
}

static void ac97_commit_frames(uint64_t write_start, uint32_t count) {
    (void)write_start;
    (void)count;
    if (!s_ac97.initialized || !s_ac97.po_running) return;
    uint16_t st = ac97_nabm_rd16(AC97_NABM_PO_BASE + AC97_CH_SR);
    if (st & 0x1Cu) {
        ac97_nabm_wr16(AC97_NABM_PO_BASE + AC97_CH_SR, (uint16_t)(st & 0x1Cu));
    }
    uint8_t civ = ac97_nabm_rd8(AC97_NABM_PO_BASE + AC97_CH_CIV) & 31u;
    ac97_nabm_wr8(AC97_NABM_PO_BASE + AC97_CH_LVI, (uint8_t)((civ + 24u) & 31u));
    if (st & 0x01u) {
        ac97_nabm_wr8(AC97_NABM_PO_BASE + AC97_CH_CR, 0x11u);
    }
}

static void ac97_set_master_vol(uint8_t left, uint8_t right) {
    if (!s_ac97.initialized) return;
    if (left == 0u && right == 0u) {
        ac97_nam_wr16(AC97_NAM_MASTER_VOL, 0x8000u);
        return;
    }
    uint16_t att_l = (uint16_t)(((255u - (uint32_t)left) * 31u + 127u) / 255u);
    uint16_t att_r = (uint16_t)(((255u - (uint32_t)right) * 31u + 127u) / 255u);
    ac97_nam_wr16(AC97_NAM_MASTER_VOL, (uint16_t)((att_l << 8) | att_r));
}

static bool ac97_capture_start(void) {
    if (!s_ac97.initialized || !s_ac97.pi_bdl || !s_ac97.pi_ring) return false;
    if (s_ac97.pi_running) return true;
    memset(s_ac97.pi_ring, 0, AC97_RING_FRAMES * 4u);
    uint64_t bdl_pa = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)s_ac97.pi_bdl, false);
    if (bdl_pa == 0u || bdl_pa >= 0x100000000ULL) return false;
    ac97_reset_channel(AC97_NABM_PI_BASE);
    ac97_nabm_wr32(AC97_NABM_PI_BASE + AC97_CH_BDBAR, (uint32_t)bdl_pa);
    ac97_nabm_wr8(AC97_NABM_PI_BASE + AC97_CH_LVI, 24u);
    ac97_nabm_wr16(AC97_NABM_PI_BASE + AC97_CH_SR, 0x1Cu);
    s_ac97.pi_last_frame = 0u;
    s_ac97.pi_running = true;
    ac97_nabm_wr8(AC97_NABM_PI_BASE + AC97_CH_CR, 0x11u);
    return true;
}

static void ac97_capture_stop(void) {
    if (!s_ac97.initialized || !s_ac97.pi_running) return;
    ac97_nabm_wr8(AC97_NABM_PI_BASE + AC97_CH_CR, 0x00u);
    ac97_wait_halt(AC97_NABM_PI_BASE);
    ac97_nabm_wr16(AC97_NABM_PI_BASE + AC97_CH_SR, 0x1Cu);
    s_ac97.pi_running = false;
}

static uint32_t ac97_capture_poll_s16(int16_t *out_stereo, uint32_t max_frames) {
    if (!s_ac97.initialized || !s_ac97.pi_running || !out_stereo || max_frames == 0u) return 0u;
    uint16_t st = ac97_nabm_rd16(AC97_NABM_PI_BASE + AC97_CH_SR);
    if (st & 0x1Cu) {
        ac97_nabm_wr16(AC97_NABM_PI_BASE + AC97_CH_SR, (uint16_t)(st & 0x1Cu));
    }
    uint8_t civ1 = 0u, civ2 = 1u;
    uint16_t picb = 0u;
    for (uint32_t tries = 0u; tries < 64u; tries++) {
        civ1 = ac97_nabm_rd8(AC97_NABM_PI_BASE + AC97_CH_CIV) & 31u;
        picb = ac97_nabm_rd16(AC97_NABM_PI_BASE + AC97_CH_PICB);
        civ2 = ac97_nabm_rd8(AC97_NABM_PI_BASE + AC97_CH_CIV) & 31u;
        if (civ1 == civ2) break;
    }
    uint32_t max_samp = AC97_PERIOD_FRAMES * 2u;
    if ((uint32_t)picb > max_samp) picb = (uint16_t)max_samp;
    uint32_t done = (max_samp - (uint32_t)picb) >> 1;
    uint32_t hw_frame = ((uint32_t)civ1 * AC97_PERIOD_FRAMES + done) & (AC97_RING_FRAMES - 1u);

    uint32_t avail = (hw_frame - s_ac97.pi_last_frame) & (AC97_RING_FRAMES - 1u);
    if (avail > max_frames) avail = max_frames;

    for (uint32_t i = 0u; i < avail; i++) {
        uint32_t idx = (s_ac97.pi_last_frame + i) & (AC97_RING_FRAMES - 1u);
        out_stereo[i * 2u]      = s_ac97.pi_ring[idx * 2u];
        out_stereo[i * 2u + 1u] = s_ac97.pi_ring[idx * 2u + 1u];
    }
    s_ac97.pi_last_frame = (s_ac97.pi_last_frame + avail) & (AC97_RING_FRAMES - 1u);

    ac97_nabm_wr8(AC97_NABM_PI_BASE + AC97_CH_LVI, (uint8_t)((civ1 + 24u) & 31u));
    if (st & 0x01u) {
        ac97_nabm_wr8(AC97_NABM_PI_BASE + AC97_CH_CR, 0x11u);
    }
    return avail;
}

static audio_hw_ops_t s_ac97_ops = {
    .backend_id = AUDIO_BACKEND_AC97,
    .name = "Intel AC97 PCI Audio (Bus Master DMA)",
    .dev_info_name = "Intel AC97 Audio Controller (DMA)",
    .supports_irq = true,
    .supports_dma = true,
    .supports_capture = true,
    .sample_rate = 44100u,
    .capture_rate = 44100u,
    .ring_frames = AC97_RING_FRAMES,
    .period_frames = AC97_PERIOD_FRAMES,
    .get_dma_ring = ac97_get_dma_ring,
    .get_hw_frame = ac97_get_hw_frame,
    .start = ac97_start,
    .stop = ac97_stop,
    .commit_frames = ac97_commit_frames,
    .set_master_vol = ac97_set_master_vol,
    .capture_start = ac97_capture_start,
    .capture_stop = ac97_capture_stop,
    .capture_poll_s16 = ac97_capture_poll_s16,
};

const audio_hw_ops_t *ac97_probe(void) {
    if (s_ac97.initialized) return &s_ac97_ops;

    uint32_t cnt = pci_get_count();
    const pci_device_t *found = NULL;
    for (uint32_t i = 0u; i < cnt; i++) {
        const pci_device_t *d = pci_get_device(i);
        if (!d) continue;
        if (d->class_code == 0x04u && d->subclass == 0x01u) {
            found = d;
            break;
        }
    }
    if (!found) return NULL;

    uint64_t b0 = pci_get_bar_addr(found, 0u);
    uint64_t b1 = pci_get_bar_addr(found, 1u);
    if (b0 == 0ULL || b1 == 0ULL) return NULL;

    pci_enable_bus_mastering(found);
    memset(&s_ac97, 0, sizeof(s_ac97));
    s_ac97.pdev = *found;
    s_ac97.pdev.bar = NULL;
    s_ac97.pdev.bar_cap = 0u;
    s_ac97.pdev.bar_count = 0u;
    s_ac97.pdev.vendor_name = NULL;
    s_ac97.pdev.device_name = NULL;

    s_ac97.nam_is_io = pci_bar_is_io(found, 0u);
    if (s_ac97.nam_is_io) {
        s_ac97.nam_io = (uint16_t)b0;
    } else {
        uint64_t b0_sz = pci_get_bar_size(found, 0u);
        s_ac97.nam_mmio = (volatile uint8_t *)pci_map_bar(b0, (b0_sz >= 0x100ULL) ? (size_t)b0_sz : 4096u);
        if (!s_ac97.nam_mmio) return NULL;
    }

    s_ac97.nabm_is_io = pci_bar_is_io(found, 1u);
    if (s_ac97.nabm_is_io) {
        s_ac97.nabm_io = (uint16_t)b1;
    } else {
        uint64_t b1_sz = pci_get_bar_size(found, 1u);
        s_ac97.nabm_mmio = (volatile uint8_t *)pci_map_bar(b1, (b1_sz >= 0x40ULL) ? (size_t)b1_sz : 4096u);
        if (!s_ac97.nabm_mmio) return NULL;
    }

    /* Cold reset release + interrupt enable */
    ac97_nabm_wr32(AC97_NABM_GLOB_CNT, 0x00000002u);
    uint32_t t0 = timer_millis();
    while ((ac97_nabm_rd32(AC97_NABM_GLOB_STA) & 0x0100u) == 0u) {
        if (timer_elapsed_ms(t0) > 200u) {
            memset(&s_ac97, 0, sizeof(s_ac97));
            return NULL;
        }
        __asm__ volatile("pause");
    }

    /* Reset and unmute AC97 mixer */
    ac97_nam_wr16(AC97_NAM_RESET, 0x0000u);
    uint32_t r0 = timer_millis();
    while (timer_elapsed_ms(r0) < 10u) __asm__ volatile("pause");
    ac97_nam_wr16(AC97_NAM_MASTER_VOL, 0x0000u);
    ac97_nam_wr16(AC97_NAM_AUX_VOL, 0x0000u);
    ac97_nam_wr16(AC97_NAM_MONO_VOL, 0x0000u);
    ac97_nam_wr16(AC97_NAM_PCM_VOL, 0x0000u);
    ac97_nam_wr16(AC97_NAM_REC_SEL, 0x0404u);
    ac97_nam_wr16(AC97_NAM_REC_GAIN, 0x0000u);

    uint32_t dac_rate = 48000u;
    uint32_t adc_rate = 48000u;
    uint16_t ext_id = ac97_nam_rd16(AC97_NAM_EXT_ID);
    if (ext_id & 0x0001u) {
        ac97_nam_wr16(AC97_NAM_EXT_CTRL, (uint16_t)(ac97_nam_rd16(AC97_NAM_EXT_CTRL) | 0x0001u));
        ac97_nam_wr16(AC97_NAM_DAC_RATE, 44100u);
        ac97_nam_wr16(AC97_NAM_ADC_RATE, 44100u);
        uint16_t rd_dac = ac97_nam_rd16(AC97_NAM_DAC_RATE);
        uint16_t rd_adc = ac97_nam_rd16(AC97_NAM_ADC_RATE);
        if (rd_dac >= 8000u && rd_dac <= 48000u) dac_rate = rd_dac;
        if (rd_adc >= 8000u && rd_adc <= 48000u) adc_rate = rd_adc;
    }

    s_ac97.po_bdl  = (ac97_bdl_entry_t *)memory_page_alloc();
    s_ac97.po_ring = (int16_t *)memory_pages_alloc_contiguous(AC97_RING_FRAMES * 4u, 4096u);
    s_ac97.pi_bdl  = (ac97_bdl_entry_t *)memory_page_alloc();
    s_ac97.pi_ring = (int16_t *)memory_pages_alloc_contiguous(AC97_RING_FRAMES * 4u, 4096u);
    if (!s_ac97.po_bdl || !s_ac97.po_ring || !s_ac97.pi_bdl || !s_ac97.pi_ring) {
        if (s_ac97.po_bdl) memory_page_free(s_ac97.po_bdl);
        if (s_ac97.pi_bdl) memory_page_free(s_ac97.pi_bdl);
        if (s_ac97.po_ring) {
            for (size_t off = 0u; off < AC97_RING_FRAMES * 4u; off += 4096u)
                memory_page_free((uint8_t *)s_ac97.po_ring + off);
        }
        if (s_ac97.pi_ring) {
            for (size_t off = 0u; off < AC97_RING_FRAMES * 4u; off += 4096u)
                memory_page_free((uint8_t *)s_ac97.pi_ring + off);
        }
        memset(&s_ac97, 0, sizeof(s_ac97));
        return NULL;
    }
    memset(s_ac97.po_bdl, 0, 4096u);
    memset(s_ac97.po_ring, 0, AC97_RING_FRAMES * 4u);
    memset(s_ac97.pi_bdl, 0, 4096u);
    memset(s_ac97.pi_ring, 0, AC97_RING_FRAMES * 4u);

    for (uint32_t i = 0u; i < AC97_BDL_ENTRIES; i++) {
        uint64_t po_phys = (uint64_t)address_space_virt_to_phys(
            (ipo_vaddr_t)(uintptr_t)((uint8_t *)s_ac97.po_ring + (size_t)i * (AC97_PERIOD_FRAMES * 4u)), false);
        uint64_t pi_phys = (uint64_t)address_space_virt_to_phys(
            (ipo_vaddr_t)(uintptr_t)((uint8_t *)s_ac97.pi_ring + (size_t)i * (AC97_PERIOD_FRAMES * 4u)), false);
        if (po_phys == 0u || po_phys >= 0x100000000ULL || pi_phys == 0u || pi_phys >= 0x100000000ULL) {
            memset(&s_ac97, 0, sizeof(s_ac97));
            return NULL;
        }
        s_ac97.po_bdl[i].addr = (uint32_t)po_phys;
        s_ac97.po_bdl[i].samples = (uint16_t)(AC97_PERIOD_FRAMES * 2u);
        s_ac97.po_bdl[i].flags = 0x8000u;

        s_ac97.pi_bdl[i].addr = (uint32_t)pi_phys;
        s_ac97.pi_bdl[i].samples = (uint16_t)(AC97_PERIOD_FRAMES * 2u);
        s_ac97.pi_bdl[i].flags = 0x8000u;
    }

    s_ac97_ops.sample_rate = dac_rate;
    s_ac97_ops.capture_rate = adc_rate;
    s_ac97.initialized = true;

    if (found->irq > 0u && found->irq < 16u) {
        irq_register_handler(found->irq, ac97_irq_handler, NULL, 0u);
        irq_enable(found->irq);
    }

    serial_printf("[audio] Intel AC97 initialized (%04x:%04x, IRQ=%u, DAC=%uHz, ADC=%uHz).\n",
                  found->vendor_id, found->device_id, found->irq, dac_rate, adc_rate);
    return &s_ac97_ops;
}
