#include <file_system/ipo_fs.h>
#include <storage/storage_pool.h>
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
static bool            s_blk_alloc_failed = false;
static uint64_t        s_alloc_hint_bitmap_blk = 0u;

static volatile int    s_ext_poll_busy = 0;
static bool            s_ext_seeded = false;
static uint64_t        s_ext_seed_bmap_cur = 0ULL;
static uint64_t        s_ext_bmap_frontier = 0ULL;
static uint64_t        s_ext_scan_bmap_cur = 0ULL;
static uint64_t        s_ext_scan_ino_cur  = 0ULL;
static size_t          s_ext_scan_tag_cur  = 0u;
static uint32_t        s_ext_scan_stage    = 0u;
static uint64_t        s_ext_trigger_lba   = 0ULL;
static uint64_t        s_ext_last_bg_ms    = 0ULL;
static uint64_t        s_ext_last_sync_ms  = 0ULL;
static uint8_t         s_ext_raw_blk[IPO_FS_BLOCK_SIZE];
static uint8_t         s_ext_cache_blk[IPO_FS_BLOCK_SIZE];
static uint8_t         s_ext_batch[64 * IPO_FS_BLOCK_SIZE];

static bool ipo_blk_cache_ensure_locked(size_t min_slots) {
    size_t base_slots = (memory_map_get_total_ram() >= 256ULL * 1024ULL * 1024ULL) ? 32768u : 2048u;
    if (min_slots < base_slots) min_slots = base_slots;
    if (s_blk_tags && s_blk_data && s_blk_cache_cap >= min_slots) return true;
    if (s_blk_alloc_failed && s_blk_tags && s_blk_data) return true;
    size_t new_cap = (s_blk_cache_cap == 0u) ? base_slots : s_blk_cache_cap;
    while (new_cap < min_slots) {
        if (new_cap > SIZE_MAX / (2u * (size_t)IPO_FS_BLOCK_SIZE)) return (s_blk_tags && s_blk_data);
        new_cap *= 2u;
    }
    ipo_blk_tag_t *tags = (ipo_blk_tag_t *)kmalloc(new_cap * sizeof(ipo_blk_tag_t));
    if (!tags) {
        s_blk_alloc_failed = true;
        return (s_blk_tags && s_blk_data);
    }
    uint8_t *data = (uint8_t *)kmalloc(new_cap * (size_t)IPO_FS_BLOCK_SIZE);
    if (!data) {
        kfree(tags);
        s_blk_alloc_failed = true;
        return (s_blk_tags && s_blk_data);
    }
    /* Swap both cache arrays atomically only after both allocations succeed */
    if (s_blk_tags) kfree(s_blk_tags);
    if (s_blk_data) kfree(s_blk_data);
    s_blk_tags = tags;
    s_blk_data = data;
    memset(s_blk_tags, 0, new_cap * sizeof(ipo_blk_tag_t));
    s_blk_cache_cap = new_cap;
    return true;
}

void ipo_fs_block_cache_invalidate(void) {
    spin_lock_nopreempt(&s_blk_cache_lock);
    s_blk_gen++;
    s_alloc_hint_bitmap_blk = 0u;
    if (s_blk_tags && s_blk_cache_cap > 0u) {
        memset(s_blk_tags, 0, s_blk_cache_cap * sizeof(ipo_blk_tag_t));
    }
    spin_unlock_nopreempt(&s_blk_cache_lock);
    s_ext_seeded = false;
    s_ext_seed_bmap_cur = 0ULL;
    s_ext_bmap_frontier = 0ULL;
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

static uint64_t ext_bmap_blocks(void) {
    if (sb.fs_size_blocks <= sb.data_blocks_start) return 0ULL;
    uint64_t total = sb.fs_size_blocks - sb.data_blocks_start;
    uint64_t bb = (total + ((uint64_t)IPO_FS_BLOCK_SIZE * 8ULL) - 1ULL) / ((uint64_t)IPO_FS_BLOCK_SIZE * 8ULL);
    if (bb > 16384ULL) bb = 16384ULL;
    return bb;
}

static uint64_t ext_inobmap_blocks(void) {
    uint64_t ic = sb.primary_inodes ? (uint64_t)sb.primary_inodes : sb.inode_count;
    uint64_t ib = (ic + ((uint64_t)IPO_FS_BLOCK_SIZE * 8ULL) - 1ULL) / ((uint64_t)IPO_FS_BLOCK_SIZE * 8ULL);
    if (ib == 0ULL) ib = 1ULL;
    if (ib > 16ULL) ib = 16ULL;
    return ib;
}

static uint64_t ext_inotbl_blocks(void) {
    uint64_t ic = sb.primary_inodes ? (uint64_t)sb.primary_inodes : sb.inode_count;
    uint64_t it = (ic + 3ULL) / 4ULL;
    if (it > 512ULL) it = 512ULL;
    return it;
}

static bool ext_abs_lba_diverged(uint64_t abs_lba) {
    bool hit = false;
    uint32_t gen_before = 0u;
    spin_lock_nopreempt(&s_blk_cache_lock);
    gen_before = s_blk_gen;
    if (fs_mounted && s_blk_tags && s_blk_data && s_blk_cache_cap > 0u) {
        size_t idx = (size_t)(abs_lba & (uint64_t)(s_blk_cache_cap - 1u));
        if (s_blk_tags[idx].valid && s_blk_tags[idx].abs_lba == abs_lba) {
            memcpy(s_ext_cache_blk, s_blk_data + idx * (size_t)IPO_FS_BLOCK_SIZE, IPO_FS_BLOCK_SIZE);
            hit = true;
        }
    }
    spin_unlock_nopreempt(&s_blk_cache_lock);
    if (!hit) return false;
    if (!storage_pool_read(abs_lba, 1ULL, s_ext_raw_blk)) return false;
    spin_lock_nopreempt(&s_blk_cache_lock);
    bool stale = (s_blk_gen != gen_before) || !fs_mounted;
    spin_unlock_nopreempt(&s_blk_cache_lock);
    if (stale) return false;
    return (memcmp(s_ext_raw_blk, s_ext_cache_blk, IPO_FS_BLOCK_SIZE) != 0);
}

static uint64_t ext_range_diverged(uint64_t fs_blk_start, uint64_t count) {
    uint64_t off = 0ULL;
    while (off < count) {
        uint64_t batch = count - off;
        if (batch > 64ULL) batch = 64ULL;
        uint64_t abs_start = fs_start_lba + fs_blk_start + off;
        uint32_t gen_before = 0u;
        spin_lock_nopreempt(&s_blk_cache_lock);
        gen_before = s_blk_gen;
        spin_unlock_nopreempt(&s_blk_cache_lock);
        if (!storage_pool_read(abs_start, batch, s_ext_batch)) return (uint64_t)-1;
        uint64_t mismatch = (uint64_t)-1;
        spin_lock_nopreempt(&s_blk_cache_lock);
        if (fs_mounted && s_blk_gen == gen_before && s_blk_tags && s_blk_data && s_blk_cache_cap > 0u) {
            for (uint64_t i = 0ULL; i < batch; i++) {
                uint64_t lba = abs_start + i;
                size_t idx = (size_t)(lba & (uint64_t)(s_blk_cache_cap - 1u));
                if (s_blk_tags[idx].valid && s_blk_tags[idx].abs_lba == lba) {
                    if (memcmp(s_ext_batch + (size_t)i * IPO_FS_BLOCK_SIZE,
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

static uint64_t ext_sample_raw_digest(void) {
    uint64_t h = 14695981039346656037ULL;
    uint64_t base = fs_start_lba;
    if (storage_pool_read(base, 1ULL, s_ext_raw_blk)) {
        h = ext_fnv1a(h, s_ext_raw_blk, sizeof(sb));
    }
    uint64_t ib = ext_inobmap_blocks();
    if (ib > 0ULL && storage_pool_read(base + sb.inode_bitmap_start, ib > 16ULL ? 16ULL : ib, s_ext_batch)) {
        h = ext_fnv1a(h, s_ext_batch, (size_t)(ib > 16ULL ? 16ULL : ib) * IPO_FS_BLOCK_SIZE);
    }
    uint64_t bb = ext_bmap_blocks();
    if (bb > 0ULL) {
        uint64_t f = (s_ext_bmap_frontier < bb) ? s_ext_bmap_frontier : 0ULL;
        uint64_t bb_lim = (bb - f > 32ULL) ? 32ULL : (bb - f);
        if (bb_lim > 0ULL && storage_pool_read(base + sb.block_bitmap_start + f, bb_lim, s_ext_batch)) {
            h = ext_fnv1a(h, s_ext_batch, (size_t)bb_lim * IPO_FS_BLOCK_SIZE);
        }
    }
    if (s_ext_trigger_lba != 0ULL && storage_pool_read(s_ext_trigger_lba, 1ULL, s_ext_raw_blk)) {
        h = ext_fnv1a(h, s_ext_raw_blk, IPO_FS_BLOCK_SIZE);
    }
    return h;
}

static void ext_commit_sync(uint64_t found_lba, bool blocking) {
    s_ext_trigger_lba = found_lba;
    /* Confirm host write is settled using inline back-to-back reads (zero timer sleep) */
    uint64_t d_prev = ext_sample_raw_digest();
    for (uint32_t tries = 0u; tries < 4u; tries++) {
        uint64_t d_cur = ext_sample_raw_digest();
        if (d_cur == d_prev) break;
        d_prev = d_cur;
    }

    if (blocking) {
        ipo_fs_lock();
    } else if (!ipo_fs_try_lock()) {
        return;
    }

    if (fs_mounted && ipo_fs_mount(fs_start_lba)) {
        s_ext_seeded = false;
        s_ext_seed_bmap_cur = 0ULL;
        s_ext_bmap_frontier = 0ULL;
        uint32_t ng = __atomic_add_fetch(&s_fs_ext_gen, 1u, __ATOMIC_RELEASE);
        serial_printf("[ipo_fs] External disk change synced immediately (gen=%u, lba=%llu).\n",
                      (unsigned)ng, (unsigned long long)found_lba);
    }
    s_ext_trigger_lba = 0ULL;
    ipo_fs_unlock();
}

static void ext_seed_step_locked(uint64_t bb, uint64_t ib, uint64_t it) {
    if (s_ext_seed_bmap_cur == 0ULL) {
        (void)block_read(0ULL, s_ext_cache_blk);
        if (ib > 0ULL) (void)block_read_multi(sb.inode_bitmap_start, ib, s_ext_batch);
        uint64_t it_seed = (it > 64ULL) ? 64ULL : it;
        if (it_seed > 0ULL) (void)block_read_multi(sb.inode_table_start, it_seed, s_ext_batch);
    }
    if (s_ext_seed_bmap_cur < bb) {
        uint64_t batch = bb - s_ext_seed_bmap_cur;
        if (batch > 64ULL) batch = 64ULL;
        if (block_read_multi(sb.block_bitmap_start + s_ext_seed_bmap_cur, batch, s_ext_batch)) {
            bool found_free = false;
            for (uint64_t s = 0ULL; s < batch; s++) {
                const uint8_t *sec = s_ext_batch + (size_t)s * IPO_FS_BLOCK_SIZE;
                for (size_t b = 0u; b < IPO_FS_BLOCK_SIZE; b++) {
                    if (sec[b] != 0xFFu) {
                        s_ext_bmap_frontier = s_ext_seed_bmap_cur + s;
                        found_free = true;
                        break;
                    }
                }
                if (found_free) break;
            }
            s_ext_seed_bmap_cur += batch;
            if (found_free || s_ext_seed_bmap_cur >= bb) {
                uint64_t f_cnt = (bb - s_ext_bmap_frontier > 32ULL) ? 32ULL : (bb - s_ext_bmap_frontier);
                if (f_cnt > 0ULL) (void)block_read_multi(sb.block_bitmap_start + s_ext_bmap_frontier, f_cnt, s_ext_batch);
                s_ext_seeded = true;
                s_ext_scan_bmap_cur = 0ULL;
                s_ext_scan_ino_cur = 0ULL;
            }
        } else {
            s_ext_seeded = true;
        }
    } else {
        s_ext_seeded = true;
    }
}

static void ipo_fs_wait_host_write_idle(void) {
    if (!fs_mounted || sb.block_size != IPO_FS_BLOCK_SIZE) return;
    uint8_t sb_blk[IPO_FS_BLOCK_SIZE];
    if (!storage_pool_read(fs_start_lba, 1ULL, sb_blk)) return;
    struct ipo_superblock raw_sb;
    memcpy(&raw_sb, sb_blk, sizeof(raw_sb));
    if ((raw_sb.reserved & IPO_FS_SB_HOST_BUSY) == 0u) return;

    uint32_t last_seq = raw_sb.reserved & IPO_FS_SB_HOST_SEQ_MASK;
    uint64_t t_start = timer_millis();
    uint64_t t_last_prog = t_start;
    for (;;) {
        ipo_reg_t flags = irq_save();
        irq_restore(flags);
        if ((flags & 0x200u) == 0u) break;
        uint64_t now = timer_millis();
        /* Wait briefly while host batch-writer is making progress, with strict timeout */
        if ((now - t_last_prog) >= 600ULL || (now - t_start) >= 3500ULL) break;
        if (process_get_current_thread() != NULL) {
            process_yield_kernel();
        } else {
            arch_cpu_pause();
        }
        if (!storage_pool_read(fs_start_lba, 1ULL, sb_blk)) break;
        memcpy(&raw_sb, sb_blk, sizeof(raw_sb));
        if ((raw_sb.reserved & IPO_FS_SB_HOST_BUSY) == 0u) break;
        uint32_t cur_seq = raw_sb.reserved & IPO_FS_SB_HOST_SEQ_MASK;
        if (cur_seq != last_seq) {
            last_seq = cur_seq;
            t_last_prog = timer_millis();
        }
    }
}

static void ipo_fs_sync_impl(bool full_sync, bool bypass_ms_throttle) {
    if (!full_sync && smp_get_current_cpu_id() != 0u) return;
    if (__atomic_exchange_n(&s_ext_poll_busy, 1, __ATOMIC_ACQUIRE) != 0) return;

    static uint32_t s_busy_seq = 0u;
    static uint64_t s_busy_since_ms = 0ULL;
    uint64_t now = timer_millis();
    if (s_ext_seeded) {
        if (full_sync) {
            /* Coalesce burst stat/open calls occurring within the exact same millisecond */
            if (!bypass_ms_throttle && s_ext_last_sync_ms != 0ULL && now == s_ext_last_sync_ms) {
                __atomic_store_n(&s_ext_poll_busy, 0, __ATOMIC_RELEASE);
                return;
            }
        } else {
            if (s_ext_last_bg_ms != 0ULL && (now - s_ext_last_bg_ms) < 2ULL) {
                __atomic_store_n(&s_ext_poll_busy, 0, __ATOMIC_RELEASE);
                return;
            }
            s_ext_last_bg_ms = now;
        }
    }

    if (!fs_mounted || sb.block_size != IPO_FS_BLOCK_SIZE) {
        s_ext_seeded = false;
        s_ext_seed_bmap_cur = 0ULL;
        s_ext_bmap_frontier = 0ULL;
        s_busy_seq = 0u;
        s_busy_since_ms = 0ULL;
        __atomic_store_n(&s_ext_poll_busy, 0, __ATOMIC_RELEASE);
        return;
    }

    /* While host tool holds active write fence on superblock, defer background remounts unless stalled */
    if (!full_sync && storage_pool_read(fs_start_lba, 1ULL, s_ext_raw_blk)) {
        struct ipo_superblock raw_sb;
        memcpy(&raw_sb, s_ext_raw_blk, sizeof(raw_sb));
        if ((raw_sb.reserved & IPO_FS_SB_HOST_BUSY) != 0u) {
            uint32_t cur_seq = raw_sb.reserved & IPO_FS_SB_HOST_SEQ_MASK;
            if (cur_seq != s_busy_seq || s_busy_since_ms == 0ULL) {
                s_busy_seq = cur_seq;
                s_busy_since_ms = now;
            }
            if ((now - s_busy_since_ms) < 800ULL) {
                __atomic_store_n(&s_ext_poll_busy, 0, __ATOMIC_RELEASE);
                return;
            }
        } else {
            s_busy_seq = 0u;
            s_busy_since_ms = 0ULL;
        }
    }

    uint64_t bb = ext_bmap_blocks();
    uint64_t ib = ext_inobmap_blocks();
    uint64_t it = ext_inotbl_blocks();

    if (!s_ext_seeded && !full_sync) {
        if (!ipo_fs_try_lock()) {
            __atomic_store_n(&s_ext_poll_busy, 0, __ATOMIC_RELEASE);
            return;
        }
        ext_seed_step_locked(bb, ib, it);
        ipo_fs_unlock();
        __atomic_store_n(&s_ext_poll_busy, 0, __ATOMIC_RELEASE);
        return;
    }

    if (!ipo_fs_try_lock()) {
        __atomic_store_n(&s_ext_poll_busy, 0, __ATOMIC_RELEASE);
        return;
    }
    ipo_fs_unlock();

    uint64_t found_lba = (uint64_t)-1;
    uint32_t stage = full_sync ? 0u : (s_ext_scan_stage++ % 5u);

    /* Stage 0 (or full_sync): Superblock + active inode bitmap */
    if (full_sync || stage == 0u) {
        if (storage_pool_read(fs_start_lba, 1ULL, s_ext_raw_blk)) {
            if (memcmp(&sb, s_ext_raw_blk, sizeof(sb)) != 0) {
                found_lba = fs_start_lba;
            }
        }
        if (found_lba == (uint64_t)-1 && ib > 0ULL) {
            found_lba = ext_range_diverged(sb.inode_bitmap_start, ib);
        }
    }

    /* Stage 1 (or full_sync): Active free-block frontier */
    if (found_lba == (uint64_t)-1 && (full_sync || stage == 1u) && bb > 0ULL) {
        if (s_ext_bmap_frontier < bb) {
            uint64_t f_cnt = bb - s_ext_bmap_frontier;
            if (f_cnt > 32ULL) f_cnt = 32ULL;
            found_lba = ext_range_diverged(sb.block_bitmap_start + s_ext_bmap_frontier, f_cnt);
        }
    }

    /* Stage 2: Rolling slice of whole block bitmap */
    if (found_lba == (uint64_t)-1 && !full_sync && stage == 2u && bb > 0ULL) {
        if (s_ext_scan_bmap_cur >= bb) s_ext_scan_bmap_cur = 0ULL;
        uint64_t cnt = bb - s_ext_scan_bmap_cur;
        if (cnt > 16ULL) cnt = 16ULL;
        found_lba = ext_range_diverged(sb.block_bitmap_start + s_ext_scan_bmap_cur, cnt);
        s_ext_scan_bmap_cur += cnt;
    }

    /* Stage 3: Rolling slice of inode table */
    if (found_lba == (uint64_t)-1 && !full_sync && stage == 3u && it > 0ULL) {
        if (s_ext_scan_ino_cur >= it) s_ext_scan_ino_cur = 0ULL;
        uint64_t cnt = it - s_ext_scan_ino_cur;
        if (cnt > 16ULL) cnt = 16ULL;
        found_lba = ext_range_diverged(sb.inode_table_start + s_ext_scan_ino_cur, cnt);
        s_ext_scan_ino_cur += cnt;
    }

    /* Stage 4: Rolling probe of cached directory/file blocks */
    if (found_lba == (uint64_t)-1 && !full_sync && stage == 4u && s_blk_tags && s_blk_cache_cap > 0u) {
        uint64_t probes = 0ULL;
        for (size_t scanned = 0u; scanned < 512u && scanned < s_blk_cache_cap && probes < 2ULL; scanned++) {
            if (s_ext_scan_tag_cur >= s_blk_cache_cap) s_ext_scan_tag_cur = 0u;
            uint64_t cand_lba = 0ULL;
            bool valid = false;
            spin_lock_nopreempt(&s_blk_cache_lock);
            if (s_blk_tags[s_ext_scan_tag_cur].valid) {
                cand_lba = s_blk_tags[s_ext_scan_tag_cur].abs_lba;
                valid = true;
            }
            spin_unlock_nopreempt(&s_blk_cache_lock);
            s_ext_scan_tag_cur++;
            if (valid && cand_lba >= fs_start_lba) {
                probes++;
                if (ext_abs_lba_diverged(cand_lba)) {
                    found_lba = cand_lba;
                    break;
                }
            }
        }
    }

    if (found_lba != (uint64_t)-1) {
        ext_commit_sync(found_lba, full_sync);
        s_ext_last_sync_ms = 0ULL;
    } else if (full_sync) {
        s_ext_last_sync_ms = timer_millis();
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
    if (fs_mounted && s_blk_tags && s_blk_data && s_blk_cache_cap > 0u) {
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
    if (!fs_mounted || !src || count == 0ULL) return;
    const uint8_t *bytes = (const uint8_t *)src;
    spin_lock_nopreempt(&s_blk_cache_lock);
    size_t ensure_slots = (count > 32768ULL) ? 32768u : (size_t)count;
    if (fs_mounted && s_blk_gen == expected_gen && ipo_blk_cache_ensure_locked(ensure_slots) && s_blk_cache_cap > 0u) {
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
    if (fs_mounted && fs_block_index >= sb.fs_size_blocks) {
        return false;
    }
    uint64_t abs_lba = fs_start_lba + fs_block_index;
    uint32_t gen = 0u;
    if (fs_mounted && ipo_blk_cache_lookup(abs_lba, buffer, &gen)) {
        return true;
    }
    if (!storage_pool_read(abs_lba, 1, buffer)) {
        return false;
    }
    if (fs_mounted) {
        ipo_blk_cache_store_range(abs_lba, 1u, buffer, gen);
    }
    return true;
}

bool block_read_multi(uint64_t fs_block_index, uint64_t count, void *buffer) {
    if (count == 0ULL) return true;
    if (!buffer) return false;
    if (fs_mounted) {
        if (fs_block_index >= sb.fs_size_blocks ||
            count > sb.fs_size_blocks - fs_block_index) {
            return false;
        }
    }
    uint64_t abs_lba = fs_start_lba + fs_block_index;
    uint32_t gen = 0u;
    if (fs_mounted) {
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
    if (fs_mounted) {
        ipo_blk_cache_store_range(abs_lba, count, buffer, gen);
    }
    return true;
}

bool block_write(uint64_t fs_block_index, const void *buffer) {
    if (!buffer) return false;
    if (fs_mounted && fs_block_index >= sb.fs_size_blocks) {
        return false;
    }
    uint64_t abs_lba = fs_start_lba + fs_block_index;
    uint32_t gen = ipo_blk_cache_invalidate_range(abs_lba, 1u);
    if (!storage_pool_write(abs_lba, 1, buffer)) {
        return false;
    }
    if (fs_mounted) {
        ipo_blk_cache_store_range(abs_lba, 1u, buffer, gen);
    }
    return true;
}

bool block_write_multi(uint64_t fs_block_index, uint64_t count, const void *buffer) {
    if (count == 0ULL) return true;
    if (!buffer) return false;
    if (fs_mounted) {
        if (fs_block_index >= sb.fs_size_blocks ||
            count > sb.fs_size_blocks - fs_block_index) {
            return false;
        }
    }
    uint64_t abs_lba = fs_start_lba + fs_block_index;
    uint32_t gen = ipo_blk_cache_invalidate_range(abs_lba, count);
    if (!storage_pool_write(abs_lba, count, buffer)) {
        return false;
    }
    if (fs_mounted) {
        ipo_blk_cache_store_range(abs_lba, count, buffer, gen);
    }
    return true;
}

static bool bitmap_set_range(uint64_t bitmap_start, uint64_t start_bit, uint64_t count, bool value, uint8_t *scratch) {
    if (count == 0) return true;
    uint64_t bits_per_blk = (uint64_t)IPO_FS_BLOCK_SIZE * 8u;
    uint64_t end_bit = start_bit + count;
    uint64_t cur_bit = start_bit;
    while (cur_bit < end_bit) {
        uint64_t blk_idx = cur_bit / bits_per_blk;
        uint64_t blk_end = (blk_idx + 1u) * bits_per_blk;
        if (blk_end > end_bit) blk_end = end_bit;

        uint64_t lba = bitmap_start + blk_idx;
        if (!block_read(lba, scratch)) return false;
        for (uint64_t b = cur_bit; b < blk_end; b++) {
            uint64_t in_blk = b - blk_idx * bits_per_blk;
            uint32_t byte_idx = (uint32_t)(in_blk >> 3);
            uint8_t mask = (uint8_t)(1u << (in_blk & 7u));
            if (value) scratch[byte_idx] |= mask;
            else scratch[byte_idx] &= (uint8_t)~mask;
        }
        if (!block_write(lba, scratch)) return false;
        cur_bit = blk_end;
    }
    return true;
}

static int64_t allocate_contiguous_blocks_impl(uint32_t count, bool zero_blocks) {
    if (count == 0 || sb.fs_size_blocks <= sb.data_blocks_start) {
        ipo_fs_set_last_error(IPO_FS_ERR_NO_SPACE);
        return -1;
    }
    uint64_t data_blocks_total = sb.fs_size_blocks - sb.data_blocks_start;
    if (count > data_blocks_total) {
        ipo_fs_set_last_error(IPO_FS_ERR_NO_SPACE);
        return -1;
    }

    uint64_t bitmap_blocks = (data_blocks_total + (IPO_FS_BLOCK_SIZE * 8) - 1) / (IPO_FS_BLOCK_SIZE * 8);
    uint8_t *buf = (uint8_t *)kmalloc(IPO_FS_BLOCK_SIZE);
    if (!buf) {
        ipo_fs_set_last_error(IPO_FS_ERR_IO);
        return -1;
    }

    uint64_t start_blk = s_alloc_hint_bitmap_blk;
    if (start_blk >= bitmap_blocks) start_blk = 0;

    for (int pass = 0; pass < 2; pass++) {
        uint64_t begin_b = (pass == 0) ? start_blk : 0;
        uint64_t end_b = (pass == 0) ? bitmap_blocks : start_blk;
        if (begin_b >= end_b) continue;

        uint64_t current_streak = 0;
        uint64_t streak_start_bit = 0;

        for (uint64_t b = begin_b; b < end_b; b++) {
            uint64_t lba = sb.block_bitmap_start + b;
            if (!block_read(lba, buf)) {
                current_streak = 0;
                continue;
            }

            uint32_t *words = (uint32_t *)buf;
            int num_words = IPO_FS_BLOCK_SIZE / sizeof(uint32_t);

            for (int w = 0; w < num_words; w++) {
                uint32_t word = words[w];
                if (word == 0xFFFFFFFFu) {
                    current_streak = 0;
                    continue;
                }
                for (int bit = 0; bit < 32; bit++) {
                    uint64_t bit_idx = (b * IPO_FS_BLOCK_SIZE * 8) + (w * 32) + bit;
                    if (bit_idx >= data_blocks_total) {
                        break;
                    }
                    if ((word & (1u << bit)) == 0) {
                        if (current_streak == 0) {
                            streak_start_bit = bit_idx;
                        }
                        current_streak++;
                        if (current_streak == count) {
                            if (!bitmap_set_range(sb.block_bitmap_start, streak_start_bit, count, true, buf)) {
                                bitmap_set_range(sb.block_bitmap_start, streak_start_bit, count, false, buf);
                                kfree(buf);
                                ipo_fs_set_last_error(IPO_FS_ERR_IO);
                                return -1;
                            }
                            uint64_t phys_start = sb.data_blocks_start + streak_start_bit;
                            if (zero_blocks) {
                                memset(buf, 0, IPO_FS_BLOCK_SIZE);
                                for (uint64_t i = 0; i < count; i++) {
                                    if (!block_write(phys_start + i, buf)) {
                                        bitmap_set_range(sb.block_bitmap_start, streak_start_bit, count, false, buf);
                                        kfree(buf);
                                        ipo_fs_set_last_error(IPO_FS_ERR_IO);
                                        return -1;
                                    }
                                }
                            }
                            s_alloc_hint_bitmap_blk = (streak_start_bit + count) / ((uint64_t)IPO_FS_BLOCK_SIZE * 8u);
                            if (s_alloc_hint_bitmap_blk >= bitmap_blocks) s_alloc_hint_bitmap_blk = 0;
                            kfree(buf);
                            return (int64_t)phys_start;
                        }
                    } else {
                        current_streak = 0;
                    }
                }
            }
        }
    }
    kfree(buf);
    ipo_fs_set_last_error(IPO_FS_ERR_NO_SPACE);
    return -1;
}

int64_t allocate_contiguous_blocks(uint32_t count) {
    return allocate_contiguous_blocks_impl(count, true);
}

int64_t allocate_contiguous_blocks_unzeroed(uint32_t count) {
    return allocate_contiguous_blocks_impl(count, false);
}

int64_t allocate_block(void) {
    return allocate_contiguous_blocks(1);
}

bool free_block(uint64_t phys_block) {
    if (phys_block < sb.data_blocks_start || phys_block >= sb.fs_size_blocks) {
        return false;
    }
    uint64_t i = phys_block - sb.data_blocks_start;
    uint64_t blk_idx = i / ((uint64_t)IPO_FS_BLOCK_SIZE * 8u);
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
    uint64_t max_cnt = sb.fs_size_blocks - phys_block;
    uint64_t actual = (uint64_t)count;
    if (actual > max_cnt) actual = max_cnt;
    uint64_t start_bit = phys_block - sb.data_blocks_start;
    uint64_t blk_idx = start_bit / ((uint64_t)IPO_FS_BLOCK_SIZE * 8u);
    if (blk_idx < s_alloc_hint_bitmap_blk) {
        s_alloc_hint_bitmap_blk = blk_idx;
    }
    return bitmap_clear_range(sb.block_bitmap_start, start_bit, actual);
}
