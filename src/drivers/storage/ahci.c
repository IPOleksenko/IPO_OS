#include <driver/storage/ahci.h>
#include <driver/storage/block_dev.h>
#include <driver/pci.h>
#include <kernel/smp.h>
#include <memory/kmalloc.h>
#include <memory/memory_map.h>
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

#define AHCI_INIT_BOUNCE_BYTES 65536u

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
    uint8_t *bounce_va;
    uint64_t bounce_phys;
    uint32_t bounce_cap_bytes;
    uint64_t total_sectors;
    spinlock_t lock;
} ahci_port_dev_t;

static ahci_port_dev_t *s_ahci_devs = NULL;
static uint32_t s_ahci_count = 0u;
static uint32_t s_ahci_cap = 0u;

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
    for (uint32_t i = 0; i < 200000u; i++) {
        uint32_t c = ahci_read32(port, AHCI_PORT_CMD);
        if ((c & (AHCI_CMD_FR | AHCI_CMD_CR)) == 0u) return true;
        io_wait();
    }
    return false;
}

static void ahci_start_cmd(volatile uint8_t *port) {
    for (uint32_t i = 0; i < 200000u; i++) {
        if ((ahci_read32(port, AHCI_PORT_CMD) & AHCI_CMD_CR) == 0u) break;
        io_wait();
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
                          uint64_t lba, uint16_t count, uint32_t byte_len,
                          bool is_write, bool use_lba_mode) {
    volatile uint8_t *port = dev->port;

    for (uint32_t i = 0; i < 500000u; i++) {
        uint32_t tfd = ahci_read32(port, AHCI_PORT_TFD);
        if ((tfd & 0x88u) == 0u) break;
        if (i == 499999u) return false;
        io_wait();
    }

    ahci_write32(port, AHCI_PORT_IS, 0xFFFFFFFFu);

    ahci_cmd_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.flags = (uint16_t)(5u | (is_write ? (1u << 6) : 0u));
    hdr.prdtl = (byte_len > 0u) ? 1u : 0u;
    hdr.ctba  = (uint32_t)(dev->meta_phys + 0x500u);
    hdr.ctbau = (uint32_t)((dev->meta_phys + 0x500u) >> 32);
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

    ahci_cmd_tbl_t tbl;
    memset(&tbl, 0, sizeof(tbl));
    tbl.cfis = (uint8_t *)kmalloc(20u);
    if (!tbl.cfis) return false;
    tbl.cfis_len = 20u;
    tbl.cfis_cap = 20u;
    ahci_fis_h2d_to_raw(&fis, tbl.cfis);

    if (byte_len > 0u) {
        tbl.prdt = (ahci_prdt_t *)kmalloc(sizeof(ahci_prdt_t));
        if (!tbl.prdt) {
            kfree(tbl.cfis);
            return false;
        }
        memset(tbl.prdt, 0, sizeof(ahci_prdt_t));
        tbl.prdt_count = 1u;
        tbl.prdt_cap   = 1u;
        tbl.prdt[0].dba  = (uint32_t)dev->bounce_phys;
        tbl.prdt[0].dbau = (uint32_t)(dev->bounce_phys >> 32);
        tbl.prdt[0].dbc  = (byte_len - 1u);
    }

    ahci_cmd_tbl_to_raw(&tbl, (uint8_t *)dev->meta_va + 0x500u, 4096u - 0x500u);
    if (tbl.prdt) kfree(tbl.prdt);
    if (tbl.cfis) kfree(tbl.cfis);

    __sync_synchronize();
    ahci_write32(port, AHCI_PORT_CI, 1u);

    for (uint32_t i = 0; i < 4000000u; i++) {
        uint32_t ci = ahci_read32(port, AHCI_PORT_CI);
        uint32_t is = ahci_read32(port, AHCI_PORT_IS);
        if ((is & (1u << 30)) != 0u) {
            ahci_write32(port, AHCI_PORT_IS, 0xFFFFFFFFu);
            return false;
        }
        if ((ci & 1u) == 0u) {
            uint32_t tfd = ahci_read32(port, AHCI_PORT_TFD);
            ahci_write32(port, AHCI_PORT_IS, 0xFFFFFFFFu);
            return (tfd & 0x01u) == 0u;
        }
        io_wait();
    }
    return false;
}

static bool ahci_bdev_read(block_device_t *bdev, uint64_t lba, uint16_t count, void *buf) {
    if (!bdev || !buf || count == 0u) return false;
    uint32_t idx = (uint32_t)(uintptr_t)bdev->priv_data;
    if (idx >= s_ahci_count) return false;
    ahci_port_dev_t *dev = &s_ahci_devs[idx];
    if (lba + (uint64_t)count > dev->total_sectors) return false;

    uint8_t *dst = (uint8_t *)buf;
    uint16_t rem = count;
    uint64_t cur_lba = lba;

    spin_lock(&dev->lock);
    uint16_t max_chunk = (uint16_t)(dev->bounce_cap_bytes / 512u);
    if (max_chunk == 0u) max_chunk = 1u;
    while (rem > 0u) {
        uint16_t chunk = (rem > max_chunk) ? max_chunk : rem;
        uint32_t bytes = (uint32_t)chunk * 512u;
        if (!ahci_exec_cmd(dev, AHCI_ATA_READ_EXT, cur_lba, chunk, bytes, false, true)) {
            spin_unlock(&dev->lock);
            return false;
        }
        memcpy(dst, dev->bounce_va, bytes);
        dst += bytes;
        cur_lba += chunk;
        rem = (uint16_t)(rem - chunk);
    }
    spin_unlock(&dev->lock);
    return true;
}

static bool ahci_bdev_write(block_device_t *bdev, uint64_t lba, uint16_t count, const void *buf) {
    if (!bdev || !buf || count == 0u) return false;
    uint32_t idx = (uint32_t)(uintptr_t)bdev->priv_data;
    if (idx >= s_ahci_count) return false;
    ahci_port_dev_t *dev = &s_ahci_devs[idx];
    if (lba + (uint64_t)count > dev->total_sectors) return false;

    const uint8_t *src = (const uint8_t *)buf;
    uint16_t rem = count;
    uint64_t cur_lba = lba;

    spin_lock(&dev->lock);
    uint16_t max_chunk = (uint16_t)(dev->bounce_cap_bytes / 512u);
    if (max_chunk == 0u) max_chunk = 1u;
    while (rem > 0u) {
        uint16_t chunk = (rem > max_chunk) ? max_chunk : rem;
        uint32_t bytes = (uint32_t)chunk * 512u;
        memcpy(dev->bounce_va, src, bytes);
        if (!ahci_exec_cmd(dev, AHCI_ATA_WRITE_EXT, cur_lba, chunk, bytes, true, true)) {
            spin_unlock(&dev->lock);
            return false;
        }
        src += bytes;
        cur_lba += chunk;
        rem = (uint16_t)(rem - chunk);
    }
    spin_unlock(&dev->lock);
    return true;
}

static bool ahci_bdev_flush(block_device_t *bdev) {
    if (!bdev) return false;
    uint32_t idx = (uint32_t)(uintptr_t)bdev->priv_data;
    if (idx >= s_ahci_count) return false;
    ahci_port_dev_t *dev = &s_ahci_devs[idx];
    spin_lock(&dev->lock);
    uint8_t cmd = (dev->total_sectors > 0x0FFFFFFFULL) ? AHCI_ATA_FLUSH_EXT : AHCI_ATA_FLUSH;
    bool ok = ahci_exec_cmd(dev, cmd, 0ULL, 0u, 0u, false, true);
    spin_unlock(&dev->lock);
    return ok;
}

static const block_device_ops_t s_ahci_ops = {
    .read_sectors  = ahci_bdev_read,
    .write_sectors = ahci_bdev_write,
    .flush         = ahci_bdev_flush,
    .ioctl         = NULL
};

void ahci_init(void) {
    if (pci_get_count() == 0u) pci_scan_all(NULL, NULL);
    uint32_t pcnt = pci_get_count();

    for (uint32_t i = 0u; i < pcnt; i++) {
        const pci_device_t *pdev = pci_get_device(i);
        if (!pdev || pdev->class_code != 0x01u || pdev->subclass != 0x06u) continue;

        uint64_t abar_phys = pci_get_bar_addr(pdev, 5u);
        if (abar_phys == 0ULL || pci_bar_is_io(pdev, 5u)) continue;
        pci_enable_bus_mastering(pdev);

        volatile uint8_t *abar = (volatile uint8_t *)pci_map_bar(abar_phys, 0x1100u);
        if (!abar) continue;

        if (ahci_read32(abar, AHCI_HBA_CAP2) & 1u) {
            ahci_write32(abar, AHCI_HBA_BOHC, ahci_read32(abar, AHCI_HBA_BOHC) | 0x02u);
            for (uint32_t t = 0u; t < 25000u; t++) {
                if ((ahci_read32(abar, AHCI_HBA_BOHC) & 0x01u) == 0u) break;
                io_wait();
            }
        }
        ahci_write32(abar, AHCI_HBA_GHC, ahci_read32(abar, AHCI_HBA_GHC) | AHCI_GHC_AE);

        uint32_t cap = ahci_read32(abar, AHCI_HBA_CAP);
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
            uint8_t *bounce_va = (uint8_t *)memory_map_alloc(AHCI_INIT_BOUNCE_BYTES, 4096u);
            if (!meta_va || !bounce_va) {
                if (meta_va) memory_page_free(meta_va);
                continue;
            }
            memset(meta_va, 0, 4096u);
            memset(bounce_va, 0, AHCI_INIT_BOUNCE_BYTES);

            uint64_t meta_phys = (uint64_t)(uintptr_t)meta_va;
            uint64_t bounce_phys = (uint64_t)(uintptr_t)bounce_va;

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
                    memory_page_free(meta_va);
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
            d->bounce_va = bounce_va;
            d->bounce_phys = bounce_phys;
            d->bounce_cap_bytes = AHCI_INIT_BOUNCE_BYTES;
            spinlock_init(&d->lock);

            if (!ahci_exec_cmd(d, AHCI_ATA_IDENTIFY, 0ULL, 1u, 512u, false, false)) {
                ahci_stop_cmd(port);
                memory_page_free(meta_va);
                continue;
            }

            const uint16_t *idw = (const uint16_t *)bounce_va;
            uint64_t sectors = 0ULL;
            if (idw[83] & (1u << 10)) {
                sectors = (uint64_t)idw[100] |
                          ((uint64_t)idw[101] << 16) |
                          ((uint64_t)idw[102] << 32) |
                          ((uint64_t)idw[103] << 48);
            } else {
                sectors = (uint64_t)idw[60] | ((uint64_t)idw[61] << 16);
            }
            if (sectors == 0ULL) {
                ahci_stop_cmd(port);
                memory_page_free(meta_va);
                continue;
            }
            d->total_sectors = sectors;
            s_ahci_count++;

            bool has_mbr = ahci_exec_cmd(d, AHCI_ATA_READ_EXT, 0ULL, 1u, 512u, false, true) &&
                           (bounce_va[510] == 0x55u && bounce_va[511] == 0xAAu);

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
            block_dev_register(&bdev);

            printf("[ahci] Registered '%s' (port %u, %llu sectors%s)\n",
                   bdev.name, p, (unsigned long long)sectors, has_mbr ? ", bootable" : "");
            if (name_buf) kfree(name_buf);
        }
    }
}

uint32_t ahci_get_device_count(void) {
    return s_ahci_count;
}
