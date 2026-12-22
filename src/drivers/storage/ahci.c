#include <driver/storage/ahci.h>
#include <driver/storage/block_dev.h>
#include <driver/pci.h>
#include <kernel/smp.h>
#include <memory/kmalloc.h>
#include <memory/memory_map.h>
#include <memory/address_space.h>
#include <system/timer.h>
#include <ioport.h>
#include <stdio.h>
#include <string.h>

#define AHCI_SIG_ATA        0x00000101u
#define AHCI_SIG_ATAPI      0xEB140101u

#define AHCI_HBA_CAP        0x00u
#define AHCI_HBA_GHC        0x04u
#define AHCI_HBA_IS         0x08u
#define AHCI_HBA_PI         0x0Cu
#define AHCI_HBA_CAP2       0x24u
#define AHCI_HBA_BOHC       0x28u

#define AHCI_GHC_AE         (1u << 31)

#define AHCI_PORT_CLB       0x00u
#define AHCI_PORT_CLBU      0x04u
#define AHCI_PORT_FB        0x08u
#define AHCI_PORT_FBU       0x0Cu
#define AHCI_PORT_IS        0x10u
#define AHCI_PORT_IE        0x14u
#define AHCI_PORT_CMD       0x18u
#define AHCI_PORT_TFD       0x20u
#define AHCI_PORT_SIG       0x24u
#define AHCI_PORT_SSTS      0x28u
#define AHCI_PORT_SERR      0x30u
#define AHCI_PORT_CI        0x38u

#define AHCI_CMD_ST         (1u << 0)
#define AHCI_CMD_SUD        (1u << 1)
#define AHCI_CMD_POD        (1u << 2)
#define AHCI_CMD_FRE        (1u << 4)
#define AHCI_CMD_FR         (1u << 14)
#define AHCI_CMD_CR         (1u << 15)
#define AHCI_CMD_ICC_ACTIVE (1u << 28)

#define AHCI_FIS_REG_H2D    0x27u
#define AHCI_ATA_READ_EXT   0x25u
#define AHCI_ATA_WRITE_EXT  0x35u
#define AHCI_ATA_IDENTIFY   0xECu
#define AHCI_ATA_FLUSH_EXT  0xEAu
#define AHCI_ATA_FLUSH      0xE7u

typedef struct {
    uint16_t  flags;
    uint16_t  prdtl;
    uint32_t  prdbc;
    uint32_t  ctba;
    uint32_t  ctbau;
    uint32_t *rsv;
    size_t    rsv_count;
    size_t    rsv_cap;
} ahci_cmd_hdr_t;

typedef struct __attribute__((packed)) {
    uint32_t dba;
    uint32_t dbau;
    uint32_t rsv0;
    uint32_t dbc;
} ahci_prdt_t;

typedef struct {
    uint8_t     *cfis;
    size_t       cfis_len;
    size_t       cfis_cap;
    uint8_t     *acmd;
    size_t       acmd_len;
    size_t       acmd_cap;
    uint8_t     *rsv;
    size_t       rsv_len;
    size_t       rsv_cap;
    ahci_prdt_t *prdt;
    size_t       prdt_count;
    size_t       prdt_cap;
} ahci_cmd_tbl_t;

typedef struct {
    uint8_t  fis_type;
    uint8_t  pmport_c;
    uint8_t  command;
    uint8_t  featurel;
    uint8_t  lba0;
    uint8_t  lba1;
    uint8_t  lba2;
    uint8_t  device;
    uint8_t  lba3;
    uint8_t  lba4;
    uint8_t  lba5;
    uint8_t  featureh;
    uint8_t  countl;
    uint8_t  counth;
    uint8_t  icc;
    uint8_t  control;
    uint8_t *rsv;
    size_t   rsv_len;
    size_t   rsv_cap;
} ahci_fis_h2d_t;

typedef struct {
    volatile uint8_t *abar;
    volatile uint8_t *port;
    uint32_t port_idx;
    void    *meta_va;
    uint64_t meta_phys;
    uint32_t sector_size;
    uint64_t native_sectors;
    uint64_t total_sectors;
    bool     lba48;
    spinlock_t lock;
} ahci_port_dev_t;

static ahci_port_dev_t *s_ahci_devs = NULL;
static uint32_t s_ahci_count = 0u;
static uint32_t s_ahci_cap = 0u;
static bool s_ahci_initialized = false;

static inline uint32_t ahci_read32(volatile uint8_t *base, uint32_t off) {
    return *(volatile uint32_t *)(base + off);
}

static inline void ahci_write32(volatile uint8_t *base, uint32_t off, uint32_t val) {
    *(volatile uint32_t *)(base + off) = val;
}

static bool ahci_stop_cmd(volatile uint8_t *port) {
    uint32_t cmd = ahci_read32(port, AHCI_PORT_CMD);
    cmd &= ~(AHCI_CMD_ST | AHCI_CMD_FRE);
    ahci_write32(port, AHCI_PORT_CMD, cmd);
    uint32_t start = timer_millis();
    for (uint32_t i = 0; ; i++) {
        uint32_t c = ahci_read32(port, AHCI_PORT_CMD);
        if ((c & (AHCI_CMD_FR | AHCI_CMD_CR)) == 0u) return true;
        if ((i & 0xFFu) == 0u && (uint32_t)(timer_millis() - start) >= 500u) return false;
        __asm__ volatile("pause");
    }
}

static void ahci_start_cmd(volatile uint8_t *port) {
    uint32_t start = timer_millis();
    for (uint32_t i = 0; ; i++) {
        if ((ahci_read32(port, AHCI_PORT_CMD) & AHCI_CMD_CR) == 0u) break;
        if ((i & 0xFFu) == 0u && (uint32_t)(timer_millis() - start) >= 500u) break;
        __asm__ volatile("pause");
    }
    uint32_t cmd = ahci_read32(port, AHCI_PORT_CMD);
    cmd |= AHCI_CMD_SUD | AHCI_CMD_POD | AHCI_CMD_ICC_ACTIVE | AHCI_CMD_FRE | AHCI_CMD_ST;
    ahci_write32(port, AHCI_PORT_CMD, cmd);
}

static void ahci_cmd_hdr_to_raw(const ahci_cmd_hdr_t *hdr, uint8_t *raw32) {
    memset(raw32, 0, 32u);
    memcpy(raw32 + 0u,  &hdr->flags, sizeof(uint16_t));
    memcpy(raw32 + 2u,  &hdr->prdtl, sizeof(uint16_t));
    memcpy(raw32 + 4u,  &hdr->prdbc, sizeof(uint32_t));
    memcpy(raw32 + 8u,  &hdr->ctba,  sizeof(uint32_t));
    memcpy(raw32 + 12u, &hdr->ctbau, sizeof(uint32_t));
    if (hdr->rsv && hdr->rsv_count > 0u) {
        size_t n = hdr->rsv_count < 4u ? hdr->rsv_count : 4u;
        memcpy(raw32 + 16u, hdr->rsv, n * sizeof(uint32_t));
    }
}

static void ahci_fis_h2d_to_raw(const ahci_fis_h2d_t *fis, uint8_t *raw20) {
    memset(raw20, 0, 20u);
    raw20[0]  = fis->fis_type;
    raw20[1]  = fis->pmport_c;
    raw20[2]  = fis->command;
    raw20[3]  = fis->featurel;
    raw20[4]  = fis->lba0;
    raw20[5]  = fis->lba1;
    raw20[6]  = fis->lba2;
    raw20[7]  = fis->device;
    raw20[8]  = fis->lba3;
    raw20[9]  = fis->lba4;
    raw20[10] = fis->lba5;
    raw20[11] = fis->featureh;
    raw20[12] = fis->countl;
    raw20[13] = fis->counth;
    raw20[14] = fis->icc;
    raw20[15] = fis->control;
    if (fis->rsv && fis->rsv_len > 0u) {
        size_t n = fis->rsv_len < 4u ? fis->rsv_len : 4u;
        memcpy(raw20 + 16u, fis->rsv, n);
    }
}

static void ahci_cmd_tbl_to_raw(const ahci_cmd_tbl_t *tbl, uint8_t *raw_tbl, size_t max_bytes) {
    if (!tbl || !raw_tbl || max_bytes < 0x80u) return;
    size_t prdt_bytes = tbl->prdt_count * sizeof(ahci_prdt_t);
    if (0x80u + prdt_bytes > max_bytes) {
        prdt_bytes = ((max_bytes - 0x80u) / sizeof(ahci_prdt_t)) * sizeof(ahci_prdt_t);
    }
    memset(raw_tbl, 0, 0x80u + prdt_bytes);
    if (tbl->cfis && tbl->cfis_len > 0u) {
        size_t n = tbl->cfis_len < 64u ? tbl->cfis_len : 64u;
        memcpy(raw_tbl + 0x00u, tbl->cfis, n);
    }
    if (tbl->acmd && tbl->acmd_len > 0u) {
        size_t n = tbl->acmd_len < 16u ? tbl->acmd_len : 16u;
        memcpy(raw_tbl + 0x40u, tbl->acmd, n);
    }
    if (tbl->rsv && tbl->rsv_len > 0u) {
        size_t n = tbl->rsv_len < 48u ? tbl->rsv_len : 48u;
        memcpy(raw_tbl + 0x50u, tbl->rsv, n);
    }
    if (tbl->prdt && prdt_bytes > 0u) {
        memcpy(raw_tbl + 0x80u, tbl->prdt, prdt_bytes);
    }
}

static bool ahci_exec_cmd(ahci_port_dev_t *dev, uint8_t ata_cmd,
                          uint64_t lba, uint32_t count, const ahci_prdt_t *prdt_entries,
                          size_t prdt_count, bool is_write, bool use_lba_mode) {
    volatile uint8_t *port = dev->port;

    uint32_t tfd_start = timer_millis();
    for (uint32_t i = 0; ; i++) {
        uint32_t tfd = ahci_read32(port, AHCI_PORT_TFD);
        if ((tfd & 0x88u) == 0u) break;
        if ((i & 0xFFu) == 0u && (uint32_t)(timer_millis() - tfd_start) >= 1000u) return false;
        __asm__ volatile("pause");
    }

    ahci_write32(port, AHCI_PORT_IS, 0xFFFFFFFFu);

    uint8_t *dyn_tbl_raw = NULL;
    uint8_t *tbl_va = (uint8_t *)dev->meta_va + 0x500u;
    size_t tbl_max = 4096u - 0x500u;
    uint64_t tbl_phys = dev->meta_phys + 0x500u;

    size_t need_bytes = 0x80u + prdt_count * sizeof(ahci_prdt_t);
    if (need_bytes > tbl_max) {
        if (prdt_count > 65535u) return false;
        dyn_tbl_raw = (uint8_t *)memory_pages_alloc_contiguous(need_bytes, 128u);
        if (!dyn_tbl_raw) return false;
        tbl_va = dyn_tbl_raw;
        tbl_max = need_bytes;
        uint64_t p_check = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)tbl_va, true);
        if (p_check == 0ULL) {
            memory_page_free(dyn_tbl_raw);
            return false;
        }
        tbl_phys = p_check;
    }

    ahci_cmd_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.flags = (uint16_t)(5u | (is_write ? (1u << 6) : 0u));
    hdr.prdtl = (uint16_t)prdt_count;
    hdr.ctba  = (uint32_t)tbl_phys;
    hdr.ctbau = (uint32_t)(tbl_phys >> 32);
    ahci_cmd_hdr_to_raw(&hdr, (uint8_t *)dev->meta_va);

    ahci_fis_h2d_t fis;
    memset(&fis, 0, sizeof(fis));
    fis.fis_type = AHCI_FIS_REG_H2D;
    fis.pmport_c = 0x80u;
    fis.command  = ata_cmd;
    fis.device   = use_lba_mode ? (1u << 6) : 0u;
    fis.lba0     = (uint8_t)(lba & 0xFFu);
    fis.lba1     = (uint8_t)((lba >> 8) & 0xFFu);
    fis.lba2     = (uint8_t)((lba >> 16) & 0xFFu);
    fis.lba3     = (uint8_t)((lba >> 24) & 0xFFu);
    fis.lba4     = (uint8_t)((lba >> 32) & 0xFFu);
    fis.lba5     = (uint8_t)((lba >> 40) & 0xFFu);
    fis.countl   = (uint8_t)(count & 0xFFu);
    fis.counth   = (uint8_t)((count >> 8) & 0xFFu);

    uint8_t cfis_buf[20];
    ahci_cmd_tbl_t tbl;
    memset(&tbl, 0, sizeof(tbl));
    tbl.cfis = cfis_buf;
    tbl.cfis_len = 20u;
    tbl.cfis_cap = 20u;
    ahci_fis_h2d_to_raw(&fis, tbl.cfis);

    tbl.prdt = (ahci_prdt_t *)(uintptr_t)prdt_entries;
    tbl.prdt_count = prdt_count;
    tbl.prdt_cap = prdt_count;
    ahci_cmd_tbl_to_raw(&tbl, tbl_va, tbl_max);

    __sync_synchronize();
    ahci_write32(port, AHCI_PORT_CI, 1u);

    bool ok = false;
    bool timed_out = true;
    uint32_t cmd_start = timer_millis();
    for (uint32_t i = 0; ; i++) {
        uint32_t ci = ahci_read32(port, AHCI_PORT_CI);
        uint32_t is = ahci_read32(port, AHCI_PORT_IS);
        /* TFES(30) | HBFS(29) | HBDS(28) | IFS(27) | INFS(26) | OFS(24) */
        if ((is & 0x7D000000u) != 0u) {
            ahci_write32(port, AHCI_PORT_SERR, 0xFFFFFFFFu);
            ahci_write32(port, AHCI_PORT_IS, 0xFFFFFFFFu);
            ok = false;
            timed_out = false;
            break;
        }
        if ((ci & 1u) == 0u) {
            uint32_t tfd = ahci_read32(port, AHCI_PORT_TFD);
            ahci_write32(port, AHCI_PORT_IS, 0xFFFFFFFFu);
            ok = (tfd & 0x21u) == 0u;
            timed_out = false;
            break;
        }
        if ((i & 0x3FFu) == 0u && (uint32_t)(timer_millis() - cmd_start) >= 15000u) break;
        __asm__ volatile("pause");
    }
    if (timed_out) {
        uint32_t cmd = ahci_read32(port, AHCI_PORT_CMD);
        ahci_write32(port, AHCI_PORT_CMD, cmd & ~AHCI_CMD_ST);
        uint32_t st_t = timer_millis();
        bool cr_stopped = false;
        for (uint32_t i = 0; ; i++) {
            if ((ahci_read32(port, AHCI_PORT_CMD) & AHCI_CMD_CR) == 0u) { cr_stopped = true; break; }
            if ((i & 0xFFu) == 0u && (uint32_t)(timer_millis() - st_t) >= 500u) break;
            __asm__ volatile("pause");
        }
        ahci_write32(port, AHCI_PORT_SERR, 0xFFFFFFFFu);
        ahci_write32(port, AHCI_PORT_IS, 0xFFFFFFFFu);
        if (cr_stopped) {
            ahci_write32(port, AHCI_PORT_CMD, cmd | AHCI_CMD_ST);
        } else {
            return false; /* Quarantine dyn_tbl_raw if HBA refused to stop CR */
        }
    }
    if (dyn_tbl_raw) {
        size_t pg_cnt = (need_bytes + 4095u) / 4096u;
        for (size_t k = 0u; k < pg_cnt; k++) {
            memory_page_free(dyn_tbl_raw + k * 4096u);
        }
    }
    return ok;
}

static size_t ahci_build_prdt(const void *buf, size_t max_bytes, size_t sector_size,
                              bool require_writable, ahci_prdt_t **out_prdt, size_t *out_mapped_bytes) {
    if (sector_size < 512u) sector_size = 512u;
    ahci_prdt_t *arr = NULL;
    size_t cnt = 0u, cap = 0u;
    size_t off = 0u;
    while (off < max_bytes && cnt < 65535u) {
        uint64_t pa = 0ULL;
        size_t run = 0u;
        if (!block_dev_next_phys_run(buf, off, max_bytes, require_writable, &pa, &run) || run == 0u) {
            break;
        }
        if ((pa & 1ULL) != 0ULL) break;
        size_t roff = 0u;
        while (roff < run && cnt < 65535u) {
            size_t piece = run - roff;
            if (piece > 0x400000u) piece = 0x400000u;
            if (!kgrow_array((void **)&arr, &cap, cnt + 1u, sizeof(ahci_prdt_t), 8u)) {
                roff = run;
                off = max_bytes;
                break;
            }
            uint64_t cur_pa = pa + (uint64_t)roff;
            arr[cnt].dba  = (uint32_t)cur_pa;
            arr[cnt].dbau = (uint32_t)(cur_pa >> 32);
            arr[cnt].rsv0 = 0u;
            arr[cnt].dbc  = (uint32_t)(piece - 1u);
            cnt++;
            roff += piece;
        }
        off += roff;
        if (roff < run) break;
    }
    size_t aligned = (off / sector_size) * sector_size;
    if (aligned == 0u || cnt == 0u) {
        if (arr) kfree(arr);
        *out_prdt = NULL;
        *out_mapped_bytes = 0u;
        return 0u;
    }
    if (aligned < off) {
        size_t trim = off - aligned;
        while (trim > 0u && cnt > 0u) {
            size_t bc = (size_t)arr[cnt - 1u].dbc + 1u;
            if (bc > trim) {
                arr[cnt - 1u].dbc = (uint32_t)(bc - trim - 1u);
                trim = 0u;
            } else {
                trim -= bc;
                cnt--;
            }
        }
        if (cnt == 0u) {
            kfree(arr);
            *out_prdt = NULL;
            *out_mapped_bytes = 0u;
            return 0u;
        }
    }
    *out_prdt = arr;
    *out_mapped_bytes = aligned;
    return cnt;
}

static bool ahci_rw_native_locked(ahci_port_dev_t *dev, uint64_t nat_lba, uint64_t nat_count,
                                  uint8_t *ptr, bool is_write) {
    uint32_t sec_sz = dev->sector_size ? dev->sector_size : 512u;
    uint64_t rem = nat_count;
    uint64_t cur_lba = nat_lba;
    while (rem > 0ULL) {
        uint64_t hw_secs = (rem > 65536ULL) ? 65536ULL : rem;
        uint64_t wanted64 = hw_secs * (uint64_t)sec_sz;
        size_t max_bytes = (wanted64 > (uint64_t)SIZE_MAX)
            ? ((SIZE_MAX / sec_sz) * sec_sz) : (size_t)wanted64;
        if (max_bytes < sec_sz) return false;

        ahci_prdt_t *prdt = NULL;
        size_t prdt_cnt = 0u, xfer_bytes = 0u;
        uint8_t *bounce = NULL;

        if (((uintptr_t)ptr & 1u) == 0u) {
            prdt_cnt = ahci_build_prdt(ptr, max_bytes, sec_sz, !is_write, &prdt, &xfer_bytes);
        }
        if (prdt_cnt == 0u) {
            size_t b_try = max_bytes;
            while (b_try >= sec_sz) {
                bounce = (uint8_t *)kmalloc(b_try);
                if (bounce) {
                    prdt_cnt = ahci_build_prdt(bounce, b_try, sec_sz, true, &prdt, &xfer_bytes);
                    if (prdt_cnt > 0u) break;
                    kfree(bounce);
                    bounce = NULL;
                }
                if (b_try == sec_sz) break;
                b_try = ((b_try / (2u * sec_sz)) * sec_sz);
                if (b_try < sec_sz) b_try = sec_sz;
            }
            if (!bounce || prdt_cnt == 0u || xfer_bytes < sec_sz) {
                if (prdt) kfree(prdt);
                if (bounce) kfree(bounce);
                return false;
            }
            if (is_write) memcpy(bounce, ptr, xfer_bytes);
        }

        uint32_t done_secs = (uint32_t)(xfer_bytes / sec_sz);
        uint8_t rw_cmd;
        if (dev->lba48) {
            rw_cmd = is_write ? AHCI_ATA_WRITE_EXT : AHCI_ATA_READ_EXT;
        } else {
            if (cur_lba >= 0x10000000ULL || done_secs > 256u) {
                kfree(prdt);
                if (bounce) kfree(bounce);
                return false;
            }
            rw_cmd = is_write ? 0xCAu : 0xC8u; /* WRITE/READ DMA (LBA28) */
        }
        bool ok = ahci_exec_cmd(dev, rw_cmd,
                                cur_lba, done_secs, prdt, prdt_cnt, is_write, true);
        kfree(prdt);
        if (ok && bounce && !is_write) memcpy(ptr, bounce, xfer_bytes);
        if (bounce) kfree(bounce);
        if (!ok) return false;
        ptr += xfer_bytes;
        cur_lba += done_secs;
        rem -= done_secs;
    }
    return true;
}

static bool ahci_rw_sectors(block_device_t *bdev, uint64_t lba, uint64_t count, void *buf, bool is_write) {
    if (!bdev || !buf || count == 0ULL) return false;
    uint32_t idx = (uint32_t)(uintptr_t)bdev->priv_data;
    if (idx >= s_ahci_count) return false;
    ahci_port_dev_t *dev = &s_ahci_devs[idx];
    if (count > dev->total_sectors || lba > dev->total_sectors - count) return false;

    uint32_t sec_sz = dev->sector_size ? dev->sector_size : 512u;
    uint32_t ratio = sec_sz / 512u;
    uint8_t *ptr = (uint8_t *)buf;
    uint64_t rem = count;
    uint64_t cur_lba = lba;
    bool ok = true;

    spin_lock_nopreempt(&dev->lock);
    if (ratio == 1u) {
        ok = ahci_rw_native_locked(dev, cur_lba, rem, ptr, is_write);
    } else {
        uint8_t *tmp = (uint8_t *)kmalloc(sec_sz);
        if (!tmp) {
            spin_unlock_nopreempt(&dev->lock);
            return false;
        }
        while (rem > 0ULL) {
            uint64_t nat = cur_lba / (uint64_t)ratio;
            uint64_t sub = cur_lba % (uint64_t)ratio;
            if (sub == 0ULL && rem >= (uint64_t)ratio) {
                uint64_t nat_req = rem / (uint64_t)ratio;
                if (!ahci_rw_native_locked(dev, nat, nat_req, ptr, is_write)) { ok = false; break; }
                uint64_t vdone = nat_req * (uint64_t)ratio;
                ptr += (size_t)vdone * 512u;
                cur_lba += vdone;
                rem -= vdone;
            } else {
                uint64_t slices = (uint64_t)ratio - sub;
                if (slices > rem) slices = rem;
                if (!ahci_rw_native_locked(dev, nat, 1u, tmp, false)) { ok = false; break; }
                size_t boff = (size_t)sub * 512u;
                size_t blen = (size_t)slices * 512u;
                if (is_write) {
                    memcpy(tmp + boff, ptr, blen);
                    if (!ahci_rw_native_locked(dev, nat, 1u, tmp, true)) { ok = false; break; }
                } else {
                    memcpy(ptr, tmp + boff, blen);
                }
                ptr += blen;
                cur_lba += slices;
                rem -= slices;
            }
        }
        kfree(tmp);
    }
    spin_unlock_nopreempt(&dev->lock);
    return ok;
}

static bool ahci_bdev_read(block_device_t *bdev, uint64_t lba, uint64_t count, void *buf) {
    return ahci_rw_sectors(bdev, lba, count, buf, false);
}

static bool ahci_bdev_write(block_device_t *bdev, uint64_t lba, uint64_t count, const void *buf) {
    return ahci_rw_sectors(bdev, lba, count, (void *)(uintptr_t)buf, true);
}

static bool ahci_bdev_flush(block_device_t *bdev) {
    if (!bdev) return false;
    uint32_t idx = (uint32_t)(uintptr_t)bdev->priv_data;
    if (idx >= s_ahci_count) return false;
    ahci_port_dev_t *dev = &s_ahci_devs[idx];
    spin_lock_nopreempt(&dev->lock);
    uint8_t cmd = dev->lba48 ? AHCI_ATA_FLUSH_EXT : AHCI_ATA_FLUSH;
    bool ok = ahci_exec_cmd(dev, cmd, 0ULL, 0u, NULL, 0u, false, true);
    spin_unlock_nopreempt(&dev->lock);
    return ok;
}

static const block_device_ops_t s_ahci_ops = {
    .read_sectors  = ahci_bdev_read,
    .write_sectors = ahci_bdev_write,
    .flush         = ahci_bdev_flush,
    .ioctl         = NULL
};

void ahci_init(void) {
    if (__atomic_load_n(&s_ahci_initialized, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&s_ahci_initialized, true, __ATOMIC_RELEASE);
    if (pci_get_count() == 0u) pci_scan_all(NULL, NULL);
    uint32_t pcnt = pci_get_count();

    for (uint32_t i = 0u; i < pcnt; i++) {
        const pci_device_t *pdev = pci_get_device(i);
        if (!pdev || pdev->class_code != 0x01u || pdev->subclass != 0x06u) continue;

        uint64_t abar_phys = pci_get_bar_addr(pdev, 5u);
        if (abar_phys == 0ULL || pci_bar_is_io(pdev, 5u)) continue;
        uint64_t abar_sz = pci_get_bar_size(pdev, 5u);
        if (abar_sz < 0x1100ULL) abar_sz = 0x1100ULL;
        pci_enable_bus_mastering(pdev);

        volatile uint8_t *abar = (volatile uint8_t *)pci_map_bar(abar_phys, (size_t)abar_sz);
        if (!abar) continue;

        if (ahci_read32(abar, AHCI_HBA_CAP2) & 1u) {
            ahci_write32(abar, AHCI_HBA_BOHC, ahci_read32(abar, AHCI_HBA_BOHC) | 0x02u);
            uint32_t ho_start = timer_millis();
            for (uint32_t t = 0u; ; t++) {
                uint32_t bohc = ahci_read32(abar, AHCI_HBA_BOHC);
                if ((bohc & 0x01u) == 0u && (bohc & 0x10u) == 0u) break;
                if ((t & 0xFFu) == 0u && (uint32_t)(timer_millis() - ho_start) >= 2000u) break;
                __asm__ volatile("pause");
            }
        }
        ahci_write32(abar, AHCI_HBA_GHC, ahci_read32(abar, AHCI_HBA_GHC) | AHCI_GHC_AE);

        uint32_t cap = ahci_read32(abar, AHCI_HBA_CAP);
        bool cap_s64a = (cap & (1u << 31)) != 0u;
        uint32_t max_ports = (cap & 0x1Fu) + 1u;
        uint32_t pi = ahci_read32(abar, AHCI_HBA_PI);

        for (uint32_t p = 0u; p < max_ports && p < 32u; p++) {
            if ((pi & (1u << p)) == 0u) continue;
            volatile uint8_t *port = abar + 0x100u + p * 0x80u;
            uint32_t ssts = ahci_read32(port, AHCI_PORT_SSTS);
            if ((ssts & 0x0Fu) != 3u || ((ssts >> 8) & 0x0Fu) != 1u) continue;

            uint32_t sig = ahci_read32(port, AHCI_PORT_SIG);
            if (sig != AHCI_SIG_ATA) continue;

            if (!ahci_stop_cmd(port)) continue;

            void *meta_va = memory_page_alloc();
            uint8_t *probe_buf = (uint8_t *)kmalloc(512u);
            if (!meta_va || !probe_buf) {
                if (meta_va) memory_page_free(meta_va);
                if (probe_buf) kfree(probe_buf);
                continue;
            }
            memset(meta_va, 0, 4096u);
            memset(probe_buf, 0, 512u);

            uint64_t meta_phys = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)meta_va, true);
            if (meta_phys == 0ULL || (!cap_s64a && (meta_phys >> 32) != 0ULL)) {
                memory_page_free(meta_va);
                kfree(probe_buf);
                continue;
            }

            ahci_write32(port, AHCI_PORT_CLB, (uint32_t)meta_phys);
            ahci_write32(port, AHCI_PORT_CLBU, (uint32_t)(meta_phys >> 32));
            ahci_write32(port, AHCI_PORT_FB, (uint32_t)(meta_phys + 0x400u));
            ahci_write32(port, AHCI_PORT_FBU, (uint32_t)((meta_phys + 0x400u) >> 32));
            ahci_write32(port, AHCI_PORT_SERR, 0xFFFFFFFFu);
            ahci_write32(port, AHCI_PORT_IS, 0xFFFFFFFFu);
            ahci_write32(port, AHCI_PORT_IE, 0u);
            ahci_start_cmd(port);

            if (s_ahci_count >= s_ahci_cap) {
                uint32_t nc = s_ahci_cap ? (s_ahci_cap * 2u) : 4u;
                ahci_port_dev_t *na = (ahci_port_dev_t *)krealloc(s_ahci_devs, (size_t)nc * sizeof(ahci_port_dev_t));
                if (!na) {
                    if (ahci_stop_cmd(port)) {
                        memory_page_free(meta_va);
                    }
                    kfree(probe_buf);
                    continue;
                }
                s_ahci_devs = na;
                s_ahci_cap = nc;
            }

            uint32_t dev_idx = s_ahci_count;
            ahci_port_dev_t *d = &s_ahci_devs[dev_idx];
            memset(d, 0, sizeof(*d));
            d->abar = abar;
            d->port = port;
            d->port_idx = p;
            d->meta_va = meta_va;
            d->meta_phys = meta_phys;
            spinlock_init(&d->lock);

            ahci_prdt_t *id_prdt = NULL;
            size_t id_bytes = 0u;
            size_t id_pcnt = ahci_build_prdt(probe_buf, 512u, 512u, true, &id_prdt, &id_bytes);
            bool id_ok = (id_pcnt > 0u && id_bytes == 512u &&
                          ahci_exec_cmd(d, AHCI_ATA_IDENTIFY, 0ULL, 1u, id_prdt, id_pcnt, false, false));
            if (id_prdt) kfree(id_prdt);
            if (!id_ok) {
                ahci_stop_cmd(port);
                memory_page_free(meta_va);
                kfree(probe_buf);
                continue;
            }

            const uint16_t *idw = (const uint16_t *)probe_buf;
            uint32_t sec_sz = 512u;
            if ((idw[106] & 0xC000u) == 0x4000u && (idw[106] & (1u << 12)) != 0u) {
                uint32_t words = (uint32_t)idw[117] | ((uint32_t)idw[118] << 16);
                if (words >= 256u && words <= 2048u) sec_sz = words * 2u;
            }
            if (sec_sz != 512u && sec_sz != 1024u && sec_sz != 2048u && sec_sz != 4096u) {
                serial_printf("[ahci] Skipping port %u: unsupported logical sector size %u\n", p, sec_sz);
                ahci_stop_cmd(port);
                memory_page_free(meta_va);
                kfree(probe_buf);
                continue;
            }
            bool has_lba48 = (idw[83] & (1u << 10)) != 0u;
            uint64_t native_sectors = 0ULL;
            if (has_lba48) {
                native_sectors = (uint64_t)idw[100] |
                                 ((uint64_t)idw[101] << 16) |
                                 ((uint64_t)idw[102] << 32) |
                                 ((uint64_t)idw[103] << 48);
            } else {
                native_sectors = (uint64_t)idw[60] | ((uint64_t)idw[61] << 16);
            }
            uint32_t ratio = sec_sz / 512u;
            if (native_sectors == 0ULL || native_sectors > UINT64_MAX / (uint64_t)ratio) {
                ahci_stop_cmd(port);
                memory_page_free(meta_va);
                kfree(probe_buf);
                continue;
            }
            uint64_t sectors = native_sectors * (uint64_t)ratio;
            d->lba48 = has_lba48;
            d->sector_size = sec_sz;
            d->native_sectors = native_sectors;
            d->total_sectors = sectors;
            s_ahci_count++;

            uint8_t *mbr_buf = (sec_sz == 512u) ? probe_buf : (uint8_t *)kmalloc(sec_sz);
            bool has_mbr = false;
            if (mbr_buf) {
                memset(mbr_buf, 0, sec_sz);
                ahci_prdt_t *mbr_prdt = NULL;
                size_t mbr_bytes = 0u;
                size_t mbr_pcnt = ahci_build_prdt(mbr_buf, sec_sz, sec_sz, true, &mbr_prdt, &mbr_bytes);
                has_mbr = (mbr_pcnt > 0u && mbr_bytes == sec_sz &&
                           ahci_exec_cmd(d, has_lba48 ? AHCI_ATA_READ_EXT : 0xC8u, 0ULL, 1u, mbr_prdt, mbr_pcnt, false, true) &&
                           mbr_buf[510] == 0x55u && mbr_buf[511] == 0xAAu);
                if (mbr_prdt) kfree(mbr_prdt);
                if (mbr_buf != probe_buf) kfree(mbr_buf);
            }
            kfree(probe_buf);

            size_t name_cap = 16u;
            for (uint32_t tmp = dev_idx; tmp >= 10u; tmp /= 10u) name_cap++;
            char *name_buf = (char *)kmalloc(name_cap);
            if (name_buf) {
                snprintf(name_buf, name_cap, "ahci%u", dev_idx);
            }

            block_device_t bdev;
            memset(&bdev, 0, sizeof(bdev));
            bdev.name = name_buf ? name_buf : "ahci";
            bdev.total_sectors = sectors;
            bdev.sector_size = 512u;
            bdev.flags = has_mbr ? BLOCK_DEV_BOOTABLE : 0u;
            bdev.ops = &s_ahci_ops;
            bdev.priv_data = (void *)(uintptr_t)dev_idx;
            if (block_dev_register(&bdev) == 0) {
                printf("[ahci] Registered '%s' (port %u, %llu sectors%s)\n",
                       bdev.name, p, (unsigned long long)sectors, has_mbr ? ", bootable" : "");
            } else {
                if (ahci_stop_cmd(port)) memory_page_free(meta_va);
                s_ahci_count--;
            }
            if (name_buf) kfree(name_buf);
        }
    }
}

uint32_t ahci_get_device_count(void) {
    return s_ahci_count;
}
