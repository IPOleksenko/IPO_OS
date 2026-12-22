#include <driver/usb/usb_ehci.h>
#include <driver/pci.h>
#include <driver/storage/block_dev.h>
#include <kernel/smp.h>
#include <memory/address_space.h>
#include <memory/memory_map.h>
#include <memory/kmalloc.h>
#include <system/timer.h>
#include <stdio.h>
#include <string.h>

typedef struct __attribute__((packed)) {
    uint32_t next_qtd;
    uint32_t alt_next_qtd;
    uint32_t token;
    uint32_t buf[5];
} ehci_qtd_t;

typedef struct __attribute__((packed)) {
    uint32_t horiz_link;
    uint32_t ep_char;
    uint32_t ep_caps;
    uint32_t curr_qtd;
    uint32_t next_qtd;
    uint32_t alt_next_qtd;
    uint32_t token;
    uint32_t buf[5];
} ehci_qh_t;

typedef struct __attribute__((packed)) {
    uint32_t sig;
    uint32_t tag;
    uint32_t xfer_len;
    uint8_t  flags;
    uint8_t  lun;
    uint8_t  cb_len;
    uint8_t  cb[16];
} ehci_cbw_t;

typedef struct __attribute__((packed)) {
    uint32_t sig;
    uint32_t tag;
    uint32_t residue;
    uint8_t  status;
} ehci_csw_t;

#define EHCI_BOUNCE_PAGES 5u /* Full single-qTD hardware limit: 5 buffer pointers = 20 KiB */
#define EHCI_BOUNCE_BYTES (EHCI_BOUNCE_PAGES * 4096u)

typedef struct {
    volatile uint8_t *op;
    bool        dead;
    ehci_qh_t  *qh;
    uint64_t    qh_pa;
    ehci_qtd_t *qtd;
    uint64_t    qtd_pa;
    uint8_t    *setup_buf;
    uint64_t    setup_pa;
    uint8_t    *bounce[EHCI_BOUNCE_PAGES];
    uint64_t    bounce_pa[EHCI_BOUNCE_PAGES];
    spinlock_t  lock;
} ehci_ctrl_t;

typedef struct {
    ehci_ctrl_t *ctrl;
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
} ehci_msc_dev_t;

static uint32_t s_ehci_msc_count = 0u;

static inline uint64_t ehci_v2p(const void *p) {
    if (!p) return 0ULL;
    ipo_paddr_t pa = address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)p, false);
    return (uint64_t)pa;
}

static inline uint32_t ehci_rd32(volatile uint8_t *base, uint32_t off) {
    return *(volatile uint32_t *)(base + off);
}

static inline void ehci_wr32(volatile uint8_t *base, uint32_t off, uint32_t val) {
    *(volatile uint32_t *)(base + off) = val;
}

static void ehci_delay_ms(uint32_t ms) {
    uint32_t t0 = timer_millis();
    while (timer_elapsed_ms(t0) < ms) __asm__ volatile("pause");
}

static bool ehci_exec_qtd_pages_locked(ehci_ctrl_t *c, uint8_t addr, uint8_t ep, uint16_t mps,
                                       uint8_t pid, uint32_t bytes, const uint64_t *page_pas,
                                       uint32_t npages, uint8_t *toggle, uint32_t timeout_ms,
                                       bool *out_stall) {
    if (out_stall) *out_stall = false;
    if (c->dead || npages == 0u || npages > 5u) return false;
    for (uint32_t i = 0u; i < npages; i++) {
        if (page_pas[i] == 0ULL || page_pas[i] >= 0x100000000ULL) return false;
        if (i > 0u && (page_pas[i] & 0xFFFu) != 0ULL) return false;
    }
    memset(c->qtd, 0, sizeof(*c->qtd));
    c->qtd->next_qtd = 1u;
    c->qtd->alt_next_qtd = 1u;
    uint32_t dt = (toggle && *toggle) ? (1u << 31) : 0u;
    c->qtd->token = dt | (bytes << 16) | (3u << 10) | ((uint32_t)pid << 8) | 0x80u;
    c->qtd->buf[0] = (uint32_t)page_pas[0];
    uint32_t base_page = (uint32_t)page_pas[0] & 0xFFFFF000u;
    for (uint32_t i = 1u; i < 5u; i++) {
        c->qtd->buf[i] = (i < npages) ? (uint32_t)page_pas[i] : (base_page + i * 4096u);
    }

    memset(c->qh, 0, sizeof(*c->qh));
    c->qh->horiz_link = (uint32_t)c->qh_pa | 0x02u;
    /* H=1 (bit 15, head of reclamation list), DTC=1 (bit 14, toggle from qTD), EPS=HS (bits 13:12 = 2) */
    c->qh->ep_char = ((uint32_t)mps << 16) | 0x0000E000u | ((uint32_t)ep << 8) | (uint32_t)addr;
    c->qh->ep_caps = (1u << 30);
    c->qh->next_qtd = (uint32_t)c->qtd_pa;
    c->qh->alt_next_qtd = 1u;

    __asm__ volatile("mfence" ::: "memory");
    ehci_wr32(c->op, 0x18u, (uint32_t)c->qh_pa);
    ehci_wr32(c->op, 0x00u, ehci_rd32(c->op, 0x00u) | 0x20u);

    (void)timeout_ms;
    bool ok = false;
    bool finished = false;
    for (;;) {
        uint32_t tok = c->qtd->token;
        if ((tok & 0x80u) == 0u) {
            finished = true;
            if (tok & 0x40u) {
                if (out_stall) *out_stall = true;
            }
            ok = (tok & 0x78u) == 0u;
            break;
        }
        uint32_t usts = ehci_rd32(c->op, 0x04u);
        if (usts == 0xFFFFFFFFu || (usts & 0x10u) != 0u) { /* Host System Error or unplug */
            c->dead = true;
            break;
        }
        __asm__ volatile("pause");
    }

    ehci_wr32(c->op, 0x00u, ehci_rd32(c->op, 0x00u) & ~0x20u);
    for (;;) {
        uint32_t usts = ehci_rd32(c->op, 0x04u);
        if ((usts & 0x8000u) == 0u) break; /* Async Schedule Status cleared */
        if (usts == 0xFFFFFFFFu || (usts & 0x10u) != 0u) {
            c->dead = true;
            break;
        }
        __asm__ volatile("pause");
    }
    if (!finished && (ehci_rd32(c->op, 0x04u) & 0x8000u)) {
        /* Async schedule refused to halt: quarantine controller so live DMA buffers aren't reused */
        c->dead = true;
    }

    if (ok && toggle) {
        *toggle = (uint8_t)((c->qh->token >> 31) & 1u);
    }
    return ok;
}

static bool ehci_exec_qtd_locked(ehci_ctrl_t *c, uint8_t addr, uint8_t ep, uint16_t mps,
                                 uint8_t pid, uint32_t bytes, uint64_t buf_pa,
                                 uint8_t *toggle, uint32_t timeout_ms, bool *out_stall) {
    return ehci_exec_qtd_pages_locked(c, addr, ep, mps, pid, bytes, &buf_pa, 1u, toggle, timeout_ms, out_stall);
}

static bool ehci_ctrl_xfer_locked(ehci_ctrl_t *c, uint8_t addr, uint8_t bmReq, uint8_t bReq,
                                  uint16_t wVal, uint16_t wIdx, void *data, uint16_t wLen, bool dir_in) {
    c->setup_buf[0] = bmReq;
    c->setup_buf[1] = bReq;
    c->setup_buf[2] = (uint8_t)(wVal & 0xFFu);
    c->setup_buf[3] = (uint8_t)(wVal >> 8);
    c->setup_buf[4] = (uint8_t)(wIdx & 0xFFu);
    c->setup_buf[5] = (uint8_t)(wIdx >> 8);
    c->setup_buf[6] = (uint8_t)(wLen & 0xFFu);
    c->setup_buf[7] = (uint8_t)(wLen >> 8);

    uint8_t tog = 0u;
    if (!ehci_exec_qtd_locked(c, addr, 0u, 64u, 2u, 8u, c->setup_pa, &tog, 1000u, NULL)) return false;
    if (wLen > 0u && data) {
        uint32_t rem = wLen;
        uint8_t *cur = (uint8_t *)data;
        tog = 1u;
        while (rem > 0u) {
            uint32_t chunk = (rem > EHCI_BOUNCE_BYTES) ? EHCI_BOUNCE_BYTES : rem;
            uint32_t npages = (chunk + 4095u) / 4096u;
            if (!dir_in) {
                uint32_t copied = 0u;
                for (uint32_t i = 0u; i < npages; i++) {
                    uint32_t part = chunk - copied;
                    if (part > 4096u) part = 4096u;
                    memcpy(c->bounce[i], cur + copied, part);
                    copied += part;
                }
            }
            if (!ehci_exec_qtd_pages_locked(c, addr, 0u, 64u, dir_in ? 1u : 0u, chunk,
                                            c->bounce_pa, npages, &tog, 2000u, NULL)) {
                return false;
            }
            if (dir_in) {
                uint32_t copied = 0u;
                for (uint32_t i = 0u; i < npages; i++) {
                    uint32_t part = chunk - copied;
                    if (part > 4096u) part = 4096u;
                    memcpy(cur + copied, c->bounce[i], part);
                    copied += part;
                }
            }
            cur += chunk;
            rem -= chunk;
        }
    }
    tog = 1u;
    return ehci_exec_qtd_locked(c, addr, 0u, 64u, (wLen > 0u && dir_in) ? 0u : 1u, 0u,
                                c->bounce_pa[0], &tog, 1000u, NULL);
}

static bool ehci_msc_clear_halt_locked(ehci_msc_dev_t *m, uint8_t ep, bool dir_in, uint8_t *tog) {
    uint8_t ep_addr = (uint8_t)((ep & 0x0Fu) | (dir_in ? 0x80u : 0x00u));
    *tog = 0u;
    return ehci_ctrl_xfer_locked(m->ctrl, m->addr, 0x02u, 1u, 0u, ep_addr, NULL, 0u, false);
}

static void ehci_msc_bot_reset_locked(ehci_msc_dev_t *m) {
    (void)ehci_ctrl_xfer_locked(m->ctrl, m->addr, 0x21u, 0xFFu, 0u, 0u, NULL, 0u, false);
    (void)ehci_msc_clear_halt_locked(m, m->ep_in, true, &m->tog_in);
    (void)ehci_msc_clear_halt_locked(m, m->ep_out, false, &m->tog_out);
}

static bool ehci_msc_bot_cmd_locked(ehci_msc_dev_t *m, const uint8_t *cdb, uint8_t cdb_len,
                                    uint8_t *buf, uint32_t xfer_len, bool dir_in, uint8_t *out_status) {
    if (!cdb || cdb_len == 0u || cdb_len > 16u) return false;
    ehci_ctrl_t *c = m->ctrl;
    uint32_t tag = ++m->next_tag;
    if (tag == 0u) tag = ++m->next_tag;

    ehci_cbw_t *cbw = (ehci_cbw_t *)c->bounce[0];
    memset(cbw, 0, sizeof(*cbw));
    cbw->sig = 0x43425355u;
    cbw->tag = tag;
    cbw->xfer_len = xfer_len;
    cbw->flags = dir_in ? 0x80u : 0x00u;
    cbw->cb_len = cdb_len;
    memcpy(cbw->cb, cdb, cdb_len);

    bool stalled = false;
    if (!ehci_exec_qtd_locked(c, m->addr, m->ep_out, m->mps_out, 0u, 31u, c->bounce_pa[0], &m->tog_out, 3000u, &stalled)) {
        if (stalled) ehci_msc_bot_reset_locked(m);
        return false;
    }

    uint32_t rem = xfer_len;
    uint8_t *cur = buf;
    while (rem > 0u && buf) {
        uint32_t chunk = (rem > EHCI_BOUNCE_BYTES) ? EHCI_BOUNCE_BYTES : rem;
        uint32_t npages = (chunk + 4095u) / 4096u;
        if (!dir_in) {
            uint32_t copied = 0u;
            for (uint32_t i = 0u; i < npages; i++) {
                uint32_t part = chunk - copied;
                if (part > 4096u) part = 4096u;
                memcpy(c->bounce[i], cur + copied, part);
                copied += part;
            }
        }
        uint8_t ep = dir_in ? m->ep_in : m->ep_out;
        uint16_t mps = dir_in ? m->mps_in : m->mps_out;
        uint8_t *tog = dir_in ? &m->tog_in : &m->tog_out;
        if (!ehci_exec_qtd_pages_locked(c, m->addr, ep, mps, dir_in ? 1u : 0u, chunk, c->bounce_pa, npages, tog, 5000u, &stalled)) {
            if (stalled) {
                (void)ehci_msc_clear_halt_locked(m, ep, dir_in, tog);
                break;
            }
            return false;
        }
        if (dir_in) {
            uint32_t copied = 0u;
            for (uint32_t i = 0u; i < npages; i++) {
                uint32_t part = chunk - copied;
                if (part > 4096u) part = 4096u;
                memcpy(cur + copied, c->bounce[i], part);
                copied += part;
            }
        }
        cur += chunk;
        rem -= chunk;
    }

    memset(c->bounce[0], 0, 16u);
    if (!ehci_exec_qtd_locked(c, m->addr, m->ep_in, m->mps_in, 1u, 13u, c->bounce_pa[0], &m->tog_in, 3000u, &stalled)) {
        if (stalled) {
            (void)ehci_msc_clear_halt_locked(m, m->ep_in, true, &m->tog_in);
            memset(c->bounce[0], 0, 16u);
            if (!ehci_exec_qtd_locked(c, m->addr, m->ep_in, m->mps_in, 1u, 13u, c->bounce_pa[0], &m->tog_in, 3000u, &stalled)) {
                ehci_msc_bot_reset_locked(m);
                return false;
            }
        } else {
            return false;
        }
    }
    const ehci_csw_t *csw = (const ehci_csw_t *)c->bounce[0];
    if (csw->sig != 0x53425355u || csw->tag != tag) return false;
    if (out_status) *out_status = csw->status;
    return (csw->status == 0u);
}

static bool ehci_msc_rw_native_locked(ehci_msc_dev_t *m, uint64_t lba, uint32_t count,
                                      uint8_t *buf, bool is_write) {
    uint32_t max_blk = EHCI_BOUNCE_BYTES / m->sector_size;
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
        if (!ehci_msc_bot_cmd_locked(m, cdb, cdb_len, ptr, chunk * m->sector_size, !is_write, &st)) {
            return false;
        }
        ptr += (size_t)chunk * m->sector_size;
        cur += chunk;
        rem -= chunk;
    }
    return true;
}

static bool ehci_msc_rw(block_device_t *bdev, uint64_t lba, uint64_t count, void *buf, bool is_write) {
    if (!bdev || !bdev->priv_data || !buf || count == 0ULL) return false;
    ehci_msc_dev_t *m = (ehci_msc_dev_t *)bdev->priv_data;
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
            if (!ehci_msc_rw_native_locked(m, cur, chunk, ptr, is_write)) { ok = false; break; }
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
                if (!ehci_msc_rw_native_locked(m, nat, nat_req, ptr, is_write)) { ok = false; break; }
                uint64_t vdone = (uint64_t)nat_req * ratio;
                ptr += (size_t)vdone * 512u;
                cur += vdone;
                rem -= vdone;
            } else {
                uint64_t slices = (uint64_t)ratio - sub;
                if (slices > rem) slices = rem;
                if (!ehci_msc_rw_native_locked(m, nat, 1u, tmp, false)) { ok = false; break; }
                size_t boff = (size_t)sub * 512u;
                size_t blen = (size_t)slices * 512u;
                if (is_write) {
                    memcpy(tmp + boff, ptr, blen);
                    if (!ehci_msc_rw_native_locked(m, nat, 1u, tmp, true)) { ok = false; break; }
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

static bool ehci_bdev_read(block_device_t *bdev, uint64_t lba, uint64_t count, void *buf) {
    return ehci_msc_rw(bdev, lba, count, buf, false);
}

static bool ehci_bdev_write(block_device_t *bdev, uint64_t lba, uint64_t count, const void *buf) {
    return ehci_msc_rw(bdev, lba, count, (void *)(uintptr_t)buf, true);
}

static bool ehci_bdev_flush(block_device_t *bdev) {
    if (!bdev || !bdev->priv_data) return false;
    ehci_msc_dev_t *m = (ehci_msc_dev_t *)bdev->priv_data;
    uint8_t cdb[10] = { 0x35u };
    uint8_t st = 0u;
    spin_lock_nopreempt(&m->ctrl->lock);
    bool ok = ehci_msc_bot_cmd_locked(m, cdb, 10u, NULL, 0u, false, &st);
    spin_unlock_nopreempt(&m->ctrl->lock);
    return ok;
}

static const block_device_ops_t s_ehci_msc_ops = {
    .read_sectors = ehci_bdev_read,
    .write_sectors = ehci_bdev_write,
    .flush = ehci_bdev_flush,
    .ioctl = NULL
};

static void ehci_probe_one(const pci_device_t *pdev) {
    if (!pdev || pdev->class_code != 0x0Cu || pdev->subclass != 0x03u || pdev->prog_if != 0x20u) {
        return;
    }
    uint64_t bar0 = pci_get_bar_addr(pdev, 0u);
    if (bar0 == 0ULL || pci_bar_is_io(pdev, 0u)) return;
    pci_enable_bus_mastering(pdev);
    volatile uint8_t *mmio = (volatile uint8_t *)pci_map_bar(bar0, 0x1000u);
    if (!mmio) return;

    /* Full EECP BIOS->OS handoff (USBLEGSUP) */
    uint32_t hcs = ehci_rd32(mmio, 0x04u);
    uint32_t hcc = ehci_rd32(mmio, 0x08u);
    uint8_t eecp = (uint8_t)((hcc >> 8) & 0xFFu);
    uint32_t eecp_visited[8] = {0};
    while (eecp >= 0x40u && eecp <= 0xFCu) {
        if (eecp_visited[eecp >> 5] & (1u << (eecp & 31u))) break;
        eecp_visited[eecp >> 5] |= (1u << (eecp & 31u));
        uint32_t leg = pci_read_dword(pdev->bus, pdev->slot, pdev->func, eecp);
        if ((leg & 0xFFu) == 1u) {
            if (leg & (1u << 16)) {
                pci_write_dword(pdev->bus, pdev->slot, pdev->func, eecp, leg | (1u << 24));
                for (;;) {
                    uint32_t cur = pci_read_dword(pdev->bus, pdev->slot, pdev->func, eecp);
                    if (cur == 0xFFFFFFFFu || (cur & (1u << 16)) == 0u) break;
                    __asm__ volatile("pause");
                }
            }
            break;
        }
        uint8_t next = (uint8_t)((leg >> 8) & 0xFFu);
        if (next < 0x40u) break;
        eecp = next;
    }

    ehci_ctrl_t *c = (ehci_ctrl_t *)kmalloc(sizeof(ehci_ctrl_t));
    if (!c) return;
    memset(c, 0, sizeof(*c));
    spinlock_init(&c->lock);

    uint8_t caplen = *(volatile uint8_t *)(mmio + 0x00u);
    uint8_t n_ports = (uint8_t)(hcs & 0x0Fu);
    uint8_t n_cc = (uint8_t)((hcs >> 12) & 0x0Fu);
    bool ppc = (hcs & (1u << 4)) != 0u;
    c->op = mmio + caplen;

    void *meta = memory_page_alloc();
    uint64_t meta_pa = ehci_v2p(meta);
    bool alloc_ok = (meta != NULL && meta_pa != 0ULL && meta_pa < 0x100000000ULL);
    for (uint32_t i = 0u; i < EHCI_BOUNCE_PAGES && alloc_ok; i++) {
        c->bounce[i] = (uint8_t *)memory_page_alloc();
        if (!c->bounce[i]) { alloc_ok = false; break; }
        uint64_t bpa = ehci_v2p(c->bounce[i]);
        if (bpa == 0ULL || bpa >= 0x100000000ULL) { alloc_ok = false; break; }
        c->bounce_pa[i] = bpa;
    }
    if (!alloc_ok) {
        if (meta) memory_page_free(meta);
        for (uint32_t i = 0u; i < EHCI_BOUNCE_PAGES; i++) {
            if (c->bounce[i]) memory_page_free(c->bounce[i]);
        }
        kfree(c);
        return;
    }
    c->qh = (ehci_qh_t *)meta;
    c->qh_pa = meta_pa;
    c->qtd = (ehci_qtd_t *)((uint8_t *)meta + 128u);
    c->qtd_pa = meta_pa + 128u;
    c->setup_buf = (uint8_t *)meta + 256u;
    c->setup_pa = meta_pa + 256u;

    /* Halt, Reset, disable interrupts, clear status, set CTRLDSSEGMENT=0 */
    ehci_wr32(c->op, 0x00u, ehci_rd32(c->op, 0x00u) & ~0x31u);
    for (;;) {
        uint32_t st = ehci_rd32(c->op, 0x04u);
        if (st == 0xFFFFFFFFu || (st & 0x1000u) != 0u) break;
        __asm__ volatile("pause");
    }
    ehci_wr32(c->op, 0x00u, 0x00000002u); /* HCRESET */
    for (;;) {
        uint32_t cmd = ehci_rd32(c->op, 0x00u);
        if (cmd == 0xFFFFFFFFu) {
            memory_page_free(meta);
            for (uint32_t i = 0u; i < EHCI_BOUNCE_PAGES; i++) memory_page_free(c->bounce[i]);
            kfree(c);
            return;
        }
        if ((cmd & 0x02u) == 0u) break;
        __asm__ volatile("pause");
    }
    ehci_wr32(c->op, 0x08u, 0u); /* USBINTR = 0 */
    ehci_wr32(c->op, 0x04u, 0x3Fu); /* clear USBSTS */
    ehci_wr32(c->op, 0x10u, 0u); /* CTRLDSSEGMENT = 0 */
    ehci_wr32(c->op, 0x40u, 1u); /* CONFIGFLAG = 1 */
    ehci_wr32(c->op, 0x00u, (8u << 16) | 1u); /* RS=1, ITC=8 */
    for (;;) {
        uint32_t st = ehci_rd32(c->op, 0x04u);
        if (st == 0xFFFFFFFFu || (st & 0x1000u) == 0u) break;
        __asm__ volatile("pause");
    }

    uint8_t next_addr = 1u;
    uint32_t registered_here = 0u;
    spin_lock_nopreempt(&c->lock);
    for (uint8_t p = 0u; p < n_ports && next_addr < 127u && !c->dead; p++) {
        uint32_t poff = 0x44u + (uint32_t)p * 4u;
        uint32_t ps = ehci_rd32(c->op, poff);
        if (ppc && !(ps & 0x1000u)) {
            ehci_wr32(c->op, poff, (ps & ~0x002Au) | 0x1000u);
            ehci_delay_ms(20u);
            ps = ehci_rd32(c->op, poff);
        }
        if ((ps & 1u) == 0u) continue;
        /* Low-Speed line status (bits 11:10 == 01b) -> hand off to companion UHCI/OHCI */
        if (((ps >> 10) & 3u) == 1u) {
            if (n_cc > 0u) ehci_wr32(c->op, poff, (ps & ~0x002Au) | 0x2000u);
            continue;
        }
        /* Clear PE (bit 2), assert PR (bit 8), preserve W1C bits unless clearing explicitly */
        ehci_wr32(c->op, poff, (ps & ~0x012Eu) | 0x0100u);
        ehci_delay_ms(50u);
        ps = ehci_rd32(c->op, poff);
        ehci_wr32(c->op, poff, (ps & ~0x012Au));

        bool enabled = false;
        for (int t = 0; t < 20; t++) {
            ps = ehci_rd32(c->op, poff);
            if (ps & 0x04u) { enabled = true; break; }
            ehci_delay_ms(1u);
        }
        if (!enabled) {
            /* Full-Speed device -> hand off to companion UHCI/OHCI */
            if (n_cc > 0u) ehci_wr32(c->op, poff, (ps & ~0x002Au) | 0x2000u);
            continue;
        }

        uint8_t addr = next_addr;
        if (!ehci_ctrl_xfer_locked(c, 0u, 0x00u, 5u, addr, 0u, NULL, 0u, false)) continue;
        next_addr++; /* Address is now consumed by the device even if it isn't MSC */
        ehci_delay_ms(4u);

        uint8_t hdr[9];
        if (!ehci_ctrl_xfer_locked(c, addr, 0x80u, 6u, 0x0200u, 0u, hdr, 9u, true)) continue;
        uint16_t tot = (uint16_t)hdr[2] | ((uint16_t)hdr[3] << 8);
        if (tot < 9u) continue;
        uint8_t *cfg = (uint8_t *)kmalloc(tot);
        if (!cfg) continue;
        if (!ehci_ctrl_xfer_locked(c, addr, 0x80u, 6u, 0x0200u, 0u, cfg, tot, true)) {
            kfree(cfg);
            continue;
        }
        uint8_t cfg_val = cfg[5] ? cfg[5] : 1u;
        uint8_t ep_in = 0u, ep_out = 0u;
        uint16_t mps_in = 512u, mps_out = 512u;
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
                    if (ea & 0x80u) { ep_in = ea & 0x0Fu; mps_in = mps ? mps : 512u; }
                    else { ep_out = ea & 0x0Fu; mps_out = mps ? mps : 512u; }
                }
            }
            off = (uint16_t)(off + dl);
        }
        kfree(cfg);
        if (!ep_in || !ep_out) continue;
        if (!ehci_ctrl_xfer_locked(c, addr, 0x00u, 9u, cfg_val, 0u, NULL, 0u, false)) continue;

        ehci_msc_dev_t *m = (ehci_msc_dev_t *)kmalloc(sizeof(ehci_msc_dev_t));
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
            if (ehci_msc_bot_cmd_locked(m, tur, 6u, NULL, 0u, false, &st)) break;
            ehci_delay_ms(20u);
        }
        uint8_t rc10[10] = { 0x25u };
        uint8_t cap[32];
        memset(cap, 0, sizeof(cap));
        if (!ehci_msc_bot_cmd_locked(m, rc10, 10u, cap, 8u, true, &st)) { kfree(m); continue; }
        uint32_t last32 = ((uint32_t)cap[0] << 24) | ((uint32_t)cap[1] << 16) |
                          ((uint32_t)cap[2] << 8) | (uint32_t)cap[3];
        uint32_t blen = ((uint32_t)cap[4] << 24) | ((uint32_t)cap[5] << 16) |
                        ((uint32_t)cap[6] << 8) | (uint32_t)cap[7];
        uint64_t tblk = (uint64_t)last32 + 1ULL;
        if (last32 == 0xFFFFFFFFu) {
            uint8_t rc16[16] = { 0x9Eu, 0x10u, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32u, 0, 0 };
            if (!ehci_msc_bot_cmd_locked(m, rc16, 16u, cap, 32u, true, &st)) { kfree(m); continue; }
            uint64_t l64 = 0ULL;
            for (int i = 0; i < 8; i++) l64 = (l64 << 8) | cap[i];
            blen = ((uint32_t)cap[8] << 24) | ((uint32_t)cap[9] << 16) |
                   ((uint32_t)cap[10] << 8) | (uint32_t)cap[11];
            tblk = l64 + 1ULL;
        }
        if (blen < 512u || blen > EHCI_BOUNCE_BYTES || (blen % 512u) != 0u || (blen & (blen - 1u)) != 0u) { kfree(m); continue; }
        uint32_t ratio = blen / 512u;
        if (tblk == 0ULL || tblk > UINT64_MAX / ratio) { kfree(m); continue; }
        m->sector_size = blen;
        m->total_sectors = tblk;

        char *name = (char *)kmalloc(16u);
        if (name) snprintf(name, 16u, "ehci%u", s_ehci_msc_count);
        block_device_t bdev;
        memset(&bdev, 0, sizeof(bdev));
        bdev.name = name ? name : "ehci0";
        bdev.total_sectors = tblk * (uint64_t)ratio;
        bdev.sector_size = 512u;
        bdev.ops = &s_ehci_msc_ops;
        bdev.priv_data = m;
        if (block_dev_register(&bdev) == 0) {
            s_ehci_msc_count++;
            registered_here++;
            serial_printf("[usb_ehci] Registered '%s' (%llu logical 512B sectors, native %uB)\n",
                          bdev.name, (unsigned long long)bdev.total_sectors, blen);
        } else {
            kfree(m);
        }
        if (name) kfree(name);
    }
    spin_unlock_nopreempt(&c->lock);
    if (registered_here == 0u && !c->dead) {
        memory_page_free(meta);
        for (uint32_t i = 0u; i < EHCI_BOUNCE_PAGES; i++) memory_page_free(c->bounce[i]);
        kfree(c);
    }
}

void usb_ehci_init(void) {
    s_ehci_msc_count = 0u;
    if (pci_get_count() == 0u) pci_scan_all(NULL, NULL);
    uint32_t cnt = pci_get_count();
    for (uint32_t i = 0u; i < cnt; i++) {
        ehci_probe_one(pci_get_device(i));
    }
    if (s_ehci_msc_count > 0u) {
        printf("[usb_ehci] Active: %u storage device(s)\n", s_ehci_msc_count);
    }
}

uint32_t usb_ehci_get_msc_count(void) { return s_ehci_msc_count; }
