#include "audio_hw.h"
#include <driver/pci.h>
#include <memory/memory_map.h>
#include <memory/address_space.h>
#include <kernel/irq.h>
#include <kernel/smp.h>
#include <ioport.h>
#include <stdio.h>
#include <string.h>

#define ES1370_VENDOR_ID       0x1274u
#define ES1370_DEVICE_ID       0x5000u

#define ES1370_SAMPLE_RATE     44100u
#define ES1370_RING_FRAMES     16384u
#define ES1370_PERIOD_FRAMES   512u
#define ES1370_PCLKDIV         ((1411200u / ES1370_SAMPLE_RATE) - 2u)

#define ES1370_REG_CONTROL     0x00u
#define ES1370_REG_STATUS      0x04u
#define ES1370_REG_MEM_PAGE    0x0Cu
#define ES1370_REG_CODEC       0x10u
#define ES1370_REG_SERIAL      0x20u
#define ES1370_REG_DAC2_SCOUNT 0x28u
#define ES1370_REG_ADC_SCOUNT  0x2Cu
#define ES1370_REG_ADC_ADR     0x30u
#define ES1370_REG_ADC_CNT     0x34u
#define ES1370_REG_DAC2_ADR    0x38u
#define ES1370_REG_DAC2_CNT    0x3Cu

#define ES1370_MEM_PAGE_DAC    0x0Cu
#define ES1370_MEM_PAGE_ADC    0x0Du

#define ES1370_CTRL_CDC_EN     0x00000002u
#define ES1370_CTRL_ADC_EN     0x00000010u
#define ES1370_CTRL_DAC2_EN    0x00000020u
#define ES1370_CTRL_PCLKDIV_SH 16u
#define ES1370_CTRL_PCLKDIV_MK 0x1FFF0000u

#define ES1370_STAT_ADC        0x00000001u
#define ES1370_STAT_DAC2       0x00000002u
#define ES1370_STAT_CSTAT      0x00000100u
#define ES1370_STAT_INTR       0x80000000u

#define ES1370_SCTRL_P2SMB     0x00000004u
#define ES1370_SCTRL_P2SEB     0x00000008u
#define ES1370_SCTRL_R1SMB     0x00000010u
#define ES1370_SCTRL_R1SEB     0x00000020u
#define ES1370_SCTRL_P2INTEN   0x00000200u
#define ES1370_SCTRL_R1INTEN   0x00000400u
#define ES1370_SCTRL_P2PAUSE   0x00001000u
#define ES1370_SCTRL_P2LOOPSEL 0x00004000u
#define ES1370_SCTRL_R1LOOPSEL 0x00008000u
#define ES1370_SCTRL_P2ENDINC  (2u << 19)

#define AK4531_LMASTER         0x00u
#define AK4531_RMASTER         0x01u
#define AK4531_LVOICE          0x02u
#define AK4531_RVOICE          0x03u
#define AK4531_OUT_SW1         0x10u
#define AK4531_OUT_SW2         0x11u
#define AK4531_LIN_SW1         0x12u
#define AK4531_RIN_SW1         0x13u
#define AK4531_RESET           0x16u

typedef struct {
    bool      initialized;
    uint16_t  io_base;
    uint32_t  ctrl;
    uint32_t  sctrl;
    int16_t  *po_ring;
    uint32_t  po_phys;
    bool      po_running;
    int16_t  *pi_ring;
    uint32_t  pi_phys;
    bool      pi_running;
    uint32_t  pi_last_frame;
} es1370_state_t;

static es1370_state_t s_es = {0};

static bool es1370_codec_write(uint8_t reg, uint8_t val) {
    for (;;) {
        uint32_t st = inl((uint16_t)(s_es.io_base + ES1370_REG_STATUS));
        if (st == 0xFFFFFFFFu) return false;
        if ((st & ES1370_STAT_CSTAT) == 0u) break;
        __asm__ volatile("pause");
    }
    outw((uint16_t)(s_es.io_base + ES1370_REG_CODEC), (uint16_t)(((uint16_t)reg << 8) | val));
    return true;
}

static void es1370_irq_handler(uint8_t irq, void *ctx) {
    (void)irq;
    (void)ctx;
    if (!s_es.initialized) return;
    uint32_t st = inl((uint16_t)(s_es.io_base + ES1370_REG_STATUS));
    if (st == 0xFFFFFFFFu || (st & ES1370_STAT_INTR) == 0u) return;

    uint32_t ack_clear = 0u;
    if (st & ES1370_STAT_DAC2) ack_clear |= ES1370_SCTRL_P2INTEN;
    if (st & ES1370_STAT_ADC)  ack_clear |= ES1370_SCTRL_R1INTEN;
    if (ack_clear != 0u) {
        outl((uint16_t)(s_es.io_base + ES1370_REG_SERIAL), s_es.sctrl & ~ack_clear);
        outl((uint16_t)(s_es.io_base + ES1370_REG_SERIAL), s_es.sctrl);
        audio_notify_irq_work();
    }
}

static int16_t *es1370_get_dma_ring(void) {
    return s_es.initialized ? s_es.po_ring : NULL;
}

static uint32_t es1370_get_hw_frame(void) {
    if (!s_es.initialized) return 0u;
    ipo_reg_t flags = irq_save();
    outl((uint16_t)(s_es.io_base + ES1370_REG_MEM_PAGE), ES1370_MEM_PAGE_DAC);
    uint32_t cnt = inl((uint16_t)(s_es.io_base + ES1370_REG_DAC2_CNT));
    irq_restore(flags);
    if (cnt == 0xFFFFFFFFu) return 0u;
    return (cnt >> 16) % ES1370_RING_FRAMES;
}

static bool es1370_start(void) {
    if (!s_es.initialized) return false;
    ipo_reg_t flags = irq_save();
    if (!s_es.po_running) {
        s_es.ctrl &= ~ES1370_CTRL_DAC2_EN;
        outl((uint16_t)(s_es.io_base + ES1370_REG_CONTROL), s_es.ctrl);

        outl((uint16_t)(s_es.io_base + ES1370_REG_MEM_PAGE), ES1370_MEM_PAGE_DAC);
        outl((uint16_t)(s_es.io_base + ES1370_REG_DAC2_ADR), s_es.po_phys);
        outl((uint16_t)(s_es.io_base + ES1370_REG_DAC2_CNT), ES1370_RING_FRAMES - 1u);
        outl((uint16_t)(s_es.io_base + ES1370_REG_DAC2_SCOUNT), ES1370_PERIOD_FRAMES - 1u);

        s_es.sctrl &= ~(ES1370_SCTRL_P2PAUSE | ES1370_SCTRL_P2LOOPSEL | 0x003F0000u);
        s_es.sctrl |= (ES1370_SCTRL_P2SMB | ES1370_SCTRL_P2SEB | ES1370_SCTRL_P2INTEN | ES1370_SCTRL_P2ENDINC);
        outl((uint16_t)(s_es.io_base + ES1370_REG_SERIAL), s_es.sctrl);

        s_es.ctrl |= ES1370_CTRL_DAC2_EN;
        outl((uint16_t)(s_es.io_base + ES1370_REG_CONTROL), s_es.ctrl);
        s_es.po_running = true;
    }
    irq_restore(flags);
    return true;
}

static void es1370_stop(void) {
    if (!s_es.initialized) return;
    ipo_reg_t flags = irq_save();
    s_es.ctrl &= ~ES1370_CTRL_DAC2_EN;
    outl((uint16_t)(s_es.io_base + ES1370_REG_CONTROL), s_es.ctrl);
    s_es.sctrl &= ~ES1370_SCTRL_P2INTEN;
    outl((uint16_t)(s_es.io_base + ES1370_REG_SERIAL), s_es.sctrl);
    s_es.po_running = false;
    irq_restore(flags);
}

static void es1370_commit_frames(uint64_t write_start, uint32_t count) {
    (void)write_start;
    (void)count;
}

static uint8_t es1370_vol_to_atten(uint8_t vol) {
    if (vol == 0u) return 0x80u;
    uint32_t atten = ((uint32_t)(255u - vol) * 31u + 127u) / 255u;
    if (atten > 31u) atten = 31u;
    return (uint8_t)atten;
}

static void es1370_set_master_vol(uint8_t left, uint8_t right) {
    if (!s_es.initialized) return;
    ipo_reg_t flags = irq_save();
    (void)es1370_codec_write(AK4531_LMASTER, es1370_vol_to_atten(left));
    (void)es1370_codec_write(AK4531_RMASTER, es1370_vol_to_atten(right));
    irq_restore(flags);
}

static bool es1370_capture_start(void) {
    if (!s_es.initialized) return false;
    ipo_reg_t flags = irq_save();
    if (!s_es.pi_running) {
        memset(s_es.pi_ring, 0, ES1370_RING_FRAMES * 4u);
        s_es.ctrl &= ~ES1370_CTRL_ADC_EN;
        outl((uint16_t)(s_es.io_base + ES1370_REG_CONTROL), s_es.ctrl);

        outl((uint16_t)(s_es.io_base + ES1370_REG_MEM_PAGE), ES1370_MEM_PAGE_ADC);
        outl((uint16_t)(s_es.io_base + ES1370_REG_ADC_ADR), s_es.pi_phys);
        outl((uint16_t)(s_es.io_base + ES1370_REG_ADC_CNT), ES1370_RING_FRAMES - 1u);
        outl((uint16_t)(s_es.io_base + ES1370_REG_ADC_SCOUNT), ES1370_PERIOD_FRAMES - 1u);

        s_es.sctrl &= ~ES1370_SCTRL_R1LOOPSEL;
        s_es.sctrl |= (ES1370_SCTRL_R1SMB | ES1370_SCTRL_R1SEB | ES1370_SCTRL_R1INTEN);
        outl((uint16_t)(s_es.io_base + ES1370_REG_SERIAL), s_es.sctrl);

        s_es.ctrl |= ES1370_CTRL_ADC_EN;
        outl((uint16_t)(s_es.io_base + ES1370_REG_CONTROL), s_es.ctrl);
        s_es.pi_last_frame = 0u;
        s_es.pi_running = true;
    }
    irq_restore(flags);
    return true;
}

static void es1370_capture_stop(void) {
    if (!s_es.initialized) return;
    ipo_reg_t flags = irq_save();
    s_es.ctrl &= ~ES1370_CTRL_ADC_EN;
    outl((uint16_t)(s_es.io_base + ES1370_REG_CONTROL), s_es.ctrl);
    s_es.sctrl &= ~ES1370_SCTRL_R1INTEN;
    outl((uint16_t)(s_es.io_base + ES1370_REG_SERIAL), s_es.sctrl);
    s_es.pi_running = false;
    irq_restore(flags);
}

static uint32_t es1370_capture_poll_s16(int16_t *out_stereo, uint32_t max_frames) {
    if (!s_es.initialized || !s_es.pi_running || !out_stereo || max_frames == 0u) return 0u;
    ipo_reg_t flags = irq_save();
    outl((uint16_t)(s_es.io_base + ES1370_REG_MEM_PAGE), ES1370_MEM_PAGE_ADC);
    uint32_t cnt = inl((uint16_t)(s_es.io_base + ES1370_REG_ADC_CNT));
    irq_restore(flags);
    if (cnt == 0xFFFFFFFFu) return 0u;

    uint32_t hw = (cnt >> 16) % ES1370_RING_FRAMES;
    uint32_t avail = (hw - s_es.pi_last_frame) & (ES1370_RING_FRAMES - 1u);
    if (avail == 0u) return 0u;
    if (avail > max_frames) avail = max_frames;

    for (uint32_t i = 0u; i < avail; i++) {
        uint32_t idx = (s_es.pi_last_frame + i) & (ES1370_RING_FRAMES - 1u);
        out_stereo[i * 2u + 0u] = s_es.pi_ring[idx * 2u + 0u];
        out_stereo[i * 2u + 1u] = s_es.pi_ring[idx * 2u + 1u];
    }
    s_es.pi_last_frame = (s_es.pi_last_frame + avail) & (ES1370_RING_FRAMES - 1u);
    return avail;
}

static audio_hw_ops_t s_es1370_ops = {
    .backend_id       = AUDIO_BACKEND_ES1370,
    .name             = "Ensoniq AudioPCI (ES1370)",
    .dev_info_name    = "Ensoniq ES1370 PCI Audio",
    .supports_irq     = true,
    .supports_dma     = true,
    .supports_capture = true,
    .sample_rate      = ES1370_SAMPLE_RATE,
    .capture_rate     = ES1370_SAMPLE_RATE,
    .ring_frames      = ES1370_RING_FRAMES,
    .period_frames    = ES1370_PERIOD_FRAMES,
    .get_dma_ring     = es1370_get_dma_ring,
    .get_hw_frame     = es1370_get_hw_frame,
    .start            = es1370_start,
    .stop             = es1370_stop,
    .commit_frames    = es1370_commit_frames,
    .set_master_vol   = es1370_set_master_vol,
    .capture_start    = es1370_capture_start,
    .capture_stop     = es1370_capture_stop,
    .capture_poll_s16 = es1370_capture_poll_s16
};

static void es1370_free_ring(int16_t *ring) {
    if (!ring) return;
    for (size_t off = 0u; off < ES1370_RING_FRAMES * 4u; off += 4096u) {
        memory_page_free((uint8_t *)ring + off);
    }
}

const audio_hw_ops_t *es1370_probe(void) {
    if (s_es.initialized) return &s_es1370_ops;
    if (pci_get_count() == 0u) pci_scan_all(NULL, NULL);

    const pci_device_t *found = NULL;
    uint32_t pcnt = pci_get_count();
    for (uint32_t i = 0u; i < pcnt; i++) {
        const pci_device_t *p = pci_get_device(i);
        if (p && p->vendor_id == ES1370_VENDOR_ID && p->device_id == ES1370_DEVICE_ID) {
            found = p;
            break;
        }
    }
    if (!found || found->bar_count < 1u || !pci_bar_is_io(found, 0u)) return NULL;
    uint64_t b0 = pci_get_bar_addr(found, 0u);
    if (b0 == 0ULL || b0 > 0xFFC0ULL) return NULL;

    pci_enable_bus_mastering(found);
    memset(&s_es, 0, sizeof(s_es));
    s_es.io_base = (uint16_t)b0;

    /* Verify hardware responds and initialize codec clock divider */
    if (inl((uint16_t)(s_es.io_base + ES1370_REG_STATUS)) == 0xFFFFFFFFu) {
        memset(&s_es, 0, sizeof(s_es));
        return NULL;
    }

    s_es.ctrl = ES1370_CTRL_CDC_EN | ((ES1370_PCLKDIV << ES1370_CTRL_PCLKDIV_SH) & ES1370_CTRL_PCLKDIV_MK);
    s_es.sctrl = 0u;
    outl((uint16_t)(s_es.io_base + ES1370_REG_CONTROL), s_es.ctrl);
    outl((uint16_t)(s_es.io_base + ES1370_REG_SERIAL), 0u);

    /* Power up and unmute mixer outputs */
    if (!es1370_codec_write(AK4531_RESET, 0x03u) ||
        !es1370_codec_write(AK4531_LMASTER, 0x00u) ||
        !es1370_codec_write(AK4531_RMASTER, 0x00u) ||
        !es1370_codec_write(AK4531_LVOICE, 0x00u) ||
        !es1370_codec_write(AK4531_RVOICE, 0x00u) ||
        !es1370_codec_write(AK4531_OUT_SW1, 0x7Fu) ||
        !es1370_codec_write(AK4531_OUT_SW2, 0x3Fu) ||
        !es1370_codec_write(AK4531_LIN_SW1, 0x10u) ||
        !es1370_codec_write(AK4531_RIN_SW1, 0x08u)) {
        memset(&s_es, 0, sizeof(s_es));
        return NULL;
    }

    s_es.po_ring = (int16_t *)memory_pages_alloc_contiguous(ES1370_RING_FRAMES * 4u, 4096u);
    s_es.pi_ring = (int16_t *)memory_pages_alloc_contiguous(ES1370_RING_FRAMES * 4u, 4096u);
    if (!s_es.po_ring || !s_es.pi_ring) {
        es1370_free_ring(s_es.po_ring);
        es1370_free_ring(s_es.pi_ring);
        memset(&s_es, 0, sizeof(s_es));
        return NULL;
    }
    memset(s_es.po_ring, 0, ES1370_RING_FRAMES * 4u);
    memset(s_es.pi_ring, 0, ES1370_RING_FRAMES * 4u);

    uint64_t po_pa = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)s_es.po_ring, false);
    uint64_t pi_pa = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)s_es.pi_ring, false);
    if (po_pa == 0ULL || po_pa >= 0x100000000ULL || pi_pa == 0ULL || pi_pa >= 0x100000000ULL) {
        es1370_free_ring(s_es.po_ring);
        es1370_free_ring(s_es.pi_ring);
        memset(&s_es, 0, sizeof(s_es));
        return NULL;
    }
    s_es.po_phys = (uint32_t)po_pa;
    s_es.pi_phys = (uint32_t)pi_pa;
    s_es.initialized = true;

    if (found->irq > 0u && found->irq < 16u) {
        irq_register_handler(found->irq, es1370_irq_handler, NULL, 0u);
        irq_enable(found->irq);
    }

    serial_printf("[audio] ES1370 initialized (%04x:%04x, io=0x%x, IRQ=%u, %uHz).\n",
                  found->vendor_id, found->device_id, (unsigned)s_es.io_base,
                  (unsigned)found->irq, (unsigned)ES1370_SAMPLE_RATE);
    return &s_es1370_ops;
}
