#include <file_system/ipo_fs.h>
#include <string.h>
#include <memory/kmalloc.h>

bool is_valid_filename(const char *name) {
    if (!name || name[0] == '\0') return false;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return false;
    return true;
}

static inline bool dir_entry_hdr_valid(const struct ipo_dir_entry *hdr, uint64_t dir_size, uint64_t offset) {
    if (!hdr || offset > dir_size) return false;
    uint64_t rem = dir_size - offset;
    if (hdr->rec_len < sizeof(*hdr) || (uint64_t)hdr->rec_len > rem) return false;
    if ((uint64_t)hdr->name_len > (uint64_t)hdr->rec_len - sizeof(*hdr)) return false;
    return true;
}

int dir_find_entry(uint64_t dir_inode_no, const char *name, struct ipo_dir_entry *out_entry, uint64_t *out_offset) {
    struct ipo_inode din;
    if (!read_inode(dir_inode_no, &din)) return -1;
    if ((din.mode & IPO_INODE_TYPE_DIR) == 0 || !name) return -1;

    size_t target_len = strlen(name);
    if (target_len > (size_t)UINT32_MAX) return -1;
    if (din.size == 0) return -1;

    size_t win_cap = (din.size < 65536ULL) ? (size_t)din.size : 65536u;
    if (win_cap < IPO_FS_BLOCK_SIZE && din.size >= IPO_FS_BLOCK_SIZE) win_cap = IPO_FS_BLOCK_SIZE;
    uint8_t *win_buf = (uint8_t *)kmalloc(win_cap);
    if (!win_buf && win_cap > IPO_FS_BLOCK_SIZE) {
        win_cap = IPO_FS_BLOCK_SIZE;
        win_buf = (uint8_t *)kmalloc(win_cap);
    }

    uint64_t win_off = 0;
    size_t win_len = 0;
    char *name_buf = win_buf ? NULL : (char *)kmalloc(target_len + 1u);
    if (!win_buf && !name_buf) return -1;

    uint64_t offset = 0;
    while (offset < din.size) {
        struct ipo_dir_entry hdr;
        if (win_buf) {
            if (offset < win_off || offset > win_off + win_len ||
                (uint64_t)sizeof(hdr) > (win_off + win_len) - offset) {
                uint64_t rem = din.size - offset;
                uint32_t to_read = (rem > (uint64_t)win_cap) ? (uint32_t)win_cap : (uint32_t)rem;
                int got = inode_read_bytes(&din, win_buf, to_read, offset);
                if (got <= 0) break;
                win_off = offset;
                win_len = (size_t)got;
                if (win_len < sizeof(hdr)) break;
            }
            memcpy(&hdr, win_buf + (size_t)(offset - win_off), sizeof(hdr));
        } else {
            if (inode_read_bytes(&din, &hdr, sizeof(hdr), offset) != (int)sizeof(hdr)) break;
        }
        if (!dir_entry_hdr_valid(&hdr, din.size, offset)) break;

        uint64_t entry_ino = dir_entry_get_inode(&hdr);
        if (entry_ino != 0 && hdr.name_len == (uint32_t)target_len) {
            uint64_t name_off = offset + sizeof(hdr);
            if (win_buf && name_off >= win_off && name_off <= win_off + win_len &&
                (uint64_t)target_len <= (win_off + win_len) - name_off) {
                if (memcmp(win_buf + (size_t)(name_off - win_off), name, target_len) == 0) {
                    kfree(win_buf);
                    if (out_entry) *out_entry = hdr;
                    if (out_offset) *out_offset = offset;
                    return 0;
                }
            } else {
                if (!name_buf) {
                    name_buf = (char *)kmalloc(target_len + 1u);
                    if (!name_buf) break;
                }
                if (inode_read_bytes(&din, name_buf, (uint32_t)target_len, name_off) == (int)target_len &&
                    memcmp(name_buf, name, target_len) == 0) {
                    kfree(name_buf);
                    if (win_buf) kfree(win_buf);
                    if (out_entry) *out_entry = hdr;
                    if (out_offset) *out_offset = offset;
                    return 0;
                }
            }
        }
        offset += hdr.rec_len;
    }
    if (name_buf) kfree(name_buf);
    if (win_buf) kfree(win_buf);
    return -1;
}

bool dir_add_entry(uint64_t dir_inode_no, const char *name, uint64_t inode_no, uint8_t type) {
    struct ipo_inode din;
    if (!read_inode(dir_inode_no, &din)) return false;
    if ((din.mode & IPO_INODE_TYPE_DIR) == 0) return false;
    if (!is_valid_filename(name)) return false;
    if (dir_find_entry(dir_inode_no, name, NULL, NULL) == 0) return false;

    size_t name_len = strlen(name);
    if (name_len > (size_t)UINT32_MAX - sizeof(struct ipo_dir_entry) - 4u) return false;
    uint32_t needed_rec_len = (uint32_t)((sizeof(struct ipo_dir_entry) + name_len + 1u + 3u) & ~3u);

    uint64_t old_size = din.size;
    uint64_t offset = 0;
    uint64_t target_offset = din.size;
    uint32_t actual_rec_len = needed_rec_len;

    while (offset < din.size) {
        struct ipo_dir_entry hdr;
        if (inode_read_bytes(&din, &hdr, sizeof(hdr), offset) != (int)sizeof(hdr)) return false;
        if (!dir_entry_hdr_valid(&hdr, din.size, offset)) return false;
        if (dir_entry_get_inode(&hdr) == 0 && hdr.rec_len >= needed_rec_len) {
            target_offset = offset;
            actual_rec_len = hdr.rec_len;
            break;
        }
        offset += hdr.rec_len;
    }

    if (target_offset > UINT64_MAX - (uint64_t)actual_rec_len) return false;

    struct ipo_dir_entry hdr;
    memset(&hdr, 0, sizeof(hdr));
    dir_entry_set_inode(&hdr, inode_no);
    hdr.rec_len = actual_rec_len;
    hdr.name_len = (uint32_t)name_len;
    hdr.type = type;

    if (inode_write_bytes(dir_inode_no, &din, &hdr, sizeof(hdr), target_offset) != (int)sizeof(hdr)) {
        if (din.size != old_size) {
            din.size = old_size;
            (void)write_inode(dir_inode_no, &din);
        }
        return false;
    }
    if (inode_write_bytes(dir_inode_no, &din, name, (uint32_t)(name_len + 1u), target_offset + sizeof(hdr)) != (int)(name_len + 1u)) {
        dir_entry_set_inode(&hdr, 0);
        (void)inode_write_bytes(dir_inode_no, &din, &hdr, sizeof(hdr), target_offset);
        if (din.size != old_size) {
            din.size = old_size;
            (void)write_inode(dir_inode_no, &din);
        }
        return false;
    }

    uint32_t used_bytes = (uint32_t)(sizeof(hdr) + name_len + 1u);
    if (actual_rec_len > used_bytes) {
        uint32_t pad_len = actual_rec_len - used_bytes;
        const uint8_t *zeros = (const uint8_t *)"\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0";
        while (pad_len > 0u) {
            uint32_t step = pad_len < 16u ? pad_len : 16u;
            if (inode_write_bytes(dir_inode_no, &din, zeros, step, target_offset + used_bytes) != (int)step) {
                dir_entry_set_inode(&hdr, 0);
                (void)inode_write_bytes(dir_inode_no, &din, &hdr, sizeof(hdr), target_offset);
                if (din.size != old_size) {
                    din.size = old_size;
                    (void)write_inode(dir_inode_no, &din);
                }
                return false;
            }
            used_bytes += step;
            pad_len -= step;
        }
    }

    if (target_offset + actual_rec_len > din.size) {
        din.size = target_offset + actual_rec_len;
        if (!write_inode(dir_inode_no, &din)) {
            dir_entry_set_inode(&hdr, 0);
            (void)inode_write_bytes(dir_inode_no, &din, &hdr, sizeof(hdr), target_offset);
            din.size = old_size;
            (void)write_inode(dir_inode_no, &din);
            return false;
        }
    }
    return true;
}

bool dir_remove_entry(uint64_t dir_inode_no, const char *name) {
    uint64_t offset;
    struct ipo_dir_entry hdr;
    if (!name || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return false;
    if (dir_find_entry(dir_inode_no, name, &hdr, &offset) != 0) return false;

    uint64_t target_ino = dir_entry_get_inode(&hdr);
    struct ipo_inode target_inode;
    /* Fail closed if target inode cannot be read so protected entries are never unlinked */
    if (!read_inode(target_ino, &target_inode)) {
        return false;
    }
    if ((target_inode.mode & IPO_INODE_FLAG_PROTECTED) != 0u) return false;

    dir_entry_set_inode(&hdr, 0);
    struct ipo_inode din;
    if (!read_inode(dir_inode_no, &din)) return false;
    if (inode_write_bytes(dir_inode_no, &din, &hdr, sizeof(hdr), offset) != (int)sizeof(hdr)) {
        return false;
    }
    return true;
}
