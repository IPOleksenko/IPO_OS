#include <driver/input/virtio_input.h>
#include <driver/input/keyboard.h>
#include <driver/input/mouse.h>
#include <driver/pci.h>
#include <kernel/smp.h>
#include <memory/address_space.h>
#include <memory/kmalloc.h>
#include <memory/memory_map.h>
#include <system/timer.h>
#include <stdio.h>
#include <string.h>

#define VIO_IN_VENDOR_ID    0x1AF4u
#define VIO_IN_DEV_ID       0x1052u
#define VIO_IN_DEV_ALT_ID   0x1011u

#define VIO_CAP_COMMON      1u
#define VIO_CAP_NOTIFY      2u
#define VIO_CAP_ISR         3u
#define VIO_CAP_DEVICE      4u

#define VIO_EV_SYN          0x00u
#define VIO_EV_KEY          0x01u
#define VIO_EV_REL          0x02u
#define VIO_EV_ABS          0x03u

#define VIO_CFG_UNSET       0x00u
#define VIO_CFG_ID_NAME     0x01u
#define VIO_CFG_EV_BITS     0x11u
#define VIO_CFG_ABS_INFO    0x12u

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} vio_in_desc_t;

typedef struct __attribute__((packed)) {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];
} vio_in_avail_t;

typedef struct __attribute__((packed)) {
    uint32_t id;
    uint32_t len;
} vio_in_used_elem_t;

typedef struct __attribute__((packed)) {
    uint16_t flags;
    uint16_t idx;
    vio_in_used_elem_t ring[];
} vio_in_used_t;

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
} vio_in_common_t;

typedef struct __attribute__((packed)) {
    int32_t min;
    int32_t max;
    int32_t fuzz;
    int32_t flat;
    int32_t res;
} vio_in_absinfo_t;

typedef struct {
    uint8_t  select;
    uint8_t  subsel;
    uint8_t  size;
    uint8_t *reserved;
    size_t   reserved_len;
    size_t   reserved_cap;
    struct {
        char            *str;
        size_t           str_cap;
        uint8_t         *bitmap;
        size_t           bitmap_cap;
        vio_in_absinfo_t abs;
    } u;
} vio_in_cfg_t;

typedef struct __attribute__((packed)) {
    uint16_t type;
    uint16_t code;
    uint32_t value;
} vio_in_event_t;

typedef struct {
    volatile vio_in_common_t *common;
    volatile uint16_t *notify_ptr;
    volatile uint8_t *dev_cfg_mmio;
    size_t dev_cfg_len;
    uint16_t qsz;
    uint16_t last_used;
    vio_in_desc_t *desc;
    vio_in_avail_t *avail;
    vio_in_used_t *used;
    vio_in_event_t *events;

    bool has_abs;
    bool has_rel;
    bool has_kbd;
    int32_t abs_min_x, abs_max_x;
    int32_t abs_min_y, abs_max_y;
    int32_t abs_x, abs_y;
    int32_t rel_dx, rel_dy, rel_dz;
    uint32_t btn_mask;
    bool last_abs;
    bool ptr_dirty;
} vio_in_dev_t;

static vio_in_dev_t *s_vio_devs = NULL;
static uint32_t s_vio_count = 0u;
static uint32_t s_vio_cap = 0u;
static spinlock_t s_vio_poll_lock = {0};
static volatile int s_vio_initialized = 0;

static void *vio_in_map_cap(const pci_device_t *pdev, uint8_t cap_off, size_t *out_len) {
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
    size_t map_len = len ? (size_t)len : 4096u;
    void *ptr = pci_map_bar(base + (uint64_t)off, map_len);
    if (ptr && out_len) *out_len = map_len;
    return ptr;
}

static void vio_in_free_pages(void *ptr, size_t bytes) {
    if (!ptr) return;
    size_t aligned = (bytes + 4095u) & ~(size_t)4095u;
    for (size_t off = 0u; off < aligned; off += 4096u) {
        memory_page_free((uint8_t *)ptr + off);
    }
}

static void vio_in_cfg_free(vio_in_cfg_t *cfg) {
    if (!cfg) return;
    if (cfg->reserved) kfree(cfg->reserved);
    if (cfg->u.str) kfree(cfg->u.str);
    if (cfg->u.bitmap) kfree(cfg->u.bitmap);
    memset(cfg, 0, sizeof(*cfg));
}

static uint8_t vio_in_query_cfg(volatile uint8_t *mmio, size_t mmio_len,
                                vio_in_cfg_t *cfg, uint8_t sel, uint8_t sub) {
    if (!mmio || mmio_len < 8u || !cfg) return 0u;
    mmio[0] = sel;
    mmio[1] = sub;
    __sync_synchronize();
    uint8_t sz = mmio[2];
    size_t max_pay = mmio_len - 8u;
    if ((size_t)sz > max_pay) sz = (uint8_t)max_pay;

    cfg->select = sel;
    cfg->subsel = sub;
    cfg->size = sz;

    if (cfg->reserved_cap < 5u) {
        uint8_t *nr = (uint8_t *)krealloc(cfg->reserved, 5u);
        if (nr) {
            cfg->reserved = nr;
            cfg->reserved_cap = 5u;
        }
    }
    if (cfg->reserved && cfg->reserved_cap >= 5u) {
        for (size_t i = 0u; i < 5u; i++) cfg->reserved[i] = mmio[3u + i];
        cfg->reserved_len = 5u;
    }

    size_t need_cap = (size_t)sz + 1u;
    if (cfg->u.str_cap < need_cap) {
        char *ns = (char *)krealloc(cfg->u.str, need_cap);
        if (ns) {
            cfg->u.str = ns;
            cfg->u.str_cap = need_cap;
        }
    }
    if (cfg->u.bitmap_cap < need_cap) {
        uint8_t *nb = (uint8_t *)krealloc(cfg->u.bitmap, need_cap);
        if (nb) {
            cfg->u.bitmap = nb;
            cfg->u.bitmap_cap = need_cap;
        }
    }

    memset(&cfg->u.abs, 0, sizeof(cfg->u.abs));
    uint8_t *abs_bytes = (uint8_t *)&cfg->u.abs;
    for (uint8_t i = 0u; i < sz; i++) {
        uint8_t v = mmio[8u + i];
        if (cfg->u.str && i < cfg->u.str_cap) cfg->u.str[i] = (char)v;
        if (cfg->u.bitmap && i < cfg->u.bitmap_cap) cfg->u.bitmap[i] = v;
        if (i < sizeof(cfg->u.abs)) abs_bytes[i] = v;
    }
    if (cfg->u.str && sz < cfg->u.str_cap) cfg->u.str[sz] = '\0';
    if (cfg->u.bitmap && sz < cfg->u.bitmap_cap) cfg->u.bitmap[sz] = 0u;
    return sz;
}

static bool vio_in_bit(const uint8_t *bm, uint8_t sz, uint32_t bit) {
    if (!bm) return false;
    uint32_t byte = bit / 8u;
    if (byte >= sz) return false;
    return (bm[byte] & (1u << (bit % 8u))) != 0u;
}

static bool vio_evdev_to_set1(uint16_t code, uint8_t *out_sc, bool *out_e0) {
    *out_e0 = false;
    if (code >= 1u && code <= 88u) {
        *out_sc = (uint8_t)code;
        return true;
    }
    switch (code) {
        case 96u:  *out_sc = 0x1Cu; *out_e0 = true; return true; /* KP_ENTER */
        case 97u:  *out_sc = 0x1Du; *out_e0 = true; return true; /* RIGHTCTRL */
        case 98u:  *out_sc = 0x35u; *out_e0 = true; return true; /* KPSLASH */
        case 99u:  *out_sc = 0x37u; *out_e0 = true; return true; /* SYSRQ */
        case 100u: *out_sc = 0x38u; *out_e0 = true; return true; /* RIGHTALT */
        case 102u: *out_sc = 0x47u; *out_e0 = true; return true; /* HOME */
        case 103u: *out_sc = 0x48u; *out_e0 = true; return true; /* UP */
        case 104u: *out_sc = 0x49u; *out_e0 = true; return true; /* PAGEUP */
        case 105u: *out_sc = 0x4Bu; *out_e0 = true; return true; /* LEFT */
        case 106u: *out_sc = 0x4Du; *out_e0 = true; return true; /* RIGHT */
        case 107u: *out_sc = 0x4Fu; *out_e0 = true; return true; /* END */
        case 108u: *out_sc = 0x50u; *out_e0 = true; return true; /* DOWN */
        case 109u: *out_sc = 0x51u; *out_e0 = true; return true; /* PAGEDOWN */
        case 110u: *out_sc = 0x52u; *out_e0 = true; return true; /* INSERT */
        case 111u: *out_sc = 0x53u; *out_e0 = true; return true; /* DELETE */
        case 125u: *out_sc = 0x5Bu; *out_e0 = true; return true; /* LEFTMETA */
        case 126u: *out_sc = 0x5Cu; *out_e0 = true; return true; /* RIGHTMETA */
        case 127u: *out_sc = 0x5Du; *out_e0 = true; return true; /* COMPOSE */
        default:   return false;
    }
}

static bool vio_in_setup_one(const pci_device_t *pdev) {
    pci_enable_bus_mastering(pdev);
    /* Polling-only VirtIO input driver: disable legacy PCI INTx to avoid shared-IRQ storms */
    uint16_t pci_cmd = pci_read_word(pdev->bus, pdev->slot, pdev->func, 0x04u);
    if ((pci_cmd & 0x0400u) == 0u) {
        pci_write_word(pdev->bus, pdev->slot, pdev->func, 0x04u, (uint16_t)(pci_cmd | 0x0400u));
    }
    uint16_t pci_st = pci_read_word(pdev->bus, pdev->slot, pdev->func, 0x06u);
    if ((pci_st & 0x0010u) == 0u) return false;

    volatile vio_in_common_t *common = NULL;
    volatile uint8_t *notify_base = NULL;
    size_t notify_len = 0u;
    uint32_t notify_mult = 0u;
    volatile uint8_t *dev_cfg_mmio = NULL;
    size_t dev_cfg_len = 0u;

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
            if (ctype == VIO_CAP_COMMON && !common) {
                size_t cl = 0u;
                common = (volatile vio_in_common_t *)vio_in_map_cap(pdev, cap_off, &cl);
                if (cl < sizeof(vio_in_common_t)) common = NULL;
            } else if (ctype == VIO_CAP_NOTIFY && !notify_base && clen >= 20u && cap_off <= 0xE8u) {
                notify_base = (volatile uint8_t *)vio_in_map_cap(pdev, cap_off, &notify_len);
                notify_mult = pci_read_dword(pdev->bus, pdev->slot, pdev->func, (uint8_t)(cap_off + 16u));
            } else if (ctype == VIO_CAP_DEVICE && !dev_cfg_mmio) {
                dev_cfg_mmio = (volatile uint8_t *)vio_in_map_cap(pdev, cap_off, &dev_cfg_len);
            }
        }
        cap_off = next;
    }
    if (visited_caps) kfree(visited_caps);

    if (!common || !notify_base || !dev_cfg_mmio) return false;

    vio_in_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));

    /* Leave dedicated multitouch touchpads / gamepads to their KMD drivers if present */
    uint8_t abs_sz = vio_in_query_cfg(dev_cfg_mmio, dev_cfg_len, &cfg, VIO_CFG_EV_BITS, VIO_EV_ABS);
    if (vio_in_bit(cfg.u.bitmap, abs_sz, 0x2Fu)) { /* ABS_MT_SLOT */
        (void)vio_in_query_cfg(dev_cfg_mmio, dev_cfg_len, &cfg, VIO_CFG_UNSET, 0u);
        vio_in_cfg_free(&cfg);
        return false;
    }
    bool has_abs = (abs_sz > 0u) &&
                   vio_in_bit(cfg.u.bitmap, abs_sz, 0u) &&
                   vio_in_bit(cfg.u.bitmap, abs_sz, 1u);

    uint8_t key_sz = vio_in_query_cfg(dev_cfg_mmio, dev_cfg_len, &cfg, VIO_CFG_EV_BITS, VIO_EV_KEY);
    if (vio_in_bit(cfg.u.bitmap, key_sz, 0x130u) &&
        !vio_in_bit(cfg.u.bitmap, key_sz, 28u)) { /* BTN_GAMEPAD without KEY_ENTER */
        (void)vio_in_query_cfg(dev_cfg_mmio, dev_cfg_len, &cfg, VIO_CFG_UNSET, 0u);
        vio_in_cfg_free(&cfg);
        return false;
    }
    bool has_kbd = (key_sz > 0u) &&
                   (vio_in_bit(cfg.u.bitmap, key_sz, 28u) || /* KEY_ENTER */
                    vio_in_bit(cfg.u.bitmap, key_sz, 57u) || /* KEY_SPACE */
                    vio_in_bit(cfg.u.bitmap, key_sz, 30u));  /* KEY_A */

    uint8_t rel_sz = vio_in_query_cfg(dev_cfg_mmio, dev_cfg_len, &cfg, VIO_CFG_EV_BITS, VIO_EV_REL);
    bool has_rel = (rel_sz > 0u) &&
                   (vio_in_bit(cfg.u.bitmap, rel_sz, 0u) ||
                    vio_in_bit(cfg.u.bitmap, rel_sz, 1u));

    int32_t min_x = 0, max_x = 32767, min_y = 0, max_y = 32767;
    if (has_abs) {
        if (vio_in_query_cfg(dev_cfg_mmio, dev_cfg_len, &cfg, VIO_CFG_ABS_INFO, 0u) >= 8u) {
            min_x = cfg.u.abs.min;
            max_x = cfg.u.abs.max;
        }
        if (vio_in_query_cfg(dev_cfg_mmio, dev_cfg_len, &cfg, VIO_CFG_ABS_INFO, 1u) >= 8u) {
            min_y = cfg.u.abs.min;
            max_y = cfg.u.abs.max;
        }
    }

    uint8_t nsz = vio_in_query_cfg(dev_cfg_mmio, dev_cfg_len, &cfg, VIO_CFG_ID_NAME, 0u);
    char *dev_name = (char *)kmalloc((size_t)nsz + 1u);
    if (dev_name) {
        for (uint8_t j = 0u; j < nsz; j++) dev_name[j] = cfg.u.str ? cfg.u.str[j] : '\0';
        dev_name[nsz] = '\0';
    }
    (void)vio_in_query_cfg(dev_cfg_mmio, dev_cfg_len, &cfg, VIO_CFG_UNSET, 0u);
    vio_in_cfg_free(&cfg);

    common->device_status = 0u;
    uint32_t rt0 = timer_millis();
    while (common->device_status != 0u && timer_elapsed_ms(rt0) < 200u) {
        __asm__ volatile("pause");
    }
    if (common->device_status != 0u) {
        if (dev_name) kfree(dev_name);
        return false;
    }
    common->device_status = 1u | 2u;
    __sync_synchronize();
    common->device_feature_select = 0u;
    common->driver_feature_select = 0u;
    common->driver_feature = 0u;
    common->device_feature_select = 1u;
    uint32_t f_hi = common->device_feature;
    if ((f_hi & 1u) == 0u) {
        common->device_status = 0x80u;
        if (dev_name) kfree(dev_name);
        return false;
    }
    common->driver_feature_select = 1u;
    common->driver_feature = 1u;
    __sync_synchronize();
    common->device_status = 1u | 2u | 8u;
    __sync_synchronize();
    if ((common->device_status & 8u) == 0u) {
        common->device_status = 0x80u;
        if (dev_name) kfree(dev_name);
        return false;
    }

    common->queue_select = 0u;
    __sync_synchronize();
    uint16_t qsz = common->queue_size;
    if (qsz < 2u || (qsz & (uint16_t)(qsz - 1u)) != 0u) {
        common->device_status = 0x80u;
        if (dev_name) kfree(dev_name);
        return false;
    }
    uint64_t n_off = (uint64_t)common->queue_notify_off * (uint64_t)notify_mult;
    if (n_off + 2ULL > (uint64_t)notify_len) {
        common->device_status = 0x80u;
        if (dev_name) kfree(dev_name);
        return false;
    }

    uint32_t desc_bytes = (uint32_t)qsz * (uint32_t)sizeof(vio_in_desc_t);
    uint32_t avail_bytes = 6u + (uint32_t)qsz * 2u;
    uint32_t avail_off = desc_bytes;
    uint32_t used_off = (avail_off + avail_bytes + 4095u) & ~4095u;
    uint32_t used_bytes = 6u + (uint32_t)qsz * (uint32_t)sizeof(vio_in_used_elem_t);
    uint32_t ring_total = (used_off + used_bytes + 4095u) & ~4095u;
    uint32_t ev_total = ((uint32_t)qsz * (uint32_t)sizeof(vio_in_event_t) + 4095u) & ~4095u;

    uint8_t *ring_va = (uint8_t *)memory_pages_alloc_contiguous(ring_total, 4096u);
    vio_in_event_t *ev_va = (vio_in_event_t *)memory_pages_alloc_contiguous(ev_total, 4096u);
    if (!ring_va || !ev_va) {
        vio_in_free_pages(ring_va, ring_total);
        vio_in_free_pages(ev_va, ev_total);
        common->device_status = 0x80u;
        if (dev_name) kfree(dev_name);
        return false;
    }
    uint64_t rphys = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)ring_va, false);
    uint64_t ev_phys = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)ev_va, false);
    if (rphys == 0ULL || ev_phys == 0ULL) {
        vio_in_free_pages(ring_va, ring_total);
        vio_in_free_pages(ev_va, ev_total);
        common->device_status = 0x80u;
        if (dev_name) kfree(dev_name);
        return false;
    }
    memset(ring_va, 0, ring_total);
    memset(ev_va, 0, ev_total);

    if (s_vio_count >= s_vio_cap) {
        uint32_t nc = s_vio_cap ? (s_vio_cap * 2u) : 4u;
        vio_in_dev_t *na = (vio_in_dev_t *)krealloc(s_vio_devs, (size_t)nc * sizeof(vio_in_dev_t));
        if (!na) {
            vio_in_free_pages(ring_va, ring_total);
            vio_in_free_pages(ev_va, ev_total);
            common->device_status = 0x80u;
            if (dev_name) kfree(dev_name);
            return false;
        }
        s_vio_devs = na;
        s_vio_cap = nc;
    }

    vio_in_dev_t *d = &s_vio_devs[s_vio_count];
    memset(d, 0, sizeof(*d));
    d->common = common;
    d->notify_ptr = (volatile uint16_t *)(notify_base + (size_t)n_off);
    d->dev_cfg_mmio = dev_cfg_mmio;
    d->dev_cfg_len = dev_cfg_len;
    d->qsz = qsz;
    d->desc = (vio_in_desc_t *)ring_va;
    d->avail = (vio_in_avail_t *)(ring_va + avail_off);
    d->used = (vio_in_used_t *)(ring_va + used_off);
    d->events = ev_va;
    d->has_abs = has_abs;
    d->has_rel = has_rel;
    d->has_kbd = has_kbd;
    d->abs_min_x = min_x;
    d->abs_max_x = max_x;
    d->abs_min_y = min_y;
    d->abs_max_y = max_y;

    d->avail->flags = 1u; /* NO_INT */
    for (uint16_t idx = 0u; idx < qsz; idx++) {
        d->desc[idx].addr  = ev_phys + (uint64_t)idx * sizeof(vio_in_event_t);
        d->desc[idx].len   = sizeof(vio_in_event_t);
        d->desc[idx].flags = 2u; /* WRITE */
        d->desc[idx].next  = 0u;
        d->avail->ring[idx] = idx;
    }
    __sync_synchronize();
    d->avail->idx = qsz;

    common->queue_msix_vector = 0xFFFFu;
    common->queue_desc_lo   = (uint32_t)rphys;
    common->queue_desc_hi   = (uint32_t)(rphys >> 32);
    common->queue_driver_lo = (uint32_t)(rphys + avail_off);
    common->queue_driver_hi = (uint32_t)((rphys + avail_off) >> 32);
    common->queue_device_lo = (uint32_t)(rphys + used_off);
    common->queue_device_hi = (uint32_t)((rphys + used_off) >> 32);
    __sync_synchronize();
    common->queue_enable = 1u;
    __sync_synchronize();
    common->device_status = 1u | 2u | 8u | 4u; /* DRIVER_OK */
    __sync_synchronize();
    *d->notify_ptr = 0u;

    s_vio_count++;
    printf("[virtio_input] Bound '%s' (%s%s%s)\n",
           (dev_name && dev_name[0]) ? dev_name : "virtio-input",
           has_kbd ? "kbd " : "",
           has_rel ? "mouse " : "",
           has_abs ? "tablet" : "");
    if (dev_name) kfree(dev_name);
    return true;
}

void virtio_input_init(void) {
    if (__atomic_exchange_n(&s_vio_initialized, 1, __ATOMIC_ACQ_REL) != 0) {
        return;
    }
    if (pci_get_count() == 0u) pci_scan_all(NULL, NULL);
    uint32_t pcnt = pci_get_count();
    for (uint32_t i = 0u; i < pcnt; i++) {
        const pci_device_t *pdev = pci_get_device(i);
        if (!pdev || pdev->vendor_id != VIO_IN_VENDOR_ID) continue;
        if (pdev->device_id != VIO_IN_DEV_ID && pdev->device_id != VIO_IN_DEV_ALT_ID) continue;
        (void)vio_in_setup_one(pdev);
    }
}

void virtio_input_poll(void) {
    if (s_vio_count == 0u || !s_vio_devs) return;
    smp_preempt_disable();
    if (!spin_trylock(&s_vio_poll_lock)) {
        smp_preempt_enable();
        return;
    }

    for (uint32_t d_idx = 0u; d_idx < s_vio_count; d_idx++) {
        vio_in_dev_t *d = &s_vio_devs[d_idx];
        bool consumed = false;
        while (d->last_used != d->used->idx) {
            __sync_synchronize();
            uint16_t slot = (uint16_t)(d->last_used & (uint16_t)(d->qsz - 1u));
            uint32_t id = d->used->ring[slot].id;
            if (id < d->qsz) {
                vio_in_event_t ev = d->events[id];
                if (ev.type == VIO_EV_KEY) {
                    if (ev.code == 0x110u) {
                        if (ev.value) d->btn_mask |= (uint32_t)MOUSE_BTN_LEFT;
                        else d->btn_mask &= ~(uint32_t)MOUSE_BTN_LEFT;
                        d->ptr_dirty = true;
                    } else if (ev.code == 0x111u) {
                        if (ev.value) d->btn_mask |= (uint32_t)MOUSE_BTN_RIGHT;
                        else d->btn_mask &= ~(uint32_t)MOUSE_BTN_RIGHT;
                        d->ptr_dirty = true;
                    } else if (ev.code == 0x112u) {
                        if (ev.value) d->btn_mask |= (uint32_t)MOUSE_BTN_MIDDLE;
                        else d->btn_mask &= ~(uint32_t)MOUSE_BTN_MIDDLE;
                        d->ptr_dirty = true;
                    } else {
                        uint8_t sc = 0u;
                        bool e0 = false;
                        if (vio_evdev_to_set1(ev.code, &sc, &e0)) {
                            uint8_t code = ev.value ? sc : (uint8_t)(sc | 0x80u);
                            if (e0) keyboard_inject_hw_pair(0xE0u, code);
                            else keyboard_inject_hw_byte(code);
                        }
                    }
                } else if (ev.type == VIO_EV_REL) {
                    int32_t val = (int32_t)ev.value;
                    if (ev.code == 0u) { d->rel_dx += val; d->last_abs = false; d->ptr_dirty = true; }
                    else if (ev.code == 1u) { d->rel_dy += val; d->last_abs = false; d->ptr_dirty = true; }
                    else if (ev.code == 8u) { d->rel_dz += val; d->ptr_dirty = true; }
                } else if (ev.type == VIO_EV_ABS) {
                    int32_t val = (int32_t)ev.value;
                    if (ev.code == 0u) { d->abs_x = val; d->last_abs = true; d->ptr_dirty = true; }
                    else if (ev.code == 1u) { d->abs_y = val; d->last_abs = true; d->ptr_dirty = true; }
                } else if (ev.type == VIO_EV_SYN && ev.code == 0u) {
                    if (d->ptr_dirty) {
                        if (d->last_abs && d->abs_max_x > d->abs_min_x && d->abs_max_y > d->abs_min_y) {
                            int32_t bw = 0, bh = 0;
                            mouse_get_bounds(&bw, &bh);
                            if (bw <= 0) bw = 320;
                            if (bh <= 0) bh = 200;
                            int64_t rx = (int64_t)d->abs_x - (int64_t)d->abs_min_x;
                            int64_t ry = (int64_t)d->abs_y - (int64_t)d->abs_min_y;
                            int64_t span_x = (int64_t)d->abs_max_x - (int64_t)d->abs_min_x;
                            int64_t span_y = (int64_t)d->abs_max_y - (int64_t)d->abs_min_y;
                            if (rx < 0) rx = 0;
                            if (rx > span_x) rx = span_x;
                            if (ry < 0) ry = 0;
                            if (ry > span_y) ry = span_y;
                            int32_t sx = (int32_t)((rx * (int64_t)bw) / (span_x + 1));
                            int32_t sy = (int32_t)((ry * (int64_t)bh) / (span_y + 1));
                            if (sx >= bw) sx = bw - 1;
                            if (sy >= bh) sy = bh - 1;
                            mouse_inject_event(sx, sy, d->rel_dz, d->btn_mask, true);
                        } else {
                            mouse_inject_event(d->rel_dx, d->rel_dy, d->rel_dz, d->btn_mask, false);
                        }
                        d->rel_dx = 0;
                        d->rel_dy = 0;
                        d->rel_dz = 0;
                        d->ptr_dirty = false;
                    }
                }
                uint16_t aidx = d->avail->idx;
                d->avail->ring[aidx & (uint16_t)(d->qsz - 1u)] = (uint16_t)id;
                __sync_synchronize();
                d->avail->idx = (uint16_t)(aidx + 1u);
                consumed = true;
            }
            d->last_used++;
        }
        if (consumed) {
            __sync_synchronize();
            *d->notify_ptr = 0u;
        }
    }

    spin_unlock(&s_vio_poll_lock);
    smp_preempt_enable();
}

uint32_t virtio_input_get_device_count(void) {
    return s_vio_count;
}
