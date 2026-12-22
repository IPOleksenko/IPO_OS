#include <driver/vbe_bga.h>
#include <driver/pci.h>
#include <kernel/smp.h>
#include <memory/address_space.h>
#include <ioport.h>
#include <vga.h>
#include <vga_gfx.h>
#include <stdio.h>
#include <string.h>
#include <driver/input/mouse.h>
#include <driver/virtio_gpu.h>

static vbe_bga_info_t g_bga_info = {
    .available = false,
    .lfb_addr  = BGA_DEFAULT_LFB_ADDR,
    .width     = 0,
    .height    = 0,
    .bpp       = 0
};

static uint32_t s_bga_vram_bytes = 0u;
static uint32_t s_bga_bpp_mask = 0u;
static bool     s_bga_wc_enabled = false;
static spinlock_t s_bga_lock = {0};

static inline void bga_write_register(uint16_t index, uint16_t value) {
    ipo_reg_t flags = spin_lock_irqsave(&s_bga_lock);
    outw(VBE_DISPI_IOPORT_INDEX, index);
    outw(VBE_DISPI_IOPORT_DATA, value);
    spin_unlock_irqrestore(&s_bga_lock, flags);
}

static inline uint16_t bga_read_register(uint16_t index) {
    ipo_reg_t flags = spin_lock_irqsave(&s_bga_lock);
    outw(VBE_DISPI_IOPORT_INDEX, index);
    uint16_t val = inw(VBE_DISPI_IOPORT_DATA);
    spin_unlock_irqrestore(&s_bga_lock, flags);
    return val;
}

bool vbe_bga_probe(vbe_bga_info_t *out_info) {
    /* Probe only Bochs/QEMU BGA (0x1234:0x1111) or VirtIO-VGA (0x1AF4:0x1050) for LFB BAR0 */
    pci_device_t dev;
    bool pci_found = pci_find_device(BGA_PCI_VENDOR_ID, BGA_PCI_DEVICE_ID, &dev);
    if (!pci_found) {
        pci_device_t vdev;
        if (pci_find_device(0x1AF4u, 0x1050u, &vdev) &&
            vdev.class_code == 0x03u && vdev.subclass == 0x00u) {
            dev = vdev;
            pci_found = true;
        }
    }
    /* Probe DISPI framebuffer registers FIRST before touching PCI Command bits on unrelated GPUs */
    bga_write_register(VBE_DISPI_INDEX_ID, VBE_DISPI_ID5);
    uint16_t id = bga_read_register(VBE_DISPI_INDEX_ID);
    if (id < VBE_DISPI_ID0 || id > VBE_DISPI_ID5) {
        bga_write_register(VBE_DISPI_INDEX_ID, VBE_DISPI_ID4);
        id = bga_read_register(VBE_DISPI_INDEX_ID);
    }

    if (id < VBE_DISPI_ID0 || id > VBE_DISPI_ID5) {
        g_bga_info.available = false;
        if (out_info) memset(out_info, 0, sizeof(*out_info));
        return false;
    }

    uint64_t bar0_sz = 0ULL;
    if (pci_found) {
        pci_enable_bus_mastering(&dev);
        if (!pci_bar_is_io(&dev, 0u)) {
            uint64_t bar0 = pci_get_bar_addr(&dev, 0u);
            bar0_sz = pci_get_bar_size(&dev, 0u);
            if (bar0 != 0ULL) {
                void *mapped = pci_map_bar(bar0, bar0_sz ? (size_t)bar0_sz : (16u * 1024u * 1024u));
                if (mapped) {
                    g_bga_info.lfb_addr = (ipo_paddr_t)bar0;
                }
            }
        }
    }

    g_bga_info.available = true;
    if (!pci_found) {
        g_bga_info.lfb_addr = BGA_DEFAULT_LFB_ADDR;
    }

    uint16_t vram_64k = bga_read_register(VBE_DISPI_INDEX_VIDEO_MEMORY_64K);
    s_bga_vram_bytes = (vram_64k > 0u) ? ((uint32_t)vram_64k * 65536u) : (16u * 1024u * 1024u);
    if (bar0_sz > 0ULL && bar0_sz < (uint64_t)s_bga_vram_bytes) {
        s_bga_vram_bytes = (uint32_t)bar0_sz;
    }
    /* DISPI ID >= 0xB0C2 (ID2+) guarantees 15/16/24/32 bpp LFB support; ID0/ID1 support 8/15/16/24 */
    s_bga_bpp_mask = (1u << 0); /* 8 bpp */
    if (id >= VBE_DISPI_ID1) s_bga_bpp_mask |= (1u << 1) | (1u << 2) | (1u << 3);
    if (id >= VBE_DISPI_ID2) s_bga_bpp_mask |= (1u << 4);

    if (!s_bga_wc_enabled) {
        s_bga_wc_enabled = address_space_mark_lfb_wc(g_bga_info.lfb_addr, (ipo_size_t)s_bga_vram_bytes);
        if (s_bga_wc_enabled) {
            serial_printf("[vbe_bga] ID=0x%x LFB=0x%x VRAM=%u MiB WC=1\n",
                          (unsigned)id, (unsigned)g_bga_info.lfb_addr,
                          (unsigned)(s_bga_vram_bytes / (1024u * 1024u)));
        }
    }

    if (out_info) {
        *out_info = g_bga_info;
    }
    return true;
}

bool vbe_bga_is_available(void) {
    if (!g_bga_info.available) {
        vbe_bga_probe(NULL);
    }
    return g_bga_info.available;
}

static int s_bga_enabled_cached = -1;
static bool s_bga_superseded = false;

void vbe_bga_set_superseded(bool superseded) {
    s_bga_superseded = superseded;
}

bool vbe_bga_is_primary_active(void) {
    return vbe_bga_is_available() && !s_bga_superseded;
}

static void bga_program_mode_regs(uint16_t w, uint16_t h, uint16_t bpp) {
    bga_write_register(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
    bga_write_register(VBE_DISPI_INDEX_XRES, w);
    bga_write_register(VBE_DISPI_INDEX_YRES, h);
    bga_write_register(VBE_DISPI_INDEX_BPP, bpp);
    bga_write_register(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_ENABLED | VBE_DISPI_LFB_ENABLED);
    s_bga_enabled_cached = 1;
}

bool vbe_bga_is_enabled(void) {
    if (!vbe_bga_is_available()) {
        return false;
    }
    if (s_bga_enabled_cached < 0) {
        uint16_t en = bga_read_register(VBE_DISPI_INDEX_ENABLE);
        s_bga_enabled_cached = ((en & VBE_DISPI_ENABLED) != 0) ? 1 : 0;
    }
    return s_bga_enabled_cached != 0;
}

bool vbe_bga_mode_request_valid(int width, int height, int bpp) {
    if (!vbe_bga_is_available() || width <= 0 || height <= 0) {
        return false;
    }
    int bit = -1;
    uint64_t bpp_bytes = 0ULL;
    if (bpp == 8)       { bit = 0; bpp_bytes = 1ULL; }
    else if (bpp == 15) { bit = 1; bpp_bytes = 2ULL; }
    else if (bpp == 16) { bit = 2; bpp_bytes = 2ULL; }
    else if (bpp == 24) { bit = 3; bpp_bytes = 3ULL; }
    else if (bpp == 32) { bit = 4; bpp_bytes = 4ULL; }
    else return false;
    if ((s_bga_bpp_mask & (1u << bit)) == 0u) return false;
    if (s_bga_vram_bytes > 0u) {
        uint64_t need = (uint64_t)(uint32_t)width * (uint64_t)(uint32_t)height * bpp_bytes;
        if (need > (uint64_t)s_bga_vram_bytes) return false;
    }
    return true;
}

void vbe_bga_disable(void) {
    if (vbe_bga_is_available() && !s_bga_superseded) {
        bga_write_register(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
        s_bga_enabled_cached = 0;
    }
}

ipo_paddr_t vbe_bga_get_lfb_address(void) {
    if (!g_bga_info.available) {
        vbe_bga_probe(NULL);
    }
    return g_bga_info.lfb_addr;
}

bool vbe_bga_set_mode(int width, int height, int bpp) {
    if (!vbe_bga_mode_request_valid(width, height, bpp)) {
        return false;
    }

    serial_printf("[vbe_bga] requesting mode %dx%d at %d bpp\n", width, height, bpp);

    if (!s_bga_wc_enabled && s_bga_vram_bytes > 0u) {
        s_bga_wc_enabled = address_space_mark_lfb_wc(g_bga_info.lfb_addr, (ipo_size_t)s_bga_vram_bytes);
        if (s_bga_wc_enabled) {
            serial_printf("[vbe_bga] enabled WC on LFB=0x%x (%u MiB)\n",
                          (unsigned)g_bga_info.lfb_addr,
                          (unsigned)(s_bga_vram_bytes / (1024u * 1024u)));
        }
    }

    bool prev_enabled = vbe_bga_is_enabled();
    int prev_w = g_bga_info.width;
    int prev_h = g_bga_info.height;
    int prev_bpp = g_bga_info.bpp;

    /* Save standard VGA text state before mode switch */
    vga_save_text_state();

    if (width > 0xFFFF || height > 0xFFFF) {
        return false;
    }
    uint16_t req_w16 = (uint16_t)width;
    uint16_t req_h16 = (uint16_t)height;
    bga_program_mode_regs(req_w16, req_h16, (uint16_t)bpp);

    uint16_t actual_width = bga_read_register(VBE_DISPI_INDEX_XRES);
    uint16_t actual_height = bga_read_register(VBE_DISPI_INDEX_YRES);
    uint16_t actual_bpp = bga_read_register(VBE_DISPI_INDEX_BPP);
    uint16_t actual_enable = bga_read_register(VBE_DISPI_INDEX_ENABLE);

    bool device_enabled = ((actual_enable & VBE_DISPI_ENABLED) != 0) &&
                          actual_width > 0 && actual_height > 0 &&
                          actual_bpp == (uint16_t)bpp;
    if (!device_enabled) {
        serial_printf("[vbe_bga] device rejected mode; read back %ux%u at %u bpp (en=0x%x)\n",
                      actual_width, actual_height, actual_bpp, actual_enable);
        s_bga_enabled_cached = 0;
        if (prev_enabled && prev_w > 0 && prev_h > 0 && prev_bpp > 0) {
            bga_program_mode_regs((uint16_t)prev_w, (uint16_t)prev_h, (uint16_t)prev_bpp);
            g_bga_info.width = (int)bga_read_register(VBE_DISPI_INDEX_XRES);
            g_bga_info.height = (int)bga_read_register(VBE_DISPI_INDEX_YRES);
            g_bga_info.bpp = (int)bga_read_register(VBE_DISPI_INDEX_BPP);
        } else {
            /* Disable DISPI framebuffer without restoring text mode so saved
             * text VRAM stays intact across Mode 13h fallback until exit. */
            vbe_bga_disable();
        }
        mouse_set_bounds_from_display();
        return false;
    }

    /* DISPI hardware aligns XRES down to an 8-pixel boundary (e.g. 999 -> 992)
     * and clamps out-of-range requests while staying enabled. */
    bool width_ok = (actual_width == req_w16) ||
                    (req_w16 >= 8u && actual_width == (uint16_t)(req_w16 & ~7u));
    if (!width_ok || actual_height != req_h16) {
        g_bga_info.width = (int)actual_width;
        g_bga_info.height = (int)actual_height;
        g_bga_info.bpp = (int)actual_bpp;
        s_bga_enabled_cached = 1;
        serial_printf("[vbe_bga] device clamped mode %dx%d -> %ux%u at %u bpp\n",
                      width, height, actual_width, actual_height, actual_bpp);
        mouse_set_bounds_from_display();
        return false;
    }

    g_bga_info.width = actual_width;
    g_bga_info.height = actual_height;
    g_bga_info.bpp = actual_bpp;
    s_bga_enabled_cached = 1;
    mouse_set_bounds_from_display();
    return true;
}

void vbe_bga_restore_text_mode(void) {
    virtio_gpu_scanout_disable();
    if (vbe_bga_is_available() && !s_bga_superseded) {
        bga_write_register(VBE_DISPI_INDEX_ENABLE, VBE_DISPI_DISABLED);
        s_bga_enabled_cached = 0;
    }
    vga_set_mode_text_hardware();
    vga_show_cursor();
    vga_sanitize_text_vram();
}

void *vbe_bga_get_framebuffer(void) {
    ipo_paddr_t pa = vbe_bga_get_lfb_address();
    if (pa == 0ULL) return NULL;
    return pci_map_bar((uint64_t)pa, s_bga_vram_bytes ? (size_t)s_bga_vram_bytes : (16u * 1024u * 1024u));
}

int vbe_bga_get_width(void)  { return g_bga_info.width; }
int vbe_bga_get_height(void) { return g_bga_info.height; }
int vbe_bga_get_bpp(void)    { return g_bga_info.bpp; }

uint32_t vbe_bga_get_vram_bytes(void) {
    if (!g_bga_info.available) vbe_bga_probe(NULL);
    return s_bga_vram_bytes;
}

uint32_t vbe_bga_get_supported_bpp_mask(void) {
    if (!g_bga_info.available) vbe_bga_probe(NULL);
    return s_bga_bpp_mask;
}

bool vbe_bga_is_wc_enabled(void) {
    if (!g_bga_info.available) vbe_bga_probe(NULL);
    if (!s_bga_wc_enabled && s_bga_vram_bytes > 0u) {
        s_bga_wc_enabled = address_space_mark_lfb_wc(g_bga_info.lfb_addr, (ipo_size_t)s_bga_vram_bytes);
    }
    return s_bga_wc_enabled;
}
