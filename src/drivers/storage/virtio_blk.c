#include <driver/storage/virtio_blk.h>
#include <driver/storage/block_dev.h>
#include <driver/pci.h>
#include <kernel/smp.h>
#include <memory/address_space.h>
#include <memory/kmalloc.h>
#include <memory/memory_map.h>
#include <system/timer.h>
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

#define VMMIO_BASE_SCAN     0xFEB00000u
#define VMMIO_STRIDE        0x00000200u
#define VMMIO_MAX_SLOTS     32u
#define VMMIO_MAGIC         0x74726976u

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
    bool is_mmio;
    bool dead;
    bool has_flush;
    uint16_t io_base;
    volatile uint8_t *mmio_base;
    uint32_t mmio_version;
    volatile vblk_common_cfg_t *common;
    volatile uint16_t *notify_ptr;
    volatile uint8_t *dev_cfg;

    uint16_t qsz;
    uint16_t last_used;
    vblk_desc_t *desc;
    vblk_avail_t *avail;
    vblk_used_t *used;

    vblk_req_hdr_t *req_hdr;
    uint64_t req_hdr_pa;
    uint8_t *status_byte;
    uint64_t status_byte_pa;
    uint32_t blk_size;
    uint64_t total_sectors;
    spinlock_t lock;
} vblk_dev_t;

static vblk_dev_t *s_vblk_devs = NULL;
static uint32_t s_vblk_count = 0u;
static uint32_t s_vblk_cap = 0u;
static volatile int s_vblk_initialized = 0;

static inline uint64_t vblk_v2p(const void *p) {
    if (!p) return 0ULL;
    return (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)p, false);
}

static void vblk_reset_and_quarantine(vblk_dev_t *dev) {
    if (dev->is_mmio && dev->mmio_base) {
        *(volatile uint32_t *)(dev->mmio_base + 0x70u) = 0u;
        for (;;) {
            uint32_t st = *(volatile uint32_t *)(dev->mmio_base + 0x70u);
            if (st == 0u || st == 0xFFFFFFFFu) break;
            __asm__ volatile("pause");
        }
    } else if (dev->is_modern && dev->common) {
        dev->common->device_status = 0u;
        for (;;) {
            uint8_t st = dev->common->device_status;
            if (st == 0u || st == 0xFFu) break;
            __asm__ volatile("pause");
        }
    } else if (!dev->is_modern) {
        outb((uint16_t)(dev->io_base + 0x12u), 0u);
    }
    dev->dead = true;
}

static bool vblk_submit_wait(vblk_dev_t *dev, uint16_t head_desc, bool *out_timed_out) {
    if (out_timed_out) *out_timed_out = false;
    if (dev->dead) return false;
    uint16_t aidx = dev->avail->idx;
    dev->avail->ring[aidx & (uint16_t)(dev->qsz - 1u)] = head_desc;
    __sync_synchronize();
    dev->avail->idx = (uint16_t)(aidx + 1u);
    __sync_synchronize();

    if (dev->is_mmio) {
        *(volatile uint32_t *)(dev->mmio_base + 0x50u) = 0u;
    } else if (dev->is_modern) {
        *dev->notify_ptr = 0u;
    } else {
        outw((uint16_t)(dev->io_base + 0x10u), 0u);
    }

    for (;;) {
        __sync_synchronize();
        if (dev->used->idx != dev->last_used) {
            dev->last_used = dev->used->idx;
            return (*dev->status_byte == 0u);
        }
        uint32_t st = dev->is_mmio
            ? *(volatile uint32_t *)(dev->mmio_base + 0x70u)
            : (dev->is_modern ? (uint32_t)dev->common->device_status
                              : (uint32_t)inb((uint16_t)(dev->io_base + 0x12u)));
        if (st == 0xFFFFFFFFu || (!dev->is_mmio && st == 0xFFu) || (st & 0x40u) != 0u) {
            vblk_reset_and_quarantine(dev);
            return false;
        }
        __asm__ volatile("pause");
    }
}

static bool vblk_exec_flush(vblk_dev_t *dev) {
    if (dev->dead) return false;
    if (!dev->has_flush) return true;
    dev->req_hdr->type = VBLK_T_FLUSH;
    dev->req_hdr->reserved = 0u;
    dev->req_hdr->sector = 0ULL;
    *dev->status_byte = 0xFFu;

    dev->desc[0].addr  = dev->req_hdr_pa;
    dev->desc[0].len   = sizeof(vblk_req_hdr_t);
    dev->desc[0].flags = 1u;
    dev->desc[0].next  = 1u;

    dev->desc[1].addr  = dev->status_byte_pa;
    dev->desc[1].len   = 1u;
    dev->desc[1].flags = 2u;
    dev->desc[1].next  = 0u;
    return vblk_submit_wait(dev, 0u, NULL);
}

static bool vblk_exec_sg(vblk_dev_t *dev, uint32_t type, uint64_t sector, void *buf,
                         uint64_t count, uint64_t *out_done_sectors) {
    if (!dev || !buf || count == 0ULL || dev->qsz < 3u) return false;
    uint32_t align = (dev->blk_size >= 512u && (dev->blk_size % 512u) == 0u) ? dev->blk_size : 512u;
    uint32_t max_chunk = 0xFFFFFFFFu - (0xFFFFFFFFu % align);
    bool is_read = (type == VBLK_T_IN);
    uint64_t max_bytes64 = (count > (uint64_t)(SIZE_MAX / 512u))
        ? (uint64_t)((SIZE_MAX / align) * align) : (count * 512ULL);
    size_t max_bytes = ((size_t)max_bytes64 / align) * align;
    if (max_bytes < align) return false;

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
        uint64_t run64 = (uint64_t)run;
        uint32_t chunk = (run64 > 0xFFFFFFFFULL) ? max_chunk : (uint32_t)run64;
        uint16_t idx = (uint16_t)(1u + seg_cnt);
        dev->desc[idx].addr  = pa;
        dev->desc[idx].len   = chunk;
        dev->desc[idx].flags = (uint16_t)(1u | (is_read ? 2u : 0u));
        dev->desc[idx].next  = (uint16_t)(idx + 1u);
        seg_cnt++;
        off += chunk;
        mapped_bytes = off;
    }

    size_t xfer_bytes = (mapped_bytes / align) * align;
    size_t off_total = mapped_bytes;
    if (xfer_bytes == 0u || seg_cnt == 0u) {
        size_t b_try = max_bytes;
        while (b_try >= align) {
            bounce = (uint8_t *)kmalloc(b_try);
            if (bounce) break;
            if (b_try == align) break;
            b_try = ((b_try / 2u) / align) * align;
            if (b_try < align) b_try = align;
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
            uint64_t run64 = (uint64_t)run;
            uint32_t chunk = (run64 > 0xFFFFFFFFULL) ? max_chunk : (uint32_t)run64;
            uint16_t idx = (uint16_t)(1u + seg_cnt);
            dev->desc[idx].addr  = pa;
            dev->desc[idx].len   = chunk;
            dev->desc[idx].flags = (uint16_t)(1u | (is_read ? 2u : 0u));
            dev->desc[idx].next  = (uint16_t)(idx + 1u);
            seg_cnt++;
            off += chunk;
        }
        off_total = off;
        xfer_bytes = (off / align) * align;
        if (xfer_bytes == 0u || seg_cnt == 0u) {
            kfree(bounce);
            return false;
        }
    }

    /* Trim final segment length if mapped_bytes landed mid-block (direct or bounce). */
    size_t built_bytes = bounce ? off_total : mapped_bytes;
    if (xfer_bytes < built_bytes) {
        size_t trim = built_bytes - xfer_bytes;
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
        if (seg_cnt == 0u) {
            if (bounce) kfree(bounce);
            return false;
        }
    }

    dev->req_hdr->type = type;
    dev->req_hdr->reserved = 0u;
    dev->req_hdr->sector = sector;
    *dev->status_byte = 0xFFu;

    dev->desc[0].addr  = dev->req_hdr_pa;
    dev->desc[0].len   = sizeof(vblk_req_hdr_t);
    dev->desc[0].flags = 1u; /* NEXT */
    dev->desc[0].next  = 1u;

    uint16_t st_idx = (uint16_t)(1u + seg_cnt);
    dev->desc[st_idx - 1u].next = st_idx;
    dev->desc[st_idx].addr  = dev->status_byte_pa;
    dev->desc[st_idx].len   = 1u;
    dev->desc[st_idx].flags = 2u; /* WRITE */
    dev->desc[st_idx].next  = 0u;

    bool timed_out = false;
    bool ok = vblk_submit_wait(dev, 0u, &timed_out);
    if (ok && bounce && is_read) {
        memcpy(buf, bounce, xfer_bytes);
    }
    if (bounce && (!timed_out || dev->dead)) {
        kfree(bounce);
    }
    if (ok && out_done_sectors) {
        *out_done_sectors = (uint64_t)(xfer_bytes / 512u);
    }
    return ok;
}

static bool vblk_rw_sectors_locked(vblk_dev_t *dev, uint64_t lba, uint64_t count, void *buf, bool is_write) {
    if (!dev || !buf || count == 0ULL) return false;
    if (dev->blk_size < 512u || (dev->blk_size % 512u) != 0u) return false;
    if (count > dev->total_sectors || lba > dev->total_sectors - count) return false;

    uint32_t ratio = dev->blk_size / 512u;
    uint8_t *ptr = (uint8_t *)buf;
    uint64_t rem = count;
    uint64_t cur_lba = lba;

    if (ratio == 1u) {
        while (rem > 0ULL) {
            uint64_t done = 0ULL;
            if (!vblk_exec_sg(dev, is_write ? VBLK_T_OUT : VBLK_T_IN, cur_lba, ptr, rem, &done) || done == 0ULL) {
                return false;
            }
            ptr += (size_t)done * 512u;
            cur_lba += done;
            rem -= done;
        }
        return true;
    }

    uint8_t *tmp = (uint8_t *)kmalloc(dev->blk_size);
    if (!tmp) return false;

    bool ok = true;
    while (rem > 0ULL) {
        uint64_t sub = cur_lba % (uint64_t)ratio;
        if (sub == 0ULL && rem >= (uint64_t)ratio) {
            uint64_t aligned_rem = (rem / (uint64_t)ratio) * (uint64_t)ratio;
            uint64_t done = 0ULL;
            if (!vblk_exec_sg(dev, is_write ? VBLK_T_OUT : VBLK_T_IN, cur_lba, ptr, aligned_rem, &done) ||
                done == 0ULL || (done % (uint64_t)ratio) != 0ULL) {
                ok = false;
                break;
            }
            ptr += (size_t)done * 512u;
            cur_lba += done;
            rem -= done;
        } else {
            uint64_t base_lba = cur_lba - sub;
            if (base_lba > dev->total_sectors || dev->total_sectors - base_lba < (uint64_t)ratio) {
                ok = false;
                break;
            }
            uint64_t slices = (uint64_t)ratio - sub;
            if (slices > rem) slices = rem;
            uint64_t done = 0ULL;
            if (!vblk_exec_sg(dev, VBLK_T_IN, base_lba, tmp, (uint64_t)ratio, &done) ||
                done != (uint64_t)ratio) {
                ok = false;
                break;
            }
            size_t boff = (size_t)sub * 512u;
            size_t blen = (size_t)slices * 512u;
            if (is_write) {
                memcpy(tmp + boff, ptr, blen);
                done = 0ULL;
                if (!vblk_exec_sg(dev, VBLK_T_OUT, base_lba, tmp, (uint64_t)ratio, &done) ||
                    done != (uint64_t)ratio) {
                    ok = false;
                    break;
                }
            } else {
                memcpy(ptr, tmp + boff, blen);
            }
            ptr += blen;
            cur_lba += slices;
            rem -= slices;
        }
    }
    kfree(tmp);
    return ok;
}

static bool vblk_rw_sectors(block_device_t *bdev, uint64_t lba, uint64_t count, void *buf, bool is_write) {
    if (!bdev || !buf || count == 0ULL) return false;
    uint32_t idx = (uint32_t)(uintptr_t)bdev->priv_data;
    if (idx >= s_vblk_count) return false;
    vblk_dev_t *dev = &s_vblk_devs[idx];

    spin_lock_nopreempt(&dev->lock);
    bool ok = vblk_rw_sectors_locked(dev, lba, count, buf, is_write);
    spin_unlock_nopreempt(&dev->lock);
    return ok;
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

static void *vblk_map_cap(const pci_device_t *pdev, uint8_t cap_off, uint32_t *out_len) {
    if (out_len) *out_len = 0u;
    if (cap_off > 0xECu) return NULL;
    uint8_t bar_idx = pci_read_byte(pdev->bus, pdev->slot, pdev->func, (uint8_t)(cap_off + 4u));
    if (bar_idx >= pdev->bar_count || pci_bar_is_io(pdev, bar_idx)) return NULL;
    uint64_t base = pci_get_bar_addr(pdev, bar_idx);
    uint64_t bar_sz = pci_get_bar_size(pdev, bar_idx);
    if (base == 0ULL) return NULL;
    uint32_t off = pci_read_dword(pdev->bus, pdev->slot, pdev->func, (uint8_t)(cap_off + 8u));
    uint32_t len = pci_read_dword(pdev->bus, pdev->slot, pdev->func, (uint8_t)(cap_off + 12u));
    if (bar_sz != 0ULL && ((uint64_t)off >= bar_sz || (uint64_t)len > bar_sz - (uint64_t)off)) return NULL;
    if (base > UINT64_MAX - (uint64_t)off) return NULL;
    uint32_t map_len = len ? len : 4096u;
    void *ptr = pci_map_bar(base + (uint64_t)off, (size_t)map_len);
    if (ptr && out_len) *out_len = map_len;
    return ptr;
}

static bool vblk_setup_device(const pci_device_t *pdev, vblk_dev_t *out) {
    memset(out, 0, sizeof(*out));
    pci_enable_bus_mastering(pdev);

    uint16_t pci_st = pci_read_word(pdev->bus, pdev->slot, pdev->func, 0x06u);
    volatile vblk_common_cfg_t *common = NULL;
    volatile uint8_t *notify_base = NULL;
    uint32_t notify_len = 0u;
    uint32_t notify_mult = 0u;
    volatile uint8_t *dev_cfg = NULL;
    uint32_t dev_cfg_len = 0u;

    if (pci_st & 0x0010u) {
        uint8_t *visited_caps = NULL;
        size_t visited_cnt = 0u;
        size_t visited_cap = 0u;
        uint8_t cap_off = (uint8_t)(pci_read_byte(pdev->bus, pdev->slot, pdev->func, 0x34u) & 0xFCu);
        while (cap_off >= 0x40u && cap_off <= 0xECu) {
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
                    uint32_t cl = 0u;
                    common = (volatile vblk_common_cfg_t *)vblk_map_cap(pdev, cap_off, &cl);
                    if (cl < sizeof(vblk_common_cfg_t)) common = NULL;
                } else if (ctype == VBLK_CAP_NOTIFY && !notify_base && clen >= 20u && cap_off <= 0xE8u) {
                    notify_base = (volatile uint8_t *)vblk_map_cap(pdev, cap_off, &notify_len);
                    notify_mult = pci_read_dword(pdev->bus, pdev->slot, pdev->func, (uint8_t)(cap_off + 16u));
                } else if (ctype == VBLK_CAP_DEVICE && !dev_cfg) {
                    dev_cfg = (volatile uint8_t *)vblk_map_cap(pdev, cap_off, &dev_cfg_len);
                }
            }
            cap_off = next;
        }
        if (visited_caps) kfree(visited_caps);
    }

    uint16_t qsz = 0u;
    uint64_t sectors = 0ULL;
    uint32_t blk_size = 512u;
    bool has_flush = false;
    bool modern = (common != NULL && notify_base != NULL && dev_cfg != NULL && dev_cfg_len >= 8u);

    if (modern) {
        common->device_status = 0u;
        for (;;) {
            uint8_t st = common->device_status;
            if (st == 0u) break;
            if (st == 0xFFu) return false;
            __asm__ volatile("pause");
        }
        common->device_status = 1u | 2u; /* ACK | DRIVER */
        __sync_synchronize();

        common->device_feature_select = 0u;
        uint32_t f_lo = common->device_feature;
        uint32_t drv_lo = 0u;
        bool has_blk_size = (f_lo & (1u << 6)) != 0u;
        if (has_blk_size) drv_lo |= (1u << 6);
        if (f_lo & (1u << 9)) { drv_lo |= (1u << 9); has_flush = true; }
        common->driver_feature_select = 0u;
        common->driver_feature = drv_lo;
        common->device_feature_select = 1u;
        uint32_t f_hi = common->device_feature;
        if ((f_hi & 1u) == 0u) {
            common->device_status = 0x80u;
            return false;
        }
        common->driver_feature_select = 1u;
        common->driver_feature = 1u; /* VERSION_1 */
        __sync_synchronize();

        common->device_status = 1u | 2u | 8u; /* FEATURES_OK */
        __sync_synchronize();
        if ((common->device_status & 8u) == 0u) {
            common->device_status = 0x80u;
            return false;
        }

        common->queue_select = 0u;
        __sync_synchronize();
        qsz = common->queue_size;
        if (qsz < 4u || (qsz & (uint16_t)(qsz - 1u)) != 0u) {
            common->device_status = 0x80u;
            return false;
        }
        uint64_t n_off = (uint64_t)common->queue_notify_off * (uint64_t)notify_mult;
        if (n_off + 2ULL > (uint64_t)notify_len) {
            common->device_status = 0x80u;
            return false;
        }
        out->is_modern = true;
        out->common = common;
        out->notify_ptr = (volatile uint16_t *)(notify_base + (size_t)n_off);
        out->dev_cfg = dev_cfg;

        /* Consistent 64-bit capacity read via config_generation */
        for (uint32_t tries = 0u; tries < 16u; tries++) {
            uint8_t g1 = common->config_generation;
            __sync_synchronize();
            uint32_t cap_lo = *(volatile uint32_t *)(dev_cfg + 0x00u);
            uint32_t cap_hi = *(volatile uint32_t *)(dev_cfg + 0x04u);
            if (has_blk_size && dev_cfg_len >= 0x18u) {
                uint32_t bs = *(volatile uint32_t *)(dev_cfg + 0x14u);
                if (bs >= 512u && (bs % 512u) == 0u && (bs & (bs - 1u)) == 0u) blk_size = bs;
            }
            __sync_synchronize();
            if (g1 == common->config_generation) {
                sectors = (uint64_t)cap_lo | ((uint64_t)cap_hi << 32);
                break;
            }
        }
    } else {
        if (!pci_bar_is_io(pdev, 0u)) return false;
        uint16_t io = (uint16_t)pci_get_bar_addr(pdev, 0u);
        if (io == 0u) return false;
        outb((uint16_t)(io + 0x12u), 0u);
        outb((uint16_t)(io + 0x12u), 1u | 2u);
        uint32_t f = inl(io + 0x00u);
        uint32_t drv_f = 0u;
        if (f & (1u << 6)) drv_f |= (1u << 6);
        if (f & (1u << 9)) { drv_f |= (1u << 9); has_flush = true; }
        outl(io + 0x04u, drv_f);
        outw((uint16_t)(io + 0x0Eu), 0u);
        qsz = inw((uint16_t)(io + 0x0Cu));
        if (qsz < 4u || (qsz & (uint16_t)(qsz - 1u)) != 0u) {
            outb((uint16_t)(io + 0x12u), 0x80u);
            return false;
        }
        out->is_modern = false;
        out->io_base = io;

        uint32_t cap_lo = inl((uint16_t)(io + 0x14u));
        uint32_t cap_hi = inl((uint16_t)(io + 0x18u));
        sectors = (uint64_t)cap_lo | ((uint64_t)cap_hi << 32);
        if (f & (1u << 6)) {
            uint32_t bs = inl((uint16_t)(io + 0x28u));
            if (bs >= 512u && (bs % 512u) == 0u && (bs & (bs - 1u)) == 0u) blk_size = bs;
        }
    }

    if (sectors == 0ULL) {
        if (out->is_modern) out->common->device_status = 0x80u;
        else outb((uint16_t)(out->io_base + 0x12u), 0x80u);
        return false;
    }

    uint32_t desc_bytes = (uint32_t)qsz * (uint32_t)sizeof(vblk_desc_t);
    uint32_t avail_bytes = 6u + (uint32_t)qsz * 2u;
    uint32_t avail_off = desc_bytes;
    uint32_t used_off = (avail_off + avail_bytes + 4095u) & ~4095u;
    uint32_t used_bytes = 6u + (uint32_t)qsz * (uint32_t)sizeof(vblk_used_elem_t);
    uint32_t ring_total = (used_off + used_bytes + 4095u) & ~4095u;

    uint8_t *ring_va = (uint8_t *)memory_pages_alloc_contiguous(ring_total, 4096u);
    void *meta_pg = memory_page_alloc();
    if (!ring_va || !meta_pg) {
        if (ring_va) {
            for (uint32_t off = 0u; off < ring_total; off += 4096u) {
                memory_page_free(ring_va + off);
            }
        }
        if (meta_pg) memory_page_free(meta_pg);
        if (out->is_modern) out->common->device_status = 0x80u;
        else outb((uint16_t)(out->io_base + 0x12u), 0x80u);
        return false;
    }
    uint64_t rphys = vblk_v2p(ring_va);
    uint64_t mphys = vblk_v2p(meta_pg);
    if (rphys == 0ULL || mphys == 0ULL || (!out->is_modern && (rphys >> 12) >= 0x100000000ULL)) {
        for (uint32_t off = 0u; off < ring_total; off += 4096u) {
            memory_page_free(ring_va + off);
        }
        memory_page_free(meta_pg);
        if (out->is_modern) out->common->device_status = 0x80u;
        else outb((uint16_t)(out->io_base + 0x12u), 0x80u);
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
    out->req_hdr_pa = mphys;
    out->status_byte = (uint8_t *)meta_pg + 64u;
    out->status_byte_pa = mphys + 64ULL;
    out->has_flush = has_flush;
    out->blk_size = blk_size;
    out->total_sectors = sectors;
    spinlock_init(&out->lock);

    /* Disable legacy INTx since driver polls NO_INT */
    uint16_t pcmd = pci_read_word(pdev->bus, pdev->slot, pdev->func, 0x04u);
    pci_write_word(pdev->bus, pdev->slot, pdev->func, 0x04u, (uint16_t)(pcmd | (1u << 10)));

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

static bool vblk_setup_mmio(uint32_t phys_base, vblk_dev_t *out) {
    volatile uint8_t *base = (volatile uint8_t *)pci_map_bar((uint64_t)phys_base, VMMIO_STRIDE);
    if (!base) return false;
    if (*(volatile uint32_t *)(base + 0x000u) != VMMIO_MAGIC) return false;
    if (*(volatile uint32_t *)(base + 0x008u) != 2u) return false;
    uint32_t ver = *(volatile uint32_t *)(base + 0x004u);
    if (ver != 1u && ver != 2u) return false;

    memset(out, 0, sizeof(*out));
    *(volatile uint32_t *)(base + 0x070u) = 0u;
    for (;;) {
        uint32_t st = *(volatile uint32_t *)(base + 0x070u);
        if (st == 0u) break;
        if (st == 0xFFFFFFFFu) return false;
        __asm__ volatile("pause");
    }
    *(volatile uint32_t *)(base + 0x070u) = 1u | 2u; /* ACK | DRIVER */
    __sync_synchronize();

    *(volatile uint32_t *)(base + 0x014u) = 0u;
    uint32_t f_lo = *(volatile uint32_t *)(base + 0x010u);
    uint32_t drv_lo = 0u;
    bool has_blk_size = (f_lo & (1u << 6)) != 0u;
    bool has_flush = (f_lo & (1u << 9)) != 0u;
    if (has_blk_size) drv_lo |= (1u << 6);
    if (has_flush) drv_lo |= (1u << 9);
    *(volatile uint32_t *)(base + 0x024u) = 0u;
    *(volatile uint32_t *)(base + 0x020u) = drv_lo;

    uint32_t blk_size = 512u;
    if (has_blk_size) {
        uint32_t bs = *(volatile uint32_t *)(base + 0x114u);
        if (bs >= 512u && (bs % 512u) == 0u && (bs & (bs - 1u)) == 0u) blk_size = bs;
    }

    if (ver == 2u) {
        *(volatile uint32_t *)(base + 0x014u) = 1u;
        uint32_t f_hi = *(volatile uint32_t *)(base + 0x010u);
        if ((f_hi & 1u) == 0u) {
            *(volatile uint32_t *)(base + 0x070u) = 0x80u;
            return false;
        }
        *(volatile uint32_t *)(base + 0x024u) = 1u;
        *(volatile uint32_t *)(base + 0x020u) = 1u;
        __sync_synchronize();
        *(volatile uint32_t *)(base + 0x070u) = 1u | 2u | 8u; /* FEATURES_OK */
        __sync_synchronize();
        if ((*(volatile uint32_t *)(base + 0x070u) & 8u) == 0u) {
            *(volatile uint32_t *)(base + 0x070u) = 0x80u;
            return false;
        }
    } else {
        *(volatile uint32_t *)(base + 0x028u) = 4096u;
    }

    uint32_t cap_lo = *(volatile uint32_t *)(base + 0x100u);
    uint32_t cap_hi = *(volatile uint32_t *)(base + 0x104u);
    uint64_t sectors = (uint64_t)cap_lo | ((uint64_t)cap_hi << 32);
    if (sectors == 0ULL) {
        *(volatile uint32_t *)(base + 0x070u) = 0x80u;
        return false;
    }

    *(volatile uint32_t *)(base + 0x030u) = 0u;
    uint32_t qmax = *(volatile uint32_t *)(base + 0x034u);
    if (qmax < 4u) {
        *(volatile uint32_t *)(base + 0x070u) = 0x80u;
        return false;
    }
    uint16_t qsz = 1u;
    while ((uint32_t)(qsz * 2u) <= qmax && qsz < 128u) qsz = (uint16_t)(qsz * 2u);

    uint32_t desc_bytes = (uint32_t)qsz * (uint32_t)sizeof(vblk_desc_t);
    uint32_t avail_bytes = 6u + (uint32_t)qsz * 2u;
    uint32_t avail_off = desc_bytes;
    uint32_t used_off = (avail_off + avail_bytes + 4095u) & ~4095u;
    uint32_t used_bytes = 6u + (uint32_t)qsz * (uint32_t)sizeof(vblk_used_elem_t);
    uint32_t ring_total = (used_off + used_bytes + 4095u) & ~4095u;

    uint8_t *ring_va = (uint8_t *)memory_pages_alloc_contiguous(ring_total, 4096u);
    void *meta_pg = memory_page_alloc();
    if (!ring_va || !meta_pg) {
        if (ring_va) {
            for (uint32_t off = 0u; off < ring_total; off += 4096u) {
                memory_page_free(ring_va + off);
            }
        }
        if (meta_pg) memory_page_free(meta_pg);
        *(volatile uint32_t *)(base + 0x070u) = 0x80u;
        return false;
    }
    uint64_t rphys = vblk_v2p(ring_va);
    uint64_t mphys = vblk_v2p(meta_pg);
    if (rphys == 0ULL || mphys == 0ULL || (ver == 1u && (rphys >> 12) >= 0x100000000ULL)) {
        for (uint32_t off = 0u; off < ring_total; off += 4096u) {
            memory_page_free(ring_va + off);
        }
        memory_page_free(meta_pg);
        *(volatile uint32_t *)(base + 0x070u) = 0x80u;
        return false;
    }
    memset(ring_va, 0, ring_total);
    memset(meta_pg, 0, 4096u);

    out->is_mmio = true;
    out->is_modern = (ver == 2u);
    out->mmio_base = base;
    out->mmio_version = ver;
    out->qsz = qsz;
    out->desc = (vblk_desc_t *)ring_va;
    out->avail = (vblk_avail_t *)(ring_va + avail_off);
    out->used = (vblk_used_t *)(ring_va + used_off);
    out->avail->flags = 1u; /* NO_INT */
    out->req_hdr = (vblk_req_hdr_t *)meta_pg;
    out->req_hdr_pa = mphys;
    out->status_byte = (uint8_t *)meta_pg + 64u;
    out->status_byte_pa = mphys + 64ULL;
    out->has_flush = has_flush;
    out->blk_size = blk_size;
    out->total_sectors = sectors;
    spinlock_init(&out->lock);

    *(volatile uint32_t *)(base + 0x038u) = (uint32_t)qsz;
    if (ver == 2u) {
        *(volatile uint32_t *)(base + 0x080u) = (uint32_t)rphys;
        *(volatile uint32_t *)(base + 0x084u) = (uint32_t)(rphys >> 32);
        *(volatile uint32_t *)(base + 0x090u) = (uint32_t)(rphys + avail_off);
        *(volatile uint32_t *)(base + 0x094u) = (uint32_t)((rphys + avail_off) >> 32);
        *(volatile uint32_t *)(base + 0x0A0u) = (uint32_t)(rphys + used_off);
        *(volatile uint32_t *)(base + 0x0A4u) = (uint32_t)((rphys + used_off) >> 32);
        __sync_synchronize();
        *(volatile uint32_t *)(base + 0x044u) = 1u;
        __sync_synchronize();
        *(volatile uint32_t *)(base + 0x070u) = 1u | 2u | 8u | 4u; /* DRIVER_OK */
    } else {
        *(volatile uint32_t *)(base + 0x03Cu) = 4096u;
        *(volatile uint32_t *)(base + 0x040u) = (uint32_t)(rphys >> 12);
        __sync_synchronize();
        *(volatile uint32_t *)(base + 0x070u) = 1u | 2u | 4u; /* DRIVER_OK */
    }
    return true;
}

static void vblk_register_slot(uint32_t dev_idx) {
    vblk_dev_t *d = &s_vblk_devs[dev_idx];
    uint8_t *mbr_buf = (uint8_t *)kmalloc(512u);
    spin_lock_nopreempt(&d->lock);
    bool has_mbr = (mbr_buf != NULL &&
                    vblk_rw_sectors_locked(d, 0ULL, 1ULL, mbr_buf, false) &&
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
    if (block_dev_register(&bdev) == 0) {
        printf("[virtio_blk] Registered '%s' (%llu sectors, native %uB, %s%s%s)\n",
               bdev.name, (unsigned long long)d->total_sectors, d->blk_size,
               d->is_mmio ? "mmio-" : "",
               d->is_modern ? "modern" : "legacy",
               has_mbr ? ", bootable" : "");
    } else {
        vblk_reset_and_quarantine(d);
        s_vblk_count--;
    }
    if (name_buf) kfree(name_buf);
}

void virtio_blk_init(void) {
    if (__atomic_exchange_n(&s_vblk_initialized, 1, __ATOMIC_ACQ_REL) != 0) {
        return;
    }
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
        vblk_register_slot(dev_idx);
    }

    for (uint32_t slot = 0u; slot < VMMIO_MAX_SLOTS; slot++) {
        uint32_t addr = VMMIO_BASE_SCAN + slot * VMMIO_STRIDE;
        if (s_vblk_count >= s_vblk_cap) {
            uint32_t nc = s_vblk_cap ? (s_vblk_cap * 2u) : 4u;
            vblk_dev_t *na = (vblk_dev_t *)krealloc(s_vblk_devs, (size_t)nc * sizeof(vblk_dev_t));
            if (!na) return;
            s_vblk_devs = na;
            s_vblk_cap = nc;
        }
        uint32_t dev_idx = s_vblk_count;
        if (!vblk_setup_mmio(addr, &s_vblk_devs[dev_idx])) continue;
        s_vblk_count++;
        vblk_register_slot(dev_idx);
    }
}

uint32_t virtio_blk_get_device_count(void) {
    return s_vblk_count;
}
