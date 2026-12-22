#include <driver/pci.h>
#include <ioport.h>
#include <kernel/smp.h>
#include <arch/cpu_regs.h>
#include <memory/kmalloc.h>
#include <memory/address_space.h>
#include <system/timer.h>
#include <string.h>

static pci_device_t *s_pci_devices = NULL;
static uint32_t s_pci_count = 0;
static uint32_t s_pci_capacity = 0;

static spinlock_t s_pci_cfg_lock = {0};
static spinlock_t s_pci_txn_lock = {0};
static spinlock_t s_pci_list_lock = {0};
static spinlock_t s_pci_mmio_lock = {0};

static inline uint16_t pci_le16(const uint8_t *p) {
    uint16_t v = 0u;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint32_t pci_le32(const uint8_t *p) {
    uint32_t v = 0u;
    memcpy(&v, p, sizeof(v));
    return v;
}

uint32_t pci_read_dword(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    uint32_t address = (uint32_t)((1u << 31) |
                                 ((uint32_t)bus << 16) |
                                 ((uint32_t)slot << 11) |
                                 ((uint32_t)func << 8) |
                                 (offset & 0xFC));
    ipo_reg_t f = spin_lock_irqsave(&s_pci_cfg_lock);
    outl(PCI_CONFIG_ADDRESS, address);
    uint32_t val = inl(PCI_CONFIG_DATA);
    spin_unlock_irqrestore(&s_pci_cfg_lock, f);
    return val;
}

uint16_t pci_read_word(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    uint32_t address = (uint32_t)((1u << 31) |
                                 ((uint32_t)bus << 16) |
                                 ((uint32_t)slot << 11) |
                                 ((uint32_t)func << 8) |
                                 (offset & 0xFC));
    ipo_reg_t f = spin_lock_irqsave(&s_pci_cfg_lock);
    outl(PCI_CONFIG_ADDRESS, address);
    uint16_t val = inw((uint16_t)(PCI_CONFIG_DATA + (offset & 2u)));
    spin_unlock_irqrestore(&s_pci_cfg_lock, f);
    return val;
}

uint8_t pci_read_byte(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    uint32_t address = (uint32_t)((1u << 31) |
                                 ((uint32_t)bus << 16) |
                                 ((uint32_t)slot << 11) |
                                 ((uint32_t)func << 8) |
                                 (offset & 0xFC));
    ipo_reg_t f = spin_lock_irqsave(&s_pci_cfg_lock);
    outl(PCI_CONFIG_ADDRESS, address);
    uint8_t val = inb((uint16_t)(PCI_CONFIG_DATA + (offset & 3u)));
    spin_unlock_irqrestore(&s_pci_cfg_lock, f);
    return val;
}

void pci_write_dword(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t val) {
    uint32_t address = (uint32_t)((1u << 31) |
                                 ((uint32_t)bus << 16) |
                                 ((uint32_t)slot << 11) |
                                 ((uint32_t)func << 8) |
                                 (offset & 0xFC));
    ipo_reg_t f = spin_lock_irqsave(&s_pci_cfg_lock);
    outl(PCI_CONFIG_ADDRESS, address);
    outl(PCI_CONFIG_DATA, val);
    spin_unlock_irqrestore(&s_pci_cfg_lock, f);
}

void pci_write_word(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint16_t val) {
    /* Native 16-bit write avoids clearing RW1C bits in the adjacent half (e.g. Status at 0x06) */
    uint32_t address = (uint32_t)((1u << 31) |
                                 ((uint32_t)bus << 16) |
                                 ((uint32_t)slot << 11) |
                                 ((uint32_t)func << 8) |
                                 (offset & 0xFC));
    ipo_reg_t f = spin_lock_irqsave(&s_pci_cfg_lock);
    outl(PCI_CONFIG_ADDRESS, address);
    outw((uint16_t)(PCI_CONFIG_DATA + (offset & 2u)), val);
    spin_unlock_irqrestore(&s_pci_cfg_lock, f);
}

void pci_write_byte(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint8_t val) {
    uint32_t address = (uint32_t)((1u << 31) |
                                 ((uint32_t)bus << 16) |
                                 ((uint32_t)slot << 11) |
                                 ((uint32_t)func << 8) |
                                 (offset & 0xFC));
    ipo_reg_t f = spin_lock_irqsave(&s_pci_cfg_lock);
    outl(PCI_CONFIG_ADDRESS, address);
    outb((uint16_t)(PCI_CONFIG_DATA + (offset & 3u)), val);
    spin_unlock_irqrestore(&s_pci_cfg_lock, f);
}

static char *pci_dup_clean_ascii(const uint8_t *raw, size_t max_len) {
    if (!raw || max_len == 0) return NULL;
    while (max_len > 0 && (*raw == ' ' || *raw == '\t' || *raw == '\r' || *raw == '\n')) {
        raw++;
        max_len--;
    }
    size_t len = 0;
    while (len < max_len && raw[len] != '\0' && raw[len] != '\r' && raw[len] != '\n') {
        if (raw[len] < 0x20 || raw[len] > 0x7E) {
            return NULL;
        }
        len++;
    }
    while (len > 0 && (raw[len - 1] == ' ' || raw[len - 1] == '\t')) {
        len--;
    }
    if (len == 0) return NULL;
    char *out = (char *)kmalloc(len + 1);
    if (!out) return NULL;
    memcpy(out, raw, len);
    out[len] = '\0';
    return out;
}

static void pci_set_str(char **field, char *new_str) {
    if (!new_str) return;
    if (*field) {
        kfree(new_str);
        return;
    }
    *field = new_str;
}

/* Parse VPD (Vital Product Data) buffer for Identifier String (0x82) and VPD-R keywords (0x90: MN, PN) */
static void pci_parse_vpd_bytes(const uint8_t *vpd, size_t len, pci_device_t *dev) {
    size_t pos = 0;
    while (pos < len) {
        uint8_t tag = vpd[pos];
        if (tag == 0x00 || tag == 0xFF || tag == 0x78) break;
        if (tag & 0x80) {
            if (pos + 3 > len) break;
            uint16_t item_len = (uint16_t)vpd[pos + 1] | ((uint16_t)vpd[pos + 2] << 8);
            pos += 3;
            if (pos + item_len > len) break;
            if (tag == 0x82) {
                /* Identifier String Descriptor */
                pci_set_str(&dev->device_name, pci_dup_clean_ascii(vpd + pos, item_len));
            } else if (tag == 0x90) {
                /* VPD-R Read-Only Fields */
                size_t fpos = 0;
                while (fpos + 3 <= item_len) {
                    uint8_t k0 = vpd[pos + fpos];
                    uint8_t k1 = vpd[pos + fpos + 1];
                    uint8_t flen = vpd[pos + fpos + 2];
                    fpos += 3;
                    if (fpos + flen > item_len) break;
                    if (k0 == 'M' && k1 == 'N') {
                        pci_set_str(&dev->vendor_name, pci_dup_clean_ascii(vpd + pos + fpos, flen));
                    } else if (k0 == 'P' && k1 == 'N' && !dev->device_name) {
                        pci_set_str(&dev->device_name, pci_dup_clean_ascii(vpd + pos + fpos, flen));
                    }
                    fpos += flen;
                }
            }
            pos += item_len;
        } else {
            uint8_t item_len = tag & 0x07;
            if (pos + 1 + item_len > len) break;
            pos += 1 + item_len;
        }
    }
}

/* Probe PCI Vital Product Data (VPD) capability (Cap ID 0x03) directly via PCI config space */
static void pci_probe_vpd_capability(pci_device_t *dev) {
    uint16_t status = pci_read_word(dev->bus, dev->slot, dev->func, 0x06);
    if (!(status & 0x0010u)) return; /* No Capabilities List */

    uint8_t cap_ptr = pci_read_byte(dev->bus, dev->slot, dev->func, 0x34) & ~3u;
    uint32_t visited[8] = {0};
    while (cap_ptr >= 0x40u && cap_ptr <= 0xF8u) {
        if (visited[cap_ptr >> 5] & (1u << (cap_ptr & 31u))) break;
        visited[cap_ptr >> 5] |= (1u << (cap_ptr & 31u));
        uint8_t cap_id = pci_read_byte(dev->bus, dev->slot, dev->func, cap_ptr);
        uint8_t next_ptr = pci_read_byte(dev->bus, dev->slot, dev->func, (uint8_t)(cap_ptr + 1u)) & ~3u;
        if (cap_id == 0x03) {
            size_t vpd_cap = 256u;
            uint8_t *vpd_buf = (uint8_t *)kmalloc(vpd_cap);
            if (!vpd_buf) return;
            size_t read_bytes = 0;
            for (uint16_t addr = 0; addr < 0x8000u; addr += 4) {
                if (read_bytes + 4u > vpd_cap) {
                    if (vpd_cap > SIZE_MAX / 2u) break;
                    size_t next_cap = vpd_cap * 2u;
                    uint8_t *nb = (uint8_t *)krealloc(vpd_buf, next_cap);
                    if (!nb) break;
                    vpd_buf = nb;
                    vpd_cap = next_cap;
                }
                pci_write_word(dev->bus, dev->slot, dev->func, (uint8_t)(cap_ptr + 2u), addr & 0x7FFCu);
                uint32_t start_ms = timer_millis();
                uint16_t vpd_addr = 0;
                uint32_t spins = 0u;
                while (spins++ < 100000u) {
                    vpd_addr = pci_read_word(dev->bus, dev->slot, dev->func, (uint8_t)(cap_ptr + 2u));
                    if (vpd_addr & 0x8000u) break;
                    if ((spins & 0xFFu) == 0u && (uint32_t)(timer_millis() - start_ms) >= 50u) break;
                }
                if (!(vpd_addr & 0x8000u)) break;
                uint32_t dword = pci_read_dword(dev->bus, dev->slot, dev->func, (uint8_t)(cap_ptr + 4u));
                memcpy(vpd_buf + addr, &dword, sizeof(dword));
                read_bytes += 4;
                if ((dword & 0xFF) == 0x78 || dword == 0xFFFFFFFFu) break;
            }
            if (read_bytes > 0) {
                pci_parse_vpd_bytes(vpd_buf, read_bytes, dev);
            }
            kfree(vpd_buf);
            return;
        }
        cap_ptr = next_ptr;
    }
}

/* Inspect a PCI Option ROM image (either shadowed in 0xC0000..0xEFFFF or mapped via Expansion ROM BAR) */
static void pci_parse_rom_image(const uint8_t *rom, size_t max_len, pci_device_t *dev, bool direct_bar) {
    if (!rom || max_len < 64) return;
    if (rom[0] != 0x55 || rom[1] != 0xAA) return;

    size_t rom_len = (size_t)rom[2] * 512u;
    if (rom_len == 0 || rom_len > max_len) rom_len = max_len;

    uint16_t pcir_off = pci_le16(rom + 0x18);
    uint16_t pnp_off  = pci_le16(rom + 0x1A);

    bool matches = direct_bar;
    uint16_t vpd_off = 0;

    if (pcir_off >= 0x1C && (size_t)pcir_off + 0x18 <= rom_len &&
        memcmp(rom + pcir_off, "PCIR", 4) == 0) {
        uint16_t rom_ven = pci_le16(rom + pcir_off + 0x04);
        uint16_t rom_dev = pci_le16(rom + pcir_off + 0x06);
        vpd_off          = pci_le16(rom + pcir_off + 0x08);
        uint8_t rom_cls  = rom[pcir_off + 0x0F];
        uint8_t rom_sub  = rom[pcir_off + 0x0E];

        if (rom_ven == dev->vendor_id && rom_dev == dev->device_id) {
            matches = true;
        } else if (!direct_bar && dev->class_code == 0x03 && rom_cls == 0x03 && rom_sub == dev->subclass) {
            matches = true;
        }
    }

    if (!matches) return;

    /* $PnP Expansion Header: 0x0E = manufacturer offset, 0x10 = product offset */
    if (pnp_off >= 0x1C && (size_t)pnp_off + 0x14 <= rom_len &&
        memcmp(rom + pnp_off, "$PnP", 4) == 0) {
        uint16_t mfg_off = pci_le16(rom + pnp_off + 0x0E);
        uint16_t prd_off = pci_le16(rom + pnp_off + 0x10);
        if (mfg_off > 0 && mfg_off < rom_len) {
            pci_set_str(&dev->vendor_name, pci_dup_clean_ascii(rom + mfg_off, rom_len - mfg_off));
        }
        if (prd_off > 0 && prd_off < rom_len) {
            pci_set_str(&dev->device_name, pci_dup_clean_ascii(rom + prd_off, rom_len - prd_off));
        }
    }

    if (vpd_off > 0 && vpd_off < rom_len) {
        pci_parse_vpd_bytes(rom + vpd_off, rom_len - vpd_off, dev);
    }

    /* Display ROMs: extract VBE 2.0 OemVendorNamePtr (0x16), OemProductNamePtr (0x1A), OemStringPtr (0x06) */
    if (dev->class_code == 0x03 && (!dev->vendor_name || !dev->device_name)) {
        for (size_t i = 0; i + 16 < rom_len; i++) {
            if (rom[i] == 'V' && rom[i + 1] == 'E' && rom[i + 2] == 'S' && rom[i + 3] == 'A') {
                size_t wend = (i + 180 < rom_len) ? (i + 180) : rom_len;
                uint32_t last_imm = 0;
                for (size_t k = i + 4; k + 4 < wend; k++) {
                    if (rom[k] == 0x66 && (rom[k + 1] >= 0xB8 && rom[k + 1] <= 0xBB) && k + 6 <= wend) {
                        uint32_t imm = pci_le32(rom + k + 2);
                        if (imm >= 0x20 && imm < rom_len) {
                            last_imm = imm;
                        }
                        k += 5;
                        continue;
                    }
                    if (rom[k] == 0x89 && k + 2 < wend && (rom[k + 1] & 0xC0) == 0x40) {
                        uint8_t disp = rom[k + 2];
                        if (last_imm >= 0x20 && last_imm < rom_len) {
                            if (disp == 0x16 && !dev->vendor_name) {
                                pci_set_str(&dev->vendor_name, pci_dup_clean_ascii(rom + last_imm, rom_len - last_imm));
                            } else if (disp == 0x1A && !dev->device_name) {
                                pci_set_str(&dev->device_name, pci_dup_clean_ascii(rom + last_imm, rom_len - last_imm));
                            } else if (disp == 0x06 && !dev->device_name) {
                                pci_set_str(&dev->device_name, pci_dup_clean_ascii(rom + last_imm, rom_len - last_imm));
                            }
                        }
                    }
                }
                if (dev->vendor_name || dev->device_name) break;
            }
        }
    }

    /* Fallback: scan early ROM header (0x1E..0x180) for an ASCII model string */
    if (!dev->device_name) {
        size_t scan_limit = (rom_len < 0x180) ? rom_len : 0x180;
        for (size_t i = 0x1E; i + 8 < scan_limit; i++) {
            if (i >= pcir_off && i < (size_t)pcir_off + 0x18) continue;
            if (pnp_off && i >= pnp_off && i < (size_t)pnp_off + 0x20) continue;
            size_t slen = 0;
            bool has_alpha = false;
            while (i + slen < scan_limit && rom[i + slen] >= 0x20 && rom[i + slen] <= 0x7E) {
                char c = (char)rom[i + slen];
                if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) has_alpha = true;
                slen++;
            }
            if (has_alpha && slen >= 8 && (i + slen < scan_limit) &&
                (rom[i + slen] == '\0' || rom[i + slen] == '\r' || rom[i + slen] == '\n')) {
                pci_set_str(&dev->device_name, pci_dup_clean_ascii(rom + i, slen));
                break;
            }
            if (slen > 0) i += slen;
        }
    }
}

static uint64_t pci_get_bar_size_unlocked(const pci_device_t *dev, uint8_t bar_idx) {
    if (!dev || !dev->bar || bar_idx >= dev->bar_count) return 0ULL;
    uint8_t off = (uint8_t)(0x10u + bar_idx * 4u);
    uint16_t orig_cmd = pci_read_word(dev->bus, dev->slot, dev->func, 0x04u);
    pci_write_word(dev->bus, dev->slot, dev->func, 0x04u, (uint16_t)(orig_cmd & ~0x0003u));

    uint32_t orig_lo = pci_read_dword(dev->bus, dev->slot, dev->func, off);
    pci_write_dword(dev->bus, dev->slot, dev->func, off, 0xFFFFFFFFu);
    uint32_t mask_lo = pci_read_dword(dev->bus, dev->slot, dev->func, off);
    pci_write_dword(dev->bus, dev->slot, dev->func, off, orig_lo);

    uint64_t size = 0ULL;
    if ((orig_lo & 1u) != 0u) {
        uint32_t m = mask_lo & ~0x3u;
        if (m != 0u) size = (uint64_t)((~m + 1u) & 0xFFFFu);
    } else if (((orig_lo >> 1) & 3u) == 2u && (uint32_t)bar_idx + 1u < dev->bar_count) {
        uint8_t off_hi = (uint8_t)(off + 4u);
        uint32_t orig_hi = pci_read_dword(dev->bus, dev->slot, dev->func, off_hi);
        pci_write_dword(dev->bus, dev->slot, dev->func, off_hi, 0xFFFFFFFFu);
        uint32_t mask_hi = pci_read_dword(dev->bus, dev->slot, dev->func, off_hi);
        pci_write_dword(dev->bus, dev->slot, dev->func, off_hi, orig_hi);
        uint64_t m = ((uint64_t)mask_hi << 32) | (uint64_t)(mask_lo & ~0xFu);
        if (m != 0ULL) size = ~m + 1ULL;
    } else {
        uint32_t m = mask_lo & ~0xFu;
        if (m != 0u) size = (uint64_t)(~m + 1u);
    }

    pci_write_word(dev->bus, dev->slot, dev->func, 0x04u, orig_cmd);
    return size;
}

/* Probe shadowed Option ROMs in 0xC0000..0xEFFFF, then the Expansion ROM BAR */
static void pci_probe_option_roms(pci_device_t *dev) {
    for (uint32_t addr = 0xC0000u; addr < 0xF0000u; addr += 0x800u) {
        const uint8_t *rom = (const uint8_t *)(uintptr_t)addr;
        if (rom[0] == 0x55 && rom[1] == 0xAA) {
            pci_parse_rom_image(rom, 0xF0000u - addr, dev, false);
            if (dev->vendor_name && dev->device_name) return;
        }
    }

    uint8_t hdr = dev->header_type & 0x7Fu;
    uint8_t rom_reg = (hdr == 0x00) ? 0x30 : ((hdr == 0x01) ? 0x38 : 0);
    if (rom_reg == 0) return;

    ipo_reg_t tf = spin_lock_irqsave(&s_pci_txn_lock);
    uint32_t orig_rom = pci_read_dword(dev->bus, dev->slot, dev->func, rom_reg);
    pci_write_dword(dev->bus, dev->slot, dev->func, rom_reg, 0xFFFFF800u);
    uint32_t mask = pci_read_dword(dev->bus, dev->slot, dev->func, rom_reg);
    pci_write_dword(dev->bus, dev->slot, dev->func, rom_reg, orig_rom);

    if (mask == 0 || mask == 0xFFFFFFFFu || (mask & ~0x7FFu) == 0) {
        spin_unlock_irqrestore(&s_pci_txn_lock, tf);
        return;
    }

    uint32_t rom_size = ~(mask & ~0x7FFu) + 1u;
    if (rom_size == 0) {
        spin_unlock_irqrestore(&s_pci_txn_lock, tf);
        return;
    }

    uint32_t map_addr = orig_rom & ~0x7FFu;
    if (map_addr < 0x01000000u || map_addr >= 0xFEC00000u || map_addr > 0xFEC00000u - rom_size) {
        /* Keep temporary Expansion ROM mapping strictly below IOAPIC (0xFEC00000). */
        if (rom_size > 0x00400000u) {
            spin_unlock_irqrestore(&s_pci_txn_lock, tf);
            return;
        }
        map_addr = 0xFE800000u;
    }

    /* Avoid overlapping an already-assigned BAR (using actual BAR size) on any scanned device. */
    for (uint32_t i = 0; i < s_pci_count; i++) {
        const pci_device_t *other = &s_pci_devices[i];
        for (size_t b = 0; b < other->bar_count; b++) {
            if (pci_bar_is_io(other, (uint8_t)b)) continue;
            uint64_t ba = pci_get_bar_addr(other, (uint8_t)b);
            if (ba != 0ULL && ba < 0x100000000ULL) {
                uint64_t bs = pci_get_bar_size_unlocked(other, (uint8_t)b);
                if (bs == 0ULL) bs = 0x1000ULL;
                if (ba < (uint64_t)map_addr + (uint64_t)rom_size &&
                    ba + bs > (uint64_t)map_addr) {
                    spin_unlock_irqrestore(&s_pci_txn_lock, tf);
                    return;
                }
            }
            if (pci_bar_is_64bit(other, (uint8_t)b)) b++;
        }
    }

    uint16_t orig_cmd = pci_read_word(dev->bus, dev->slot, dev->func, 0x04);
    pci_write_dword(dev->bus, dev->slot, dev->func, rom_reg, map_addr | 1u);
    pci_write_word(dev->bus, dev->slot, dev->func, 0x04, (uint16_t)(orig_cmd | 0x0002u));

    const uint8_t *mapped_rom = (const uint8_t *)(uintptr_t)map_addr;
    if (mapped_rom[0] == 0x55 && mapped_rom[1] == 0xAA) {
        pci_parse_rom_image(mapped_rom, rom_size, dev, true);
    }

    pci_write_dword(dev->bus, dev->slot, dev->func, rom_reg, orig_rom);
    pci_write_word(dev->bus, dev->slot, dev->func, 0x04, orig_cmd);
    spin_unlock_irqrestore(&s_pci_txn_lock, tf);
}

/* Probe SMBIOS Type 41 (Onboard Devices Extended Information) in 0xF0000..0xFFFFF */
static void pci_probe_smbios(pci_device_t *dev) {
    for (uint32_t addr = 0xF0000u; addr < 0x100000u; addr += 16) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)addr;
        if (memcmp(p, "_SM_", 4) != 0) continue;
        uint8_t ep_len = p[5];
        if (ep_len < 0x1E || addr + ep_len > 0x100000u) continue;
        uint8_t sum = 0;
        for (uint8_t i = 0; i < ep_len; i++) sum = (uint8_t)(sum + p[i]);
        if (sum != 0) continue;

        uint16_t tbl_len = pci_le16(p + 0x16);
        uint32_t tbl_addr = pci_le32(p + 0x18);
        uint16_t num_structs = pci_le16(p + 0x1C);
    /* Validate SMBIOS table address falls within plausible RAM/BIOS region (avoid faulting on corrupt ptr) */
    uint64_t tbl_end = (uint64_t)tbl_addr + (uint64_t)tbl_len;
    if (tbl_addr == 0 || tbl_len == 0 || tbl_end > 0x100000000ULL ||
        !arch_mmu_is_vaddr_mapped((ipo_vaddr_t)tbl_addr) ||
        !arch_mmu_is_vaddr_mapped((ipo_vaddr_t)(tbl_end - 1ULL))) {
        break;
    }

        const uint8_t *cur = (const uint8_t *)(uintptr_t)tbl_addr;
        const uint8_t *end = cur + tbl_len;
        for (uint16_t s = 0; s < num_structs && cur + 4 <= end; s++) {
            uint8_t type = cur[0];
            uint8_t hlen = cur[1];
            if (hlen < 4 || cur + hlen > end) break;
            const uint8_t *str_area = cur + hlen;
            const uint8_t *next = str_area;
            while (next + 1 < end && !(next[0] == 0 && next[1] == 0)) next++;
            if (next + 1 >= end) break;
            next += 2;

            if (type == 41 && hlen >= 11) {
                uint8_t str_idx = cur[4];
                uint8_t bus_num = cur[9];
                uint8_t dev_fn  = cur[10];
                if (bus_num == dev->bus && dev_fn == ((dev->slot << 3) | dev->func) && str_idx > 0) {
                    const uint8_t *sp = str_area;
                    uint8_t idx = 1;
                    while (sp < next - 2 && idx < str_idx) {
                        while (sp < next - 2 && *sp != 0) sp++;
                        sp++;
                        idx++;
                    }
                    if (idx == str_idx && sp < next - 2 && *sp != 0) {
                        pci_set_str(&dev->device_name, pci_dup_clean_ascii(sp, (size_t)(next - sp)));
                    }
                }
            }
            if (type == 127) break;
            cur = next;
        }
        break;
    }
}

static void pci_probe_hardware_strings(pci_device_t *dev) {
    pci_probe_vpd_capability(dev);
    pci_probe_option_roms(dev);
    pci_probe_smbios(dev);
}

static bool pci_store_device(const pci_device_t *dev) {
    if (s_pci_count >= s_pci_capacity) {
        uint32_t new_cap = (s_pci_capacity == 0) ? 8u : s_pci_capacity * 2u;
        size_t alloc_bytes = 0u;
        if (new_cap <= s_pci_capacity ||
            !ipo_size_mul_ok((size_t)new_cap, sizeof(pci_device_t), &alloc_bytes)) {
            return false;
        }
        pci_device_t *new_arr = (pci_device_t *)kmalloc(alloc_bytes);
        if (!new_arr) return false;
        if (s_pci_devices && s_pci_count > 0) {
            memcpy(new_arr, s_pci_devices, s_pci_count * sizeof(pci_device_t));
            kfree(s_pci_devices);
        }
        s_pci_devices = new_arr;
        s_pci_capacity = new_cap;
    }
    s_pci_devices[s_pci_count++] = *dev;
    return true;
}

static bool pci_device_add_bar(pci_device_t *dev, uint32_t val) {
    if (!dev) return false;
    if (dev->bar_count >= dev->bar_cap) {
        size_t new_cap = (dev->bar_cap == 0) ? 4u : (dev->bar_cap * 2u);
        size_t alloc_bytes = 0u;
        if (new_cap <= dev->bar_cap ||
            !ipo_size_mul_ok(new_cap, sizeof(uint32_t), &alloc_bytes)) {
            return false;
        }
        uint32_t *new_bar = (uint32_t *)krealloc(dev->bar, alloc_bytes);
        if (!new_bar) return false;
        dev->bar = new_bar;
        dev->bar_cap = new_cap;
    }
    dev->bar[dev->bar_count++] = val;
    return true;
}

uint32_t pci_scan_all(void (*callback)(const pci_device_t *dev, void *user_data), void *user_data) {
    spin_lock_nopreempt(&s_pci_list_lock);
    for (uint32_t i = 0; i < s_pci_count; i++) {
        if (s_pci_devices[i].vendor_name) {
            kfree(s_pci_devices[i].vendor_name);
            s_pci_devices[i].vendor_name = NULL;
        }
        if (s_pci_devices[i].device_name) {
            kfree(s_pci_devices[i].device_name);
            s_pci_devices[i].device_name = NULL;
        }
        if (s_pci_devices[i].bar) {
            kfree(s_pci_devices[i].bar);
            s_pci_devices[i].bar = NULL;
        }
        s_pci_devices[i].bar_count = 0;
        s_pci_devices[i].bar_cap = 0;
    }
    s_pci_count = 0;

    for (uint16_t bus = 0; bus < 256; bus++) {
        bool bus_has_device = false;

        for (uint8_t slot = 0; slot < 32; slot++) {
            uint16_t ven = pci_read_word((uint8_t)bus, slot, 0, 0x00);
            if (ven == 0xFFFF || ven == 0x0000) {
                continue;
            }

            bus_has_device = true;
            uint8_t header_type = pci_read_byte((uint8_t)bus, slot, 0, 0x0E);
            uint8_t max_func = (header_type & 0x80) ? 8 : 1;

            for (uint8_t func = 0; func < max_func; func++) {
                uint16_t func_ven = pci_read_word((uint8_t)bus, slot, func, 0x00);
                if (func_ven == 0xFFFF || func_ven == 0x0000) {
                    continue;
                }

                pci_device_t dev;
                memset(&dev, 0, sizeof(dev));
                dev.bus = (uint8_t)bus;
                dev.slot = slot;
                dev.func = func;
                dev.vendor_id = func_ven;
                dev.device_id = pci_read_word((uint8_t)bus, slot, func, 0x02);
                dev.revision_id = pci_read_byte((uint8_t)bus, slot, func, 0x08);

                uint16_t class_rev = pci_read_word((uint8_t)bus, slot, func, 0x0A);
                dev.class_code = (uint8_t)(class_rev >> 8);
                dev.subclass   = (uint8_t)(class_rev & 0xFF);
                dev.prog_if    = pci_read_byte((uint8_t)bus, slot, func, 0x09);
                dev.header_type= pci_read_byte((uint8_t)bus, slot, func, 0x0E);

                uint8_t hdr_kind = dev.header_type & 0x7Fu;
                if (hdr_kind == 0x00) {
                    dev.subsys_vendor_id = pci_read_word((uint8_t)bus, slot, func, 0x2C);
                    dev.subsys_id        = pci_read_word((uint8_t)bus, slot, func, 0x2E);
                }

                uint8_t bar_end_off = (hdr_kind == 0x00) ? 0x28 : ((hdr_kind == 0x01) ? 0x18 : 0x14);
                for (uint8_t off = 0x10; off < bar_end_off; off += 4) {
                    (void)pci_device_add_bar(&dev, pci_read_dword((uint8_t)bus, slot, func, off));
                }
                dev.bar0 = (dev.bar_count > 0 && dev.bar) ? dev.bar[0] : 0;
                dev.irq = pci_read_byte((uint8_t)bus, slot, func, 0x3C);

                pci_probe_hardware_strings(&dev);
                if (pci_store_device(&dev)) {
                    if (callback) {
                        callback(&dev, user_data);
                    }
                } else {
                    if (dev.vendor_name) kfree(dev.vendor_name);
                    if (dev.device_name) kfree(dev.device_name);
                    if (dev.bar) kfree(dev.bar);
                }
            }
        }

        /* Continue scanning all 256 buses so extra host/root buses (e.g. pxb-pcie,
         * multi-socket server platforms) are discovered even with sparse bus numbers. */
        (void)bus_has_device;
    }

    uint32_t ret = s_pci_count;
    spin_unlock_nopreempt(&s_pci_list_lock);
    return ret;
}

uint32_t pci_get_count(void) {
    spin_lock_nopreempt(&s_pci_list_lock);
    uint32_t c = s_pci_count;
    spin_unlock_nopreempt(&s_pci_list_lock);
    if (c == 0) {
        return pci_scan_all(NULL, NULL);
    }
    return c;
}

const pci_device_t *pci_get_device(uint32_t index) {
    spin_lock_nopreempt(&s_pci_list_lock);
    uint32_t c = s_pci_count;
    spin_unlock_nopreempt(&s_pci_list_lock);
    if (c == 0) {
        pci_scan_all(NULL, NULL);
    }
    spin_lock_nopreempt(&s_pci_list_lock);
    const pci_device_t *res = (index < s_pci_count) ? &s_pci_devices[index] : NULL;
    spin_unlock_nopreempt(&s_pci_list_lock);
    return res;
}

bool pci_find_device(uint16_t vendor_id, uint16_t device_id, pci_device_t *out_dev) {
    spin_lock_nopreempt(&s_pci_list_lock);
    uint32_t c = s_pci_count;
    spin_unlock_nopreempt(&s_pci_list_lock);
    if (c == 0) {
        pci_scan_all(NULL, NULL);
    }

    spin_lock_nopreempt(&s_pci_list_lock);
    for (uint32_t i = 0; i < s_pci_count; i++) {
        if (s_pci_devices[i].vendor_id == vendor_id && s_pci_devices[i].device_id == device_id) {
            if (out_dev) {
                *out_dev = s_pci_devices[i];
            }
            spin_unlock_nopreempt(&s_pci_list_lock);
            return true;
        }
    }
    spin_unlock_nopreempt(&s_pci_list_lock);
    return false;
}

bool pci_find_class(uint8_t class_code, uint8_t subclass, pci_device_t *out_dev) {
    spin_lock_nopreempt(&s_pci_list_lock);
    uint32_t c = s_pci_count;
    spin_unlock_nopreempt(&s_pci_list_lock);
    if (c == 0) {
        pci_scan_all(NULL, NULL);
    }

    spin_lock_nopreempt(&s_pci_list_lock);
    for (uint32_t i = 0; i < s_pci_count; i++) {
        if (s_pci_devices[i].class_code == class_code && s_pci_devices[i].subclass == subclass) {
            if (out_dev) {
                *out_dev = s_pci_devices[i];
            }
            spin_unlock_nopreempt(&s_pci_list_lock);
            return true;
        }
    }
    spin_unlock_nopreempt(&s_pci_list_lock);
    return false;
}

void pci_enable_bus_mastering(const pci_device_t *dev) {
    if (!dev) return;
    uint16_t cmd = pci_read_word(dev->bus, dev->slot, dev->func, 0x04);
    cmd |= 0x0007u; /* Bit 0: I/O Space, Bit 1: Memory Space, Bit 2: Bus Master */
    pci_write_word(dev->bus, dev->slot, dev->func, 0x04, cmd);
}

bool pci_bar_is_io(const pci_device_t *dev, uint8_t bar_idx) {
    if (!dev || !dev->bar || bar_idx >= dev->bar_count) return false;
    /* Walk BAR slots so upper 32 bits of a 64-bit MMIO BAR are never mistaken for I/O. */
    for (uint8_t i = 0u; i < dev->bar_count; i++) {
        if (i == bar_idx) {
            return (dev->bar[i] & 1u) != 0u;
        }
        if ((dev->bar[i] & 1u) == 0u && ((dev->bar[i] >> 1) & 3u) == 2u) {
            if ((uint8_t)(i + 1u) == bar_idx) return false;
            i++;
        }
    }
    return false;
}

bool pci_bar_is_64bit(const pci_device_t *dev, uint8_t bar_idx) {
    if (!dev || !dev->bar || bar_idx >= dev->bar_count) return false;
    uint32_t lo = dev->bar[bar_idx];
    if ((lo & 1u) != 0u) return false;
    return ((lo >> 1) & 3u) == 2u;
}

uint64_t pci_get_bar_addr(const pci_device_t *dev, uint8_t bar_idx) {
    if (!dev || !dev->bar || bar_idx >= dev->bar_count) return 0ULL;
    uint32_t lo = dev->bar[bar_idx];
    if (lo == 0u) return 0ULL;
    if ((lo & 1u) != 0u) {
        return (uint64_t)(lo & ~0x3u);
    }
    uint64_t addr = (uint64_t)(lo & ~0xFu);
    if (((lo >> 1) & 3u) == 2u && (uint32_t)bar_idx + 1u < dev->bar_count) {
        addr |= ((uint64_t)dev->bar[bar_idx + 1u] << 32);
    }
    return addr;
}

uint64_t pci_get_bar_size(const pci_device_t *dev, uint8_t bar_idx) {
    if (!dev || !dev->bar || bar_idx >= dev->bar_count) return 0ULL;
    ipo_reg_t flags = spin_lock_irqsave(&s_pci_txn_lock);
    uint64_t size = pci_get_bar_size_unlocked(dev, bar_idx);
    spin_unlock_irqrestore(&s_pci_txn_lock, flags);
    return size;
}

static uint32_t s_pci_mmio64_cursor = 0xF2000000u;

void *pci_map_bar(uint64_t phys_addr, size_t size) {
    if (phys_addr == 0ULL || size == 0u) return NULL;
    if (phys_addr < 0x100000000ULL && size <= 0x100000000ULL - phys_addr) {
        return (void *)(uintptr_t)phys_addr;
    }
    if (arch_mmu_get_paging_levels() < 4u) {
        return NULL;
    }
    uint32_t page_off = (uint32_t)(phys_addr & 0xFFFu);
    if (size > SIZE_MAX - (size_t)page_off - 4095u) return NULL;
    uint64_t phys_base = phys_addr & ~0xFFFULL;
    size_t aligned_len = (size + (size_t)page_off + 4095u) & ~4095u;
    if (aligned_len == 0u) return NULL;

    spin_lock_nopreempt(&s_pci_mmio_lock);
    ipo_vaddr_t va_base = (ipo_vaddr_t)s_pci_mmio64_cursor;
    /* Avoid overlapping an already-assigned BAR or self-collision when allocating MMIO window. */
    spin_lock_nopreempt(&s_pci_list_lock);
    for (;;) {
        if (va_base >= 0xFE000000u || va_base > 0xFE000000u - (ipo_vaddr_t)aligned_len) {
            spin_unlock_nopreempt(&s_pci_list_lock);
            spin_unlock_nopreempt(&s_pci_mmio_lock);
            return NULL;
        }
        bool clash = false;
        for (uint32_t i = 0; i < s_pci_count && !clash; i++) {
            const pci_device_t *d = &s_pci_devices[i];
            for (size_t b = 0; b < d->bar_count; b++) {
                if (pci_bar_is_io(d, (uint8_t)b)) continue;
                uint64_t ba = pci_get_bar_addr(d, (uint8_t)b);
                if (ba != 0ULL && ba < 0x100000000ULL) {
                    uint64_t bs = pci_get_bar_size(d, (uint8_t)b);
                    if (bs == 0ULL) bs = 0x1000ULL;
                    if (ba + bs > va_base && ba < (uint64_t)va_base + aligned_len) {
                        clash = true;
                        break;
                    }
                }
                if (pci_bar_is_64bit(d, (uint8_t)b)) b++;
            }
        }
        if (!clash) break;
        va_base += 0x00010000u;
    }
    spin_unlock_nopreempt(&s_pci_list_lock);

    size_t pages = aligned_len / 4096u;
    ipo_reg_t flags = ADDRESS_SPACE_PAGE_PRESENT | ADDRESS_SPACE_PAGE_WRITABLE | ADDRESS_SPACE_PAGE_CACHE_DISABLE;
    for (size_t p = 0; p < pages; p++) {
        if (!address_space_map_kernel(va_base + (ipo_vaddr_t)(p * 4096u),
                                      phys_base + (uint64_t)p * 4096ULL, flags)) {
            spin_unlock_nopreempt(&s_pci_mmio_lock);
            return NULL;
        }
    }
    s_pci_mmio64_cursor = (uint32_t)(va_base + aligned_len);
    spin_unlock_nopreempt(&s_pci_mmio_lock);
    return (void *)(uintptr_t)(va_base + page_off);
}

