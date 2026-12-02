#include <file_system/ipo_fs.h>
#include <storage/storage_pool.h>
#include <kernel/smp.h>
#include <memory/kmalloc.h>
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
static bool            s_blk_alloc_failed = false;

static bool ipo_blk_cache_ensure_locked(size_t min_slots) {
    if (min_slots < 2048u) min_slots = 2048u;
    if (s_blk_tags && s_blk_data && s_blk_cache_cap >= min_slots) return true;
    if (s_blk_alloc_failed && s_blk_tags && s_blk_data) return true;
    size_t new_cap = (s_blk_cache_cap == 0u) ? 2048u : s_blk_cache_cap;
    while (new_cap < min_slots) {
        if (new_cap > SIZE_MAX / (2u * (size_t)IPO_FS_BLOCK_SIZE)) return (s_blk_tags && s_blk_data);
        new_cap *= 2u;
    }
    ipo_blk_tag_t *tags = (ipo_blk_tag_t *)krealloc(s_blk_tags, new_cap * sizeof(ipo_blk_tag_t));
    if (!tags) {
        s_blk_alloc_failed = true;
        return (s_blk_tags && s_blk_data);
    }
    s_blk_tags = tags;
    uint8_t *data = (uint8_t *)krealloc(s_blk_data, new_cap * (size_t)IPO_FS_BLOCK_SIZE);
    if (!data) {
        s_blk_alloc_failed = true;
        return false;
    }
    s_blk_data = data;
    memset(s_blk_tags, 0, new_cap * sizeof(ipo_blk_tag_t));
    s_blk_cache_cap = new_cap;
    return true;
}

void ipo_fs_block_cache_invalidate(void) {
    spin_lock(&s_blk_cache_lock);
    s_blk_gen++;
    if (s_blk_tags && s_blk_cache_cap > 0u) {
        memset(s_blk_tags, 0, s_blk_cache_cap * sizeof(ipo_blk_tag_t));
    }
    spin_unlock(&s_blk_cache_lock);
}

static bool ipo_blk_cache_lookup(uint64_t abs_lba, void *dst, uint32_t *out_gen) {
    bool hit = false;
    spin_lock(&s_blk_cache_lock);
    if (out_gen) *out_gen = s_blk_gen;
    if (fs_mounted && s_blk_tags && s_blk_data && s_blk_cache_cap > 0u) {
        size_t idx = (size_t)(abs_lba & (uint64_t)(s_blk_cache_cap - 1u));
        if (s_blk_tags[idx].valid && s_blk_tags[idx].abs_lba == abs_lba) {
            memcpy(dst, s_blk_data + idx * (size_t)IPO_FS_BLOCK_SIZE, IPO_FS_BLOCK_SIZE);
            hit = true;
        }
    }
    spin_unlock(&s_blk_cache_lock);
    return hit;
}

static void ipo_blk_cache_store_range(uint64_t abs_lba, uint16_t count, const void *src, uint32_t expected_gen) {
    if (!fs_mounted || !src || count == 0u) return;
    const uint8_t *bytes = (const uint8_t *)src;
    spin_lock(&s_blk_cache_lock);
    if (fs_mounted && s_blk_gen == expected_gen && ipo_blk_cache_ensure_locked((size_t)count)) {
        for (uint16_t i = 0u; i < count; i++) {
            uint64_t lba = abs_lba + i;
            size_t idx = (size_t)(lba & (uint64_t)(s_blk_cache_cap - 1u));
            s_blk_tags[idx].abs_lba = lba;
            s_blk_tags[idx].valid = 1u;
            memcpy(s_blk_data + idx * (size_t)IPO_FS_BLOCK_SIZE,
                   bytes + (size_t)i * (size_t)IPO_FS_BLOCK_SIZE,
                   IPO_FS_BLOCK_SIZE);
        }
    }
    spin_unlock(&s_blk_cache_lock);
}

static uint32_t ipo_blk_cache_invalidate_range(uint64_t abs_lba, uint16_t count) {
    spin_lock(&s_blk_cache_lock);
    uint32_t gen = ++s_blk_gen;
    if (s_blk_tags && s_blk_cache_cap > 0u) {
        if ((size_t)count >= s_blk_cache_cap) {
            memset(s_blk_tags, 0, s_blk_cache_cap * sizeof(ipo_blk_tag_t));
        } else {
            for (uint16_t i = 0u; i < count; i++) {
                uint64_t lba = abs_lba + i;
                size_t idx = (size_t)(lba & (uint64_t)(s_blk_cache_cap - 1u));
                if (s_blk_tags[idx].valid && s_blk_tags[idx].abs_lba == lba) {
                    s_blk_tags[idx].valid = 0u;
                }
            }
        }
    }
    spin_unlock(&s_blk_cache_lock);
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

bool block_read_multi(uint64_t fs_block_index, uint16_t count, void *buffer) {
    if (count == 0) return true;
    if (!buffer) return false;
    if (fs_mounted) {
        if (fs_block_index >= sb.fs_size_blocks ||
            (uint64_t)count > sb.fs_size_blocks - fs_block_index) {
            return false;
        }
    }
    uint64_t abs_lba = fs_start_lba + fs_block_index;
    uint32_t gen = 0u;
    if (fs_mounted) {
        bool all_hit = true;
        uint8_t *dst = (uint8_t *)buffer;
        spin_lock(&s_blk_cache_lock);
        gen = s_blk_gen;
        if (s_blk_tags && s_blk_data && s_blk_cache_cap > 0u) {
            for (uint16_t i = 0u; i < count; i++) {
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
        spin_unlock(&s_blk_cache_lock);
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

bool block_write_multi(uint64_t fs_block_index, uint16_t count, const void *buffer) {
    if (count == 0) return true;
    if (!buffer) return false;
    if (fs_mounted) {
        if (fs_block_index >= sb.fs_size_blocks ||
            (uint64_t)count > sb.fs_size_blocks - fs_block_index) {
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

int64_t allocate_contiguous_blocks(uint32_t count) {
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

    uint64_t current_streak = 0;
    uint64_t streak_start_bit = 0;

    for (uint64_t b = 0; b < bitmap_blocks; b++) {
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
                    kfree(buf);
                    ipo_fs_set_last_error(IPO_FS_ERR_NO_SPACE);
                    return -1;
                }
                if ((word & (1u << bit)) == 0) {
                    if (current_streak == 0) {
                        streak_start_bit = bit_idx;
                    }
                    current_streak++;
                    if (current_streak == count) {
                        for (uint64_t i = 0; i < count; i++) {
                            if (!bitmap_set(sb.block_bitmap_start, streak_start_bit + i, true)) {
                                for (uint64_t r = 0; r < i; r++) {
                                    bitmap_set(sb.block_bitmap_start, streak_start_bit + r, false);
                                }
                                kfree(buf);
                                ipo_fs_set_last_error(IPO_FS_ERR_IO);
                                return -1;
                            }
                        }
                        uint64_t phys_start = sb.data_blocks_start + streak_start_bit;
                        memset(buf, 0, IPO_FS_BLOCK_SIZE);
                        for (uint64_t i = 0; i < count; i++) {
                            if (!block_write(phys_start + i, buf)) {
                                for (uint64_t r = 0; r < count; r++) {
                                    bitmap_set(sb.block_bitmap_start, streak_start_bit + r, false);
                                }
                                kfree(buf);
                                ipo_fs_set_last_error(IPO_FS_ERR_IO);
                                return -1;
                            }
                        }
                        kfree(buf);
                        return (int64_t)phys_start;
                    }
                } else {
                    current_streak = 0;
                }
            }
        }
    }
    kfree(buf);
    ipo_fs_set_last_error(IPO_FS_ERR_NO_SPACE);
    return -1;
}

int64_t allocate_block(void) {
    return allocate_contiguous_blocks(1);
}

bool free_block(uint64_t phys_block) {
    if (phys_block < sb.data_blocks_start || phys_block >= sb.fs_size_blocks) {
        return false;
    }
    uint64_t i = phys_block - sb.data_blocks_start;
    return bitmap_set(sb.block_bitmap_start, i, false);
}
