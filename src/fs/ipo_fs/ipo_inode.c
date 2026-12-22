#include <file_system/ipo_fs.h>
#include <memory/kmalloc.h>
#include <string.h>
#include <stdio.h>

#define INODE_SIZE sizeof(struct ipo_inode)
#define INODES_PER_BLOCK (IPO_FS_BLOCK_SIZE / INODE_SIZE)

extern struct ipo_inode_chunk_desc cached_chunk;
extern bool cached_chunk_valid;

static bool chunk_contains_inode(const struct ipo_inode_chunk_desc *c, uint64_t inode_no) {
    if (!c || c->inode_count == 0 || c->inode_count > 64u) return false;
    if (c->start_inode > UINT64_MAX - c->inode_count) return false;
    return inode_no >= c->start_inode && inode_no < c->start_inode + c->inode_count;
}

static bool extent_is_valid(const struct ipo_extent *e) {
    if (!e || e->block_count == 0) return false;
    if (e->logical_block > UINT64_MAX - e->block_count) return false;
    if (e->physical_block < sb.data_blocks_start) return false;
    if (e->physical_block > sb.fs_size_blocks - e->block_count) return false;
    return true;
}

static bool find_dynamic_inode_location(uint64_t inode_no, uint64_t *out_block, uint32_t *out_offset) {
    if (sb.dynamic_chunk_tree == 0) return false;

    if (cached_chunk_valid && chunk_contains_inode(&cached_chunk, inode_no)) {
        uint64_t idx = inode_no - cached_chunk.start_inode;
        *out_block = cached_chunk.table_block + (idx / INODES_PER_BLOCK);
        *out_offset = (uint32_t)((idx % INODES_PER_BLOCK) * INODE_SIZE);
        return true;
    }

    uint64_t curr_node_blk = sb.dynamic_chunk_tree;
    uint64_t steps = 0;
    struct ipo_inode_chunk_node *node = (struct ipo_inode_chunk_node *)kmalloc(IPO_FS_BLOCK_SIZE);
    if (!node) return false;
    while (curr_node_blk != 0 && steps++ < sb.fs_size_blocks) {
        if (curr_node_blk >= sb.fs_size_blocks || !block_read(curr_node_blk, node)) {
            kfree(node);
            return false;
        }

        for (uint32_t i = 0; i < node->count && i < IPO_CHUNK_NODE_CHUNKS; i++) {
            struct ipo_inode_chunk_desc *c = &node->chunks[i];
            if (chunk_contains_inode(c, inode_no)) {
                cached_chunk = *c;
                cached_chunk_valid = true;
                uint64_t idx = inode_no - c->start_inode;
                *out_block = c->table_block + (idx / INODES_PER_BLOCK);
                *out_offset = (uint32_t)((idx % INODES_PER_BLOCK) * INODE_SIZE);
                kfree(node);
                return true;
            }
        }
        curr_node_blk = node->next_node;
    }
    kfree(node);
    return false;
}

static bool locate_inode_slot(uint64_t inode_no, uint64_t *out_block, uint32_t *out_offset) {
    if (inode_no == 0 || inode_no > sb.inode_count) {
        return false;
    }
    if (inode_no <= sb.primary_inodes) {
        uint64_t idx = inode_no - 1;
        *out_block = sb.inode_table_start + (idx / INODES_PER_BLOCK);
        *out_offset = (uint32_t)((idx % INODES_PER_BLOCK) * INODE_SIZE);
        return true;
    }
    return find_dynamic_inode_location(inode_no, out_block, out_offset);
}

bool read_inode(uint64_t inode_no, struct ipo_inode *out) {
    if (!out) return false;
    uint64_t block = 0;
    uint32_t offset = 0;
    if (!locate_inode_slot(inode_no, &block, &offset)) {
        if (inode_no > sb.primary_inodes && inode_no <= sb.inode_count) {
            serial_printf("[ipo_fs] read_inode(%llu) failed: dynamic inode not found in chunks\n", inode_no);
        }
        return false;
    }

    uint8_t *buf = (uint8_t *)kmalloc(IPO_FS_BLOCK_SIZE);
    if (!buf) return false;
    if (!block_read(block, buf)) {
        serial_printf("[ipo_fs] read_inode(%llu) failed: block_read(%llu) failed\n", inode_no, block);
        kfree(buf);
        return false;
    }
    memcpy(out, buf + offset, sizeof(*out));
    kfree(buf);
    return true;
}

bool write_inode(uint64_t inode_no, const struct ipo_inode *in) {
    if (!in) return false;
    uint64_t block = 0;
    uint32_t offset = 0;
    if (!locate_inode_slot(inode_no, &block, &offset)) {
        return false;
    }

    uint8_t *buf = (uint8_t *)kmalloc(IPO_FS_BLOCK_SIZE);
    if (!buf) return false;
    if (!block_read(block, buf)) {
        kfree(buf);
        return false;
    }
    memcpy(buf + offset, in, sizeof(*in));
    bool ok = block_write(block, buf);
    kfree(buf);
    return ok;
}

static int64_t expand_and_allocate_inode(void) {
    uint64_t target_node_blk = 0;
    uint64_t prev_node_blk = 0;
    struct ipo_inode_chunk_node *target_node = (struct ipo_inode_chunk_node *)kmalloc(IPO_FS_BLOCK_SIZE);
    struct ipo_inode_chunk_node *prev_node = (struct ipo_inode_chunk_node *)kmalloc(IPO_FS_BLOCK_SIZE);
    if (!target_node || !prev_node) {
        if (target_node) kfree(target_node);
        if (prev_node) kfree(prev_node);
        ipo_fs_set_last_error(IPO_FS_ERR_NO_SPACE);
        return -1;
    }
    memset(target_node, 0, IPO_FS_BLOCK_SIZE);
    memset(prev_node, 0, IPO_FS_BLOCK_SIZE);

    uint64_t last_chunk_end_ino = (sb.primary_inodes > 0) ? sb.primary_inodes : 0;
    bool created_new_node = false;
    bool need_chain_link = false;

    if (sb.dynamic_chunk_tree == 0) {
        int64_t blk = allocate_block();
        if (blk < 0) {
            ipo_fs_set_last_error(IPO_FS_ERR_NO_SPACE);
            serial_printf("[ipo_fs] Inode expansion FAILED: cannot allocate chunk node (volume full)\n");
            kfree(target_node);
            kfree(prev_node);
            return -1;
        }
        target_node_blk = (uint64_t)blk;
        created_new_node = true;
    } else {
        uint64_t curr = sb.dynamic_chunk_tree;
        uint64_t steps = 0;
        while (curr != 0) {
            if (steps++ >= sb.fs_size_blocks || curr >= sb.fs_size_blocks || !block_read(curr, target_node)) {
                ipo_fs_set_last_error(IPO_FS_ERR_IO);
                kfree(target_node);
                kfree(prev_node);
                return -1;
            }
            if (target_node->count > 0 && target_node->count <= IPO_CHUNK_NODE_CHUNKS) {
                struct ipo_inode_chunk_desc *last_c = &target_node->chunks[target_node->count - 1];
                last_chunk_end_ino = last_c->start_inode + last_c->inode_count - 1;
            }
            prev_node_blk = curr;
            curr = target_node->next_node;
        }
        if (target_node->count < IPO_CHUNK_NODE_CHUNKS) {
            target_node_blk = prev_node_blk;
        } else {
            int64_t blk = allocate_block();
            if (blk < 0) {
                ipo_fs_set_last_error(IPO_FS_ERR_NO_SPACE);
                serial_printf("[ipo_fs] Inode expansion FAILED: cannot allocate chained chunk node (volume full)\n");
                kfree(target_node);
                kfree(prev_node);
                return -1;
            }
            memcpy(prev_node, target_node, IPO_FS_BLOCK_SIZE);
            memset(target_node, 0, IPO_FS_BLOCK_SIZE);
            target_node_blk = (uint64_t)blk;
            created_new_node = true;
            need_chain_link = true;
        }
    }

    /* Allocate table blocks (16 down to 1) before linking the chunk into on-disk metadata */
    uint32_t blocks_to_alloc = 16;
    int64_t table_phys = -1;
    while (blocks_to_alloc >= 1) {
        table_phys = allocate_contiguous_blocks(blocks_to_alloc);
        if (table_phys >= 0) break;
        blocks_to_alloc /= 2;
    }

    if (table_phys < 0) {
        if (created_new_node) {
            free_block(target_node_blk);
        }
        ipo_fs_set_last_error(IPO_FS_ERR_NO_SPACE);
        serial_printf("[ipo_fs] Inode expansion FAILED: no data blocks available for inode table\n");
        kfree(target_node);
        kfree(prev_node);
        return -1;
    }

    uint32_t chunk_inodes = blocks_to_alloc * (uint32_t)INODES_PER_BLOCK;
    uint64_t start_inode = last_chunk_end_ino + 1;

    struct ipo_inode_chunk_desc *desc = &target_node->chunks[target_node->count];
    desc->start_inode = start_inode;
    desc->table_block = (uint64_t)table_phys;
    desc->inode_count = chunk_inodes;
    desc->free_inodes = chunk_inodes - 1;
    desc->bitmap = 1ULL;
    target_node->count++;

    if (!block_write(target_node_blk, target_node)) {
        for (uint32_t b = 0; b < blocks_to_alloc; b++) free_block((uint64_t)table_phys + b);
        if (created_new_node) free_block(target_node_blk);
        ipo_fs_set_last_error(IPO_FS_ERR_IO);
        kfree(target_node);
        kfree(prev_node);
        return -1;
    }

    if (need_chain_link) {
        prev_node->next_node = target_node_blk;
        if (!block_write(prev_node_blk, prev_node)) {
            for (uint32_t b = 0; b < blocks_to_alloc; b++) free_block((uint64_t)table_phys + b);
            free_block(target_node_blk);
            ipo_fs_set_last_error(IPO_FS_ERR_IO);
            kfree(target_node);
            kfree(prev_node);
            return -1;
        }
    }

    uint64_t prev_tree = sb.dynamic_chunk_tree;
    if (sb.dynamic_chunk_tree == 0) {
        sb.dynamic_chunk_tree = target_node_blk;
    }
    sb.dynamic_chunks_count++;
    sb.dynamic_inodes_count += chunk_inodes;
    sb.dynamic_inodes_used++;
    sb.inode_count = sb.primary_inodes + sb.dynamic_inodes_count;

    if (!ipo_fs_write_superblock()) {
        sb.dynamic_chunk_tree = prev_tree;
        sb.dynamic_chunks_count--;
        sb.dynamic_inodes_count -= chunk_inodes;
        sb.dynamic_inodes_used--;
        sb.inode_count = sb.primary_inodes + sb.dynamic_inodes_count;
        if (need_chain_link) {
            prev_node->next_node = 0;
            block_write(prev_node_blk, prev_node);
        } else if (!created_new_node) {
            target_node->count--;
            memset(&target_node->chunks[target_node->count], 0, sizeof(target_node->chunks[0]));
            block_write(target_node_blk, target_node);
        }
        for (uint32_t b = 0; b < blocks_to_alloc; b++) free_block((uint64_t)table_phys + b);
        if (created_new_node) free_block(target_node_blk);
        ipo_fs_set_last_error(IPO_FS_ERR_IO);
        kfree(target_node);
        kfree(prev_node);
        return -1;
    }

    cached_chunk = *desc;
    cached_chunk_valid = true;

    struct ipo_inode zero;
    memset(&zero, 0, sizeof(zero));
    write_inode(start_inode, &zero);

    serial_printf("[ipo_fs] Inode expansion SUCCESS: added chunk (%u inodes, %u blocks, start_ino=%llu, total_inodes=%llu)\n",
                  chunk_inodes, blocks_to_alloc, start_inode, sb.inode_count);

    kfree(target_node);
    kfree(prev_node);
    ipo_fs_set_last_error(IPO_FS_OK);
    return (int64_t)start_inode;
}

int64_t allocate_inode(void) {
    if (sb.inode_count == 0) {
        ipo_fs_set_last_error(IPO_FS_ERR_NOT_MOUNTED);
        return -1;
    }

    /* Try primary inode bitmap */
    if (sb.primary_inodes > 0) {
        uint64_t bitmap_blocks = (sb.primary_inodes + (IPO_FS_BLOCK_SIZE * 8) - 1) / (IPO_FS_BLOCK_SIZE * 8);
        uint8_t *buf = (uint8_t *)kmalloc(IPO_FS_BLOCK_SIZE);
        if (!buf) {
            ipo_fs_set_last_error(IPO_FS_ERR_IO);
            return -1;
        }

        for (uint64_t b = 0; b < bitmap_blocks; b++) {
            uint64_t lba = sb.inode_bitmap_start + b;
            if (!block_read(lba, buf)) continue;

            uint32_t *words = (uint32_t *)buf;
            int num_words = IPO_FS_BLOCK_SIZE / sizeof(uint32_t);

            for (int w = 0; w < num_words; w++) {
                if (words[w] != 0xFFFFFFFFu) {
                    for (int bit = 0; bit < 32; bit++) {
                        if ((words[w] & (1u << bit)) == 0) {
                            uint64_t bit_idx = (b * IPO_FS_BLOCK_SIZE * 8) + (w * 32) + bit;
                            if (bit_idx < sb.primary_inodes) {
                                words[w] |= (1u << bit);
                                if (!block_write(lba, buf)) {
                                    kfree(buf);
                                    ipo_fs_set_last_error(IPO_FS_ERR_IO);
                                    return -1;
                                }
                                kfree(buf);

                                uint64_t ino = bit_idx + 1;
                                struct ipo_inode zero;
                                memset(&zero, 0, sizeof(zero));
                                write_inode(ino, &zero);
                                ipo_fs_set_last_error(IPO_FS_OK);
                                return (int64_t)ino;
                            }
                        }
                    }
                }
            }
        }
        kfree(buf);
    }

    /* Try existing dynamic chunks */
    if (sb.dynamic_chunk_tree != 0) {
        uint64_t curr_node_blk = sb.dynamic_chunk_tree;
        uint64_t steps = 0;
        struct ipo_inode_chunk_node *node = (struct ipo_inode_chunk_node *)kmalloc(IPO_FS_BLOCK_SIZE);
        if (node) {
            while (curr_node_blk != 0 && steps++ < sb.fs_size_blocks) {
                if (curr_node_blk >= sb.fs_size_blocks || !block_read(curr_node_blk, node)) break;

                for (uint32_t i = 0; i < node->count && i < IPO_CHUNK_NODE_CHUNKS; i++) {
                    struct ipo_inode_chunk_desc *c = &node->chunks[i];
                    if (c->free_inodes > 0 && c->inode_count <= 64u) {
                        for (uint32_t bit = 0; bit < c->inode_count; bit++) {
                            if ((c->bitmap & (1ULL << bit)) == 0) {
                                c->bitmap |= (1ULL << bit);
                                c->free_inodes--;
                                if (!block_write(curr_node_blk, node)) {
                                    kfree(node);
                                    ipo_fs_set_last_error(IPO_FS_ERR_IO);
                                    return -1;
                                }
                                if (cached_chunk_valid && cached_chunk.start_inode == c->start_inode) {
                                    cached_chunk = *c;
                                }
                                sb.dynamic_inodes_used++;
                                if (!ipo_fs_write_superblock()) {
                                    c->bitmap &= ~(1ULL << bit);
                                    c->free_inodes++;
                                    sb.dynamic_inodes_used--;
                                    (void)block_write(curr_node_blk, node);
                                    kfree(node);
                                    ipo_fs_set_last_error(IPO_FS_ERR_IO);
                                    return -1;
                                }

                                uint64_t ino = c->start_inode + bit;
                                kfree(node);
                                struct ipo_inode zero;
                                memset(&zero, 0, sizeof(zero));
                                if (!write_inode(ino, &zero)) {
                                    ipo_fs_set_last_error(IPO_FS_ERR_IO);
                                    return -1;
                                }
                                ipo_fs_set_last_error(IPO_FS_OK);
                                return (int64_t)ino;
                            }
                        }
                    }
                }
                curr_node_blk = node->next_node;
            }
            kfree(node);
        }
    }

    /* Primary and existing chunks full: expand chunk tree */
    return expand_and_allocate_inode();
}

static void free_extent_blocks(const struct ipo_extent *ext) {
    if (ext->block_count == 0 || ext->physical_block == 0) return;
    (void)free_blocks_range(ext->physical_block, ext->block_count);
}

static bool check_inode_allocated(uint64_t inode_no) {
    if (inode_no == 0 || inode_no > sb.inode_count) return false;
    if (inode_no <= sb.primary_inodes) {
        return bitmap_get(sb.inode_bitmap_start, inode_no - 1);
    }
    uint64_t curr_node_blk = sb.dynamic_chunk_tree;
    uint64_t steps = 0;
    struct ipo_inode_chunk_node *node = (struct ipo_inode_chunk_node *)kmalloc(IPO_FS_BLOCK_SIZE);
    if (!node) return false;
    while (curr_node_blk != 0 && steps++ < sb.fs_size_blocks) {
        if (curr_node_blk >= sb.fs_size_blocks || !block_read(curr_node_blk, node)) break;
        for (uint32_t i = 0; i < node->count && i < IPO_CHUNK_NODE_CHUNKS; i++) {
            const struct ipo_inode_chunk_desc *c = &node->chunks[i];
            if (chunk_contains_inode(c, inode_no)) {
                uint32_t bit = (uint32_t)(inode_no - c->start_inode);
                bool used = (c->bitmap & (1ULL << bit)) != 0;
                kfree(node);
                return used;
            }
        }
        curr_node_blk = node->next_node;
    }
    kfree(node);
    return false;
}

bool free_inode(uint64_t inode_no) {
    if (!check_inode_allocated(inode_no)) return false;
    struct ipo_inode inode;
    if (!read_inode(inode_no, &inode)) return false;

    /* Free inline extents and chained extent nodes */
    for (uint32_t i = 0; i < IPO_INODE_EXTENTS; i++) {
        free_extent_blocks(ipo_inode_extent_at(&inode, i));
    }

    uint64_t curr_node_blk = inode.next_extent_node;
    uint64_t est = 0;
    struct ipo_extent_node *enode = (struct ipo_extent_node *)kmalloc(IPO_FS_BLOCK_SIZE);
    while (curr_node_blk != 0 && enode && est++ < sb.fs_size_blocks) {
        if (curr_node_blk >= sb.fs_size_blocks || !block_read(curr_node_blk, enode)) break;
        for (uint32_t i = 0; i < enode->count && i < IPO_EXTENT_NODE_EXTENTS; i++) {
            free_extent_blocks(&enode->extents[i]);
        }
        uint64_t next_blk = enode->next_node;
        free_block(curr_node_blk);
        curr_node_blk = next_blk;
    }
    if (enode) kfree(enode);

    memset(&inode, 0, sizeof(inode));
    (void)write_inode(inode_no, &inode);

    if (inode_no <= sb.primary_inodes) {
        (void)bitmap_set(sb.inode_bitmap_start, inode_no - 1, false);
    } else {
        uint64_t curr_chunk_blk = sb.dynamic_chunk_tree;
        uint64_t csteps = 0;
        struct ipo_inode_chunk_node *node = (struct ipo_inode_chunk_node *)kmalloc(IPO_FS_BLOCK_SIZE);
        bool found = false;
        while (curr_chunk_blk != 0 && node && csteps++ < sb.fs_size_blocks) {
            if (curr_chunk_blk >= sb.fs_size_blocks || !block_read(curr_chunk_blk, node)) break;

            for (uint32_t i = 0; i < node->count && i < IPO_CHUNK_NODE_CHUNKS; i++) {
                struct ipo_inode_chunk_desc *c = &node->chunks[i];
                if (chunk_contains_inode(c, inode_no)) {
                    uint32_t bit = (uint32_t)(inode_no - c->start_inode);
                    if (c->bitmap & (1ULL << bit)) {
                        c->bitmap &= ~(1ULL << bit);
                        c->free_inodes++;
                        (void)block_write(curr_chunk_blk, node);
                        if (cached_chunk_valid && cached_chunk.start_inode == c->start_inode) {
                            cached_chunk = *c;
                        }
                    }
                    found = true;
                    break;
                }
            }
            if (found) break;
            curr_chunk_blk = node->next_node;
        }
        if (node) kfree(node);

        if (found && sb.dynamic_inodes_used > 0) {
            sb.dynamic_inodes_used--;
            (void)ipo_fs_write_superblock();
        }
    }

    return true;
}

int64_t get_contiguous_data_blocks_for_inode(struct ipo_inode *inode, uint64_t logical_index, uint64_t *out_count) {
    if (!inode) return -1;
    if (out_count) *out_count = 1;
    uint64_t next_ext_logical = UINT64_MAX;

    /* Search inline extents, then chained nodes */
    for (uint32_t i = 0; i < IPO_INODE_EXTENTS; i++) {
        struct ipo_extent *e = ipo_inode_extent_at(inode, i);
        if (extent_is_valid(e)) {
            if (logical_index >= e->logical_block && logical_index < e->logical_block + e->block_count) {
                uint64_t offset_in_ext = logical_index - e->logical_block;
                if (out_count) *out_count = e->block_count - offset_in_ext;
                return (int64_t)(e->physical_block + offset_in_ext);
            }
            if (e->logical_block > logical_index && e->logical_block < next_ext_logical) {
                next_ext_logical = e->logical_block;
            }
        }
    }

    uint64_t curr_node_blk = inode->next_extent_node;
    uint64_t steps = 0;
    struct ipo_extent_node *enode = (curr_node_blk != 0) ? (struct ipo_extent_node *)kmalloc(IPO_FS_BLOCK_SIZE) : NULL;
    while (curr_node_blk != 0 && enode && steps++ < sb.fs_size_blocks) {
        if (curr_node_blk >= sb.fs_size_blocks || !block_read(curr_node_blk, enode)) break;

        for (uint32_t i = 0; i < enode->count && i < IPO_EXTENT_NODE_EXTENTS; i++) {
            struct ipo_extent *e = &enode->extents[i];
            if (extent_is_valid(e)) {
                if (logical_index >= e->logical_block && logical_index < e->logical_block + e->block_count) {
                    uint64_t offset_in_ext = logical_index - e->logical_block;
                    if (out_count) *out_count = e->block_count - offset_in_ext;
                    kfree(enode);
                    return (int64_t)(e->physical_block + offset_in_ext);
                }
                if (e->logical_block > logical_index && e->logical_block < next_ext_logical) {
                    next_ext_logical = e->logical_block;
                }
            }
        }
        curr_node_blk = enode->next_node;
    }
    if (enode) kfree(enode);

    if (out_count) {
        *out_count = (next_ext_logical != UINT64_MAX) ? (next_ext_logical - logical_index) : UINT64_MAX;
    }
    return -1;
}

static bool inode_append_extent(struct ipo_inode *inode, uint64_t logical_index,
                                uint64_t phys_start, uint32_t block_count) {
    if (!inode || block_count == 0) return false;

    uint64_t curr_node_blk = inode->next_extent_node;
    uint64_t last_node_blk = 0;
    struct ipo_extent_node *last_enode = (struct ipo_extent_node *)kmalloc(IPO_FS_BLOCK_SIZE);
    struct ipo_extent_node *enode = (struct ipo_extent_node *)kmalloc(IPO_FS_BLOCK_SIZE);
    if (!last_enode || !enode) {
        if (last_enode) kfree(last_enode);
        if (enode) kfree(enode);
        return false;
    }
    memset(last_enode, 0, IPO_FS_BLOCK_SIZE);

    uint64_t steps = 0;
    while (curr_node_blk != 0) {
        if (steps++ >= sb.fs_size_blocks || curr_node_blk >= sb.fs_size_blocks || !block_read(curr_node_blk, enode)) {
            kfree(last_enode);
            kfree(enode);
            return false;
        }

        last_node_blk = curr_node_blk;
        memcpy(last_enode, enode, IPO_FS_BLOCK_SIZE);
        curr_node_blk = enode->next_node;
    }

    /* Coalesce with an adjacent inline extent if possible */
    for (uint32_t i = 0; i < IPO_INODE_EXTENTS; i++) {
        struct ipo_extent *e = ipo_inode_extent_at(inode, i);
        if (e->block_count > 0 &&
            e->block_count <= UINT32_MAX - block_count &&
            e->logical_block <= UINT64_MAX - e->block_count &&
            e->physical_block <= UINT64_MAX - e->block_count &&
            e->logical_block + e->block_count == logical_index &&
            e->physical_block + e->block_count == phys_start) {
            e->block_count += block_count;
            kfree(last_enode);
            kfree(enode);
            return true;
        }
    }

    for (uint32_t i = 0; i < IPO_INODE_EXTENTS; i++) {
        struct ipo_extent *e = ipo_inode_extent_at(inode, i);
        if (e->block_count == 0) {
            e->logical_block = logical_index;
            e->physical_block = phys_start;
            e->block_count = block_count;
            e->flags = 0;
            kfree(last_enode);
            kfree(enode);
            return true;
        }
    }

    /* Try extending or appending to the tail extent node (bounds-check count!) */
    if (last_node_blk != 0 && last_enode->count > 0 && last_enode->count <= IPO_EXTENT_NODE_EXTENTS) {
        struct ipo_extent *last_e = &last_enode->extents[last_enode->count - 1];
        if (last_e->block_count <= UINT32_MAX - block_count &&
            last_e->logical_block <= UINT64_MAX - last_e->block_count &&
            last_e->physical_block <= UINT64_MAX - last_e->block_count &&
            last_e->logical_block + last_e->block_count == logical_index &&
            last_e->physical_block + last_e->block_count == phys_start) {
            last_e->block_count += block_count;
            if (!block_write(last_node_blk, last_enode)) {
                last_e->block_count -= block_count;
                kfree(last_enode);
                kfree(enode);
                return false;
            }
            kfree(last_enode);
            kfree(enode);
            return true;
        }

        if (last_enode->count < IPO_EXTENT_NODE_EXTENTS) {
            struct ipo_extent *new_e = &last_enode->extents[last_enode->count++];
            new_e->logical_block = logical_index;
            new_e->physical_block = phys_start;
            new_e->block_count = block_count;
            new_e->flags = 0;
            if (!block_write(last_node_blk, last_enode)) {
                last_enode->count--;
                kfree(last_enode);
                kfree(enode);
                return false;
            }
            kfree(last_enode);
            kfree(enode);
            return true;
        }
    }

    int64_t new_node_blk = allocate_block();
    if (new_node_blk < 0) {
        kfree(last_enode);
        kfree(enode);
        return false;
    }

    memset(enode, 0, IPO_FS_BLOCK_SIZE);
    enode->count = 1;
    enode->next_node = 0;
    enode->extents[0].logical_block = logical_index;
    enode->extents[0].physical_block = phys_start;
    enode->extents[0].block_count = block_count;
    enode->extents[0].flags = 0;
    if (!block_write((uint64_t)new_node_blk, enode)) {
        free_block((uint64_t)new_node_blk);
        kfree(last_enode);
        kfree(enode);
        return false;
    }

    if (last_node_blk != 0) {
        last_enode->next_node = (uint64_t)new_node_blk;
        if (!block_write(last_node_blk, last_enode)) {
            free_block((uint64_t)new_node_blk);
            kfree(last_enode);
            kfree(enode);
            return false;
        }
    } else {
        inode->next_extent_node = (uint64_t)new_node_blk;
    }

    kfree(last_enode);
    kfree(enode);
    return true;
}

int64_t get_data_block_for_inode(struct ipo_inode *inode, uint64_t logical_index, bool alloc) {
    int64_t existing = get_contiguous_data_blocks_for_inode(inode, logical_index, NULL);
    if (existing >= 0) return existing;
    if (!alloc) return -1;

    int64_t new_phys = allocate_block();
    if (new_phys < 0) return -1;
    if (!inode_append_extent(inode, logical_index, (uint64_t)new_phys, 1)) {
        free_block((uint64_t)new_phys);
        return -1;
    }
    return new_phys;
}

static void zero_inode_block_tail(struct ipo_inode *inode, uint64_t byte_size) {
    if (!inode || (byte_size % IPO_FS_BLOCK_SIZE) == 0) return;
    uint64_t tail_blk = byte_size / IPO_FS_BLOCK_SIZE;
    int64_t phys = get_contiguous_data_blocks_for_inode(inode, tail_blk, NULL);
    if (phys < 0) return;
    uint8_t *buf = (uint8_t *)kmalloc(IPO_FS_BLOCK_SIZE);
    if (!buf) return;
    if (block_read((uint64_t)phys, buf)) {
        uint32_t off = (uint32_t)(byte_size % IPO_FS_BLOCK_SIZE);
        memset(buf + off, 0, IPO_FS_BLOCK_SIZE - off);
        block_write((uint64_t)phys, buf);
    }
    kfree(buf);
}

int inode_read_bytes(struct ipo_inode *inode, void *buffer, uint32_t size, uint64_t offset) {
    if (!inode || !buffer || size == 0) return 0;
    if (offset >= inode->size) return 0;
    if ((uint64_t)size > inode->size - offset) size = (uint32_t)(inode->size - offset);

    uint64_t first_block = offset / IPO_FS_BLOCK_SIZE;
    uint64_t last_block = (offset + size - 1) / IPO_FS_BLOCK_SIZE;
    uint8_t *tmp = NULL;
    uint32_t copied = 0;

    uint64_t b = first_block;
    while (b <= last_block && copied < size) {
        uint64_t max_contig = 1;
        int64_t phys = get_contiguous_data_blocks_for_inode(inode, b, &max_contig);

        uint64_t blocks_remaining = last_block - b + 1;
        if (max_contig > blocks_remaining) max_contig = blocks_remaining;

        uint32_t block_offset = (b == first_block) ? (uint32_t)(offset % IPO_FS_BLOCK_SIZE) : 0u;

        if (phys < 0) {
            if (block_offset != 0) {
                uint32_t tozero = IPO_FS_BLOCK_SIZE - block_offset;
                if (tozero > size - copied) tozero = size - copied;
                memset((uint8_t *)buffer + copied, 0, tozero);
                copied += tozero;
                b++;
                continue;
            }
            uint64_t hole_bytes = max_contig * IPO_FS_BLOCK_SIZE;
            if (hole_bytes > (uint64_t)(size - copied)) {
                hole_bytes = (uint64_t)(size - copied);
            }
            uint32_t tozero = (uint32_t)hole_bytes;
            memset((uint8_t *)buffer + copied, 0, tozero);
            copied += tozero;
            b += (hole_bytes + IPO_FS_BLOCK_SIZE - 1) / IPO_FS_BLOCK_SIZE;
            continue;
        }

        if (block_offset != 0) {
            if (!tmp) {
                tmp = (uint8_t *)kmalloc(IPO_FS_BLOCK_SIZE);
                if (!tmp) break;
            }
            if (!block_read((uint64_t)phys, tmp)) break;
            uint32_t tocopy = IPO_FS_BLOCK_SIZE - block_offset;
            if (tocopy > size - copied) tocopy = size - copied;
            memcpy((uint8_t *)buffer + copied, tmp + block_offset, tocopy);
            copied += tocopy;
            b++;
            continue;
        }

        uint64_t full_blocks = (size - copied) / IPO_FS_BLOCK_SIZE;
        uint64_t batch_blocks = (max_contig < full_blocks) ? max_contig : full_blocks;

        if (batch_blocks > 0) {
            if (!block_read_multi((uint64_t)phys, batch_blocks, (uint8_t *)buffer + copied)) {
                break;
            }
            copied += (uint32_t)(batch_blocks * IPO_FS_BLOCK_SIZE);
            b += batch_blocks;
            continue;
        }

        if (!tmp) {
            tmp = (uint8_t *)kmalloc(IPO_FS_BLOCK_SIZE);
            if (!tmp) break;
        }
        if (!block_read((uint64_t)phys, tmp)) break;
        uint32_t tocopy = size - copied;
        if (tocopy > IPO_FS_BLOCK_SIZE) tocopy = IPO_FS_BLOCK_SIZE;
        memcpy((uint8_t *)buffer + copied, tmp, tocopy);
        copied += tocopy;
        b++;
    }
    if (tmp) kfree(tmp);
    return (int)copied;
}

int inode_write_bytes(uint64_t inode_no, struct ipo_inode *inode, const void *buffer, uint32_t size, uint64_t offset) {
    if (!inode || !buffer || size == 0) return 0;
    if (offset > UINT64_MAX - (uint64_t)size) return 0;
    if (offset > inode->size && (inode->size % IPO_FS_BLOCK_SIZE) != 0) {
        zero_inode_block_tail(inode, inode->size);
    }

    uint64_t first_block = offset / IPO_FS_BLOCK_SIZE;
    uint64_t last_block = (offset + size - 1) / IPO_FS_BLOCK_SIZE;
    uint8_t *tmp = (uint8_t *)kmalloc(IPO_FS_BLOCK_SIZE);
    if (!tmp) return 0;
    uint32_t written = 0;
    bool inode_dirty = false;

    for (uint64_t b = first_block; b <= last_block; b++) {
        uint64_t contig = 1;
        int64_t existing = get_contiguous_data_blocks_for_inode(inode, b, &contig);
        uint32_t block_offset = (b == first_block) ? (uint32_t)(offset % IPO_FS_BLOCK_SIZE) : 0u;
        uint32_t rem = size - written;

        if (block_offset == 0 && rem >= IPO_FS_BLOCK_SIZE) {
            uint32_t chunk = rem / IPO_FS_BLOCK_SIZE;
            if (existing >= 0) {
                if ((uint64_t)chunk > contig) chunk = (uint32_t)contig;
                if (!block_write_multi((uint64_t)existing, (uint64_t)chunk, (const uint8_t *)buffer + written)) {
                    break;
                }
                written += chunk * IPO_FS_BLOCK_SIZE;
                b += (uint64_t)chunk - 1u;
                continue;
            }

            if ((uint64_t)chunk > contig) chunk = (uint32_t)contig;
            int64_t phys = -1;
            uint32_t try_cnt = chunk;
            while (try_cnt >= 1u) {
                phys = allocate_contiguous_blocks_unzeroed(try_cnt);
                if (phys >= 0) break;
                if (try_cnt == 1u) break;
                try_cnt /= 2u;
            }
            if (phys < 0) break;
            if (!block_write_multi((uint64_t)phys, (uint64_t)try_cnt, (const uint8_t *)buffer + written)) {
                for (uint32_t k = 0; k < try_cnt; k++) {
                    free_block((uint64_t)phys + k);
                }
                break;
            }
            if (!inode_append_extent(inode, b, (uint64_t)phys, try_cnt)) {
                for (uint32_t k = 0; k < try_cnt; k++) {
                    free_block((uint64_t)phys + k);
                }
                break;
            }
            inode_dirty = true;
            written += try_cnt * IPO_FS_BLOCK_SIZE;
            b += (uint64_t)try_cnt - 1u;
            continue;
        }

        int64_t phys = existing;
        if (phys < 0) {
            phys = get_data_block_for_inode(inode, b, true);
            if (phys < 0) break;
            inode_dirty = true;
        }
        uint32_t towrite = IPO_FS_BLOCK_SIZE - block_offset;
        if (towrite > rem) towrite = rem;

        if (block_offset != 0 || towrite < IPO_FS_BLOCK_SIZE) {
            if (existing < 0) {
                memset(tmp, 0, IPO_FS_BLOCK_SIZE);
            } else if (!block_read((uint64_t)phys, tmp)) {
                break;
            }
        }
        memcpy(tmp + block_offset, (const uint8_t *)buffer + written, towrite);
        if (!block_write((uint64_t)phys, tmp)) break;
        written += towrite;
    }

    kfree(tmp);
    if (offset + (uint64_t)written > inode->size) {
        inode->size = offset + (uint64_t)written;
        inode_dirty = true;
    }
    if ((written > 0 || inode_dirty) && inode_no > 0) {
        write_inode(inode_no, inode);
    }
    return (int)written;
}

static void trim_extent_to_blocks(struct ipo_extent *e, uint64_t keep_blocks) {
    if (!e || e->block_count == 0) return;
    uint64_t end = e->logical_block + e->block_count;
    if (end <= keep_blocks) return;

    if (e->logical_block >= keep_blocks) {
        free_extent_blocks(e);
        memset(e, 0, sizeof(*e));
        return;
    }

    uint32_t keep_cnt = (uint32_t)(keep_blocks - e->logical_block);
    for (uint32_t b = keep_cnt; b < e->block_count; b++) {
        free_block(e->physical_block + b);
    }
    e->block_count = keep_cnt;
}

bool inode_truncate_blocks(uint64_t inode_no, struct ipo_inode *inode, uint64_t new_size) {
    if (!inode) return false;
    uint64_t old_size = inode->size;
    if (new_size > old_size && (old_size % IPO_FS_BLOCK_SIZE) != 0) {
        zero_inode_block_tail(inode, old_size);
    }
    uint64_t keep_blocks = (new_size == 0) ? 0 :
        ((new_size > UINT64_MAX - (IPO_FS_BLOCK_SIZE - 1u))
             ? ((UINT64_MAX / IPO_FS_BLOCK_SIZE) + 1ULL)
             : ((new_size + IPO_FS_BLOCK_SIZE - 1u) / IPO_FS_BLOCK_SIZE));

    for (uint32_t i = 0; i < IPO_INODE_EXTENTS; i++) {
        trim_extent_to_blocks(ipo_inode_extent_at(inode, i), keep_blocks);
    }

    uint64_t curr_node_blk = inode->next_extent_node;
    uint64_t prev_node_blk = 0;
    uint64_t steps = 0;
    struct ipo_extent_node *prev_enode = (curr_node_blk != 0) ? (struct ipo_extent_node *)kmalloc(IPO_FS_BLOCK_SIZE) : NULL;
    struct ipo_extent_node *enode = (curr_node_blk != 0) ? (struct ipo_extent_node *)kmalloc(IPO_FS_BLOCK_SIZE) : NULL;
    if (curr_node_blk != 0 && (!prev_enode || !enode)) {
        if (prev_enode) kfree(prev_enode);
        if (enode) kfree(enode);
        return false;
    }
    if (prev_enode) memset(prev_enode, 0, IPO_FS_BLOCK_SIZE);

    while (curr_node_blk != 0 && steps++ < sb.fs_size_blocks) {
        if (curr_node_blk >= sb.fs_size_blocks || !block_read(curr_node_blk, enode)) {
            kfree(prev_enode);
            kfree(enode);
            return false;
        }
        uint64_t next_blk = enode->next_node;

        uint32_t live = 0;
        for (uint32_t i = 0; i < enode->count && i < IPO_EXTENT_NODE_EXTENTS; i++) {
            trim_extent_to_blocks(&enode->extents[i], keep_blocks);
            if (enode->extents[i].block_count > 0) {
                if (live != i) {
                    enode->extents[live] = enode->extents[i];
                    memset(&enode->extents[i], 0, sizeof(enode->extents[i]));
                }
                live++;
            }
        }
        enode->count = live;

        if (live == 0) {
            if (prev_node_blk == 0) {
                inode->next_extent_node = next_blk;
            } else {
                prev_enode->next_node = next_blk;
                block_write(prev_node_blk, prev_enode);
            }
            free_block(curr_node_blk);
        } else {
            block_write(curr_node_blk, enode);
            prev_node_blk = curr_node_blk;
            memcpy(prev_enode, enode, IPO_FS_BLOCK_SIZE);
        }
        curr_node_blk = next_blk;
    }
    if (prev_enode) kfree(prev_enode);
    if (enode) kfree(enode);

    if (new_size < old_size && (new_size % IPO_FS_BLOCK_SIZE) != 0) {
        zero_inode_block_tail(inode, new_size);
    }

    inode->size = new_size;
    if (inode_no > 0) {
        return write_inode(inode_no, inode);
    }
    return true;
}
