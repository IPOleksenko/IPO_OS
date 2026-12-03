#include <driver/storage/nvme.h>
#include <driver/storage/block_dev.h>
#include <driver/pci.h>
#include <memory/address_space.h>
#include <memory/memory_map.h>
#include <memory/kmalloc.h>
#include <kernel/smp.h>
#include <system/timer.h>
#include <string.h>
#include <stdio.h>
#include <ioport.h>

/* NVMe Controller MMIO Register Offsets */
#define NVME_REG_CAP_LO   0x00u
#define NVME_REG_CAP_HI   0x04u
#define NVME_REG_VS       0x08u
#define NVME_REG_INTMS    0x0Cu
#define NVME_REG_INTMC    0x10u
#define NVME_REG_CC       0x14u
#define NVME_REG_CSTS     0x1Cu
#define NVME_REG_AQA      0x24u
#define NVME_REG_ASQ_LO   0x28u
#define NVME_REG_ASQ_HI   0x2Cu
#define NVME_REG_ACQ_LO   0x30u
#define NVME_REG_ACQ_HI   0x34u
#define NVME_REG_DBS      0x1000u

/* Admin Opcodes */
#define NVME_ADMIN_CREATE_IOSQ  0x01u
#define NVME_ADMIN_CREATE_IOCQ  0x05u
#define NVME_ADMIN_IDENTIFY     0x06u

/* NVM I/O Opcodes */
#define NVME_IO_FLUSH           0x00u
#define NVME_IO_WRITE           0x01u
#define NVME_IO_READ            0x02u

#define NVME_ADMIN_Q_DEPTH      64u
#define NVME_IO_Q_DEPTH         64u

typedef struct __attribute__((packed)) {
    uint8_t  opcode;
    uint8_t  flags;
    uint16_t cid;
    uint32_t nsid;
    uint64_t rsvd1;
    uint64_t mptr;
    uint64_t prp1;
    uint64_t prp2;
    uint32_t cdw10;
    uint32_t cdw11;
    uint32_t cdw12;
    uint32_t cdw13;
    uint32_t cdw14;
    uint32_t cdw15;
} nvme_sqe_t;

typedef struct __attribute__((packed)) {
    uint32_t dw0;
    uint32_t rsvd;
    uint16_t sq_head;
    uint16_t sq_id;
    uint16_t cid;
    uint16_t status;
} nvme_cqe_t;

typedef struct {
    volatile uint8_t *bar0;
    uint32_t db_stride_bytes;
    nvme_sqe_t *asq;
    nvme_cqe_t *acq;
    uint16_t asq_tail;
    uint16_t acq_head;
    uint8_t acq_phase;

    nvme_sqe_t *iosq;
    nvme_cqe_t *iocq;
    uint16_t iosq_tail;
    uint16_t iocq_head;
    uint8_t iocq_phase;

    uint16_t next_cid;
    uint8_t *bounce_page;
    uint64_t *prp_list_page;
    spinlock_t lock;
    bool io_queues_ready;
} nvme_ctrl_t;

typedef struct {
    nvme_ctrl_t *ctrl;
    uint32_t nsid;
    uint32_t sector_size;
    uint64_t total_sectors;
} nvme_ns_t;

static uint32_t s_nvme_ns_count = 0u;

static inline uint32_t nvme_read32(const nvme_ctrl_t *c, uint32_t off) {
    return *(volatile uint32_t *)(c->bar0 + off);
}

static inline void nvme_write32(nvme_ctrl_t *c, uint32_t off, uint32_t val) {
    *(volatile uint32_t *)(c->bar0 + off) = val;
}

static inline void nvme_ring_sq_db(nvme_ctrl_t *c, uint16_t qid, uint16_t tail) {
    uint32_t off = NVME_REG_DBS + (uint32_t)(2u * qid) * c->db_stride_bytes;
    nvme_write32(c, off, (uint32_t)tail);
}

static inline void nvme_ring_cq_db(nvme_ctrl_t *c, uint16_t qid, uint16_t head) {
    uint32_t off = NVME_REG_DBS + (uint32_t)(2u * qid + 1u) * c->db_stride_bytes;
    nvme_write32(c, off, (uint32_t)head);
}

static bool nvme_wait_ready(nvme_ctrl_t *c, bool want_ready) {
    for (uint32_t i = 0u; i < 500000u; i++) {
        uint32_t csts = nvme_read32(c, NVME_REG_CSTS);
        bool rdy = (csts & 1u) != 0u;
        if (rdy == want_ready) return true;
        __asm__ volatile("pause");
    }
    return false;
}

static bool nvme_submit_sync(nvme_ctrl_t *c, uint16_t qid,
                             nvme_sqe_t *sq, nvme_cqe_t *cq, uint32_t q_depth,
                             uint16_t *sq_tail, uint16_t *cq_head, uint8_t *cq_phase,
                             const nvme_sqe_t *cmd, uint32_t *out_dw0) {
    nvme_sqe_t entry = *cmd;
    uint16_t cid = c->next_cid++;
    if (c->next_cid == 0u) c->next_cid = 1u;
    entry.cid = cid;

    uint16_t tail = *sq_tail;
    sq[tail] = entry;
    tail = (uint16_t)((tail + 1u) % q_depth);
    *sq_tail = tail;

    __asm__ volatile("mfence" ::: "memory");
    nvme_ring_sq_db(c, qid, tail);

    for (uint32_t spin = 0u; spin < 5000000u; spin++) {
        volatile nvme_cqe_t *cqe = &cq[*cq_head];
        uint16_t st = cqe->status;
        uint8_t phase = (uint8_t)(st & 1u);
        if (phase == *cq_phase) {
            uint16_t sc = (uint16_t)(st >> 1);
            uint32_t dw0 = cqe->dw0;
            *cq_head = (uint16_t)((*cq_head + 1u) % q_depth);
            if (*cq_head == 0u) {
                *cq_phase ^= 1u;
            }
            nvme_ring_cq_db(c, qid, *cq_head);
            if (out_dw0) *out_dw0 = dw0;
            return (sc == 0u);
        }
        __asm__ volatile("pause");
    }
    return false;
}

static bool nvme_admin_cmd(nvme_ctrl_t *c, const nvme_sqe_t *cmd, uint32_t *out_dw0) {
    return nvme_submit_sync(c, 0u, c->asq, c->acq, NVME_ADMIN_Q_DEPTH,
                            &c->asq_tail, &c->acq_head, &c->acq_phase, cmd, out_dw0);
}

static bool nvme_io_cmd(nvme_ctrl_t *c, const nvme_sqe_t *cmd) {
    return nvme_submit_sync(c, 1u, c->iosq, c->iocq, NVME_IO_Q_DEPTH,
                            &c->iosq_tail, &c->iocq_head, &c->iocq_phase, cmd, NULL);
}

static bool nvme_build_prps(nvme_ctrl_t *c, void *buf, size_t max_bytes, bool require_writable,
                            uint64_t *out_prp1, uint64_t *out_prp2, size_t *out_bytes) {
    if (!c || !buf || max_bytes == 0u || !out_prp1 || !out_prp2 || !out_bytes) return false;
    ipo_vaddr_t base_va = (ipo_vaddr_t)(uintptr_t)buf;
    size_t first_off = (size_t)(base_va & 0xFFFu);
    size_t first_len = 4096u - first_off;
    if (first_len > max_bytes) first_len = max_bytes;

    ipo_paddr_t pa0 = address_space_virt_to_phys(base_va, require_writable);
    if (pa0 == 0u) return false;

    *out_prp1 = (uint64_t)pa0;
    *out_prp2 = 0ULL;
    if (first_len >= max_bytes) {
        *out_bytes = first_len;
        return true;
    }

    size_t off = first_len;
    size_t rem_pages = (max_bytes - off + 4095u) / 4096u;
    if (rem_pages == 1u) {
        ipo_paddr_t pa1 = address_space_virt_to_phys(base_va + (ipo_vaddr_t)off, require_writable);
        if (pa1 == 0u || (pa1 & 0xFFFu) != 0u) {
            *out_bytes = first_len;
            return true;
        }
        *out_prp2 = (uint64_t)pa1;
        *out_bytes = max_bytes;
        return true;
    }

    if (!c->prp_list_page) {
        ipo_paddr_t pa1 = address_space_virt_to_phys(base_va + (ipo_vaddr_t)off, require_writable);
        if (pa1 != 0u && (pa1 & 0xFFFu) == 0u) {
            *out_prp2 = (uint64_t)pa1;
            size_t two_len = first_len + 4096u;
            *out_bytes = (two_len < max_bytes) ? two_len : max_bytes;
            return true;
        }
        *out_bytes = first_len;
        return true;
    }

    size_t list_entries = (rem_pages > 512u) ? 512u : rem_pages;
    size_t mapped_end = off;
    size_t actual_entries = 0u;
    for (size_t i = 0u; i < list_entries; i++) {
        ipo_paddr_t pa = address_space_virt_to_phys(base_va + (ipo_vaddr_t)mapped_end, require_writable);
        if (pa == 0u || (pa & 0xFFFu) != 0u) break;
        c->prp_list_page[i] = (uint64_t)pa;
        actual_entries++;
        size_t step = max_bytes - mapped_end;
        if (step > 4096u) step = 4096u;
        mapped_end += step;
    }
    if (actual_entries == 0u) {
        *out_bytes = first_len;
        return true;
    }
    if (actual_entries == 1u) {
        *out_prp2 = c->prp_list_page[0];
    } else {
        *out_prp2 = (uint64_t)(uintptr_t)c->prp_list_page;
    }
    *out_bytes = mapped_end;
    return true;
}

static bool nvme_rw_chunk(nvme_ns_t *ns, uint64_t lba, uint64_t rem_sectors,
                          void *buf, bool is_write, uint64_t *out_done_sectors) {
    nvme_ctrl_t *c = ns->ctrl;
    uint32_t sec_sz = ns->sector_size;
    if (sec_sz == 0u || rem_sectors == 0ULL) return false;

    uint64_t max_cmd_secs = (rem_sectors > 65536ULL) ? 65536ULL : rem_sectors;
    size_t max_bytes = (max_cmd_secs > (uint64_t)(SIZE_MAX / sec_sz))
        ? ((SIZE_MAX / sec_sz) * sec_sz)
        : (size_t)(max_cmd_secs * sec_sz);
    if (max_bytes < sec_sz) return false;

    uint64_t prp1 = 0ULL, prp2 = 0ULL;
    size_t prp_bytes = 0u;
    uint8_t *raw_bounce = NULL;
    uint8_t *aligned_bounce = NULL;

    if (!nvme_build_prps(c, buf, max_bytes, !is_write, &prp1, &prp2, &prp_bytes) ||
        prp_bytes < sec_sz) {
        size_t b_try = max_bytes;
        if (b_try > 512u * 4096u) b_try = 512u * 4096u;
        while (b_try >= sec_sz) {
            raw_bounce = (uint8_t *)kmalloc(b_try + 4096u);
            if (raw_bounce) {
                aligned_bounce = (uint8_t *)(((uintptr_t)raw_bounce + 4095u) & ~(uintptr_t)4095u);
                if (nvme_build_prps(c, aligned_bounce, b_try, true, &prp1, &prp2, &prp_bytes) &&
                    prp_bytes >= sec_sz) {
                    break;
                }
                kfree(raw_bounce);
                raw_bounce = NULL;
                aligned_bounce = NULL;
            }
            if (b_try <= sec_sz) break;
            b_try = ((b_try / (2u * sec_sz)) * sec_sz);
            if (b_try < sec_sz) b_try = sec_sz;
        }
        if (!raw_bounce || prp_bytes < sec_sz) {
            if (raw_bounce) kfree(raw_bounce);
            return false;
        }
        if (is_write) {
            memcpy(aligned_bounce, buf, (prp_bytes / sec_sz) * sec_sz);
        }
    }

    uint32_t xfer_secs = (uint32_t)(prp_bytes / sec_sz);
    if (xfer_secs == 0u || xfer_secs > 65536u) {
        if (raw_bounce) kfree(raw_bounce);
        return false;
    }

    nvme_sqe_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.opcode = is_write ? NVME_IO_WRITE : NVME_IO_READ;
    cmd.nsid = ns->nsid;
    cmd.prp1 = prp1;
    cmd.prp2 = prp2;
    cmd.cdw10 = (uint32_t)(lba & 0xFFFFFFFFULL);
    cmd.cdw11 = (uint32_t)(lba >> 32);
    cmd.cdw12 = (uint32_t)(xfer_secs - 1u);

    bool ok = nvme_io_cmd(c, &cmd);
    if (ok && raw_bounce && !is_write) {
        memcpy(buf, aligned_bounce, (size_t)xfer_secs * sec_sz);
    }
    if (raw_bounce) {
        kfree(raw_bounce);
    }
    if (ok && out_done_sectors) {
        *out_done_sectors = (uint64_t)xfer_secs;
    }
    return ok;
}

static bool nvme_rw_sectors(block_device_t *bdev, uint64_t lba, uint64_t count, void *buf, bool is_write) {
    if (!bdev || !bdev->priv_data || !buf || count == 0ULL) return false;
    nvme_ns_t *ns = (nvme_ns_t *)bdev->priv_data;
    nvme_ctrl_t *c = ns->ctrl;
    if (!c || !c->io_queues_ready || count > ns->total_sectors || lba > ns->total_sectors - count) return false;

    spin_lock_nopreempt(&c->lock);
    uint8_t *ptr = (uint8_t *)buf;
    uint64_t rem = count;
    uint64_t cur_lba = lba;
    bool ok = true;
    while (rem > 0ULL) {
        uint64_t done = 0ULL;
        if (!nvme_rw_chunk(ns, cur_lba, rem, ptr, is_write, &done) || done == 0ULL) {
            ok = false;
            break;
        }
        ptr += (size_t)done * (size_t)ns->sector_size;
        cur_lba += done;
        rem -= done;
    }
    spin_unlock_nopreempt(&c->lock);
    return ok;
}

static bool nvme_bdev_read(block_device_t *bdev, uint64_t lba, uint64_t count, void *buf) {
    return nvme_rw_sectors(bdev, lba, count, buf, false);
}

static bool nvme_bdev_write(block_device_t *bdev, uint64_t lba, uint64_t count, const void *buf) {
    return nvme_rw_sectors(bdev, lba, count, (void *)(uintptr_t)buf, true);
}

static bool nvme_bdev_flush(block_device_t *bdev) {
    if (!bdev || !bdev->priv_data) return false;
    nvme_ns_t *ns = (nvme_ns_t *)bdev->priv_data;
    nvme_ctrl_t *c = ns->ctrl;
    if (!c || !c->io_queues_ready) return false;

    nvme_sqe_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.opcode = NVME_IO_FLUSH;
    cmd.nsid = ns->nsid;

    spin_lock_nopreempt(&c->lock);
    bool ok = nvme_io_cmd(c, &cmd);
    spin_unlock_nopreempt(&c->lock);
    return ok;
}

static const block_device_ops_t s_nvme_ops = {
    .read_sectors = nvme_bdev_read,
    .write_sectors = nvme_bdev_write,
    .flush = nvme_bdev_flush,
    .ioctl = NULL
};

static void nvme_probe_pci_cb(const pci_device_t *dev, void *user_data) {
    (void)user_data;
    if (!dev) return;
    if (dev->class_code != 0x01u || dev->subclass != 0x08u || dev->prog_if != 0x02u) {
        return;
    }

    uint64_t bar0_phys = pci_get_bar_addr(dev, 0u);
    if (bar0_phys == 0ULL || pci_bar_is_io(dev, 0u)) return;
    uint64_t bar0_size = pci_get_bar_size(dev, 0u);
    if (bar0_size < 0x2000ULL) bar0_size = 0x4000ULL;

    pci_enable_bus_mastering(dev);
    volatile uint8_t *mmio = (volatile uint8_t *)pci_map_bar(bar0_phys, (size_t)bar0_size);
    if (!mmio) return;

    nvme_ctrl_t *ctrl = (nvme_ctrl_t *)kmalloc(sizeof(nvme_ctrl_t));
    if (!ctrl) return;
    memset(ctrl, 0, sizeof(*ctrl));
    ctrl->bar0 = mmio;
    ctrl->next_cid = 1u;
    ctrl->acq_phase = 1u;
    ctrl->iocq_phase = 1u;
    spinlock_init(&ctrl->lock);

    uint32_t cap_hi = nvme_read32(ctrl, NVME_REG_CAP_HI);
    uint32_t dstrd = (cap_hi >> 0) & 0xFu;
    ctrl->db_stride_bytes = 4u << dstrd;

    /* Reset controller */
    uint32_t cc = nvme_read32(ctrl, NVME_REG_CC);
    if (cc & 1u) {
        nvme_write32(ctrl, NVME_REG_CC, cc & ~1u);
    }
    if (!nvme_wait_ready(ctrl, false)) {
        kfree(ctrl);
        return;
    }

    ctrl->asq = (nvme_sqe_t *)memory_page_alloc();
    ctrl->acq = (nvme_cqe_t *)memory_page_alloc();
    ctrl->iosq = (nvme_sqe_t *)memory_page_alloc();
    ctrl->iocq = (nvme_cqe_t *)memory_page_alloc();
    ctrl->bounce_page = (uint8_t *)memory_page_alloc();
    ctrl->prp_list_page = (uint64_t *)memory_page_alloc();
    if (!ctrl->asq || !ctrl->acq || !ctrl->iosq || !ctrl->iocq || !ctrl->bounce_page) {
        kfree(ctrl);
        return;
    }
    memset(ctrl->asq, 0, 4096u);
    memset(ctrl->acq, 0, 4096u);
    memset(ctrl->iosq, 0, 4096u);
    memset(ctrl->iocq, 0, 4096u);

    uint32_t aqa = ((NVME_ADMIN_Q_DEPTH - 1u) << 16) | (NVME_ADMIN_Q_DEPTH - 1u);
    nvme_write32(ctrl, NVME_REG_AQA, aqa);
    nvme_write32(ctrl, NVME_REG_ASQ_LO, (uint32_t)(uintptr_t)ctrl->asq);
    nvme_write32(ctrl, NVME_REG_ASQ_HI, 0u);
    nvme_write32(ctrl, NVME_REG_ACQ_LO, (uint32_t)(uintptr_t)ctrl->acq);
    nvme_write32(ctrl, NVME_REG_ACQ_HI, 0u);

    /* Enable controller: IOSQES=6 (64B), IOCQES=4 (16B), EN=1 */
    uint32_t new_cc = (4u << 20) | (6u << 16) | 1u;
    nvme_write32(ctrl, NVME_REG_CC, new_cc);
    if (!nvme_wait_ready(ctrl, true)) {
        kfree(ctrl);
        return;
    }

    /* Identify Controller */
    uint8_t *id_buf = ctrl->bounce_page;
    memset(id_buf, 0, 4096u);
    nvme_sqe_t id_ctrl_cmd;
    memset(&id_ctrl_cmd, 0, sizeof(id_ctrl_cmd));
    id_ctrl_cmd.opcode = NVME_ADMIN_IDENTIFY;
    id_ctrl_cmd.prp1 = (uint64_t)(uintptr_t)id_buf;
    id_ctrl_cmd.cdw10 = 1u; /* CNS = 1 (Controller) */
    if (!nvme_admin_cmd(ctrl, &id_ctrl_cmd, NULL)) {
        kfree(ctrl);
        return;
    }
    uint32_t nn = *(const uint32_t *)(id_buf + 516u);
    if (nn == 0u) nn = 1u;

    /* Create I/O Completion Queue (QID=1) */
    nvme_sqe_t cq_cmd;
    memset(&cq_cmd, 0, sizeof(cq_cmd));
    cq_cmd.opcode = NVME_ADMIN_CREATE_IOCQ;
    cq_cmd.prp1 = (uint64_t)(uintptr_t)ctrl->iocq;
    cq_cmd.cdw10 = ((NVME_IO_Q_DEPTH - 1u) << 16) | 1u;
    cq_cmd.cdw11 = 1u; /* PC=1 (Physically Contiguous) */
    if (!nvme_admin_cmd(ctrl, &cq_cmd, NULL)) {
        kfree(ctrl);
        return;
    }

    /* Create I/O Submission Queue (QID=1, CQID=1) */
    nvme_sqe_t sq_cmd;
    memset(&sq_cmd, 0, sizeof(sq_cmd));
    sq_cmd.opcode = NVME_ADMIN_CREATE_IOSQ;
    sq_cmd.prp1 = (uint64_t)(uintptr_t)ctrl->iosq;
    sq_cmd.cdw10 = ((NVME_IO_Q_DEPTH - 1u) << 16) | 1u;
    sq_cmd.cdw11 = (1u << 16) | 1u; /* CQID=1, PC=1 */
    if (!nvme_admin_cmd(ctrl, &sq_cmd, NULL)) {
        kfree(ctrl);
        return;
    }
    ctrl->io_queues_ready = true;

    for (uint32_t nsid = 1u; nsid <= nn; nsid++) {
        memset(id_buf, 0, 4096u);
        nvme_sqe_t id_ns_cmd;
        memset(&id_ns_cmd, 0, sizeof(id_ns_cmd));
        id_ns_cmd.opcode = NVME_ADMIN_IDENTIFY;
        id_ns_cmd.nsid = nsid;
        id_ns_cmd.prp1 = (uint64_t)(uintptr_t)id_buf;
        id_ns_cmd.cdw10 = 0u; /* CNS = 0 (Namespace) */
        if (!nvme_admin_cmd(ctrl, &id_ns_cmd, NULL)) continue;

        uint64_t nsze = *(const uint64_t *)(id_buf + 0u);
        if (nsze == 0ULL) continue;
        uint8_t flbas = id_buf[26] & 0x0Fu;
        uint32_t lbaf = *(const uint32_t *)(id_buf + 128u + (size_t)flbas * 4u);
        uint8_t lbads = (uint8_t)((lbaf >> 16) & 0xFFu);
        uint32_t sector_size = (lbads >= 9u && lbads <= 12u) ? (1u << lbads) : 512u;

        nvme_ns_t *ns = (nvme_ns_t *)kmalloc(sizeof(nvme_ns_t));
        block_device_t *bdev = (block_device_t *)kmalloc(sizeof(block_device_t));
        if (!ns || !bdev) {
            if (ns) kfree(ns);
            if (bdev) kfree(bdev);
            continue;
        }
        memset(bdev, 0, sizeof(*bdev));
        ns->ctrl = ctrl;
        ns->nsid = nsid;
        ns->sector_size = sector_size;
        ns->total_sectors = nsze;

        char *name = (char *)kmalloc(24u);
        if (name) {
            snprintf(name, 24u, "nvme%un%u", s_nvme_ns_count, nsid);
        }
        bdev->name = name ? name : "nvme0n1";
        bdev->total_sectors = nsze;
        bdev->sector_size = sector_size;
        bdev->ops = &s_nvme_ops;
        bdev->priv_data = ns;

        if (block_dev_register(bdev) == 0) {
            s_nvme_ns_count++;
            serial_printf("[nvme] Registered %s (%llu sectors, %u B/sector)\n",
                          bdev->name, (unsigned long long)nsze, sector_size);
        } else {
            if (name) kfree(name);
            kfree(bdev);
            kfree(ns);
        }
    }
}

void nvme_init(void) {
    s_nvme_ns_count = 0u;
    pci_scan_all(nvme_probe_pci_cb, NULL);
}

uint32_t nvme_get_device_count(void) {
    return s_nvme_ns_count;
}
