#include <driver/ata/ata.h>
#include <driver/pci.h>
#include <driver/storage/block_dev.h>
#include <storage/storage_pool.h>
#include <kernel/smp.h>
#include <memory/address_space.h>
#include <memory/kmalloc.h>
#include <memory/memory_map.h>
#include <system/timer.h>
#include <ioport.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>

static spinlock_t s_ata_lock = {0};

#define ATA_PRIMARY_BASE      0x1F0
#define ATA_PRIMARY_CTRL      0x3F6

#define ATA_REG_DATA          0x00
#define ATA_REG_ERROR         0x01
#define ATA_REG_SECCOUNT0     0x02
#define ATA_REG_LBA0          0x03
#define ATA_REG_LBA1          0x04
#define ATA_REG_LBA2          0x05
#define ATA_REG_HDDEVSEL      0x06
#define ATA_REG_STATUS        0x07
#define ATA_REG_COMMAND       0x07

#define ATA_CMD_IDENTIFY      0xEC
#define ATA_CMD_READ_DMA      0xC8u
#define ATA_CMD_WRITE_DMA     0xCAu
#define ATA_CMD_READ_DMA_EXT  0x25u
#define ATA_CMD_WRITE_DMA_EXT 0x35u

#define ATA_SR_BSY            0x80
#define ATA_SR_DRQ            0x08
#define ATA_SR_ERR            0x01

typedef struct __attribute__((packed)) {
    uint32_t phys_addr;
    uint16_t byte_count;
    uint16_t flags;
} ata_bmdma_prdt_t;

static ata_device_t *ata_devices = NULL;
static uint32_t ata_device_count = 0;
static uint32_t ata_device_capacity = 0;

static uint16_t *identify_buf = NULL;
static size_t identify_buf_capacity = 0;
static size_t identify_buf_size = 0;

typedef struct {
    uint16_t          base;
    uint16_t          ctrl;
    uint8_t           irq;
    uint16_t          bm_io;
    ata_bmdma_prdt_t *prdt;
    uint32_t          prdt_phys;
    size_t            prdt_cap;
    bool              dma_ready;
    bool              drive_dma_ok[2];
    bool              drive_lba48_ok[2];
} ata_channel_info_t;

static ata_channel_info_t *ata_channels = NULL;
static uint32_t ata_channel_count = 0;
static uint32_t ata_channel_capacity = 0;

static bool identify_buf_ensure_capacity(size_t needed) {
    if (needed <= identify_buf_capacity && identify_buf != NULL) {
        return true;
    }
    size_t new_cap = (identify_buf_capacity == 0) ? 64 : identify_buf_capacity;
    while (new_cap < needed) {
        new_cap = (new_cap * 3) / 2 + 32;
    }
    uint16_t *new_buf = (uint16_t *)krealloc(identify_buf, new_cap * sizeof(uint16_t));
    if (!new_buf) {
        serial_printf("ATA: failed to expand identify_buf (cap=%u -> %u)\n",
                      (unsigned)identify_buf_capacity, (unsigned)new_cap);
        return false;
    }
    identify_buf = new_buf;
    identify_buf_capacity = new_cap;
    return true;
}

static bool identify_buf_append(uint16_t val) {
    if (!identify_buf_ensure_capacity(identify_buf_size + 1)) {
        return false;
    }
    identify_buf[identify_buf_size++] = val;
    return true;
}

static inline uint16_t identify_buf_get(size_t idx) {
    if (identify_buf && idx < identify_buf_size) {
        return identify_buf[idx];
    }
    return 0;
}

static void ata_init_channel_bmdma(ata_channel_info_t *ch, uint16_t bm_io) {
    if (!ch || bm_io == 0u || ch->dma_ready) return;
    ch->bm_io = bm_io;
    /*
     * Single 4 KiB page PRDT (512 entries = ~32 MiB scatter-gather): never crosses
     * a 4 KiB / 64 KiB boundary and respects the Intel PIIX4 BM-DMA 512-PRD limit.
     */
    void *prdt_p = memory_page_alloc();
    if (!prdt_p) return;
    uint64_t prdt_pa = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)prdt_p, false);
    if (prdt_pa == 0ULL || prdt_pa + 4096ULL > 0x100000000ULL) {
        memory_page_free(prdt_p);
        return;
    }

    ch->prdt = (ata_bmdma_prdt_t *)prdt_p;
    ch->prdt_phys = (uint32_t)prdt_pa;
    ch->prdt_cap = 4096u / sizeof(ata_bmdma_prdt_t);
    ch->dma_ready = true;
}

static bool ata_register_channel(uint16_t base, uint16_t ctrl, uint8_t irq, uint16_t bm_io) {
    for (uint32_t i = 0; i < ata_channel_count; i++) {
        if (ata_channels[i].base == base && ata_channels[i].ctrl == ctrl) {
            if (bm_io != 0u && !ata_channels[i].dma_ready) {
                ata_init_channel_bmdma(&ata_channels[i], bm_io);
            }
            return true;
        }
    }
    if (ata_channel_count >= ata_channel_capacity) {
        uint32_t new_cap = (ata_channel_capacity == 0) ? 4 : (ata_channel_capacity * 2);
        ata_channel_info_t *new_arr = (ata_channel_info_t *)krealloc(ata_channels, new_cap * sizeof(ata_channel_info_t));
        if (!new_arr) return false;
        ata_channels = new_arr;
        ata_channel_capacity = new_cap;
    }
    ata_channel_info_t *ch = &ata_channels[ata_channel_count];
    memset(ch, 0, sizeof(*ch));
    ch->base = base;
    ch->ctrl = ctrl;
    ch->irq  = irq;
    ata_init_channel_bmdma(ch, bm_io);
    ata_channel_count++;
    return true;
}

static inline uint16_t ata_channel_base(uint8_t channel) {
    if (channel < ata_channel_count && ata_channels) {
        return ata_channels[channel].base;
    }
    return (channel == 0) ? ATA_PRIMARY_BASE : 0x170;
}

static inline uint16_t ata_channel_ctrl(uint8_t channel) {
    if (channel < ata_channel_count && ata_channels) {
        return ata_channels[channel].ctrl;
    }
    return (channel == 0) ? ATA_PRIMARY_CTRL : 0x376;
}

static inline uint8_t ata_channel_irq(uint8_t channel) {
    if (channel < ata_channel_count && ata_channels) {
        return ata_channels[channel].irq;
    }
    return (channel == 0) ? 14 : 15;
}

static ata_device_t *ata_device_allocate(void) {
    if (ata_device_count >= ata_device_capacity) {
        uint32_t new_cap = (ata_device_capacity == 0) ? 4 : (ata_device_capacity * 2);
        ata_device_t *new_devs = (ata_device_t *)krealloc(ata_devices, new_cap * sizeof(ata_device_t));
        if (!new_devs) {
            serial_printf("ATA: failed to expand device array (cap=%u -> %u)\n",
                          (unsigned)ata_device_capacity, (unsigned)new_cap);
            return NULL;
        }
        ata_devices = new_devs;
        ata_device_capacity = new_cap;
    }
    ata_device_t *dev = &ata_devices[ata_device_count++];
    memset(dev, 0, sizeof(*dev));
    return dev;
}

static inline void ata_io_wait_port(uint16_t ctrl) {
    inb(ctrl);
    inb(ctrl);
    inb(ctrl);
    inb(ctrl);
}

#define ATA_TIMEOUT_MS     3000u
#define ATA_EXT_TIMEOUT_MS 60000u

static bool ata_wait_bsy_clear(uint16_t base, uint16_t ctrl) {
    uint32_t start = timer_millis();
    while (timer_elapsed_ms(start) < ATA_TIMEOUT_MS) {
        uint8_t st = inb(base + ATA_REG_STATUS);
        if (!(st & ATA_SR_BSY)) {
            return true;
        }
        ata_io_wait_port(ctrl);
    }

    /* Allow long cache flushes up to ATA_EXT_TIMEOUT_MS while BSY=1 and ERR=0 */
    uint8_t st = inb(base + ATA_REG_STATUS);
    if ((st & ATA_SR_BSY) && !(st & ATA_SR_ERR)) {
        while (((st = inb(base + ATA_REG_STATUS)) & ATA_SR_BSY) &&
               timer_elapsed_ms(start) < ATA_EXT_TIMEOUT_MS) {
            if (st & ATA_SR_ERR) {
                serial_printf("ata_wait_bsy_clear: ERR while busy: 0x%02X\n", (unsigned)st);
                return false;
            }
            ata_io_wait_port(ctrl);
        }
        if (!(st & ATA_SR_BSY)) return true;
    }

    if (!(st & ATA_SR_BSY)) return true;

    serial_printf("ata_wait_bsy_clear: timeout status=0x%02X\n", (unsigned)st);
    return false;
}

static bool ata_wait_drq(uint16_t base, uint16_t ctrl) {
    uint32_t start = timer_millis();
    while (timer_elapsed_ms(start) < ATA_TIMEOUT_MS) {
        uint8_t st = inb(base + ATA_REG_STATUS);
        if (st & ATA_SR_BSY) {
            ata_io_wait_port(ctrl);
            continue;
        }
        if (st & ATA_SR_ERR) {
            serial_printf("ata_wait_drq: ERR status=0x%02X\n", (unsigned)st);
            return false;
        }
        if (st & ATA_SR_DRQ) {
            return true;
        }
        ata_io_wait_port(ctrl);
    }

    uint8_t st = inb(base + ATA_REG_STATUS);
    if ((st & ATA_SR_BSY) && !(st & ATA_SR_ERR)) {
        while (((st = inb(base + ATA_REG_STATUS)) & ATA_SR_BSY) &&
               timer_elapsed_ms(start) < ATA_EXT_TIMEOUT_MS) {
            if (st & ATA_SR_ERR) {
                serial_printf("ata_wait_drq: ERR while busy: 0x%02X\n", (unsigned)st);
                return false;
            }
            ata_io_wait_port(ctrl);
        }
        if (st & ATA_SR_DRQ) return true;
    }

    if (st & ATA_SR_DRQ) return true;

    serial_printf("ata_wait_drq: timeout status=0x%02X\n", (unsigned)st);
    return false;
}

static char *ata_read_string(int offset, int words) {
    char *dst = (char *)kmalloc((size_t)words * 2 + 1);
    if (!dst) return NULL;
    int p = 0;
    for (int i = 0; i < words; i++) {
        uint16_t w = identify_buf_get((size_t)(offset + i));
        dst[p++] = (w >> 8) & 0xFF;
        dst[p++] = w & 0xFF;
    }
    dst[p] = 0;

    for (int i = p - 1; i >= 0 && dst[i] == ' '; i--)
        dst[i] = 0;
    return dst;
}

static bool ata_identify(uint8_t channel, uint8_t drive) {
    uint16_t base = ata_channel_base(channel);
    uint16_t ctrl = ata_channel_ctrl(channel);
    uint8_t devsel = drive ? 0xB0 : 0xA0;

    /* Check floating bus / wait BSY clear before selecting drive */
    uint8_t pre = inb(base + ATA_REG_STATUS);
    if (pre == 0xFFu) return false;
    (void)ata_wait_bsy_clear(base, ctrl);

    outb(base + ATA_REG_HDDEVSEL, devsel);
    ata_io_wait_port(ctrl);

    outb(base + ATA_REG_SECCOUNT0, 0);
    outb(base + ATA_REG_LBA0, 0);
    outb(base + ATA_REG_LBA1, 0);
    outb(base + ATA_REG_LBA2, 0);

    outb(base + ATA_REG_COMMAND, ATA_CMD_IDENTIFY);
    ata_io_wait_port(ctrl);

    uint8_t status = inb(base + ATA_REG_STATUS);
    if (status == 0 || status == 0xFF)
        return false;

    if (!ata_wait_bsy_clear(base, ctrl))
        return false;

    /* Skip ATAPI/SATA non-ATA-PIO signatures before polling DRQ */
    uint8_t sig1 = inb(base + ATA_REG_LBA1);
    uint8_t sig2 = inb(base + ATA_REG_LBA2);
    if ((sig1 == 0x14u && sig2 == 0xEBu) || (sig1 == 0x69u && sig2 == 0x96u) ||
        (sig1 == 0x3Cu && sig2 == 0xC3u)) {
        return false;
    }

    if (!ata_wait_drq(base, ctrl))
        return false;

    identify_buf_size = 0;
    for (int i = 0; i < 256; i++) {
        uint16_t val = inw(base + ATA_REG_DATA);
        if (!identify_buf_append(val))
            return false;
    }

    uint32_t detected_sec_sz = (uint32_t)(identify_buf_size * sizeof(uint16_t));
    uint16_t w106 = identify_buf_get(106);
    if ((w106 & 0xC000u) == 0x4000u && (w106 & (1u << 12))) {
        uint32_t words_per_sec = (uint32_t)identify_buf_get(117) | ((uint32_t)identify_buf_get(118) << 16);
        if (words_per_sec) detected_sec_sz = words_per_sec * 2u;
    }
    if (detected_sec_sz != 512u) {
        serial_printf("ATA: skipping ch=%u drv=%u with unsupported logical sector size %u B\n",
                      (unsigned)channel, (unsigned)drive, (unsigned)detected_sec_sz);
        return false;
    }

    ata_device_t *dev = ata_device_allocate();
    if (!dev)
        return false;

    dev->present = 1;
    dev->channel = channel;
    dev->drive = drive;
    dev->type = ATA_DEVICE_PATA;
    dev->io_base = base;
    dev->ctrl_base = ctrl;
    dev->irq = ata_channel_irq(channel);

    dev->cylinders = identify_buf_get(1);
    dev->heads     = identify_buf_get(3);
    dev->sectors   = identify_buf_get(6);

    dev->serial   = ata_read_string(10, 10);
    dev->bios = ata_read_string(23, 4);
    dev->model    = ata_read_string(27, 20);
    dev->sector_size = detected_sec_sz;

    bool lba48_cap = (identify_buf_get(83) & (1 << 10)) != 0;
    if (lba48_cap) {
        dev->capacity_sectors =
            ((uint64_t)identify_buf_get(100)) |
            ((uint64_t)identify_buf_get(101) << 16) |
            ((uint64_t)identify_buf_get(102) << 32) |
            ((uint64_t)identify_buf_get(103) << 48);
    } else {
        dev->capacity_sectors =
            ((uint32_t)identify_buf_get(60)) |
            ((uint32_t)identify_buf_get(61) << 16);
    }

    if (channel < ata_channel_count && ata_channels) {
        bool id_dma = (identify_buf_get(49) & (1u << 8)) != 0u;
        ata_channels[channel].drive_lba48_ok[drive & 1u] = lba48_cap;
        ata_channels[channel].drive_dma_ok[drive & 1u] =
            ata_channels[channel].dma_ready && id_dma && (dev->sector_size == 512u);
    }

    return true;
}

static bool ata_bdev_read(block_device_t *bdev, uint64_t lba, uint64_t count, void *buf);
static bool ata_bdev_write(block_device_t *bdev, uint64_t lba, uint64_t count, const void *buf);
static bool ata_bdev_flush(block_device_t *bdev);

static const block_device_ops_t s_ata_bdev_ops = {
    .read_sectors = ata_bdev_read,
    .write_sectors = ata_bdev_write,
    .flush = ata_bdev_flush,
    .ioctl = NULL
};

static void ata_free_devices(void) {
    if (!ata_devices) {
        ata_device_count = 0;
        return;
    }
    for (uint32_t i = 0; i < ata_device_count; i++) {
        if (ata_devices[i].serial) { kfree(ata_devices[i].serial); ata_devices[i].serial = NULL; }
        if (ata_devices[i].bios) { kfree(ata_devices[i].bios); ata_devices[i].bios = NULL; }
        if (ata_devices[i].model) { kfree(ata_devices[i].model); ata_devices[i].model = NULL; }
    }
    ata_device_count = 0;
}

static void ata_register_block_devices(void) {
    for (uint32_t i = 0; i < ata_device_count; i++) {
        ata_device_t *d = &ata_devices[i];
        if (!d->present) continue;

        char *fallback_name = NULL;
        const char *hw_name = (d->serial && d->serial[0]) ? d->serial :
                              ((d->model && d->model[0]) ? d->model : NULL);
        if (!hw_name) {
            fallback_name = (char *)kmalloc(32u);
            if (fallback_name) {
                snprintf(fallback_name, 32u, "ata%u", i);
                hw_name = fallback_name;
            } else {
                hw_name = "ata";
            }
        }

        block_device_t bdev;
        memset(&bdev, 0, sizeof(bdev));
        bdev.name = (char *)hw_name;
        bdev.total_sectors = d->capacity_sectors;
        bdev.sector_size = d->sector_size;

        uint32_t sec_sz = (d->sector_size >= 512u) ? d->sector_size : 512u;
        uint8_t *boot_sec = (uint8_t *)kmalloc(sec_sz);
        bool has_mbr = (boot_sec != NULL &&
                        ata_read_drive_sectors(i, 0, 1, boot_sec) &&
                        boot_sec[510] == 0x55 && boot_sec[511] == 0xAA);
        if (boot_sec) kfree(boot_sec);
        bool dma_on = (d->channel < ata_channel_count && ata_channels)
                          ? ata_channels[d->channel].drive_dma_ok[d->drive & 1u]
                          : false;
        uint16_t bm_io = (d->channel < ata_channel_count && ata_channels)
                             ? ata_channels[d->channel].bm_io
                             : 0u;
        serial_printf("[ata] drive %u (%s): transfer=%s (bm_io=0x%x)\n",
                      (unsigned)i, hw_name, dma_on ? "BM-DMA" : "PIO", (unsigned)bm_io);
        bdev.flags = (i == 0 || has_mbr) ? BLOCK_DEV_BOOTABLE : 0;
        bdev.ops = &s_ata_bdev_ops;
        bdev.priv_data = (void *)(uintptr_t)i;
        if (block_dev_register(&bdev) != 0) {
            serial_printf("[ata] failed to register block device '%s'\n", hw_name);
        }
        if (fallback_name) kfree(fallback_name);
    }
}

void ata_init(void) {
    ata_free_devices();

    if (ata_channel_count == 0) {
        if (pci_get_count() == 0) {
            pci_scan_all(NULL, NULL);
        }
        uint32_t pcount = pci_get_count();
        for (uint32_t i = 0; i < pcount; i++) {
            const pci_device_t *p = pci_get_device(i);
            if (!p || p->class_code != 0x01 || p->subclass != 0x01) continue;
            bool pri_native = (p->prog_if & 0x01) != 0;
            bool sec_native = (p->prog_if & 0x04) != 0;
            uint16_t bm_base = 0u;
            if ((p->prog_if & 0x80u) != 0u && p->bar_count >= 5u && pci_bar_is_io(p, 4u)) {
                uint64_t b4 = pci_get_bar_addr(p, 4u);
                if (b4 != 0ULL && b4 <= 0xFFE0ULL) {
                    bm_base = (uint16_t)b4;
                    pci_enable_bus_mastering(p);
                }
            }
            uint16_t b0 = (pri_native && p->bar_count > 0 && (p->bar[0] & 1u) && (p->bar[0] & ~3u) != 0)
                              ? (uint16_t)(p->bar[0] & ~3u) : ATA_PRIMARY_BASE;
            uint16_t c0 = (pri_native && p->bar_count > 1 && (p->bar[1] & 1u) && (p->bar[1] & ~3u) != 0)
                              ? (uint16_t)((p->bar[1] & ~3u) + 2) : ATA_PRIMARY_CTRL;
            uint8_t irq0 = pri_native ? p->irq : 14;
            ata_register_channel(b0, c0, irq0, bm_base ? (uint16_t)(bm_base + 0u) : 0u);

            uint16_t b1 = (sec_native && p->bar_count > 2 && (p->bar[2] & 1u) && (p->bar[2] & ~3u) != 0)
                              ? (uint16_t)(p->bar[2] & ~3u) : 0x170;
            uint16_t c1 = (sec_native && p->bar_count > 3 && (p->bar[3] & 1u) && (p->bar[3] & ~3u) != 0)
                              ? (uint16_t)((p->bar[3] & ~3u) + 2) : 0x376;
            uint8_t irq1 = sec_native ? p->irq : 15;
            ata_register_channel(b1, c1, irq1, bm_base ? (uint16_t)(bm_base + 8u) : 0u);
        }
        if (ata_channel_count == 0) {
            ata_register_channel(ATA_PRIMARY_BASE, ATA_PRIMARY_CTRL, 14, 0u);
            ata_register_channel(0x170, 0x376, 15, 0u);
        }
    }

    spin_lock_nopreempt(&s_ata_lock);
    for (uint32_t c = 0; c < ata_channel_count; c++) {
        ata_channels[c].drive_dma_ok[0] = false;
        ata_channels[c].drive_dma_ok[1] = false;
        ata_channels[c].drive_lba48_ok[0] = false;
        ata_channels[c].drive_lba48_ok[1] = false;
        /* Keep nIEN=1 since driver polls BM-DMA/status registers */
        outb(ata_channels[c].ctrl, 0x02u);
        printf("ATA: scanning channel %u (base=0x%x, ctrl=0x%x, irq=%u)...\n",
                      (unsigned)c, (unsigned)ata_channels[c].base, (unsigned)ata_channels[c].ctrl, (unsigned)ata_channels[c].irq);
        ata_identify((uint8_t)c, 0); /* master */
        ata_identify((uint8_t)c, 1); /* slave */
    }
    spin_unlock_nopreempt(&s_ata_lock);

    printf("ATA: found %u device(s)\n", (unsigned)ata_device_count);
    ata_print_devices();

    ata_register_block_devices();
}

uint32_t ata_get_device_count(void) {
    return ata_device_count;
}

ata_device_t *ata_get_device(uint32_t index) {
    if (index >= ata_device_count || !ata_devices)
        return NULL;
    return &ata_devices[index];
}

void ata_print_devices(void) {
    serial_printf("=== ATA DEVICES ===\n");

    for (uint32_t i = 0; i < ata_device_count; i++) {
        ata_device_t *d = &ata_devices[i];
        serial_printf("Device %u:\n", (unsigned)i);
        serial_printf("  Model: %s\n", d->model ? d->model : "");
        serial_printf("  Serial: %s\n", d->serial ? d->serial : "");
        serial_printf("  Sectors: %llu\n", d->capacity_sectors);
        serial_printf("  Size: %llu MiB\n", d->capacity_sectors / 2048);
    }
}

static bool ata_pio_transfer(uint16_t base, uint16_t ctrl, bool is_write, uint32_t count, void *buf) {
    uint16_t *wptr = (uint16_t *)buf;
    for (uint32_t s = 0; s < count; s++) {
        if (!ata_wait_drq(base, ctrl)) {
            return false;
        }
        if (is_write) {
            outsw(base + ATA_REG_DATA, wptr, 256);
            ata_io_wait_port(ctrl);
        } else {
            insw(base + ATA_REG_DATA, wptr, 256);
        }
        wptr += 256;
    }
    return true;
}

static bool ata_flush_cache(uint16_t base, uint16_t ctrl, uint8_t flush_cmd) {
    outb(base + ATA_REG_COMMAND, flush_cmd);
    ata_io_wait_port(ctrl);
    if (!ata_wait_bsy_clear(base, ctrl)) return false;
    return (inb(base + ATA_REG_STATUS) & ATA_SR_ERR) == 0;
}

static bool ata_select_drive(uint32_t drive_idx, uint16_t *out_base, uint16_t *out_ctrl, uint8_t *out_drive_bit) {
    if (drive_idx >= ata_device_count || !ata_devices || !ata_devices[drive_idx].present) return false;
    *out_base = ata_channel_base(ata_devices[drive_idx].channel);
    *out_ctrl = ata_channel_ctrl(ata_devices[drive_idx].channel);
    *out_drive_bit = ata_devices[drive_idx].drive ? 0x10 : 0x00;
    return true;
}

static bool ata_program_taskfile_unlocked(uint32_t drive_idx, uint64_t lba,
                                            uint32_t count, bool is_lba48,
                                            uint8_t cmd,
                                            uint16_t *out_base, uint16_t *out_ctrl) {
    uint16_t base, ctrl;
    uint8_t drive_bit;
    if (!ata_select_drive(drive_idx, &base, &ctrl, &drive_bit)) return false;

    if (is_lba48) {
        outb(base + ATA_REG_HDDEVSEL, (uint8_t)(0x40u | drive_bit));
        ata_io_wait_port(ctrl);

        outb(base + ATA_REG_SECCOUNT0, (uint8_t)((count >> 8) & 0xFFu));
        outb(base + ATA_REG_LBA0, (uint8_t)((lba >> 24) & 0xFFu));
        outb(base + ATA_REG_LBA1, (uint8_t)((lba >> 32) & 0xFFu));
        outb(base + ATA_REG_LBA2, (uint8_t)((lba >> 40) & 0xFFu));

        outb(base + ATA_REG_SECCOUNT0, (uint8_t)(count & 0xFFu));
        outb(base + ATA_REG_LBA0, (uint8_t)(lba & 0xFFu));
        outb(base + ATA_REG_LBA1, (uint8_t)((lba >> 8) & 0xFFu));
        outb(base + ATA_REG_LBA2, (uint8_t)((lba >> 16) & 0xFFu));
    } else {
        outb(base + ATA_REG_HDDEVSEL, (uint8_t)(0xE0u | drive_bit | ((lba >> 24) & 0x0Fu)));
        ata_io_wait_port(ctrl);

        outb(base + ATA_REG_SECCOUNT0, (uint8_t)(count & 0xFFu));
        outb(base + ATA_REG_LBA0, (uint8_t)(lba & 0xFFu));
        outb(base + ATA_REG_LBA1, (uint8_t)((lba >> 8) & 0xFFu));
        outb(base + ATA_REG_LBA2, (uint8_t)((lba >> 16) & 0xFFu));
    }

    if (!ata_wait_bsy_clear(base, ctrl)) return false;
    outb(base + ATA_REG_COMMAND, cmd);
    if (out_base) *out_base = base;
    if (out_ctrl) *out_ctrl = ctrl;
    return true;
}

static bool ata_drive_can_dma_unlocked(uint32_t drive_idx) {
    if (drive_idx >= ata_device_count || !ata_devices || !ata_devices[drive_idx].present) return false;
    uint8_t ch_idx = ata_devices[drive_idx].channel;
    uint8_t drv = ata_devices[drive_idx].drive & 1u;
    if (ch_idx >= ata_channel_count || !ata_channels) return false;
    ata_channel_info_t *ch = &ata_channels[ch_idx];
    return ch->dma_ready && ch->drive_dma_ok[drv] && (ata_devices[drive_idx].sector_size == 512u);
}

static bool ata_drive_supports_lba48_unlocked(uint32_t drive_idx) {
    if (drive_idx >= ata_device_count || !ata_devices) return false;
    uint8_t ch_idx = ata_devices[drive_idx].channel;
    uint8_t drv = ata_devices[drive_idx].drive & 1u;
    if (ch_idx < ata_channel_count && ata_channels && ata_channels[ch_idx].drive_lba48_ok[drv]) {
        return true;
    }
    return ata_devices[drive_idx].capacity_sectors > 0x0FFFFFFFULL;
}

/* Fill BM-DMA PRDT directly from virtual buffer without crossing 64 KiB physical boundaries. */
static size_t ata_bmdma_fill_prdt(ata_channel_info_t *ch, const void *buf, size_t max_bytes,
                                  bool require_writable, size_t *out_mapped_bytes) {
    size_t prdt_cnt = 0u;
    size_t off = 0u;
    while (off < max_bytes) {
        uint64_t paddr = 0ULL;
        size_t run = 0u;
        if (!block_dev_next_phys_run(buf, off, max_bytes, require_writable, &paddr, &run)) {
            break;
        }
        if ((paddr & 1ULL) != 0ULL || paddr >= 0x100000000ULL || run > 0x100000000ULL - paddr) {
            break;
        }
        size_t run_off = 0u;
        while (run_off < run) {
            if (prdt_cnt >= ch->prdt_cap) break;
            uint64_t cur_pa = paddr + (uint64_t)run_off;
            size_t bnd_rem = (size_t)(0x10000ULL - (cur_pa & 0xFFFFULL));
            size_t piece = run - run_off;
            if (piece > bnd_rem) piece = bnd_rem;
            if (piece > 65536u) piece = 65536u;
            /* Round non-final boundary split cleanly only down to 512B boundary if cap hit mid-sector. */
            if (prdt_cnt + 1u == ch->prdt_cap && (off + run_off + piece < max_bytes)) {
                size_t total_if_added = off + run_off + piece;
                size_t whole_sec = (total_if_added / 512u) * 512u;
                if (whole_sec <= off + run_off) break;
                piece = whole_sec - (off + run_off);
                if (piece == 0u) break;
            }
            ch->prdt[prdt_cnt].phys_addr = (uint32_t)cur_pa;
            ch->prdt[prdt_cnt].byte_count = (piece == 65536u) ? 0u : (uint16_t)piece;
            ch->prdt[prdt_cnt].flags = 0u;
            prdt_cnt++;
            run_off += piece;
            if (prdt_cnt >= ch->prdt_cap && run_off < run) break;
        }
        off += run_off;
        if (run_off < run) break;
    }
    /* Truncate to complete 512-byte sector boundary if buffer ended mid-sector on map failure. */
    size_t aligned = (off / 512u) * 512u;
    if (aligned == 0u || prdt_cnt == 0u) {
        *out_mapped_bytes = 0u;
        return 0u;
    }
    if (aligned < off) {
        size_t trim = off - aligned;
        while (trim > 0u && prdt_cnt > 0u) {
            size_t bc = ch->prdt[prdt_cnt - 1u].byte_count;
            if (bc == 0u) bc = 65536u;
            if (bc > trim) {
                bc -= trim;
                ch->prdt[prdt_cnt - 1u].byte_count = (bc == 65536u) ? 0u : (uint16_t)bc;
                trim = 0u;
            } else {
                trim -= bc;
                prdt_cnt--;
            }
        }
    }
    if (prdt_cnt == 0u) {
        *out_mapped_bytes = 0u;
        return 0u;
    }
    ch->prdt[prdt_cnt - 1u].flags = 0x8000u;
    *out_mapped_bytes = aligned;
    return prdt_cnt;
}

static bool ata_bmdma_exec_unlocked(uint32_t drive_idx, uint64_t lba, uint32_t max_cmd_sectors,
                                    void *buf, bool is_write, bool is_lba48,
                                    uint32_t *out_done_sectors) {
    if (max_cmd_sectors == 0u || !buf || !out_done_sectors) return false;
    ata_channel_info_t *ch = &ata_channels[ata_devices[drive_idx].channel];
    uint16_t bm = ch->bm_io;

    uint64_t wanted_bytes64 = (uint64_t)max_cmd_sectors * 512ULL;
    size_t max_bytes = (wanted_bytes64 > (uint64_t)SIZE_MAX)
        ? ((SIZE_MAX / 512u) * 512u) : (size_t)wanted_bytes64;
    if (max_bytes < 512u) return false;

    uint8_t *bounce = NULL;
    size_t xfer_bytes = 0u;
    size_t prdt_cnt = 0u;

    if (((uintptr_t)buf & 1u) == 0u) {
        prdt_cnt = ata_bmdma_fill_prdt(ch, buf, max_bytes, !is_write, &xfer_bytes);
    }
    if (prdt_cnt == 0u) {
        size_t b_try = max_bytes;
        if (b_try > 65536u) b_try = 65536u;
        while (b_try >= 512u) {
            bounce = (uint8_t *)kmalloc(b_try);
            if (bounce) {
                prdt_cnt = ata_bmdma_fill_prdt(ch, bounce, b_try, true, &xfer_bytes);
                if (prdt_cnt > 0u) break;
                kfree(bounce);
                bounce = NULL;
            }
            if (b_try == 512u) break;
            b_try = ((b_try / 1024u) * 512u);
            if (b_try < 512u) b_try = 512u;
        }
        if (!bounce || prdt_cnt == 0u || xfer_bytes < 512u) {
            if (bounce) kfree(bounce);
            return false;
        }
        if (is_write) {
            memcpy(bounce, buf, xfer_bytes);
        }
    }

    uint32_t cmd_sectors = (uint32_t)(xfer_bytes / 512u);
    uint8_t dir_bit = is_write ? 0x00u : 0x08u;

    outb(bm + 0x00u, dir_bit);
    outb(bm + 0x02u, (uint8_t)((inb(bm + 0x02u) & 0x60u) | 0x06u));
    __asm__ volatile("" ::: "memory");
    outl(bm + 0x04u, ch->prdt_phys);

    uint16_t base = 0u, ctrl = 0u;
    /* Keep nIEN=1 so polling BM-DMA never triggers unhandled IRQ14/15 storms */
    outb(ch->ctrl, 0x02u);
    uint8_t cmd = is_lba48
        ? (is_write ? ATA_CMD_WRITE_DMA_EXT : ATA_CMD_READ_DMA_EXT)
        : (is_write ? ATA_CMD_WRITE_DMA : ATA_CMD_READ_DMA);
    if (!ata_program_taskfile_unlocked(drive_idx, lba, cmd_sectors, is_lba48, cmd, &base, &ctrl)) {
        outb(bm + 0x02u, (uint8_t)((inb(bm + 0x02u) & 0x60u) | 0x06u));
        if (bounce) kfree(bounce);
        return false;
    }

    outb(bm + 0x00u, (uint8_t)(dir_bit | 0x01u));

    bool ok = false;
    uint32_t idle_start = 0u;
    bool idle_tracking = false;
    uint32_t timeout_ms = ATA_TIMEOUT_MS + (cmd_sectors / 8u);
    if (timeout_ms > ATA_EXT_TIMEOUT_MS) timeout_ms = ATA_EXT_TIMEOUT_MS;
    uint32_t start = timer_millis();
    for (;;) {
        uint8_t bms = inb(bm + 0x02u);
        if ((bms & 0x02u) != 0u) {
            ok = false;
            break;
        }
        if ((bms & 0x04u) != 0u) {
            uint8_t ast = inb(base + ATA_REG_STATUS);
            if ((ast & ATA_SR_BSY) == 0u) {
                ok = (ast & (ATA_SR_ERR | ATA_SR_DRQ | 0x20u)) == 0u;
                break;
            }
        } else if ((bms & 0x01u) == 0u) {
            uint8_t ast = inb(base + ATA_REG_STATUS);
            if ((ast & (ATA_SR_BSY | ATA_SR_DRQ)) == 0u) {
                uint8_t bms2 = inb(bm + 0x02u);
                if ((bms2 & 0x04u) != 0u) {
                    ok = (ast & (ATA_SR_ERR | 0x20u)) == 0u;
                    break;
                }
                if (!idle_tracking) {
                    idle_tracking = true;
                    idle_start = timer_millis();
                } else if (timer_elapsed_ms(idle_start) >= 100u) {
                    ok = false;
                    break;
                }
            }
        }
        if (timer_elapsed_ms(start) >= timeout_ms) {
            ok = false;
            break;
        }
        __asm__ volatile("pause");
    }

    outb(bm + 0x00u, dir_bit);
    uint8_t end_st = inb(base + ATA_REG_STATUS);
    outb(bm + 0x02u, (uint8_t)((inb(bm + 0x02u) & 0x60u) | 0x06u));
    __asm__ volatile("" ::: "memory");

    /* If failed with drive stuck BSY/DRQ, issue channel SRST before PIO fallback */
    if (!ok && (end_st & (ATA_SR_BSY | ATA_SR_DRQ))) {
        outb(ch->ctrl, 0x06u); /* SRST=1 | nIEN=1 */
        uint32_t rt = timer_millis();
        while (timer_elapsed_ms(rt) < 2u) __asm__ volatile("pause");
        outb(ch->ctrl, 0x02u); /* SRST=0 | nIEN=1 */
        rt = timer_millis();
        while ((inb(base + ATA_REG_STATUS) & ATA_SR_BSY) && timer_elapsed_ms(rt) < 1000u) {
            __asm__ volatile("pause");
        }
    }

    if (ok && bounce && !is_write) {
        memcpy(buf, bounce, xfer_bytes);
    }
    if (bounce) {
        kfree(bounce);
    }
    if (ok) {
        *out_done_sectors = cmd_sectors;
    }
    return ok;
}

static bool ata_read_drive_sectors_lba28_unlocked(uint32_t drive_idx, uint32_t lba, uint16_t count, void *buf) {
    if (count == 0u || count > 256u || buf == NULL) return false;
    uint16_t base, ctrl;
    if (!ata_program_taskfile_unlocked(drive_idx, (uint64_t)lba, (uint32_t)count, false, 0x20u, &base, &ctrl)) {
        return false;
    }
    return ata_pio_transfer(base, ctrl, false, (uint32_t)count, buf);
}

bool ata_read_drive_sectors_lba28(uint32_t drive_idx, uint32_t lba, uint8_t count, void *buf) {
    spin_lock_nopreempt(&s_ata_lock);
    bool ok = ata_read_drive_sectors_lba28_unlocked(drive_idx, lba, (uint16_t)count, buf);
    spin_unlock_nopreempt(&s_ata_lock);
    return ok;
}

static bool ata_write_lba28_impl_unlocked(uint32_t drive_idx, uint32_t lba, uint16_t count, const void *buf, bool flush) {
    if (count == 0u || count > 256u || buf == NULL) return false;
    uint16_t base, ctrl;
    if (!ata_program_taskfile_unlocked(drive_idx, (uint64_t)lba, (uint32_t)count, false, 0x30u, &base, &ctrl)) {
        return false;
    }
    if (!ata_pio_transfer(base, ctrl, true, (uint32_t)count, (void *)(uintptr_t)buf)) return false;
    if (flush) return ata_flush_cache(base, ctrl, 0xE7);
    if (!ata_wait_bsy_clear(base, ctrl)) return false;
    return (inb(base + ATA_REG_STATUS) & ATA_SR_ERR) == 0;
}

bool ata_write_drive_sectors_lba28(uint32_t drive_idx, uint32_t lba, uint8_t count, const void *buf) {
    spin_lock_nopreempt(&s_ata_lock);
    bool ok = ata_write_lba28_impl_unlocked(drive_idx, lba, (uint16_t)count, buf, true);
    spin_unlock_nopreempt(&s_ata_lock);
    return ok;
}

static bool ata_read_drive_sectors_lba48_unlocked(uint32_t drive_idx, uint64_t lba, uint64_t count, void *buf) {
    if (count == 0ULL || buf == NULL) return false;
    uint64_t rem = count;
    uint64_t cur = lba;
    uint8_t *dst = (uint8_t *)buf;
    while (rem > 0ULL) {
        uint32_t chunk = (rem > 65536ULL) ? 65536u : (uint32_t)rem;
        uint16_t base, ctrl;
        if (!ata_program_taskfile_unlocked(drive_idx, cur, chunk, true, 0x24u, &base, &ctrl)) return false;
        if (!ata_pio_transfer(base, ctrl, false, chunk, dst)) return false;
        cur += chunk;
        dst += (size_t)chunk * 512u;
        rem -= chunk;
    }
    return true;
}

bool ata_read_drive_sectors_lba48(uint32_t drive_idx, uint64_t lba, uint64_t count, void *buf) {
    spin_lock_nopreempt(&s_ata_lock);
    bool ok = ata_read_drive_sectors_lba48_unlocked(drive_idx, lba, count, buf);
    spin_unlock_nopreempt(&s_ata_lock);
    return ok;
}

static bool ata_write_lba48_impl_unlocked(uint32_t drive_idx, uint64_t lba, uint64_t count, const void *buf, bool flush) {
    if (count == 0ULL || buf == NULL) return false;
    uint64_t rem = count;
    uint64_t cur = lba;
    const uint8_t *src = (const uint8_t *)buf;
    while (rem > 0ULL) {
        uint32_t chunk = (rem > 65536ULL) ? 65536u : (uint32_t)rem;
        uint16_t base, ctrl;
        if (!ata_program_taskfile_unlocked(drive_idx, cur, chunk, true, 0x34u, &base, &ctrl)) return false;
        if (!ata_pio_transfer(base, ctrl, true, chunk, (void *)(uintptr_t)src)) return false;
        cur += chunk;
        src += (size_t)chunk * 512u;
        rem -= chunk;
    }
    if (flush) {
        uint16_t base, ctrl;
        uint8_t drive_bit;
        if (!ata_select_drive(drive_idx, &base, &ctrl, &drive_bit)) return false;
        return ata_flush_cache(base, ctrl, 0xEA);
    }
    uint16_t base, ctrl;
    uint8_t drive_bit;
    if (!ata_select_drive(drive_idx, &base, &ctrl, &drive_bit)) return false;
    if (!ata_wait_bsy_clear(base, ctrl)) return false;
    return (inb(base + ATA_REG_STATUS) & ATA_SR_ERR) == 0;
}

bool ata_write_drive_sectors_lba48(uint32_t drive_idx, uint64_t lba, uint64_t count, const void *buf) {
    spin_lock_nopreempt(&s_ata_lock);
    bool ok = ata_write_lba48_impl_unlocked(drive_idx, lba, count, buf, true);
    spin_unlock_nopreempt(&s_ata_lock);
    return ok;
}

static bool ata_rw_pio_unlocked(uint32_t drive_idx, uint64_t lba, uint64_t count,
                                void *buf, bool is_write, bool flush) {
    bool lba48 = ata_drive_supports_lba48_unlocked(drive_idx);
    if (!lba48) {
        if (count == 0ULL || count > 256ULL || lba >= 0x10000000ULL || count > 0x10000000ULL - lba) {
            return false;
        }
        return is_write
            ? ata_write_lba28_impl_unlocked(drive_idx, (uint32_t)lba, (uint16_t)count, buf, flush)
            : ata_read_drive_sectors_lba28_unlocked(drive_idx, (uint32_t)lba, (uint16_t)count, buf);
    }
    return is_write
        ? ata_write_lba48_impl_unlocked(drive_idx, lba, count, buf, flush)
        : ata_read_drive_sectors_lba48_unlocked(drive_idx, lba, count, buf);
}

static bool ata_rw_drive_sectors_impl(uint32_t drive_idx, uint64_t lba, uint64_t count,
                                      void *buf, bool is_write, bool flush) {
    if (count == 0ULL || !buf) return false;
    spin_lock_nopreempt(&s_ata_lock);
    uint64_t cur_lba = lba;
    uint64_t rem = count;
    uint8_t *ptr = (uint8_t *)buf;
    bool did_dma = false;

    if (ata_drive_can_dma_unlocked(drive_idx)) {
        bool lba48_cap = ata_drive_supports_lba48_unlocked(drive_idx);
        did_dma = true;
        while (rem > 0ULL) {
            bool is_lba48 = lba48_cap || (cur_lba >= 0x10000000ULL) || (rem > 256ULL);
            uint32_t hw_max = is_lba48 ? 65536u : 256u;
            uint32_t chunk = (rem > (uint64_t)hw_max) ? hw_max : (uint32_t)rem;
            if (!is_lba48 && (uint64_t)chunk > 0x10000000ULL - cur_lba) {
                is_lba48 = true;
            }
            uint32_t done = 0u;
            if (!ata_bmdma_exec_unlocked(drive_idx, cur_lba, chunk, ptr, is_write, is_lba48, &done) || done == 0u) {
                ata_channels[ata_devices[drive_idx].channel].drive_dma_ok[ata_devices[drive_idx].drive & 1u] = false;
                serial_printf("[ata] drive %u BM-DMA %s failed, falling back to PIO\n",
                              (unsigned)drive_idx, is_write ? "write" : "read");
                break;
            }
            cur_lba += done;
            ptr += (size_t)done * 512u;
            rem -= done;
        }
    }

    bool ok = true;
    if (rem > 0ULL) {
        if (!ata_drive_supports_lba48_unlocked(drive_idx) && cur_lba < 0x10000000ULL) {
            while (rem > 0ULL) {
                uint64_t pchunk = (rem > 256ULL) ? 256ULL : rem;
                if (!ata_rw_pio_unlocked(drive_idx, cur_lba, pchunk, ptr, is_write,
                                         is_write && flush && (rem == pchunk))) {
                    ok = false;
                    break;
                }
                cur_lba += pchunk;
                ptr += (size_t)pchunk * 512u;
                rem -= pchunk;
            }
        } else {
            ok = ata_rw_pio_unlocked(drive_idx, cur_lba, rem, ptr, is_write, is_write && flush);
        }
    } else if (is_write && did_dma && flush) {
        uint16_t base, ctrl;
        uint8_t drive_bit;
        if (!ata_select_drive(drive_idx, &base, &ctrl, &drive_bit)) {
            ok = false;
        } else {
            bool lba48_flush = ata_drive_supports_lba48_unlocked(drive_idx);
            outb(base + ATA_REG_HDDEVSEL, (uint8_t)((lba48_flush ? 0x40u : 0xE0u) | drive_bit));
            ata_io_wait_port(ctrl);
            ok = ata_flush_cache(base, ctrl, lba48_flush ? 0xEA : 0xE7);
        }
    }
    spin_unlock_nopreempt(&s_ata_lock);
    return ok;
}

bool ata_read_drive_sectors(uint32_t drive_idx, uint64_t lba, uint64_t count, void *buf) {
    return ata_rw_drive_sectors_impl(drive_idx, lba, count, buf, false, false);
}

bool ata_write_drive_sectors(uint32_t drive_idx, uint64_t lba, uint64_t count, const void *buf) {
    return ata_rw_drive_sectors_impl(drive_idx, lba, count, (void *)(uintptr_t)buf, true, true);
}

static inline uint32_t ata_get_default_target_drive(void) {
    if (ata_device_count > 0 && ata_devices && ata_devices[0].present && ata_devices[0].capacity_sectors >= 4096 + 10) {
        return 0;
    }
    return (ata_device_count > 1) ? 1 : 0;
}

/* Legacy single-drive wrappers targeting the default boot drive */
bool ata_read_sectors_lba28(uint32_t lba, uint8_t count, void *buf) {
    uint32_t target = ata_get_default_target_drive();
    return ata_read_drive_sectors_lba28(target, lba, count, buf);
}

bool ata_write_sectors_lba28(uint32_t lba, uint8_t count, const void *buf) {
    uint32_t target = ata_get_default_target_drive();
    return ata_write_drive_sectors_lba28(target, lba, count, buf);
}

bool ata_read_sectors_lba48(uint64_t lba, uint64_t count, void *buf) {
    uint32_t target = ata_get_default_target_drive();
    return ata_read_drive_sectors_lba48(target, lba, count, buf);
}

bool ata_write_sectors_lba48(uint64_t lba, uint64_t count, const void *buf) {
    uint32_t target = ata_get_default_target_drive();
    return ata_write_drive_sectors_lba48(target, lba, count, buf);
}

bool ata_read_sectors(uint64_t lba, uint64_t count, void *buf) {
    if (storage_pool_is_initialized()) {
        return storage_pool_read(lba, count, buf);
    }
    uint32_t target = ata_get_default_target_drive();
    return ata_read_drive_sectors(target, lba, count, buf);
}

bool ata_write_sectors(uint64_t lba, uint64_t count, const void *buf) {
    if (storage_pool_is_initialized()) {
        return storage_pool_write(lba, count, buf);
    }
    uint32_t target = ata_get_default_target_drive();
    return ata_write_drive_sectors(target, lba, count, buf);
}

uint64_t ata_get_pool_capacity(void) {
    if (storage_pool_is_initialized()) {
        return storage_pool_get_capacity();
    }
    spin_lock_nopreempt(&s_ata_lock);
    uint32_t start_dev = ata_get_default_target_drive();
    uint64_t total = 0;
    for (uint32_t d = start_dev; d < ata_device_count; d++) {
        if (ata_devices && ata_devices[d].present) {
            if (ata_devices[d].capacity_sectors > UINT64_MAX - total) {
                total = UINT64_MAX;
                break;
            }
            total += ata_devices[d].capacity_sectors;
        }
    }
    spin_unlock_nopreempt(&s_ata_lock);
    return total;
}

static bool ata_pool_io_sectors(uint64_t pool_lba, uint64_t count, void *buf, bool is_write) {
    if (count == 0ULL || buf == NULL) return false;
    spin_lock_nopreempt(&s_ata_lock);
    uint32_t start_dev = ata_get_default_target_drive();
    uint32_t dev_cnt = ata_device_count;
    uint64_t curr_lba = pool_lba;
    uint8_t *curr_buf = (uint8_t *)buf;
    uint64_t remaining = count;

    for (uint32_t d = start_dev; d < dev_cnt && remaining > 0ULL; d++) {
        if (!ata_devices) break;
        ata_device_t *dev = &ata_devices[d];
        if (!dev->present || dev->capacity_sectors == 0) continue;

        if (curr_lba < dev->capacity_sectors) {
            uint64_t dev_avail = dev->capacity_sectors - curr_lba;
            uint64_t chunk = (remaining < dev_avail) ? remaining : dev_avail;
            spin_unlock_nopreempt(&s_ata_lock);
            bool ok = is_write
                ? ata_write_drive_sectors(d, curr_lba, chunk, curr_buf)
                : ata_read_drive_sectors(d, curr_lba, chunk, curr_buf);
            if (!ok) {
                serial_printf("ata_pool_%s: failed (d=%u, curr_lba=%llu)\n",
                              is_write ? "write" : "read", (unsigned)d, curr_lba);
                return false;
            }
            spin_lock_nopreempt(&s_ata_lock);
            curr_lba = 0;
            curr_buf += ((size_t)chunk * 512u);
            remaining -= chunk;
        } else {
            curr_lba -= dev->capacity_sectors;
        }
    }
    spin_unlock_nopreempt(&s_ata_lock);
    if (remaining > 0ULL && !is_write) {
        serial_printf("ata_pool_read: remaining=%llu (pool_lba=%llu)\n", remaining, pool_lba);
    }
    return (remaining == 0ULL);
}

bool ata_pool_read_sectors(uint64_t pool_lba, uint64_t count, void *buf) {
    return ata_pool_io_sectors(pool_lba, count, buf, false);
}

bool ata_pool_write_sectors(uint64_t pool_lba, uint64_t count, const void *buf) {
    return ata_pool_io_sectors(pool_lba, count, (void *)(uintptr_t)buf, true);
}

static bool ata_bdev_read(block_device_t *bdev, uint64_t lba, uint64_t count, void *buf) {
    uint32_t drive_idx = (uint32_t)(uintptr_t)bdev->priv_data;
    return ata_read_drive_sectors(drive_idx, lba, count, buf);
}

static bool ata_bdev_write(block_device_t *bdev, uint64_t lba, uint64_t count, const void *buf) {
    uint32_t drive_idx = (uint32_t)(uintptr_t)bdev->priv_data;
    return ata_rw_drive_sectors_impl(drive_idx, lba, count, (void *)(uintptr_t)buf, true, false);
}

static bool ata_bdev_flush(block_device_t *bdev) {
    uint32_t drive_idx = (uint32_t)(uintptr_t)bdev->priv_data;
    spin_lock_nopreempt(&s_ata_lock);
    uint16_t base, ctrl;
    uint8_t drive_bit;
    if (!ata_select_drive(drive_idx, &base, &ctrl, &drive_bit)) {
        spin_unlock_nopreempt(&s_ata_lock);
        return false;
    }
    bool is_lba48 = ata_drive_supports_lba48_unlocked(drive_idx);
    outb(base + ATA_REG_HDDEVSEL, (is_lba48 ? 0x40 : 0xE0) | drive_bit);
    ata_io_wait_port(ctrl);
    bool ok = ata_flush_cache(base, ctrl, is_lba48 ? 0xEA : 0xE7);
    spin_unlock_nopreempt(&s_ata_lock);
    return ok;
}
