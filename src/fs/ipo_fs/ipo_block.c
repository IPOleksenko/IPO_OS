#include <file_system/ipo_fs.h>
#include <storage/storage_pool.h>
#include <arch/cpu_regs.h>
#include <kernel/process.h>
#include <kernel/smp.h>
#include <memory/kmalloc.h>
#include <memory/memory_map.h>
#include <system/timer.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint64_t abs_lba;
    uint8_t  valid;
} ipo_blk_tag_t;

static spinlock_t      s_blk_cache_lock = {0};
static ipo_blk_tag_t  *s_blk_tags = NULL;
static uint8_t        *s_blk_data = NULL;
static size_t          s_blk_cache_cap = 0u;
static uint32_t        s_blk_gen  = 1u;
static volatile uint32_t s_fs_ext_gen = 1u;
static bool            s_blk_alloc_backoff = false;
static uint32_t        s_blk_alloc_fail_ms = 0u;
static uint64_t        s_alloc_hint_bitmap_blk = 0u;

static volatile int    s_ext_poll_busy = 0;
static bool            s_ext_seeded = false;
static uint64_t        s_ext_seed_bmap_cur = 0ULL;
static uint64_t        s_ext_bmap_frontier = 0ULL;
static uint64_t        s_ext_scan_bmap_cur = 0ULL;
static uint64_t        s_ext_scan_inobmap_cur = 0ULL;
static uint64_t        s_ext_scan_ino_cur  = 0ULL;
static size_t          s_ext_scan_tag_cur  = 0u;
static uint32_t        s_ext_scan_stage    = 0u;
static uint64_t        s_ext_trigger_lba   = 0ULL;
static uint32_t        s_ext_last_bg_ms    = 0u;
static uint32_t        s_ext_last_sync_ms  = 0u;
static bool            s_ext_last_bg_valid = false;
static bool            s_ext_last_sync_valid = false;
static uint8_t        *s_ext_batch = NULL;
static size_t          s_ext_batch_blocks = 0u;

static size_t ipo_blk_cache_target_slots(void) {
    uint64_t ram = memory_map_get_total_ram();
    uint64_t budget = ram / 16ULL;
    uint64_t slots64 = budget / (uint64_t)IPO_FS_BLOCK_SIZE;
    if (slots64 < 256ULL) slots64 = 256ULL;
    size_t max_slots = SIZE_MAX / (2u * (size_t)IPO_FS_BLOCK_SIZE);
    if (slots64 > (uint64_t)max_slots) slots64 = (uint64_t)max_slots;
    size_t p = 1u;
    while (p <= (size_t)slots64 / 2u) {
        p *= 2u;
    }
    if (p < 256u) p = 256u;
    return p;
}

static bool ipo_blk_cache_ensure_locked(size_t min_slots) {
    size_t base_slots = ipo_blk_cache_target_slots();
    if (min_slots < base_slots) min_slots = base_slots;
    if (s_blk_tags && s_blk_data && s_blk_cache_cap >= min_slots) return true;
    if (s_blk_alloc_backoff) {
        uint32_t now = (uint32_t)timer_millis();
        if ((uint32_t)(now - s_blk_alloc_fail_ms) < 5000u) {
            return (s_blk_tags && s_blk_data);
        }
        s_blk_alloc_backoff = false;
    }

    size_t new_cap = (s_blk_cache_cap == 0u) ? base_slots : s_blk_cache_cap;
    size_t max_cap = SIZE_MAX / (2u * (size_t)IPO_FS_BLOCK_SIZE);
    while (new_cap < min_slots) {
        if (new_cap > max_cap / 2u) {
            new_cap = min_slots;
            break;
        }
        new_cap *= 2u;
    }
    /* Make sure new_cap is a power of 2 and fits in SIZE_MAX */
    size_t pow2 = 1u;
    while (pow2 <= max_cap / 2u && pow2 < new_cap) {
        pow2 *= 2u;
    }
    if (pow2 <= s_blk_cache_cap && s_blk_tags && s_blk_data) {
        return true;
    }
    new_cap = pow2;

    size_t tag_bytes = 0u, data_bytes = 0u;
    if (!ipo_size_mul_ok(new_cap, sizeof(ipo_blk_tag_t), &tag_bytes) ||
        !ipo_size_mul_ok(new_cap, (size_t)IPO_FS_BLOCK_SIZE, &data_bytes)) {
        return (s_blk_tags && s_blk_data);
    }

    ipo_blk_tag_t *tags = (ipo_blk_tag_t *)kmalloc(tag_bytes);
    if (!tags) {
        s_blk_alloc_backoff = true;
        s_blk_alloc_fail_ms = (uint32_t)timer_millis();
        return (s_blk_tags && s_blk_data);
    }
    uint8_t *data = (uint8_t *)kmalloc(data_bytes);
    if (!data) {
        kfree(tags);
        s_blk_alloc_backoff = true;
        s_blk_alloc_fail_ms = (uint32_t)timer_millis();
        return (s_blk_tags && s_blk_data);
    }

    memset(tags, 0, tag_bytes);
    /* Preserve existing valid cache entries by rehashing into the larger table */
    if (s_blk_tags && s_blk_data && s_blk_cache_cap > 0u) {
        for (size_t i = 0u; i < s_blk_cache_cap; i++) {
            if (!s_blk_tags[i].valid) continue;
            uint64_t lba = s_blk_tags[i].abs_lba;
            size_t nidx = (size_t)(lba & (uint64_t)(new_cap - 1u));
            tags[nidx].abs_lba = lba;
            tags[nidx].valid = 1u;
            memcpy(data + nidx * (size_t)IPO_FS_BLOCK_SIZE,
                   s_blk_data + i * (size_t)IPO_FS_BLOCK_SIZE,
                   IPO_FS_BLOCK_SIZE);
        }
        kfree(s_blk_tags);
        kfree(s_blk_data);
    }
    s_blk_tags = tags;
    s_blk_data = data;
    s_blk_cache_cap = new_cap;
    return true;
}

static uint8_t *ext_get_batch_buf(uint64_t want_blocks, uint64_t *out_blocks) {
    uint64_t cap = (want_blocks > 64ULL) ? 64ULL : want_blocks;
    if (cap == 0ULL) cap = 1ULL;
    if (s_ext_batch && s_ext_batch_blocks >= (size_t)cap) {
        *out_blocks = (uint64_t)s_ext_batch_blocks;
        return s_ext_batch;
    }
    if (cap <= (uint64_t)(SIZE_MAX / IPO_FS_BLOCK_SIZE)) {
        uint8_t *nb = (uint8_t *)krealloc(s_ext_batch, (size_t)cap * (size_t)IPO_FS_BLOCK_SIZE);
        if (nb) {
            s_ext_batch = nb;
            s_ext_batch_blocks = (size_t)cap;
            *out_blocks = cap;
            return s_ext_batch;
        }
    }
    if (s_ext_batch && s_ext_batch_blocks > 0u) {
        *out_blocks = (uint64_t)s_ext_batch_blocks;
        return s_ext_batch;
    }
    *out_blocks = 0ULL;
    return NULL;
}

void ipo_fs_block_cache_invalidate(void) {
    spin_lock_nopreempt(&s_blk_cache_lock);
    s_blk_gen++;
    s_alloc_hint_bitmap_blk = 0u;
    if (s_blk_tags && s_blk_cache_cap > 0u) {
        memset(s_blk_tags, 0, s_blk_cache_cap * sizeof(ipo_blk_tag_t));
    }
    s_ext_seeded = false;
    s_ext_seed_bmap_cur = 0ULL;
    s_ext_bmap_frontier = 0ULL;
    s_ext_scan_bmap_cur = 0ULL;
    s_ext_scan_inobmap_cur = 0ULL;
    s_ext_scan_ino_cur = 0ULL;
    spin_unlock_nopreempt(&s_blk_cache_lock);
}

uint32_t ipo_fs_get_generation(void) {
    return __atomic_load_n(&s_fs_ext_gen, __ATOMIC_ACQUIRE);
}

static uint64_t ext_fnv1a(uint64_t h, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0u; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t ext_bmap_blocks(const struct ipo_superblock *lsb) {
    if (!lsb || lsb->fs_size_blocks <= lsb->data_blocks_start) return 0ULL;
    uint64_t total = lsb->fs_size_blocks - lsb->data_blocks_start;
    uint64_t bits_per_blk = (uint64_t)IPO_FS_BLOCK_SIZE * 8ULL;
    return ((total - 1ULL) / bits_per_blk) + 1ULL;
}

static uint64_t ext_inobmap_blocks(const struct ipo_superblock *lsb) {
    if (!lsb) return 0ULL;
    uint64_t ic = lsb->primary_inodes ? (uint64_t)lsb->primary_inodes : lsb->inode_count;
    if (ic == 0ULL) return 0ULL;
    uint64_t bits_per_blk = (uint64_t)IPO_FS_BLOCK_SIZE * 8ULL;
    return ((ic - 1ULL) / bits_per_blk) + 1ULL;
}

static uint64_t ext_inotbl_blocks(const struct ipo_superblock *lsb) {
    if (!lsb) return 0ULL;
    uint64_t ic = lsb->primary_inodes ? (uint64_t)lsb->primary_inodes : lsb->inode_count;
    if (ic == 0ULL) return 0ULL;
    return ((ic - 1ULL) / 4ULL) + 1ULL;
}

static bool ext_abs_lba_diverged(uint64_t abs_lba) {
    uint8_t cache_blk[IPO_FS_BLOCK_SIZE];
    uint8_t raw_blk[IPO_FS_BLOCK_SIZE];
    bool hit = false;
    uint32_t gen_before = 0u;
    spin_lock_nopreempt(&s_blk_cache_lock);
    gen_before = s_blk_gen;
    if (s_blk_tags && s_blk_data && s_blk_cache_cap > 0u) {
        size_t idx = (size_t)(abs_lba & (uint64_t)(s_blk_cache_cap - 1u));
        if (s_blk_tags[idx].valid && s_blk_tags[idx].abs_lba == abs_lba) {
            memcpy(cache_blk, s_blk_data + idx * (size_t)IPO_FS_BLOCK_SIZE, IPO_FS_BLOCK_SIZE);
            hit = true;
        }
    }
    spin_unlock_nopreempt(&s_blk_cache_lock);
    if (!hit) return false;
    if (!storage_pool_read(abs_lba, 1ULL, raw_blk)) return false;
    spin_lock_nopreempt(&s_blk_cache_lock);
    bool stale = (s_blk_gen != gen_before);
    spin_unlock_nopreempt(&s_blk_cache_lock);
    if (stale) return false;
    return (memcmp(raw_blk, cache_blk, IPO_FS_BLOCK_SIZE) != 0);
}

static uint64_t ext_range_diverged(uint64_t base_lba, uint64_t fs_blk_start, uint64_t count) {
    uint64_t batch_cap = 0ULL;
    uint8_t stack_blk[IPO_FS_BLOCK_SIZE];
    uint8_t *batch_buf = ext_get_batch_buf(count, &batch_cap);
    if (!batch_buf) {
        batch_buf = stack_blk;
        batch_cap = 1ULL;
    }

    uint64_t off = 0ULL;
    while (off < count) {
        uint64_t batch = count - off;
        if (batch > batch_cap) batch = batch_cap;
        if (fs_blk_start > UINT64_MAX - off || base_lba > UINT64_MAX - (fs_blk_start + off)) {
            return (uint64_t)-1;
        }
        uint64_t abs_start = base_lba + fs_blk_start + off;
        uint32_t gen_before = 0u;
        spin_lock_nopreempt(&s_blk_cache_lock);
        gen_before = s_blk_gen;
        spin_unlock_nopreempt(&s_blk_cache_lock);
        if (!storage_pool_read(abs_start, batch, batch_buf)) return (uint64_t)-1;
        uint64_t mismatch = (uint64_t)-1;
        spin_lock_nopreempt(&s_blk_cache_lock);
        if (s_blk_gen == gen_before && s_blk_tags && s_blk_data && s_blk_cache_cap > 0u) {
            for (uint64_t i = 0ULL; i < batch; i++) {
                uint64_t lba = abs_start + i;
                size_t idx = (size_t)(lba & (uint64_t)(s_blk_cache_cap - 1u));
                if (s_blk_tags[idx].valid && s_blk_tags[idx].abs_lba == lba) {
                    if (memcmp(batch_buf + (size_t)i * IPO_FS_BLOCK_SIZE,
                               s_blk_data + idx * (size_t)IPO_FS_BLOCK_SIZE,
                               IPO_FS_BLOCK_SIZE) != 0) {
                        mismatch = lba;
                        break;
                    }
                }
            }
        }
        spin_unlock_nopreempt(&s_blk_cache_lock);
        if (mismatch != (uint64_t)-1) return mismatch;
        off += batch;
    }
    return (uint64_t)-1;
}

static uint64_t ext_sample_raw_digest(uint64_t base, const struct ipo_superblock *lsb, uint64_t trigger_lba) {
    uint64_t h = 14695981039346656037ULL;
    uint8_t raw_blk[IPO_FS_BLOCK_SIZE];
    if (storage_pool_read(base, 1ULL, raw_blk)) {
        h = ext_fnv1a(h, raw_blk, sizeof(*lsb));
    }
    uint64_t batch_cap = 0ULL;
    uint8_t *batch_buf = ext_get_batch_buf(32ULL, &batch_cap);
    if (!batch_buf) {
        batch_buf = raw_blk;
        batch_cap = 1ULL;
    }

    uint64_t ib = ext_inobmap_blocks(lsb);
    uint64_t ib_off = 0ULL;
    while (ib_off < ib) {
        uint64_t take = ib - ib_off;
        if (take > batch_cap) take = batch_cap;
        if (storage_pool_read(base + lsb->inode_bitmap_start + ib_off, take, batch_buf)) {
            h = ext_fnv1a(h, batch_buf, (size_t)take * IPO_FS_BLOCK_SIZE);
        }
        ib_off += take;
    }
    uint64_t bb = ext_bmap_blocks(lsb);
    if (bb > 0ULL) {
        spin_lock_nopreempt(&s_blk_cache_lock);
        uint64_t f = (s_ext_bmap_frontier < bb) ? s_ext_bmap_frontier : 0ULL;
        spin_unlock_nopreempt(&s_blk_cache_lock);
        uint64_t bb_lim = (bb - f > 32ULL) ? 32ULL : (bb - f);
        uint64_t off = 0ULL;
        while (off < bb_lim) {
            uint64_t take = bb_lim - off;
            if (take > batch_cap) take = batch_cap;
            if (storage_pool_read(base + lsb->block_bitmap_start + f + off, take, batch_buf)) {
                h = ext_fnv1a(h, batch_buf, (size_t)take * IPO_FS_BLOCK_SIZE);
            }
            off += take;
        }
    }
    if (trigger_lba != 0ULL && storage_pool_read(trigger_lba, 1ULL, raw_blk)) {
        h = ext_fnv1a(h, raw_blk, IPO_FS_BLOCK_SIZE);
    }
    return h;
}

static void ext_commit_sync(uint64_t found_lba, uint64_t snap_base, const struct ipo_superblock *snap_sb, bool blocking) {
    s_ext_trigger_lba = found_lba;
    /* Confirm host write is settled using inline back-to-back reads (zero timer sleep) */
    uint64_t d_prev = ext_sample_raw_digest(snap_base, snap_sb, found_lba);
    for (uint32_t tries = 0u; tries < 4u; tries++) {
        uint64_t d_cur = ext_sample_raw_digest(snap_base, snap_sb, found_lba);
        if (d_cur == d_prev) break;
        d_prev = d_cur;
    }

    if (blocking) {
        ipo_fs_lock();
    } else if (!ipo_fs_try_lock()) {
        s_ext_trigger_lba = 0ULL;
        return;
    }

    if (fs_mounted && ipo_fs_mount(fs_start_lba)) {
        uint32_t ng = __atomic_add_fetch(&s_fs_ext_gen, 1u, __ATOMIC_RELEASE);
        serial_printf("[ipo_fs] External disk change synced immediately (gen=%u, lba=%llu).\n",
                      (unsigned)ng, (unsigned long long)found_lba);
    }
    s_ext_trigger_lba = 0ULL;
    ipo_fs_unlock();
}

static void ext_seed_step_locked(uint64_t bb, uint64_t ib, uint64_t it) {
    uint8_t stack_blk[IPO_FS_BLOCK_SIZE];
    uint64_t batch_cap = 0ULL;
    uint8_t *batch_buf = ext_get_batch_buf(64ULL, &batch_cap);
    if (!batch_buf) {
        batch_buf = stack_blk;
        batch_cap = 1ULL;
    }

    if (s_ext_seed_bmap_cur == 0ULL) {
        (void)block_read(0ULL, stack_blk);
        uint64_t off = 0ULL;
        while (off < ib) {
            uint64_t take = ib - off;
            if (take > batch_cap) take = batch_cap;
            (void)block_read_multi(sb.inode_bitmap_start + off, take, batch_buf);
            off += take;
        }
        uint64_t it_seed = (it > 64ULL) ? 64ULL : it;
        off = 0ULL;
        while (off < it_seed) {
            uint64_t take = it_seed - off;
            if (take > batch_cap) take = batch_cap;
            (void)block_read_multi(sb.inode_table_start + off, take, batch_buf);
            off += take;
        }
    }
    if (s_ext_seed_bmap_cur < bb) {
        uint64_t batch = bb - s_ext_seed_bmap_cur;
        if (batch > batch_cap) batch = batch_cap;
        if (block_read_multi(sb.block_bitmap_start + s_ext_seed_bmap_cur, batch, batch_buf)) {
            bool found_free = false;
            for (uint64_t s = 0ULL; s < batch; s++) {
                const uint8_t *sec = batch_buf + (size_t)s * IPO_FS_BLOCK_SIZE;
                for (size_t b = 0u; b < IPO_FS_BLOCK_SIZE; b++) {
                    if (sec[b] != 0xFFu) {
                        spin_lock_nopreempt(&s_blk_cache_lock);
                        s_ext_bmap_frontier = s_ext_seed_bmap_cur + s;
                        spin_unlock_nopreempt(&s_blk_cache_lock);
                        found_free = true;
                        break;
                    }
                }
                if (found_free) break;
            }
            s_ext_seed_bmap_cur += batch;
            if (found_free || s_ext_seed_bmap_cur >= bb) {
                spin_lock_nopreempt(&s_blk_cache_lock);
                uint64_t f = s_ext_bmap_frontier;
                spin_unlock_nopreempt(&s_blk_cache_lock);
                uint64_t f_cnt = (bb > f) ? ((bb - f > 32ULL) ? 32ULL : (bb - f)) : 0ULL;
                uint64_t off = 0ULL;
                while (off < f_cnt) {
                    uint64_t take = f_cnt - off;
                    if (take > batch_cap) take = batch_cap;
                    (void)block_read_multi(sb.block_bitmap_start + f + off, take, batch_buf);
                    off += take;
                }
                spin_lock_nopreempt(&s_blk_cache_lock);
                s_ext_seeded = true;
                s_ext_scan_bmap_cur = 0ULL;
                s_ext_scan_inobmap_cur = 0ULL;
                s_ext_scan_ino_cur = 0ULL;
                spin_unlock_nopreempt(&s_blk_cache_lock);
            }
        } else {
            spin_lock_nopreempt(&s_blk_cache_lock);
            s_ext_seeded = true;
            spin_unlock_nopreempt(&s_blk_cache_lock);
        }
    } else {
        spin_lock_nopreempt(&s_blk_cache_lock);
        s_ext_seeded = true;
        spin_unlock_nopreempt(&s_blk_cache_lock);
    }
}

static void ipo_fs_wait_host_write_idle(void) {
    ipo_fs_lock();
    bool mounted = fs_mounted;
    uint32_t bsz = sb.block_size;
    uint64_t base = fs_start_lba;
    ipo_fs_unlock();
    if (!mounted || bsz != IPO_FS_BLOCK_SIZE) return;

    uint8_t sb_blk[IPO_FS_BLOCK_SIZE];
    if (!storage_pool_read(base, 1ULL, sb_blk)) return;
    struct ipo_superblock raw_sb;
    memcpy(&raw_sb, sb_blk, sizeof(raw_sb));
    if ((raw_sb.reserved & IPO_FS_SB_HOST_BUSY) == 0u) return;

    uint32_t last_seq = raw_sb.reserved & IPO_FS_SB_HOST_SEQ_MASK;
    uint32_t t_start = (uint32_t)timer_millis();
    uint32_t t_last_prog = t_start;
    for (;;) {
        if (!arch_irq_is_enabled()) break;
        uint32_t now = (uint32_t)timer_millis();
        /* Wait briefly while host batch-writer is making progress, with strict timeout */
        if ((uint32_t)(now - t_last_prog) >= 600u || (uint32_t)(now - t_start) >= 3500u) break;
        if (process_get_current_thread() != NULL) {
            process_yield_kernel();
        } else {
            arch_cpu_pause();
        }
        if (!storage_pool_read(base, 1ULL, sb_blk)) break;
        memcpy(&raw_sb, sb_blk, sizeof(raw_sb));
        if ((raw_sb.reserved & IPO_FS_SB_HOST_BUSY) == 0u) break;
        uint32_t cur_seq = raw_sb.reserved & IPO_FS_SB_HOST_SEQ_MASK;
        if (cur_seq != last_seq) {
            last_seq = cur_seq;
            t_last_prog = (uint32_t)timer_millis();
        }
    }
}

static void ipo_fs_sync_impl(bool full_sync, bool bypass_ms_throttle) {
    if (!full_sync && smp_get_current_cpu_id() != 0u) return;
    if (__atomic_exchange_n(&s_ext_poll_busy, 1, __ATOMIC_ACQUIRE) != 0) return;

    static uint32_t s_busy_seq = 0u;
    static uint32_t s_busy_since_ms = 0u;
    static bool s_busy_active = false;
    uint32_t now = (uint32_t)timer_millis();

    spin_lock_nopreempt(&s_blk_cache_lock);
    bool seeded = s_ext_seeded;
    uint64_t frontier = s_ext_bmap_frontier;
    size_t cache_cap = s_blk_cache_cap;
    spin_unlock_nopreempt(&s_blk_cache_lock);

    if (seeded) {
        if (full_sync) {
            /* Coalesce burst stat/open calls occurring within the exact same millisecond */
            if (!bypass_ms_throttle && s_ext_last_sync_valid && now == s_ext_last_sync_ms) {
                __atomic_store_n(&s_ext_poll_busy, 0, __ATOMIC_RELEASE);
                return;
            }
        } else {
            if (s_ext_last_bg_valid && (uint32_t)(now - s_ext_last_bg_ms) < 2u) {
                __atomic_store_n(&s_ext_poll_busy, 0, __ATOMIC_RELEASE);
                return;
            }
            s_ext_last_bg_ms = now;
            s_ext_last_bg_valid = true;
        }
    }

    if (full_sync) {
        ipo_fs_lock();
    } else if (!ipo_fs_try_lock()) {
        __atomic_store_n(&s_ext_poll_busy, 0, __ATOMIC_RELEASE);
        return;
    }

    bool mounted = fs_mounted;
    struct ipo_superblock lsb = sb;
    uint64_t base = fs_start_lba;
    if (!mounted || lsb.block_size != IPO_FS_BLOCK_SIZE) {
        ipo_fs_unlock();
        spin_lock_nopreempt(&s_blk_cache_lock);
        s_ext_seeded = false;
        s_ext_seed_bmap_cur = 0ULL;
        s_ext_bmap_frontier = 0ULL;
        spin_unlock_nopreempt(&s_blk_cache_lock);
        s_busy_seq = 0u;
        s_busy_since_ms = 0u;
        s_busy_active = false;
        __atomic_store_n(&s_ext_poll_busy, 0, __ATOMIC_RELEASE);
        return;
    }

    uint64_t bb = ext_bmap_blocks(&lsb);
    uint64_t ib = ext_inobmap_blocks(&lsb);
    uint64_t it = ext_inotbl_blocks(&lsb);

    if (!seeded && !full_sync) {
        ext_seed_step_locked(bb, ib, it);
        ipo_fs_unlock();
        __atomic_store_n(&s_ext_poll_busy, 0, __ATOMIC_RELEASE);
        return;
    }
    ipo_fs_unlock();

    uint8_t raw_blk[IPO_FS_BLOCK_SIZE];
    /* While host tool holds active write fence on superblock, defer background remounts unless stalled */
    if (!full_sync && storage_pool_read(base, 1ULL, raw_blk)) {
        struct ipo_superblock raw_sb;
        memcpy(&raw_sb, raw_blk, sizeof(raw_sb));
        if ((raw_sb.reserved & IPO_FS_SB_HOST_BUSY) != 0u) {
            uint32_t cur_seq = raw_sb.reserved & IPO_FS_SB_HOST_SEQ_MASK;
            if (!s_busy_active || cur_seq != s_busy_seq) {
                s_busy_seq = cur_seq;
                s_busy_since_ms = now;
                s_busy_active = true;
            }
            if ((uint32_t)(now - s_busy_since_ms) < 800u) {
                __atomic_store_n(&s_ext_poll_busy, 0, __ATOMIC_RELEASE);
                return;
            }
        } else {
            s_busy_seq = 0u;
            s_busy_since_ms = 0u;
            s_busy_active = false;
        }
    }

    uint64_t found_lba = (uint64_t)-1;
    uint32_t stage = full_sync ? 0u : (s_ext_scan_stage++ % 5u);

    /* Stage 0 (or full_sync): Superblock + inode bitmap (full on sync, rolling slice on bg) */
    if (full_sync || stage == 0u) {
        if (storage_pool_read(base, 1ULL, raw_blk)) {
            if (memcmp(&lsb, raw_blk, sizeof(lsb)) != 0) {
                found_lba = base;
            }
        }
        if (found_lba == (uint64_t)-1 && ib > 0ULL) {
            if (full_sync) {
                found_lba = ext_range_diverged(base, lsb.inode_bitmap_start, ib);
            } else {
                if (s_ext_scan_inobmap_cur >= ib) s_ext_scan_inobmap_cur = 0ULL;
                uint64_t cnt = ib - s_ext_scan_inobmap_cur;
                if (cnt > 16ULL) cnt = 16ULL;
                found_lba = ext_range_diverged(base, lsb.inode_bitmap_start + s_ext_scan_inobmap_cur, cnt);
                s_ext_scan_inobmap_cur += cnt;
            }
        }
    }

    /* Stage 1 (or full_sync): Active free-block frontier */
    if (found_lba == (uint64_t)-1 && (full_sync || stage == 1u) && bb > 0ULL) {
        if (frontier < bb) {
            uint64_t f_cnt = bb - frontier;
            if (f_cnt > 32ULL) f_cnt = 32ULL;
            found_lba = ext_range_diverged(base, lsb.block_bitmap_start + frontier, f_cnt);
        }
    }

    /* Stage 2: Rolling slice of whole block bitmap */
    if (found_lba == (uint64_t)-1 && !full_sync && stage == 2u && bb > 0ULL) {
        if (s_ext_scan_bmap_cur >= bb) s_ext_scan_bmap_cur = 0ULL;
        uint64_t cnt = bb - s_ext_scan_bmap_cur;
        if (cnt > 16ULL) cnt = 16ULL;
        found_lba = ext_range_diverged(base, lsb.block_bitmap_start + s_ext_scan_bmap_cur, cnt);
        s_ext_scan_bmap_cur += cnt;
    }

    /* Stage 3: Rolling slice of inode table */
    if (found_lba == (uint64_t)-1 && !full_sync && stage == 3u && it > 0ULL) {
        if (s_ext_scan_ino_cur >= it) s_ext_scan_ino_cur = 0ULL;
        uint64_t cnt = it - s_ext_scan_ino_cur;
        if (cnt > 16ULL) cnt = 16ULL;
        found_lba = ext_range_diverged(base, lsb.inode_table_start + s_ext_scan_ino_cur, cnt);
        s_ext_scan_ino_cur += cnt;
    }

    /* Stage 4: Rolling probe of cached directory/file blocks */
    if (found_lba == (uint64_t)-1 && !full_sync && stage == 4u && cache_cap > 0u) {
        uint64_t probes = 0ULL;
        for (size_t scanned = 0u; scanned < 512u && scanned < cache_cap && probes < 2ULL; scanned++) {
            uint64_t cand_lba = 0ULL;
            bool valid = false;
            spin_lock_nopreempt(&s_blk_cache_lock);
            if (s_blk_tags && s_blk_cache_cap > 0u) {
                if (s_ext_scan_tag_cur >= s_blk_cache_cap) s_ext_scan_tag_cur = 0u;
                if (s_blk_tags[s_ext_scan_tag_cur].valid) {
                    cand_lba = s_blk_tags[s_ext_scan_tag_cur].abs_lba;
                    valid = true;
                }
                s_ext_scan_tag_cur++;
            } else {
                spin_unlock_nopreempt(&s_blk_cache_lock);
                break;
            }
            spin_unlock_nopreempt(&s_blk_cache_lock);
            if (valid && cand_lba >= base) {
                probes++;
                if (ext_abs_lba_diverged(cand_lba)) {
                    found_lba = cand_lba;
                    break;
                }
            }
        }
    }

    if (found_lba != (uint64_t)-1) {
        ext_commit_sync(found_lba, base, &lsb, full_sync);
        s_ext_last_sync_valid = false;
    } else if (full_sync) {
        s_ext_last_sync_ms = (uint32_t)timer_millis();
        s_ext_last_sync_valid = true;
    }

    __atomic_store_n(&s_ext_poll_busy, 0, __ATOMIC_RELEASE);
}

void ipo_fs_poll_external_changes(void) {
    ipo_fs_sync_impl(false, false);
}

void ipo_fs_sync_now(void) {
    ipo_fs_wait_host_write_idle();
    ipo_fs_sync_impl(true, false);
}

void ipo_fs_sync_for_write(void) {
    ipo_fs_wait_host_write_idle();
    ipo_fs_sync_impl(true, true);
}

static bool ipo_blk_cache_lookup(uint64_t abs_lba, void *dst, uint32_t *out_gen) {
    bool hit = false;
    spin_lock_nopreempt(&s_blk_cache_lock);
    if (out_gen) *out_gen = s_blk_gen;
    if (s_blk_tags && s_blk_data && s_blk_cache_cap > 0u) {
        size_t idx = (size_t)(abs_lba & (uint64_t)(s_blk_cache_cap - 1u));
        if (s_blk_tags[idx].valid && s_blk_tags[idx].abs_lba == abs_lba) {
            memcpy(dst, s_blk_data + idx * (size_t)IPO_FS_BLOCK_SIZE, IPO_FS_BLOCK_SIZE);
            hit = true;
        }
    }
    spin_unlock_nopreempt(&s_blk_cache_lock);
    return hit;
}

static void ipo_blk_cache_store_range(uint64_t abs_lba, uint64_t count, const void *src, uint32_t expected_gen) {
    if (!src || count == 0ULL) return;
    const uint8_t *bytes = (const uint8_t *)src;
    spin_lock_nopreempt(&s_blk_cache_lock);
    size_t target = ipo_blk_cache_target_slots();
    size_t ensure_slots = (count > (uint64_t)target) ? target : (size_t)count;
    if (s_blk_gen == expected_gen && ipo_blk_cache_ensure_locked(ensure_slots) && s_blk_cache_cap > 0u) {
        uint64_t start_i = (count > (uint64_t)s_blk_cache_cap) ? (count - (uint64_t)s_blk_cache_cap) : 0ULL;
        for (uint64_t i = start_i; i < count; i++) {
            uint64_t lba = abs_lba + i;
            size_t idx = (size_t)(lba & (uint64_t)(s_blk_cache_cap - 1u));
            s_blk_tags[idx].abs_lba = lba;
            s_blk_tags[idx].valid = 1u;
            memcpy(s_blk_data + idx * (size_t)IPO_FS_BLOCK_SIZE,
                   bytes + (size_t)i * (size_t)IPO_FS_BLOCK_SIZE,
                   IPO_FS_BLOCK_SIZE);
        }
    }
    spin_unlock_nopreempt(&s_blk_cache_lock);
}

static uint32_t ipo_blk_cache_invalidate_range(uint64_t abs_lba, uint64_t count) {
    spin_lock_nopreempt(&s_blk_cache_lock);
    uint32_t gen = ++s_blk_gen;
    if (s_blk_tags && s_blk_cache_cap > 0u) {
        if (count >= (uint64_t)s_blk_cache_cap) {
            memset(s_blk_tags, 0, s_blk_cache_cap * sizeof(ipo_blk_tag_t));
        } else {
            for (uint64_t i = 0ULL; i < count; i++) {
                uint64_t lba = abs_lba + i;
                size_t idx = (size_t)(lba & (uint64_t)(s_blk_cache_cap - 1u));
                if (s_blk_tags[idx].valid && s_blk_tags[idx].abs_lba == lba) {
                    s_blk_tags[idx].valid = 0u;
                }
            }
        }
    }
    spin_unlock_nopreempt(&s_blk_cache_lock);
    return gen;
}

/* Read block indexed relative to fs_start_lba */
bool block_read(uint64_t fs_block_index, void *buffer) {
    if (!buffer) return false;
    ipo_fs_lock();
    bool mounted = fs_mounted;
    uint64_t base = fs_start_lba;
    uint64_t size_blks = sb.fs_size_blocks;
    ipo_fs_unlock();

    if (mounted && fs_block_index >= size_blks) {
        return false;
    }
    if (fs_block_index > UINT64_MAX - base) return false;
    uint64_t abs_lba = base + fs_block_index;
    uint32_t gen = 0u;
    if (mounted && ipo_blk_cache_lookup(abs_lba, buffer, &gen)) {
        return true;
    }
    if (!storage_pool_read(abs_lba, 1ULL, buffer)) {
        return false;
    }
    if (mounted) {
        ipo_blk_cache_store_range(abs_lba, 1ULL, buffer, gen);
    }
    return true;
}

bool block_read_multi(uint64_t fs_block_index, uint64_t count, void *buffer) {
    if (count == 0ULL) return true;
    if (!buffer) return false;
    ipo_fs_lock();
    bool mounted = fs_mounted;
    uint64_t base = fs_start_lba;
    uint64_t size_blks = sb.fs_size_blocks;
    ipo_fs_unlock();

    if (mounted) {
        if (fs_block_index >= size_blks ||
            count > size_blks - fs_block_index) {
            return false;
        }
    }
    if (fs_block_index > UINT64_MAX - base || count - 1ULL > UINT64_MAX - (base + fs_block_index)) {
        return false;
    }
    uint64_t abs_lba = base + fs_block_index;
    uint32_t gen = 0u;
    if (mounted) {
        bool all_hit = true;
        uint8_t *dst = (uint8_t *)buffer;
        spin_lock_nopreempt(&s_blk_cache_lock);
        gen = s_blk_gen;
        if (s_blk_tags && s_blk_data && s_blk_cache_cap > 0u && count <= (uint64_t)s_blk_cache_cap) {
            for (uint64_t i = 0ULL; i < count; i++) {
                uint64_t lba = abs_lba + i;
                size_t idx = (size_t)(lba & (uint64_t)(s_blk_cache_cap - 1u));
                if (!s_blk_tags[idx].valid || s_blk_tags[idx].abs_lba != lba) {
                    all_hit = false;
                    break;
                }
                memcpy(dst + (size_t)i * (size_t)IPO_FS_BLOCK_SIZE,
                       s_blk_data + idx * (size_t)IPO_FS_BLOCK_SIZE,
                       IPO_FS_BLOCK_SIZE);
            }
        } else {
            all_hit = false;
        }
        spin_unlock_nopreempt(&s_blk_cache_lock);
        if (all_hit) return true;
    }
    if (!storage_pool_read(abs_lba, count, buffer)) {
        return false;
    }
    if (mounted) {
        ipo_blk_cache_store_range(abs_lba, count, buffer, gen);
    }
    return true;
}

bool block_write(uint64_t fs_block_index, const void *buffer) {
    if (!buffer) return false;
    ipo_fs_lock();
    bool mounted = fs_mounted;
    uint64_t base = fs_start_lba;
    uint64_t size_blks = sb.fs_size_blocks;
    ipo_fs_unlock();

    if (mounted && fs_block_index >= size_blks) {
        return false;
    }
    if (fs_block_index > UINT64_MAX - base) return false;
    uint64_t abs_lba = base + fs_block_index;
    uint32_t gen = ipo_blk_cache_invalidate_range(abs_lba, 1ULL);
    if (!storage_pool_write(abs_lba, 1ULL, buffer)) {
        return false;
    }
    if (mounted) {
        ipo_blk_cache_store_range(abs_lba, 1ULL, buffer, gen);
    }
    return true;
}

bool block_write_multi(uint64_t fs_block_index, uint64_t count, const void *buffer) {
    if (count == 0ULL) return true;
    if (!buffer) return false;
    ipo_fs_lock();
    bool mounted = fs_mounted;
    uint64_t base = fs_start_lba;
    uint64_t size_blks = sb.fs_size_blocks;
    ipo_fs_unlock();

    if (mounted) {
        if (fs_block_index >= size_blks ||
            count > size_blks - fs_block_index) {
            return false;
        }
    }
    if (fs_block_index > UINT64_MAX - base || count - 1ULL > UINT64_MAX - (base + fs_block_index)) {
        return false;
    }
    uint64_t abs_lba = base + fs_block_index;
    uint32_t gen = ipo_blk_cache_invalidate_range(abs_lba, count);
    if (!storage_pool_write(abs_lba, count, buffer)) {
        return false;
    }
    if (mounted) {
        ipo_blk_cache_store_range(abs_lba, count, buffer, gen);
    }
    return true;
}

static bool bitmap_set_range(uint64_t bitmap_start, uint64_t start_bit, uint64_t count, bool value, uint8_t *scratch) {
    if (count == 0ULL) return true;
    if (count - 1ULL > UINT64_MAX - start_bit) return false;
    const uint64_t bits_per_blk = (uint64_t)IPO_FS_BLOCK_SIZE * 8ULL;
    uint64_t cur_bit = start_bit;
    uint64_t rem = count;
    while (rem > 0ULL) {
        uint64_t blk_idx = cur_bit / bits_per_blk;
        if (blk_idx > UINT64_MAX - bitmap_start) return false;
        uint64_t in_blk_start = cur_bit % bits_per_blk;
        uint64_t take = bits_per_blk - in_blk_start;
        if (take > rem) take = rem;

        uint64_t lba = bitmap_start + blk_idx;
        if (!block_read(lba, scratch)) return false;
        for (uint64_t i = 0ULL; i < take; i++) {
            uint64_t in_blk = in_blk_start + i;
            uint32_t byte_idx = (uint32_t)(in_blk >> 3);
            uint8_t mask = (uint8_t)(1u << (in_blk & 7ULL));
            if (value) scratch[byte_idx] |= mask;
            else scratch[byte_idx] &= (uint8_t)~mask;
        }
        if (!block_write(lba, scratch)) return false;
        cur_bit += take;
        rem -= take;
    }
    return true;
}

static bool zero_allocated_blocks(uint64_t phys_start, uint32_t count, uint8_t *fallback_blk) {
    uint64_t rem = (uint64_t)count;
    uint64_t cur = phys_start;
    if (count > 1u) {
        uint64_t batch_cap = (rem > 64ULL) ? 64ULL : rem;
        uint8_t *zbuf = NULL;
        while (batch_cap > 1ULL) {
            if (batch_cap <= (uint64_t)(SIZE_MAX / IPO_FS_BLOCK_SIZE)) {
                zbuf = (uint8_t *)kmalloc((size_t)batch_cap * (size_t)IPO_FS_BLOCK_SIZE);
                if (zbuf) break;
            }
            batch_cap /= 2ULL;
        }
        if (zbuf) {
            memset(zbuf, 0, (size_t)batch_cap * (size_t)IPO_FS_BLOCK_SIZE);
            bool ok = true;
            while (rem > 0ULL) {
                uint64_t take = (rem > batch_cap) ? batch_cap : rem;
                if (!block_write_multi(cur, take, zbuf)) {
                    ok = false;
                    break;
                }
                cur += take;
                rem -= take;
            }
            kfree(zbuf);
            return ok;
        }
    }
    memset(fallback_blk, 0, IPO_FS_BLOCK_SIZE);
    while (rem > 0ULL) {
        if (!block_write(cur, fallback_blk)) return false;
        cur++;
        rem--;
    }
    return true;
}

static int64_t allocate_contiguous_blocks_impl(uint32_t count, bool zero_blocks) {
    if (count == 0u || sb.fs_size_blocks <= sb.data_blocks_start) {
        ipo_fs_set_last_error(IPO_FS_ERR_NO_SPACE);
        return -1;
    }
    uint64_t data_blocks_total = sb.fs_size_blocks - sb.data_blocks_start;
    if ((uint64_t)count > data_blocks_total) {
        ipo_fs_set_last_error(IPO_FS_ERR_NO_SPACE);
        return -1;
    }

    const uint64_t bits_per_blk = (uint64_t)IPO_FS_BLOCK_SIZE * 8ULL;
    uint64_t bitmap_blocks = ((data_blocks_total - 1ULL) / bits_per_blk) + 1ULL;
    uint8_t buf[IPO_FS_BLOCK_SIZE];

    uint64_t start_blk = s_alloc_hint_bitmap_blk;
    if (start_blk >= bitmap_blocks) start_blk = 0ULL;

    bool any_io_err = false;
    for (int pass = 0; pass < 2; pass++) {
        uint64_t begin_b = (pass == 0) ? start_blk : 0ULL;
        uint64_t end_b = (pass == 0) ? bitmap_blocks : start_blk;
        if (begin_b >= end_b) continue;

        uint64_t current_streak = 0ULL;
        uint64_t streak_start_bit = 0ULL;

        for (uint64_t b = begin_b; b < end_b; b++) {
            uint64_t lba = sb.block_bitmap_start + b;
            if (!block_read(lba, buf)) {
                any_io_err = true;
                current_streak = 0ULL;
                continue;
            }

            uint32_t *words = (uint32_t *)buf;
            int num_words = IPO_FS_BLOCK_SIZE / (int)sizeof(uint32_t);

            for (int w = 0; w < num_words; w++) {
                uint32_t word = words[w];
                if (word == 0xFFFFFFFFu) {
                    current_streak = 0ULL;
                    continue;
                }
                for (int bit = 0; bit < 32; bit++) {
                    uint64_t bit_idx = (b * bits_per_blk) + ((uint64_t)w * 32ULL) + (uint64_t)bit;
                    if (bit_idx >= data_blocks_total) {
                        break;
                    }
                    if ((word & (1u << bit)) == 0u) {
                        if (current_streak == 0ULL) {
                            streak_start_bit = bit_idx;
                        }
                        current_streak++;
                        if (current_streak == (uint64_t)count) {
                            if (!bitmap_set_range(sb.block_bitmap_start, streak_start_bit, count, true, buf)) {
                                if (!bitmap_set_range(sb.block_bitmap_start, streak_start_bit, count, false, buf)) {
                                    serial_printf("[ipo_fs] WARNING: bitmap rollback failed at bit %llu cnt=%u\n",
                                                  (unsigned long long)streak_start_bit, (unsigned)count);
                                }
                                ipo_fs_set_last_error(IPO_FS_ERR_IO);
                                return -1;
                            }
                            uint64_t phys_start = sb.data_blocks_start + streak_start_bit;
                            if (zero_blocks && !zero_allocated_blocks(phys_start, count, buf)) {
                                if (!bitmap_set_range(sb.block_bitmap_start, streak_start_bit, count, false, buf)) {
                                    serial_printf("[ipo_fs] WARNING: bitmap rollback failed after zero error at bit %llu cnt=%u\n",
                                                  (unsigned long long)streak_start_bit, (unsigned)count);
                                }
                                ipo_fs_set_last_error(IPO_FS_ERR_IO);
                                return -1;
                            }
                            s_alloc_hint_bitmap_blk = (streak_start_bit + (uint64_t)count) / bits_per_blk;
                            if (s_alloc_hint_bitmap_blk >= bitmap_blocks) s_alloc_hint_bitmap_blk = 0ULL;
                            return (int64_t)phys_start;
                        }
                    } else {
                        current_streak = 0ULL;
                    }
                }
            }
        }
    }
    ipo_fs_set_last_error(any_io_err ? IPO_FS_ERR_IO : IPO_FS_ERR_NO_SPACE);
    return -1;
}

int64_t allocate_contiguous_blocks(uint32_t count) {
    return allocate_contiguous_blocks_impl(count, true);
}

int64_t allocate_contiguous_blocks_unzeroed(uint32_t count) {
    return allocate_contiguous_blocks_impl(count, false);
}

int64_t allocate_block(void) {
    return allocate_contiguous_blocks(1u);
}

bool free_block(uint64_t phys_block) {
    if (phys_block < sb.data_blocks_start || phys_block >= sb.fs_size_blocks) {
        return false;
    }
    uint64_t i = phys_block - sb.data_blocks_start;
    uint64_t blk_idx = i / ((uint64_t)IPO_FS_BLOCK_SIZE * 8ULL);
    if (blk_idx < s_alloc_hint_bitmap_blk) {
        s_alloc_hint_bitmap_blk = blk_idx;
    }
    return bitmap_set(sb.block_bitmap_start, i, false);
}

bool free_blocks_range(uint64_t phys_block, uint32_t count) {
    if (count == 0u) return true;
    if (phys_block < sb.data_blocks_start || phys_block >= sb.fs_size_blocks) {
        return false;
    }
    if ((uint64_t)count > sb.fs_size_blocks - phys_block) {
        return false;
    }
    uint64_t start_bit = phys_block - sb.data_blocks_start;
    uint64_t blk_idx = start_bit / ((uint64_t)IPO_FS_BLOCK_SIZE * 8ULL);
    if (blk_idx < s_alloc_hint_bitmap_blk) {
        s_alloc_hint_bitmap_blk = blk_idx;
    }
    return bitmap_clear_range(sb.block_bitmap_start, start_bit, (uint64_t)count);
}
