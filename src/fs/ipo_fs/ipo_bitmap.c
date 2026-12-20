#include <file_system/ipo_fs.h>
#include <memory/kmalloc.h>
#include <string.h>
#include <ioport.h>

static bool bitmap_block_io(uint64_t lba, void *buf, bool write) {
    for (int tries = 0; tries < 5; tries++) {
        bool ok = write ? block_write(lba, buf) : block_read(lba, buf);
        if (ok) return true;
        for (volatile int t = 0; t < 1000; t++) inb(0x80);
    }
    return false;
}

bool bitmap_get(uint64_t bitmap_start, uint64_t bit_index) {
    uint8_t *buf = (uint8_t *)kmalloc(IPO_FS_BLOCK_SIZE);
    if (!buf) return false;
    uint64_t byte_index = bit_index / 8;
    uint64_t block_offset = byte_index / IPO_FS_BLOCK_SIZE;
    uint32_t inblock = (uint32_t)(byte_index % IPO_FS_BLOCK_SIZE);
    bool res = false;
    if (bitmap_block_io(bitmap_start + block_offset, buf, false)) {
        res = ((buf[inblock] >> (bit_index & 7)) & 1) != 0;
    }
    kfree(buf);
    return res;
}

bool bitmap_set(uint64_t bitmap_start, uint64_t bit_index, bool value) {
    uint8_t *buf = (uint8_t *)kmalloc(IPO_FS_BLOCK_SIZE);
    if (!buf) return false;
    uint64_t byte_index = bit_index / 8;
    uint64_t block_offset = byte_index / IPO_FS_BLOCK_SIZE;
    uint32_t inblock = (uint32_t)(byte_index % IPO_FS_BLOCK_SIZE);
    uint64_t lba = bitmap_start + block_offset;
    if (!bitmap_block_io(lba, buf, false)) {
        kfree(buf);
        return false;
    }
    if (value)
        buf[inblock] |= (uint8_t)(1u << (bit_index & 7));
    else
        buf[inblock] &= (uint8_t)~(1u << (bit_index & 7));
    bool ok = bitmap_block_io(lba, buf, true);
    kfree(buf);
    return ok;
}

bool bitmap_clear_range(uint64_t bitmap_start, uint64_t start_bit, uint64_t count) {
    if (count == 0ULL) return true;
    uint8_t *buf = (uint8_t *)kmalloc(IPO_FS_BLOCK_SIZE);
    if (!buf) return false;
    const uint64_t bits_per_blk = (uint64_t)IPO_FS_BLOCK_SIZE * 8ULL;
    uint64_t cur = start_bit;
    uint64_t rem = count;
    bool all_ok = true;
    while (rem > 0ULL) {
        uint64_t blk_idx = cur / bits_per_blk;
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
    kfree(buf);
    return all_ok;
}

static inline uint32_t popcount32(uint32_t x) {
    x = x - ((x >> 1) & 0x55555555u);
    x = (x & 0x33333333u) + ((x >> 2) & 0x33333333u);
    return (((x + (x >> 4)) & 0x0F0F0F0Fu) * 0x01010101u) >> 24;
}

uint32_t bitmap_count_set(uint64_t bitmap_start, uint64_t total_bits) {
    if (total_bits == 0) return 0;

    uint64_t total_blocks = (total_bits + (IPO_FS_BLOCK_SIZE * 8) - 1) / (IPO_FS_BLOCK_SIZE * 8);
    uint64_t batch_cap = (total_blocks > 64ULL) ? 64ULL : total_blocks;
    uint8_t *buf = (uint8_t *)kmalloc((size_t)(batch_cap * IPO_FS_BLOCK_SIZE));
    if (!buf) {
        batch_cap = 1ULL;
        buf = (uint8_t *)kmalloc(IPO_FS_BLOCK_SIZE);
        if (!buf) return 0;
    }
    uint32_t count = 0;
    uint64_t bits_in_block = IPO_FS_BLOCK_SIZE * 8;

    for (uint64_t base_b = 0; base_b < total_blocks; base_b += batch_cap) {
        uint64_t n = total_blocks - base_b;
        if (n > batch_cap) n = batch_cap;

        bool ok = (n > 1ULL) ? block_read_multi(bitmap_start + base_b, n, buf)
                             : bitmap_block_io(bitmap_start + base_b, buf, false);
        if (!ok && n > 1ULL) {
            for (uint64_t sub = 0; sub < n; sub++) {
                uint64_t b = base_b + sub;
                if (!bitmap_block_io(bitmap_start + b, buf, false)) continue;
                uint64_t bits_left = total_bits - (b * bits_in_block);
                uint64_t valid_bits = (bits_left < bits_in_block) ? bits_left : bits_in_block;
                uint32_t full_words = (uint32_t)(valid_bits / 32);
                uint32_t rem_bits = (uint32_t)(valid_bits % 32);
                uint32_t *words = (uint32_t *)buf;
                for (uint32_t w = 0; w < full_words; w++) {
                    if (words[w] != 0) count += popcount32(words[w]);
                }
                if (rem_bits > 0) {
                    count += popcount32(words[full_words] & ((1u << rem_bits) - 1u));
                }
            }
            continue;
        }
        if (!ok) continue;

        for (uint64_t sub = 0; sub < n; sub++) {
            uint64_t b = base_b + sub;
            uint64_t bits_left = total_bits - (b * bits_in_block);
            uint64_t valid_bits = (bits_left < bits_in_block) ? bits_left : bits_in_block;

            uint32_t full_words = (uint32_t)(valid_bits / 32);
            uint32_t rem_bits = (uint32_t)(valid_bits % 32);
            uint32_t *words = (uint32_t *)(buf + (size_t)(sub * IPO_FS_BLOCK_SIZE));

            for (uint32_t w = 0; w < full_words; w++) {
                if (words[w] != 0) {
                    count += popcount32(words[w]);
                }
            }

            if (rem_bits > 0) {
                uint32_t mask = (1u << rem_bits) - 1u;
                count += popcount32(words[full_words] & mask);
            }
        }
    }

    kfree(buf);
    return count;
}
