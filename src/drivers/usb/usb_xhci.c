#include <driver/usb/usb_xhci.h>
#include <driver/usb/usb_hid.h>
#include <driver/pci.h>
#include <driver/storage/block_dev.h>
#include <kernel/smp.h>
#include <memory/address_space.h>
#include <memory/memory_map.h>
#include <memory/kmalloc.h>
#include <system/timer.h>
#include <ioport.h>
#include <stdio.h>
#include <string.h>

#define XHCI_TRB_NORMAL        1u
#define XHCI_TRB_SETUP         2u
#define XHCI_TRB_DATA          3u
#define XHCI_TRB_STATUS        4u
#define XHCI_TRB_LINK          6u
#define XHCI_TRB_ENABLE_SLOT   9u
#define XHCI_TRB_DISABLE_SLOT  10u
#define XHCI_TRB_ADDRESS_DEV   11u
#define XHCI_TRB_CONFIG_EP     12u
#define XHCI_TRB_EVAL_CTX      13u
#define XHCI_TRB_RESET_EP      14u
#define XHCI_TRB_STOP_EP       15u
#define XHCI_TRB_SET_TR_DEQ    16u
#define XHCI_TRB_TRANSFER_EVT  32u
#define XHCI_TRB_CMD_COMP_EVT  33u

#define XHCI_RING_TRBS         256u
#define XHCI_EP_RING_TRBS      64u
#define XHCI_MAX_HUB_DEPTH     5u

#define USB_DESC_DEVICE        0x01u
#define USB_DESC_CONFIG        0x02u
#define USB_DESC_INTERFACE     0x04u
#define USB_DESC_ENDPOINT      0x05u
#define USB_DESC_HUB           0x29u
#define USB_DESC_SS_HUB        0x2Au

#define USB_FEAT_PORT_RESET    4u
#define USB_FEAT_PORT_POWER    8u

typedef struct __attribute__((packed)) {
    uint32_t dw0;
    uint32_t dw1;
    uint32_t dw2;
    uint32_t dw3;
} xhci_trb_t;

typedef struct __attribute__((packed)) {
    uint64_t base;
    uint32_t size;
    uint32_t rsvd;
} xhci_erst_entry_t;

typedef struct __attribute__((packed)) {
    uint32_t sig;
    uint32_t tag;
    uint32_t xfer_len;
    uint8_t  flags;
    uint8_t  lun;
    uint8_t  cb_len;
    uint8_t  cb[16];
} usb_cbw_t;

typedef struct __attribute__((packed)) {
    uint32_t sig;
    uint32_t tag;
    uint32_t residue;
    uint8_t  status;
} usb_csw_t;

typedef struct {
    xhci_trb_t *trbs;
    uint64_t    pa;
    uint32_t    count;
    uint32_t    enq;
    uint8_t     cycle;
} xhci_ring_t;

typedef struct xhci_ctrl xhci_ctrl_t;

typedef struct {
    xhci_ctrl_t *ctrl;
    uint8_t      slot_id;
    uint8_t      dci;
    uint16_t     mps;
    bool         is_kbd;
    xhci_ring_t  intr_ring;
    uint8_t     *rep_buf;
    uint64_t     rep_pa;
    usb_hid_kbd_state_t kbd;
} xhci_hid_dev_t;

typedef struct {
    xhci_ctrl_t *ctrl;
    uint8_t      slot_id;
    uint8_t      in_dci;
    uint8_t      out_dci;
    uint16_t     in_mps;
    uint16_t     out_mps;
    xhci_ring_t  ep0_ring;
    xhci_ring_t  in_ring;
    xhci_ring_t  out_ring;
    uint8_t     *dev_ctx;
    uint64_t     dev_ctx_pa;
    uint8_t     *bounce; /* 4 KiB aligned */
    uint64_t     bounce_pa;
    uint32_t     sector_size;
    uint64_t     total_sectors;
    uint32_t     next_tag;
} xhci_msc_dev_t;

struct xhci_ctrl {
    volatile uint8_t *cap;
    volatile uint8_t *op;
    volatile uint8_t *rt;
    volatile uint32_t *db;
    uint8_t  max_slots;
    uint8_t  max_ports;
    uint16_t scratch_cnt;
    uint32_t ctx_size;
    bool     ac64;
    bool     dead;
    uint32_t evt_count;
    uint32_t xfer_slots;

    uint64_t *dcbaa;
    uint64_t  dcbaa_pa;
    uint64_t *scratch_arr;
    void    **scratch_pages;
    uint16_t  scratch_alloc_cnt;
    xhci_ring_t cmd_ring;
    xhci_trb_t *evt_ring;
    uint64_t    evt_pa;
    xhci_erst_entry_t *erst;
    uint64_t    erst_pa;
    uint32_t    evt_deq;
    uint8_t     evt_cycle;

    uint8_t  *input_ctx;
    uint64_t  input_ctx_pa;
    uint8_t  *ctrl_buf;
    uint64_t  ctrl_buf_pa;

    /* Last completion event observed during blocking wait, indexed by slot * 32 + dci */
    volatile bool     cmd_done;
    volatile uint8_t  cmd_cc;
    volatile uint8_t  cmd_slot;
    volatile uint8_t *xfer_done;
    volatile uint8_t *xfer_cc;
    volatile uint32_t *xfer_rem;

    xhci_hid_dev_t *hids;
    uint32_t hid_count;
    uint32_t hid_cap;

    xhci_ring_t *hub_rings;
    uint32_t hub_ring_count;
    uint32_t hub_ring_cap;

    spinlock_t lock;
    struct xhci_ctrl *next;
};

static xhci_ctrl_t *s_xhci_list = NULL;
static uint32_t s_xhci_msc_count = 0u;
static uint32_t s_xhci_hid_count = 0u;

static inline uint64_t usb_v2p(const void *p) {
    if (!p) return 0ULL;
    ipo_paddr_t pa = address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)p, false);
    return (uint64_t)pa;
}

static inline bool xhci_pa_ok(const xhci_ctrl_t *c, uint64_t pa) {
    if (pa == 0ULL) return false;
    if (!c->ac64 && pa >= 0x100000000ULL) return false;
    return true;
}

static inline uint32_t xhci_xfer_idx(const xhci_ctrl_t *c, uint8_t slot, uint8_t dci) {
    uint32_t idx = (uint32_t)slot * 32u + (uint32_t)(dci & 0x1Fu);
    if (!c->xfer_done || (uint32_t)slot >= c->xfer_slots) return 0u;
    return idx;
}

static inline uint32_t xhci_rd32(volatile uint8_t *base, uint32_t off) {
    return *(volatile uint32_t *)(base + off);
}

static inline void xhci_wr32(volatile uint8_t *base, uint32_t off, uint32_t val) {
    *(volatile uint32_t *)(base + off) = val;
}

static inline void xhci_wr64(volatile uint8_t *base, uint32_t off, uint64_t val) {
    *(volatile uint32_t *)(base + off) = (uint32_t)val;
    *(volatile uint32_t *)(base + off + 4u) = (uint32_t)(val >> 32);
}

static void xhci_delay_ms(uint32_t ms) {
    uint32_t start = timer_millis();
    while (timer_elapsed_ms(start) < ms) {
        __asm__ volatile("pause");
    }
}

static bool xhci_ring_alloc(const xhci_ctrl_t *c, xhci_ring_t *r, uint32_t trbs) {
    if (trbs < 2u || trbs > 256u) return false;
    void *pg = memory_page_alloc();
    if (!pg) return false;
    uint64_t pa = usb_v2p(pg);
    if (!xhci_pa_ok(c, pa)) {
        memory_page_free(pg);
        return false;
    }
    memset(pg, 0, 4096u);
    r->trbs = (xhci_trb_t *)pg;
    r->pa = pa;
    r->count = trbs;
    r->enq = 0u;
    r->cycle = 1u;
    return true;
}

static void xhci_ring_free(xhci_ring_t *r) {
    if (r && r->trbs) {
        memory_page_free(r->trbs);
        r->trbs = NULL;
        r->pa = 0ULL;
        r->count = 0u;
        r->enq = 0u;
    }
}

static void xhci_ring_enq(xhci_ring_t *r, uint32_t dw0, uint32_t dw1, uint32_t dw2, uint32_t dw3) {
    if (!r || !r->trbs || r->count < 2u) return;
    uint32_t idx = r->enq;
    r->trbs[idx].dw0 = dw0;
    r->trbs[idx].dw1 = dw1;
    r->trbs[idx].dw2 = dw2;
    __asm__ volatile("" ::: "memory");
    r->trbs[idx].dw3 = dw3 | (uint32_t)(r->cycle & 1u);

    idx++;
    if (idx >= r->count - 1u) {
        xhci_trb_t *lnk = &r->trbs[r->count - 1u];
        lnk->dw0 = (uint32_t)r->pa;
        lnk->dw1 = (uint32_t)(r->pa >> 32);
        lnk->dw2 = 0u;
        __asm__ volatile("" ::: "memory");
        lnk->dw3 = (XHCI_TRB_LINK << 10) | 0x02u | (uint32_t)(r->cycle & 1u);
        r->enq = 0u;
        r->cycle ^= 1u;
    } else {
        r->enq = idx;
    }
}

static void xhci_rearm_hid(xhci_ctrl_t *c, xhci_hid_dev_t *h) {
    xhci_ring_enq(&h->intr_ring,
                  (uint32_t)h->rep_pa, (uint32_t)(h->rep_pa >> 32),
                  (uint32_t)h->mps, (XHCI_TRB_NORMAL << 10) | 0x20u);
    __asm__ volatile("mfence" ::: "memory");
    c->db[h->slot_id] = (uint32_t)h->dci;
}

static void xhci_service_events_locked(xhci_ctrl_t *c) {
    if (c->dead || !c->evt_ring || c->evt_count == 0u) return;
    uint32_t max_ev = c->evt_count * 2u;
    uint32_t guard = 0u;
    while (guard++ < max_ev) {
        volatile xhci_trb_t *ev = &c->evt_ring[c->evt_deq];
        uint32_t dw3 = ev->dw3;
        if ((dw3 & 1u) != (uint32_t)c->evt_cycle) {
            break;
        }
        __asm__ volatile("lfence" ::: "memory");
        uint32_t type = (dw3 >> 10) & 0x3Fu;
        uint32_t dw2 = ev->dw2;
        uint8_t cc = (uint8_t)(dw2 >> 24);
        uint8_t slot = (uint8_t)(dw3 >> 24);
        uint8_t epid = (uint8_t)((dw3 >> 16) & 0x1Fu);

        c->evt_deq++;
        if (c->evt_deq >= c->evt_count) {
            c->evt_deq = 0u;
            c->evt_cycle ^= 1u;
        }
        uint64_t erdp = c->evt_pa + (uint64_t)c->evt_deq * 16ULL;
        xhci_wr64(c->rt + 0x20u, 0x18u, erdp | 0x08ULL);

        if (type == XHCI_TRB_CMD_COMP_EVT) {
            c->cmd_cc = cc;
            c->cmd_slot = slot;
            c->cmd_done = true;
        } else if (type == XHCI_TRB_TRANSFER_EVT) {
            bool is_hid = false;
            for (uint32_t i = 0u; i < c->hid_count; i++) {
                xhci_hid_dev_t *h = &c->hids[i];
                if (h->slot_id == slot && h->dci == epid) {
                    is_hid = true;
                    if (cc == 1u || cc == 13u) {
                        size_t rem = dw2 & 0xFFFFFFu;
                        size_t got = (rem < h->mps) ? (h->mps - rem) : 0u;
                        if (h->is_kbd) {
                            usb_hid_process_kbd_report(&h->kbd, h->rep_buf, got);
                        } else {
                            usb_hid_process_mouse_report(h->rep_buf, got);
                        }
                    }
                    xhci_rearm_hid(c, h);
                    break;
                }
            }
            if (!is_hid && (uint32_t)slot < c->xfer_slots) {
                uint32_t xi = xhci_xfer_idx(c, slot, epid);
                c->xfer_cc[xi] = cc;
                c->xfer_rem[xi] = dw2 & 0xFFFFFFu;
                c->xfer_done[xi] = 1u;
            }
        }
    }
}

static bool xhci_send_cmd_locked(xhci_ctrl_t *c, uint32_t dw0, uint32_t dw1, uint32_t dw2, uint32_t dw3,
                                 uint8_t *out_cc, uint8_t *out_slot) {
    if (c->dead) return false;
    c->cmd_done = false;
    c->cmd_cc = 0u;
    c->cmd_slot = 0u;
    xhci_ring_enq(&c->cmd_ring, dw0, dw1, dw2, dw3);
    __asm__ volatile("mfence" ::: "memory");
    c->db[0] = 0u;

    uint32_t start = timer_millis();
    while (!c->cmd_done) {
        xhci_service_events_locked(c);
        if (c->cmd_done) break;
        if (timer_elapsed_ms(start) > 2000u) {
            /* Abort command ring cleanly per xHCI §4.6.1.2 */
            xhci_wr64(c->op, 0x18u, (uint64_t)0x04u); /* CA=1 */
            uint32_t ab_t0 = timer_millis();
            while ((xhci_rd32(c->op, 0x18u) & 0x08u) && timer_elapsed_ms(ab_t0) < 100u) {
                xhci_service_events_locked(c);
                __asm__ volatile("pause");
            }
            xhci_service_events_locked(c);
            if (xhci_rd32(c->op, 0x18u) & 0x08u) {
                c->dead = true;
            }
            return false;
        }
        __asm__ volatile("pause");
    }
    if (out_cc) *out_cc = c->cmd_cc;
    if (out_slot) *out_slot = c->cmd_slot;
    return (c->cmd_cc == 1u);
}

static bool xhci_wait_xfer_locked(xhci_ctrl_t *c, uint8_t slot_id, uint8_t dci, uint32_t timeout_ms,
                                  uint8_t *out_cc, uint32_t *out_rem) {
    if (c->dead || (uint32_t)slot_id >= c->xfer_slots) return false;
    uint32_t xi = xhci_xfer_idx(c, slot_id, dci);
    uint32_t start = timer_millis();
    while (!c->xfer_done[xi]) {
        xhci_service_events_locked(c);
        if (c->xfer_done[xi]) break;
        if (timer_elapsed_ms(start) > timeout_ms) {
            uint8_t dummy_cc = 0u;
            (void)xhci_send_cmd_locked(c, 0u, 0u, 0u,
                                       (XHCI_TRB_STOP_EP << 10) | ((uint32_t)(dci & 0x1Fu) << 16) |
                                       ((uint32_t)slot_id << 24), &dummy_cc, NULL);
            return false;
        }
        __asm__ volatile("pause");
    }
    uint8_t cc = c->xfer_cc[xi];
    if (out_cc) *out_cc = cc;
    if (out_rem) *out_rem = c->xfer_rem[xi];
    return (cc == 1u || cc == 13u);
}

static void xhci_reset_ep_and_deq_locked(xhci_ctrl_t *c, uint8_t slot_id, uint8_t dci, xhci_ring_t *ring) {
    uint8_t cc = 0u;
    (void)xhci_send_cmd_locked(c, 0u, 0u, 0u,
                               (XHCI_TRB_RESET_EP << 10) | ((uint32_t)(dci & 0x1Fu) << 16) |
                               ((uint32_t)slot_id << 24), &cc, NULL);
    uint64_t deq = ring->pa + (uint64_t)ring->enq * 16ULL;
    (void)xhci_send_cmd_locked(c, (uint32_t)deq | (uint32_t)(ring->cycle & 1u), (uint32_t)(deq >> 32), 0u,
                               (XHCI_TRB_SET_TR_DEQ << 10) | ((uint32_t)(dci & 0x1Fu) << 16) |
                               ((uint32_t)slot_id << 24), &cc, NULL);
}

static bool xhci_ctrl_xfer_locked(xhci_ctrl_t *c, uint8_t slot_id, xhci_ring_t *ep0,
                                  uint8_t bmReq, uint8_t bReq, uint16_t wVal, uint16_t wIdx,
                                  void *data, uint16_t wLen, bool dir_in) {
    if (c->dead || (uint32_t)slot_id >= c->xfer_slots) return false;
    uint8_t *dbuf = c->ctrl_buf;
    uint64_t dpa = c->ctrl_buf_pa;
    void *ext_buf = NULL;
    uint32_t ext_pages = 0u;

    if (wLen > 4096u) {
        ext_pages = ((uint32_t)wLen + 4095u) / 4096u;
        ext_buf = memory_pages_alloc_contiguous((ipo_size_t)ext_pages * 4096u, 4096u);
        if (!ext_buf) return false;
        dpa = usb_v2p(ext_buf);
        if (!xhci_pa_ok(c, dpa)) {
            for (uint32_t i = 0u; i < ext_pages; i++) {
                memory_page_free((uint8_t *)ext_buf + i * 4096u);
            }
            return false;
        }
        dbuf = (uint8_t *)ext_buf;
    }

    uint32_t setup_lo = (uint32_t)bmReq | ((uint32_t)bReq << 8) | ((uint32_t)wVal << 16);
    uint32_t setup_hi = (uint32_t)wIdx | ((uint32_t)wLen << 16);
    uint32_t trt = (wLen == 0u) ? 0u : (dir_in ? 3u : 2u);

    uint32_t xi = xhci_xfer_idx(c, slot_id, 1u);
    c->xfer_done[xi] = 0u;
    xhci_ring_enq(ep0, setup_lo, setup_hi, 8u, (XHCI_TRB_SETUP << 10) | 0x40u | (trt << 16));

    if (wLen > 0u && data) {
        if (!dir_in && data != dbuf) {
            memcpy(dbuf, data, wLen);
        }
        xhci_ring_enq(ep0, (uint32_t)dpa, (uint32_t)(dpa >> 32), (uint32_t)wLen,
                      (XHCI_TRB_DATA << 10) | (dir_in ? (1u << 16) : 0u));
    }

    uint32_t stat_dir = (wLen > 0u && dir_in) ? 0u : (1u << 16);
    xhci_ring_enq(ep0, 0u, 0u, 0u, (XHCI_TRB_STATUS << 10) | 0x20u | stat_dir);
    __asm__ volatile("mfence" ::: "memory");
    c->db[slot_id] = 1u;

    uint8_t cc = 0u;
    bool ok = xhci_wait_xfer_locked(c, slot_id, 1u, 2000u, &cc, NULL);
    if (!ok && cc == 6u) {
        xhci_reset_ep_and_deq_locked(c, slot_id, 1u, ep0);
    }
    if (ok && wLen > 0u && data && dir_in && data != dbuf) {
        memcpy(data, dbuf, wLen);
    }
    if (ext_buf) {
        for (uint32_t i = 0u; i < ext_pages; i++) {
            memory_page_free((uint8_t *)ext_buf + i * 4096u);
        }
    }
    return ok;
}

static bool xhci_bulk_xfer_locked(xhci_ctrl_t *c, uint8_t slot_id, uint8_t dci,
                                  xhci_ring_t *ring, uint64_t pa, uint32_t len, uint32_t timeout_ms,
                                  uint8_t *out_cc) {
    if (c->dead || (uint32_t)slot_id >= c->xfer_slots) return false;
    uint32_t xi = xhci_xfer_idx(c, slot_id, dci);
    c->xfer_done[xi] = 0u;
    xhci_ring_enq(ring, (uint32_t)pa, (uint32_t)(pa >> 32), len, (XHCI_TRB_NORMAL << 10) | 0x20u);
    __asm__ volatile("mfence" ::: "memory");
    c->db[slot_id] = (uint32_t)dci;
    return xhci_wait_xfer_locked(c, slot_id, dci, timeout_ms, out_cc, NULL);
}

static bool xhci_msc_clear_halt_locked(xhci_msc_dev_t *m, uint8_t dci, xhci_ring_t *ring) {
    uint8_t ep_addr = (uint8_t)((dci >> 1) | ((dci & 1u) ? 0x80u : 0x00u));
    xhci_reset_ep_and_deq_locked(m->ctrl, m->slot_id, dci, ring);
    return xhci_ctrl_xfer_locked(m->ctrl, m->slot_id, &m->ep0_ring, 0x02u, 1u, 0u, ep_addr, NULL, 0u, false);
}

static void xhci_msc_bot_reset_locked(xhci_msc_dev_t *m) {
    (void)xhci_ctrl_xfer_locked(m->ctrl, m->slot_id, &m->ep0_ring, 0x21u, 0xFFu, 0u, 0u, NULL, 0u, false);
    (void)xhci_msc_clear_halt_locked(m, m->in_dci, &m->in_ring);
    (void)xhci_msc_clear_halt_locked(m, m->out_dci, &m->out_ring);
}

static bool xhci_msc_bot_cmd_locked(xhci_msc_dev_t *m, const uint8_t *cdb, uint8_t cdb_len,
                                    uint8_t *buf, uint32_t xfer_len, bool dir_in, uint8_t *out_status) {
    if (!cdb || cdb_len == 0u || cdb_len > 16u) return false;
    xhci_ctrl_t *c = m->ctrl;
    uint32_t tag = ++m->next_tag;
    if (tag == 0u) tag = ++m->next_tag;

    usb_cbw_t *cbw = (usb_cbw_t *)m->bounce;
    memset(cbw, 0, sizeof(*cbw));
    cbw->sig = 0x43425355u;
    cbw->tag = tag;
    cbw->xfer_len = xfer_len;
    cbw->flags = dir_in ? 0x80u : 0x00u;
    cbw->lun = 0u;
    cbw->cb_len = cdb_len;
    memcpy(cbw->cb, cdb, cdb_len);

    uint8_t cc = 0u;
    if (!xhci_bulk_xfer_locked(c, m->slot_id, m->out_dci, &m->out_ring, m->bounce_pa, 31u, 3000u, &cc)) {
        if (cc == 6u) xhci_msc_bot_reset_locked(m);
        return false;
    }

    if (xfer_len > 0u && buf) {
        uint32_t rem = xfer_len;
        uint8_t *cur = buf;
        while (rem > 0u) {
            uint32_t chunk = (rem > 4096u) ? 4096u : rem;
            if (!dir_in) {
                memcpy(m->bounce, cur, chunk);
            }
            xhci_ring_t *dr = dir_in ? &m->in_ring : &m->out_ring;
            uint8_t ddci = dir_in ? m->in_dci : m->out_dci;
            if (!xhci_bulk_xfer_locked(c, m->slot_id, ddci, dr, m->bounce_pa, chunk, 5000u, &cc)) {
                if (cc == 6u) {
                    (void)xhci_msc_clear_halt_locked(m, ddci, dr);
                    /* Fall through to CSW read per BOT spec §5.3.2 */
                    break;
                }
                return false;
            }
            if (dir_in) {
                memcpy(cur, m->bounce, chunk);
            }
            cur += chunk;
            rem -= chunk;
        }
    }

    memset(m->bounce, 0, 16u);
    if (!xhci_bulk_xfer_locked(c, m->slot_id, m->in_dci, &m->in_ring, m->bounce_pa, 13u, 3000u, &cc)) {
        if (cc == 6u) {
            (void)xhci_msc_clear_halt_locked(m, m->in_dci, &m->in_ring);
            memset(m->bounce, 0, 16u);
            if (!xhci_bulk_xfer_locked(c, m->slot_id, m->in_dci, &m->in_ring, m->bounce_pa, 13u, 3000u, &cc)) {
                xhci_msc_bot_reset_locked(m);
                return false;
            }
        } else {
            return false;
        }
    }
    const usb_csw_t *csw = (const usb_csw_t *)m->bounce;
    if (csw->sig != 0x53425355u || csw->tag != tag) return false;
    if (out_status) *out_status = csw->status;
    return (csw->status == 0u);
}

static bool xhci_msc_rw_native_locked(xhci_msc_dev_t *m, uint64_t lba, uint32_t count,
                                      uint8_t *buf, bool is_write) {
    uint32_t max_blk = 4096u / m->sector_size;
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
            cdb[0] = is_write ? 0x2Au : 0x28u; /* READ(10)/WRITE(10) */
            cdb[2] = (uint8_t)(cur >> 24);
            cdb[3] = (uint8_t)(cur >> 16);
            cdb[4] = (uint8_t)(cur >> 8);
            cdb[5] = (uint8_t)(cur);
            cdb[7] = (uint8_t)(chunk >> 8);
            cdb[8] = (uint8_t)(chunk);
        } else {
            cdb_len = 16u;
            cdb[0] = is_write ? 0x8Au : 0x88u; /* READ(16)/WRITE(16) */
            for (int i = 0; i < 8; i++) cdb[2 + i] = (uint8_t)(cur >> (56 - i * 8));
            cdb[10] = (uint8_t)(chunk >> 24);
            cdb[11] = (uint8_t)(chunk >> 16);
            cdb[12] = (uint8_t)(chunk >> 8);
            cdb[13] = (uint8_t)(chunk);
        }
        uint8_t st = 0u;
        if (!xhci_msc_bot_cmd_locked(m, cdb, cdb_len, ptr, chunk * m->sector_size, !is_write, &st)) {
            return false;
        }
        ptr += (size_t)chunk * m->sector_size;
        cur += chunk;
        rem -= chunk;
    }
    return true;
}

static bool xhci_msc_rw(block_device_t *bdev, uint64_t lba, uint64_t count, void *buf, bool is_write) {
    if (!bdev || !bdev->priv_data || !buf || count == 0ULL) return false;
    xhci_msc_dev_t *m = (xhci_msc_dev_t *)bdev->priv_data;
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
            if (!xhci_msc_rw_native_locked(m, cur, chunk, ptr, is_write)) { ok = false; break; }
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
                if (!xhci_msc_rw_native_locked(m, nat, nat_req, ptr, is_write)) { ok = false; break; }
                uint64_t vdone = (uint64_t)nat_req * ratio;
                ptr += (size_t)vdone * 512u;
                cur += vdone;
                rem -= vdone;
            } else {
                uint64_t slices = (uint64_t)ratio - sub;
                if (slices > rem) slices = rem;
                if (!xhci_msc_rw_native_locked(m, nat, 1u, tmp, false)) { ok = false; break; }
                size_t boff = (size_t)sub * 512u;
                size_t blen = (size_t)slices * 512u;
                if (is_write) {
                    memcpy(tmp + boff, ptr, blen);
                    if (!xhci_msc_rw_native_locked(m, nat, 1u, tmp, true)) { ok = false; break; }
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

static bool xhci_bdev_read(block_device_t *bdev, uint64_t lba, uint64_t count, void *buf) {
    return xhci_msc_rw(bdev, lba, count, buf, false);
}

static bool xhci_bdev_write(block_device_t *bdev, uint64_t lba, uint64_t count, const void *buf) {
    return xhci_msc_rw(bdev, lba, count, (void *)(uintptr_t)buf, true);
}

static bool xhci_bdev_flush(block_device_t *bdev) {
    if (!bdev || !bdev->priv_data) return false;
    xhci_msc_dev_t *m = (xhci_msc_dev_t *)bdev->priv_data;
    uint8_t cdb[10] = { 0x35u, 0, 0, 0, 0, 0, 0, 0, 0, 0 }; /* SYNCHRONIZE CACHE(10) */
    uint8_t st = 0u;
    spin_lock_nopreempt(&m->ctrl->lock);
    bool ok = xhci_msc_bot_cmd_locked(m, cdb, 10u, NULL, 0u, false, &st);
    spin_unlock_nopreempt(&m->ctrl->lock);
    return ok;
}

static const block_device_ops_t s_xhci_msc_ops = {
    .read_sectors = xhci_bdev_read,
    .write_sectors = xhci_bdev_write,
    .flush = xhci_bdev_flush,
    .ioctl = NULL
};

static inline uint8_t *xhci_ictx(xhci_ctrl_t *c, uint32_t idx) {
    return c->input_ctx + idx * c->ctx_size;
}

static void xhci_disable_slot_locked(xhci_ctrl_t *c, uint8_t slot_id, uint8_t *dev_ctx, xhci_ring_t *ep0) {
    uint8_t cc = 0u;
    (void)xhci_send_cmd_locked(c, 0u, 0u, 0u,
                               (XHCI_TRB_DISABLE_SLOT << 10) | ((uint32_t)slot_id << 24),
                               &cc, NULL);
    c->dcbaa[slot_id] = 0ULL;
    xhci_ring_free(ep0);
    if (dev_ctx) memory_page_free(dev_ctx);
}

static uint32_t xhci_fs_interval_exp(uint8_t bInterval_ms) {
    uint32_t frames = bInterval_ms ? (uint32_t)bInterval_ms : 10u;
    uint32_t uframes = frames * 8u;
    uint32_t exp = 0u;
    while ((1u << (exp + 1u)) <= uframes && exp < 10u) exp++;
    if (exp < 3u) exp = 3u;
    return exp;
}

static void xhci_enum_device_locked(xhci_ctrl_t *c, uint8_t root_port, uint32_t route_str,
                                    uint8_t speed, uint8_t tt_hub_slot, uint8_t tt_port,
                                    uint8_t depth) {
    if (depth > XHCI_MAX_HUB_DEPTH || speed == 0u) return;

    uint8_t cc = 0u, slot_id = 0u;
    if (!xhci_send_cmd_locked(c, 0u, 0u, 0u, (XHCI_TRB_ENABLE_SLOT << 10), &cc, &slot_id) ||
        slot_id == 0u || (uint32_t)slot_id >= c->xfer_slots) {
        return;
    }

    uint8_t *dev_ctx = (uint8_t *)memory_page_alloc();
    xhci_ring_t ep0;
    memset(&ep0, 0, sizeof(ep0));
    if (!dev_ctx || !xhci_ring_alloc(c, &ep0, XHCI_EP_RING_TRBS)) {
        xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
        return;
    }
    uint64_t dev_ctx_pa = usb_v2p(dev_ctx);
    if (!xhci_pa_ok(c, dev_ctx_pa)) {
        xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
        return;
    }
    memset(dev_ctx, 0, 4096u);

    memset(c->input_ctx, 0, 4096u);
    uint32_t *ic = (uint32_t *)xhci_ictx(c, 0u);
    ic[1] = 0x03u; /* Slot + EP0 */

    uint32_t *sc = (uint32_t *)xhci_ictx(c, 1u);
    sc[0] = (route_str & 0xFFFFFu) | ((uint32_t)speed << 20) | (1u << 27);
    sc[1] = ((uint32_t)root_port << 16);
    if (tt_hub_slot != 0u && (speed == 1u || speed == 2u)) {
        sc[2] = (uint32_t)tt_hub_slot | ((uint32_t)tt_port << 8);
    }

    uint32_t mps0 = (speed == 2u) ? 8u : ((speed == 1u) ? 8u : ((speed >= 4u) ? 512u : 64u));
    uint32_t *ep0c = (uint32_t *)xhci_ictx(c, 2u);
    ep0c[1] = (mps0 << 16) | (4u << 3) | (3u << 1);
    ep0c[2] = (uint32_t)ep0.pa | 1u;
    ep0c[3] = (uint32_t)(ep0.pa >> 32);
    ep0c[4] = 8u;

    c->dcbaa[slot_id] = dev_ctx_pa;
    __asm__ volatile("mfence" ::: "memory");

    if (!xhci_send_cmd_locked(c, (uint32_t)c->input_ctx_pa, (uint32_t)(c->input_ctx_pa >> 32),
                              0u, (XHCI_TRB_ADDRESS_DEV << 10) | ((uint32_t)slot_id << 24),
                              &cc, NULL)) {
        xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
        return;
    }

    /* Read Device Descriptor first 8 bytes for Full-Speed bMaxPacketSize0, then full 18 bytes */
    uint8_t dev_desc[18];
    memset(dev_desc, 0, sizeof(dev_desc));
    if (speed == 1u) {
        if (!xhci_ctrl_xfer_locked(c, slot_id, &ep0, 0x80u, 6u, (USB_DESC_DEVICE << 8), 0u,
                                   dev_desc, 8u, true)) {
            xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
            return;
        }
        uint32_t real_mps = dev_desc[7];
        if (real_mps == 8u || real_mps == 16u || real_mps == 32u || real_mps == 64u) {
            if (real_mps != mps0) {
                memset(c->input_ctx, 0, 4096u);
                uint32_t *eic = (uint32_t *)xhci_ictx(c, 0u);
                eic[1] = 0x02u; /* EP0 only */
                uint32_t *eep0 = (uint32_t *)xhci_ictx(c, 2u);
                eep0[1] = (real_mps << 16) | (4u << 3) | (3u << 1);
                (void)xhci_send_cmd_locked(c, (uint32_t)c->input_ctx_pa, (uint32_t)(c->input_ctx_pa >> 32),
                                           0u, (XHCI_TRB_EVAL_CTX << 10) | ((uint32_t)slot_id << 24),
                                           &cc, NULL);
            }
        }
    }
    if (!xhci_ctrl_xfer_locked(c, slot_id, &ep0, 0x80u, 6u, (USB_DESC_DEVICE << 8), 0u,
                               dev_desc, 18u, true)) {
        xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
        return;
    }
    uint8_t dev_class = dev_desc[4];
    uint8_t dev_proto = dev_desc[6];

    /* Read Configuration Descriptor header + full chain (dynamic up to USB 16-bit wTotalLength) */
    uint8_t cfg_hdr[9];
    memset(cfg_hdr, 0, sizeof(cfg_hdr));
    if (!xhci_ctrl_xfer_locked(c, slot_id, &ep0, 0x80u, 6u, (USB_DESC_CONFIG << 8), 0u,
                               cfg_hdr, 9u, true)) {
        xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
        return;
    }
    uint16_t tot_len = (uint16_t)cfg_hdr[2] | ((uint16_t)cfg_hdr[3] << 8);
    if (tot_len < 9u) {
        xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
        return;
    }
    uint8_t *cfg = (uint8_t *)kmalloc(tot_len);
    if (!cfg) {
        xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
        return;
    }
    if (!xhci_ctrl_xfer_locked(c, slot_id, &ep0, 0x80u, 6u, (USB_DESC_CONFIG << 8), 0u,
                               cfg, tot_len, true)) {
        kfree(cfg);
        xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
        return;
    }

    uint8_t cfg_val = cfg[5] ? cfg[5] : 1u;

    /* Parse interfaces for Hub (09), MSC BOT (08/06/50), HID Boot Kbd (03/01/01), HID Boot Mouse (03/01/02) */
    uint8_t found_kind = 0u; /* 1=hub, 2=msc, 3=kbd, 4=mouse */
    uint8_t if_num = 0u;
    uint8_t ep_in = 0u, ep_out = 0u;
    uint16_t mps_in = 0u, mps_out = 0u;
    uint8_t intr_in = 0u;
    uint16_t intr_mps = 0u;
    uint8_t intr_interval = 10u;

    uint8_t cur_cls = 0u, cur_sub = 0u, cur_proto = 0u, cur_if = 0u;
    uint16_t off = 0u;
    while (off + 2u <= tot_len) {
        uint8_t dlen = cfg[off];
        uint8_t dtype = cfg[off + 1u];
        if (dlen < 2u || off + dlen > tot_len) break;
        if (dtype == USB_DESC_INTERFACE && dlen >= 9u) {
            cur_if = cfg[off + 2u];
            cur_cls = cfg[off + 5u];
            cur_sub = cfg[off + 6u];
            cur_proto = cfg[off + 7u];
            if (cur_cls == 0x09u && found_kind == 0u) {
                found_kind = 1u;
                if_num = cur_if;
            }
        } else if (dtype == USB_DESC_ENDPOINT && dlen >= 7u) {
            uint8_t ep_addr = cfg[off + 2u];
            uint8_t ep_attr = cfg[off + 3u] & 0x03u;
            uint16_t ep_mps = ((uint16_t)cfg[off + 4u] | ((uint16_t)cfg[off + 5u] << 8)) & 0x07FFu;
            uint8_t ep_iv = cfg[off + 6u];
            uint8_t ep_num = ep_addr & 0x0Fu;
            if (ep_num != 0u) {
                uint8_t dci = (uint8_t)((ep_num << 1) | ((ep_addr & 0x80u) ? 1u : 0u));
                if (cur_cls == 0x08u && cur_sub == 0x06u && cur_proto == 0x50u && ep_attr == 2u) {
                    if (ep_addr & 0x80u) { ep_in = dci; mps_in = ep_mps ? ep_mps : 512u; }
                    else { ep_out = dci; mps_out = ep_mps ? ep_mps : 512u; }
                    if (ep_in && ep_out) found_kind = 2u;
                } else if (cur_cls == 0x03u && cur_sub == 0x01u &&
                           (cur_proto == 0x01u || cur_proto == 0x02u) &&
                           ep_attr == 3u && (ep_addr & 0x80u) && found_kind != 2u) {
                    intr_in = dci;
                    intr_mps = ep_mps ? ep_mps : 8u;
                    intr_interval = ep_iv ? ep_iv : 10u;
                    if_num = cur_if;
                    found_kind = (cur_proto == 0x01u) ? 3u : 4u;
                } else if ((cur_cls == 0x09u || dev_class == 0x09u) && ep_attr == 3u && (ep_addr & 0x80u)) {
                    intr_in = dci;
                    intr_mps = ep_mps ? ep_mps : 4u;
                    intr_interval = ep_iv ? ep_iv : 12u;
                    found_kind = 1u;
                }
            }
        }
        off = (uint16_t)(off + dlen);
    }
    kfree(cfg);

    if (dev_class == 0x09u && found_kind == 0u) found_kind = 1u;
    if (found_kind == 0u) {
        xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
        return;
    }

    if (found_kind == 1u) {
        /* USB Hub */
        uint8_t hub_desc[9];
        memset(hub_desc, 0, sizeof(hub_desc));
        uint16_t htype = (speed >= 4u) ? USB_DESC_SS_HUB : USB_DESC_HUB;
        if (!xhci_ctrl_xfer_locked(c, slot_id, &ep0, 0xA0u, 6u, (uint16_t)(htype << 8), 0u,
                                   hub_desc, 9u, true)) {
            xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
            return;
        }
        uint8_t nbr_ports = hub_desc[2];
        if (nbr_ports == 0u || nbr_ports > 15u) {
            xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
            return;
        }

        memset(c->input_ctx, 0, 4096u);
        uint32_t *hic = (uint32_t *)xhci_ictx(c, 0u);
        uint32_t add = 1u;
        uint8_t max_dci = 1u;
        xhci_ring_t hring;
        memset(&hring, 0, sizeof(hring));
        bool have_hring = false;
        if (intr_in > 1u && xhci_ring_alloc(c, &hring, XHCI_EP_RING_TRBS)) {
            add |= (1u << intr_in);
            max_dci = intr_in;
            have_hring = true;
        }
        hic[1] = add;

        uint32_t *hsc = (uint32_t *)xhci_ictx(c, 1u);
        memcpy(hsc, dev_ctx, c->ctx_size);
        uint32_t mtt = (speed == 3u && dev_proto == 2u) ? (1u << 25) : 0u;
        hsc[0] = (hsc[0] & 0x05FFFFFFu) | mtt | (1u << 26) | ((uint32_t)max_dci << 27);
        hsc[1] = (hsc[1] & 0x00FFFFFFu) | ((uint32_t)nbr_ports << 24);
        if (speed == 3u) {
            uint32_t ttt = ((uint32_t)hub_desc[3] >> 5) & 0x03u;
            hsc[2] = (hsc[2] & ~(0x03u << 16)) | (ttt << 16);
        }

        if (have_hring) {
            uint32_t iv = (speed >= 3u) ? 6u : xhci_fs_interval_exp(intr_interval);
            uint32_t *hep = (uint32_t *)xhci_ictx(c, (uint32_t)intr_in + 1u);
            hep[0] = (iv << 16);
            hep[1] = ((uint32_t)intr_mps << 16) | (7u << 3) | (3u << 1);
            hep[2] = (uint32_t)hring.pa | 1u;
            hep[3] = (uint32_t)(hring.pa >> 32);
            hep[4] = intr_mps;
        }
        if (!xhci_send_cmd_locked(c, (uint32_t)c->input_ctx_pa, (uint32_t)(c->input_ctx_pa >> 32),
                                  0u, (XHCI_TRB_CONFIG_EP << 10) | ((uint32_t)slot_id << 24),
                                  &cc, NULL)) {
            if (have_hring) xhci_ring_free(&hring);
            xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
            return;
        }
        if (have_hring) {
            if (c->hub_ring_count >= c->hub_ring_cap) {
                uint32_t nc = c->hub_ring_cap ? (c->hub_ring_cap * 2u) : 4u;
                xhci_ring_t *nr = (xhci_ring_t *)krealloc(c->hub_rings, (size_t)nc * sizeof(xhci_ring_t));
                if (nr) { c->hub_rings = nr; c->hub_ring_cap = nc; }
            }
            if (c->hub_ring_count < c->hub_ring_cap) {
                c->hub_rings[c->hub_ring_count++] = hring;
            }
        }
        if (!xhci_ctrl_xfer_locked(c, slot_id, &ep0, 0x00u, 9u, cfg_val, 0u, NULL, 0u, false)) {
            xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
            return;
        }

        for (uint8_t p = 1u; p <= nbr_ports; p++) {
            (void)xhci_ctrl_xfer_locked(c, slot_id, &ep0, 0x23u, 3u, USB_FEAT_PORT_POWER, p, NULL, 0u, false);
        }
        uint32_t pwr_ms = (uint32_t)hub_desc[5] * 2u;
        if (pwr_ms < 30u) pwr_ms = 30u;
        xhci_delay_ms(pwr_ms);

        for (uint8_t p = 1u; p <= nbr_ports; p++) {
            uint32_t pst = 0u;
            if (!xhci_ctrl_xfer_locked(c, slot_id, &ep0, 0xA3u, 0u, 0u, p, &pst, 4u, true)) continue;
            if ((pst & 1u) == 0u) continue;
            if (!xhci_ctrl_xfer_locked(c, slot_id, &ep0, 0x23u, 3u, USB_FEAT_PORT_RESET, p, NULL, 0u, false)) continue;
            xhci_delay_ms(60u);
            /* Clear C_PORT_RESET (feature 20) */
            (void)xhci_ctrl_xfer_locked(c, slot_id, &ep0, 0x23u, 1u, 20u, p, NULL, 0u, false);
            pst = 0u;
            if (!xhci_ctrl_xfer_locked(c, slot_id, &ep0, 0xA3u, 0u, 0u, p, &pst, 4u, true)) continue;
            if ((pst & 2u) == 0u) continue;

            uint8_t cspd = (speed >= 4u) ? speed :
                           ((pst & (1u << 9)) ? 2u : ((pst & (1u << 10)) ? 3u : 1u));
            uint32_t child_route = route_str | ((uint32_t)(p & 0x0Fu) << (depth * 4u));
            uint8_t ctt_slot = tt_hub_slot;
            uint8_t ctt_port = tt_port;
            if (speed == 3u && (cspd == 1u || cspd == 2u) && ctt_slot == 0u) {
                ctt_slot = slot_id;
                ctt_port = p;
            }
            xhci_enum_device_locked(c, root_port, child_route, cspd, ctt_slot, ctt_port, (uint8_t)(depth + 1u));
        }
        return;
    }

    if (found_kind == 2u) {
        /* USB Mass Storage BOT */
        xhci_msc_dev_t *m = (xhci_msc_dev_t *)kmalloc(sizeof(xhci_msc_dev_t));
        if (!m) {
            xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
            return;
        }
        memset(m, 0, sizeof(*m));
        m->ctrl = c;
        m->slot_id = slot_id;
        m->in_dci = ep_in;
        m->out_dci = ep_out;
        m->in_mps = mps_in;
        m->out_mps = mps_out;
        m->ep0_ring = ep0;
        m->dev_ctx = dev_ctx;
        m->dev_ctx_pa = dev_ctx_pa;
        m->bounce = (uint8_t *)memory_page_alloc();
        if (!m->bounce || !xhci_ring_alloc(c, &m->in_ring, XHCI_EP_RING_TRBS) ||
            !xhci_ring_alloc(c, &m->out_ring, XHCI_EP_RING_TRBS)) {
            if (m->bounce) memory_page_free(m->bounce);
            xhci_ring_free(&m->in_ring);
            xhci_ring_free(&m->out_ring);
            kfree(m);
            xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
            return;
        }
        m->bounce_pa = usb_v2p(m->bounce);
        if (!xhci_pa_ok(c, m->bounce_pa)) {
            memory_page_free(m->bounce);
            xhci_ring_free(&m->in_ring);
            xhci_ring_free(&m->out_ring);
            kfree(m);
            xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
            return;
        }

        memset(c->input_ctx, 0, 4096u);
        uint32_t *mic = (uint32_t *)xhci_ictx(c, 0u);
        mic[1] = 1u | (1u << ep_in) | (1u << ep_out);
        uint8_t max_dci = (ep_in > ep_out) ? ep_in : ep_out;
        uint32_t *msc = (uint32_t *)xhci_ictx(c, 1u);
        memcpy(msc, dev_ctx, c->ctx_size);
        msc[0] = (msc[0] & 0x07FFFFFFu) | ((uint32_t)max_dci << 27);

        uint32_t *iep = (uint32_t *)xhci_ictx(c, (uint32_t)ep_in + 1u);
        iep[1] = ((uint32_t)mps_in << 16) | (6u << 3) | (3u << 1);
        iep[2] = (uint32_t)m->in_ring.pa | 1u;
        iep[3] = (uint32_t)(m->in_ring.pa >> 32);
        iep[4] = 512u;

        uint32_t *oep = (uint32_t *)xhci_ictx(c, (uint32_t)ep_out + 1u);
        oep[1] = ((uint32_t)mps_out << 16) | (2u << 3) | (3u << 1);
        oep[2] = (uint32_t)m->out_ring.pa | 1u;
        oep[3] = (uint32_t)(m->out_ring.pa >> 32);
        oep[4] = 512u;

        if (!xhci_send_cmd_locked(c, (uint32_t)c->input_ctx_pa, (uint32_t)(c->input_ctx_pa >> 32),
                                  0u, (XHCI_TRB_CONFIG_EP << 10) | ((uint32_t)slot_id << 24),
                                  &cc, NULL) ||
            !xhci_ctrl_xfer_locked(c, slot_id, &m->ep0_ring, 0x00u, 9u, cfg_val, 0u, NULL, 0u, false)) {
            memory_page_free(m->bounce);
            xhci_ring_free(&m->in_ring);
            xhci_ring_free(&m->out_ring);
            kfree(m);
            xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
            return;
        }

        /* TEST UNIT READY */
        uint8_t tur[6] = { 0, 0, 0, 0, 0, 0 };
        uint8_t st = 0u;
        for (int tries = 0; tries < 5; tries++) {
            if (xhci_msc_bot_cmd_locked(m, tur, 6u, NULL, 0u, false, &st)) break;
            xhci_delay_ms(20u);
        }

        /* READ CAPACITY(10), require (16) if 0xFFFFFFFF */
        uint8_t rc10[10] = { 0x25u };
        uint8_t cap_buf[32];
        memset(cap_buf, 0, sizeof(cap_buf));
        if (!xhci_msc_bot_cmd_locked(m, rc10, 10u, cap_buf, 8u, true, &st)) {
            memory_page_free(m->bounce);
            xhci_ring_free(&m->in_ring);
            xhci_ring_free(&m->out_ring);
            kfree(m);
            xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
            return;
        }
        uint32_t last_lba32 = ((uint32_t)cap_buf[0] << 24) | ((uint32_t)cap_buf[1] << 16) |
                              ((uint32_t)cap_buf[2] << 8) | (uint32_t)cap_buf[3];
        uint32_t blk_len = ((uint32_t)cap_buf[4] << 24) | ((uint32_t)cap_buf[5] << 16) |
                           ((uint32_t)cap_buf[6] << 8) | (uint32_t)cap_buf[7];
        uint64_t total_blocks = (uint64_t)last_lba32 + 1ULL;
        if (last_lba32 == 0xFFFFFFFFu) {
            uint8_t rc16[16] = { 0x9Eu, 0x10u, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 32u, 0, 0 };
            if (!xhci_msc_bot_cmd_locked(m, rc16, 16u, cap_buf, 32u, true, &st)) {
                memory_page_free(m->bounce);
                xhci_ring_free(&m->in_ring);
                xhci_ring_free(&m->out_ring);
                kfree(m);
                xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
                return;
            }
            uint64_t last64 = 0ULL;
            for (int i = 0; i < 8; i++) last64 = (last64 << 8) | cap_buf[i];
            blk_len = ((uint32_t)cap_buf[8] << 24) | ((uint32_t)cap_buf[9] << 16) |
                      ((uint32_t)cap_buf[10] << 8) | (uint32_t)cap_buf[11];
            total_blocks = last64 + 1ULL;
        }
        if (blk_len < 512u || blk_len > 4096u || (blk_len % 512u) != 0u || (blk_len & (blk_len - 1u)) != 0u) {
            memory_page_free(m->bounce);
            xhci_ring_free(&m->in_ring);
            xhci_ring_free(&m->out_ring);
            kfree(m);
            xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
            return;
        }
        uint32_t ratio = blk_len / 512u;
        if (total_blocks == 0ULL || total_blocks > UINT64_MAX / ratio) {
            memory_page_free(m->bounce);
            xhci_ring_free(&m->in_ring);
            xhci_ring_free(&m->out_ring);
            kfree(m);
            xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
            return;
        }
        m->sector_size = blk_len;
        m->total_sectors = total_blocks;

        char *name = (char *)kmalloc(16u);
        if (name) snprintf(name, 16u, "usb%u", s_xhci_msc_count);
        block_device_t bdev;
        memset(&bdev, 0, sizeof(bdev));
        bdev.name = name ? name : "usb0";
        bdev.total_sectors = total_blocks * (uint64_t)ratio;
        bdev.sector_size = 512u;
        bdev.ops = &s_xhci_msc_ops;
        bdev.priv_data = m;
        if (block_dev_register(&bdev) == 0) {
            s_xhci_msc_count++;
            serial_printf("[usb_xhci] Registered '%s' (%llu logical 512B sectors, native %uB)\n",
                          bdev.name, (unsigned long long)bdev.total_sectors, blk_len);
        } else {
            memory_page_free(m->bounce);
            xhci_ring_free(&m->in_ring);
            xhci_ring_free(&m->out_ring);
            kfree(m);
            xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
        }
        if (name) kfree(name);
        return;
    }

    if ((found_kind == 3u || found_kind == 4u) && intr_in > 1u) {
        /* USB HID Boot Keyboard / Mouse */
        if (c->hid_count >= c->hid_cap) {
            uint32_t nc = c->hid_cap ? (c->hid_cap * 2u) : 4u;
            xhci_hid_dev_t *nh = (xhci_hid_dev_t *)krealloc(c->hids, (size_t)nc * sizeof(xhci_hid_dev_t));
            if (!nh) {
                xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
                return;
            }
            c->hids = nh;
            c->hid_cap = nc;
        }
        xhci_hid_dev_t *h = &c->hids[c->hid_count];
        memset(h, 0, sizeof(*h));
        h->ctrl = c;
        h->slot_id = slot_id;
        h->dci = intr_in;
        h->mps = (intr_mps > 4096u) ? 4096u : intr_mps;
        h->is_kbd = (found_kind == 3u);
        h->rep_buf = (uint8_t *)memory_page_alloc();
        if (!h->rep_buf || !xhci_ring_alloc(c, &h->intr_ring, XHCI_EP_RING_TRBS)) {
            if (h->rep_buf) memory_page_free(h->rep_buf);
            xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
            return;
        }
        h->rep_pa = usb_v2p(h->rep_buf);
        if (!xhci_pa_ok(c, h->rep_pa)) {
            memory_page_free(h->rep_buf);
            xhci_ring_free(&h->intr_ring);
            xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
            return;
        }

        memset(c->input_ctx, 0, 4096u);
        uint32_t *hic = (uint32_t *)xhci_ictx(c, 0u);
        hic[1] = 1u | (1u << intr_in);
        uint32_t *hsc = (uint32_t *)xhci_ictx(c, 1u);
        memcpy(hsc, dev_ctx, c->ctx_size);
        hsc[0] = (hsc[0] & 0x07FFFFFFu) | ((uint32_t)intr_in << 27);

        uint32_t *hep = (uint32_t *)xhci_ictx(c, (uint32_t)intr_in + 1u);
        uint32_t iv = (speed >= 3u) ? 6u : xhci_fs_interval_exp(intr_interval);
        hep[0] = (iv << 16);
        hep[1] = ((uint32_t)h->mps << 16) | (7u << 3) | (3u << 1);
        hep[2] = (uint32_t)h->intr_ring.pa | 1u;
        hep[3] = (uint32_t)(h->intr_ring.pa >> 32);
        hep[4] = h->mps;

        if (!xhci_send_cmd_locked(c, (uint32_t)c->input_ctx_pa, (uint32_t)(c->input_ctx_pa >> 32),
                                  0u, (XHCI_TRB_CONFIG_EP << 10) | ((uint32_t)slot_id << 24),
                                  &cc, NULL) ||
            !xhci_ctrl_xfer_locked(c, slot_id, &ep0, 0x00u, 9u, cfg_val, 0u, NULL, 0u, false)) {
            memory_page_free(h->rep_buf);
            xhci_ring_free(&h->intr_ring);
            xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
            return;
        }
        /* SET_PROTOCOL(0 = Boot Protocol) and SET_IDLE(0) */
        (void)xhci_ctrl_xfer_locked(c, slot_id, &ep0, 0x21u, 0x0Bu, 0u, if_num, NULL, 0u, false);
        (void)xhci_ctrl_xfer_locked(c, slot_id, &ep0, 0x21u, 0x0Au, 0u, if_num, NULL, 0u, false);

        c->hid_count++;
        s_xhci_hid_count++;
        xhci_rearm_hid(c, h);
        serial_printf("[usb_xhci] Bound HID boot %s (slot %u, dci %u)\n",
                      h->is_kbd ? "keyboard" : "mouse", slot_id, intr_in);
    } else {
        xhci_disable_slot_locked(c, slot_id, dev_ctx, &ep0);
    }
}

static void xhci_free_ctrl(xhci_ctrl_t *c) {
    if (!c) return;
    if (c->scratch_pages) {
        for (uint16_t s = 0u; s < c->scratch_alloc_cnt; s++) {
            if (c->scratch_pages[s]) memory_page_free(c->scratch_pages[s]);
        }
        kfree(c->scratch_pages);
    }
    if (c->scratch_arr) {
        uint32_t arr_pages = ((uint32_t)c->scratch_alloc_cnt * 8u + 4095u) / 4096u;
        if (arr_pages == 0u) arr_pages = 1u;
        for (uint32_t i = 0u; i < arr_pages; i++) {
            memory_page_free((uint8_t *)c->scratch_arr + i * 4096u);
        }
    }
    if (c->dcbaa) memory_page_free(c->dcbaa);
    if (c->evt_ring) memory_page_free(c->evt_ring);
    if (c->erst) memory_page_free(c->erst);
    if (c->input_ctx) memory_page_free(c->input_ctx);
    if (c->ctrl_buf) memory_page_free(c->ctrl_buf);
    xhci_ring_free(&c->cmd_ring);
    if (c->xfer_done) kfree((void *)(uintptr_t)c->xfer_done);
    if (c->xfer_cc) kfree((void *)(uintptr_t)c->xfer_cc);
    if (c->xfer_rem) kfree((void *)(uintptr_t)c->xfer_rem);
    if (c->hids) kfree(c->hids);
    if (c->hub_rings) kfree(c->hub_rings);
    kfree(c);
}

static void xhci_probe_one(const pci_device_t *pdev) {
    if (!pdev || pdev->class_code != 0x0Cu || pdev->subclass != 0x03u || pdev->prog_if != 0x30u) {
        return;
    }
    uint64_t bar0 = pci_get_bar_addr(pdev, 0u);
    if (bar0 == 0ULL || pci_bar_is_io(pdev, 0u)) return;
    uint64_t bar_sz = pci_get_bar_size(pdev, 0u);
    if (bar_sz < 0x1000ULL) bar_sz = 0x4000ULL;

    pci_enable_bus_mastering(pdev);
    volatile uint8_t *mmio = (volatile uint8_t *)pci_map_bar(bar0, (size_t)bar_sz);
    if (!mmio) return;

    xhci_ctrl_t *c = (xhci_ctrl_t *)kmalloc(sizeof(xhci_ctrl_t));
    if (!c) return;
    memset(c, 0, sizeof(*c));
    spinlock_init(&c->lock);

    c->cap = mmio;
    uint8_t caplen = *(volatile uint8_t *)(mmio + 0x00u);
    if ((uint64_t)caplen + 0x40ULL > bar_sz) {
        kfree(c);
        return;
    }
    c->op = mmio + caplen;
    if ((xhci_rd32(c->op, 0x08u) & 1u) == 0u) {
        serial_printf("[usb_xhci] Controller does not support 4 KiB PAGESIZE, skipping\n");
        kfree(c);
        return;
    }
    uint32_t hcs1 = xhci_rd32(mmio, 0x04u);
    uint32_t hcs2 = xhci_rd32(mmio, 0x08u);
    uint32_t hcc1 = xhci_rd32(mmio, 0x10u);
    c->max_slots = (uint8_t)(hcs1 & 0xFFu);
    c->max_ports = (uint8_t)(hcs1 >> 24);
    c->scratch_cnt = (uint16_t)((((hcs2 >> 21) & 0x1Fu) << 5) | ((hcs2 >> 27) & 0x1Fu));
    c->ctx_size = (hcc1 & 0x04u) ? 64u : 32u;
    c->ac64 = (hcc1 & 0x01u) != 0u;
    c->evt_count = XHCI_RING_TRBS;
    c->xfer_slots = (uint32_t)c->max_slots + 1u;
    uint32_t db_off = xhci_rd32(mmio, 0x14u) & ~3u;
    uint32_t rt_off = xhci_rd32(mmio, 0x18u) & ~0x1Fu;
    if ((uint64_t)db_off + 4ULL > bar_sz || (uint64_t)rt_off + 0x40ULL > bar_sz) {
        kfree(c);
        return;
    }
    c->db = (volatile uint32_t *)(mmio + db_off);
    c->rt = mmio + rt_off;

    /* USBLEGSUP BIOS->OS handoff (bounds-checked against BAR size) */
    uint32_t xecp = (hcc1 >> 16) << 2;
    uint32_t xecp_steps = 0u;
    uint32_t max_steps = (uint32_t)(bar_sz / 4ULL);
    while (xecp != 0u && (uint64_t)xecp + 4ULL <= bar_sz && xecp_steps++ < max_steps) {
        uint32_t val = xhci_rd32(mmio, xecp);
        if (val == 0xFFFFFFFFu) break;
        if ((val & 0xFFu) == 1u) {
            if (val & (1u << 16)) {
                xhci_wr32(mmio, xecp, val | (1u << 24));
                uint32_t t0 = timer_millis();
                while ((xhci_rd32(mmio, xecp) & (1u << 16)) && timer_elapsed_ms(t0) < 500u) {
                    __asm__ volatile("pause");
                }
            }
            break;
        }
        uint32_t next = ((val >> 8) & 0xFFu) << 2;
        if (next == 0u) break;
        if ((uint64_t)xecp + (uint64_t)next >= bar_sz) break;
        xecp += next;
    }

    /* Halt & Reset xHC with verified completion */
    xhci_wr32(c->op, 0x00u, xhci_rd32(c->op, 0x00u) & ~1u);
    uint32_t t0 = timer_millis();
    while (!(xhci_rd32(c->op, 0x04u) & 1u) && timer_elapsed_ms(t0) < 200u) __asm__ volatile("pause");
    if (!(xhci_rd32(c->op, 0x04u) & 1u)) {
        kfree(c);
        return;
    }

    xhci_wr32(c->op, 0x00u, xhci_rd32(c->op, 0x00u) | 2u);
    t0 = timer_millis();
    while (((xhci_rd32(c->op, 0x00u) & 2u) || (xhci_rd32(c->op, 0x04u) & 0x800u)) &&
           timer_elapsed_ms(t0) < 1000u) {
        __asm__ volatile("pause");
    }
    if ((xhci_rd32(c->op, 0x00u) & 2u) || (xhci_rd32(c->op, 0x04u) & 0x800u)) {
        kfree(c);
        return;
    }

    size_t xfer_entries = (size_t)c->xfer_slots * 32u;
    c->xfer_done = (volatile uint8_t *)kmalloc(xfer_entries);
    c->xfer_cc = (volatile uint8_t *)kmalloc(xfer_entries);
    c->xfer_rem = (volatile uint32_t *)kmalloc(xfer_entries * sizeof(uint32_t));
    c->dcbaa = (uint64_t *)memory_page_alloc();
    c->evt_ring = (xhci_trb_t *)memory_page_alloc();
    c->erst = (xhci_erst_entry_t *)memory_page_alloc();
    c->input_ctx = (uint8_t *)memory_page_alloc();
    c->ctrl_buf = (uint8_t *)memory_page_alloc();
    if (!c->xfer_done || !c->xfer_cc || !c->xfer_rem ||
        !c->dcbaa || !c->evt_ring || !c->erst || !c->input_ctx || !c->ctrl_buf ||
        !xhci_ring_alloc(c, &c->cmd_ring, XHCI_RING_TRBS)) {
        xhci_free_ctrl(c);
        return;
    }
    memset((void *)(uintptr_t)c->xfer_done, 0, xfer_entries);
    memset((void *)(uintptr_t)c->xfer_cc, 0, xfer_entries);
    memset((void *)(uintptr_t)c->xfer_rem, 0, xfer_entries * sizeof(uint32_t));
    memset(c->dcbaa, 0, 4096u);
    memset(c->evt_ring, 0, 4096u);
    memset(c->erst, 0, 4096u);
    memset(c->input_ctx, 0, 4096u);
    memset(c->ctrl_buf, 0, 4096u);

    c->dcbaa_pa = usb_v2p(c->dcbaa);
    c->evt_pa = usb_v2p(c->evt_ring);
    c->erst_pa = usb_v2p(c->erst);
    c->input_ctx_pa = usb_v2p(c->input_ctx);
    c->ctrl_buf_pa = usb_v2p(c->ctrl_buf);
    if (!xhci_pa_ok(c, c->dcbaa_pa) || !xhci_pa_ok(c, c->evt_pa) || !xhci_pa_ok(c, c->erst_pa) ||
        !xhci_pa_ok(c, c->input_ctx_pa) || !xhci_pa_ok(c, c->ctrl_buf_pa)) {
        xhci_free_ctrl(c);
        return;
    }
    c->evt_deq = 0u;
    c->evt_cycle = 1u;

    /* Full dynamic Scratchpad Buffer allocation (supports all 10-bit hardware counts up to 1023) */
    if (c->scratch_cnt > 0u) {
        uint16_t cnt = c->scratch_cnt;
        uint32_t arr_pages = ((uint32_t)cnt * 8u + 4095u) / 4096u;
        c->scratch_arr = (uint64_t *)memory_pages_alloc_contiguous((ipo_size_t)arr_pages * 4096u, 4096u);
        c->scratch_pages = (void **)kmalloc((size_t)cnt * sizeof(void *));
        c->scratch_alloc_cnt = cnt;
        if (!c->scratch_arr || !c->scratch_pages || !xhci_pa_ok(c, usb_v2p(c->scratch_arr))) {
            c->scratch_alloc_cnt = 0u;
            xhci_free_ctrl(c);
            return;
        }
        memset(c->scratch_arr, 0, (size_t)arr_pages * 4096u);
        memset(c->scratch_pages, 0, (size_t)cnt * sizeof(void *));
        for (uint16_t s = 0u; s < cnt; s++) {
            void *sp = memory_page_alloc();
            uint64_t spa = usb_v2p(sp);
            if (!sp || !xhci_pa_ok(c, spa)) {
                if (sp) memory_page_free(sp);
                xhci_free_ctrl(c);
                return;
            }
            memset(sp, 0, 4096u);
            c->scratch_pages[s] = sp;
            c->scratch_arr[s] = spa;
        }
        c->dcbaa[0] = usb_v2p(c->scratch_arr);
    }

    xhci_wr32(c->op, 0x38u, c->max_slots);
    xhci_wr64(c->op, 0x30u, c->dcbaa_pa);
    xhci_wr64(c->op, 0x18u, c->cmd_ring.pa | 1ULL);

    c->erst[0].base = c->evt_pa;
    c->erst[0].size = c->evt_count;
    c->erst[0].rsvd = 0u;
    xhci_wr32(c->rt + 0x20u, 0x08u, 1u);
    xhci_wr64(c->rt + 0x20u, 0x18u, c->evt_pa);
    xhci_wr64(c->rt + 0x20u, 0x10u, c->erst_pa);

    xhci_wr32(c->op, 0x00u, xhci_rd32(c->op, 0x00u) | 1u);
    t0 = timer_millis();
    while ((xhci_rd32(c->op, 0x04u) & 1u) && timer_elapsed_ms(t0) < 200u) __asm__ volatile("pause");
    if (xhci_rd32(c->op, 0x04u) & 1u) {
        xhci_free_ctrl(c);
        return;
    }

    c->next = s_xhci_list;
    s_xhci_list = c;

    bool ppc = (hcc1 & (1u << 3)) != 0u;
    spin_lock_nopreempt(&c->lock);
    for (uint8_t p = 1u; p <= c->max_ports; p++) {
        uint32_t off = 0x400u + (uint32_t)(p - 1u) * 0x10u;
        if ((uint64_t)caplen + (uint64_t)off + 4ULL > bar_sz) break;
        uint32_t ps = xhci_rd32(c->op, off);
        if (ppc && !(ps & (1u << 9))) {
            xhci_wr32(c->op, off, (ps & 0x0E000E00u) | (1u << 9));
            xhci_delay_ms(20u);
            ps = xhci_rd32(c->op, off);
        }
        if ((ps & 1u) == 0u) continue;
        if ((ps & 2u) == 0u) {
            /* Issue Port Reset (PR bit 4) and clear CSC/PRC; retry with USB3 Warm Port Reset (WPR bit 31) if needed */
            xhci_wr32(c->op, off, (ps & 0x0E000E00u) | 0x00220210u);
            uint32_t rt0 = timer_millis();
            while (timer_elapsed_ms(rt0) < 200u) {
                ps = xhci_rd32(c->op, off);
                if (ps & 2u) break;
                __asm__ volatile("pause");
            }
            if ((ps & 2u) == 0u) {
                xhci_wr32(c->op, off, (ps & 0x0E000E00u) | 0x80220200u);
                rt0 = timer_millis();
                while (timer_elapsed_ms(rt0) < 200u) {
                    ps = xhci_rd32(c->op, off);
                    if (ps & 2u) break;
                    __asm__ volatile("pause");
                }
            }
            if ((ps & 2u) == 0u) continue;
        }
        uint8_t spd = (uint8_t)((ps >> 10) & 0x0Fu);
        xhci_enum_device_locked(c, p, 0u, spd, 0u, 0u, 0u);
    }
    spin_unlock_nopreempt(&c->lock);
}

void usb_xhci_init(void) {
    s_xhci_list = NULL;
    s_xhci_msc_count = 0u;
    s_xhci_hid_count = 0u;
    if (pci_get_count() == 0u) pci_scan_all(NULL, NULL);
    uint32_t cnt = pci_get_count();
    for (uint32_t i = 0u; i < cnt; i++) {
        xhci_probe_one(pci_get_device(i));
    }
    if (s_xhci_msc_count > 0u || s_xhci_hid_count > 0u) {
        printf("[usb_xhci] Active: %u storage, %u HID device(s)\n",
               s_xhci_msc_count, s_xhci_hid_count);
    }
}

void usb_xhci_poll(void) {
    for (xhci_ctrl_t *c = s_xhci_list; c; c = c->next) {
        if (c->hid_count == 0u || c->dead) continue;
        smp_preempt_disable();
        if (spin_trylock(&c->lock)) {
            xhci_service_events_locked(c);
            spin_unlock(&c->lock);
        }
        smp_preempt_enable();
    }
}

uint32_t usb_xhci_get_msc_count(void) { return s_xhci_msc_count; }
uint32_t usb_xhci_get_hid_count(void) { return s_xhci_hid_count; }
