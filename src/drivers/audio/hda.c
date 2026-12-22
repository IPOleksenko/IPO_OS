#include "audio_hw.h"
#include <driver/pci.h>
#include <kernel/smp.h>
#include <memory/memory_map.h>
#include <memory/address_space.h>
#include <kernel/irq.h>
#include <system/timer.h>
#include <ioport.h>
#include <stdio.h>
#include <string.h>

#define HDA_RING_FRAMES     16384u
#define HDA_PERIOD_FRAMES   512u
#define HDA_BDL_ENTRIES     32u

#define HDA_REG_GCAP        0x00u
#define HDA_REG_GCTL        0x08u
#define HDA_REG_WAKEEN      0x0Cu
#define HDA_REG_STATESTS    0x0Eu
#define HDA_REG_INTCTL      0x20u
#define HDA_REG_INTSTS      0x24u
#define HDA_REG_CORBLBASE   0x40u
#define HDA_REG_CORBUBASE   0x44u
#define HDA_REG_CORBWP      0x48u
#define HDA_REG_CORBRP      0x4Au
#define HDA_REG_CORBCTL     0x4Cu
#define HDA_REG_CORBSIZE    0x4Eu
#define HDA_REG_RIRBLBASE   0x50u
#define HDA_REG_RIRBUBASE   0x54u
#define HDA_REG_RIRBWP      0x58u
#define HDA_REG_RINTCNT     0x5Au
#define HDA_REG_RIRBCTL     0x5Cu
#define HDA_REG_RIRBSIZE    0x5Eu
#define HDA_REG_IC          0x60u
#define HDA_REG_IR          0x64u
#define HDA_REG_IRS         0x68u
#define HDA_REG_DPLBASE     0x70u
#define HDA_REG_DPUBASE     0x74u

#define HDA_SD_CTL          0x00u
#define HDA_SD_STS          0x03u
#define HDA_SD_LPIB         0x04u
#define HDA_SD_CBL          0x08u
#define HDA_SD_LVI          0x0Cu
#define HDA_SD_FMT          0x12u
#define HDA_SD_BDPL         0x18u
#define HDA_SD_BDPU         0x1Cu

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint32_t len;
    uint32_t flags; /* bit 0: IOC */
} hda_bdl_entry_t;

typedef struct {
    bool initialized;
    pci_device_t pdev;
    volatile uint8_t *mmio;

    uint8_t num_iss;
    uint8_t num_oss;
    bool supports_64bit;
    uint32_t osd_off;
    uint32_t isd_off;
    spinlock_t verb_lock;

    uint32_t *corb;
    uint64_t *rirb;
    uint16_t corb_cnt;
    uint16_t rirb_cnt;
    uint16_t corb_wp;
    uint16_t rirb_rp;

    uint8_t codec_cad;
    uint8_t dac_nid;
    uint8_t adc_nid;
    uint16_t sd_fmt;

    hda_bdl_entry_t *out_bdl;
    int16_t *out_ring;
    bool out_running;

    hda_bdl_entry_t *in_bdl;
    int16_t *in_ring;
    bool in_running;
    uint32_t in_last_frame;
} hda_state_t;

static hda_state_t s_hda = {0};

static inline uint8_t  hda_rd8 (uint32_t off) { return *(volatile uint8_t  *)(s_hda.mmio + off); }
static inline uint16_t hda_rd16(uint32_t off) { return *(volatile uint16_t *)(s_hda.mmio + off); }
static inline uint32_t hda_rd32(uint32_t off) { return *(volatile uint32_t *)(s_hda.mmio + off); }
static inline void hda_wr8 (uint32_t off, uint8_t  v) { *(volatile uint8_t  *)(s_hda.mmio + off) = v; }
static inline void hda_wr16(uint32_t off, uint16_t v) { *(volatile uint16_t *)(s_hda.mmio + off) = v; }
static inline void hda_wr32(uint32_t off, uint32_t v) { *(volatile uint32_t *)(s_hda.mmio + off) = v; }

static bool hda_verb_corb(uint8_t cad, uint8_t nid, uint32_t payload, uint32_t *out_resp) {
    uint32_t cmd = ((uint32_t)(cad & 0xFu) << 28) | ((uint32_t)nid << 20) | (payload & 0xFFFFFu);
    ipo_reg_t flags = spin_lock_irqsave(&s_hda.verb_lock);
    bool corb_on = (s_hda.corb && s_hda.rirb && s_hda.corb_cnt > 0u &&
                    (hda_rd8(HDA_REG_CORBCTL) & 0x02u) != 0u &&
                    (hda_rd8(HDA_REG_RIRBCTL) & 0x02u) != 0u);
    if (corb_on) {
        uint16_t next_wp = (uint16_t)((s_hda.corb_wp + 1u) % s_hda.corb_cnt);
        s_hda.corb[next_wp] = cmd;
        __sync_synchronize();
        s_hda.corb_wp = next_wp;
        hda_wr16(HDA_REG_CORBWP, next_wp);

        for (;;) {
            uint16_t rwp = hda_rd16(HDA_REG_RIRBWP) & 0x00FFu;
            if (rwp != s_hda.rirb_rp) {
                __asm__ volatile("lfence" ::: "memory");
                s_hda.rirb_rp = (uint16_t)((s_hda.rirb_rp + 1u) % s_hda.rirb_cnt);
                uint64_t resp_entry = s_hda.rirb[s_hda.rirb_rp];
                /* Unconditionally W1C RINTFL/RIRBOIS (safe per HDA §3.3.29 and clears QEMU rirb_count) */
                hda_wr8(0x5Du, 0x05u);
                spin_unlock_irqrestore(&s_hda.verb_lock, flags);
                if (out_resp) *out_resp = (uint32_t)(resp_entry & 0xFFFFFFFFULL);
                return true;
            }
            if (hda_rd32(HDA_REG_GCTL) == 0xFFFFFFFFu) {
                spin_unlock_irqrestore(&s_hda.verb_lock, flags);
                if (out_resp) *out_resp = 0u;
                return false;
            }
            __asm__ volatile("pause");
        }
    }

    /* Immediate Command / Response fallback only when CORB/RIRB DMA is stopped */
    for (;;) {
        uint16_t irs = hda_rd16(HDA_REG_IRS);
        if (irs == 0xFFFFu) {
            spin_unlock_irqrestore(&s_hda.verb_lock, flags);
            if (out_resp) *out_resp = 0u;
            return false;
        }
        if ((irs & 0x01u) == 0u) break;
        __asm__ volatile("pause");
    }
    hda_wr16(HDA_REG_IRS, 0x02u); /* clear IRV */
    hda_wr32(HDA_REG_IC, cmd);
    hda_wr16(HDA_REG_IRS, 0x01u); /* ICB */
    for (;;) {
        uint16_t irs = hda_rd16(HDA_REG_IRS);
        if (irs == 0xFFFFu) {
            spin_unlock_irqrestore(&s_hda.verb_lock, flags);
            if (out_resp) *out_resp = 0u;
            return false;
        }
        if ((irs & 0x01u) == 0u && (irs & 0x02u) != 0u) {
            uint32_t r = hda_rd32(HDA_REG_IR);
            hda_wr16(HDA_REG_IRS, 0x02u);
            spin_unlock_irqrestore(&s_hda.verb_lock, flags);
            if (out_resp) *out_resp = r;
            return true;
        }
        __asm__ volatile("pause");
    }
}

static uint32_t hda_get_param(uint8_t nid, uint8_t param) {
    uint32_t r = 0u;
    (void)hda_verb_corb(s_hda.codec_cad, nid, 0xF0000u | (uint32_t)param, &r);
    return r;
}

static void hda_reset_stream(uint32_t sd_off) {
    uint8_t ctl0 = hda_rd8(sd_off + HDA_SD_CTL);
    hda_wr8(sd_off + HDA_SD_CTL, (uint8_t)(ctl0 & ~0x02u));
    for (;;) {
        uint8_t v = hda_rd8(sd_off + HDA_SD_CTL);
        if (v == 0xFFu || (v & 0x02u) == 0u) break;
        __asm__ volatile("pause");
    }
    hda_wr8(sd_off + HDA_SD_CTL, 0x01u);
    for (;;) {
        uint8_t v = hda_rd8(sd_off + HDA_SD_CTL);
        if (v == 0xFFu || (v & 0x01u) != 0u) break;
        __asm__ volatile("pause");
    }
    hda_wr8(sd_off + HDA_SD_CTL, 0x00u);
    for (;;) {
        uint8_t v = hda_rd8(sd_off + HDA_SD_CTL);
        if (v == 0xFFu || (v & 0x01u) == 0u) break;
        __asm__ volatile("pause");
    }
    hda_wr8(sd_off + HDA_SD_STS, 0x1Cu);
}

static void hda_irq_handler(uint8_t irq, void *ctx) {
    (void)irq;
    (void)ctx;
    if (!s_hda.initialized || !s_hda.mmio) return;
    uint32_t isr = hda_rd32(HDA_REG_INTSTS);
    if (isr == 0u) return;

    if (isr & (1u << s_hda.num_iss)) {
        uint8_t osts = hda_rd8(s_hda.osd_off + HDA_SD_STS);
        if (osts & 0x1Cu) {
            hda_wr8(s_hda.osd_off + HDA_SD_STS, (uint8_t)(osts & 0x1Cu));
        }
    }
    if (s_hda.adc_nid != 0u && s_hda.num_iss > 0u && (isr & 1u)) {
        uint8_t ists = hda_rd8(s_hda.isd_off + HDA_SD_STS);
        if (ists & 0x1Cu) {
            hda_wr8(s_hda.isd_off + HDA_SD_STS, (uint8_t)(ists & 0x1Cu));
        }
    }
    if (isr & (1u << 30)) {
        uint8_t rsts = hda_rd8(0x5Du);
        if (rsts & 0x05u) {
            hda_wr8(0x5Du, (uint8_t)(rsts & 0x05u));
        }
    }
    audio_notify_irq_work();
}

static int16_t *hda_get_dma_ring(void) {
    return s_hda.out_ring;
}

static uint32_t hda_get_hw_frame(void) {
    if (!s_hda.initialized || !s_hda.out_running) return 0u;
    uint32_t lpib = hda_rd32(s_hda.osd_off + HDA_SD_LPIB);
    return (lpib >> 2) & (HDA_RING_FRAMES - 1u);
}

static bool hda_start(void) {
    if (!s_hda.initialized || s_hda.out_running) return s_hda.out_running;
    hda_reset_stream(s_hda.osd_off);
    uint64_t bd_phys = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)s_hda.out_bdl, false);
    if (bd_phys == 0u) return false;
    hda_wr32(s_hda.osd_off + HDA_SD_BDPL, (uint32_t)bd_phys);
    hda_wr32(s_hda.osd_off + HDA_SD_BDPU, (uint32_t)(bd_phys >> 32));
    hda_wr32(s_hda.osd_off + HDA_SD_CBL, HDA_RING_FRAMES * 4u);
    hda_wr16(s_hda.osd_off + HDA_SD_LVI, (uint16_t)(HDA_BDL_ENTRIES - 1u));
    hda_wr16(s_hda.osd_off + HDA_SD_FMT, s_hda.sd_fmt);
    hda_wr8(s_hda.osd_off + HDA_SD_STS, 0x1Cu);

    uint32_t ctl = ((uint32_t)1u << 20) | 0x04u | 0x02u; /* Stream 1 | IOCE | RUN */
    hda_wr8(s_hda.osd_off + 2u, (uint8_t)((ctl >> 16) & 0xFFu));
    hda_wr8(s_hda.osd_off + 1u, (uint8_t)((ctl >> 8) & 0xFFu));
    s_hda.out_running = true;
    hda_wr8(s_hda.osd_off + 0u, (uint8_t)(ctl & 0xFFu));
    return true;
}

static void hda_stop(void) {
    if (!s_hda.initialized || !s_hda.out_running) return;
    uint8_t c0 = hda_rd8(s_hda.osd_off + HDA_SD_CTL);
    hda_wr8(s_hda.osd_off + HDA_SD_CTL, (uint8_t)(c0 & ~0x02u));
    for (;;) {
        uint8_t v = hda_rd8(s_hda.osd_off + HDA_SD_CTL);
        if (v == 0xFFu || (v & 0x02u) == 0u) break;
        __asm__ volatile("pause");
    }
    hda_wr8(s_hda.osd_off + HDA_SD_STS, 0x1Cu);
    s_hda.out_running = false;
}

static void hda_commit_frames(uint64_t write_start, uint32_t count) {
    (void)write_start;
    (void)count;
    if (!s_hda.initialized || !s_hda.out_running) return;
    uint8_t osts = hda_rd8(s_hda.osd_off + HDA_SD_STS);
    if (osts & 0x1Cu) {
        hda_wr8(s_hda.osd_off + HDA_SD_STS, (uint8_t)(osts & 0x1Cu));
    }
}

static void hda_set_master_vol(uint8_t left, uint8_t right) {
    if (!s_hda.initialized || s_hda.dac_nid == 0u) return;
    uint32_t cap = hda_get_param(s_hda.dac_nid, 0x12u); /* Output Amp Cap */
    uint32_t steps = (cap >> 8) & 0x7Fu;
    if (steps == 0u) steps = 0x7Fu;
    uint32_t gl = (left == 0u) ? 0x80u : ((uint32_t)left * steps) / 255u;
    uint32_t gr = (right == 0u) ? 0x80u : ((uint32_t)right * steps) / 255u;
    hda_verb_corb(s_hda.codec_cad, s_hda.dac_nid, 0x3A000u | gl, NULL);
    hda_verb_corb(s_hda.codec_cad, s_hda.dac_nid, 0x39000u | gr, NULL);
}

static bool hda_capture_start(void) {
    if (!s_hda.initialized || s_hda.adc_nid == 0u || s_hda.num_iss == 0u || !s_hda.in_ring) return false;
    if (s_hda.in_running) return true;
    memset(s_hda.in_ring, 0, HDA_RING_FRAMES * 4u);
    hda_reset_stream(s_hda.isd_off);
    uint64_t bd_phys = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)s_hda.in_bdl, false);
    if (bd_phys == 0u) return false;
    hda_wr32(s_hda.isd_off + HDA_SD_BDPL, (uint32_t)bd_phys);
    hda_wr32(s_hda.isd_off + HDA_SD_BDPU, (uint32_t)(bd_phys >> 32));
    hda_wr32(s_hda.isd_off + HDA_SD_CBL, HDA_RING_FRAMES * 4u);
    hda_wr16(s_hda.isd_off + HDA_SD_LVI, (uint16_t)(HDA_BDL_ENTRIES - 1u));
    hda_wr16(s_hda.isd_off + HDA_SD_FMT, s_hda.sd_fmt);
    hda_wr8(s_hda.isd_off + HDA_SD_STS, 0x1Cu);

    uint32_t ctl = ((uint32_t)2u << 20) | 0x04u | 0x02u;
    hda_wr8(s_hda.isd_off + 2u, (uint8_t)((ctl >> 16) & 0xFFu));
    hda_wr8(s_hda.isd_off + 1u, (uint8_t)((ctl >> 8) & 0xFFu));
    s_hda.in_last_frame = 0u;
    s_hda.in_running = true;
    hda_wr8(s_hda.isd_off + 0u, (uint8_t)(ctl & 0xFFu));
    return true;
}

static void hda_capture_stop(void) {
    if (!s_hda.initialized || !s_hda.in_running) return;
    uint8_t c0 = hda_rd8(s_hda.isd_off + HDA_SD_CTL);
    hda_wr8(s_hda.isd_off + HDA_SD_CTL, (uint8_t)(c0 & ~0x02u));
    for (;;) {
        uint8_t v = hda_rd8(s_hda.isd_off + HDA_SD_CTL);
        if (v == 0xFFu || (v & 0x02u) == 0u) break;
        __asm__ volatile("pause");
    }
    hda_wr8(s_hda.isd_off + HDA_SD_STS, 0x1Cu);
    s_hda.in_running = false;
}

static uint32_t hda_capture_poll_s16(int16_t *out_stereo, uint32_t max_frames) {
    if (!s_hda.initialized || !s_hda.in_running || !out_stereo || max_frames == 0u) return 0u;
    uint8_t sts = hda_rd8(s_hda.isd_off + HDA_SD_STS);
    if (sts & 0x1Cu) {
        hda_wr8(s_hda.isd_off + HDA_SD_STS, (uint8_t)(sts & 0x1Cu));
    }
    uint32_t lpib = hda_rd32(s_hda.isd_off + HDA_SD_LPIB);
    uint32_t hw_frame = (lpib >> 2) & (HDA_RING_FRAMES - 1u);
    uint32_t avail = (hw_frame - s_hda.in_last_frame) & (HDA_RING_FRAMES - 1u);
    if (avail > max_frames) avail = max_frames;

    for (uint32_t i = 0u; i < avail; i++) {
        uint32_t idx = (s_hda.in_last_frame + i) & (HDA_RING_FRAMES - 1u);
        out_stereo[i * 2u]      = s_hda.in_ring[idx * 2u];
        out_stereo[i * 2u + 1u] = s_hda.in_ring[idx * 2u + 1u];
    }
    s_hda.in_last_frame = (s_hda.in_last_frame + avail) & (HDA_RING_FRAMES - 1u);
    return avail;
}

static audio_hw_ops_t s_hda_ops = {
    .backend_id = AUDIO_BACKEND_HDA,
    .name = "Intel High Definition Audio (HDA DMA)",
    .dev_info_name = "Intel HD Audio Codec (DMA)",
    .supports_irq = true,
    .supports_dma = true,
    .supports_capture = false,
    .sample_rate = 44100u,
    .capture_rate = 44100u,
    .ring_frames = HDA_RING_FRAMES,
    .period_frames = HDA_PERIOD_FRAMES,
    .get_dma_ring = hda_get_dma_ring,
    .get_hw_frame = hda_get_hw_frame,
    .start = hda_start,
    .stop = hda_stop,
    .commit_frames = hda_commit_frames,
    .set_master_vol = hda_set_master_vol,
    .capture_start = hda_capture_start,
    .capture_stop = hda_capture_stop,
    .capture_poll_s16 = hda_capture_poll_s16,
};

static bool hda_setup_corb_rirb(void) {
    uint8_t *page = (uint8_t *)memory_page_alloc();
    if (!page) return false;
    uint64_t cphys = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)page, false);
    uint64_t rphys = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)(page + 2048u), false);
    if (cphys == 0ULL || rphys == 0ULL ||
        (!s_hda.supports_64bit && (cphys >= 0x100000000ULL || rphys >= 0x100000000ULL))) {
        memory_page_free(page);
        return false;
    }
    memset(page, 0, 4096u);
    s_hda.corb = (uint32_t *)page;
    s_hda.rirb = (uint64_t *)(page + 2048u);

    hda_wr8(HDA_REG_CORBCTL, 0x00u);
    hda_wr8(HDA_REG_RIRBCTL, 0x00u);
    for (;;) {
        uint8_t cc = hda_rd8(HDA_REG_CORBCTL);
        uint8_t rc = hda_rd8(HDA_REG_RIRBCTL);
        if (cc == 0xFFu || rc == 0xFFu) {
            memory_page_free(page);
            return false;
        }
        if ((cc & 0x02u) == 0u && (rc & 0x02u) == 0u) break;
        __asm__ volatile("pause");
    }

    uint8_t ccap = hda_rd8(HDA_REG_CORBSIZE);
    uint8_t csz_bits = (ccap & 0x40u) ? 2u : (ccap & 0x20u) ? 1u : 0u;
    s_hda.corb_cnt = (csz_bits == 2u) ? 256u : (csz_bits == 1u) ? 16u : 2u;
    hda_wr8(HDA_REG_CORBSIZE, csz_bits);

    uint8_t rcap = hda_rd8(HDA_REG_RIRBSIZE);
    uint8_t rsz_bits = (rcap & 0x40u) ? 2u : (rcap & 0x20u) ? 1u : 0u;
    s_hda.rirb_cnt = (rsz_bits == 2u) ? 256u : (rsz_bits == 1u) ? 16u : 2u;
    hda_wr8(HDA_REG_RIRBSIZE, rsz_bits);

    hda_wr32(HDA_REG_CORBLBASE, (uint32_t)cphys);
    hda_wr32(HDA_REG_CORBUBASE, (uint32_t)(cphys >> 32));
    hda_wr32(HDA_REG_RIRBLBASE, (uint32_t)rphys);
    hda_wr32(HDA_REG_RIRBUBASE, (uint32_t)(rphys >> 32));

    hda_wr16(HDA_REG_CORBRP, 0x8000u);
    for (;;) {
        uint16_t rp = hda_rd16(HDA_REG_CORBRP);
        if (rp == 0xFFFFu || (rp & 0x8000u) != 0u) break;
        __asm__ volatile("pause");
    }
    hda_wr16(HDA_REG_CORBRP, 0x0000u);
    for (;;) {
        uint16_t rp = hda_rd16(HDA_REG_CORBRP);
        if (rp == 0xFFFFu || (rp & 0x8000u) == 0u) break;
        __asm__ volatile("pause");
    }

    s_hda.corb_wp = 0u;
    s_hda.rirb_rp = 0u;
    hda_wr16(HDA_REG_CORBWP, 0u);
    hda_wr16(HDA_REG_RIRBWP, 0x8000u);
    hda_wr16(HDA_REG_RINTCNT, 1u);
    hda_wr32(HDA_REG_DPLBASE, 0u);
    hda_wr32(HDA_REG_DPUBASE, 0u);

    hda_wr8(HDA_REG_CORBCTL, 0x02u);
    /* Set RINTCTL (bit 0) alongside RIRBDMAEN (bit 1) so RIRBSTS.RINTFL latches
     * (CIE/GIE stay 0 so no IRQ is asserted); W1C 0x5D resets controller rirb_count. */
    hda_wr8(HDA_REG_RIRBCTL, 0x03u);
    return true;
}

static void hda_free_pages(uint8_t *ring, size_t bytes) {
    if (!ring) return;
    for (size_t off = 0u; off < bytes; off += 4096u) {
        memory_page_free(ring + off);
    }
}

static void hda_unmute_widget(uint8_t nid, bool out_amp, bool in_amp) {
    hda_verb_corb(s_hda.codec_cad, nid, 0x70500u, NULL); /* D0 power */
    if (out_amp) {
        uint32_t cap = hda_get_param(nid, 0x12u);
        uint32_t step = (cap >> 8) & 0x7Fu;
        if (step == 0u) step = 0x7Fu;
        hda_verb_corb(s_hda.codec_cad, nid, 0x3B000u | step, NULL);
    }
    if (in_amp) {
        uint32_t cap = hda_get_param(nid, 0x0Du);
        uint32_t step = (cap >> 8) & 0x7Fu;
        if (step == 0u) step = 0x7Fu;
        hda_verb_corb(s_hda.codec_cad, nid, 0x37000u | step, NULL);
    }
}

const audio_hw_ops_t *hda_probe(void) {
    if (s_hda.initialized) return &s_hda_ops;

    uint32_t cnt = pci_get_count();
    const pci_device_t *found = NULL;
    for (uint32_t i = 0u; i < cnt; i++) {
        const pci_device_t *d = pci_get_device(i);
        if (!d) continue;
        if (d->class_code == 0x04u && d->subclass == 0x03u &&
            !pci_bar_is_io(d, 0u)) {
            found = d;
            break;
        }
    }
    if (!found) {
        return NULL;
    }

    uint64_t bar0 = pci_get_bar_addr(found, 0u);
    if (bar0 == 0ULL) {
        serial_printf("[hda] probe fail: BAR0=0 (%04x:%04x)\n", found->vendor_id, found->device_id);
        return NULL;
    }

    pci_enable_bus_mastering(found);
    /* Clear TCSEL traffic class bits on Intel ICH/PCH HDA so DMA uses TC0 cleanly */
    if (found->vendor_id == 0x8086u) {
        uint8_t tcsel = pci_read_byte(found->bus, found->slot, found->func, 0x44u);
        pci_write_byte(found->bus, found->slot, found->func, 0x44u, (uint8_t)(tcsel & ~0x07u));
    }

    uint64_t bar0_sz = pci_get_bar_size(found, 0u);
    volatile uint8_t *mmio = (volatile uint8_t *)pci_map_bar(bar0, (bar0_sz >= 0x100ULL) ? (size_t)bar0_sz : 0x4000u);
    if (!mmio) {
        serial_printf("[hda] probe fail: pci_map_bar(0x%llx, 0x%llx)\n",
                      (unsigned long long)bar0, (unsigned long long)bar0_sz);
        return NULL;
    }

    memset(&s_hda, 0, sizeof(s_hda));
    spinlock_init(&s_hda.verb_lock);
    s_hda.pdev = *found;
    s_hda.pdev.bar = NULL;
    s_hda.pdev.bar_cap = 0u;
    s_hda.pdev.bar_count = 0u;
    s_hda.pdev.vendor_name = NULL;
    s_hda.pdev.device_name = NULL;
    s_hda.mmio = mmio;

    hda_wr32(HDA_REG_INTCTL, 0u);
    uint32_t gctl = hda_rd32(HDA_REG_GCTL);
    hda_wr32(HDA_REG_GCTL, gctl & ~1u);
    for (;;) {
        uint32_t gv = hda_rd32(HDA_REG_GCTL);
        if (gv == 0xFFFFFFFFu) {
            memset(&s_hda, 0, sizeof(s_hda));
            return NULL;
        }
        if ((gv & 1u) == 0u) break;
        __asm__ volatile("pause");
    }

    hda_wr32(HDA_REG_GCTL, hda_rd32(HDA_REG_GCTL) | 1u);
    for (;;) {
        uint32_t gv = hda_rd32(HDA_REG_GCTL);
        if (gv == 0xFFFFFFFFu) {
            memset(&s_hda, 0, sizeof(s_hda));
            return NULL;
        }
        if ((gv & 1u) != 0u) break;
        __asm__ volatile("pause");
    }

    /* HDA §4.3: wait >= 521 us after CRST=1 for codec link discovery */
    uint32_t t0 = timer_millis();
    while (timer_elapsed_ms(t0) < 5u) __asm__ volatile("pause");

    uint16_t statests = hda_rd16(HDA_REG_STATESTS);
    if (statests == 0u) {
        serial_printf("[hda] probe fail: STATESTS=0 (no codecs)\n");
        memset(&s_hda, 0, sizeof(s_hda));
        return NULL;
    }

    uint16_t gcap = hda_rd16(HDA_REG_GCAP);
    s_hda.supports_64bit = (gcap & 1u) != 0u;
    s_hda.num_iss = (uint8_t)((gcap >> 8) & 0x0Fu);
    s_hda.num_oss = (uint8_t)((gcap >> 12) & 0x0Fu);
    if (s_hda.num_oss == 0u) {
        serial_printf("[hda] probe fail: num_oss=0 (GCAP=0x%x)\n", gcap);
        memset(&s_hda, 0, sizeof(s_hda));
        return NULL;
    }
    s_hda.isd_off = 0x80u;
    s_hda.osd_off = 0x80u + (uint32_t)s_hda.num_iss * 0x20u;

    hda_wr16(HDA_REG_STATESTS, statests);
    hda_wr16(HDA_REG_WAKEEN, 0u);
    if (!hda_setup_corb_rirb()) {
        serial_printf("[hda] probe fail: corb/rirb setup\n");
        memset(&s_hda, 0, sizeof(s_hda));
        return NULL;
    }

    /* Probe all discovered codecs; pick the first with an AFG containing a DAC */
    uint8_t afg_nid = 0u;
    uint32_t dbg_root = 0u;
    bool dbg_ok = false;
    for (uint8_t c = 0u; c < 15u; c++) {
        if (!(statests & (1u << c))) continue;
        s_hda.codec_cad = c;
        uint32_t root_nodes = 0u;
        dbg_ok = hda_verb_corb(c, 0u, 0xF0004u, &root_nodes);
        dbg_root = root_nodes;
        if (!dbg_ok) continue;
        uint8_t fg_start = (uint8_t)((root_nodes >> 16) & 0xFFu);
        uint8_t fg_cnt   = (uint8_t)(root_nodes & 0xFFu);
        for (uint8_t f = 0u; f < fg_cnt; f++) {
            uint8_t nid = (uint8_t)(fg_start + f);
            uint32_t ftype = hda_get_param(nid, 0x05u) & 0xFFu;
            if (ftype == 0x01u) {
                afg_nid = nid;
                break;
            }
        }
        if (afg_nid != 0u) break;
    }
    if (afg_nid == 0u) {
        serial_printf("[hda] probe fail: no AFG (STATESTS=0x%x CORBCTL=0x%x RIRBCTL=0x%x CORBWP=0x%x CORBRP=0x%x RIRBWP=0x%x RIRBSTS=0x%x IRS=0x%x ok=%d root=0x%x corb=%p)\n",
                      statests, hda_rd8(HDA_REG_CORBCTL), hda_rd8(HDA_REG_RIRBCTL),
                      hda_rd16(HDA_REG_CORBWP), hda_rd16(HDA_REG_CORBRP),
                      hda_rd16(HDA_REG_RIRBWP), hda_rd8(0x5Du), hda_rd16(HDA_REG_IRS),
                      dbg_ok ? 1 : 0, dbg_root, (void *)s_hda.corb);
        hda_wr8(HDA_REG_CORBCTL, 0x00u);
        hda_wr8(HDA_REG_RIRBCTL, 0x00u);
        memory_page_free(s_hda.corb);
        memset(&s_hda, 0, sizeof(s_hda));
        return NULL;
    }

    hda_verb_corb(s_hda.codec_cad, afg_nid, 0x70500u, NULL); /* D0 */
    uint32_t afg_nodes = hda_get_param(afg_nid, 0x04u);
    uint8_t w_start = (uint8_t)((afg_nodes >> 16) & 0xFFu);
    uint8_t w_cnt   = (uint8_t)(afg_nodes & 0xFFu);

    for (uint8_t w = 0u; w < w_cnt; w++) {
        uint8_t nid = (uint8_t)(w_start + w);
        uint32_t wcap = hda_get_param(nid, 0x09u);
        uint8_t wtype = (uint8_t)((wcap >> 20) & 0x0Fu);
        bool has_out_amp = (wcap & (1u << 2)) != 0u;
        bool has_in_amp  = (wcap & (1u << 1)) != 0u;
        bool has_conn_list = (wcap & (1u << 8)) != 0u;

        if (wtype == 0x0u) {
            if (s_hda.dac_nid == 0u) s_hda.dac_nid = nid;
            hda_unmute_widget(nid, has_out_amp, false);
        } else if (wtype == 0x1u) {
            if (s_hda.adc_nid == 0u) s_hda.adc_nid = nid;
            hda_unmute_widget(nid, false, has_in_amp);
        } else if (wtype == 0x2u || wtype == 0x3u) {
            hda_unmute_widget(nid, has_out_amp, has_in_amp);
            if (has_conn_list) hda_verb_corb(s_hda.codec_cad, nid, 0x70100u, NULL);
        } else if (wtype == 0x4u) {
            uint32_t pcap = hda_get_param(nid, 0x0Cu);
            hda_unmute_widget(nid, has_out_amp, has_in_amp);
            if (has_conn_list) hda_verb_corb(s_hda.codec_cad, nid, 0x70100u, NULL);
            if (pcap & (1u << 4)) {
                hda_verb_corb(s_hda.codec_cad, nid, 0x70740u, NULL); /* PIN_OUT_EN */
                hda_verb_corb(s_hda.codec_cad, nid, 0x70C02u, NULL); /* EAPD */
            } else if (pcap & (1u << 5)) {
                hda_verb_corb(s_hda.codec_cad, nid, 0x70720u, NULL); /* PIN_IN_EN */
            }
        }
    }

    if (s_hda.dac_nid == 0u) {
        serial_printf("[hda] probe fail: no DAC (afg=%u, w_start=%u, w_cnt=%u)\n", afg_nid, w_start, w_cnt);
        hda_wr8(HDA_REG_CORBCTL, 0x00u);
        hda_wr8(HDA_REG_RIRBCTL, 0x00u);
        memory_page_free(s_hda.corb);
        memset(&s_hda, 0, sizeof(s_hda));
        return NULL;
    }

    /* Check 16-bit PCM and 44.1 kHz vs 48 kHz support on DAC / AFG */
    uint32_t pcm_caps = hda_get_param(s_hda.dac_nid, 0x0Au);
    if (pcm_caps == 0u) pcm_caps = hda_get_param(afg_nid, 0x0Au);
    if (pcm_caps != 0u && ((pcm_caps & 0x001F0000u) != 0u) && ((pcm_caps & (1u << 17)) == 0u)) {
        serial_printf("[hda] probe fail: no 16-bit PCM (pcm_caps=0x%x)\n", pcm_caps);
        hda_wr8(HDA_REG_CORBCTL, 0x00u);
        hda_wr8(HDA_REG_RIRBCTL, 0x00u);
        memory_page_free(s_hda.corb);
        memset(&s_hda, 0, sizeof(s_hda));
        return NULL;
    }
    /* Pick the best supported 16-bit stereo PCM sample rate reported by the codec. */
    static const struct {
        uint8_t  cap_bit;
        uint32_t hz;
        uint16_t sd_fmt;
    } k_hda_rates[] = {
        {  5u,  44100u, 0x4011u },
        {  6u,  48000u, 0x0011u },
        {  8u,  96000u, 0x0811u },
        {  7u,  88200u, 0x4811u },
        { 10u, 192000u, 0x1811u },
        {  9u, 176400u, 0x5811u },
        {  4u,  32000u, 0x0A11u },
        {  3u,  22050u, 0x4111u },
        {  2u,  16000u, 0x0211u },
        {  1u,  11025u, 0x4311u },
        {  0u,   8000u, 0x0511u },
    };
    uint16_t sd_fmt = 0x4011u;
    uint32_t hw_rate = 44100u;
    if (pcm_caps != 0u) {
        bool matched = false;
        for (size_t ri = 0u; ri < sizeof(k_hda_rates) / sizeof(k_hda_rates[0]); ri++) {
            if ((pcm_caps & (1u << k_hda_rates[ri].cap_bit)) != 0u) {
                sd_fmt = k_hda_rates[ri].sd_fmt;
                hw_rate = k_hda_rates[ri].hz;
                matched = true;
                break;
            }
        }
        if (!matched) {
            sd_fmt = 0x0011u;
            hw_rate = 48000u;
        }
    }
    s_hda.sd_fmt = sd_fmt;

    /* Program DAC stream 1 */
    hda_verb_corb(s_hda.codec_cad, s_hda.dac_nid, 0x70610u, NULL);
    hda_verb_corb(s_hda.codec_cad, s_hda.dac_nid, 0x20000u | (uint32_t)s_hda.sd_fmt, NULL);

    /* Allocate playback BDL + DMA ring */
    s_hda.out_bdl  = (hda_bdl_entry_t *)memory_page_alloc();
    s_hda.out_ring = (int16_t *)memory_pages_alloc_contiguous(HDA_RING_FRAMES * 4u, 4096u);
    if (!s_hda.out_bdl || !s_hda.out_ring) {
        serial_printf("[hda] probe fail: out_bdl/out_ring alloc\n");
        if (s_hda.out_bdl) memory_page_free(s_hda.out_bdl);
        hda_free_pages((uint8_t *)s_hda.out_ring, HDA_RING_FRAMES * 4u);
        hda_wr8(HDA_REG_CORBCTL, 0x00u);
        hda_wr8(HDA_REG_RIRBCTL, 0x00u);
        memory_page_free(s_hda.corb);
        memset(&s_hda, 0, sizeof(s_hda));
        return NULL;
    }
    memset(s_hda.out_bdl, 0, 4096u);
    memset(s_hda.out_ring, 0, HDA_RING_FRAMES * 4u);
    for (uint32_t i = 0u; i < HDA_BDL_ENTRIES; i++) {
        uint64_t seg_phys = (uint64_t)address_space_virt_to_phys(
            (ipo_vaddr_t)(uintptr_t)((uint8_t *)s_hda.out_ring + (size_t)i * (HDA_PERIOD_FRAMES * 4u)), false);
        if (seg_phys == 0ULL || (!s_hda.supports_64bit && seg_phys >= 0x100000000ULL)) {
            memory_page_free(s_hda.out_bdl);
            hda_free_pages((uint8_t *)s_hda.out_ring, HDA_RING_FRAMES * 4u);
            hda_wr8(HDA_REG_CORBCTL, 0x00u);
            hda_wr8(HDA_REG_RIRBCTL, 0x00u);
            memory_page_free(s_hda.corb);
            memset(&s_hda, 0, sizeof(s_hda));
            return NULL;
        }
        s_hda.out_bdl[i].addr  = seg_phys;
        s_hda.out_bdl[i].len   = HDA_PERIOD_FRAMES * 4u;
        s_hda.out_bdl[i].flags = 1u; /* IOC every 512-frame period */
    }

    bool capture_ok = false;
    if (s_hda.adc_nid != 0u && s_hda.num_iss > 0u) {
        s_hda.in_bdl  = (hda_bdl_entry_t *)memory_page_alloc();
        s_hda.in_ring = (int16_t *)memory_pages_alloc_contiguous(HDA_RING_FRAMES * 4u, 4096u);
        if (s_hda.in_bdl && s_hda.in_ring) {
            bool cap_pa_ok = true;
            memset(s_hda.in_bdl, 0, 4096u);
            memset(s_hda.in_ring, 0, HDA_RING_FRAMES * 4u);
            for (uint32_t i = 0u; i < HDA_BDL_ENTRIES; i++) {
                uint64_t seg_phys = (uint64_t)address_space_virt_to_phys(
                    (ipo_vaddr_t)(uintptr_t)((uint8_t *)s_hda.in_ring + (size_t)i * (HDA_PERIOD_FRAMES * 4u)), false);
                if (seg_phys == 0ULL || (!s_hda.supports_64bit && seg_phys >= 0x100000000ULL)) {
                    cap_pa_ok = false;
                    break;
                }
                s_hda.in_bdl[i].addr  = seg_phys;
                s_hda.in_bdl[i].len   = HDA_PERIOD_FRAMES * 4u;
                s_hda.in_bdl[i].flags = 1u; /* IOC every 512-frame period */
            }
            if (cap_pa_ok) {
                hda_verb_corb(s_hda.codec_cad, s_hda.adc_nid, 0x70620u, NULL);
                hda_verb_corb(s_hda.codec_cad, s_hda.adc_nid, 0x20000u | (uint32_t)s_hda.sd_fmt, NULL);
                capture_ok = true;
            }
        }
        if (!capture_ok) {
            if (s_hda.in_bdl) memory_page_free(s_hda.in_bdl);
            hda_free_pages((uint8_t *)s_hda.in_ring, HDA_RING_FRAMES * 4u);
            s_hda.in_bdl = NULL;
            s_hda.in_ring = NULL;
        }
    }

    s_hda_ops.sample_rate = hw_rate;
    s_hda_ops.capture_rate = hw_rate;
    s_hda_ops.supports_capture = capture_ok;
    s_hda.initialized = true;

    if (found->irq > 0u && found->irq < 16u) {
        irq_register_handler(found->irq, hda_irq_handler, NULL, 0u);
        irq_enable(found->irq);
        uint32_t imask = (1u << 31) | (1u << s_hda.num_iss);
        if (capture_ok) imask |= 1u;
        hda_wr32(HDA_REG_INTCTL, imask);
    }

    serial_printf("[audio] Intel HDA initialized (%04x:%04x, IRQ=%u, CAD=%u, DAC=%u, ADC=%u, rate=%uHz, capture=%d).\n",
                  found->vendor_id, found->device_id, found->irq, s_hda.codec_cad,
                  s_hda.dac_nid, s_hda.adc_nid, hw_rate, capture_ok ? 1 : 0);
    return &s_hda_ops;
}
