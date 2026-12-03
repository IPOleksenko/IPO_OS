#include <driver/storage/virtio_blk.h>
#include <driver/storage/block_dev.h>
#include <driver/pci.h>
#include <kernel/smp.h>
#include <memory/kmalloc.h>
#include <memory/memory_map.h>
#include <ioport.h>
#include <stdio.h>
#include <string.h>

#define VBLK_VENDOR_ID      0x1AF4u
#define VBLK_DEV_LEGACY     0x1001u
#define VBLK_DEV_MODERN     0x1042u

#define VBLK_CAP_COMMON     1u
#define VBLK_CAP_NOTIFY     2u
#define VBLK_CAP_ISR        3u
#define VBLK_CAP_DEVICE     4u

#define VBLK_T_IN           0u
#define VBLK_T_OUT          1u
#define VBLK_T_FLUSH        4u

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} vblk_desc_t;

typedef struct __attribute__((packed)) {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];
} vblk_avail_t;

typedef struct __attribute__((packed)) {
    uint32_t id;
    uint32_t len;
} vblk_used_elem_t;

typedef struct __attribute__((packed)) {
    uint16_t flags;
    uint16_t idx;
    vblk_used_elem_t ring[];
} vblk_used_t;

typedef struct __attribute__((packed)) {
    uint32_t device_feature_select;
    uint32_t device_feature;
    uint32_t driver_feature_select;
    uint32_t driver_feature;
    uint16_t msix_config;
    uint16_t num_queues;
    uint8_t  device_status;
    uint8_t  config_generation;
    uint16_t queue_select;
    uint16_t queue_size;
    uint16_t queue_msix_vector;
    uint16_t queue_enable;
    uint16_t queue_notify_off;
    uint32_t queue_desc_lo;
    uint32_t queue_desc_hi;
    uint32_t queue_driver_lo;
    uint32_t queue_driver_hi;
    uint32_t queue_device_lo;
    uint32_t queue_device_hi;
} vblk_common_cfg_t;

typedef struct __attribute__((packed)) {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} vblk_req_hdr_t;

typedef struct {
    bool is_modern;
    uint16_t io_base;
    volatile vblk_common_cfg_t *common;
    volatile uint16_t *notify_ptr;
    volatile uint8_t *dev_cfg;

    uint16_t qsz;
    uint16_t last_used;
    vblk_desc_t *desc;
    vblk_avail_t *avail;
    vblk_used_t *used;

    vblk_req_hdr_t *req_hdr;
    uint8_t *status_byte;
    uint64_t total_sectors;
    spinlock_t lock;
} vblk_dev_t;

static vblk_dev_t *s_vblk_devs = NULL;
static uint32_t s_vblk_count = 0u;
static uint32_t s_vblk_cap = 0u;

static bool vblk_submit_wait(vblk_dev_t *dev, uint16_t head_desc) {
    uint16_t aidx = dev->avail->idx;
    dev->avail->ring[aidx % dev->qsz] = head_desc;
    __sync_synchronize();
    dev->avail->idx = (uint16_t)(aidx + 1u);
    __sync_synchronize();

    if (dev->is_modern) {
        *dev->notify_ptr = 0u;
    } else {
        outw((uint16_t)(dev->io_base + 0x10u), 0u);
    }

    for (uint32_t i = 0u; i < 4000000u; i++) {
        __sync_synchronize();
        if (dev->used->idx != dev->last_used) {
            dev->last_used = dev->used->idx;
            return (*dev->status_byte == 0u);
        }
        io_wait();
    }
    return false;
}

static bool vblk_exec_flush(vblk_dev_t *dev) {
    dev->req_hdr->type = VBLK_T_FLUSH;
    dev->req_hdr->reserved = 0u;
    dev->req_hdr->sector = 0ULL;
    *dev->status_byte = 0xFFu;

    dev->desc[0].addr  = (uint64_t)(uintptr_t)dev->req_hdr;
    dev->desc[0].len   = sizeof(vblk_req_hdr_t);
    dev->desc[0].flags = 1u;
    dev->desc[0].next  = 1u;

    dev->desc[1].addr  = (uint64_t)(uintptr_t)dev->status_byte;
    dev->desc[1].len   = 1u;
    dev->desc[1].flags = 2u;
    dev->desc[1].next  = 0u;
    return vblk_submit_wait(dev, 0u);
}

static bool vblk_exec_sg(vblk_dev_t *dev, uint32_t type, uint64_t sector, void *buf,
                         uint64_t count, uint64_t *out_done_sectors) {
    if (!dev || !buf || count == 0ULL || dev->qsz < 3u) return false;
    bool is_read = (type == VBLK_T_IN);
    uint64_t max_bytes64 = (count > (uint64_t)(SIZE_MAX / 512u))
        ? (uint64_t)((SIZE_MAX / 512u) * 512u) : (count * 512ULL);
    size_t max_bytes = (size_t)max_bytes64;
    if (max_bytes < 512u) return false;

    uint16_t max_data_segs = (uint16_t)(dev->qsz - 2u);
    uint16_t seg_cnt = 0u;
    size_t mapped_bytes = 0u;
    uint8_t *bounce = NULL;

    for (size_t off = 0u; off < max_bytes && seg_cnt < max_data_segs; ) {
        uint64_t pa = 0ULL;
        size_t run = 0u;
        if (!block_dev_next_phys_run(buf, off, max_bytes, is_read, &pa, &run) || run == 0u) {
            break;
        }
        uint32_t chunk = (run > 0xFFFFFFFFULL) ? 0xFFFFFE00u : (uint32_t)run;
        uint16_t idx = (uint16_t)(1u + seg_cnt);
        dev->desc[idx].addr  = pa;
        dev->desc[idx].len   = chunk;
        dev->desc[idx].flags = (uint16_t)(1u | (is_read ? 2u : 0u));
        dev->desc[idx].next  = (uint16_t)(idx + 1u);
        seg_cnt++;
        off += chunk;
        mapped_bytes = off;
    }

    size_t xfer_bytes = (mapped_bytes / 512u) * 512u;
    if (xfer_bytes == 0u || seg_cnt == 0u) {
        size_t b_try = max_bytes;
        while (b_try >= 512u) {
            bounce = (uint8_t *)kmalloc(b_try);
            if (bounce) break;
            if (b_try == 512u) break;
            b_try = ((b_try / 1024u) * 512u);
            if (b_try < 512u) b_try = 512u;
        }
        if (!bounce) return false;
        if (!is_read) memcpy(bounce, buf, b_try);
        seg_cnt = 0u;
        size_t off = 0u;
        while (off < b_try && seg_cnt < max_data_segs) {
            uint64_t pa = 0ULL;
            size_t run = 0u;
            if (!block_dev_next_phys_run(bounce, off, b_try, true, &pa, &run) || run == 0u) {
                break;
            }
            uint32_t chunk = (run > 0xFFFFFFFFULL) ? 0xFFFFFE00u : (uint32_t)run;
            uint16_t idx = (uint16_t)(1u + seg_cnt);
            dev->desc[idx].addr  = pa;
            dev->desc[idx].len   = chunk;
            dev->desc[idx].flags = (uint16_t)(1u | (is_read ? 2u : 0u));
            dev->desc[idx].next  = (uint16_t)(idx + 1u);
            seg_cnt++;
            off += chunk;
        }
        xfer_bytes = (off / 512u) * 512u;
        if (xfer_bytes == 0u || seg_cnt == 0u) {
            kfree(bounce);
            return false;
        }
    }

    /* Trim final segment length if mapped_bytes landed mid-sector. */
    if (!bounce && xfer_bytes < mapped_bytes) {
        size_t trim = mapped_bytes - xfer_bytes;
        while (trim > 0u && seg_cnt > 0u) {
            uint16_t idx = (uint16_t)(1u + seg_cnt - 1u);
            if (dev->desc[idx].len > trim) {
                dev->desc[idx].len -= (uint32_t)trim;
                trim = 0u;
            } else {
                trim -= dev->desc[idx].len;
                seg_cnt--;
            }
        }
        if (seg_cnt == 0u) return false;
    }

    dev->req_hdr->type = type;
    dev->req_hdr->reserved = 0u;
    dev->req_hdr->sector = sector;
    *dev->status_byte = 0xFFu;

    dev->desc[0].addr  = (uint64_t)(uintptr_t)dev->req_hdr;
    dev->desc[0].len   = sizeof(vblk_req_hdr_t);
    dev->desc[0].flags = 1u; /* NEXT */
    dev->desc[0].next  = 1u;

    uint16_t st_idx = (uint16_t)(1u + seg_cnt);
    dev->desc[st_idx - 1u].next = st_idx;
    dev->desc[st_idx].addr  = (uint64_t)(uintptr_t)dev->status_byte;
    dev->desc[st_idx].len   = 1u;
    dev->desc[st_idx].flags = 2u; /* WRITE */
    dev->desc[st_idx].next  = 0u;

    bool ok = vblk_submit_wait(dev, 0u);
    if (ok && bounce && is_read) {
        memcpy(buf, bounce, xfer_bytes);
    }
    if (bounce) {
        kfree(bounce);
    }
    if (ok && out_done_sectors) {
        *out_done_sectors = (uint64_t)(xfer_bytes / 512u);
    }
    return ok;
}

static bool vblk_rw_sectors(block_device_t *bdev, uint64_t lba, uint64_t count, void *buf, bool is_write) {
    if (!bdev || !buf || count == 0ULL) return false;
    uint32_t idx = (uint32_t)(uintptr_t)bdev->priv_data;
    if (idx >= s_vblk_count) return false;
    vblk_dev_t *dev = &s_vblk_devs[idx];
    if (count > dev->total_sectors || lba > dev->total_sectors - count) return false;

    uint8_t *ptr = (uint8_t *)buf;
    uint64_t rem = count;
    uint64_t cur_lba = lba;

    spin_lock_nopreempt(&dev->lock);
    while (rem > 0ULL) {
        uint64_t done = 0ULL;
        if (!vblk_exec_sg(dev, is_write ? VBLK_T_OUT : VBLK_T_IN, cur_lba, ptr, rem, &done) || done == 0ULL) {
            spin_unlock_nopreempt(&dev->lock);
            return false;
        }
        ptr += (size_t)done * 512u;
        cur_lba += done;
        rem -= done;
    }
    spin_unlock_nopreempt(&dev->lock);
    return true;
}

static bool vblk_bdev_read(block_device_t *bdev, uint64_t lba, uint64_t count, void *buf) {
    return vblk_rw_sectors(bdev, lba, count, buf, false);
}

static bool vblk_bdev_write(block_device_t *bdev, uint64_t lba, uint64_t count, const void *buf) {
    return vblk_rw_sectors(bdev, lba, count, (void *)(uintptr_t)buf, true);
}

static bool vblk_bdev_flush(block_device_t *bdev) {
    if (!bdev) return false;
    uint32_t idx = (uint32_t)(uintptr_t)bdev->priv_data;
    if (idx >= s_vblk_count) return false;
    vblk_dev_t *dev = &s_vblk_devs[idx];
    spin_lock_nopreempt(&dev->lock);
    bool ok = vblk_exec_flush(dev);
    spin_unlock_nopreempt(&dev->lock);
    return ok;
}

static const block_device_ops_t s_vblk_ops = {
    .read_sectors  = vblk_bdev_read,
    .write_sectors = vblk_bdev_write,
    .flush         = vblk_bdev_flush,
    .ioctl         = NULL
};

static void *vblk_map_cap(const pci_device_t *pdev, uint8_t cap_off) {
    uint8_t bar_idx = pci_read_byte(pdev->bus, pdev->slot, pdev->func, (uint8_t)(cap_off + 4u));
    if (bar_idx >= pdev->bar_count || pci_bar_is_io(pdev, bar_idx)) return NULL;
    uint64_t base = pci_get_bar_addr(pdev, bar_idx);
    if (base == 0ULL) return NULL;
    uint32_t off = pci_read_dword(pdev->bus, pdev->slot, pdev->func, (uint8_t)(cap_off + 8u));
    uint32_t len = pci_read_dword(pdev->bus, pdev->slot, pdev->func, (uint8_t)(cap_off + 12u));
    return pci_map_bar(base + (uint64_t)off, len ? (size_t)len : 4096u);
}

static bool vblk_setup_device(const pci_device_t *pdev, vblk_dev_t *out) {
    memset(out, 0, sizeof(*out));
    pci_enable_bus_mastering(pdev);

    uint16_t pci_st = pci_read_word(pdev->bus, pdev->slot, pdev->func, 0x06u);
    volatile vblk_common_cfg_t *common = NULL;
    volatile uint8_t *notify_base = NULL;
    uint32_t notify_mult = 0u;
    volatile uint8_t *dev_cfg = NULL;

    if (pci_st & 0x0010u) {
        uint8_t *visited_caps = NULL;
        size_t visited_cnt = 0u;
        size_t visited_cap = 0u;
        uint8_t cap_off = (uint8_t)(pci_read_byte(pdev->bus, pdev->slot, pdev->func, 0x34u) & 0xFCu);
        while (cap_off >= 0x40u) {
            bool seen = false;
            for (size_t vi = 0u; vi < visited_cnt; vi++) {
                if (visited_caps[vi] == cap_off) { seen = true; break; }
            }
            if (seen) break;
            if (!kgrow_array((void **)&visited_caps, &visited_cap, visited_cnt + 1u, sizeof(uint8_t), 8u)) break;
            visited_caps[visited_cnt++] = cap_off;

            uint8_t id   = pci_read_byte(pdev->bus, pdev->slot, pdev->func, cap_off);
            uint8_t next = (uint8_t)(pci_read_byte(pdev->bus, pdev->slot, pdev->func, (uint8_t)(cap_off + 1u)) & 0xFCu);
            uint8_t clen = pci_read_byte(pdev->bus, pdev->slot, pdev->func, (uint8_t)(cap_off + 2u));
            if (id == 0x09u && clen >= 16u) {
                uint8_t ctype = pci_read_byte(pdev->bus, pdev->slot, pdev->func, (uint8_t)(cap_off + 3u));
                if (ctype == VBLK_CAP_COMMON && !common) {
                    common = (volatile vblk_common_cfg_t *)vblk_map_cap(pdev, cap_off);
                } else if (ctype == VBLK_CAP_NOTIFY && !notify_base && clen >= 20u) {
                    notify_base = (volatile uint8_t *)vblk_map_cap(pdev, cap_off);
                    notify_mult = pci_read_dword(pdev->bus, pdev->slot, pdev->func, (uint8_t)(cap_off + 16u));
                } else if (ctype == VBLK_CAP_DEVICE && !dev_cfg) {
                    dev_cfg = (volatile uint8_t *)vblk_map_cap(pdev, cap_off);
                }
            }
            cap_off = next;
        }
        if (visited_caps) kfree(visited_caps);
    }

    uint16_t qsz = 0u;
    uint64_t sectors = 0ULL;
    bool modern = (common != NULL && notify_base != NULL && dev_cfg != NULL);

    if (modern) {
        common->device_status = 0u;
        __sync_synchronize();
        common->device_status = 1u | 2u; /* ACK | DRIVER */
        __sync_synchronize();

        common->device_feature_select = 0u;
        uint32_t f_lo = common->device_feature;
        common->driver_feature_select = 0u;
        common->driver_feature = f_lo & ((1u << 6) | (1u << 9)); /* BLK_SIZE | FLUSH */
        common->device_feature_select = 1u;
        uint32_t f_hi = common->device_feature;
        common->driver_feature_select = 1u;
        common->driver_feature = f_hi & 1u; /* VERSION_1 */
        __sync_synchronize();

        common->device_status = 1u | 2u | 8u; /* FEATURES_OK */
        __sync_synchronize();
        if ((common->device_status & 8u) == 0u) return false;

        common->queue_select = 0u;
        __sync_synchronize();
        qsz = common->queue_size;
        if (qsz < 4u) return false;
        out->is_modern = true;
        out->common = common;
        out->notify_ptr = (volatile uint16_t *)(notify_base + (uint32_t)common->queue_notify_off * notify_mult);
        out->dev_cfg = dev_cfg;

        uint32_t cap_lo = *(volatile uint32_t *)(dev_cfg + 0x00u);
        uint32_t cap_hi = *(volatile uint32_t *)(dev_cfg + 0x04u);
        sectors = (uint64_t)cap_lo | ((uint64_t)cap_hi << 32);
    } else {
        if (!pci_bar_is_io(pdev, 0u)) return false;
        uint16_t io = (uint16_t)pci_get_bar_addr(pdev, 0u);
        if (io == 0u) return false;
        outw((uint16_t)(io + 0x12u), 0u);
        outb((uint16_t)(io + 0x12u), 0u);
        outb((uint16_t)(io + 0x12u), 1u | 2u);
        uint32_t f = inl(io + 0x00u);
        outl(io + 0x04u, f & ((1u << 6) | (1u << 9)));
        outw((uint16_t)(io + 0x0Eu), 0u);
        qsz = inw((uint16_t)(io + 0x0Cu));
        if (qsz < 4u) return false;
        out->is_modern = false;
        out->io_base = io;

        uint32_t cap_lo = inl((uint16_t)(io + 0x14u));
        uint32_t cap_hi = inl((uint16_t)(io + 0x18u));
        sectors = (uint64_t)cap_lo | ((uint64_t)cap_hi << 32);
    }

    if (sectors == 0ULL) return false;

    uint32_t desc_bytes = (uint32_t)qsz * (uint32_t)sizeof(vblk_desc_t);
    uint32_t avail_bytes = 6u + (uint32_t)qsz * 2u;
    uint32_t avail_off = desc_bytes;
    uint32_t used_off = (avail_off + avail_bytes + 4095u) & ~4095u;
    uint32_t used_bytes = 6u + (uint32_t)qsz * (uint32_t)sizeof(vblk_used_elem_t);
    uint32_t ring_total = (used_off + used_bytes + 4095u) & ~4095u;

    uint8_t *ring_va = (uint8_t *)memory_map_alloc(ring_total, 4096u);
    void *meta_pg = memory_page_alloc();
    if (!ring_va || !meta_pg) {
        if (meta_pg) memory_page_free(meta_pg);
        return false;
    }
    memset(ring_va, 0, ring_total);
    memset(meta_pg, 0, 4096u);

    out->qsz = qsz;
    out->desc = (vblk_desc_t *)ring_va;
    out->avail = (vblk_avail_t *)(ring_va + avail_off);
    out->used = (vblk_used_t *)(ring_va + used_off);
    out->avail->flags = 1u; /* NO_INT */
    out->req_hdr = (vblk_req_hdr_t *)meta_pg;
    out->status_byte = (uint8_t *)meta_pg + 64u;
    out->total_sectors = sectors;
    spinlock_init(&out->lock);

    uint64_t rphys = (uint64_t)(uintptr_t)ring_va;
    if (out->is_modern) {
        out->common->queue_msix_vector = 0xFFFFu;
        out->common->queue_desc_lo   = (uint32_t)rphys;
        out->common->queue_desc_hi   = (uint32_t)(rphys >> 32);
        out->common->queue_driver_lo = (uint32_t)(rphys + avail_off);
        out->common->queue_driver_hi = (uint32_t)((rphys + avail_off) >> 32);
        out->common->queue_device_lo = (uint32_t)(rphys + used_off);
        out->common->queue_device_hi = (uint32_t)((rphys + used_off) >> 32);
        __sync_synchronize();
        out->common->queue_enable = 1u;
        __sync_synchronize();
        out->common->device_status = 1u | 2u | 8u | 4u; /* DRIVER_OK */
    } else {
        outl((uint16_t)(out->io_base + 0x08u), (uint32_t)(rphys >> 12));
        __sync_synchronize();
        outb((uint16_t)(out->io_base + 0x12u), 1u | 2u | 4u); /* DRIVER_OK */
    }
    return true;
}

void virtio_blk_init(void) {
    if (pci_get_count() == 0u) pci_scan_all(NULL, NULL);
    uint32_t pcnt = pci_get_count();

    for (uint32_t i = 0u; i < pcnt; i++) {
        const pci_device_t *pdev = pci_get_device(i);
        if (!pdev || pdev->vendor_id != VBLK_VENDOR_ID) continue;
        if (pdev->device_id != VBLK_DEV_LEGACY && pdev->device_id != VBLK_DEV_MODERN) continue;

        if (s_vblk_count >= s_vblk_cap) {
            uint32_t nc = s_vblk_cap ? (s_vblk_cap * 2u) : 4u;
            vblk_dev_t *na = (vblk_dev_t *)krealloc(s_vblk_devs, (size_t)nc * sizeof(vblk_dev_t));
            if (!na) return;
            s_vblk_devs = na;
            s_vblk_cap = nc;
        }

        uint32_t dev_idx = s_vblk_count;
        if (!vblk_setup_device(pdev, &s_vblk_devs[dev_idx])) continue;
        s_vblk_count++;

        vblk_dev_t *d = &s_vblk_devs[dev_idx];
        uint8_t *mbr_buf = (uint8_t *)kmalloc(512u);
        uint64_t mbr_done = 0ULL;
        spin_lock_nopreempt(&d->lock);
        bool has_mbr = (mbr_buf != NULL &&
                        vblk_exec_sg(d, VBLK_T_IN, 0ULL, mbr_buf, 1ULL, &mbr_done) &&
                        mbr_done == 1ULL &&
                        mbr_buf[510] == 0x55u && mbr_buf[511] == 0xAAu);
        spin_unlock_nopreempt(&d->lock);
        if (mbr_buf) kfree(mbr_buf);

        size_t name_cap = 16u;
        for (uint32_t tmp = dev_idx; tmp >= 10u; tmp /= 10u) name_cap++;
        char *name_buf = (char *)kmalloc(name_cap);
        if (name_buf) {
            snprintf(name_buf, name_cap, "vblk%u", dev_idx);
        }

        block_device_t bdev;
        memset(&bdev, 0, sizeof(bdev));
        bdev.name = name_buf ? name_buf : "vblk";
        bdev.total_sectors = d->total_sectors;
        bdev.sector_size = 512u;
        bdev.flags = has_mbr ? BLOCK_DEV_BOOTABLE : 0u;
        bdev.ops = &s_vblk_ops;
        bdev.priv_data = (void *)(uintptr_t)dev_idx;
        block_dev_register(&bdev);

        printf("[virtio_blk] Registered '%s' (%llu sectors, %s%s)\n",
               bdev.name, (unsigned long long)d->total_sectors,
               d->is_modern ? "modern" : "legacy",
               has_mbr ? ", bootable" : "");
        if (name_buf) kfree(name_buf);
    }
}

uint32_t virtio_blk_get_device_count(void) {
    return s_vblk_count;
}
