#include <driver/usb/usb_ohci.h>
#include <driver/pci.h>
#include <driver/storage/block_dev.h>
#include <kernel/smp.h>
#include <memory/address_space.h>
#include <memory/memory_map.h>
#include <memory/kmalloc.h>
#include <system/timer.h>
#include <stdio.h>
#include <string.h>

#define OHCI_REG_CTRL       0x04u
#define OHCI_REG_CMDSTS     0x08u
#define OHCI_REG_INTSTS     0x0Cu
#define OHCI_REG_INTDIS     0x14u
#define OHCI_REG_HCCA       0x18u
#define OHCI_REG_CTRL_HEAD  0x20u
#define OHCI_REG_CTRL_CUR   0x24u
#define OHCI_REG_BULK_HEAD  0x28u
#define OHCI_REG_BULK_CUR   0x2Cu
#define OHCI_REG_FMINTERVAL 0x34u
#define OHCI_REG_PERSTART   0x40u
#define OHCI_REG_RHDESCA    0x48u
#define OHCI_REG_RHSTS      0x50u
#define OHCI_REG_RHPORT0    0x54u

#define OHCI_MAX_TDS        64u

typedef struct __attribute__((packed, aligned(16))) {
    volatile uint32_t control;
    volatile uint32_t tail_p;
    volatile uint32_t head_p;
    volatile uint32_t next_ed;
} ohci_ed_t;

typedef struct __attribute__((packed, aligned(16))) {
    volatile uint32_t control;
    volatile uint32_t cbp;
    volatile uint32_t next_td;
    volatile uint32_t be;
} ohci_td_t;

typedef struct __attribute__((packed)) {
    uint32_t sig;
    uint32_t tag;
    uint32_t xfer_len;
    uint8_t  flags;
    uint8_t  lun;
    uint8_t  cb_len;
    uint8_t  cb[16];
} ohci_cbw_t;

typedef struct __attribute__((packed)) {
    uint32_t sig;
    uint32_t tag;
    uint32_t residue;
    uint8_t  status;
} ohci_csw_t;

typedef struct {
    volatile uint8_t *mmio;
    bool        dead;
    uint8_t    *hcca;
    uint64_t    hcca_pa;
    ohci_ed_t  *ed;
    uint64_t    ed_pa;
    ohci_td_t  *tds;
    uint64_t    tds_pa;
    ohci_td_t  *dummy;
    uint64_t    dummy_pa;
    uint8_t    *setup_buf;
    uint64_t    setup_pa;
    uint8_t    *bounce;
    uint64_t    bounce_pa;
    spinlock_t  lock;
} ohci_ctrl_t;

typedef struct {
    ohci_ctrl_t *ctrl;
    uint8_t  addr;
    uint8_t  ep_in;
    uint8_t  ep_out;
    uint16_t mps_in;
    uint16_t mps_out;
    uint8_t  tog_in;
    uint8_t  tog_out;
    uint32_t sector_size;
    uint64_t total_sectors;
    uint32_t next_tag;
} ohci_msc_dev_t;

static uint32_t s_ohci_msc_count = 0u;

static inline uint64_t ohci_v2p(const void *p) {
    if (!p) return 0ULL;
    ipo_paddr_t pa = address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)p, false);
    return (uint64_t)pa;
}

static inline uint32_t ohci_rd32(volatile uint8_t *base, uint32_t off) {
    return *(volatile uint32_t *)(base + off);
}

static inline void ohci_wr32(volatile uint8_t *base, uint32_t off, uint32_t val) {
    *(volatile uint32_t *)(base + off) = val;
}

static void ohci_delay_ms(uint32_t ms) {
    uint32_t t0 = timer_millis();
    while (timer_elapsed_ms(t0) < ms) __asm__ volatile("pause");
}

static bool ohci_exec_ed_locked(ohci_ctrl_t *c, bool is_ctrl, uint8_t addr, uint8_t ep, uint16_t mps,
                                uint32_t n_tds, uint8_t *toggle, uint32_t timeout_ms, bool *out_stall) {
    (void)timeout_ms;
    if (out_stall) *out_stall = false;
    if (c->dead || n_tds == 0u || n_tds > OHCI_MAX_TDS) return false;
    c->dummy->control = 0xF0000000u;
    c->dummy->cbp = 0u;
    c->dummy->next_td = 0u;
    c->dummy->be = 0u;

    uint32_t carry = (toggle && *toggle) ? 2u : 0u;
    c->ed->control = ((uint32_t)mps << 16) | ((uint32_t)(ep & 0x0Fu) << 7) | (uint32_t)(addr & 0x7Fu);
    c->ed->tail_p = (uint32_t)c->dummy_pa;
    c->ed->head_p = (uint32_t)c->tds_pa | carry;
    c->ed->next_ed = 0u;

    uint32_t en_bit = is_ctrl ? (1u << 4) : (1u << 5); /* CLE / BLE */
    uint32_t fill_bit = is_ctrl ? (1u << 1) : (1u << 2); /* CLF / BLF */

    if (is_ctrl) {
        ohci_wr32(c->mmio, OHCI_REG_CTRL_HEAD, (uint32_t)c->ed_pa);
        ohci_wr32(c->mmio, OHCI_REG_CTRL_CUR, 0u);
    } else {
        ohci_wr32(c->mmio, OHCI_REG_BULK_HEAD, (uint32_t)c->ed_pa);
        ohci_wr32(c->mmio, OHCI_REG_BULK_CUR, 0u);
    }
    __asm__ volatile("mfence" ::: "memory");
    ohci_wr32(c->mmio, OHCI_REG_CTRL, (ohci_rd32(c->mmio, OHCI_REG_CTRL) & ~0x30u) | 0x80u | en_bit);
    ohci_wr32(c->mmio, OHCI_REG_CMDSTS, fill_bit);

    bool done = false;
    for (;;) {
        uint32_t hp = c->ed->head_p;
        if ((hp & 1u) != 0u || (hp & ~0x0Fu) == (uint32_t)c->dummy_pa) {
            done = true;
            break;
        }
        uint32_t ist = ohci_rd32(c->mmio, OHCI_REG_INTSTS);
        if (ist == 0xFFFFFFFFu || (ist & (1u << 4)) != 0u) { /* UnrecoverableError or bus unplug */
            c->dead = true;
            break;
        }
        __asm__ volatile("pause");
    }

    ohci_wr32(c->mmio, OHCI_REG_CTRL, (ohci_rd32(c->mmio, OHCI_REG_CTRL) & ~0x30u) | 0x80u);
    /* Per OHCI §6.4.2, wait for next Start-of-Frame before touching/clearing ED/TDs after disable */
    if (!done && !c->dead) {
        ohci_wr32(c->mmio, OHCI_REG_INTSTS, (1u << 2)); /* clear SF */
        for (;;) {
            uint32_t ist = ohci_rd32(c->mmio, OHCI_REG_INTSTS);
            if (ist & (1u << 2)) break;
            if (ist == 0xFFFFFFFFu || (ist & (1u << 4)) != 0u) {
                c->dead = true;
                break;
            }
            __asm__ volatile("pause");
        }
    }
    if (is_ctrl) ohci_wr32(c->mmio, OHCI_REG_CTRL_HEAD, 0u);
    else ohci_wr32(c->mmio, OHCI_REG_BULK_HEAD, 0u);

    if (!done) {
        serial_printf("[usb_ohci] exec timeout is_ctrl=%u ep=%u hp=0x%08x intsts=0x%08x ctrl=0x%08x dead=%u\n",
                      (unsigned)is_ctrl, (unsigned)ep, (unsigned)c->ed->head_p,
                      (unsigned)ohci_rd32(c->mmio, OHCI_REG_INTSTS),
                      (unsigned)ohci_rd32(c->mmio, OHCI_REG_CTRL),
                      (unsigned)c->dead);
        return false;
    }
    if ((c->ed->head_p & 1u) != 0u) {
        uint32_t bad_cc = 0xFFu;
        for (uint32_t i = 0u; i < n_tds; i++) {
            uint32_t cc = c->tds[i].control >> 28;
            if (cc != 0u && bad_cc == 0xFFu) bad_cc = cc;
            if (cc == 4u) { if (out_stall) *out_stall = true; break; }
        }
        serial_printf("[usb_ohci] exec halted is_ctrl=%u ep=%u hp=0x%08x cc=%u\n",
                      (unsigned)is_ctrl, (unsigned)ep, (unsigned)c->ed->head_p, (unsigned)bad_cc);
        return false;
    }
    for (uint32_t i = 0u; i < n_tds; i++) {
        uint32_t cc = c->tds[i].control >> 28;
        if (cc == 4u) { if (out_stall) *out_stall = true; return false; }
        if (cc != 0u && cc != 9u) {
            serial_printf("[usb_ohci] exec bad cc=%u is_ctrl=%u ep=%u\n",
                          (unsigned)cc, (unsigned)is_ctrl, (unsigned)ep);
            return false; /* Allow NoError (0) or DataUnderrun (9) */
        }
    }
    if (toggle) *toggle = (uint8_t)((c->ed->head_p >> 1) & 1u);
    return true;
}

static bool ohci_ctrl_xfer_locked(ohci_ctrl_t *c, uint8_t addr, uint16_t ep0_mps,
                                  uint8_t bmReq, uint8_t bReq,
                                  uint16_t wVal, uint16_t wIdx, void *data, uint16_t wLen, bool dir_in) {
    if (c->dead) return false;
    uint16_t mps = ep0_mps ? ep0_mps : 8u;
    c->setup_buf[0] = bmReq;
    c->setup_buf[1] = bReq;
    c->setup_buf[2] = (uint8_t)(wVal & 0xFFu);
    c->setup_buf[3] = (uint8_t)(wVal >> 8);
    c->setup_buf[4] = (uint8_t)(wIdx & 0xFFu);
    c->setup_buf[5] = (uint8_t)(wIdx >> 8);
    c->setup_buf[6] = (uint8_t)(wLen & 0xFFu);
    c->setup_buf[7] = (uint8_t)(wLen >> 8);

    /* SETUP (DATA0, DP=00) */
    c->tds[0].control = (0xFu << 28) | (2u << 24) | (7u << 21) | (0u << 19) | (1u << 18);
    c->tds[0].cbp = (uint32_t)c->setup_pa;
    c->tds[0].be = (uint32_t)(c->setup_pa + 7u);
    c->tds[0].next_td = (uint32_t)c->dummy_pa;
    if (!ohci_exec_ed_locked(c, true, addr, 0u, mps, 1u, NULL, 1000u, NULL)) return false;

    if (wLen > 0u && data) {
        uint8_t *cur = (uint8_t *)data;
        uint32_t rem = wLen;
        uint8_t tog = 1u;
        uint32_t dp = dir_in ? 2u : 1u;
        while (rem > 0u) {
            uint32_t chunk = (rem > 4096u) ? 4096u : rem;
            if (!dir_in) memcpy(c->bounce, cur, chunk);
            c->tds[0].control = (0xFu << 28) | ((uint32_t)(2u | tog) << 24) | (7u << 21) | (dp << 19) | (1u << 18);
            c->tds[0].cbp = (uint32_t)c->bounce_pa;
            c->tds[0].be = (uint32_t)(c->bounce_pa + chunk - 1u);
            c->tds[0].next_td = (uint32_t)c->dummy_pa;
            if (!ohci_exec_ed_locked(c, true, addr, 0u, mps, 1u, &tog, 2000u, NULL)) return false;
            if (dir_in) memcpy(cur, c->bounce, chunk);
            cur += chunk;
            rem -= chunk;
        }
    }

    uint32_t st_dp = (wLen > 0u && dir_in) ? 1u : 2u;
    c->tds[0].control = (0xFu << 28) | (3u << 24) | (7u << 21) | (st_dp << 19) | (1u << 18);
    c->tds[0].cbp = 0u;
    c->tds[0].be = 0u;
    c->tds[0].next_td = (uint32_t)c->dummy_pa;
    return ohci_exec_ed_locked(c, true, addr, 0u, mps, 1u, NULL, 1000u, NULL);
}

static bool ohci_bulk_xfer_locked(ohci_ctrl_t *c, uint8_t addr, uint8_t ep, uint16_t mps,
                                  bool dir_in, uint32_t bytes, uint64_t buf_pa,
                                  uint8_t *tog, uint32_t timeout_ms, bool *out_stall) {
    if (c->dead || buf_pa == 0ULL || buf_pa >= 0x100000000ULL || bytes > 4096u) return false;
    uint32_t dp = dir_in ? 2u : 1u;
    c->tds[0].control = (0xFu << 28) | (0u << 24) | (7u << 21) | (dp << 19) | (1u << 18);
    c->tds[0].cbp = bytes ? (uint32_t)buf_pa : 0u;
    c->tds[0].be = bytes ? (uint32_t)(buf_pa + bytes - 1u) : 0u;
    c->tds[0].next_td = (uint32_t)c->dummy_pa;
    return ohci_exec_ed_locked(c, false, addr, ep, mps, 1u, tog, timeout_ms, out_stall);
}

static bool ohci_msc_clear_halt_locked(ohci_msc_dev_t *m, uint8_t ep, bool dir_in, uint8_t *tog) {
    uint8_t ep_addr = (uint8_t)((ep & 0x0Fu) | (dir_in ? 0x80u : 0x00u));
    *tog = 0u;
    return ohci_ctrl_xfer_locked(m->ctrl, m->addr, 64u, 0x02u, 1u, 0u, ep_addr, NULL, 0u, false);
}

static void ohci_msc_bot_reset_locked(ohci_msc_dev_t *m) {
    (void)ohci_ctrl_xfer_locked(m->ctrl, m->addr, 64u, 0x21u, 0xFFu, 0u, 0u, NULL, 0u, false);
    (void)ohci_msc_clear_halt_locked(m, m->ep_in, true, &m->tog_in);
    (void)ohci_msc_clear_halt_locked(m, m->ep_out, false, &m->tog_out);
}

static bool ohci_msc_bot_cmd_locked(ohci_msc_dev_t *m, const uint8_t *cdb, uint8_t cdb_len,
                                    uint8_t *buf, uint32_t xfer_len, bool dir_in, uint8_t *out_status) {
    if (!cdb || cdb_len == 0u || cdb_len > 16u) return false;
    ohci_ctrl_t *c = m->ctrl;
    uint32_t tag = ++m->next_tag;
    if (tag == 0u) tag = ++m->next_tag;

    ohci_cbw_t *cbw = (ohci_cbw_t *)c->bounce;
    memset(cbw, 0, sizeof(*cbw));
    cbw->sig = 0x43425355u;
    cbw->tag = tag;
    cbw->xfer_len = xfer_len;
    cbw->flags = dir_in ? 0x80u : 0x00u;
    cbw->cb_len = cdb_len;
    memcpy(cbw->cb, cdb, cdb_len);

    bool stalled = false;
    if (!ohci_bulk_xfer_locked(c, m->addr, m->ep_out, m->mps_out, false, 31u, c->bounce_pa, &m->tog_out, 3000u, &stalled)) {
        if (stalled) ohci_msc_bot_reset_locked(m);
        return false;
    }

    uint32_t rem = xfer_len;
    uint8_t *cur = buf;
    while (rem > 0u && buf) {
        uint32_t chunk = (rem > 4096u) ? 4096u : rem;
        if (!dir_in) memcpy(c->bounce, cur, chunk);
        uint8_t ep = dir_in ? m->ep_in : m->ep_out;
        uint16_t mps = dir_in ? m->mps_in : m->mps_out;
        uint8_t *tog = dir_in ? &m->tog_in : &m->tog_out;
        if (!ohci_bulk_xfer_locked(c, m->addr, ep, mps, dir_in, chunk, c->bounce_pa, tog, 5000u, &stalled)) {
            if (stalled) {
                (void)ohci_msc_clear_halt_locked(m, ep, dir_in, tog);
                break;
            }
            return false;
        }
        if (dir_in) memcpy(cur, c->bounce, chunk);
        cur += chunk;
        rem -= chunk;
    }

    memset(c->bounce, 0, 16u);
    if (!ohci_bulk_xfer_locked(c, m->addr, m->ep_in, m->mps_in, true, 13u, c->bounce_pa, &m->tog_in, 3000u, &stalled)) {
        if (stalled) {
            (void)ohci_msc_clear_halt_locked(m, m->ep_in, true, &m->tog_in);
            memset(c->bounce, 0, 16u);
            if (!ohci_bulk_xfer_locked(c, m->addr, m->ep_in, m->mps_in, true, 13u, c->bounce_pa, &m->tog_in, 3000u, &stalled)) {
                ohci_msc_bot_reset_locked(m);
                return false;
            }
        } else {
            return false;
        }
    }
    const ohci_csw_t *csw = (const ohci_csw_t *)c->bounce;
    if (csw->sig != 0x53425355u || csw->tag != tag) return false;
    if (out_status) *out_status = csw->status;
    return (csw->status == 0u);
}

static bool ohci_msc_rw_native_locked(ohci_msc_dev_t *m, uint64_t lba, uint32_t count,
                                      uint8_t *buf, bool is_write) {
    uint32_t max_blk = 4096u / m->sector_size;
    if (max_blk == 0u) max_blk = 1u;
    uint32_t rem = count;
    uint64_t cur = lba;
    uint8_t *ptr = buf;
    while (rem > 0u) {
        uint32_t chunk = (rem > max_blk) ? max_blk : rem;
        uint8_t cdb[16];
        memset(cdb, 0, sizeof(cdb));
        uint8_t cdb_len = 10u;
        if (cur <= 0xFFFFFFFFULL && chunk <= 0xFFFFu) {
            cdb[0] = is_write ? 0x2Au : 0x28u;
            cdb[2] = (uint8_t)(cur >> 24);
            cdb[3] = (uint8_t)(cur >> 16);
            cdb[4] = (uint8_t)(cur >> 8);
            cdb[5] = (uint8_t)(cur);
            cdb[7] = (uint8_t)(chunk >> 8);
            cdb[8] = (uint8_t)(chunk);
        } else {
            cdb_len = 16u;
            cdb[0] = is_write ? 0x8Au : 0x88u;
            for (int i = 0; i < 8; i++) cdb[2 + i] = (uint8_t)(cur >> (56 - i * 8));
            cdb[10] = (uint8_t)(chunk >> 24);
            cdb[11] = (uint8_t)(chunk >> 16);
            cdb[12] = (uint8_t)(chunk >> 8);
            cdb[13] = (uint8_t)(chunk);
        }
        uint8_t st = 0u;
        if (!ohci_msc_bot_cmd_locked(m, cdb, cdb_len, ptr, chunk * m->sector_size, !is_write, &st)) {
            return false;
        }
        ptr += (size_t)chunk * m->sector_size;
        cur += chunk;
        rem -= chunk;
    }
    return true;
}

static bool ohci_msc_rw(block_device_t *bdev, uint64_t lba, uint64_t count, void *buf, bool is_write) {
    if (!bdev || !bdev->priv_data || !buf || count == 0ULL) return false;
    ohci_msc_dev_t *m = (ohci_msc_dev_t *)bdev->priv_data;
    if (m->sector_size < 512u || (m->sector_size % 512u) != 0u) return false;
    if (count > bdev->total_sectors || lba > bdev->total_sectors - count) return false;

    uint32_t ratio = m->sector_size / 512u;
    uint8_t *ptr = (uint8_t *)buf;
    uint64_t rem = count;
    uint64_t cur = lba;
    bool ok = true;

    spin_lock_nopreempt(&m->ctrl->lock);
    if (ratio == 1u) {
        while (rem > 0ULL) {
            uint32_t chunk = (rem > 65535ULL) ? 65535u : (uint32_t)rem;
            if (!ohci_msc_rw_native_locked(m, cur, chunk, ptr, is_write)) { ok = false; break; }
            ptr += (size_t)chunk * 512u;
            cur += chunk;
            rem -= chunk;
        }
    } else {
        uint8_t *tmp = (uint8_t *)kmalloc(m->sector_size);
        if (!tmp) {
            spin_unlock_nopreempt(&m->ctrl->lock);
            return false;
        }
        while (rem > 0ULL) {
            uint64_t nat = cur / (uint64_t)ratio;
            uint64_t sub = cur % (uint64_t)ratio;
            if (sub == 0ULL && rem >= (uint64_t)ratio) {
                uint32_t nat_req = (rem / ratio > 65535ULL) ? 65535u : (uint32_t)(rem / ratio);
                if (!ohci_msc_rw_native_locked(m, nat, nat_req, ptr, is_write)) { ok = false; break; }
                uint64_t vdone = (uint64_t)nat_req * ratio;
                ptr += (size_t)vdone * 512u;
                cur += vdone;
                rem -= vdone;
            } else {
                uint64_t slices = (uint64_t)ratio - sub;
                if (slices > rem) slices = rem;
                if (!ohci_msc_rw_native_locked(m, nat, 1u, tmp, false)) { ok = false; break; }
                size_t boff = (size_t)sub * 512u;
                size_t blen = (size_t)slices * 512u;
                if (is_write) {
                    memcpy(tmp + boff, ptr, blen);
                    if (!ohci_msc_rw_native_locked(m, nat, 1u, tmp, true)) { ok = false; break; }
                } else {
                    memcpy(ptr, tmp + boff, blen);
                }
                ptr += blen;
                cur += slices;
                rem -= slices;
            }
        }
        kfree(tmp);
    }
    spin_unlock_nopreempt(&m->ctrl->lock);
    return ok;
}

static bool ohci_bdev_read(block_device_t *bdev, uint64_t lba, uint64_t count, void *buf) {
    return ohci_msc_rw(bdev, lba, count, buf, false);
}

static bool ohci_bdev_write(block_device_t *bdev, uint64_t lba, uint64_t count, const void *buf) {
    return ohci_msc_rw(bdev, lba, count, (void *)(uintptr_t)buf, true);
}

static bool ohci_bdev_flush(block_device_t *bdev) {
    if (!bdev || !bdev->priv_data) return false;
    ohci_msc_dev_t *m = (ohci_msc_dev_t *)bdev->priv_data;
    uint8_t cdb[10] = { 0x35u };
    uint8_t st = 0u;
    spin_lock_nopreempt(&m->ctrl->lock);
    bool ok = ohci_msc_bot_cmd_locked(m, cdb, 10u, NULL, 0u, false, &st);
    spin_unlock_nopreempt(&m->ctrl->lock);
    return ok;
}

static const block_device_ops_t s_ohci_msc_ops = {
    .read_sectors = ohci_bdev_read,
    .write_sectors = ohci_bdev_write,
    .flush = ohci_bdev_flush,
    .ioctl = NULL
};

static void ohci_probe_one(const pci_device_t *pdev) {
    if (!pdev || pdev->class_code != 0x0Cu || pdev->subclass != 0x03u || pdev->prog_if != 0x10u) {
        return;
    }
    uint64_t bar0 = pci_get_bar_addr(pdev, 0u);
    if (bar0 == 0ULL || pci_bar_is_io(pdev, 0u)) return;
    pci_enable_bus_mastering(pdev);
    volatile uint8_t *mmio = (volatile uint8_t *)pci_map_bar(bar0, 0x1000u);
    if (!mmio) return;

    /* SMM ownership handoff if IR is set */
    if (ohci_rd32(mmio, OHCI_REG_CTRL) & (1u << 8)) {
        ohci_wr32(mmio, OHCI_REG_CMDSTS, (1u << 3)); /* OCR */
        for (;;) {
            uint32_t ctl = ohci_rd32(mmio, OHCI_REG_CTRL);
            if (ctl == 0xFFFFFFFFu) return;
            if ((ctl & (1u << 8)) == 0u) break;
            __asm__ volatile("pause");
        }
    }

    ohci_ctrl_t *c = (ohci_ctrl_t *)kmalloc(sizeof(ohci_ctrl_t));
    if (!c) return;
    memset(c, 0, sizeof(*c));
    c->mmio = mmio;
    spinlock_init(&c->lock);

    void *meta = memory_page_alloc();
    c->bounce = (uint8_t *)memory_page_alloc();
    if (!meta || !c->bounce) {
        if (meta) memory_page_free(meta);
        if (c->bounce) memory_page_free(c->bounce);
        kfree(c);
        return;
    }
    uint64_t meta_pa = ohci_v2p(meta);
    c->bounce_pa = ohci_v2p(c->bounce);
    if (!meta_pa || !c->bounce_pa || meta_pa >= 0x100000000ULL || c->bounce_pa >= 0x100000000ULL) {
        memory_page_free(meta);
        memory_page_free(c->bounce);
        kfree(c);
        return;
    }
    memset(meta, 0, 4096u);
    c->hcca = (uint8_t *)meta;
    c->hcca_pa = meta_pa;
    c->ed = (ohci_ed_t *)((uint8_t *)meta + 256u);
    c->ed_pa = meta_pa + 256u;
    c->tds = (ohci_td_t *)((uint8_t *)meta + 512u);
    c->tds_pa = meta_pa + 512u;
    c->dummy = (ohci_td_t *)((uint8_t *)meta + 512u + OHCI_MAX_TDS * sizeof(ohci_td_t));
    c->dummy_pa = meta_pa + 512u + OHCI_MAX_TDS * sizeof(ohci_td_t);
    c->setup_buf = (uint8_t *)meta + 2048u;
    c->setup_pa = meta_pa + 2048u;

    /* Preserve FmInterval (if non-zero), reset controller, verify HCR cleared */
    uint32_t saved_fmi = ohci_rd32(mmio, OHCI_REG_FMINTERVAL);
    uint32_t fi_bits = saved_fmi & 0x3FFFu;
    if (fi_bits == 0u) fi_bits = 0x2EDFu;
    uint32_t fsmps = ((fi_bits - 210u) * 6u) / 7u;
    uint32_t fmi = ((saved_fmi & 0x80000000u) ^ 0x80000000u) | (fsmps << 16) | fi_bits;

    ohci_wr32(mmio, OHCI_REG_INTDIS, 0x8000007Fu);
    ohci_wr32(mmio, OHCI_REG_CMDSTS, 1u); /* HCR */
    for (;;) {
        uint32_t cs = ohci_rd32(mmio, OHCI_REG_CMDSTS);
        if (cs == 0xFFFFFFFFu) {
            memory_page_free(meta);
            memory_page_free(c->bounce);
            kfree(c);
            return;
        }
        if ((cs & 1u) == 0u) break;
        __asm__ volatile("pause");
    }
    ohci_wr32(mmio, OHCI_REG_FMINTERVAL, fmi);
    ohci_wr32(mmio, OHCI_REG_PERSTART, (fi_bits * 9u) / 10u);
    ohci_wr32(mmio, OHCI_REG_HCCA, (uint32_t)c->hcca_pa);
    ohci_wr32(mmio, OHCI_REG_CTRL_HEAD, 0u);
    ohci_wr32(mmio, OHCI_REG_BULK_HEAD, 0u);
    ohci_wr32(mmio, OHCI_REG_CTRL, 0x00000080u); /* HCFS = Operational */

    uint32_t rhd = ohci_rd32(mmio, OHCI_REG_RHDESCA);
    uint8_t n_ports = (uint8_t)(rhd & 0xFFu); /* OHCI NDP is 8 bits (spec max 15) */
    if (n_ports > 15u) n_ports = 15u;
    uint32_t potpgt_ms = ((rhd >> 24) & 0xFFu) * 2u;
    if (potpgt_ms < 20u) potpgt_ms = 20u;
    if (!(rhd & (1u << 9))) { /* Not NPS (no power switching) */
        if (rhd & (1u << 8)) { /* PSM: per-port power */
            for (uint8_t p = 0u; p < n_ports; p++) {
                ohci_wr32(mmio, OHCI_REG_RHPORT0 + (uint32_t)p * 4u, (1u << 8));
            }
        } else {
            ohci_wr32(mmio, OHCI_REG_RHSTS, 0x00010000u); /* LPSC: power all ports */
        }
        ohci_delay_ms(potpgt_ms);
    }

    uint8_t next_addr = 1u;
    uint32_t registered_here = 0u;

    spin_lock_nopreempt(&c->lock);
    for (uint8_t p = 0u; p < n_ports && next_addr < 127u && !c->dead; p++) {
        uint32_t poff = OHCI_REG_RHPORT0 + (uint32_t)p * 4u;
        uint32_t ps = ohci_rd32(mmio, poff);
        if ((ps & 1u) == 0u) continue;
        if (ps & (1u << 9)) continue; /* Low-Speed cannot be Mass Storage BOT */

        ohci_wr32(mmio, poff, (1u << 4)); /* PRS: port reset */
        for (;;) {
            uint32_t rps = ohci_rd32(mmio, poff);
            if (rps == 0xFFFFFFFFu || (rps & 1u) == 0u || (rps & (1u << 4)) == 0u) break;
            __asm__ volatile("pause");
        }
        ohci_wr32(mmio, poff, (1u << 20) | (1u << 1)); /* clear PRSC, enable port */
        ohci_delay_ms(10u);
        if ((ohci_rd32(mmio, poff) & 2u) == 0u) continue;

        uint8_t addr = next_addr;
        if (!ohci_ctrl_xfer_locked(c, 0u, 8u, 0x00u, 5u, addr, 0u, NULL, 0u, false)) continue;
        next_addr++; /* Consumed by device even if non-MSC */
        ohci_delay_ms(4u);

        uint8_t dev8[8];
        memset(dev8, 0, sizeof(dev8));
        uint16_t ep0_mps = 64u;
        if (ohci_ctrl_xfer_locked(c, addr, 8u, 0x80u, 6u, 0x0100u, 0u, dev8, 8u, true)) {
            if (dev8[7] == 8u || dev8[7] == 16u || dev8[7] == 32u || dev8[7] == 64u) {
                ep0_mps = dev8[7];
            }
        }

        uint8_t hdr[9];
        if (!ohci_ctrl_xfer_locked(c, addr, ep0_mps, 0x80u, 6u, 0x0200u, 0u, hdr, 9u, true)) continue;
        uint16_t tot = (uint16_t)hdr[2] | ((uint16_t)hdr[3] << 8);
        if (tot < 9u) continue;
        uint8_t *cfg = (uint8_t *)kmalloc(tot);
        if (!cfg) continue;
        if (!ohci_ctrl_xfer_locked(c, addr, ep0_mps, 0x80u, 6u, 0x0200u, 0u, cfg, tot, true)) {
            kfree(cfg);
            continue;
        }
        uint8_t cfg_val = cfg[5] ? cfg[5] : 1u;
        uint8_t ep_in = 0u, ep_out = 0u;
        uint16_t mps_in = 64u, mps_out = 64u;
        uint8_t cls = 0u, sub = 0u, proto = 0u;
        uint16_t off = 0u;
        while (off + 2u <= tot) {
            uint8_t dl = cfg[off], dt = cfg[off + 1u];
            if (dl < 2u || off + dl > tot) break;
            if (dt == 0x04u && dl >= 9u) {
                if (ep_in && ep_out) break;
                cls = cfg[off + 5u]; sub = cfg[off + 6u]; proto = cfg[off + 7u];
                ep_in = 0u; ep_out = 0u;
            } else if (dt == 0x05u && dl >= 7u && cls == 0x08u && sub == 0x06u && proto == 0x50u) {
                if ((cfg[off + 3u] & 3u) == 2u) {
                    uint8_t ea = cfg[off + 2u];
                    uint16_t mps = ((uint16_t)cfg[off + 4u] | ((uint16_t)cfg[off + 5u] << 8)) & 0x07FFu;
                    if (mps == 0u || mps > 64u) mps = 64u;
                    if (ea & 0x80u) { ep_in = ea & 0x0Fu; mps_in = mps; }
                    else { ep_out = ea & 0x0Fu; mps_out = mps; }
                }
            }
            off = (uint16_t)(off + dl);
        }
        kfree(cfg);
        if (!ep_in || !ep_out) continue;
        if (!ohci_ctrl_xfer_locked(c, addr, ep0_mps, 0x00u, 9u, cfg_val, 0u, NULL, 0u, false)) continue;

        ohci_msc_dev_t *m = (ohci_msc_dev_t *)kmalloc(sizeof(ohci_msc_dev_t));
        if (!m) continue;
        memset(m, 0, sizeof(*m));
        m->ctrl = c;
        m->addr = addr;
        m->ep_in = ep_in;
        m->ep_out = ep_out;
        m->mps_in = mps_in;
        m->mps_out = mps_out;

        uint8_t tur[6] = { 0 };
        uint8_t st = 0u;
        for (int tr = 0; tr < 5; tr++) {
            if (ohci_msc_bot_cmd_locked(m, tur, 6u, NULL, 0u, false, &st)) break;
            ohci_delay_ms(20u);
        }
        uint8_t rc10[10] = { 0x25u };
        uint8_t cap[32];
        memset(cap, 0, sizeof(cap));
        if (!ohci_msc_bot_cmd_locked(m, rc10, 10u, cap, 8u, true, &st)) { kfree(m); continue; }
        uint32_t last32 = ((uint32_t)cap[0] << 24) | ((uint32_t)cap[1] << 16) |
                          ((uint32_t)cap[2] << 8) | (uint32_t)cap[3];
        uint32_t blen = ((uint32_t)cap[4] << 24) | ((uint32_t)cap[5] << 16) |
                        ((uint32_t)cap[6] << 8) | (uint32_t)cap[7];
        uint64_t tblk = (uint64_t)last32 + 1ULL;
        if (last32 == 0xFFFFFFFFu) {
            uint8_t rc16[16] = { 0x9Eu, 0x10u, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32u, 0, 0 };
            if (!ohci_msc_bot_cmd_locked(m, rc16, 16u, cap, 32u, true, &st)) { kfree(m); continue; }
            uint64_t l64 = 0ULL;
            for (int i = 0; i < 8; i++) l64 = (l64 << 8) | cap[i];
            blen = ((uint32_t)cap[8] << 24) | ((uint32_t)cap[9] << 16) |
                   ((uint32_t)cap[10] << 8) | (uint32_t)cap[11];
            tblk = l64 + 1ULL;
        }
        if (blen < 512u || blen > 4096u || (blen % 512u) != 0u || (blen & (blen - 1u)) != 0u) { kfree(m); continue; }
        uint32_t ratio = blen / 512u;
        if (tblk == 0ULL || tblk > UINT64_MAX / ratio) { kfree(m); continue; }
        m->sector_size = blen;
        m->total_sectors = tblk;

        char *name = (char *)kmalloc(16u);
        if (name) snprintf(name, 16u, "ohci%u", s_ohci_msc_count);
        block_device_t bdev;
        memset(&bdev, 0, sizeof(bdev));
        bdev.name = name ? name : "ohci0";
        bdev.total_sectors = tblk * (uint64_t)ratio;
        bdev.sector_size = 512u;
        bdev.ops = &s_ohci_msc_ops;
        bdev.priv_data = m;
        if (block_dev_register(&bdev) == 0) {
            s_ohci_msc_count++;
            registered_here++;
            serial_printf("[usb_ohci] Registered '%s' (%llu logical 512B sectors, native %uB)\n",
                          bdev.name, (unsigned long long)bdev.total_sectors, blen);
        } else {
            kfree(m);
        }
        if (name) kfree(name);
    }
    spin_unlock_nopreempt(&c->lock);
    if (registered_here == 0u && !c->dead) {
        memory_page_free(meta);
        memory_page_free(c->bounce);
        kfree(c);
    }
}

void usb_ohci_init(void) {
    s_ohci_msc_count = 0u;
    if (pci_get_count() == 0u) pci_scan_all(NULL, NULL);
    uint32_t cnt = pci_get_count();
    for (uint32_t i = 0u; i < cnt; i++) {
        ohci_probe_one(pci_get_device(i));
    }
    if (s_ohci_msc_count > 0u) {
        printf("[usb_ohci] Active: %u storage device(s)\n", s_ohci_msc_count);
    }
}

uint32_t usb_ohci_get_msc_count(void) { return s_ohci_msc_count; }
