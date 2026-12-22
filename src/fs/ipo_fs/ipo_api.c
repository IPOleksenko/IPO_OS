#include <file_system/ipo_fs.h>
#include <storage/storage_pool.h>
#include <driver/storage/block_dev.h>
#include <driver/ata/ata.h>
#include <kernel/process.h>
#include <kernel/smp.h>
#include <string.h>
#include <stdio.h>
#include <memory/kmalloc.h>

static volatile uint64_t s_fs_owner_token = 0ULL;
static volatile int32_t  s_fs_lock_depth = 0;

static uint64_t ipo_fs_owner_token(void) {
    process_thread_t *th = process_get_current_thread();
    if (th != NULL) {
        return (uint64_t)(uintptr_t)th;
    }
    return (uint64_t)(smp_get_current_cpu_id() + 1u);
}

bool ipo_fs_is_locked(void) {
    return __atomic_load_n(&s_fs_owner_token, __ATOMIC_ACQUIRE) == ipo_fs_owner_token();
}

void ipo_fs_force_unlock_self(void) {
    uint64_t token = ipo_fs_owner_token();
    if (__atomic_load_n(&s_fs_owner_token, __ATOMIC_ACQUIRE) == token) {
        __atomic_store_n(&s_fs_lock_depth, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_fs_owner_token, 0ULL, __ATOMIC_RELEASE);
    }
}

void ipo_fs_lock(void) {
    uint64_t token = ipo_fs_owner_token();
    for (;;) {
        ipo_reg_t flags = irq_save();
        if (__atomic_load_n(&s_fs_owner_token, __ATOMIC_ACQUIRE) == token) {
            __atomic_add_fetch(&s_fs_lock_depth, 1, __ATOMIC_RELAXED);
            irq_restore(flags);
            return;
        }
        uint64_t expected = 0ULL;
        if (__atomic_compare_exchange_n(&s_fs_owner_token, &expected, token,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&s_fs_lock_depth, 1, __ATOMIC_RELEASE);
            irq_restore(flags);
            return;
        }
        irq_restore(flags);
        if ((flags & 0x200u) != 0u && process_get_current_thread() != NULL) {
            process_yield_kernel();
        } else {
            arch_cpu_pause();
        }
    }
}

void ipo_fs_unlock(void) {
    ipo_reg_t flags = irq_save();
    uint64_t token = ipo_fs_owner_token();
    if (__atomic_load_n(&s_fs_owner_token, __ATOMIC_ACQUIRE) == token) {
        int32_t depth = __atomic_sub_fetch(&s_fs_lock_depth, 1, __ATOMIC_ACQ_REL);
        if (depth <= 0) {
            __atomic_store_n(&s_fs_lock_depth, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_fs_owner_token, 0ULL, __ATOMIC_RELEASE);
        }
    }
    irq_restore(flags);
}

bool ipo_fs_try_lock(void) {
    ipo_reg_t flags = irq_save();
    uint64_t token = ipo_fs_owner_token();
    if (__atomic_load_n(&s_fs_owner_token, __ATOMIC_ACQUIRE) == token) {
        __atomic_add_fetch(&s_fs_lock_depth, 1, __ATOMIC_RELAXED);
        irq_restore(flags);
        return true;
    }
    uint64_t expected = 0ULL;
    if (__atomic_compare_exchange_n(&s_fs_owner_token, &expected, token,
                                    false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&s_fs_lock_depth, 1, __ATOMIC_RELEASE);
        irq_restore(flags);
        return true;
    }
    irq_restore(flags);
    return false;
}

extern struct ipo_inode_chunk_desc cached_chunk;
extern bool cached_chunk_valid;

static bool write_dir_dots(uint64_t inode_no, uint64_t parent, uint64_t block) {
    uint8_t *buf = (uint8_t *)kmalloc(IPO_FS_BLOCK_SIZE);
    if (!buf) return false;
    memset(buf, 0, IPO_FS_BLOCK_SIZE);

    /* "." and ".." occupy fixed 20-byte records at offsets 0 and 20 */
    struct ipo_dir_entry d1;
    memset(&d1, 0, sizeof(d1));
    dir_entry_set_inode(&d1, inode_no);
    d1.rec_len = 20;
    d1.name_len = 1;
    d1.type = IPO_INODE_TYPE_DIR;
    memcpy(buf, &d1, sizeof(d1));
    memcpy(buf + sizeof(d1), ".\0\0\0", 4);

    struct ipo_dir_entry d2;
    memset(&d2, 0, sizeof(d2));
    dir_entry_set_inode(&d2, parent);
    d2.rec_len = 20;
    d2.name_len = 2;
    d2.type = IPO_INODE_TYPE_DIR;
    memcpy(buf + 20, &d2, sizeof(d2));
    memcpy(buf + 20 + sizeof(d2), "..\0\0", 4);

    bool ok = block_write(block, buf);
    kfree(buf);
    return ok;
}

bool ipo_fs_write_superblock(void) {
    uint8_t *buf = (uint8_t *)kmalloc(IPO_FS_BLOCK_SIZE);
    if (!buf) return false;
    memset(buf, 0, IPO_FS_BLOCK_SIZE);
    memcpy(buf, &sb, sizeof(sb) <= IPO_FS_BLOCK_SIZE ? sizeof(sb) : IPO_FS_BLOCK_SIZE);
    bool ok = block_write(0, buf);
    kfree(buf);
    return ok;
}

static bool setup_dir_inode(uint64_t ino, uint64_t parent, uint32_t mode) {
    int64_t blk = allocate_block();
    if (blk < 0) return false;
    if (!write_dir_dots(ino, parent, (uint64_t)blk)) {
        free_block((uint64_t)blk);
        return false;
    }

    struct ipo_inode dir;
    memset(&dir, 0, sizeof(dir));
    dir.mode = mode;
    dir.links_count = 2;
    dir.size = 40;
    dir.extent0.logical_block = 0;
    dir.extent0.physical_block = (uint64_t)blk;
    dir.extent0.block_count = 1;

    if (!write_inode(ino, &dir)) {
        free_block((uint64_t)blk);
        return false;
    }
    return true;
}

typedef struct {
    uint64_t done_blocks;
    uint64_t total_blocks;
    uint32_t next_pct;
} ipo_format_progress_t;

static void ipo_format_log_progress(ipo_format_progress_t *prog, const char *stage, bool force) {
    if (!prog || prog->total_blocks == 0) return;
    uint32_t pct = (uint32_t)((prog->done_blocks * 100ULL) / prog->total_blocks);
    if (pct > 100u) pct = 100u;
    if (!force && pct < prog->next_pct) return;

    uint64_t remaining = (prog->total_blocks > prog->done_blocks)
        ? (prog->total_blocks - prog->done_blocks) : 0ULL;
    printf("[ipo_fs] Format %u%%: formatted=%u blocks, remaining=%u blocks (%s)\n",
           pct, (uint32_t)prog->done_blocks, (uint32_t)remaining, stage ? stage : "metadata");
    while (prog->next_pct <= pct) {
        prog->next_pct += 10u;
    }
}

static bool zero_blocks(uint64_t start_block, uint64_t num_blocks,
                        ipo_format_progress_t *prog, const char *stage) {
    if (num_blocks == 0ULL) return storage_pool_flush();
    /* Scale temporary staging buffer from available heap RAM (at least 1 block, capped at num_blocks). */
    uint64_t max_buf_blocks = 1024ULL;
    kmalloc_stats_t ks;
    memset(&ks, 0, sizeof(ks));
    kmalloc_get_stats(&ks);
    if (ks.free_bytes > (16u * 1024u * 1024u)) {
        uint64_t dyn = ((uint64_t)ks.free_bytes / 16ULL) / IPO_FS_BLOCK_SIZE;
        if (dyn > max_buf_blocks) max_buf_blocks = dyn;
    }
    uint64_t chunk_blocks = (num_blocks < max_buf_blocks) ? num_blocks : max_buf_blocks;
    uint8_t *zero_chunk = NULL;
    while (chunk_blocks >= 1ULL) {
        if (chunk_blocks <= (uint64_t)(SIZE_MAX / IPO_FS_BLOCK_SIZE)) {
            zero_chunk = (uint8_t *)kmalloc((size_t)chunk_blocks * IPO_FS_BLOCK_SIZE);
            if (zero_chunk) break;
        }
        if (chunk_blocks == 1ULL) break;
        chunk_blocks /= 2ULL;
    }
    if (!zero_chunk) return false;
    memset(zero_chunk, 0, (size_t)chunk_blocks * IPO_FS_BLOCK_SIZE);
    uint64_t remaining = num_blocks;
    uint64_t curr = start_block;
    while (remaining > 0ULL) {
        uint64_t chunk = (remaining > chunk_blocks) ? chunk_blocks : remaining;
        if (!storage_pool_write_raw(fs_start_lba + curr, chunk, zero_chunk)) {
            kfree(zero_chunk);
            return false;
        }
        curr += chunk;
        remaining -= chunk;
        if (prog) {
            prog->done_blocks += chunk;
            ipo_format_log_progress(prog, stage, false);
        }
    }
    kfree(zero_chunk);
    return storage_pool_flush();
}

bool ipo_fs_format(uint64_t disk_start_lba, uint64_t total_blocks, uint64_t total_inodes) {
    if (total_blocks < 10) { printf("ipo_fs_format: too few blocks\n"); return false; }
    if (total_inodes == 0) total_inodes = 1;
    if (total_inodes > 0xFFFFFFFFULL ||
        total_inodes > (UINT64_MAX - IPO_FS_BLOCK_SIZE) / sizeof(struct ipo_inode)) {
        printf("ipo_fs_format: inode count overflow\n");
        return false;
    }

    uint64_t inode_table_blocks = (total_inodes * sizeof(struct ipo_inode) + IPO_FS_BLOCK_SIZE - 1) / IPO_FS_BLOCK_SIZE;
    uint64_t inode_bitmap_blocks = (total_inodes + IPO_FS_BLOCK_SIZE * 8 - 1) / (IPO_FS_BLOCK_SIZE * 8);
    uint64_t block_bitmap_blocks = 1;
    uint64_t data_blocks = 0;
    for (;;) {
        uint64_t meta_blocks = 1 + inode_bitmap_blocks + block_bitmap_blocks + inode_table_blocks;
        if (total_blocks <= meta_blocks) {
            printf("ipo_fs_format: not enough data blocks computed\n");
            return false;
        }
        data_blocks = total_blocks - meta_blocks;
        uint64_t nb = (data_blocks + IPO_FS_BLOCK_SIZE * 8 - 1) / (IPO_FS_BLOCK_SIZE * 8);
        if (nb == 0) nb = 1;
        if (nb == block_bitmap_blocks) break;
        block_bitmap_blocks = nb;
    }
    uint64_t meta_blocks = 1 + inode_bitmap_blocks + block_bitmap_blocks + inode_table_blocks;
    if (total_blocks <= meta_blocks) {
        printf("ipo_fs_format: not enough data blocks computed\n");
        return false;
    }

    struct ipo_superblock s;
    memset(&s, 0, sizeof(s));
    memcpy(&s.magic, IPO_FS_MAGIC_STR, sizeof(IPO_FS_MAGIC_STR) - 1u);

    s.fs_size_blocks = total_blocks;
    s.block_size = IPO_FS_BLOCK_SIZE;
    s.flags = IPO_FS_FLAG_LINKED_EXTENTS | IPO_FS_FLAG_DYNAMIC_INODES;
    s.primary_inodes = (uint32_t)total_inodes;
    s.inode_count = total_inodes;
    s.dynamic_chunk_tree = 0;
    s.dynamic_chunks_count = 0;
    s.dynamic_inodes_count = 0;
    s.dynamic_inodes_used = 0;

    s.inode_bitmap_start = 1;
    s.block_bitmap_start = s.inode_bitmap_start + inode_bitmap_blocks;
    s.inode_table_start = s.block_bitmap_start + block_bitmap_blocks;
    s.data_blocks_start = s.inode_table_start + inode_table_blocks;

    struct ipo_superblock prev_sb = sb;
    uint64_t prev_lba = fs_start_lba;
    bool prev_mounted = fs_mounted;
    bool prev_cached = cached_chunk_valid;

    fs_mounted = false;
    cached_chunk_valid = false;
    memset(&cached_chunk, 0, sizeof(cached_chunk));
    ipo_fs_block_cache_invalidate();
    fs_start_lba = disk_start_lba;
    memcpy(&sb, &s, sizeof(sb));

    ipo_format_progress_t prog = {
        .done_blocks = 0,
        .total_blocks = inode_bitmap_blocks + block_bitmap_blocks + inode_table_blocks,
        .next_pct = 10u
    };
    printf("[ipo_fs] Initializing %u metadata blocks (inode_bmp=%u, block_bmp=%u, inode_table=%u), remaining=%u...\n",
           (uint32_t)prog.total_blocks,
           (uint32_t)inode_bitmap_blocks,
           (uint32_t)block_bitmap_blocks,
           (uint32_t)inode_table_blocks,
           (uint32_t)prog.total_blocks);

    bool ok = zero_blocks(s.inode_bitmap_start, inode_bitmap_blocks, &prog, "inode bitmap") &&
              zero_blocks(s.block_bitmap_start, block_bitmap_blocks, &prog, "block bitmap") &&
              zero_blocks(s.inode_table_start, inode_table_blocks, &prog, "inode table");
    if (ok && prog.next_pct <= 100u) {
        ipo_format_log_progress(&prog, "done", true);
    }
    if (!ok) {
        printf("ipo_fs_format: failed to initialize metadata blocks\n");
        goto rollback;
    }

    /* Reserve inode 1 for root directory */
    if (!bitmap_set(sb.inode_bitmap_start, 0, true) ||
        !setup_dir_inode(1, 1, IPO_INODE_TYPE_DIR)) {
        printf("ipo_fs_format: setup_dir_inode failed for root\n");
        goto rollback;
    }

    int64_t app_ino = allocate_inode();
    if (app_ino < 0 ||
        !setup_dir_inode((uint64_t)app_ino, 1, IPO_INODE_TYPE_DIR | IPO_INODE_FLAG_PROTECTED) ||
        !dir_add_entry(1, "applications", (uint64_t)app_ino, IPO_INODE_TYPE_DIR)) {
        printf("ipo_fs_format: failed to create /applications\n");
        goto rollback;
    }

    int64_t autorun_ino = allocate_inode();
    if (autorun_ino < 0) {
        printf("ipo_fs_format: allocate_inode failed for /autorun\n");
        goto rollback;
    }
    struct ipo_inode ar_inode;
    memset(&ar_inode, 0, sizeof(ar_inode));
    ar_inode.mode = IPO_INODE_TYPE_FILE | IPO_INODE_FLAG_PROTECTED;
    ar_inode.size = 0;
    ar_inode.links_count = 1;
    if (!write_inode((uint64_t)autorun_ino, &ar_inode) ||
        !dir_add_entry(1, "autorun", (uint64_t)autorun_ino, IPO_INODE_TYPE_FILE)) {
        printf("ipo_fs_format: failed to create /autorun\n");
        goto rollback;
    }

    if (!ipo_fs_write_superblock()) {
        printf("ipo_fs_format: failed to write superblock\n");
        goto rollback;
    }
    printf("[ipo_fs] Superblock and root directories created (remaining=0).\n");
    return true;

rollback:
    sb = prev_sb;
    fs_start_lba = prev_lba;
    fs_mounted = prev_mounted;
    cached_chunk_valid = prev_cached;
    ipo_fs_block_cache_invalidate();
    return false;
}

bool ipo_fs_mount(uint64_t disk_start_lba) {
    uint8_t *buf = (uint8_t *)kmalloc(IPO_FS_BLOCK_SIZE);
    if (!buf) {
        ipo_fs_set_last_error(IPO_FS_ERR_IO);
        return false;
    }
    if (!storage_pool_read(disk_start_lba + 0, 1, buf)) {
        kfree(buf);
        serial_printf("[mount] storage_pool_read(0) failed at lba %llu\n", disk_start_lba);
        ipo_fs_set_last_error(IPO_FS_ERR_IO);
        return false;
    }
    struct ipo_superblock tmp_sb;
    memcpy(&tmp_sb, buf, sizeof(tmp_sb));
    kfree(buf);
    if (memcmp(&tmp_sb.magic, IPO_FS_MAGIC_STR, sizeof(IPO_FS_MAGIC_STR) - 1u) != 0) {
        serial_printf("[mount] magic mismatch at lba %llu (read '%.8s')\n", disk_start_lba, (const char *)&tmp_sb.magic);
        ipo_fs_set_last_error(IPO_FS_ERR_CORRUPT);
        return false;
    }
    if (tmp_sb.block_size != IPO_FS_BLOCK_SIZE) {
        serial_printf("[mount] block size mismatch: %u\n", tmp_sb.block_size);
        ipo_fs_set_last_error(IPO_FS_ERR_CORRUPT);
        return false;
    }
    if (tmp_sb.fs_size_blocks < 10ULL ||
        tmp_sb.inode_bitmap_start < 1ULL ||
        tmp_sb.block_bitmap_start <= tmp_sb.inode_bitmap_start ||
        tmp_sb.inode_table_start <= tmp_sb.block_bitmap_start ||
        tmp_sb.data_blocks_start <= tmp_sb.inode_table_start ||
        tmp_sb.data_blocks_start >= tmp_sb.fs_size_blocks ||
        tmp_sb.dynamic_inodes_count > tmp_sb.inode_count) {
        serial_printf("[mount] invalid superblock geometry at lba %llu\n", disk_start_lba);
        ipo_fs_set_last_error(IPO_FS_ERR_CORRUPT);
        return false;
    }

    fs_start_lba = disk_start_lba;
    sb = tmp_sb;
    fs_mounted = true;
    cached_chunk_valid = false;
    ipo_fs_block_cache_invalidate();
    ipo_fs_set_last_error(IPO_FS_OK);

    /* Backfill primary_inodes and dynamic flag for volumes formatted before dynamic chunks */
    if (sb.primary_inodes == 0 && sb.inode_count > 0) {
        uint64_t prim = sb.inode_count - sb.dynamic_inodes_count;
        if (prim <= 0xFFFFFFFFULL) {
            sb.primary_inodes = (uint32_t)prim;
            sb.flags |= IPO_FS_FLAG_DYNAMIC_INODES;
            (void)ipo_fs_write_superblock();
        }
    }

    serial_printf("[mount] success at lba %llu: inodes=%llu (primary=%u dyn_chunks=%llu) table=%llu\n",
                  disk_start_lba, sb.inode_count, sb.primary_inodes,
                  sb.dynamic_chunks_count, sb.inode_table_start);
    return true;
}

static int64_t ipo_fs_create_locked(const char *path, uint8_t type) {
    if (!fs_mounted || !path) {
        ipo_fs_set_last_error(IPO_FS_ERR_NOT_MOUNTED);
        return -1;
    }
    char *name = NULL;
    uint64_t parent = 0;
    if (path_resolve_parent_alloc(path, &parent, &name) < 0 || !is_valid_filename(name)) {
        if (name) kfree(name);
        ipo_fs_set_last_error(IPO_FS_ERR_INVALID_ARG);
        return -1;
    }
    struct ipo_dir_entry de;
    if (dir_find_entry(parent, name, &de, NULL) == 0) {
        kfree(name);
        ipo_fs_set_last_error(IPO_FS_ERR_INVALID_ARG);
        return -1;
    }
    int64_t ino = allocate_inode();
    if (ino < 0) {
        kfree(name);
        return -1;
    }

    if (type == IPO_INODE_TYPE_DIR) {
        if (!setup_dir_inode((uint64_t)ino, parent, type)) {
            kfree(name);
            free_inode((uint64_t)ino);
            ipo_fs_set_last_error(IPO_FS_ERR_NO_SPACE);
            return -1;
        }
    } else {
        struct ipo_inode inode;
        memset(&inode, 0, sizeof(inode));
        inode.mode = type;
        inode.size = 0;
        inode.links_count = 1;
        if (!write_inode((uint64_t)ino, &inode)) {
            kfree(name);
            free_inode((uint64_t)ino);
            ipo_fs_set_last_error(IPO_FS_ERR_IO);
            return -1;
        }
    }

    if (!dir_add_entry(parent, name, (uint64_t)ino, type)) {
        kfree(name);
        free_inode((uint64_t)ino);
        return -1;
    }
    kfree(name);
    return ino;
}

int64_t ipo_fs_create(const char *path, uint8_t type) {
    ipo_fs_sync_for_write();
    ipo_fs_lock();
    int64_t res = ipo_fs_create_locked(path, type);
    ipo_fs_unlock();
    return res;
}

static uint32_t ipo_fs_caller_pid(void) {
    if (!process_in_process_context()) return 0u;
    process_t *p = process_get_current();
    return p ? p->pid : 0u;
}

static bool ipo_fs_fd_accessible(int fd) {
    if (fd < 3 || !fds || (uint32_t)fd >= fds_capacity) return false;
    if (!fds[fd].used || fds[fd].inode == 0) return false;
    if (process_in_process_context()) {
        uint32_t cur_pid = ipo_fs_caller_pid();
        if (cur_pid == 0u || fds[fd].owner_pid != cur_pid) {
            return false;
        }
    }
    return true;
}

static bool ipo_fs_has_open_fd(uint64_t inode_no, int exclude_fd) {
    if (!fds || inode_no == 0) return false;
    for (uint32_t i = 3; i < fds_capacity; i++) {
        if ((int)i == exclude_fd) continue;
        if (fds[i].used && fds[i].inode == inode_no) {
            return true;
        }
    }
    return false;
}

static void ipo_fs_try_reclaim_unlinked(uint64_t inode_no) {
    if (inode_no == 0 || ipo_fs_has_open_fd(inode_no, -1)) return;
    struct ipo_inode st;
    if (read_inode(inode_no, &st) && st.links_count == 0) {
        free_inode(inode_no);
    }
}

static bool ipo_fs_dir_is_empty(const struct ipo_inode *dir_inode) {
    if (!dir_inode || (dir_inode->mode & IPO_INODE_TYPE_DIR) == 0) return false;
    struct ipo_inode copy = *dir_inode;
    uint64_t offset = 0;
    while (offset < copy.size) {
        struct ipo_dir_entry hdr;
        if (inode_read_bytes(&copy, &hdr, sizeof(hdr), offset) != (int)sizeof(hdr)) {
            return false;
        }
        if (hdr.rec_len < sizeof(hdr)) {
            return false;
        }
        if (dir_entry_get_inode(&hdr) != 0 && hdr.name_len > 0) {
            if (hdr.name_len > 2) return false;
            uint16_t name_bytes = 0;
            if (inode_read_bytes(&copy, &name_bytes, hdr.name_len, offset + sizeof(hdr)) != (int)hdr.name_len) {
                return false;
            }
            const char *nb = (const char *)&name_bytes;
            bool is_dot = (hdr.name_len == 1 && nb[0] == '.');
            bool is_dotdot = (hdr.name_len == 2 && nb[0] == '.' && nb[1] == '.');
            if (!is_dot && !is_dotdot) {
                return false;
            }
        }
        offset += hdr.rec_len;
    }
    return true;
}

static int ipo_fs_open_locked(const char *path) {
    if (!fs_mounted || !path) return -1;
    uint64_t ino;
    if (path_resolve(path, &ino) < 0) return -1;
    struct ipo_inode inode;
    if (!read_inode(ino, &inode)) return -1;
    if ((inode.mode & IPO_INODE_TYPE_DIR) != 0) return -1;

    uint32_t caller = ipo_fs_caller_pid();

    if (!fds || fds_capacity == 0) {
        struct ipo_fd *init_fds = (struct ipo_fd *)kmalloc(32u * sizeof(struct ipo_fd));
        if (!init_fds) return -1;
        memset(init_fds, 0, 32u * sizeof(struct ipo_fd));
        init_fds[0].used = init_fds[1].used = init_fds[2].used = 1;
        fds = init_fds;
        fds_capacity = 32;
    }

    for (uint32_t i = 3; i < fds_capacity; i++) {
        if (!fds[i].used) {
            fds[i].used = 1;
            fds[i].inode = ino;
            fds[i].offset = 0;
            fds[i].flags = 0;
            fds[i].owner_pid = caller;
            return (int)i;
        }
    }

    uint32_t old_cap = fds_capacity;
    if (old_cap > 0x7FFFFFFFu / (uint32_t)sizeof(struct ipo_fd)) return -1;
    uint32_t new_cap = old_cap * 2u;
    struct ipo_fd *new_fds = (struct ipo_fd *)kmalloc((size_t)new_cap * sizeof(struct ipo_fd));
    if (!new_fds) return -1;

    memcpy(new_fds, fds, (size_t)old_cap * sizeof(struct ipo_fd));
    kfree(fds);
    memset(new_fds + old_cap, 0, (size_t)(new_cap - old_cap) * sizeof(struct ipo_fd));
    fds = new_fds;
    fds_capacity = new_cap;

    fds[old_cap].used = 1;
    fds[old_cap].inode = ino;
    fds[old_cap].offset = 0;
    fds[old_cap].flags = 0;
    fds[old_cap].owner_pid = caller;
    return (int)old_cap;
}

int ipo_fs_open(const char *path) {
    ipo_fs_sync_now();
    ipo_fs_lock();
    int fd = ipo_fs_open_locked(path);
    ipo_fs_unlock();
    return fd;
}

static int ipo_fs_close_slot(int fd) {
    uint64_t ino = fds[fd].inode;
    fds[fd].used = 0;
    fds[fd].inode = 0;
    fds[fd].offset = 0;
    fds[fd].flags = 0;
    fds[fd].owner_pid = 0;
    ipo_fs_try_reclaim_unlinked(ino);
    return 0;
}

int ipo_fs_close(int fd) {
    ipo_fs_lock();
    int res = ipo_fs_fd_accessible(fd) ? ipo_fs_close_slot(fd) : -1;
    ipo_fs_unlock();
    return res;
}

void ipo_fs_cleanup_pid(uint32_t pid) {
    if (pid == 0u || !fs_mounted || !fds || fds_capacity <= 3u) return;
    ipo_fs_lock();
    for (uint32_t i = 3u; i < fds_capacity; i++) {
        if (fds[i].used && fds[i].owner_pid == pid) {
            ipo_fs_close_slot((int)i);
        }
    }
    ipo_fs_unlock();
}

static int64_t ipo_fs_lseek_locked(int fd, int64_t offset, int whence) {
    if (!fs_mounted || !ipo_fs_fd_accessible(fd)) return -1;
    struct ipo_inode inode;
    if (!read_inode(fds[fd].inode, &inode)) return -1;

    int64_t new_pos = 0;
    if (whence == IPO_FS_SEEK_SET) {
        if (offset < 0) return -1;
        new_pos = offset;
    } else if (whence == IPO_FS_SEEK_CUR) {
        if (fds[fd].offset > (uint64_t)INT64_MAX) return -1;
        if (offset < 0 && (uint64_t)(-(offset + 1)) + 1ULL > fds[fd].offset) return -1;
        if (offset > 0 && fds[fd].offset > (uint64_t)INT64_MAX - (uint64_t)offset) return -1;
        new_pos = (int64_t)fds[fd].offset + offset;
    } else if (whence == IPO_FS_SEEK_END) {
        if (inode.size > (uint64_t)INT64_MAX) return -1;
        if (offset < 0 && (uint64_t)(-(offset + 1)) + 1ULL > inode.size) return -1;
        if (offset > 0 && inode.size > (uint64_t)INT64_MAX - (uint64_t)offset) return -1;
        new_pos = (int64_t)inode.size + offset;
    } else {
        return -1;
    }
    if (new_pos < 0) return -1;
    fds[fd].offset = (uint64_t)new_pos;
    return new_pos;
}

int64_t ipo_fs_lseek(int fd, int64_t offset, int whence) {
    ipo_fs_lock();
    int64_t res = ipo_fs_lseek_locked(fd, offset, whence);
    ipo_fs_unlock();
    return res;
}

static int ipo_fs_read64_locked(int fd, void *buffer, uint32_t size, uint64_t offset) {
    if (!fs_mounted || !ipo_fs_fd_accessible(fd)) return -1;
    struct ipo_inode inode;
    if (!read_inode(fds[fd].inode, &inode)) return -1;
    return inode_read_bytes(&inode, buffer, size, offset);
}

int ipo_fs_read64(int fd, void *buffer, uint32_t size, uint64_t offset) {
    ipo_fs_lock();
    int res = ipo_fs_read64_locked(fd, buffer, size, offset);
    ipo_fs_unlock();
    return res;
}

static int ipo_fs_write64_locked(int fd, const void *buffer, uint32_t size, uint64_t offset) {
    if (!fs_mounted || !ipo_fs_fd_accessible(fd)) return -1;
    struct ipo_inode inode;
    if (!read_inode(fds[fd].inode, &inode)) return -1;
    int res = inode_write_bytes(fds[fd].inode, &inode, buffer, size, offset);
    if (size > 0 && res < (int)size) {
        ipo_fs_set_last_error(IPO_FS_ERR_NO_SPACE);
    }
    return res;
}

int ipo_fs_write64(int fd, const void *buffer, uint32_t size, uint64_t offset) {
    ipo_fs_sync_for_write();
    ipo_fs_lock();
    int res = ipo_fs_write64_locked(fd, buffer, size, offset);
    ipo_fs_unlock();
    return res;
}

int ipo_fs_read(int fd, void *buffer, uint32_t size, uint32_t offset) {
    return ipo_fs_read64(fd, buffer, size, (uint64_t)offset);
}

int ipo_fs_write(int fd, const void *buffer, uint32_t size, uint32_t offset) {
    return ipo_fs_write64(fd, buffer, size, (uint64_t)offset);
}

static bool ipo_fs_ftruncate_locked(int fd, uint64_t size) {
    if (!fs_mounted || !ipo_fs_fd_accessible(fd)) return false;
    struct ipo_inode inode;
    if (!read_inode(fds[fd].inode, &inode)) return false;
    if ((inode.mode & IPO_INODE_TYPE_DIR) != 0 ||
        (inode.mode & IPO_INODE_FLAG_PROTECTED) != 0) {
        return false;
    }
    if (!inode_truncate_blocks(fds[fd].inode, &inode, size)) {
        return false;
    }
    if (fds[fd].offset > size && size > 0) {
        /* Keep file offset unchanged on ftruncate; leave fds[fd].offset intact */
    }
    return true;
}

bool ipo_fs_ftruncate(int fd, uint64_t size) {
    ipo_fs_sync_for_write();
    ipo_fs_lock();
    bool res = ipo_fs_ftruncate_locked(fd, size);
    ipo_fs_unlock();
    return res;
}

static bool ipo_fs_truncate_locked(const char *path, uint64_t size) {
    if (!fs_mounted || !path) return false;
    uint64_t ino = 0;
    if (path_resolve(path, &ino) < 0) return false;
    struct ipo_inode inode;
    if (!read_inode(ino, &inode)) return false;
    if ((inode.mode & IPO_INODE_TYPE_DIR) != 0 ||
        (inode.mode & IPO_INODE_FLAG_PROTECTED) != 0) {
        return false;
    }
    return inode_truncate_blocks(ino, &inode, size);
}

bool ipo_fs_truncate(const char *path, uint64_t size) {
    ipo_fs_sync_for_write();
    ipo_fs_lock();
    bool res = ipo_fs_truncate_locked(path, size);
    ipo_fs_unlock();
    return res;
}

bool ipo_fs_mkdir(const char *path) {
    return ipo_fs_create(path, IPO_INODE_TYPE_DIR) >= 0;
}

static bool ipo_fs_rmdir_locked(const char *path) {
    if (!fs_mounted || !path || strcmp(path, "/") == 0) return false;
    char *name = NULL;
    uint64_t parent = 0;
    if (path_resolve_parent_alloc(path, &parent, &name) < 0) {
        return false;
    }
    if (!is_valid_filename(name)) {
        kfree(name);
        return false;
    }
    struct ipo_dir_entry de;
    if (dir_find_entry(parent, name, &de, NULL) < 0) {
        kfree(name);
        return false;
    }
    uint64_t target_ino = dir_entry_get_inode(&de);
    struct ipo_inode target_inode;
    if (!read_inode(target_ino, &target_inode)) {
        kfree(name);
        return false;
    }
    if ((target_inode.mode & IPO_INODE_TYPE_DIR) == 0 ||
        (target_inode.mode & IPO_INODE_FLAG_PROTECTED) != 0 ||
        !ipo_fs_dir_is_empty(&target_inode)) {
        kfree(name);
        return false;
    }
    if (!dir_remove_entry(parent, name)) {
        kfree(name);
        return false;
    }
    kfree(name);
    target_inode.links_count = 0;
    write_inode(target_ino, &target_inode);
    if (!ipo_fs_has_open_fd(target_ino, -1)) {
        free_inode(target_ino);
    }
    return true;
}

bool ipo_fs_rmdir(const char *path) {
    ipo_fs_sync_for_write();
    ipo_fs_lock();
    bool res = ipo_fs_rmdir_locked(path);
    ipo_fs_unlock();
    return res;
}

static bool ipo_fs_delete_locked(const char *path) {
    if (!fs_mounted || !path || strcmp(path, "/") == 0) return false;
    char *name = NULL;
    uint64_t parent = 0;
    if (path_resolve_parent_alloc(path, &parent, &name) < 0) {
        return false;
    }
    struct ipo_dir_entry de;
    if (dir_find_entry(parent, name, &de, NULL) < 0) {
        kfree(name);
        return false;
    }
    uint64_t target_ino = dir_entry_get_inode(&de);
    struct ipo_inode target_inode;
    if (!read_inode(target_ino, &target_inode)) {
        kfree(name);
        return false;
    }
    if (target_inode.mode & IPO_INODE_FLAG_PROTECTED) {
        kfree(name);
        return false;
    }
    bool is_dir = ((target_inode.mode & IPO_INODE_TYPE_DIR) != 0);
    if (is_dir && !ipo_fs_dir_is_empty(&target_inode)) {
        kfree(name);
        return false;
    }
    if (!dir_remove_entry(parent, name)) {
        kfree(name);
        return false;
    }
    kfree(name);
    if (!is_dir && target_inode.links_count > 1u) {
        target_inode.links_count--;
        write_inode(target_ino, &target_inode);
        return true;
    }
    target_inode.links_count = 0;
    write_inode(target_ino, &target_inode);
    if (!ipo_fs_has_open_fd(target_ino, -1)) {
        free_inode(target_ino);
    }
    return true;
}

bool ipo_fs_delete(const char *path) {
    ipo_fs_sync_for_write();
    ipo_fs_lock();
    bool res = ipo_fs_delete_locked(path);
    ipo_fs_unlock();
    return res;
}

static bool ipo_fs_stat_locked(const char *path, struct ipo_inode *out) {
    if (!fs_mounted || !path || !out) return false;
    uint64_t ino;
    if (path_resolve(path, &ino) < 0) return false;
    return read_inode(ino, out);
}

bool ipo_fs_stat(const char *path, struct ipo_inode *out) {
    ipo_fs_sync_now();
    ipo_fs_lock();
    bool res = ipo_fs_stat_locked(path, out);
    ipo_fs_unlock();
    return res;
}

static bool ipo_fs_write_text_locked(const char *path, const char *text, bool append) {
    if (!fs_mounted || !path || !text) { printf("ipo_fs_write_text: invalid args or FS not mounted\n"); return false; }
    uint64_t ino;
    if (path_resolve(path, &ino) < 0) {
        if (ipo_fs_create_locked(path, IPO_INODE_TYPE_FILE) < 0) { printf("ipo_fs_write_text: failed to create %s\n", path); return false; }
    }
    struct ipo_inode inode;
    if (!ipo_fs_stat_locked(path, &inode)) { printf("ipo_fs_write_text: stat failed for %s\n", path); return false; }
    if ((inode.mode & IPO_INODE_TYPE_DIR) != 0) { printf("ipo_fs_write_text: target is a directory %s\n", path); return false; }

    size_t len_sz = strlen(text);
    if (len_sz > 0x7FFFFFFFu) return false;
    uint64_t offset = append ? inode.size : 0;

    int fd = ipo_fs_open_locked(path);
    if (fd < 0) { printf("ipo_fs_write_text: failed to open %s\n", path); return false; }

    int written = 0;
    if (read_inode(fds[fd].inode, &inode)) {
        written = inode_write_bytes(fds[fd].inode, &inode, text, (uint32_t)len_sz, offset);
        if (len_sz > 0 && written < (int)len_sz) {
            ipo_fs_set_last_error(IPO_FS_ERR_NO_SPACE);
        } else if (!append && written == (int)len_sz) {
            inode_truncate_blocks(fds[fd].inode, &inode, (uint64_t)written);
        }
    }
    ipo_fs_close_slot(fd);
    if (written != (int)len_sz) { printf("ipo_fs_write_text: write failed: wrote %d of %u to %s\n", written, (uint32_t)len_sz, path); }
    return written == (int)len_sz;
}

bool ipo_fs_write_text(const char *path, const char *text, bool append) {
    ipo_fs_sync_for_write();
    ipo_fs_lock();
    bool res = ipo_fs_write_text_locked(path, text, append);
    ipo_fs_unlock();
    return res;
}

static bool find_dotdot_entry(struct ipo_inode *din, uint64_t *out_off, struct ipo_dir_entry *out_hdr) {
    uint64_t offset = 0;
    char nm[3];
    while (offset < din->size) {
        struct ipo_dir_entry hdr;
        if (inode_read_bytes(din, &hdr, sizeof(hdr), offset) != (int)sizeof(hdr)) break;
        if (hdr.rec_len < sizeof(hdr) || hdr.rec_len > din->size - offset) break;
        if (hdr.name_len == 2u && hdr.name_len <= hdr.rec_len - sizeof(hdr) &&
            inode_read_bytes(din, nm, 2u, offset + sizeof(hdr)) == 2 &&
            nm[0] == '.' && nm[1] == '.') {
            if (out_off) *out_off = offset;
            if (out_hdr) *out_hdr = hdr;
            return true;
        }
        offset += hdr.rec_len;
    }
    return false;
}

static bool is_descendant(uint64_t ancestor, uint64_t node) {
    if (ancestor == 0 || node == 0) return false;
    uint64_t cur = node;
    uint64_t steps = 0;
    uint64_t limit = sb.inode_count ? sb.inode_count : 1ULL;
    while (cur != 1 && cur != 0 && steps++ <= limit) {
        if (cur == ancestor) return true;
        struct ipo_inode din;
        if (!read_inode(cur, &din)) break;
        if ((din.mode & IPO_INODE_TYPE_DIR) == 0) break;
        struct ipo_dir_entry dotdot_hdr;
        if (!find_dotdot_entry(&din, NULL, &dotdot_hdr)) break;
        uint64_t parent = dir_entry_get_inode(&dotdot_hdr);
        if (parent == cur) break;
        cur = parent;
    }
    return false;
}

static bool ipo_fs_rename_locked(const char *oldpath, const char *newpath) {
    if (!fs_mounted || !oldpath || !newpath) { printf("ipo_fs_rename: invalid args or FS not mounted\n"); return false; }
    if (strcmp(oldpath, "/") == 0) { printf("ipo_fs_rename: cannot rename root\n"); return false; }
    uint64_t old_ino = 0, new_ino = 0;
    bool old_resolved = (path_resolve(oldpath, &old_ino) == 0);
    bool new_resolved = (path_resolve(newpath, &new_ino) == 0);
    if (old_resolved && new_resolved && old_ino == new_ino) { return true; }

    char *oldname = NULL;
    char *newname = NULL;
    bool ok = false;
    uint64_t old_parent;
    if (path_resolve_parent_alloc(oldpath, &old_parent, &oldname) < 0) {
        printf("ipo_fs_rename: path_resolve_parent failed for %s\n", oldpath);
        goto cleanup;
    }
    struct ipo_dir_entry de;
    if (dir_find_entry(old_parent, oldname, &de, NULL) < 0) {
        printf("ipo_fs_rename: dir_find_entry failed for %s\n", oldpath);
        goto cleanup;
    }
    uint64_t de_inode = dir_entry_get_inode(&de);
    struct ipo_inode tin;
    if (!read_inode(de_inode, &tin)) {
        printf("ipo_fs_rename: read_inode failed for inode %llu\n", de_inode);
        goto cleanup;
    }
    if (tin.mode & IPO_INODE_FLAG_PROTECTED) {
        printf("ipo_fs_rename: target is protected, abort %s\n", oldpath);
        goto cleanup;
    }

    uint64_t new_parent = 0;
    if (path_resolve_parent_alloc(newpath, &new_parent, &newname) < 0) {
        printf("ipo_fs_rename: path_resolve_parent failed for newpath %s\n", newpath);
        goto cleanup;
    }

    if (!is_valid_filename(newname)) {
        printf("ipo_fs_rename: invalid target name '%s'\n", newname);
        goto cleanup;
    }

    bool src_is_dir = ((tin.mode & IPO_INODE_TYPE_DIR) != 0);
    if (src_is_dir &&
        (de_inode == new_parent || is_descendant(de_inode, new_parent))) {
        printf("ipo_fs_rename: cannot move directory into its own descendant\n");
        goto cleanup;
    }

    bool replaced_dst = false;
    uint64_t dst_ino = 0;
    uint8_t dst_type = 0;
    struct ipo_inode dst_in;
    memset(&dst_in, 0, sizeof(dst_in));

    struct ipo_dir_entry tmp;
    if (dir_find_entry(new_parent, newname, &tmp, NULL) == 0) {
        dst_ino = dir_entry_get_inode(&tmp);
        if (dst_ino == de_inode) {
            ok = true;
            goto cleanup;
        }
        if (!read_inode(dst_ino, &dst_in)) {
            goto cleanup;
        }
        if (dst_in.mode & IPO_INODE_FLAG_PROTECTED) {
            printf("ipo_fs_rename: destination is protected %s\n", newpath);
            goto cleanup;
        }
        if (src_is_dir) {
            if ((dst_in.mode & IPO_INODE_TYPE_DIR) == 0 || !ipo_fs_dir_is_empty(&dst_in)) {
                printf("ipo_fs_rename: destination dir non-empty or not a dir %s\n", newpath);
                goto cleanup;
            }
        } else {
            if ((dst_in.mode & IPO_INODE_TYPE_DIR) != 0) {
                printf("ipo_fs_rename: cannot overwrite directory with file %s\n", newpath);
                goto cleanup;
            }
        }
        if (!dir_remove_entry(new_parent, newname)) {
            goto cleanup;
        }
        dst_type = tmp.type;
        replaced_dst = true;
    }

    if (!dir_add_entry(new_parent, newname, de_inode, de.type)) {
        if (replaced_dst) {
            dir_add_entry(new_parent, newname, dst_ino, dst_type);
        }
        printf("ipo_fs_rename: dir_add_entry failed for %s -> %s\n", oldpath, newpath);
        goto cleanup;
    }

    bool updated_dotdot = false;
    uint64_t dotdot_off = 0;
    if (src_is_dir && new_parent != old_parent) {
        struct ipo_inode moved;
        if (read_inode(de_inode, &moved)) {
            struct ipo_dir_entry dotdot_hdr;
            if (find_dotdot_entry(&moved, &dotdot_off, &dotdot_hdr)) {
                dir_entry_set_inode(&dotdot_hdr, new_parent);
                if (inode_write_bytes(de_inode, &moved, &dotdot_hdr, sizeof(dotdot_hdr), dotdot_off) == (int)sizeof(dotdot_hdr)) {
                    updated_dotdot = true;
                }
            }
        }
    }

    if (!dir_remove_entry(old_parent, oldname)) {
        (void)dir_remove_entry(new_parent, newname);
        if (replaced_dst) {
            (void)dir_add_entry(new_parent, newname, dst_ino, dst_type);
        }
        if (updated_dotdot) {
            struct ipo_inode moved;
            if (read_inode(de_inode, &moved)) {
                struct ipo_dir_entry dotdot_hdr;
                if (inode_read_bytes(&moved, &dotdot_hdr, sizeof(dotdot_hdr), dotdot_off) == (int)sizeof(dotdot_hdr)) {
                    dir_entry_set_inode(&dotdot_hdr, old_parent);
                    (void)inode_write_bytes(de_inode, &moved, &dotdot_hdr, sizeof(dotdot_hdr), dotdot_off);
                }
            }
        }
        printf("ipo_fs_rename: dir_remove_entry failed for old %s\n", oldpath);
        goto cleanup;
    }

    if (replaced_dst) {
        bool dst_is_dir = ((dst_in.mode & IPO_INODE_TYPE_DIR) != 0);
        if (!dst_is_dir && dst_in.links_count > 1u) {
            dst_in.links_count--;
            write_inode(dst_ino, &dst_in);
        } else {
            dst_in.links_count = 0;
            write_inode(dst_ino, &dst_in);
            if (!ipo_fs_has_open_fd(dst_ino, -1)) {
                free_inode(dst_ino);
            }
        }
    }

    ok = true;
cleanup:
    if (oldname) kfree(oldname);
    if (newname) kfree(newname);
    return ok;
}

bool ipo_fs_rename(const char *oldpath, const char *newpath) {
    ipo_fs_sync_for_write();
    ipo_fs_lock();
    bool res = ipo_fs_rename_locked(oldpath, newpath);
    ipo_fs_unlock();
    return res;
}

static int ipo_fs_list_dir_locked(const char *path, char *out, int out_size) {
    if (!fs_mounted || !path || !out || out_size <= 0) return -1;
    uint64_t ino;
    if (path_resolve(path, &ino) < 0) return -1;
    struct ipo_inode din;
    if (!read_inode(ino, &din)) return -1;
    if ((din.mode & IPO_INODE_TYPE_DIR) == 0) return -1;

    uint64_t offset = 0;
    int pos = 0;
    while (offset < din.size) {
        struct ipo_dir_entry hdr;
        if (inode_read_bytes(&din, &hdr, sizeof(hdr), offset) != (int)sizeof(hdr)) break;
        if (hdr.rec_len < sizeof(hdr) || hdr.rec_len > din.size - offset) break;

        uint64_t entry_ino = dir_entry_get_inode(&hdr);
        if (entry_ino != 0 && hdr.name_len > 0) {
            if (hdr.name_len > hdr.rec_len - sizeof(hdr)) break;
            if ((uint32_t)hdr.name_len > (uint32_t)(out_size - pos) ||
                (uint32_t)(out_size - pos) <= (uint32_t)hdr.name_len + 3u) break;
            if (inode_read_bytes(&din, out + pos, hdr.name_len, offset + sizeof(hdr)) != (int)hdr.name_len) break;
            pos += (int)hdr.name_len;
            if (hdr.type == IPO_INODE_TYPE_DIR) out[pos++] = '/';
            out[pos++] = '\n';
        }
        offset += hdr.rec_len;
    }
    if (pos < out_size) out[pos] = '\0'; else out[out_size - 1] = '\0';
    return pos;
}

int ipo_fs_list_dir(const char *path, char *out, int out_size) {
    ipo_fs_sync_now();
    ipo_fs_lock();
    int res = ipo_fs_list_dir_locked(path, out, out_size);
    ipo_fs_unlock();
    return res;
}

void ipo_fs_wipe_storage(void) {
    uint8_t *scratch = (uint8_t *)kmalloc(512 * 9);
    if (!scratch) {
        printf("  Out of memory during storage wipe.\n");
        return;
    }
    uint8_t *zero_buf = scratch;
    uint8_t *chk = scratch + (512 * 8);
    memset(zero_buf, 0, 512 * 8);

    block_device_t *bdev = block_dev_get_list();
    uint32_t wiped_count = 0;
    while (bdev) {
        bool is_boot = ((bdev->flags & BLOCK_DEV_BOOTABLE) != 0);
        if (!is_boot) {
            if (block_dev_read(bdev, 0, 1, chk) && chk[510] == 0x55 && chk[511] == 0xAA) {
                bdev->flags |= BLOCK_DEV_BOOTABLE;
                is_boot = true;
            }
        }

        if (is_boot) {
            printf("  Wiping storage '%s' (%u sectors, preserving boot/kernel LBA 0..4095)...\n",
                   bdev->name ? bdev->name : "disk", (uint32_t)bdev->total_sectors);

            if (bdev->total_sectors >= 4096) {
                for (uint64_t lba = 4078; lba < 4096; lba += 8) {
                    uint16_t count = (4096 - lba < 8) ? (uint16_t)(4096 - lba) : 8;
                    block_dev_write(bdev, lba, count, zero_buf);
                }
            }

            uint64_t end_lba = bdev->total_sectors;
            for (uint64_t lba = 4096; lba < end_lba; lba += 8) {
                uint16_t count = (end_lba - lba < 8) ? (uint16_t)(end_lba - lba) : 8;
                if (!block_dev_write(bdev, lba, count, zero_buf)) {
                    printf("  Warning: write failed on '%s' at LBA %llu\n", bdev->name ? bdev->name : "disk", lba);
                    break;
                }
            }
        } else {
            printf("  Wiping data storage '%s' (%llu sectors, full data wipe)...\n",
                   bdev->name ? bdev->name : "disk", bdev->total_sectors);

            for (uint64_t lba = 0; lba < bdev->total_sectors; lba += 8) {
                uint16_t count = (bdev->total_sectors - lba < 8) ? (uint16_t)(bdev->total_sectors - lba) : 8;
                if (!block_dev_write(bdev, lba, count, zero_buf)) {
                    printf("  Warning: write failed on '%s' at LBA %llu\n", bdev->name ? bdev->name : "disk", lba);
                    break;
                }
            }
        }

        block_dev_flush(bdev);
        wiped_count++;
        bdev = bdev->next;
    }

    kfree(scratch);
    printf("  Wiped %u connected storage device(s).\n", wiped_count);
}

bool ipo_fs_install(void) {
    const char *target_data_dev = NULL;
    block_device_t *bdev = block_dev_get_list();
    while (bdev) {
        if (!(bdev->flags & BLOCK_DEV_BOOTABLE) && bdev->total_sectors >= 4096 + 10) {
            target_data_dev = bdev->name;
            break;
        }
        bdev = bdev->next;
    }

    storage_pool_create_ex(NULL, target_data_dev);

    uint64_t pool_capacity = storage_pool_get_capacity();
    if (pool_capacity == 0) {
        printf("[ipo_fs] Disk not detected\n");
        return false;
    }
    if (pool_capacity < 4096 + 10) {
        printf("[ipo_fs] Disk too small\n");
        return false;
    }

    uint64_t start_lba = 4096;
    uint64_t total_blocks = pool_capacity - 4096;
    uint64_t total_inodes = total_blocks / 16;
    if (total_inodes == 0) total_inodes = 1;

    printf("Storage Pool: %u sectors.\nFormatting %u blocks (%u inodes) at LBA %u...\n",
           (uint32_t)pool_capacity, (uint32_t)total_blocks, (uint32_t)total_inodes, (uint32_t)start_lba);

    if (!ipo_fs_format(start_lba, total_blocks, total_inodes)) {
        printf("ipo_fs_format failed\n");
        return false;
    }

    if (!ipo_fs_mount(start_lba)) {
        printf("ipo_fs_mount failed after format\n");
        return false;
    }

    printf("[ipo_fs] Mounted IPO_FS at LBA %u\n", (uint32_t)start_lba);
    return true;
}
