#include "audio_hw.h"
#include <driver/pci.h>
#include <kernel/smp.h>
#include <memory/kmalloc.h>
#include <memory/memory_map.h>
#include <memory/address_space.h>
#include <kernel/irq.h>
#include <system/timer.h>
#include <stdio.h>
#include <string.h>

#define VSND_VENDOR_ID          0x1AF4u
#define VSND_DEV_MODERN         0x1059u
#define VSND_DEV_TRANS          0x1019u

#define VSND_RING_FRAMES        16384u
#define VSND_PERIOD_FRAMES      1024u
#define VSND_PERIOD_BYTES       (VSND_PERIOD_FRAMES * 4u)
#define VSND_PERIOD_SLOTS       (VSND_RING_FRAMES / VSND_PERIOD_FRAMES) /* 16 */

#define VSND_R_PCM_INFO         0x0100u
#define VSND_R_PCM_SET_PARAMS   0x0101u
#define VSND_R_PCM_PREPARE      0x0102u
#define VSND_R_PCM_RELEASE      0x0103u
#define VSND_R_PCM_START        0x0104u
#define VSND_R_PCM_STOP         0x0105u
#define VSND_S_OK               0x8000u

#define VSND_PCM_FMT_S16        5u
#define VSND_PCM_RATE_5512      0u
#define VSND_PCM_RATE_8000      1u
#define VSND_PCM_RATE_11025     2u
#define VSND_PCM_RATE_16000     3u
#define VSND_PCM_RATE_22050     4u
#define VSND_PCM_RATE_32000     5u
#define VSND_PCM_RATE_44100     6u
#define VSND_PCM_RATE_48000     7u
#define VSND_PCM_RATE_64000     8u
#define VSND_PCM_RATE_88200     9u
#define VSND_PCM_RATE_96000     10u
#define VSND_PCM_RATE_176400    11u
#define VSND_PCM_RATE_192000    12u
#define VSND_PCM_RATE_384000    13u

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} vsnd_desc_t;

typedef struct __attribute__((packed)) {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];
} vsnd_avail_t;

typedef struct __attribute__((packed)) {
    uint32_t id;
    uint32_t len;
} vsnd_used_elem_t;

typedef struct __attribute__((packed)) {
    uint16_t flags;
    uint16_t idx;
    vsnd_used_elem_t ring[];
} vsnd_used_t;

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
} vsnd_common_t;

typedef struct __attribute__((packed)) {
    uint32_t jacks;
    uint32_t streams;
    uint32_t chmaps;
} vsnd_cfg_t;

typedef struct __attribute__((packed)) {
    uint32_t code;
    uint32_t start_id;
    uint32_t count;
    uint32_t size;
} vsnd_query_info_t;

#define VSND_PCM_INFO_WIRE_BYTES 32u

typedef struct {
    uint32_t hda_fn_nid;
    uint32_t features;
    uint64_t formats;
    uint64_t rates;
    uint8_t  direction;
    uint8_t  channels_min;
    uint8_t  channels_max;
    uint8_t *padding;
    size_t   padding_len;
    size_t   padding_cap;
} vsnd_pcm_info_t;

typedef struct __attribute__((packed)) {
    uint32_t code;
    uint32_t stream_id;
    uint32_t buffer_bytes;
    uint32_t period_bytes;
    uint32_t features;
    uint8_t  channels;
    uint8_t  format;
    uint8_t  rate;
    uint8_t  padding;
} vsnd_pcm_set_params_t;

typedef struct __attribute__((packed)) {
    uint32_t code;
    uint32_t stream_id;
} vsnd_pcm_hdr_t;

typedef struct __attribute__((packed)) {
    uint32_t stream_id;
} vsnd_pcm_xfer_t;

typedef struct __attribute__((packed)) {
    uint32_t status;
    uint32_t latency_bytes;
} vsnd_pcm_status_t;

typedef struct {
    void *ring_mem;
    uint16_t qsz;
    uint16_t last_used;
    vsnd_desc_t *desc;
    vsnd_avail_t *avail;
    vsnd_used_t *used;
    volatile uint16_t *notify_ptr;
} vsnd_queue_t;

typedef struct {
    bool initialized;
    bool dead;
    pci_device_t pdev;
    volatile vsnd_common_t *common;
    volatile uint8_t *notify_base;
    uint32_t notify_len;
    uint32_t notify_mult;
    volatile uint8_t *isr;
    volatile vsnd_cfg_t *dev_cfg;
    spinlock_t ctrl_lock;

    vsnd_queue_t ctrlq;
    vsnd_queue_t eventq;
    vsnd_queue_t txq;
    vsnd_queue_t rxq;

    uint8_t *ctrl_buf;
    size_t ctrl_buf_cap;

    bool has_out;
    uint32_t out_stream_id;
    uint8_t out_rate_enum;
    uint32_t out_rate_hz;
    uint32_t tx_slot_count;
    int16_t *out_ring;
    vsnd_pcm_xfer_t *tx_hdrs;
    vsnd_pcm_status_t *tx_stats;
    uint64_t tx_mixed_end;
    uint64_t tx_submitted;
    uint64_t tx_completed;
    bool *tx_inflight;
    size_t tx_inflight_cap;
    bool tx_running;

    bool has_in;
    uint32_t in_stream_id;
    uint8_t in_rate_enum;
    uint32_t in_rate_hz;
    uint32_t rx_slot_count;
    int16_t *in_ring;
    vsnd_pcm_xfer_t *rx_hdrs;
    vsnd_pcm_status_t *rx_stats;
    uint32_t rx_queued;
    uint32_t rx_read_off;
    bool rx_running;
} vsnd_state_t;

static vsnd_state_t s_vsnd = {0};

static void vsnd_free_pages(void *ptr, size_t bytes) {
    if (!ptr) return;
    size_t aligned = (bytes + 4095u) & ~(size_t)4095u;
    for (size_t off = 0u; off < aligned; off += 4096u) {
        memory_page_free((uint8_t *)ptr + off);
    }
}

static void *vsnd_map_cap(const pci_device_t *pdev, uint8_t cap_off, uint32_t *out_len) {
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
    if (len == 0u) len = 4096u;
    void *ptr = pci_map_bar(base + (uint64_t)off, len);
    if (ptr && out_len) *out_len = len;
    return ptr;
}

static void vsnd_pcm_info_from_raw(vsnd_pcm_info_t *info, const uint8_t *raw, size_t wire_len) {
    if (!info || !raw || wire_len < 27u) return;
    memset(info, 0, sizeof(*info));
    memcpy(&info->hda_fn_nid, raw + 0u, sizeof(uint32_t));
    memcpy(&info->features,   raw + 4u, sizeof(uint32_t));
    memcpy(&info->formats,    raw + 8u, sizeof(uint64_t));
    memcpy(&info->rates,      raw + 16u, sizeof(uint64_t));
    info->direction    = raw[24];
    info->channels_min = raw[25];
    info->channels_max = raw[26];
    size_t pad_len = wire_len - 27u;
    if (pad_len > 0u) {
        info->padding = (uint8_t *)kmalloc(pad_len);
        if (info->padding) {
            memcpy(info->padding, raw + 27u, pad_len);
            info->padding_len = pad_len;
            info->padding_cap = pad_len;
        }
    }
}

static void vsnd_pcm_info_free(vsnd_pcm_info_t *info) {
    if (!info) return;
    if (info->padding) kfree(info->padding);
    memset(info, 0, sizeof(*info));
}

static bool vsnd_setup_queue(uint16_t qidx, vsnd_queue_t *q, bool alloc_now) {
    memset(q, 0, sizeof(*q));
    s_vsnd.common->queue_select = qidx;
    __sync_synchronize();
    uint16_t qsz = s_vsnd.common->queue_size;
    if (qsz < 2u || (qsz & (uint16_t)(qsz - 1u)) != 0u) return false;
    if (!alloc_now) return true;

    uint64_t n_off = (uint64_t)s_vsnd.common->queue_notify_off * (uint64_t)s_vsnd.notify_mult;
    if (n_off + 2ULL > (uint64_t)s_vsnd.notify_len) return false;

    uint32_t desc_bytes  = (uint32_t)qsz * (uint32_t)sizeof(vsnd_desc_t);
    uint32_t avail_bytes = 6u + (uint32_t)qsz * 2u;
    uint32_t used_off    = (desc_bytes + avail_bytes + 4095u) & ~4095u;
    uint32_t used_bytes  = 6u + (uint32_t)qsz * (uint32_t)sizeof(vsnd_used_elem_t);
    uint32_t total       = (used_off + used_bytes + 4095u) & ~4095u;

    void *mem = memory_pages_alloc_contiguous(total, 4096u);
    if (!mem) return false;
    uint64_t pbase = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)mem, false);
    if (pbase == 0u) {
        vsnd_free_pages(mem, total);
        return false;
    }
    memset(mem, 0, total);

    q->ring_mem = mem;
    q->qsz = qsz;
    q->desc  = (vsnd_desc_t *)mem;
    q->avail = (vsnd_avail_t *)((uint8_t *)mem + desc_bytes);
    q->used  = (vsnd_used_t *)((uint8_t *)mem + used_off);
    q->notify_ptr = (volatile uint16_t *)(s_vsnd.notify_base + (size_t)n_off);
    s_vsnd.common->queue_msix_vector = 0xFFFFu;
    s_vsnd.common->queue_desc_lo   = (uint32_t)pbase;
    s_vsnd.common->queue_desc_hi   = (uint32_t)(pbase >> 32);
    s_vsnd.common->queue_driver_lo = (uint32_t)(pbase + desc_bytes);
    s_vsnd.common->queue_driver_hi = (uint32_t)((pbase + desc_bytes) >> 32);
    s_vsnd.common->queue_device_lo = (uint32_t)(pbase + used_off);
    s_vsnd.common->queue_device_hi = (uint32_t)((pbase + used_off) >> 32);
    if (qidx == 0u) {
        /* Control queue is strictly synchronous/polled; suppress unneeded completion IRQs. */
        q->avail->flags = 1u;
    }
    __sync_synchronize();
    s_vsnd.common->queue_enable = 1u;
    return true;
}

static bool vsnd_ctrl_exec(const void *req, uint32_t req_len, void *resp, uint32_t resp_len) {
    if (s_vsnd.dead || !s_vsnd.ctrlq.ring_mem || !s_vsnd.ctrlq.notify_ptr || req_len == 0u || resp_len < 4u) return false;
    size_t req_aligned = ((size_t)req_len + 63u) & ~(size_t)63u;
    if (req_aligned < req_len || req_aligned > SIZE_MAX - (size_t)resp_len) return false;
    size_t total_need = req_aligned + (size_t)resp_len;
    if (total_need > SIZE_MAX - 4095u) return false;
    total_need = (total_need + 4095u) & ~(size_t)4095u;

    spin_lock_nopreempt(&s_vsnd.ctrl_lock);
    if (s_vsnd.dead) {
        spin_unlock_nopreempt(&s_vsnd.ctrl_lock);
        return false;
    }
    if (!s_vsnd.ctrl_buf || total_need > s_vsnd.ctrl_buf_cap) {
        uint8_t *nb = (uint8_t *)memory_pages_alloc_contiguous(total_need, 4096u);
        if (!nb) {
            spin_unlock_nopreempt(&s_vsnd.ctrl_lock);
            return false;
        }
        if (s_vsnd.ctrl_buf) {
            vsnd_free_pages(s_vsnd.ctrl_buf, s_vsnd.ctrl_buf_cap);
        }
        s_vsnd.ctrl_buf = nb;
        s_vsnd.ctrl_buf_cap = total_need;
    }
    uint8_t *req_dma  = s_vsnd.ctrl_buf;
    uint8_t *resp_dma = s_vsnd.ctrl_buf + req_aligned;
    uint64_t req_pa  = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)req_dma, false);
    uint64_t resp_pa = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)resp_dma, false);
    if (req_pa == 0ULL || resp_pa == 0ULL) {
        spin_unlock_nopreempt(&s_vsnd.ctrl_lock);
        return false;
    }
    memcpy(req_dma, req, req_len);
    memset(resp_dma, 0, resp_len);

    vsnd_queue_t *q = &s_vsnd.ctrlq;
    if (q->qsz < 2u) {
        spin_unlock_nopreempt(&s_vsnd.ctrl_lock);
        return false;
    }
    q->desc[0].addr  = req_pa;
    q->desc[0].len   = req_len;
    q->desc[0].flags = 1u; /* NEXT */
    q->desc[0].next  = 1u;

    q->desc[1].addr  = resp_pa;
    q->desc[1].len   = resp_len;
    q->desc[1].flags = 2u; /* WRITE */
    q->desc[1].next  = 0u;

    uint16_t aidx = q->avail->idx;
    q->avail->ring[aidx & (uint16_t)(q->qsz - 1u)] = 0u;
    __sync_synchronize();
    q->avail->idx = (uint16_t)(aidx + 1u);
    __sync_synchronize();
    *q->notify_ptr = 0u;

    while (q->used->idx == q->last_used) {
        uint8_t st = s_vsnd.common->device_status;
        if (st == 0xFFu || (st & 0x40u) != 0u) {
            s_vsnd.dead = true;
            spin_unlock_nopreempt(&s_vsnd.ctrl_lock);
            return false;
        }
        __sync_synchronize();
        __asm__ volatile("pause");
    }
    q->last_used = q->used->idx;
    if (resp && resp_len > 0u) memcpy(resp, resp_dma, resp_len);
    bool ok = (*(const uint32_t *)resp_dma) == VSND_S_OK;
    spin_unlock_nopreempt(&s_vsnd.ctrl_lock);
    return ok;
}

static void vsnd_reap_tx(void) {
    vsnd_queue_t *q = &s_vsnd.txq;
    if (!q->ring_mem || !s_vsnd.tx_inflight || s_vsnd.tx_slot_count == 0u) return;
    __sync_synchronize();
    while (q->last_used != q->used->idx) {
        uint16_t us = (uint16_t)(q->last_used & (uint16_t)(q->qsz - 1u));
        uint32_t head = q->used->ring[us].id;
        q->last_used++;
        uint32_t slot = head / 3u;
        if ((head % 3u) == 0u && slot < s_vsnd.tx_slot_count && s_vsnd.tx_inflight[slot]) {
            s_vsnd.tx_inflight[slot] = false;
            s_vsnd.tx_completed += VSND_PERIOD_FRAMES;
        }
    }
}

static void vsnd_submit_ready_tx(void) {
    if (s_vsnd.dead || !s_vsnd.tx_running || !s_vsnd.txq.ring_mem || !s_vsnd.tx_inflight || s_vsnd.tx_slot_count == 0u) return;
    vsnd_reap_tx();
    vsnd_queue_t *q = &s_vsnd.txq;
    bool pushed = false;

    while (s_vsnd.tx_submitted + VSND_PERIOD_FRAMES <= s_vsnd.tx_mixed_end &&
           (s_vsnd.tx_submitted - s_vsnd.tx_completed) < (uint64_t)s_vsnd.tx_slot_count * VSND_PERIOD_FRAMES) {
        uint32_t slot = (uint32_t)((s_vsnd.tx_submitted / VSND_PERIOD_FRAMES) % s_vsnd.tx_slot_count);
        if (s_vsnd.tx_inflight[slot]) break;

        uint16_t d0 = (uint16_t)(slot * 3u);
        if ((uint32_t)d0 + 2u >= (uint32_t)q->qsz) break;
        s_vsnd.tx_hdrs[slot].stream_id = s_vsnd.out_stream_id;
        s_vsnd.tx_stats[slot].status = 0u;
        s_vsnd.tx_stats[slot].latency_bytes = 0u;

        q->desc[d0].addr  = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)&s_vsnd.tx_hdrs[slot], false);
        q->desc[d0].len   = sizeof(vsnd_pcm_xfer_t);
        q->desc[d0].flags = 1u;
        q->desc[d0].next  = (uint16_t)(d0 + 1u);

        q->desc[d0 + 1u].addr  = (uint64_t)address_space_virt_to_phys(
            (ipo_vaddr_t)(uintptr_t)((uint8_t *)s_vsnd.out_ring + (size_t)slot * VSND_PERIOD_BYTES), false);
        q->desc[d0 + 1u].len   = VSND_PERIOD_BYTES;
        q->desc[d0 + 1u].flags = 1u;
        q->desc[d0 + 1u].next  = (uint16_t)(d0 + 2u);

        q->desc[d0 + 2u].addr  = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)&s_vsnd.tx_stats[slot], false);
        q->desc[d0 + 2u].len   = sizeof(vsnd_pcm_status_t);
        q->desc[d0 + 2u].flags = 2u; /* WRITE */
        q->desc[d0 + 2u].next  = 0u;

        uint16_t aidx = q->avail->idx;
        q->avail->ring[aidx & (uint16_t)(q->qsz - 1u)] = d0;
        __sync_synchronize();
        q->avail->idx = (uint16_t)(aidx + 1u);
        s_vsnd.tx_inflight[slot] = true;
        s_vsnd.tx_submitted += VSND_PERIOD_FRAMES;
        pushed = true;
    }

    if (pushed) {
        __sync_synchronize();
        *q->notify_ptr = 2u;
    }
}

static void vsnd_irq_handler(uint8_t irq, void *ctx) {
    (void)irq;
    (void)ctx;
    if (!s_vsnd.initialized || !s_vsnd.isr) return;
    if (*s_vsnd.isr & 1u) {
        audio_notify_irq_work();
    }
}

static int16_t *vsnd_get_dma_ring(void) {
    return s_vsnd.out_ring;
}

static uint32_t vsnd_get_hw_frame(void) {
    if (!s_vsnd.initialized) return 0u;
    vsnd_reap_tx();
    return (uint32_t)(s_vsnd.tx_completed & (VSND_RING_FRAMES - 1u));
}

static bool vsnd_start(void) {
    if (!s_vsnd.initialized || s_vsnd.dead || !s_vsnd.has_out || s_vsnd.tx_slot_count == 0u) return false;
    if (s_vsnd.tx_running) return true;

    if (!s_vsnd.tx_inflight || s_vsnd.tx_inflight_cap < s_vsnd.tx_slot_count) {
        bool *ni = (bool *)krealloc(s_vsnd.tx_inflight, (size_t)s_vsnd.tx_slot_count * sizeof(bool));
        if (!ni) return false;
        s_vsnd.tx_inflight = ni;
        s_vsnd.tx_inflight_cap = s_vsnd.tx_slot_count;
    }
    memset(s_vsnd.tx_inflight, 0, s_vsnd.tx_inflight_cap * sizeof(bool));

    vsnd_pcm_set_params_t sp = {
        .code = VSND_R_PCM_SET_PARAMS,
        .stream_id = s_vsnd.out_stream_id,
        .buffer_bytes = s_vsnd.tx_slot_count * VSND_PERIOD_BYTES,
        .period_bytes = VSND_PERIOD_BYTES,
        .features = 0u,
        .channels = 2u,
        .format = VSND_PCM_FMT_S16,
        .rate = s_vsnd.out_rate_enum,
        .padding = 0u,
    };
    uint32_t st = 0u;
    if (!vsnd_ctrl_exec(&sp, sizeof(sp), &st, sizeof(st))) return false;

    vsnd_pcm_hdr_t cmd = { .code = VSND_R_PCM_PREPARE, .stream_id = s_vsnd.out_stream_id };
    if (!vsnd_ctrl_exec(&cmd, sizeof(cmd), &st, sizeof(st))) {
        cmd.code = VSND_R_PCM_RELEASE;
        (void)vsnd_ctrl_exec(&cmd, sizeof(cmd), &st, sizeof(st));
        return false;
    }

    cmd.code = VSND_R_PCM_START;
    if (!vsnd_ctrl_exec(&cmd, sizeof(cmd), &st, sizeof(st))) {
        cmd.code = VSND_R_PCM_RELEASE;
        (void)vsnd_ctrl_exec(&cmd, sizeof(cmd), &st, sizeof(st));
        return false;
    }

    s_vsnd.tx_mixed_end = 0ULL;
    s_vsnd.tx_submitted = 0ULL;
    s_vsnd.tx_completed = 0ULL;
    s_vsnd.tx_running = true;
    return true;
}

static void vsnd_stop(void) {
    if (!s_vsnd.initialized || !s_vsnd.tx_running) return;
    vsnd_pcm_hdr_t cmd = { .code = VSND_R_PCM_STOP, .stream_id = s_vsnd.out_stream_id };
    uint32_t st = 0u;
    (void)vsnd_ctrl_exec(&cmd, sizeof(cmd), &st, sizeof(st));
    uint32_t t0 = timer_millis();
    while (s_vsnd.tx_completed < s_vsnd.tx_submitted && (uint32_t)(timer_millis() - t0) < 250u) {
        vsnd_reap_tx();
        __asm__ volatile("pause");
    }
    cmd.code = VSND_R_PCM_RELEASE;
    (void)vsnd_ctrl_exec(&cmd, sizeof(cmd), &st, sizeof(st));
    vsnd_reap_tx();
    s_vsnd.txq.last_used = s_vsnd.txq.used->idx;
    s_vsnd.tx_running = false;
}

static void vsnd_commit_frames(uint64_t write_start, uint32_t count) {
    if (!s_vsnd.initialized || !s_vsnd.tx_running) return;
    if (write_start + (uint64_t)count > s_vsnd.tx_mixed_end) {
        s_vsnd.tx_mixed_end = write_start + (uint64_t)count;
    }
    vsnd_submit_ready_tx();
}

static void vsnd_set_master_vol(uint8_t left, uint8_t right) {
    (void)left; (void)right;
}

static void vsnd_submit_rx_slot(uint32_t slot) {
    vsnd_queue_t *q = &s_vsnd.rxq;
    uint16_t d0 = (uint16_t)(slot * 3u);
    if ((uint32_t)d0 + 2u >= (uint32_t)q->qsz) return;
    s_vsnd.rx_hdrs[slot].stream_id = s_vsnd.in_stream_id;
    s_vsnd.rx_stats[slot].status = 0u;
    s_vsnd.rx_stats[slot].latency_bytes = 0u;

    q->desc[d0].addr  = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)&s_vsnd.rx_hdrs[slot], false);
    q->desc[d0].len   = sizeof(vsnd_pcm_xfer_t);
    q->desc[d0].flags = 1u;
    q->desc[d0].next  = (uint16_t)(d0 + 1u);

    q->desc[d0 + 1u].addr  = (uint64_t)address_space_virt_to_phys(
        (ipo_vaddr_t)(uintptr_t)((uint8_t *)s_vsnd.in_ring + (size_t)slot * VSND_PERIOD_BYTES), false);
    q->desc[d0 + 1u].len   = VSND_PERIOD_BYTES;
    q->desc[d0 + 1u].flags = 3u; /* NEXT | WRITE */
    q->desc[d0 + 1u].next  = (uint16_t)(d0 + 2u);

    q->desc[d0 + 2u].addr  = (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)&s_vsnd.rx_stats[slot], false);
    q->desc[d0 + 2u].len   = sizeof(vsnd_pcm_status_t);
    q->desc[d0 + 2u].flags = 2u; /* WRITE */
    q->desc[d0 + 2u].next  = 0u;

    uint16_t aidx = q->avail->idx;
    q->avail->ring[aidx % q->qsz] = d0;
    __sync_synchronize();
    q->avail->idx = (uint16_t)(aidx + 1u);
}

static bool vsnd_capture_start(void) {
    if (!s_vsnd.initialized || s_vsnd.dead || !s_vsnd.has_in || !s_vsnd.rxq.ring_mem ||
        !s_vsnd.rxq.notify_ptr || s_vsnd.rx_slot_count == 0u) return false;
    if (s_vsnd.rx_running) return true;

    s_vsnd.rxq.last_used = s_vsnd.rxq.used->idx;

    vsnd_pcm_set_params_t sp = {
        .code = VSND_R_PCM_SET_PARAMS,
        .stream_id = s_vsnd.in_stream_id,
        .buffer_bytes = s_vsnd.rx_slot_count * VSND_PERIOD_BYTES,
        .period_bytes = VSND_PERIOD_BYTES,
        .features = 0u,
        .channels = 2u,
        .format = VSND_PCM_FMT_S16,
        .rate = s_vsnd.in_rate_enum,
        .padding = 0u,
    };
    uint32_t st = 0u;
    if (!vsnd_ctrl_exec(&sp, sizeof(sp), &st, sizeof(st))) return false;
    vsnd_pcm_hdr_t cmd = { .code = VSND_R_PCM_PREPARE, .stream_id = s_vsnd.in_stream_id };
    if (!vsnd_ctrl_exec(&cmd, sizeof(cmd), &st, sizeof(st))) {
        cmd.code = VSND_R_PCM_RELEASE;
        (void)vsnd_ctrl_exec(&cmd, sizeof(cmd), &st, sizeof(st));
        return false;
    }
    cmd.code = VSND_R_PCM_START;
    if (!vsnd_ctrl_exec(&cmd, sizeof(cmd), &st, sizeof(st))) {
        cmd.code = VSND_R_PCM_RELEASE;
        (void)vsnd_ctrl_exec(&cmd, sizeof(cmd), &st, sizeof(st));
        return false;
    }

    uint32_t prequeue = (s_vsnd.rx_slot_count < 4u) ? s_vsnd.rx_slot_count : 4u;
    for (uint32_t i = 0u; i < prequeue; i++) {
        vsnd_submit_rx_slot(i);
    }
    __sync_synchronize();
    *s_vsnd.rxq.notify_ptr = 3u;
    s_vsnd.rx_read_off = 0u;
    s_vsnd.rx_running = true;
    return true;
}

static void vsnd_capture_stop(void) {
    if (!s_vsnd.initialized || !s_vsnd.rx_running) return;
    vsnd_pcm_hdr_t cmd = { .code = VSND_R_PCM_STOP, .stream_id = s_vsnd.in_stream_id };
    uint32_t st = 0u;
    (void)vsnd_ctrl_exec(&cmd, sizeof(cmd), &st, sizeof(st));
    cmd.code = VSND_R_PCM_RELEASE;
    (void)vsnd_ctrl_exec(&cmd, sizeof(cmd), &st, sizeof(st));
    s_vsnd.rx_running = false;
}

static uint32_t vsnd_capture_poll_s16(int16_t *out_stereo, uint32_t max_frames) {
    if (!s_vsnd.initialized || s_vsnd.dead || !s_vsnd.rx_running || !out_stereo || max_frames == 0u) return 0u;
    vsnd_queue_t *q = &s_vsnd.rxq;
    __sync_synchronize();
    if (q->last_used == q->used->idx) return 0u;

    uint16_t us = (uint16_t)(q->last_used & (uint16_t)(q->qsz - 1u));
    uint32_t head = q->used->ring[us].id;
    uint32_t slot = head / 3u;
    if ((head % 3u) != 0u || slot >= s_vsnd.rx_slot_count || s_vsnd.rx_stats[slot].status != VSND_S_OK) {
        q->last_used++;
        if (slot < s_vsnd.rx_slot_count) {
            vsnd_submit_rx_slot(slot);
            __sync_synchronize();
            *q->notify_ptr = 3u;
        }
        return 0u;
    }

    uint32_t take = VSND_PERIOD_FRAMES - s_vsnd.rx_read_off;
    if (take > max_frames) take = max_frames;
    const int16_t *src = s_vsnd.in_ring + slot * VSND_PERIOD_FRAMES * 2u + s_vsnd.rx_read_off * 2u;
    memcpy(out_stereo, src, take * 4u);
    s_vsnd.rx_read_off += take;

    if (s_vsnd.rx_read_off >= VSND_PERIOD_FRAMES) {
        s_vsnd.rx_read_off = 0u;
        q->last_used++;
        vsnd_submit_rx_slot(slot);
        __sync_synchronize();
        *q->notify_ptr = 3u;
    }
    return take;
}

static audio_hw_ops_t s_vsnd_ops = {
    .backend_id = AUDIO_BACKEND_VIRTIO_SND,
    .name = "VirtIO Sound Device (1.0 Virtqueue DMA)",
    .dev_info_name = "VirtIO Sound Controller (Virtqueue)",
    .supports_irq = true,
    .supports_dma = true,
    .supports_capture = false,
    .sample_rate = 44100u,
    .capture_rate = 44100u,
    .ring_frames = VSND_RING_FRAMES,
    .period_frames = VSND_PERIOD_FRAMES,
    .get_dma_ring = vsnd_get_dma_ring,
    .get_hw_frame = vsnd_get_hw_frame,
    .start = vsnd_start,
    .stop = vsnd_stop,
    .commit_frames = vsnd_commit_frames,
    .set_master_vol = vsnd_set_master_vol,
    .capture_start = vsnd_capture_start,
    .capture_stop = vsnd_capture_stop,
    .capture_poll_s16 = vsnd_capture_poll_s16,
};

const audio_hw_ops_t *virtio_sound_probe(void) {
    if (s_vsnd.initialized) return &s_vsnd_ops;

    uint32_t cnt = pci_get_count();
    const pci_device_t *found = NULL;
    for (uint32_t i = 0u; i < cnt; i++) {
        const pci_device_t *d = pci_get_device(i);
        if (!d || d->vendor_id != VSND_VENDOR_ID) continue;
        if (d->device_id == VSND_DEV_MODERN || d->device_id == VSND_DEV_TRANS) {
            found = d;
            break;
        }
    }
    if (!found) return NULL;

    uint16_t pci_st = pci_read_word(found->bus, found->slot, found->func, 0x06u);
    if ((pci_st & 0x0010u) == 0u) return NULL;

    pci_enable_bus_mastering(found);
    memset(&s_vsnd, 0, sizeof(s_vsnd));
    spinlock_init(&s_vsnd.ctrl_lock);
    s_vsnd.pdev = *found;
    s_vsnd.pdev.bar = NULL;
    s_vsnd.pdev.bar_cap = 0u;
    s_vsnd.pdev.bar_count = 0u;
    s_vsnd.pdev.vendor_name = NULL;
    s_vsnd.pdev.device_name = NULL;

    uint8_t *visited_caps = NULL;
    size_t visited_cnt = 0u;
    size_t visited_cap = 0u;
    uint8_t cap = (uint8_t)(pci_read_byte(found->bus, found->slot, found->func, 0x34u) & 0xFCu);
    while (cap >= 0x40u && cap <= 0xECu) {
        bool seen = false;
        for (size_t vi = 0u; vi < visited_cnt; vi++) {
            if (visited_caps[vi] == cap) { seen = true; break; }
        }
        if (seen) break;
        if (!kgrow_array((void **)&visited_caps, &visited_cap, visited_cnt + 1u, sizeof(uint8_t), 8u)) break;
        visited_caps[visited_cnt++] = cap;

        uint8_t id   = pci_read_byte(found->bus, found->slot, found->func, cap);
        uint8_t next = (uint8_t)(pci_read_byte(found->bus, found->slot, found->func, (uint8_t)(cap + 1u)) & 0xFCu);
        uint8_t clen = pci_read_byte(found->bus, found->slot, found->func, (uint8_t)(cap + 2u));
        if (id == 0x09u && clen >= 16u) {
            uint8_t ctype = pci_read_byte(found->bus, found->slot, found->func, (uint8_t)(cap + 3u));
            if (ctype == 1u && !s_vsnd.common) {
                uint32_t cl = 0u;
                s_vsnd.common = (volatile vsnd_common_t *)vsnd_map_cap(found, cap, &cl);
                if (cl < sizeof(vsnd_common_t)) s_vsnd.common = NULL;
            } else if (ctype == 2u && !s_vsnd.notify_base && clen >= 20u && cap <= 0xE8u) {
                s_vsnd.notify_base = (volatile uint8_t *)vsnd_map_cap(found, cap, &s_vsnd.notify_len);
                s_vsnd.notify_mult = pci_read_dword(found->bus, found->slot, found->func, (uint8_t)(cap + 16u));
            } else if (ctype == 3u && !s_vsnd.isr) {
                uint32_t il = 0u;
                s_vsnd.isr = (volatile uint8_t *)vsnd_map_cap(found, cap, &il);
                if (il == 0u) s_vsnd.isr = NULL;
            } else if (ctype == 4u && !s_vsnd.dev_cfg) {
                uint32_t dl = 0u;
                s_vsnd.dev_cfg = (volatile vsnd_cfg_t *)vsnd_map_cap(found, cap, &dl);
                if (dl < sizeof(vsnd_cfg_t)) s_vsnd.dev_cfg = NULL;
            }
        }
        cap = next;
    }
    if (visited_caps) kfree(visited_caps);

    if (!s_vsnd.common || !s_vsnd.notify_base || !s_vsnd.dev_cfg) {
        memset(&s_vsnd, 0, sizeof(s_vsnd));
        return NULL;
    }

    s_vsnd.common->device_status = 0u;
    for (;;) {
        uint8_t st = s_vsnd.common->device_status;
        if (st == 0u) break;
        if (st == 0xFFu) {
            memset(&s_vsnd, 0, sizeof(s_vsnd));
            return NULL;
        }
        __asm__ volatile("pause");
    }
    s_vsnd.common->device_status = 1u | 2u;
    __sync_synchronize();

    s_vsnd.common->device_feature_select = 0u;
    (void)s_vsnd.common->device_feature;
    s_vsnd.common->driver_feature_select = 0u;
    s_vsnd.common->driver_feature = 0u;
    s_vsnd.common->device_feature_select = 1u;
    uint32_t f_hi = s_vsnd.common->device_feature;
    if ((f_hi & 1u) == 0u) {
        s_vsnd.common->device_status = 0x80u;
        memset(&s_vsnd, 0, sizeof(s_vsnd));
        return NULL;
    }
    s_vsnd.common->driver_feature_select = 1u;
    s_vsnd.common->driver_feature = 1u;
    __sync_synchronize();
    s_vsnd.common->device_status = 1u | 2u | 8u;
    __sync_synchronize();
    if ((s_vsnd.common->device_status & 8u) == 0u) {
        s_vsnd.common->device_status = 0u;
        memset(&s_vsnd, 0, sizeof(s_vsnd));
        return NULL;
    }

    s_vsnd.ctrl_buf = (uint8_t *)memory_pages_alloc_contiguous(4096u, 4096u);
    s_vsnd.ctrl_buf_cap = s_vsnd.ctrl_buf ? 4096u : 0u;
    s_vsnd.out_ring = (int16_t *)memory_pages_alloc_contiguous(VSND_RING_FRAMES * 4u, 4096u);
    s_vsnd.tx_hdrs  = (vsnd_pcm_xfer_t *)memory_page_alloc();
    s_vsnd.tx_stats = s_vsnd.tx_hdrs ? (vsnd_pcm_status_t *)((uint8_t *)s_vsnd.tx_hdrs + 1024u) : NULL;
    if (!s_vsnd.ctrl_buf || !s_vsnd.out_ring || !s_vsnd.tx_hdrs) {
        s_vsnd.common->device_status = 0u;
        vsnd_free_pages(s_vsnd.ctrl_buf, s_vsnd.ctrl_buf_cap);
        vsnd_free_pages(s_vsnd.out_ring, VSND_RING_FRAMES * 4u);
        if (s_vsnd.tx_hdrs) memory_page_free(s_vsnd.tx_hdrs);
        memset(&s_vsnd, 0, sizeof(s_vsnd));
        return NULL;
    }
    memset(s_vsnd.out_ring, 0, VSND_RING_FRAMES * 4u);

    if (!vsnd_setup_queue(0u, &s_vsnd.ctrlq, true) ||
        !vsnd_setup_queue(1u, &s_vsnd.eventq, true) ||
        !vsnd_setup_queue(2u, &s_vsnd.txq, true)) {
        s_vsnd.common->device_status = 0u;
        vsnd_free_pages(s_vsnd.ctrl_buf, s_vsnd.ctrl_buf_cap);
        vsnd_free_pages(s_vsnd.out_ring, VSND_RING_FRAMES * 4u);
        memory_page_free(s_vsnd.tx_hdrs);
        memset(&s_vsnd, 0, sizeof(s_vsnd));
        return NULL;
    }
    s_vsnd.tx_slot_count = (uint32_t)(s_vsnd.txq.qsz / 3u);
    if (s_vsnd.tx_slot_count > VSND_PERIOD_SLOTS) s_vsnd.tx_slot_count = VSND_PERIOD_SLOTS;
    if (s_vsnd.tx_slot_count == 0u) {
        s_vsnd.common->device_status = 0u;
        vsnd_free_pages(s_vsnd.ctrl_buf, s_vsnd.ctrl_buf_cap);
        vsnd_free_pages(s_vsnd.out_ring, VSND_RING_FRAMES * 4u);
        memory_page_free(s_vsnd.tx_hdrs);
        memset(&s_vsnd, 0, sizeof(s_vsnd));
        return NULL;
    }
    if (vsnd_setup_queue(3u, &s_vsnd.rxq, true)) {
        s_vsnd.rx_slot_count = (uint32_t)(s_vsnd.rxq.qsz / 3u);
        if (s_vsnd.rx_slot_count > VSND_PERIOD_SLOTS) s_vsnd.rx_slot_count = VSND_PERIOD_SLOTS;
    }

    __sync_synchronize();
    s_vsnd.common->device_status = 1u | 2u | 8u | 4u; /* DRIVER_OK */
    __sync_synchronize();

    uint32_t stream_cnt = s_vsnd.dev_cfg->streams;
    if (stream_cnt == 0u ||
        stream_cnt > (UINT32_MAX - 4u) / VSND_PCM_INFO_WIRE_BYTES ||
        (size_t)stream_cnt > (SIZE_MAX - 4u) / VSND_PCM_INFO_WIRE_BYTES) {
        s_vsnd.common->device_status = 0u;
        memset(&s_vsnd, 0, sizeof(s_vsnd));
        return NULL;
    }

    vsnd_query_info_t qreq = {
        .code = VSND_R_PCM_INFO,
        .start_id = 0u,
        .count = stream_cnt,
        .size = VSND_PCM_INFO_WIRE_BYTES,
    };
    size_t qresp_len = 4u + (size_t)stream_cnt * VSND_PCM_INFO_WIRE_BYTES;
    uint8_t *qresp = (uint8_t *)kmalloc(qresp_len);
    if (!qresp) {
        s_vsnd.common->device_status = 0u;
        memset(&s_vsnd, 0, sizeof(s_vsnd));
        return NULL;
    }
    memset(qresp, 0, qresp_len);
    if (!vsnd_ctrl_exec(&qreq, sizeof(qreq), qresp, (uint32_t)qresp_len)) {
        kfree(qresp);
        s_vsnd.common->device_status = 0u;
        memset(&s_vsnd, 0, sizeof(s_vsnd));
        return NULL;
    }

    /* Pick any supported device PCM rate, preferring common defaults first. */
    static const struct {
        uint8_t  rate_enum;
        uint32_t hz;
    } k_vsnd_rates[] = {
        { VSND_PCM_RATE_44100,   44100u },
        { VSND_PCM_RATE_48000,   48000u },
        { VSND_PCM_RATE_96000,   96000u },
        { VSND_PCM_RATE_88200,   88200u },
        { VSND_PCM_RATE_192000, 192000u },
        { VSND_PCM_RATE_176400, 176400u },
        { VSND_PCM_RATE_384000, 384000u },
        { VSND_PCM_RATE_64000,   64000u },
        { VSND_PCM_RATE_32000,   32000u },
        { VSND_PCM_RATE_22050,   22050u },
        { VSND_PCM_RATE_16000,   16000u },
        { VSND_PCM_RATE_11025,   11025u },
        { VSND_PCM_RATE_8000,     8000u },
        { VSND_PCM_RATE_5512,     5512u },
    };

    for (uint32_t i = 0u; i < stream_cnt; i++) {
        vsnd_pcm_info_t info;
        vsnd_pcm_info_from_raw(&info, qresp + 4u + (size_t)i * VSND_PCM_INFO_WIRE_BYTES, VSND_PCM_INFO_WIRE_BYTES);
        if ((info.formats & (1ULL << VSND_PCM_FMT_S16)) != 0ULL) {
            bool found_rate = false;
            uint8_t picked_enum = 0u;
            uint32_t picked_hz = 0u;
            for (size_t ri = 0u; ri < sizeof(k_vsnd_rates) / sizeof(k_vsnd_rates[0]); ri++) {
                if ((info.rates & (1ULL << k_vsnd_rates[ri].rate_enum)) != 0ULL) {
                    picked_enum = k_vsnd_rates[ri].rate_enum;
                    picked_hz   = k_vsnd_rates[ri].hz;
                    found_rate  = true;
                    break;
                }
            }
            if (found_rate) {
                if (info.direction == 0u && !s_vsnd.has_out) {
                    s_vsnd.has_out = true;
                    s_vsnd.out_stream_id = i;
                    s_vsnd.out_rate_enum = picked_enum;
                    s_vsnd.out_rate_hz   = picked_hz;
                } else if (info.direction == 1u && !s_vsnd.has_in && s_vsnd.rxq.ring_mem) {
                    s_vsnd.has_in = true;
                    s_vsnd.in_stream_id = i;
                    s_vsnd.in_rate_enum = picked_enum;
                    s_vsnd.in_rate_hz   = picked_hz;
                }
            }
        }
        vsnd_pcm_info_free(&info);
    }
    kfree(qresp);

    if (!s_vsnd.has_out) {
        s_vsnd.common->device_status = 0u;
        memset(&s_vsnd, 0, sizeof(s_vsnd));
        return NULL;
    }

    if (s_vsnd.has_in) {
        s_vsnd.in_ring  = (int16_t *)memory_pages_alloc_contiguous(VSND_RING_FRAMES * 4u, 4096u);
        s_vsnd.rx_hdrs  = (vsnd_pcm_xfer_t *)memory_page_alloc();
        s_vsnd.rx_stats = s_vsnd.rx_hdrs ? (vsnd_pcm_status_t *)((uint8_t *)s_vsnd.rx_hdrs + 1024u) : NULL;
        if (!s_vsnd.in_ring || !s_vsnd.rx_hdrs) {
            vsnd_free_pages(s_vsnd.in_ring, VSND_RING_FRAMES * 4u);
            if (s_vsnd.rx_hdrs) memory_page_free(s_vsnd.rx_hdrs);
            s_vsnd.in_ring = NULL;
            s_vsnd.rx_hdrs = NULL;
            s_vsnd.has_in = false;
        }
    }

    s_vsnd_ops.sample_rate = s_vsnd.out_rate_hz;
    s_vsnd_ops.capture_rate = s_vsnd.has_in ? s_vsnd.in_rate_hz : 44100u;
    s_vsnd_ops.supports_capture = s_vsnd.has_in;
    s_vsnd.initialized = true;

    if (found->irq > 0u && found->irq < 16u) {
        irq_register_handler(found->irq, vsnd_irq_handler, NULL, 0u);
        irq_enable(found->irq);
    }

    serial_printf("[audio] VirtIO-Sound initialized (%04x:%04x, IRQ=%u, out_id=%u@%uHz, capture=%d).\n",
                  found->vendor_id, found->device_id, found->irq, s_vsnd.out_stream_id,
                  s_vsnd.out_rate_hz, s_vsnd.has_in ? 1 : 0);
    return &s_vsnd_ops;
}
