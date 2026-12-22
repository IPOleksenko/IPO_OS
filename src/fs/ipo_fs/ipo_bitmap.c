#include <file_system/ipo_fs.h>
#include <arch/cpu_regs.h>
#include <kernel/process.h>
#include <memory/kmalloc.h>
#include <system/timer.h>
#include <string.h>

static bool bitmap_block_io(uint64_t lba, void *buf, bool write) {
    for (int tries = 0; tries < 5; tries++) {
        bool ok = write ? block_write(lba, buf) : block_read(lba, buf);
        if (ok) return true;
        if (tries == 4) break;
        if (arch_irq_is_enabled()) {
            uint32_t t0 = (uint32_t)timer_millis();
            uint32_t delay = (uint32_t)(tries + 1);
            while ((uint32_t)((uint32_t)timer_millis() - t0) < delay) {
                if (process_get_current_thread() != NULL) {
                    process_yield_kernel();
                } else {
                    arch_cpu_pause();
                }
            }
        } else {
            for (int t = 0; t < 256; t++) arch_cpu_pause();
        }
    }
    return false;
}

/* Returns 1 if set, 0 if clear, -1 on I/O error */
int bitmap_get_status(uint64_t bitmap_start, uint64_t bit_index) {
    uint64_t byte_index = bit_index / 8ULL;
    uint64_t block_offset = byte_index / IPO_FS_BLOCK_SIZE;
    if (block_offset > UINT64_MAX - bitmap_start) return -1;
    uint32_t inblock = (uint32_t)(byte_index % IPO_FS_BLOCK_SIZE);
    uint8_t buf[IPO_FS_BLOCK_SIZE];
    if (!bitmap_block_io(bitmap_start + block_offset, buf, false)) {
        return -1;
    }
    return ((buf[inblock] >> (bit_index & 7ULL)) & 1u) != 0u ? 1 : 0;
}

bool bitmap_get(uint64_t bitmap_start, uint64_t bit_index) {
    return bitmap_get_status(bitmap_start, bit_index) == 1;
}

bool bitmap_set(uint64_t bitmap_start, uint64_t bit_index, bool value) {
    uint64_t byte_index = bit_index / 8ULL;
    uint64_t block_offset = byte_index / IPO_FS_BLOCK_SIZE;
    if (block_offset > UINT64_MAX - bitmap_start) return false;
    uint32_t inblock = (uint32_t)(byte_index % IPO_FS_BLOCK_SIZE);
    uint64_t lba = bitmap_start + block_offset;
    uint8_t buf[IPO_FS_BLOCK_SIZE];
    if (!bitmap_block_io(lba, buf, false)) {
        return false;
    }
    if (value)
        buf[inblock] |= (uint8_t)(1u << (bit_index & 7ULL));
    else
        buf[inblock] &= (uint8_t)~(1u << (bit_index & 7ULL));
    return bitmap_block_io(lba, buf, true);
}

bool bitmap_clear_range(uint64_t bitmap_start, uint64_t start_bit, uint64_t count) {
    if (count == 0ULL) return true;
    if (count - 1ULL > UINT64_MAX - start_bit) return false;
    uint8_t buf[IPO_FS_BLOCK_SIZE];
    const uint64_t bits_per_blk = (uint64_t)IPO_FS_BLOCK_SIZE * 8ULL;
    uint64_t cur = start_bit;
    uint64_t rem = count;
    bool all_ok = true;
    while (rem > 0ULL) {
        uint64_t blk_idx = cur / bits_per_blk;
        if (blk_idx > UINT64_MAX - bitmap_start) return false;
        uint64_t off_in_blk = cur % bits_per_blk;
        uint64_t take = bits_per_blk - off_in_blk;
        if (take > rem) take = rem;
        uint64_t lba = bitmap_start + blk_idx;
        if (off_in_blk == 0ULL && take == bits_per_blk) {
            memset(buf, 0, IPO_FS_BLOCK_SIZE);
            if (!bitmap_block_io(lba, buf, true)) all_ok = false;
        } else {
            if (!bitmap_block_io(lba, buf, false)) {
                all_ok = false;
            } else {
                uint64_t b = off_in_blk;
                uint64_t left = take;
                while (left > 0ULL && (b & 7ULL) != 0ULL) {
                    buf[b >> 3] &= (uint8_t)~(1u << (b & 7ULL));
                    b++; left--;
                }
                if (left >= 8ULL) {
                    uint64_t whole_bytes = left >> 3;
                    memset(buf + (b >> 3), 0, (size_t)whole_bytes);
                    b += whole_bytes << 3;
                    left &= 7ULL;
                }
                while (left > 0ULL) {
                    buf[b >> 3] &= (uint8_t)~(1u << (b & 7ULL));
                    b++; left--;
                }
                if (!bitmap_block_io(lba, buf, true)) all_ok = false;
            }
        }
        cur += take;
        rem -= take;
    }
    return all_ok;
}

static inline uint32_t popcount32(uint32_t x) {
    x = x - ((x >> 1) & 0x55555555u);
    x = (x & 0x33333333u) + ((x >> 2) & 0x33333333u);
    return (((x + (x >> 4)) & 0x0F0F0F0Fu) * 0x01010101u) >> 24;
}

static uint64_t bitmap_select_batch_cap(uint64_t total_blocks) {
    /* block_device_t currently exposes no optimal-transfer-size field or ioctl;
     * default to 64 sectors (32 KiB) and clamp to available blocks. */
    uint64_t cap = 64ULL;
    if (total_blocks < cap) cap = total_blocks;
    if (cap == 0ULL) cap = 1ULL;
    if (cap > (uint64_t)(SIZE_MAX / IPO_FS_BLOCK_SIZE)) {
        cap = (uint64_t)(SIZE_MAX / IPO_FS_BLOCK_SIZE);
    }
    return cap;
}

bool bitmap_count_set64(uint64_t bitmap_start, uint64_t total_bits, uint64_t *out_count) {
    if (!out_count) return false;
    *out_count = 0ULL;
    if (total_bits == 0ULL) return true;

    const uint64_t bits_in_block = (uint64_t)IPO_FS_BLOCK_SIZE * 8ULL;
    uint64_t total_blocks = ((total_bits - 1ULL) / bits_in_block) + 1ULL;
    if (total_blocks - 1ULL > UINT64_MAX - bitmap_start) return false;

    uint64_t batch_cap = bitmap_select_batch_cap(total_blocks);
    uint8_t stack_blk[IPO_FS_BLOCK_SIZE];
    uint8_t *heap_buf = NULL;
    uint8_t *buf = stack_blk;
    if (batch_cap > 1ULL) {
        heap_buf = (uint8_t *)kmalloc((size_t)(batch_cap * IPO_FS_BLOCK_SIZE));
        if (heap_buf) {
            buf = heap_buf;
        } else {
            batch_cap = 1ULL;
        }
    }

    uint64_t count = 0ULL;
    bool all_ok = true;

    for (uint64_t base_b = 0ULL; base_b < total_blocks; base_b += batch_cap) {
        uint64_t n = total_blocks - base_b;
        if (n > batch_cap) n = batch_cap;

        bool ok = (n > 1ULL) ? block_read_multi(bitmap_start + base_b, n, buf)
                             : bitmap_block_io(bitmap_start + base_b, buf, false);
        if (!ok && n > 1ULL) {
            for (uint64_t sub = 0ULL; sub < n; sub++) {
                uint64_t b = base_b + sub;
                if (!bitmap_block_io(bitmap_start + b, buf, false)) {
                    all_ok = false;
                    break;
                }
                uint64_t bits_left = total_bits - (b * bits_in_block);
                uint64_t valid_bits = (bits_left < bits_in_block) ? bits_left : bits_in_block;
                uint32_t full_words = (uint32_t)(valid_bits / 32ULL);
                uint32_t rem_bits = (uint32_t)(valid_bits % 32ULL);
                const uint32_t *words = (const uint32_t *)buf;
                for (uint32_t w = 0u; w < full_words; w++) {
                    if (words[w] != 0u) count += (uint64_t)popcount32(words[w]);
                }
                if (rem_bits > 0u) {
                    count += (uint64_t)popcount32(words[full_words] & ((1u << rem_bits) - 1u));
                }
            }
            if (!all_ok) break;
            continue;
        }
        if (!ok) {
            all_ok = false;
            break;
        }

        for (uint64_t sub = 0ULL; sub < n; sub++) {
            uint64_t b = base_b + sub;
            uint64_t bits_left = total_bits - (b * bits_in_block);
            uint64_t valid_bits = (bits_left < bits_in_block) ? bits_left : bits_in_block;

            uint32_t full_words = (uint32_t)(valid_bits / 32ULL);
            uint32_t rem_bits = (uint32_t)(valid_bits % 32ULL);
            const uint32_t *words = (const uint32_t *)(buf + (size_t)(sub * IPO_FS_BLOCK_SIZE));

            for (uint32_t w = 0u; w < full_words; w++) {
                if (words[w] != 0u) {
                    count += (uint64_t)popcount32(words[w]);
                }
            }
            if (rem_bits > 0u) {
                uint32_t mask = (1u << rem_bits) - 1u;
                count += (uint64_t)popcount32(words[full_words] & mask);
            }
        }
    }

    if (heap_buf) kfree(heap_buf);
    if (!all_ok) return false;
    *out_count = count;
    return true;
}

uint32_t bitmap_count_set(uint64_t bitmap_start, uint64_t total_bits) {
    uint64_t count = 0ULL;
    if (!bitmap_count_set64(bitmap_start, total_bits, &count)) return 0u;
    return (count > (uint64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)count;
}
