#include <driver/usb/usb_uhci.h>
#include <driver/pci.h>
#include <driver/storage/block_dev.h>
#include <kernel/smp.h>
#include <memory/address_space.h>
#include <memory/memory_map.h>
#include <memory/kmalloc.h>
#include <system/timer.h>
#include <ioport.h>
#include <stdio.h>
#include <string.h>

#define UHCI_REG_USBCMD    0x00u
#define UHCI_REG_USBSTS    0x02u
#define UHCI_REG_USBINTR   0x04u
#define UHCI_REG_FRNUM     0x06u
#define UHCI_REG_FLBASEADD 0x08u
#define UHCI_REG_SOFMOD    0x0Cu
#define UHCI_REG_PORTSC1   0x10u

#define UHCI_PID_SETUP     0x2Du
#define UHCI_PID_IN        0x69u
#define UHCI_PID_OUT       0xE1u

#define UHCI_TD_ACTIVE     (1u << 23)
#define UHCI_TD_ERR_MASK   0x00760000u /* Stalled|DataBuf|Babble|CRCTimeout|Bitstuff */
#define UHCI_MAX_TDS       128u

typedef struct __attribute__((packed, aligned(16))) {
    volatile uint32_t link;
    volatile uint32_t status;
    volatile uint32_t token;
    volatile uint32_t buf;
    uint32_t pad[4];
} uhci_td_t;

typedef struct __attribute__((packed, aligned(16))) {
    volatile uint32_t head_link;
    volatile uint32_t elem_link;
    uint32_t pad[2];
} uhci_qh_t;

typedef struct __attribute__((packed)) {
    uint32_t sig;
    uint32_t tag;
    uint32_t xfer_len;
    uint8_t  flags;
    uint8_t  lun;
    uint8_t  cb_len;
    uint8_t  cb[16];
} uhci_cbw_t;

typedef struct __attribute__((packed)) {
    uint32_t sig;
    uint32_t tag;
    uint32_t residue;
    uint8_t  status;
} uhci_csw_t;

typedef struct {
    uint16_t   io;
    bool       dead;
    uint32_t  *fl;
    uint64_t   fl_pa;
    uhci_qh_t *qh;
    uint64_t   qh_pa;
    uhci_td_t *tds;
    uint64_t   tds_pa;
    uint8_t   *setup_buf;
    uint64_t   setup_pa;
    uint8_t   *bounce;
    uint64_t   bounce_pa;
    spinlock_t lock;
} uhci_ctrl_t;

typedef struct {
    uhci_ctrl_t *ctrl;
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
} uhci_msc_dev_t;

static uint32_t s_uhci_msc_count = 0u;

static inline uint64_t uhci_v2p(const void *p) {
    if (!p) return 0ULL;
    ipo_paddr_t pa = address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)p, false);
    return (uint64_t)pa;
}

static void uhci_delay_ms(uint32_t ms) {
    uint32_t t0 = timer_millis();
    while (timer_elapsed_ms(t0) < ms) __asm__ volatile("pause");
}

static inline uint32_t uhci_token(uint8_t pid, uint8_t addr, uint8_t ep, uint8_t tog, uint32_t len) {
    uint32_t maxlen = (len == 0u) ? 0x7FFu : (len - 1u);
    return (maxlen << 21) | ((uint32_t)(tog & 1u) << 19) |
           ((uint32_t)(ep & 0x0Fu) << 15) | ((uint32_t)(addr & 0x7Fu) << 8) | pid;
}

static bool uhci_run_tds_locked(uhci_ctrl_t *c, uint32_t n_tds, uint32_t timeout_ms, bool *out_stall) {
    (void)timeout_ms;
    if (out_stall) *out_stall = false;
    if (c->dead || n_tds == 0u || n_tds > UHCI_MAX_TDS) return false;
    c->qh->head_link = 1u;
    c->qh->elem_link = (uint32_t)c->tds_pa;

    outw((uint16_t)(c->io + UHCI_REG_USBSTS), 0x003Fu);
    outw((uint16_t)(c->io + UHCI_REG_FRNUM), 0u);
    outl((uint16_t)(c->io + UHCI_REG_FLBASEADD), (uint32_t)c->fl_pa);
    __asm__ volatile("mfence" ::: "memory");
    outw((uint16_t)(c->io + UHCI_REG_USBCMD), 0x00C1u); /* RS | CF | MAXP */

    bool ok = true;
    for (;;) {
        bool all_done = true;
        for (uint32_t i = 0u; i < n_tds; i++) {
            uint32_t st = c->tds[i].status;
            if (st & UHCI_TD_ACTIVE) {
                if (st & UHCI_TD_ERR_MASK) {
                    if (st & (1u << 22)) { if (out_stall) *out_stall = true; }
                    ok = false; all_done = true; break;
                }
                all_done = false;
                break;
            }
            if (st & UHCI_TD_ERR_MASK) {
                if (st & (1u << 22)) { if (out_stall) *out_stall = true; }
                ok = false;
                all_done = true;
                break;
            }
        }
        if (all_done) break;
        uint16_t usts = inw((uint16_t)(c->io + UHCI_REG_USBSTS));
        if (usts == 0xFFFFu || (usts & 0x0018u) != 0u) { /* HostSystemError | HCProcessError | unplug */
            ok = false;
            c->dead = true;
            break;
        }
        __asm__ volatile("pause");
    }

    outw((uint16_t)(c->io + UHCI_REG_USBCMD), 0x0000u);
    for (;;) {
        uint16_t usts = inw((uint16_t)(c->io + UHCI_REG_USBSTS));
        if (usts & 0x0020u) break; /* HCHalted */
        if (usts == 0xFFFFu || (usts & 0x0018u) != 0u) {
            c->dead = true;
            break;
        }
        __asm__ volatile("pause");
    }
    return ok;
}

static bool uhci_bulk_xfer_locked(uhci_ctrl_t *c, uint8_t addr, uint8_t ep, uint16_t mps,
                                  uint8_t pid, uint32_t bytes, uint64_t buf_pa,
                                  uint8_t *tog, uint32_t timeout_ms, bool *out_stall) {
    if (out_stall) *out_stall = false;
    if (c->dead || buf_pa == 0ULL || buf_pa >= 0x100000000ULL) return false;
    if (mps == 0u) mps = 64u;
    uint32_t off = 0u;
    uint8_t t = tog ? *tog : 0u;

    /* Batch arbitrary sizes (including mps=8/16/32 over 4 KiB) in <= UHCI_MAX_TDS chunks */
    do {
        uint32_t n = 0u;
        uint32_t batch_start = off;
        do {
            uint32_t part = bytes - off;
            if (part > mps) part = mps;
            uhci_td_t *td = &c->tds[n];
            td->link = (uint32_t)(c->tds_pa + (uint64_t)(n + 1u) * sizeof(uhci_td_t)) | 0x04u;
            td->status = (3u << 27) | UHCI_TD_ACTIVE;
            td->token = uhci_token(pid, addr, ep, t, part);
            td->buf = (uint32_t)(buf_pa + off);
            t ^= 1u;
            off += part;
            n++;
        } while (off < bytes && n < UHCI_MAX_TDS);

        c->tds[n - 1u].link = 1u;
        if (!uhci_run_tds_locked(c, n, timeout_ms, out_stall)) {
            return false;
        }
        /* Stop early on short IN packet */
        if (pid == UHCI_PID_IN && bytes > batch_start) {
            bool short_pkt = false;
            for (uint32_t i = 0u; i < n; i++) {
                uint32_t act = (c->tds[i].status + 1u) & 0x7FFu;
                uint32_t max_len = ((c->tds[i].token >> 21) + 1u) & 0x7FFu;
                if (act < max_len) { short_pkt = true; break; }
            }
            if (short_pkt) break;
        }
    } while (off < bytes);

    if (tog) *tog = t;
    return true;
}

static bool uhci_ctrl_xfer_locked(uhci_ctrl_t *c, uint8_t addr, bool low_speed, uint16_t ep0_mps,
                                  uint8_t bmReq, uint8_t bReq, uint16_t wVal,
                                  uint16_t wIdx, void *data, uint16_t wLen, bool dir_in) {
    if (c->dead) return false;
    uint16_t mps = low_speed ? 8u : (ep0_mps ? ep0_mps : 8u);
    uint32_t ls_bit = low_speed ? (1u << 26) : 0u;

    c->setup_buf[0] = bmReq;
    c->setup_buf[1] = bReq;
    c->setup_buf[2] = (uint8_t)(wVal & 0xFFu);
    c->setup_buf[3] = (uint8_t)(wVal >> 8);
    c->setup_buf[4] = (uint8_t)(wIdx & 0xFFu);
    c->setup_buf[5] = (uint8_t)(wIdx >> 8);
    c->setup_buf[6] = (uint8_t)(wLen & 0xFFu);
    c->setup_buf[7] = (uint8_t)(wLen >> 8);

    /* SETUP stage */
    c->tds[0].link = 1u;
    c->tds[0].status = (3u << 27) | ls_bit | UHCI_TD_ACTIVE;
    c->tds[0].token = uhci_token(UHCI_PID_SETUP, addr, 0u, 0u, 8u);
    c->tds[0].buf = (uint32_t)c->setup_pa;
    if (!uhci_run_tds_locked(c, 1u, 1000u, NULL)) return false;

    /* DATA stage (batched across 4 KiB bounce so arbitrary wLen and mps=8 both work) */
    if (wLen > 0u && data) {
        uint8_t *cur = (uint8_t *)data;
        uint32_t rem = wLen;
        uint8_t t = 1u;
        uint8_t pid = dir_in ? UHCI_PID_IN : UHCI_PID_OUT;
        while (rem > 0u) {
            uint32_t chunk = (rem > 4096u) ? 4096u : rem;
            if (!dir_in) memcpy(c->bounce, cur, chunk);
            uint32_t off = 0u;
            bool short_pkt = false;
            while (off < chunk) {
                uint32_t n = 0u;
                while (off < chunk && n < UHCI_MAX_TDS) {
                    uint32_t part = chunk - off;
                    if (part > mps) part = mps;
                    c->tds[n].link = (uint32_t)(c->tds_pa + (uint64_t)(n + 1u) * sizeof(uhci_td_t)) | 0x04u;
                    c->tds[n].status = (3u << 27) | ls_bit | UHCI_TD_ACTIVE;
                    c->tds[n].token = uhci_token(pid, addr, 0u, t, part);
                    c->tds[n].buf = (uint32_t)(c->bounce_pa + off);
                    t ^= 1u;
                    off += part;
                    n++;
                }
                c->tds[n - 1u].link = 1u;
                if (!uhci_run_tds_locked(c, n, 2000u, NULL)) return false;
                if (dir_in) {
                    for (uint32_t i = 0u; i < n; i++) {
                        uint32_t act = (c->tds[i].status + 1u) & 0x7FFu;
                        uint32_t max_len = ((c->tds[i].token >> 21) + 1u) & 0x7FFu;
                        if (act < max_len) { short_pkt = true; break; }
                    }
                    if (short_pkt) break;
                }
            }
            if (dir_in) memcpy(cur, c->bounce, chunk);
            if (short_pkt) break;
            cur += chunk;
            rem -= chunk;
        }
    }

    /* STATUS stage */
    c->tds[0].link = 1u;
    c->tds[0].status = (3u << 27) | ls_bit | UHCI_TD_ACTIVE;
    c->tds[0].token = uhci_token((wLen > 0u && dir_in) ? UHCI_PID_OUT : UHCI_PID_IN, addr, 0u, 1u, 0u);
    c->tds[0].buf = 0u;
    return uhci_run_tds_locked(c, 1u, 1000u, NULL);
}

static bool uhci_msc_clear_halt_locked(uhci_msc_dev_t *m, uint8_t ep, bool dir_in, uint8_t *tog) {
    uint8_t ep_addr = (uint8_t)((ep & 0x0Fu) | (dir_in ? 0x80u : 0x00u));
    *tog = 0u;
    return uhci_ctrl_xfer_locked(m->ctrl, m->addr, false, 64u, 0x02u, 1u, 0u, ep_addr, NULL, 0u, false);
}

static void uhci_msc_bot_reset_locked(uhci_msc_dev_t *m) {
    (void)uhci_ctrl_xfer_locked(m->ctrl, m->addr, false, 64u, 0x21u, 0xFFu, 0u, 0u, NULL, 0u, false);
    (void)uhci_msc_clear_halt_locked(m, m->ep_in, true, &m->tog_in);
    (void)uhci_msc_clear_halt_locked(m, m->ep_out, false, &m->tog_out);
}

static bool uhci_msc_bot_cmd_locked(uhci_msc_dev_t *m, const uint8_t *cdb, uint8_t cdb_len,
                                    uint8_t *buf, uint32_t xfer_len, bool dir_in, uint8_t *out_status) {
    if (!cdb || cdb_len == 0u || cdb_len > 16u) return false;
    uhci_ctrl_t *c = m->ctrl;
    uint32_t tag = ++m->next_tag;
    if (tag == 0u) tag = ++m->next_tag;

    uhci_cbw_t *cbw = (uhci_cbw_t *)c->bounce;
    memset(cbw, 0, sizeof(*cbw));
    cbw->sig = 0x43425355u;
    cbw->tag = tag;
    cbw->xfer_len = xfer_len;
    cbw->flags = dir_in ? 0x80u : 0x00u;
    cbw->cb_len = cdb_len;
    memcpy(cbw->cb, cdb, cdb_len);

    bool stalled = false;
    if (!uhci_bulk_xfer_locked(c, m->addr, m->ep_out, m->mps_out, UHCI_PID_OUT, 31u, c->bounce_pa, &m->tog_out, 3000u, &stalled)) {
        if (stalled) uhci_msc_bot_reset_locked(m);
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
        if (!uhci_bulk_xfer_locked(c, m->addr, ep, mps, dir_in ? UHCI_PID_IN : UHCI_PID_OUT,
                                   chunk, c->bounce_pa, tog, 5000u, &stalled)) {
            if (stalled) {
                (void)uhci_msc_clear_halt_locked(m, ep, dir_in, tog);
                break;
            }
            return false;
        }
        if (dir_in) memcpy(cur, c->bounce, chunk);
        cur += chunk;
        rem -= chunk;
    }

    memset(c->bounce, 0, 16u);
    if (!uhci_bulk_xfer_locked(c, m->addr, m->ep_in, m->mps_in, UHCI_PID_IN, 13u, c->bounce_pa, &m->tog_in, 3000u, &stalled)) {
        if (stalled) {
            (void)uhci_msc_clear_halt_locked(m, m->ep_in, true, &m->tog_in);
            memset(c->bounce, 0, 16u);
            if (!uhci_bulk_xfer_locked(c, m->addr, m->ep_in, m->mps_in, UHCI_PID_IN, 13u, c->bounce_pa, &m->tog_in, 3000u, &stalled)) {
                uhci_msc_bot_reset_locked(m);
                return false;
            }
        } else {
            return false;
        }
    }
    const uhci_csw_t *csw = (const uhci_csw_t *)c->bounce;
    if (csw->sig != 0x53425355u || csw->tag != tag) return false;
    if (out_status) *out_status = csw->status;
    return (csw->status == 0u);
}

static bool uhci_msc_rw_native_locked(uhci_msc_dev_t *m, uint64_t lba, uint32_t count,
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
        if (!uhci_msc_bot_cmd_locked(m, cdb, cdb_len, ptr, chunk * m->sector_size, !is_write, &st)) {
            return false;
        }
        ptr += (size_t)chunk * m->sector_size;
        cur += chunk;
        rem -= chunk;
    }
    return true;
}

static bool uhci_msc_rw(block_device_t *bdev, uint64_t lba, uint64_t count, void *buf, bool is_write) {
    if (!bdev || !bdev->priv_data || !buf || count == 0ULL) return false;
    uhci_msc_dev_t *m = (uhci_msc_dev_t *)bdev->priv_data;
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
            if (!uhci_msc_rw_native_locked(m, cur, chunk, ptr, is_write)) { ok = false; break; }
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
                if (!uhci_msc_rw_native_locked(m, nat, nat_req, ptr, is_write)) { ok = false; break; }
                uint64_t vdone = (uint64_t)nat_req * ratio;
                ptr += (size_t)vdone * 512u;
                cur += vdone;
                rem -= vdone;
            } else {
                uint64_t slices = (uint64_t)ratio - sub;
                if (slices > rem) slices = rem;
                if (!uhci_msc_rw_native_locked(m, nat, 1u, tmp, false)) { ok = false; break; }
                size_t boff = (size_t)sub * 512u;
                size_t blen = (size_t)slices * 512u;
                if (is_write) {
                    memcpy(tmp + boff, ptr, blen);
                    if (!uhci_msc_rw_native_locked(m, nat, 1u, tmp, true)) { ok = false; break; }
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

static bool uhci_bdev_read(block_device_t *bdev, uint64_t lba, uint64_t count, void *buf) {
    return uhci_msc_rw(bdev, lba, count, buf, false);
}

static bool uhci_bdev_write(block_device_t *bdev, uint64_t lba, uint64_t count, const void *buf) {
    return uhci_msc_rw(bdev, lba, count, (void *)(uintptr_t)buf, true);
}

static bool uhci_bdev_flush(block_device_t *bdev) {
    if (!bdev || !bdev->priv_data) return false;
    uhci_msc_dev_t *m = (uhci_msc_dev_t *)bdev->priv_data;
    uint8_t cdb[10] = { 0x35u };
    uint8_t st = 0u;
    spin_lock_nopreempt(&m->ctrl->lock);
    bool ok = uhci_msc_bot_cmd_locked(m, cdb, 10u, NULL, 0u, false, &st);
    spin_unlock_nopreempt(&m->ctrl->lock);
    return ok;
}

static const block_device_ops_t s_uhci_msc_ops = {
    .read_sectors = uhci_bdev_read,
    .write_sectors = uhci_bdev_write,
    .flush = uhci_bdev_flush,
    .ioctl = NULL
};

static void uhci_probe_one(const pci_device_t *pdev) {
    if (!pdev || pdev->class_code != 0x0Cu || pdev->subclass != 0x03u || pdev->prog_if != 0x00u) {
        return;
    }
    if (!pci_bar_is_io(pdev, 4u)) return;
    uint16_t io = (uint16_t)(pci_get_bar_addr(pdev, 4u) & 0xFFE0u);
    if (io == 0u) return;

    pci_enable_bus_mastering(pdev);
    /* Disable legacy PS/2 SMI emulation in Intel/VIA UHCI LEGSUP (0xC0) and clear status bits */
    if (pdev->vendor_id == 0x8086u || pdev->vendor_id == 0x1106u) {
        pci_write_word(pdev->bus, pdev->slot, pdev->func, 0xC0u, 0x8F00u);
    }

    /* Global reset + Host Controller reset */
    outw((uint16_t)(io + UHCI_REG_USBCMD), 0x0004u);
    uhci_delay_ms(20u);
    outw((uint16_t)(io + UHCI_REG_USBCMD), 0x0002u);
    for (;;) {
        uint16_t cmd = inw((uint16_t)(io + UHCI_REG_USBCMD));
        if (cmd == 0xFFFFu) return;
        if ((cmd & 0x0002u) == 0u) break;
        __asm__ volatile("pause");
    }
    outw((uint16_t)(io + UHCI_REG_USBINTR), 0u);
    outw((uint16_t)(io + UHCI_REG_USBSTS), 0x003Fu);
    outb((uint16_t)(io + UHCI_REG_SOFMOD), 0x40u);

    uhci_ctrl_t *c = (uhci_ctrl_t *)kmalloc(sizeof(uhci_ctrl_t));
    if (!c) return;
    memset(c, 0, sizeof(*c));
    c->io = io;
    spinlock_init(&c->lock);

    c->fl = (uint32_t *)memory_page_alloc();
    c->tds = (uhci_td_t *)memory_page_alloc();
    void *meta = memory_page_alloc();
    c->bounce = (uint8_t *)memory_page_alloc();
    if (!c->fl || !c->tds || !meta || !c->bounce) {
        if (c->fl) memory_page_free(c->fl);
        if (c->tds) memory_page_free(c->tds);
        if (meta) memory_page_free(meta);
        if (c->bounce) memory_page_free(c->bounce);
        kfree(c);
        return;
    }
    c->fl_pa = uhci_v2p(c->fl);
    c->tds_pa = uhci_v2p(c->tds);
    uint64_t meta_pa = uhci_v2p(meta);
    c->bounce_pa = uhci_v2p(c->bounce);
    if (!c->fl_pa || !c->tds_pa || !meta_pa || !c->bounce_pa ||
        c->fl_pa >= 0x100000000ULL || c->tds_pa >= 0x100000000ULL ||
        meta_pa >= 0x100000000ULL || c->bounce_pa >= 0x100000000ULL) {
        memory_page_free(c->fl);
        memory_page_free(c->tds);
        memory_page_free(meta);
        memory_page_free(c->bounce);
        kfree(c);
        return;
    }
    c->qh = (uhci_qh_t *)meta;
    c->qh_pa = meta_pa;
    c->setup_buf = (uint8_t *)meta + 64u;
    c->setup_pa = meta_pa + 64u;
    for (uint32_t i = 0u; i < 1024u; i++) {
        c->fl[i] = (uint32_t)c->qh_pa | 0x02u; /* QH pointer */
    }

    uint64_t io_sz = pci_get_bar_size(pdev, 4u);
    if (io_sz < 0x14ULL) io_sz = 0x14ULL;
    uint8_t max_ports = (uint8_t)((io_sz - UHCI_REG_PORTSC1) / 2ULL);
    if (max_ports > 7u) max_ports = 7u;

    uint8_t next_addr = 1u;
    uint32_t registered_here = 0u;
    spin_lock_nopreempt(&c->lock);
    for (uint8_t p = 0u; p < max_ports && next_addr < 127u && !c->dead; p++) {
        uint16_t port = (uint16_t)(io + UHCI_REG_PORTSC1 + p * 2u);
        uint16_t ps = inw(port);
        if (ps == 0xFFFFu || (ps & 0x0080u) == 0u) break; /* Bit 7 always 1 on implemented UHCI ports */
        if ((ps & 0x0001u) == 0u) continue;
        if (ps & 0x0100u) continue; /* Low-Speed cannot be Mass Storage BOT */

        outw(port, (uint16_t)((ps & ~0x000Eu) | 0x0200u)); /* PR=1, preserve non-W1C */
        uhci_delay_ms(50u);
        ps = inw(port);
        outw(port, (uint16_t)(ps & ~0x020Au)); /* PR=0 */
        uhci_delay_ms(2u);
        ps = inw(port);
        outw(port, (uint16_t)((ps & ~0x000Au) | 0x000Eu)); /* PE=1 | clear CSC/PEC */
        bool enabled = false;
        for (int tr = 0; tr < 20; tr++) {
            ps = inw(port);
            if (ps & 0x0004u) { enabled = true; break; }
            outw(port, (uint16_t)((ps & ~0x000Au) | 0x0004u));
            uhci_delay_ms(2u);
        }
        if (!enabled) continue;

        uint8_t addr = next_addr;
        if (!uhci_ctrl_xfer_locked(c, 0u, false, 8u, 0x00u, 5u, addr, 0u, NULL, 0u, false)) continue;
        next_addr++; /* Consumed by device even if non-MSC */
        uhci_delay_ms(4u);

        uint8_t dev8[8];
        memset(dev8, 0, sizeof(dev8));
        uint16_t ep0_mps = 64u;
        if (uhci_ctrl_xfer_locked(c, addr, false, 8u, 0x80u, 6u, 0x0100u, 0u, dev8, 8u, true)) {
            if (dev8[7] == 8u || dev8[7] == 16u || dev8[7] == 32u || dev8[7] == 64u) {
                ep0_mps = dev8[7];
            }
        }

        uint8_t hdr[9];
        if (!uhci_ctrl_xfer_locked(c, addr, false, ep0_mps, 0x80u, 6u, 0x0200u, 0u, hdr, 9u, true)) continue;
        uint16_t tot = (uint16_t)hdr[2] | ((uint16_t)hdr[3] << 8);
        if (tot < 9u) continue;
        uint8_t *cfg = (uint8_t *)kmalloc(tot);
        if (!cfg) continue;
        if (!uhci_ctrl_xfer_locked(c, addr, false, ep0_mps, 0x80u, 6u, 0x0200u, 0u, cfg, tot, true)) {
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
        if (!uhci_ctrl_xfer_locked(c, addr, false, ep0_mps, 0x00u, 9u, cfg_val, 0u, NULL, 0u, false)) continue;

        uhci_msc_dev_t *m = (uhci_msc_dev_t *)kmalloc(sizeof(uhci_msc_dev_t));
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
            if (uhci_msc_bot_cmd_locked(m, tur, 6u, NULL, 0u, false, &st)) break;
            uhci_delay_ms(20u);
        }
        uint8_t rc10[10] = { 0x25u };
        uint8_t cap[32];
        memset(cap, 0, sizeof(cap));
        if (!uhci_msc_bot_cmd_locked(m, rc10, 10u, cap, 8u, true, &st)) { kfree(m); continue; }
        uint32_t last32 = ((uint32_t)cap[0] << 24) | ((uint32_t)cap[1] << 16) |
                          ((uint32_t)cap[2] << 8) | (uint32_t)cap[3];
        uint32_t blen = ((uint32_t)cap[4] << 24) | ((uint32_t)cap[5] << 16) |
                        ((uint32_t)cap[6] << 8) | (uint32_t)cap[7];
        uint64_t tblk = (uint64_t)last32 + 1ULL;
        if (last32 == 0xFFFFFFFFu) {
            uint8_t rc16[16] = { 0x9Eu, 0x10u, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32u, 0, 0 };
            if (!uhci_msc_bot_cmd_locked(m, rc16, 16u, cap, 32u, true, &st)) { kfree(m); continue; }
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
        if (name) snprintf(name, 16u, "uhci%u", s_uhci_msc_count);
        block_device_t bdev;
        memset(&bdev, 0, sizeof(bdev));
        bdev.name = name ? name : "uhci0";
        bdev.total_sectors = tblk * (uint64_t)ratio;
        bdev.sector_size = 512u;
        bdev.ops = &s_uhci_msc_ops;
        bdev.priv_data = m;
        if (block_dev_register(&bdev) == 0) {
            s_uhci_msc_count++;
            registered_here++;
            serial_printf("[usb_uhci] Registered '%s' (%llu logical 512B sectors, native %uB)\n",
                          bdev.name, (unsigned long long)bdev.total_sectors, blen);
        } else {
            kfree(m);
        }
        if (name) kfree(name);
    }
    spin_unlock_nopreempt(&c->lock);
    if (registered_here == 0u && !c->dead) {
        memory_page_free(c->fl);
        memory_page_free(c->tds);
        memory_page_free(meta);
        memory_page_free(c->bounce);
        kfree(c);
    }
}

void usb_uhci_init(void) {
    s_uhci_msc_count = 0u;
    if (pci_get_count() == 0u) pci_scan_all(NULL, NULL);
    uint32_t cnt = pci_get_count();
    for (uint32_t i = 0u; i < cnt; i++) {
        uhci_probe_one(pci_get_device(i));
    }
    if (s_uhci_msc_count > 0u) {
        printf("[usb_uhci] Active: %u storage device(s)\n", s_uhci_msc_count);
    }
}

uint32_t usb_uhci_get_msc_count(void) { return s_uhci_msc_count; }
