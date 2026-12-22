#include <storage/storage_pool.h>
#include <driver/storage/block_dev.h>
#include <driver/storage/partition.h>
#include <driver/ata/ata.h>
#include <file_system/ipo_fs.h>
#include <kernel/smp.h>
#include <system/timer.h>
#include <memory/kmalloc.h>
#include <string.h>
#include <stdio.h>

#define STORAGE_ENTRIES_PER_SECTOR (512u / STORAGE_POOL_RAW_TX_SIZE)
#define STORAGE_DISK_WAL_SLOTS     (STORAGE_POOL_JOURNAL_SECTORS * STORAGE_ENTRIES_PER_SECTOR)

static storage_pool_t s_storage_pool;
static spinlock_t     s_pool_lock = {0};
static uint32_t       s_next_tx_id = 1;

static inline uint32_t sp_read_u32(const void *p) {
    uint32_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint16_t sp_read_u16(const void *p) {
    uint16_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint64_t sp_read_u64(const void *p) {
    uint64_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline void sp_write_u32(void *p, uint32_t v) {
    memcpy(p, &v, sizeof(v));
}

static inline void sp_write_u16(void *p, uint16_t v) {
    memcpy(p, &v, sizeof(v));
}

static inline void sp_write_u64(void *p, uint64_t v) {
    memcpy(p, &v, sizeof(v));
}

static inline uint32_t storage_pool_primary_member_capacity(void) {
    return (512u - STORAGE_POOL_RAW_SB_HDR_SIZE - 60u) / STORAGE_POOL_RAW_MEMBER_SIZE;
}

static int storage_pool_set_pool_uuid(const uint8_t *uuid, size_t len) {
    if (!uuid || len == 0) return 0;
    if (len + 1 > s_storage_pool.pool_uuid_cap || !s_storage_pool.pool_uuid) {
        size_t new_cap = len + 1 < 17 ? 17 : len + 1;
        uint8_t *nb = (uint8_t *)krealloc(s_storage_pool.pool_uuid, new_cap);
        if (!nb) return -1;
        s_storage_pool.pool_uuid = nb;
        s_storage_pool.pool_uuid_cap = new_cap;
    }
    memcpy(s_storage_pool.pool_uuid, uuid, len);
    s_storage_pool.pool_uuid[len] = '\0';
    s_storage_pool.pool_uuid_len = len;
    return 0;
}

static void storage_pool_cleanup_unlocked(void) {
    if (s_storage_pool.pool_uuid) {
        kfree(s_storage_pool.pool_uuid);
        s_storage_pool.pool_uuid = NULL;
    }
    s_storage_pool.pool_uuid_len = 0;
    s_storage_pool.pool_uuid_cap = 0;

    if (s_storage_pool.members) {
        for (uint32_t i = 0; i < s_storage_pool.member_count; i++) {
            pool_member_free(&s_storage_pool.members[i]);
        }
        kfree(s_storage_pool.members);
        s_storage_pool.members = NULL;
    }
    s_storage_pool.member_count = 0;
    s_storage_pool.member_capacity = 0;

    if (s_storage_pool.journal.entries) {
        for (size_t i = 0; i < s_storage_pool.journal.entries_cap; i++) {
            storage_tx_entry_free(&s_storage_pool.journal.entries[i]);
        }
        kfree(s_storage_pool.journal.entries);
        s_storage_pool.journal.entries = NULL;
    }
    memset(&s_storage_pool.journal, 0, sizeof(s_storage_pool.journal));
    s_storage_pool.initialized = false;
}

/* Unlocked helpers; caller must hold s_pool_lock */
static int  storage_pool_save_metadata_unlocked(void);
static int  storage_pool_load_metadata_unlocked(void);
static int  storage_pool_recover_unlocked(void);
static bool storage_pool_read_unlocked(uint64_t pool_lba, uint64_t count, void *buf);
static bool storage_pool_write_unlocked(uint64_t pool_lba, uint64_t count, const void *buf);

storage_pool_state_t storage_pool_get_state(void) {
    return s_storage_pool.state;
}

const char *storage_pool_get_state_str(void) {
    switch (s_storage_pool.state) {
        case STORAGE_POOL_STATE_ONLINE:   return "ONLINE";
        case STORAGE_POOL_STATE_DEGRADED: return "DEGRADED (Spanned JBOD - Member Missing)";
        case STORAGE_POOL_STATE_CORRUPT:  return "CORRUPT (Metadata Invalid)";
        default:                          return "UNKNOWN";
    }
}

static void in_memory_journal_record(tx_op_type_t op, uint64_t lba, uint64_t count,
                                    tx_state_t state, uint32_t data_crc) {
    storage_journal_t *j = &s_storage_pool.journal;
    if (j->entries_cap == 0 || !j->entries) {
        size_t init_cap = 256u;
        storage_tx_entry_t *new_entries = (storage_tx_entry_t *)kmalloc(init_cap * sizeof(storage_tx_entry_t));
        if (!new_entries) return;
        for (size_t i = 0; i < init_cap; i++) storage_tx_entry_init(&new_entries[i]);
        j->entries = new_entries;
        j->entries_cap = init_cap;
    }
    /* Circular ring buffer: overwrite oldest entry instead of growing forever to OOM */
    uint32_t idx = j->head % j->entries_cap;
    storage_tx_entry_t *e = &j->entries[idx];
    if (j->entries_count >= j->entries_cap && e->state == TX_STATE_PENDING && j->active_tx_count > 0u) {
        j->active_tx_count--;
    }

    e->tx_id = s_next_tx_id++;
    e->op = op;
    e->lba = lba;
    e->count = count;
    e->timestamp = timer_millis();
    e->state = state;
    e->data_crc = data_crc;
    e->crc = partition_crc32(e, offsetof(storage_tx_entry_t, crc));

    j->head++;
    j->total_tx_count++;
    if (j->entries_count < j->entries_cap) j->entries_count++;
    if (state == TX_STATE_PENDING) {
        j->active_tx_count++;
    } else if (j->active_tx_count > 0 && (state == TX_STATE_COMMITTED || state == TX_STATE_FAILED)) {
        j->active_tx_count--;
    }
}

static void in_memory_journal_update_last(tx_state_t state) {
    storage_journal_t *j = &s_storage_pool.journal;
    if (j->head == 0 || j->entries_cap == 0 || !j->entries) return;
    uint32_t idx = (j->head - 1) % j->entries_cap;
    storage_tx_entry_t *e = &j->entries[idx];
    if (e->state == TX_STATE_PENDING && (state == TX_STATE_COMMITTED || state == TX_STATE_FAILED)) {
        if (j->active_tx_count > 0) j->active_tx_count--;
    }
    e->state = state;
    e->crc = partition_crc32(e, offsetof(storage_tx_entry_t, crc));
}

/* CRC covers the packed on-disk entry up to entry_crc (stack buffer avoids per-write heap churn) */
static uint32_t wal_entry_crc(const storage_disk_tx_entry_t *e) {
    uint8_t raw[STORAGE_POOL_RAW_TX_SIZE];
    storage_disk_tx_entry_to_raw(e, raw);
    return partition_crc32(raw, STORAGE_POOL_RAW_TX_CRC_OFFSET);
}

static bool disk_journal_write_entry(uint32_t slot, const storage_disk_tx_entry_t *entry, bool flush) {
    if (s_storage_pool.member_count == 0 || !s_storage_pool.members[0].online || !s_storage_pool.members[0].bdev) {
        return false;
    }

    uint32_t sector_offset = slot / STORAGE_ENTRIES_PER_SECTOR;
    uint32_t entry_in_sector = slot % STORAGE_ENTRIES_PER_SECTOR;
    uint64_t journal_start = s_storage_pool.journal_lba ? s_storage_pool.journal_lba : STORAGE_POOL_JOURNAL_LBA;
    uint64_t target_lba = journal_start + sector_offset;

    uint8_t sector_buf[512];
    /* Preserve sibling entries in the same 512B sector */
    if (!block_dev_read(s_storage_pool.members[0].bdev, target_lba, 1, sector_buf)) {
        memset(sector_buf, 0, sizeof(sector_buf));
    }

    storage_disk_tx_entry_to_raw(entry, sector_buf + ((size_t)entry_in_sector * STORAGE_POOL_RAW_TX_SIZE));

    if (!block_dev_write(s_storage_pool.members[0].bdev, target_lba, 1, sector_buf)) {
        serial_printf("[storage_pool] WAL journal write failed at LBA %llu\n", target_lba);
        return false;
    }

    if (flush) {
        block_dev_flush(s_storage_pool.members[0].bdev);
    }
    return true;
}

/* Write primary, backup, and extended member metadata (caller holds s_pool_lock) */
static int storage_pool_save_metadata_unlocked(void) {
    if (!s_storage_pool.initialized || s_storage_pool.member_count == 0) return -1;

    s_storage_pool.generation++;
    uint64_t sb_lba = s_storage_pool.sb_lba ? s_storage_pool.sb_lba : STORAGE_POOL_PRIMARY_SB_LBA;
    uint64_t backup_sb_lba = s_storage_pool.backup_sb_lba ? s_storage_pool.backup_sb_lba : STORAGE_POOL_BACKUP_SB_LBA;

    uint32_t total_members = s_storage_pool.member_count;
    uint32_t inline_cap = storage_pool_primary_member_capacity();
    uint32_t ext_sectors = 0;
    storage_pool_ext_header_t ext_hdr;
    storage_pool_ext_header_init(&ext_hdr);

    if (total_members > inline_cap) {
        uint32_t ext_members_count = total_members - inline_cap;
        ext_sectors = (ext_members_count + STORAGE_POOL_MEMBERS_PER_EXT_SEC - 1) / STORAGE_POOL_MEMBERS_PER_EXT_SEC;
        uint32_t max_ext_span = (uint32_t)(STORAGE_POOL_BACKUP_EXT_LBA - STORAGE_POOL_EXT_MEMBERS_LBA + 1u);
        if (ext_sectors > max_ext_span) ext_sectors = max_ext_span;
        ext_hdr.ext_magic = STORAGE_POOL_EXT_MAGIC;
        ext_hdr.total_members = total_members;
        ext_hdr.ext_lba = STORAGE_POOL_EXT_MEMBERS_LBA;
        ext_hdr.ext_sectors = ext_sectors;
        ext_hdr.backup_ext_lba = (ext_sectors <= max_ext_span / 2u) ? STORAGE_POOL_BACKUP_EXT_LBA : 0u;
    }

    uint8_t *raw_sb_buf = (uint8_t *)kmalloc(512u + 512u + STORAGE_POOL_EXT_HEADER_WIRE_SIZE);
    if (!raw_sb_buf) {
        storage_pool_ext_header_free(&ext_hdr);
        return -1;
    }
    uint8_t *raw_ext_sec_buf = raw_sb_buf + 512u;
    uint8_t *raw_ext_hdr_buf = raw_sb_buf + 1024u;
    if (ext_sectors > 0) {
        storage_pool_ext_header_to_raw(&ext_hdr, raw_ext_hdr_buf, STORAGE_POOL_EXT_HEADER_WIRE_SIZE);
    }

    for (uint32_t m = 0; m < total_members; m++) {
        pool_member_t *mem = &s_storage_pool.members[m];
        if (!mem->online || !mem->bdev) continue;

        storage_pool_disk_sb_t sb;
        storage_pool_disk_sb_init(&sb);
        sb.magic = STORAGE_POOL_MAGIC;
        if (s_storage_pool.pool_uuid && s_storage_pool.pool_uuid_len > 0) {
            storage_pool_disk_sb_set_pool_uuid(&sb, s_storage_pool.pool_uuid, s_storage_pool.pool_uuid_len);
        }
        if (mem->uuid && mem->uuid_len > 0) {
            storage_pool_disk_sb_set_local_member_uuid(&sb, mem->uuid, mem->uuid_len);
        }
        sb.member_index = m;
        sb.member_count = total_members;
        sb.total_capacity_sectors = s_storage_pool.total_capacity_sectors;
        sb.chunk_size_sectors = s_storage_pool.chunk_size_sectors;
        sb.generation = s_storage_pool.generation;
        sb.state = (uint32_t)s_storage_pool.state;
        sb.recovery_count = s_storage_pool.recovery_count;

        if (ext_sectors > 0) {
            storage_pool_disk_sb_set_reserved(&sb, raw_ext_hdr_buf, STORAGE_POOL_EXT_HEADER_WIRE_SIZE);
        }

        /* Pack inline member descriptors into the primary superblock sector */
        uint32_t inline_limit = total_members < inline_cap ? total_members : inline_cap;
        for (uint32_t i = 0; i < inline_limit; i++) {
            pool_member_t *mi = &s_storage_pool.members[i];
            storage_pool_disk_member_t dm;
            storage_pool_disk_member_init(&dm);
            if (mi->uuid && mi->uuid_len > 0) {
                storage_pool_disk_member_set_uuid(&dm, mi->uuid, mi->uuid_len);
            }
            dm.member_index = (uint8_t)i;
            dm.flags = mi->online ? 0x01 : 0x02;
            if (mi->bdev_name) {
                storage_pool_disk_member_set_bdev_name(&dm, mi->bdev_name);
            }
            dm.start_pool_lba = mi->start_pool_lba;
            dm.capacity_sectors = mi->capacity_sectors;

            storage_pool_disk_sb_add_member(&sb, &dm);
            storage_pool_disk_member_free(&dm);
        }

        uint8_t *raw_sb = (uint8_t *)raw_sb_buf;
        storage_pool_disk_sb_to_raw(&sb, raw_sb);
        storage_pool_disk_sb_free(&sb);

        /* Keep total count; to_raw sets member_count to the inline slice */
        sp_write_u32(raw_sb + 40u, total_members);

        uint32_t crc = partition_crc32(raw_sb, 508);
        sp_write_u32(raw_sb + 508u, crc);

        if (!block_dev_write(mem->bdev, sb_lba, 1, raw_sb)) {
            serial_printf("[storage_pool] Failed to write Primary SB to '%s' LBA %llu\n",
                          mem->bdev_name ? mem->bdev_name : "unknown", sb_lba);
        }

        if (!block_dev_write(mem->bdev, backup_sb_lba, 1, raw_sb)) {
            serial_printf("[storage_pool] Failed to write Backup SB to '%s' LBA %llu\n",
                          mem->bdev_name ? mem->bdev_name : "unknown", backup_sb_lba);
        }

        /* Spill extra members into extended sectors */
        if (ext_sectors > 0) {
            for (uint32_t s = 0; s < ext_sectors; s++) {
                storage_pool_ext_sector_t ext_sec;
                storage_pool_ext_sector_init(&ext_sec);
                ext_sec.magic = STORAGE_POOL_EXT_MAGIC;
                ext_sec.sector_index = s;
                ext_sec.start_member_index = inline_cap + s * STORAGE_POOL_MEMBERS_PER_EXT_SEC;
                uint32_t rem = total_members - ext_sec.start_member_index;
                uint32_t in_sec = rem < STORAGE_POOL_MEMBERS_PER_EXT_SEC ? rem : STORAGE_POOL_MEMBERS_PER_EXT_SEC;
                ext_sec.member_count = in_sec;
                ext_sec.next_lba = (s + 1 < ext_sectors) ? (STORAGE_POOL_EXT_MEMBERS_LBA + s + 1) : 0;

                for (uint32_t j = 0; j < in_sec; j++) {
                    uint32_t m_idx = ext_sec.start_member_index + j;
                    pool_member_t *pmi = &s_storage_pool.members[m_idx];
                    storage_pool_disk_member_t dm;
                    storage_pool_disk_member_init(&dm);
                    if (pmi->uuid && pmi->uuid_len > 0) {
                        storage_pool_disk_member_set_uuid(&dm, pmi->uuid, pmi->uuid_len);
                    }
                    dm.member_index = (uint8_t)m_idx;
                    dm.flags = pmi->online ? 0x01 : 0x02;
                    if (pmi->bdev_name) {
                        storage_pool_disk_member_set_bdev_name(&dm, pmi->bdev_name);
                    }
                    dm.start_pool_lba = pmi->start_pool_lba;
                    dm.capacity_sectors = pmi->capacity_sectors;
                    storage_pool_ext_sector_add_member(&ext_sec, &dm);
                    storage_pool_disk_member_free(&dm);
                }

                storage_pool_ext_sector_to_raw(&ext_sec, raw_ext_sec_buf);
                uint32_t sec_crc = partition_crc32(raw_ext_sec_buf, 508);
                sp_write_u32(raw_ext_sec_buf + 508u, sec_crc);
                storage_pool_ext_sector_free(&ext_sec);

                uint64_t prim_lba = (uint64_t)STORAGE_POOL_EXT_MEMBERS_LBA + s;
                block_dev_write(mem->bdev, prim_lba, 1, raw_ext_sec_buf);
                if (ext_hdr.backup_ext_lba != 0u) {
                    uint64_t bak_lba = (uint64_t)ext_hdr.backup_ext_lba - s;
                    if (bak_lba >= (uint64_t)STORAGE_POOL_EXT_MEMBERS_LBA + ext_sectors) {
                        block_dev_write(mem->bdev, bak_lba, 1, raw_ext_sec_buf);
                    }
                }
            }
        }

        block_dev_flush(mem->bdev);
    }

    kfree(raw_sb_buf);
    storage_pool_ext_header_free(&ext_hdr);
    return 0;
}

int storage_pool_save_metadata(void) {
    spin_lock_nopreempt(&s_pool_lock);
    int res = storage_pool_save_metadata_unlocked();
    spin_unlock_nopreempt(&s_pool_lock);
    return res;
}

/* Scan block devices for the highest-generation superblock, falling back to backups (caller holds s_pool_lock) */
static int storage_pool_load_metadata_unlocked(void) {
    block_device_t *bdev = block_dev_get_list();
    if (!bdev) return -1;

    storage_pool_disk_sb_t best_sb;
    storage_pool_disk_sb_init(&best_sb);
    bool found_sb = false;
    uint32_t max_generation = 0;
    uint64_t found_sb_lba = 0;
    uint64_t found_backup_sb_lba = 0;
    uint64_t found_journal_lba = 0;
    block_device_t *sb_host_dev = NULL;

    uint8_t *scratch = (uint8_t *)kmalloc(1024);
    if (!scratch) {
        storage_pool_disk_sb_free(&best_sb);
        return -1;
    }
    uint8_t *raw_buf = scratch;
    uint8_t *backup_buf = scratch + 512;

    block_device_t *curr = bdev;
    while (curr) {
        if (curr->total_sectors < 100) {
            curr = curr->next;
            continue;
        }

        bool sb_ok = false;
        bool from_backup = false;
        uint64_t curr_sb_lba = STORAGE_POOL_PRIMARY_SB_LBA;
        uint64_t curr_backup_lba = STORAGE_POOL_BACKUP_SB_LBA;
        uint64_t curr_journal_lba = STORAGE_POOL_JOURNAL_LBA;

        if (curr->total_sectors > curr_backup_lba) {
            if (block_dev_read(curr, curr_sb_lba, 1, raw_buf)) {
                if (sp_read_u32(raw_buf) == STORAGE_POOL_MAGIC) {
                    uint32_t calc_crc = partition_crc32(raw_buf, 508);
                    uint32_t stored_crc = sp_read_u32(raw_buf + 508u);
                    if (calc_crc == stored_crc) {
                        sb_ok = true;
                    } else {
                        serial_printf("[storage_pool] '%s': Primary SB (LBA %llu) CRC mismatch\n",
                                      curr->name, curr_sb_lba);
                    }
                }
            }

            /* Fall back to backup superblock on magic/CRC failure */
            if (!sb_ok) {
                if (block_dev_read(curr, curr_backup_lba, 1, backup_buf)) {
                    if (sp_read_u32(backup_buf) == STORAGE_POOL_MAGIC) {
                        uint32_t b_crc = partition_crc32(backup_buf, 508);
                        uint32_t stored_b_crc = sp_read_u32(backup_buf + 508u);
                        if (b_crc == stored_b_crc) {
                            serial_printf("[storage_pool] '%s': Primary SB corrupted. Recovered from Backup SB (LBA %llu)!\n",
                                          curr->name, curr_backup_lba);
                            memcpy(raw_buf, backup_buf, 512);
                            sb_ok = true;
                            from_backup = true;

                            /* Heal primary superblock from valid backup */
                            block_dev_write(curr, curr_sb_lba, 1, raw_buf);
                            block_dev_flush(curr);
                        }
                    }
                }
            }
        }

        if (sb_ok) {
            uint32_t gen = sp_read_u32(raw_buf + 56u);
            if (!found_sb || gen > max_generation) {
                storage_pool_disk_sb_free(&best_sb);
                storage_pool_disk_sb_init(&best_sb);
                storage_pool_disk_sb_from_raw(&best_sb, raw_buf);
                if (from_backup) best_sb.recovery_count++;
                max_generation = gen;
                found_sb_lba = curr_sb_lba;
                found_backup_sb_lba = curr_backup_lba;
                found_journal_lba = curr_journal_lba;
                sb_host_dev = curr;
                found_sb = true;
            }
        }

        curr = curr->next;
    }

    kfree(scratch);

    if (!found_sb || best_sb.member_count == 0 || best_sb.total_capacity_sectors == 0) {
        storage_pool_disk_sb_free(&best_sb);
        return -2; /* No valid superblocks found */
    }

    /* Load spilled member descriptors from extended sectors */
    uint32_t inline_cap = storage_pool_primary_member_capacity();
    if (best_sb.member_count > inline_cap && best_sb.reserved &&
        best_sb.reserved_len >= STORAGE_POOL_EXT_HEADER_WIRE_SIZE) {
        storage_pool_ext_header_t ext_hdr;
        storage_pool_ext_header_init(&ext_hdr);
        storage_pool_ext_header_from_raw(&ext_hdr, best_sb.reserved, best_sb.reserved_len);
        if (ext_hdr.ext_magic == STORAGE_POOL_EXT_MAGIC) {
            uint32_t max_ext_span = (STORAGE_POOL_BACKUP_EXT_LBA >= STORAGE_POOL_EXT_MEMBERS_LBA)
                ? (uint32_t)(STORAGE_POOL_BACKUP_EXT_LBA - STORAGE_POOL_EXT_MEMBERS_LBA + 1u) : 0u;
            uint32_t ext_sec_count = ext_hdr.ext_sectors;
            if (max_ext_span > 0u && ext_sec_count > max_ext_span) {
                ext_sec_count = max_ext_span;
            }
            uint8_t *ext_raw_buf = (uint8_t *)kmalloc(STORAGE_POOL_EXT_SECTOR_WIRE_SIZE);
            for (uint32_t s = 0; s < ext_sec_count && ext_raw_buf; s++) {
                storage_pool_ext_sector_t ext_sec;
                storage_pool_ext_sector_init(&ext_sec);
                bool ext_ok = false;
                uint64_t prim_lba = ext_hdr.ext_lba ? (ext_hdr.ext_lba + s) : (STORAGE_POOL_EXT_MEMBERS_LBA + s);
                if (sb_host_dev && block_dev_read(sb_host_dev, prim_lba, 1, ext_raw_buf)) {
                    if (sp_read_u32(ext_raw_buf) == STORAGE_POOL_EXT_MAGIC &&
                        partition_crc32(ext_raw_buf, 508) == sp_read_u32(ext_raw_buf + 508u)) {
                        storage_pool_ext_sector_from_raw(&ext_sec, ext_raw_buf);
                        ext_ok = true;
                    }
                }
                if (!ext_ok && sb_host_dev && ext_hdr.backup_ext_lba != 0u) {
                    uint64_t bak_lba = ext_hdr.backup_ext_lba - s;
                    if (bak_lba >= prim_lba + (ext_sec_count - s) &&
                        block_dev_read(sb_host_dev, bak_lba, 1, ext_raw_buf)) {
                        if (sp_read_u32(ext_raw_buf) == STORAGE_POOL_EXT_MAGIC &&
                            partition_crc32(ext_raw_buf, 508) == sp_read_u32(ext_raw_buf + 508u)) {
                            storage_pool_ext_sector_from_raw(&ext_sec, ext_raw_buf);
                            ext_ok = true;
                            /* Heal primary extended sector from backup */
                            block_dev_write(sb_host_dev, prim_lba, 1, ext_raw_buf);
                            block_dev_flush(sb_host_dev);
                        }
                    }
                }
                if (ext_ok) {
                    for (size_t j = 0; j < ext_sec.members_count; j++) {
                        storage_pool_disk_sb_add_member(&best_sb, &ext_sec.members[j]);
                    }
                } else {
                    serial_printf("[storage_pool] WARNING: Failed to read extended member sector %u (LBA %llu)\n",
                                  s, prim_lba);
                }
                storage_pool_ext_sector_free(&ext_sec);
            }
            if (ext_raw_buf) kfree(ext_raw_buf);
        }
        storage_pool_ext_header_free(&ext_hdr);
    }

    storage_pool_cleanup_unlocked();

    s_storage_pool.magic = best_sb.magic;
    storage_pool_set_pool_uuid(best_sb.pool_uuid, best_sb.pool_uuid_len);
    s_storage_pool.total_capacity_sectors = best_sb.total_capacity_sectors;
    s_storage_pool.chunk_size_sectors = best_sb.chunk_size_sectors;
    s_storage_pool.generation = best_sb.generation;
    s_storage_pool.recovery_count = best_sb.recovery_count;
    s_storage_pool.sb_lba = found_sb_lba;
    s_storage_pool.backup_sb_lba = found_backup_sb_lba;
    s_storage_pool.journal_lba = found_journal_lba;

    uint32_t missing_members = 0;
    uint32_t loaded = (uint32_t)best_sb.members_count;

    if (loaded > s_storage_pool.member_capacity) {
        pool_member_t *nm = krealloc(s_storage_pool.members, loaded * sizeof(pool_member_t));
        if (!nm) {
            storage_pool_disk_sb_free(&best_sb);
            return -1;
        }
        s_storage_pool.members = nm;
        s_storage_pool.member_capacity = loaded;
    }
    s_storage_pool.member_count = loaded;

    for (uint32_t i = 0; i < loaded; i++) {
        pool_member_t *mem = &s_storage_pool.members[i];
        pool_member_init(mem);
        storage_pool_disk_member_t *dm = &best_sb.members[i];

        pool_member_set_name(mem, dm->bdev_name ? dm->bdev_name : "");
        if (dm->uuid && dm->uuid_len > 0) {
            pool_member_set_uuid(mem, dm->uuid, dm->uuid_len);
        }
        mem->start_pool_lba = dm->start_pool_lba;
        mem->capacity_sectors = dm->capacity_sectors;

        block_device_t *target_bdev = block_dev_get(mem->bdev_name);
        /* Single-member pool moved to a different device slot: bind to host dev */
        if (!target_bdev && i == 0 && loaded == 1 && sb_host_dev) {
            target_bdev = sb_host_dev;
        }

        if (target_bdev && target_bdev->total_sectors > 0) {
            if (target_bdev->name) {
                pool_member_set_name(mem, target_bdev->name);
            }
            mem->bdev = target_bdev;
            mem->online = true;
            target_bdev->flags |= BLOCK_DEV_POOL_MEMBER;
        } else {
            mem->bdev = NULL;
            mem->online = false;
            missing_members++;
            serial_printf("[storage_pool] WARNING: Member [%u] '%s' is MISSING / OFFLINE!\n",
                          i, mem->bdev_name);
        }
    }

    uint32_t total_members = loaded;
    storage_pool_disk_sb_free(&best_sb);

    if (missing_members > 0) {
        s_storage_pool.state = STORAGE_POOL_STATE_DEGRADED;
        serial_printf("[storage_pool] Pool status: DEGRADED (%u of %u members missing)\n",
                      missing_members, total_members);
    } else {
        s_storage_pool.state = STORAGE_POOL_STATE_ONLINE;
    }

    return 0;
}

/* Resolve uncommitted WAL entries left by an interrupted write */
static int storage_pool_recover_unlocked(void) {
    if (s_storage_pool.member_count == 0 || !s_storage_pool.members ||
        !s_storage_pool.members[0].online || !s_storage_pool.members[0].bdev) {
        return -1;
    }

    block_device_t *bdev0 = s_storage_pool.members[0].bdev;
    uint32_t recovered_count = 0;
    uint32_t disk_tx_count = 0;
    uint8_t *scratch = (uint8_t *)kmalloc(1024);
    if (!scratch) return -1;
    uint8_t *sector_buf = scratch;
    uint8_t *check_buf = scratch + 512;

    uint64_t journal_start = s_storage_pool.journal_lba ? s_storage_pool.journal_lba : STORAGE_POOL_JOURNAL_LBA;

    serial_printf("[storage_pool] Scanning WAL journal (LBA %llu..%llu) for crash recovery...\n",
                  journal_start,
                  journal_start + STORAGE_POOL_JOURNAL_SECTORS - 1);

    for (uint32_t s = 0; s < STORAGE_POOL_JOURNAL_SECTORS; s++) {
        uint64_t sector_lba = journal_start + s;
        if (!block_dev_read(bdev0, sector_lba, 1, sector_buf)) {
            continue;
        }

        bool sector_modified = false;

        for (uint32_t e = 0; e < STORAGE_ENTRIES_PER_SECTOR; e++) {
            uint8_t *tx_raw = sector_buf + ((size_t)e * STORAGE_POOL_RAW_TX_SIZE);
            uint32_t magic = sp_read_u32(tx_raw + 0u);
            if (magic != STORAGE_JOURNAL_ENTRY_MAGIC) continue;

            uint32_t calc_crc = partition_crc32(tx_raw, STORAGE_POOL_RAW_TX_CRC_OFFSET);
            uint32_t stored_crc = sp_read_u32(tx_raw + STORAGE_POOL_RAW_TX_CRC_OFFSET);
            if (calc_crc != stored_crc) {
                serial_printf("[storage_pool] Corrupted journal entry detected at sector %llu slot %u\n",
                              sector_lba, e);
                continue;
            }

            storage_disk_tx_entry_t tx;
            storage_disk_tx_entry_init(&tx);
            storage_disk_tx_entry_from_raw(&tx, tx_raw);

            if (tx.tx_id >= s_next_tx_id) {
                s_next_tx_id = tx.tx_id + 1;
            }

            disk_tx_count++;

            if (tx.state == TX_STATE_PENDING) {
                serial_printf("[storage_pool] CRASH RECOVERY: Found uncommitted TX #%u (LBA=%llu, count=%u, state=PENDING)\n",
                              tx.tx_id, tx.lba, tx.count);

                /* Commit if media contents match data_crc, otherwise mark failed */
                bool data_intact = false;
                if (tx.count == 1 && s_storage_pool.state != STORAGE_POOL_STATE_CORRUPT) {
                    if (storage_pool_read_unlocked(tx.lba, 1, check_buf)) {
                        uint32_t disk_crc = partition_crc32(check_buf, 512);
                        if (disk_crc == tx.data_crc) {
                            data_intact = true;
                        }
                    }
                } else if (tx.count > 1 &&
                           s_storage_pool.state != STORAGE_POOL_STATE_CORRUPT &&
                           tx.lba <= s_storage_pool.total_capacity_sectors &&
                           (uint64_t)tx.count <= s_storage_pool.total_capacity_sectors - tx.lba) {
                    uint8_t *multi_buf = ((uint64_t)tx.count <= (uint64_t)(SIZE_MAX / 512u))
                        ? (uint8_t *)kmalloc((size_t)tx.count * 512u) : NULL;
                    if (multi_buf) {
                        if (storage_pool_read_unlocked(tx.lba, (uint64_t)tx.count, multi_buf)) {
                            uint32_t disk_crc = partition_crc32(multi_buf, (size_t)tx.count * 512u);
                            if (disk_crc == tx.data_crc) {
                                data_intact = true;
                            }
                        }
                        kfree(multi_buf);
                    }
                }

                if (data_intact) {
                    tx.state = TX_STATE_COMMITTED;
                    serial_printf("[storage_pool] CRASH RECOVERY: Data intact on disk. Committed TX #%u.\n", tx.tx_id);
                } else {
                    tx.state = TX_STATE_FAILED;
                    serial_printf("[storage_pool] CRASH RECOVERY: Write was incomplete. Rolled back TX #%u.\n", tx.tx_id);
                }

                tx.entry_crc = wal_entry_crc(&tx);
                storage_disk_tx_entry_to_raw(&tx, tx_raw);
                sector_modified = true;
                recovered_count++;
            }
            storage_disk_tx_entry_free(&tx);
        }

        if (sector_modified) {
            block_dev_write(bdev0, sector_lba, 1, sector_buf);
            block_dev_flush(bdev0);
        }
    }

    kfree(scratch);

    if (s_storage_pool.journal.total_tx_count < disk_tx_count) {
        s_storage_pool.journal.total_tx_count = disk_tx_count;
    }

    if (recovered_count > 0) {
        s_storage_pool.recovery_count += recovered_count;
        serial_printf("[storage_pool] Crash recovery completed: %u interrupted transaction(s) resolved.\n",
                      recovered_count);
        storage_pool_save_metadata_unlocked();
    }

    return (int)recovered_count;
}

int storage_pool_recover(void) {
    if (!s_storage_pool.initialized) storage_pool_init();
    spin_lock_nopreempt(&s_pool_lock);
    int res = storage_pool_recover_unlocked();
    spin_unlock_nopreempt(&s_pool_lock);
    return res;
}

int storage_pool_create_ex(const char *pool_uuid, const char *bdev_name) {
    spin_lock_nopreempt(&s_pool_lock);

    /* Validate target device before tearing down current pool state */
    block_device_t *target_bdev = NULL;
    if (bdev_name && *bdev_name) {
        target_bdev = block_dev_get(bdev_name);
        if (!target_bdev || target_bdev->total_sectors == 0) {
            serial_printf("[storage_pool] Cannot create storage pool: specified device '%s' not found or empty.\n", bdev_name);
            spin_unlock_nopreempt(&s_pool_lock);
            return -2;
        }
    }
    uint8_t *sec_buf = (uint8_t *)kmalloc(512);
    if (!sec_buf) {
        spin_unlock_nopreempt(&s_pool_lock);
        return -1;
    }
    if (!target_bdev) {
        /* Prefer non-bootable devices with an existing IPO_FS superblock */
        for (int pass = 0; pass < 2 && !target_bdev; pass++) {
            block_device_t *bdev = block_dev_get_list();
            while (bdev) {
                bool eligible = (pass == 1) || !(bdev->flags & BLOCK_DEV_BOOTABLE);
                if (eligible && bdev->total_sectors >= 4096 + 10) {
                    if ((block_dev_read(bdev, 4096, 1, sec_buf) && memcmp(sec_buf, "IPO_FS", 6) == 0) ||
                        (block_dev_read(bdev, 0, 1, sec_buf) && memcmp(sec_buf, "IPO_FS", 6) == 0)) {
                        target_bdev = bdev;
                        break;
                    }
                }
                bdev = bdev->next;
            }
        }
    }
    /* Fall back to any non-bootable device, then bootable */
    for (int pass = 0; pass < 2 && !target_bdev; pass++) {
        block_device_t *bdev = block_dev_get_list();
        while (bdev) {
            bool eligible = (pass == 1) || !(bdev->flags & BLOCK_DEV_BOOTABLE);
            if (eligible && bdev->total_sectors >= 4096 + 10) {
                target_bdev = bdev;
                break;
            }
            bdev = bdev->next;
        }
    }
    if (!target_bdev) {
        target_bdev = block_dev_get_list();
    }

    if (!target_bdev || target_bdev->total_sectors == 0) {
        serial_printf("[storage_pool] Cannot create storage pool: no suitable block device found.\n");
        kfree(sec_buf);
        spin_unlock_nopreempt(&s_pool_lock);
        return -2;
    }

    storage_pool_cleanup_unlocked();

    memset(&s_storage_pool, 0, sizeof(s_storage_pool));
    s_storage_pool.member_capacity = 4;
    s_storage_pool.members = (pool_member_t *)kmalloc(s_storage_pool.member_capacity * sizeof(pool_member_t));
    if (!s_storage_pool.members) {
        kfree(sec_buf);
        spin_unlock_nopreempt(&s_pool_lock);
        return -1;
    }
    memset(s_storage_pool.members, 0, s_storage_pool.member_capacity * sizeof(pool_member_t));
    s_storage_pool.magic = STORAGE_POOL_MAGIC;
    s_storage_pool.chunk_size_sectors = 2048; /* 1 MiB extents */
    s_storage_pool.generation = 1;
    s_storage_pool.recovery_count = 0;
    s_storage_pool.state = STORAGE_POOL_STATE_ONLINE;

    s_storage_pool.sb_lba = STORAGE_POOL_PRIMARY_SB_LBA;
    s_storage_pool.journal_lba = STORAGE_POOL_JOURNAL_LBA;
    s_storage_pool.backup_sb_lba = STORAGE_POOL_BACKUP_SB_LBA;

    if (pool_uuid && *pool_uuid) {
        size_t ulen = strlen(pool_uuid);
        storage_pool_set_pool_uuid((const uint8_t *)pool_uuid, ulen);
    } else if (target_bdev->name) {
        storage_pool_set_pool_uuid((const uint8_t *)target_bdev->name, strlen(target_bdev->name));
    }

    pool_member_t *m = &s_storage_pool.members[0];
    pool_member_init(m);
    pool_member_set_name(m, target_bdev->name);
    m->bdev = target_bdev;
    m->start_pool_lba = 0;
    m->capacity_sectors = target_bdev->total_sectors;
    m->online = true;
    if (target_bdev->name) {
        pool_member_set_uuid(m, (const uint8_t *)target_bdev->name, strlen(target_bdev->name));
    }

    target_bdev->flags |= BLOCK_DEV_POOL_MEMBER;
    s_storage_pool.total_capacity_sectors = target_bdev->total_sectors;
    s_storage_pool.member_count = 1;
    s_storage_pool.initialized = true;

    /* Clear on-disk WAL region on member 0 */
    if (s_storage_pool.members[0].bdev) {
        memset(sec_buf, 0, 512);
        for (uint32_t s = 0; s < STORAGE_POOL_JOURNAL_SECTORS; s++) {
            block_dev_write(s_storage_pool.members[0].bdev, s_storage_pool.journal_lba + s, 1, sec_buf);
        }
        block_dev_flush(s_storage_pool.members[0].bdev);
    }
    kfree(sec_buf);

    storage_pool_save_metadata_unlocked();

    spin_unlock_nopreempt(&s_pool_lock);

    serial_printf("[storage_pool] Created persistent pool '%.16s' on '%s': %u members, %llu sectors (%llu MiB)\n",
                  s_storage_pool.pool_uuid ? (const char *)s_storage_pool.pool_uuid : "Unknown",
                  target_bdev->name,
                  s_storage_pool.member_count,
                  s_storage_pool.total_capacity_sectors,
                  s_storage_pool.total_capacity_sectors / 2048ull);

    return 0;
}

int storage_pool_create(const char *pool_uuid) {
    return storage_pool_create_ex(pool_uuid, NULL);
}

int storage_pool_init(void) {
    if (s_storage_pool.initialized) return 0;

    spinlock_init(&s_pool_lock);
    spin_lock_nopreempt(&s_pool_lock);

    int load_res = storage_pool_load_metadata_unlocked();

    if (load_res == 0) {
        s_storage_pool.initialized = true;
        storage_pool_recover_unlocked();

        spin_unlock_nopreempt(&s_pool_lock);

        printf("[storage_pool] Restored from persistent disk metadata: state=%s, %u member(s), %llu sectors (%llu MiB)\n",
                      storage_pool_get_state_str(),
                      s_storage_pool.member_count,
                      s_storage_pool.total_capacity_sectors,
                      s_storage_pool.total_capacity_sectors / 2048ull);
        return 0;
    }

    spin_unlock_nopreempt(&s_pool_lock);

    /* No superblock found on any device: initialize a fresh pool */
    printf("[storage_pool] No persistent superblock found on disk. Initializing default pool...\n");
    return storage_pool_create(NULL);
}

bool storage_pool_is_initialized(void) {
    return s_storage_pool.initialized;
}

uint64_t storage_pool_get_capacity(void) {
    if (!s_storage_pool.initialized) storage_pool_init();
    return s_storage_pool.total_capacity_sectors;
}

static void get_fs_stats(uint32_t *out_blk_used, uint32_t *out_blk_total,
                         uint32_t *out_ino_used, uint32_t *out_ino_total) {
    if (out_blk_used) *out_blk_used = 0;
    if (out_blk_total) *out_blk_total = 0;
    if (out_ino_used) *out_ino_used = 0;
    if (out_ino_total) *out_ino_total = 0;
    if (!fs_mounted) return;

    uint32_t data_start = (uint32_t)sb.data_blocks_start;
    uint32_t total = (sb.fs_size_blocks > data_start)
                     ? (uint32_t)(sb.fs_size_blocks - data_start) : 0;
    if (out_blk_total) *out_blk_total = total;
    if (out_blk_used && total > 0) {
        *out_blk_used = bitmap_count_set(sb.block_bitmap_start, total);
    }
    uint64_t ino_total = 0, ino_used = 0;
    if (ipo_fs_get_inode_stats(&ino_total, &ino_used, NULL, NULL)) {
        if (out_ino_total) *out_ino_total = (uint32_t)ino_total;
        if (out_ino_used) *out_ino_used = (uint32_t)ino_used;
    } else {
        uint32_t primary = sb.primary_inodes ? sb.primary_inodes : (uint32_t)sb.inode_count;
        if (out_ino_total) *out_ino_total = (uint32_t)sb.inode_count;
        if (out_ino_used && primary > 0) {
            *out_ino_used = bitmap_count_set(sb.inode_bitmap_start, primary) + (uint32_t)sb.dynamic_inodes_used;
        }
    }
}

uint64_t storage_pool_get_used(void) {
    if (fs_mounted) {
        uint32_t blk_used = 0;
        get_fs_stats(&blk_used, NULL, NULL, NULL);
        uint32_t block_size = (sb.block_size >= 512u) ? (uint32_t)sb.block_size : 4096u;
        return (uint64_t)blk_used * (uint64_t)(block_size / 512u);
    }
    return 0;
}

uint64_t storage_pool_get_free(void) {
    uint64_t cap = storage_pool_get_capacity();
    uint64_t used = storage_pool_get_used();
    return (cap > used) ? (cap - used) : 0;
}

uint32_t storage_pool_get_member_count(void) {
    if (!s_storage_pool.initialized) storage_pool_init();
    return s_storage_pool.member_count;
}

int storage_pool_add_device(block_device_t *bdev) {
    if (!bdev || !bdev->name || bdev->total_sectors == 0) return -1;
    if (!s_storage_pool.initialized) storage_pool_init();

    spin_lock_nopreempt(&s_pool_lock);

    /* Re-attach offline member if already registered */
    for (uint32_t i = 0; i < s_storage_pool.member_count; i++) {
        if ((s_storage_pool.members[i].bdev_name && strcmp(s_storage_pool.members[i].bdev_name, bdev->name) == 0) ||
            s_storage_pool.members[i].bdev == bdev) {
            if (!s_storage_pool.members[i].online) {
                s_storage_pool.members[i].bdev = bdev;
                s_storage_pool.members[i].online = true;
                bool all_online = true;
                for (uint32_t k = 0; k < s_storage_pool.member_count; k++) {
                    if (!s_storage_pool.members[k].online) {
                        all_online = false;
                        break;
                    }
                }
                if (all_online) s_storage_pool.state = STORAGE_POOL_STATE_ONLINE;
                storage_pool_save_metadata_unlocked();
                spin_unlock_nopreempt(&s_pool_lock);
                serial_printf("[storage_pool] Re-attached member '%s', state now %s\n",
                              bdev->name, storage_pool_get_state_str());
                return 0;
            }
            spin_unlock_nopreempt(&s_pool_lock);
            return 0;
        }
    }

    if (s_storage_pool.member_count >= s_storage_pool.member_capacity) {
        if (s_storage_pool.member_capacity > UINT32_MAX / 2u ||
            (size_t)(s_storage_pool.member_capacity ? s_storage_pool.member_capacity * 2u : 4u) > SIZE_MAX / sizeof(pool_member_t)) {
            spin_unlock_nopreempt(&s_pool_lock);
            return -2;
        }
        uint32_t new_cap = s_storage_pool.member_capacity ? s_storage_pool.member_capacity * 2u : 4u;
        pool_member_t *nm = (pool_member_t *)krealloc(s_storage_pool.members, new_cap * sizeof(pool_member_t));
        if (!nm) {
            spin_unlock_nopreempt(&s_pool_lock);
            return -2;
        }
        s_storage_pool.members = nm;
        s_storage_pool.member_capacity = new_cap;
    }

    uint32_t idx = s_storage_pool.member_count;
    pool_member_t *m = &s_storage_pool.members[idx];
    pool_member_init(m);
    pool_member_set_name(m, bdev->name);
    m->bdev = bdev;
    m->start_pool_lba = s_storage_pool.total_capacity_sectors;
    m->capacity_sectors = bdev->total_sectors;
    m->online = true;
    if (bdev->name) {
        pool_member_set_uuid(m, (const uint8_t *)bdev->name, strlen(bdev->name));
    }

    bdev->flags |= BLOCK_DEV_POOL_MEMBER;
    s_storage_pool.total_capacity_sectors += bdev->total_sectors;
    s_storage_pool.member_count++;

    in_memory_journal_record(TX_OP_CHECK, m->start_pool_lba, 0, TX_STATE_COMMITTED, 0);

    storage_pool_save_metadata_unlocked();

    spin_unlock_nopreempt(&s_pool_lock);

    serial_printf("[storage_pool] Attached member '%s' (+%llu sectors, total %llu)\n",
                  bdev->name, bdev->total_sectors, s_storage_pool.total_capacity_sectors);
    return 0;
}

static bool storage_pool_verify_span_unlocked(uint64_t pool_lba, uint64_t count, const char *op_name) {
    uint64_t span_lba = pool_lba;
    uint64_t span_rem = count;

    for (uint32_t m = 0; m < s_storage_pool.member_count && span_rem > 0ULL; m++) {
        pool_member_t *mem = &s_storage_pool.members[m];
        uint64_t mem_end = mem->start_pool_lba + mem->capacity_sectors;

        if (span_lba >= mem->start_pool_lba && span_lba < mem_end) {
            if (!mem->online || !mem->bdev) {
                serial_printf("[storage_pool] %s rejected: target sector %llu resides on offline member [%u] '%s'\n",
                              op_name, span_lba, m, mem->bdev_name ? mem->bdev_name : "unknown");
                return false;
            }
            uint64_t avail = mem_end - span_lba;
            uint64_t chunk = (span_rem < avail) ? span_rem : avail;
            span_lba += chunk;
            span_rem -= chunk;
        }
    }

    return span_rem == 0ULL;
}

static bool storage_pool_read_unlocked(uint64_t pool_lba, uint64_t count, void *buf) {
    if (count == 0ULL || buf == NULL) return false;

    if (count > s_storage_pool.total_capacity_sectors ||
        pool_lba > s_storage_pool.total_capacity_sectors - count) {
        serial_printf("[storage_pool] Read out of bounds: lba=%llu count=%llu total=%llu\n",
                      pool_lba, count, s_storage_pool.total_capacity_sectors);
        return false;
    }

    if (!storage_pool_verify_span_unlocked(pool_lba, count, "Read")) {
        return false;
    }

    uint64_t curr_lba = pool_lba;
    uint8_t *curr_buf = (uint8_t *)buf;
    uint64_t remaining = count;

    for (uint32_t m = 0; m < s_storage_pool.member_count && remaining > 0ULL; m++) {
        pool_member_t *mem = &s_storage_pool.members[m];
        uint64_t mem_end = mem->start_pool_lba + mem->capacity_sectors;

        if (curr_lba >= mem->start_pool_lba && curr_lba < mem_end) {
            uint64_t offset_in_member = curr_lba - mem->start_pool_lba;
            uint64_t avail_in_member = mem->capacity_sectors - offset_in_member;
            uint64_t chunk = (remaining < avail_in_member) ? remaining : avail_in_member;

            uint64_t max_chunk = (uint64_t)(SIZE_MAX / 512u);
            if (max_chunk == 0ULL) return false;
            if (chunk > max_chunk) chunk = max_chunk;
            if (!block_dev_read(mem->bdev, offset_in_member, chunk, curr_buf)) {
                serial_printf("[storage_pool] Read failed on member '%s' at lba %llu\n",
                              mem->bdev_name, offset_in_member);
                return false;
            }

            curr_lba += chunk;
            curr_buf += (size_t)chunk * 512u;
            remaining -= chunk;
        }
    }

    return (remaining == 0ULL);
}

bool storage_pool_read(uint64_t pool_lba, uint64_t count, void *buf) {
    if (!s_storage_pool.initialized) storage_pool_init();
    spin_lock_nopreempt(&s_pool_lock);
    bool ok = storage_pool_read_unlocked(pool_lba, count, buf);
    spin_unlock_nopreempt(&s_pool_lock);
    return ok;
}

static bool storage_pool_write_members_unlocked(uint64_t pool_lba, uint64_t count,
                                              const void *buf, bool flush_each) {
    uint64_t curr_lba = pool_lba;
    const uint8_t *curr_buf = (const uint8_t *)buf;
    uint64_t remaining = count;

    for (uint32_t m = 0; m < s_storage_pool.member_count && remaining > 0ULL; m++) {
        pool_member_t *mem = &s_storage_pool.members[m];
        uint64_t mem_end = mem->start_pool_lba + mem->capacity_sectors;

        if (curr_lba >= mem->start_pool_lba && curr_lba < mem_end) {
            uint64_t offset_in_member = curr_lba - mem->start_pool_lba;
            uint64_t avail_in_member = mem->capacity_sectors - offset_in_member;
            uint64_t chunk = (remaining < avail_in_member) ? remaining : avail_in_member;

            if (!block_dev_write(mem->bdev, offset_in_member, chunk, curr_buf)) {
                serial_printf("[storage_pool] Write failed on member '%s' at lba %llu\n",
                              mem->bdev_name, offset_in_member);
                return false;
            }

            if (flush_each) {
                block_dev_flush(mem->bdev);
            }

            curr_lba += chunk;
            curr_buf += (size_t)chunk * 512u;
            remaining -= chunk;
        }
    }

    return (remaining == 0ULL);
}

static bool storage_pool_write_unlocked(uint64_t pool_lba, uint64_t count, const void *buf) {
    if (count == 0ULL || buf == NULL) return false;

    if (count > s_storage_pool.total_capacity_sectors ||
        pool_lba > s_storage_pool.total_capacity_sectors - count) {
        serial_printf("[storage_pool] Write out of bounds: lba=%llu count=%llu total=%llu\n",
                      pool_lba, count, s_storage_pool.total_capacity_sectors);
        return false;
    }

    if (!storage_pool_verify_span_unlocked(pool_lba, count, "Write")) {
        return false;
    }

    uint64_t max_wal_chunk = (uint64_t)(SIZE_MAX / 512u);
    if (max_wal_chunk > (uint64_t)UINT32_MAX) {
        max_wal_chunk = (uint64_t)UINT32_MAX;
    }
    if (max_wal_chunk == 0ULL) max_wal_chunk = 1ULL;

    uint64_t curr_lba = pool_lba;
    uint64_t remaining = count;
    const uint8_t *curr_buf = (const uint8_t *)buf;

    while (remaining > 0ULL) {
        uint64_t chunk = (remaining > max_wal_chunk) ? max_wal_chunk : remaining;
        uint32_t data_crc = partition_crc32(curr_buf, (size_t)chunk * 512u);

        /* Record PENDING WAL entry on disk before writing target sectors */
        storage_journal_t *j = &s_storage_pool.journal;
        uint32_t slot = j->head % (uint32_t)STORAGE_DISK_WAL_SLOTS;
        in_memory_journal_record(TX_OP_WRITE, curr_lba, chunk, TX_STATE_PENDING, data_crc);

        storage_disk_tx_entry_t d_entry;
        storage_disk_tx_entry_init(&d_entry);
        d_entry.magic = STORAGE_JOURNAL_ENTRY_MAGIC;
        d_entry.tx_id = (j->entries_cap > 0 && j->head > 0) ? j->entries[(j->head - 1) % j->entries_cap].tx_id : s_next_tx_id++;
        d_entry.op = (uint16_t)TX_OP_WRITE;
        d_entry.state = (uint16_t)TX_STATE_PENDING;
        d_entry.lba = curr_lba;
        d_entry.count = (uint32_t)chunk;
        d_entry.timestamp = timer_millis();
        d_entry.data_crc = data_crc;
        d_entry.entry_crc = wal_entry_crc(&d_entry);

        /* Flush #1: PENDING must hit disk before target data writes begin */
        disk_journal_write_entry(slot, &d_entry, true);

        /* Flush #2: data must hit disk before marking COMMITTED */
        bool write_ok = storage_pool_write_members_unlocked(curr_lba, chunk, curr_buf, true);

        /* Update WAL entry to COMMITTED/FAILED without a redundant 3rd flush:
         * if lost before power-off, recovery verifies data_crc (already flushed) and commits/rolls back. */
        d_entry.state = write_ok ? (uint16_t)TX_STATE_COMMITTED : (uint16_t)TX_STATE_FAILED;
        d_entry.entry_crc = wal_entry_crc(&d_entry);
        disk_journal_write_entry(slot, &d_entry, false);
        storage_disk_tx_entry_free(&d_entry);

        in_memory_journal_update_last(write_ok ? TX_STATE_COMMITTED : TX_STATE_FAILED);
        if (!write_ok) {
            return false;
        }

        curr_lba += chunk;
        curr_buf += (size_t)chunk * 512u;
        remaining -= chunk;
    }

    return true;
}

bool storage_pool_write(uint64_t pool_lba, uint64_t count, const void *buf) {
    if (!s_storage_pool.initialized) storage_pool_init();
    spin_lock_nopreempt(&s_pool_lock);
    bool ok = storage_pool_write_unlocked(pool_lba, count, buf);
    spin_unlock_nopreempt(&s_pool_lock);
    return ok;
}

bool storage_pool_write_raw(uint64_t pool_lba, uint64_t count, const void *buf) {
    if (count == 0ULL || buf == NULL) return false;
    if (!s_storage_pool.initialized) storage_pool_init();
    spin_lock_nopreempt(&s_pool_lock);
    if (count > s_storage_pool.total_capacity_sectors ||
        pool_lba > s_storage_pool.total_capacity_sectors - count ||
        !storage_pool_verify_span_unlocked(pool_lba, count, "RawWrite")) {
        spin_unlock_nopreempt(&s_pool_lock);
        return false;
    }
    bool ok = storage_pool_write_members_unlocked(pool_lba, count, buf, false);
    spin_unlock_nopreempt(&s_pool_lock);
    return ok;
}

bool storage_pool_flush(void) {
    if (!s_storage_pool.initialized) return true;
    spin_lock_nopreempt(&s_pool_lock);
    for (uint32_t m = 0; m < s_storage_pool.member_count; m++) {
        if (s_storage_pool.members[m].online && s_storage_pool.members[m].bdev) {
            block_dev_flush(s_storage_pool.members[m].bdev);
        }
    }
    in_memory_journal_record(TX_OP_FLUSH, 0, 0, TX_STATE_COMMITTED, 0);
    spin_unlock_nopreempt(&s_pool_lock);
    return true;
}

int storage_pool_check(void) {
    if (!s_storage_pool.initialized) storage_pool_init();

    uint8_t *sec_buf = (uint8_t *)kmalloc(512);
    if (!sec_buf) return -1;

    spin_lock_nopreempt(&s_pool_lock);

    printf("=== Storage Pool Integrity Check ===\n");
    printf("  Pool UUID:       %.16s\n",
           (s_storage_pool.pool_uuid && s_storage_pool.pool_uuid[0]) ? (const char *)s_storage_pool.pool_uuid : "Unknown");
    printf("  Pool Status:     %s\n", storage_pool_get_state_str());
    printf("  Generation:      %u\n", s_storage_pool.generation);
    printf("  Recoveries:      %u\n", s_storage_pool.recovery_count);
    printf("  Member Count:    %u\n\n", s_storage_pool.member_count);

    int errors = 0;

    for (uint32_t m = 0; m < s_storage_pool.member_count; m++) {
        pool_member_t *mem = &s_storage_pool.members[m];
        printf("  [Member %u: %s]\n", m, (mem->bdev_name && mem->bdev_name[0]) ? mem->bdev_name : "Unknown");

        if (!mem->bdev || !mem->online) {
            printf("    Status:        OFFLINE / MISSING (FAIL)\n");
            errors++;
            continue;
        }

        if (!block_dev_read(mem->bdev, 0, 1, sec_buf)) {
            printf("    Sector 0:      I/O Error (FAIL)\n");
            errors++;
        } else {
            printf("    Sector 0:      Read Verified (OK)\n");
        }

        uint64_t sb_lba = s_storage_pool.sb_lba ? s_storage_pool.sb_lba : STORAGE_POOL_PRIMARY_SB_LBA;
        uint64_t backup_sb_lba = s_storage_pool.backup_sb_lba ? s_storage_pool.backup_sb_lba : STORAGE_POOL_BACKUP_SB_LBA;

        if (block_dev_read(mem->bdev, sb_lba, 1, sec_buf)) {
            uint32_t magic = sp_read_u32(sec_buf + 0u);
            uint32_t gen = sp_read_u32(sec_buf + 56u);
            uint32_t c_crc = partition_crc32(sec_buf, 508);
            uint32_t stored_crc = sp_read_u32(sec_buf + 508u);
            if (magic == STORAGE_POOL_MAGIC && c_crc == stored_crc) {
                printf("    Primary SB:    LBA %llu Verified (OK, Gen %u, CRC 0x%08X)\n",
                       sb_lba, gen, stored_crc);
            } else {
                printf("    Primary SB:    LBA %llu CORRUPT (FAIL, magic=0x%08X, crc=0x%08X, expected=0x%08X)\n",
                       sb_lba, magic, stored_crc, c_crc);
                errors++;
            }
        } else {
            printf("    Primary SB:    LBA %llu Read Error (FAIL)\n", sb_lba);
            errors++;
        }

        if (block_dev_read(mem->bdev, backup_sb_lba, 1, sec_buf)) {
            uint32_t magic = sp_read_u32(sec_buf + 0u);
            uint32_t gen = sp_read_u32(sec_buf + 56u);
            uint32_t b_crc = partition_crc32(sec_buf, 508);
            uint32_t stored_b_crc = sp_read_u32(sec_buf + 508u);
            if (magic == STORAGE_POOL_MAGIC && b_crc == stored_b_crc) {
                printf("    Backup SB:     LBA %llu Verified (OK, Gen %u, CRC 0x%08X)\n",
                       backup_sb_lba, gen, stored_b_crc);
            } else {
                printf("    Backup SB:     LBA %llu CORRUPT (FAIL, crc=0x%08X, expected=0x%08X)\n",
                       backup_sb_lba, stored_b_crc, b_crc);
                errors++;
            }
        } else {
            printf("    Backup SB:     LBA %llu Read Error (FAIL)\n", backup_sb_lba);
            errors++;
        }

        partition_table_t ptable;
        int parts = partition_scan(mem->bdev, &ptable);
        if (parts >= 0) {
            const char *ptype = (ptable.type == PARTITION_TABLE_MBR) ? "MBR" :
                                (ptable.type == PARTITION_TABLE_GPT) ? "GPT" : "Raw";
            printf("    Partitions:    %s (%d partition%s detected)\n",
                   ptype, parts, parts == 1 ? "" : "s");
        }
        partition_free_table(&ptable);
    }

    uint64_t journal_start = s_storage_pool.journal_lba ? s_storage_pool.journal_lba : STORAGE_POOL_JOURNAL_LBA;
    printf("\n  [WAL On-Disk Journal (LBA %llu..%llu)]\n",
           journal_start, journal_start + STORAGE_POOL_JOURNAL_SECTORS - 1);

    uint32_t valid_entries = 0;
    uint32_t pending_entries = 0;
    uint32_t committed_entries = 0;
    uint32_t failed_entries = 0;

    if (s_storage_pool.member_count > 0 && s_storage_pool.members != NULL &&
        s_storage_pool.members[0].online && s_storage_pool.members[0].bdev) {
        for (uint32_t s = 0; s < STORAGE_POOL_JOURNAL_SECTORS; s++) {
            if (block_dev_read(s_storage_pool.members[0].bdev, journal_start + s, 1, sec_buf)) {
                for (uint32_t e = 0; e < STORAGE_ENTRIES_PER_SECTOR; e++) {
                    const uint8_t *tx_raw = sec_buf + ((size_t)e * STORAGE_POOL_RAW_TX_SIZE);
                    if (sp_read_u32(tx_raw + 0u) == STORAGE_JOURNAL_ENTRY_MAGIC) {
                        uint32_t c_crc = partition_crc32(tx_raw, STORAGE_POOL_RAW_TX_CRC_OFFSET);
                        uint32_t stored_crc = sp_read_u32(tx_raw + STORAGE_POOL_RAW_TX_CRC_OFFSET);
                        if (c_crc == stored_crc) {
                            uint16_t state = sp_read_u16(tx_raw + 10u);
                            valid_entries++;
                            if (state == TX_STATE_PENDING) pending_entries++;
                            else if (state == TX_STATE_COMMITTED) committed_entries++;
                            else if (state == TX_STATE_FAILED) failed_entries++;
                        } else {
                            printf("    Journal Slot %u: CRC Mismatch (FAIL)\n", s * STORAGE_ENTRIES_PER_SECTOR + e);
                            errors++;
                        }
                    }
                }
            }
        }
        printf("    Total Valid Entries: %u (Committed: %u, Pending: %u, Failed: %u)\n",
               valid_entries, committed_entries, pending_entries, failed_entries);
    } else {
        printf("    Primary member unavailable to read journal.\n");
        errors++;
    }

    printf("\n=== Check Summary ===\n");
    if (errors == 0 && s_storage_pool.state == STORAGE_POOL_STATE_ONLINE) {
        printf("  Result: Storage Pool is Healthy, Persistent, and Consistent.\n");
    } else if (s_storage_pool.state == STORAGE_POOL_STATE_DEGRADED) {
        printf("  Result: Storage Pool is in DEGRADED State (%d issue(s)). Survived data accessible.\n", errors);
    } else {
        printf("  Result: Storage Pool has %d issue(s). Action required.\n", errors);
    }

    spin_unlock_nopreempt(&s_pool_lock);
    kfree(sec_buf);
    return errors;
}

void storage_pool_print_status(void) {
    if (!s_storage_pool.initialized) storage_pool_init();

    spin_lock_nopreempt(&s_pool_lock);
    uint64_t cap = s_storage_pool.total_capacity_sectors;
    uint32_t cap_mb = (uint32_t)((cap * 512ull) / (1024ull * 1024ull));

    printf("=== Unified Storage Pool Status ===\n");
    printf("  Pool UUID:        %.16s\n",
           (s_storage_pool.pool_uuid && s_storage_pool.pool_uuid[0]) ? (const char *)s_storage_pool.pool_uuid : "Unknown");
    printf("  Status:           %s\n", storage_pool_get_state_str());
    printf("  Generation:       %u\n", s_storage_pool.generation);
    uint64_t sb_lba = s_storage_pool.sb_lba ? s_storage_pool.sb_lba : STORAGE_POOL_PRIMARY_SB_LBA;
    uint64_t backup_sb_lba = s_storage_pool.backup_sb_lba ? s_storage_pool.backup_sb_lba : STORAGE_POOL_BACKUP_SB_LBA;
    uint64_t journal_start = s_storage_pool.journal_lba ? s_storage_pool.journal_lba : STORAGE_POOL_JOURNAL_LBA;

    printf("  Primary SB:       Sector %llu (Backup: Sector %llu)\n",
           sb_lba, backup_sb_lba);
    printf("  WAL Journal:      Sectors %llu..%llu (%u sectors, %u slots)\n",
           journal_start,
           journal_start + STORAGE_POOL_JOURNAL_SECTORS - 1,
           STORAGE_POOL_JOURNAL_SECTORS, (uint32_t)STORAGE_DISK_WAL_SLOTS);
    printf("  Total Capacity:   %llu sectors (%u MiB)\n", cap, cap_mb);
    printf("  Chunk/Extent:     %u sectors (%u KiB)\n",
           s_storage_pool.chunk_size_sectors, (s_storage_pool.chunk_size_sectors * 512u) / 1024u);
    printf("  Member Disks:     %u\n", s_storage_pool.member_count);

    for (uint32_t m = 0; m < s_storage_pool.member_count; m++) {
        pool_member_t *mem = &s_storage_pool.members[m];
        uint32_t mem_mb = (uint32_t)((mem->capacity_sectors * 512ull) / (1024ull * 1024ull));
        printf("    [%u] %-10s Offset: %-10llu Sectors: %-10llu Size: %-6u MiB Status: %s\n",
               m, (mem->bdev_name && mem->bdev_name[0]) ? mem->bdev_name : "Unknown",
               mem->start_pool_lba, mem->capacity_sectors,
               mem_mb, mem->online ? "ONLINE" : "OFFLINE / MISSING");
    }

    printf("  Transaction Journal Stats:\n");
    printf("    Total Transactions:  %u\n", s_storage_pool.journal.total_tx_count);
    printf("    Active Transactions: %u\n", s_storage_pool.journal.active_tx_count);
    printf("    Journal Capacity:    %u on-disk slots (%u in-memory entries)\n",
           (uint32_t)STORAGE_DISK_WAL_SLOTS, (uint32_t)s_storage_pool.journal.entries_cap);
    spin_unlock_nopreempt(&s_pool_lock);
}

void storage_pool_print_usage(void) {
    if (!s_storage_pool.initialized) storage_pool_init();

    spin_lock_nopreempt(&s_pool_lock);
    uint64_t cap_sectors = s_storage_pool.total_capacity_sectors;
    spin_unlock_nopreempt(&s_pool_lock);

    /* Release s_pool_lock before calling get_fs_stats() (which calls storage_pool_read()!) */
    uint32_t blk_used = 0, blk_total = 0;
    uint32_t ino_used = 0, ino_total = 0;
    if (fs_mounted) {
        get_fs_stats(&blk_used, &blk_total, &ino_used, &ino_total);
    }

    uint64_t cap_mb = (cap_sectors * 512ull) / (1024ull * 1024ull);
    uint32_t block_size = (fs_mounted && sb.block_size >= 512u) ? (uint32_t)sb.block_size : 512u;
    uint64_t used_sectors = (uint64_t)blk_used * (uint64_t)(block_size / 512u);
    uint64_t free_sectors = (cap_sectors > used_sectors) ? (cap_sectors - used_sectors) : 0;
    uint64_t used_mb = (used_sectors * 512ull) / (1024ull * 1024ull);
    uint64_t free_mb = (free_sectors * 512ull) / (1024ull * 1024ull);
    uint32_t pct = (cap_sectors > 0) ? (uint32_t)((used_sectors * 100ull) / cap_sectors) : 0;

    printf("=== Storage Pool Usage ===\n");
    printf("  Total Volume Size: %llu MiB (%llu sectors)\n", cap_mb, cap_sectors);
    printf("  Used Volume Space: %llu MiB (%llu sectors, %u%%)\n", used_mb, used_sectors, pct);
    printf("  Free Volume Space: %llu MiB (%llu sectors)\n", free_mb, free_sectors);
    printf("  Pool Status:       %s\n", storage_pool_get_state_str());

    if (fs_mounted) {
        printf("  Active Filesystem: %.6s (Block size: %u bytes, Total inodes: %u, Used inodes: %u)\n",
               (const char *)&sb.magic, sb.block_size, ino_total, ino_used);
    } else {
        printf("  Active Filesystem: None / Unformatted\n");
    }

    printf("\n  Member Drive Breakdown:\n");
    spin_lock_nopreempt(&s_pool_lock);
    for (uint32_t m = 0; m < s_storage_pool.member_count; m++) {
        pool_member_t *mem = &s_storage_pool.members[m];
        uint32_t m_mb = (uint32_t)((mem->capacity_sectors * 512ull) / (1024ull * 1024ull));
        uint32_t m_pct = (cap_sectors > 0) ? (uint32_t)((mem->capacity_sectors * 100ull) / cap_sectors) : 0;
        uint64_t end_lba = mem->capacity_sectors > 0 ? (mem->start_pool_lba + mem->capacity_sectors - 1u) : mem->start_pool_lba;
        printf("    %-10s: %-6u MiB (Pool Extent [%llu..%llu], %u%% of Pool) [%s]\n",
               (mem->bdev_name && mem->bdev_name[0]) ? mem->bdev_name : "Unknown",
               m_mb, mem->start_pool_lba, end_lba, m_pct,
               mem->online ? "ONLINE" : "OFFLINE");
    }
    spin_unlock_nopreempt(&s_pool_lock);
}

void storage_pool_disk_member_init(storage_pool_disk_member_t *m) {
    if (!m) return;
    memset(m, 0, sizeof(*m));
}

void storage_pool_disk_member_free(storage_pool_disk_member_t *m) {
    if (!m) return;
    if (m->uuid) {
        kfree(m->uuid);
        m->uuid = NULL;
    }
    m->uuid_len = 0;
    m->uuid_cap = 0;

    if (m->bdev_name) {
        kfree(m->bdev_name);
        m->bdev_name = NULL;
    }
    m->bdev_name_len = 0;
    m->bdev_name_cap = 0;
}

int storage_pool_disk_member_set_uuid(storage_pool_disk_member_t *m, const uint8_t *uuid, size_t len) {
    if (!m) return -1;
    if (m->uuid) {
        kfree(m->uuid);
        m->uuid = NULL;
    }
    m->uuid_len = 0;
    m->uuid_cap = 0;
    if (!uuid || len == 0) return 0;
    m->uuid = (uint8_t *)kmalloc(len);
    if (!m->uuid) return -1;
    memcpy(m->uuid, uuid, len);
    m->uuid_len = len;
    m->uuid_cap = len;
    return 0;
}

int storage_pool_disk_member_set_bdev_name(storage_pool_disk_member_t *m, const char *name) {
    if (!m) return -1;
    if (m->bdev_name) {
        kfree(m->bdev_name);
        m->bdev_name = NULL;
    }
    m->bdev_name_len = 0;
    m->bdev_name_cap = 0;
    if (!name) return 0;
    size_t len = strlen(name);
    size_t cap = len + 1;
    m->bdev_name = (char *)kmalloc(cap);
    if (!m->bdev_name) return -1;
    memcpy(m->bdev_name, name, len);
    m->bdev_name[len] = '\0';
    m->bdev_name_len = len;
    m->bdev_name_cap = cap;
    return 0;
}

int storage_pool_disk_member_copy(storage_pool_disk_member_t *dst, const storage_pool_disk_member_t *src) {
    if (!dst) return -1;
    storage_pool_disk_member_free(dst);
    if (!src) return 0;
    dst->member_index = src->member_index;
    dst->flags = src->flags;
    dst->start_pool_lba = src->start_pool_lba;
    dst->capacity_sectors = src->capacity_sectors;
    if (src->uuid && src->uuid_len > 0) {
        storage_pool_disk_member_set_uuid(dst, src->uuid, src->uuid_len);
    }
    if (src->bdev_name) {
        storage_pool_disk_member_set_bdev_name(dst, src->bdev_name);
    }
    return 0;
}

void storage_pool_disk_member_from_raw(storage_pool_disk_member_t *m, const void *raw_ptr) {
    if (!m || !raw_ptr) return;
    const uint8_t *raw = (const uint8_t *)raw_ptr;
    storage_pool_disk_member_free(m);
    storage_pool_disk_member_set_uuid(m, raw + 0u, STORAGE_POOL_RAW_MEMBER_UUID_SIZE);
    m->member_index = raw[16];
    m->flags = raw[17];
    char *name_buf = (char *)kmalloc(STORAGE_POOL_RAW_MEMBER_NAME_SIZE + 1u);
    if (name_buf) {
        memcpy(name_buf, raw + 18u, STORAGE_POOL_RAW_MEMBER_NAME_SIZE);
        name_buf[STORAGE_POOL_RAW_MEMBER_NAME_SIZE] = '\0';
        storage_pool_disk_member_set_bdev_name(m, name_buf);
        kfree(name_buf);
    }
    m->start_pool_lba = sp_read_u64(raw + 32u);
    m->capacity_sectors = sp_read_u64(raw + 40u);
}

void storage_pool_disk_member_to_raw(const storage_pool_disk_member_t *m, void *raw_ptr) {
    if (!raw_ptr) return;
    uint8_t *raw = (uint8_t *)raw_ptr;
    memset(raw, 0, STORAGE_POOL_RAW_MEMBER_SIZE);
    if (!m) return;
    if (m->uuid && m->uuid_len > 0) {
        size_t n = m->uuid_len < STORAGE_POOL_RAW_MEMBER_UUID_SIZE ? m->uuid_len : STORAGE_POOL_RAW_MEMBER_UUID_SIZE;
        memcpy(raw + 0u, m->uuid, n);
    }
    raw[16] = m->member_index;
    raw[17] = m->flags;
    if (m->bdev_name) {
        size_t n = strlen(m->bdev_name);
        if (n >= STORAGE_POOL_RAW_MEMBER_NAME_SIZE) n = STORAGE_POOL_RAW_MEMBER_NAME_SIZE - 1u;
        memcpy(raw + 18u, m->bdev_name, n);
    }
    sp_write_u64(raw + 32u, m->start_pool_lba);
    sp_write_u64(raw + 40u, m->capacity_sectors);
}


static int sp_buf_set(uint8_t **buf, size_t *len, size_t *cap, const uint8_t *data, size_t n) {
    if (n > *cap || !*buf) {
        size_t nc = n ? n : 1;
        uint8_t *nb = (uint8_t *)krealloc(*buf, nc);
        if (!nb) return -1;
        *buf = nb;
        *cap = nc;
    }
    if (n) memcpy(*buf, data, n);
    *len = n;
    return 0;
}

void pool_member_init(pool_member_t *m) {
    if (!m) return;
    memset(m, 0, sizeof(*m));
}

void pool_member_free(pool_member_t *m) {
    if (!m) return;
    if (m->bdev_name) kfree(m->bdev_name);
    if (m->uuid) kfree(m->uuid);
    memset(m, 0, sizeof(*m));
}

int pool_member_set_name(pool_member_t *m, const char *name) {
    if (!m || !name) return -1;
    size_t len = strlen(name);
    if (len + 1 > m->bdev_name_cap || !m->bdev_name) {
        char *nb = (char *)krealloc(m->bdev_name, len + 1);
        if (!nb) return -1;
        m->bdev_name = nb;
        m->bdev_name_cap = len + 1;
    }
    memcpy(m->bdev_name, name, len + 1);
    m->bdev_name_len = len;
    return 0;
}

int pool_member_set_uuid(pool_member_t *m, const uint8_t *uuid, size_t len) {
    if (!m || (!uuid && len)) return -1;
    return sp_buf_set(&m->uuid, &m->uuid_len, &m->uuid_cap, uuid, len);
}

void storage_tx_entry_init(storage_tx_entry_t *e) {
    if (e) memset(e, 0, sizeof(*e));
}

void storage_tx_entry_free(storage_tx_entry_t *e) {
    if (!e) return;
    if (e->extra_data) kfree(e->extra_data);
    memset(e, 0, sizeof(*e));
}

void storage_disk_tx_entry_init(storage_disk_tx_entry_t *e) {
    if (e) memset(e, 0, sizeof(*e));
}

void storage_disk_tx_entry_free(storage_disk_tx_entry_t *e) {
    if (!e) return;
    if (e->reserved) kfree(e->reserved);
    memset(e, 0, sizeof(*e));
}

int storage_disk_tx_entry_set_reserved(storage_disk_tx_entry_t *e, const uint8_t *data, size_t len) {
    if (!e) return -1;
    return sp_buf_set(&e->reserved, &e->reserved_len, &e->reserved_cap, data, len);
}

void storage_disk_tx_entry_from_raw(storage_disk_tx_entry_t *e, const void *raw_ptr) {
    if (!e || !raw_ptr) return;
    const uint8_t *raw = (const uint8_t *)raw_ptr;
    e->magic = sp_read_u32(raw + 0u);
    e->tx_id = sp_read_u32(raw + 4u);
    e->op = sp_read_u16(raw + 8u);
    e->state = sp_read_u16(raw + 10u);
    e->lba = sp_read_u64(raw + 12u);
    e->count = sp_read_u32(raw + 20u);
    e->timestamp = sp_read_u32(raw + 24u);
    e->data_crc = sp_read_u32(raw + 28u);
    e->entry_crc = sp_read_u32(raw + 32u);
    storage_disk_tx_entry_set_reserved(e, raw + 36u, STORAGE_POOL_RAW_TX_RESERVED_SIZE);
}

void storage_disk_tx_entry_to_raw(const storage_disk_tx_entry_t *e, void *raw_ptr) {
    if (!e || !raw_ptr) return;
    uint8_t *raw = (uint8_t *)raw_ptr;
    memset(raw, 0, STORAGE_POOL_RAW_TX_SIZE);
    sp_write_u32(raw + 0u, e->magic);
    sp_write_u32(raw + 4u, e->tx_id);
    sp_write_u16(raw + 8u, e->op);
    sp_write_u16(raw + 10u, e->state);
    sp_write_u64(raw + 12u, e->lba);
    sp_write_u32(raw + 20u, e->count);
    sp_write_u32(raw + 24u, e->timestamp);
    sp_write_u32(raw + 28u, e->data_crc);
    sp_write_u32(raw + 32u, e->entry_crc);
    if (e->reserved && e->reserved_len) {
        size_t n = e->reserved_len < STORAGE_POOL_RAW_TX_RESERVED_SIZE ? e->reserved_len : STORAGE_POOL_RAW_TX_RESERVED_SIZE;
        memcpy(raw + 36u, e->reserved, n);
    }
}

void storage_pool_ext_header_init(storage_pool_ext_header_t *hdr) {
    if (hdr) memset(hdr, 0, sizeof(*hdr));
}

void storage_pool_ext_header_free(storage_pool_ext_header_t *hdr) {
    if (!hdr) return;
    if (hdr->reserved) kfree(hdr->reserved);
    memset(hdr, 0, sizeof(*hdr));
}

void storage_pool_ext_header_from_raw(storage_pool_ext_header_t *hdr, const void *raw_ptr, size_t len) {
    if (!hdr || !raw_ptr || len < 20u) return;
    storage_pool_ext_header_free(hdr);
    const uint8_t *raw = (const uint8_t *)raw_ptr;
    hdr->ext_magic = sp_read_u32(raw + 0u);
    hdr->total_members = sp_read_u32(raw + 4u);
    hdr->ext_lba = sp_read_u32(raw + 8u);
    hdr->ext_sectors = sp_read_u32(raw + 12u);
    hdr->backup_ext_lba = sp_read_u32(raw + 16u);
    size_t words = (len > 20u) ? ((len - 20u) / sizeof(uint32_t)) : 0u;
    if (words > 0u) {
        hdr->reserved = (uint32_t *)kmalloc(words * sizeof(uint32_t));
        if (hdr->reserved) {
            for (size_t i = 0; i < words; i++) {
                hdr->reserved[i] = sp_read_u32(raw + 20u + i * sizeof(uint32_t));
            }
            hdr->reserved_count = words;
            hdr->reserved_cap = words;
        }
    }
}

void storage_pool_ext_header_to_raw(const storage_pool_ext_header_t *hdr, void *raw_ptr, size_t cap) {
    if (!hdr || !raw_ptr || cap < 20u) return;
    uint8_t *raw = (uint8_t *)raw_ptr;
    memset(raw, 0, cap);
    sp_write_u32(raw + 0u, hdr->ext_magic);
    sp_write_u32(raw + 4u, hdr->total_members);
    sp_write_u32(raw + 8u, hdr->ext_lba);
    sp_write_u32(raw + 12u, hdr->ext_sectors);
    sp_write_u32(raw + 16u, hdr->backup_ext_lba);
    size_t max_words = (cap - 20u) / sizeof(uint32_t);
    size_t n = hdr->reserved_count < max_words ? hdr->reserved_count : max_words;
    for (size_t i = 0; i < n && hdr->reserved; i++) {
        sp_write_u32(raw + 20u + i * sizeof(uint32_t), hdr->reserved[i]);
    }
}

void storage_pool_ext_sector_init(storage_pool_ext_sector_t *sec) {
    if (sec) memset(sec, 0, sizeof(*sec));
}

void storage_pool_ext_sector_free(storage_pool_ext_sector_t *sec) {
    if (!sec) return;
    for (size_t i = 0; i < sec->members_count; i++) storage_pool_disk_member_free(&sec->members[i]);
    if (sec->members) kfree(sec->members);
    memset(sec, 0, sizeof(*sec));
}

int storage_pool_ext_sector_add_member(storage_pool_ext_sector_t *sec, const storage_pool_disk_member_t *m) {
    if (!sec || !m) return -1;
    if (sec->members_count >= sec->members_cap) {
        size_t nc = sec->members_cap ? sec->members_cap * 2u : 4u;
        storage_pool_disk_member_t *nm = (storage_pool_disk_member_t *)krealloc(sec->members, nc * sizeof(*nm));
        if (!nm) return -1;
        sec->members = nm;
        sec->members_cap = nc;
    }
    storage_pool_disk_member_t *d = &sec->members[sec->members_count];
    storage_pool_disk_member_init(d);
    if (storage_pool_disk_member_copy(d, m) != 0) return -1;
    sec->members_count++;
    return 0;
}

void storage_pool_ext_sector_from_raw(storage_pool_ext_sector_t *sec, const void *raw_ptr) {
    if (!sec || !raw_ptr) return;
    storage_pool_ext_sector_free(sec);
    const uint8_t *raw = (const uint8_t *)raw_ptr;
    sec->magic = sp_read_u32(raw + 0u);
    sec->sector_index = sp_read_u32(raw + 4u);
    sec->start_member_index = sp_read_u32(raw + 8u);
    sec->member_count = sp_read_u32(raw + 12u);
    sec->next_lba = sp_read_u64(raw + 16u);
    sec->reserved = sp_read_u32(raw + 24u);
    uint32_t m_cnt = sec->member_count;
    if (m_cnt > STORAGE_POOL_MEMBERS_PER_EXT_SEC) {
        m_cnt = STORAGE_POOL_MEMBERS_PER_EXT_SEC;
    }
    for (uint32_t j = 0; j < m_cnt; j++) {
        storage_pool_disk_member_t dm;
        storage_pool_disk_member_init(&dm);
        storage_pool_disk_member_from_raw(&dm, raw + 28u + (size_t)j * STORAGE_POOL_RAW_MEMBER_SIZE);
        storage_pool_ext_sector_add_member(sec, &dm);
        storage_pool_disk_member_free(&dm);
    }
    sec->crc32 = sp_read_u32(raw + 508u);
}

void storage_pool_ext_sector_to_raw(const storage_pool_ext_sector_t *sec, void *raw_ptr) {
    if (!sec || !raw_ptr) return;
    uint8_t *raw = (uint8_t *)raw_ptr;
    memset(raw, 0, STORAGE_POOL_EXT_SECTOR_WIRE_SIZE);
    sp_write_u32(raw + 0u, sec->magic);
    sp_write_u32(raw + 4u, sec->sector_index);
    sp_write_u32(raw + 8u, sec->start_member_index);
    sp_write_u32(raw + 12u, sec->member_count);
    sp_write_u64(raw + 16u, sec->next_lba);
    sp_write_u32(raw + 24u, sec->reserved);
    size_t n = sec->members_count < STORAGE_POOL_MEMBERS_PER_EXT_SEC ? sec->members_count : STORAGE_POOL_MEMBERS_PER_EXT_SEC;
    for (size_t j = 0; j < n; j++) {
        storage_pool_disk_member_to_raw(&sec->members[j], raw + 28u + j * STORAGE_POOL_RAW_MEMBER_SIZE);
    }
    sp_write_u32(raw + 508u, sec->crc32);
}

void storage_pool_disk_sb_init(storage_pool_disk_sb_t *sb) {
    if (sb) memset(sb, 0, sizeof(*sb));
}

void storage_pool_disk_sb_free(storage_pool_disk_sb_t *sb) {
    if (!sb) return;
    for (size_t i = 0; i < sb->members_count; i++) storage_pool_disk_member_free(&sb->members[i]);
    if (sb->members) kfree(sb->members);
    if (sb->pool_uuid) kfree(sb->pool_uuid);
    if (sb->local_member_uuid) kfree(sb->local_member_uuid);
    if (sb->reserved) kfree(sb->reserved);
    memset(sb, 0, sizeof(*sb));
}

int storage_pool_disk_sb_set_pool_uuid(storage_pool_disk_sb_t *sb, const uint8_t *uuid, size_t len) {
    if (!sb) return -1;
    return sp_buf_set(&sb->pool_uuid, &sb->pool_uuid_len, &sb->pool_uuid_cap, uuid, len);
}

int storage_pool_disk_sb_set_local_member_uuid(storage_pool_disk_sb_t *sb, const uint8_t *uuid, size_t len) {
    if (!sb) return -1;
    return sp_buf_set(&sb->local_member_uuid, &sb->local_member_uuid_len, &sb->local_member_uuid_cap, uuid, len);
}

int storage_pool_disk_sb_set_reserved(storage_pool_disk_sb_t *sb, const uint8_t *data, size_t len) {
    if (!sb) return -1;
    return sp_buf_set(&sb->reserved, &sb->reserved_len, &sb->reserved_cap, data, len);
}

int storage_pool_disk_sb_add_member(storage_pool_disk_sb_t *sb, const storage_pool_disk_member_t *m) {
    if (!sb || !m) return -1;
    if (sb->members_count >= sb->members_cap) {
        size_t nc = sb->members_cap ? sb->members_cap * 2 : 4;
        storage_pool_disk_member_t *nm = (storage_pool_disk_member_t *)krealloc(sb->members, nc * sizeof(*nm));
        if (!nm) return -1;
        sb->members = nm;
        sb->members_cap = nc;
    }
    storage_pool_disk_member_t *d = &sb->members[sb->members_count];
    storage_pool_disk_member_init(d);
    if (storage_pool_disk_member_copy(d, m) != 0) return -1;
    sb->members_count++;
    return 0;
}

void storage_pool_disk_sb_from_raw(storage_pool_disk_sb_t *sb, const void *raw_ptr) {
    if (!sb || !raw_ptr) return;
    const uint8_t *sec = (const uint8_t *)raw_ptr;
    sb->magic = sp_read_u32(sec + 0u);
    storage_pool_disk_sb_set_pool_uuid(sb, sec + 4u, 16u);
    storage_pool_disk_sb_set_local_member_uuid(sb, sec + 20u, 16u);
    sb->member_index = sp_read_u32(sec + 36u);
    sb->member_count = sp_read_u32(sec + 40u);
    sb->total_capacity_sectors = sp_read_u64(sec + 44u);
    sb->chunk_size_sectors = sp_read_u32(sec + 52u);
    sb->generation = sp_read_u32(sec + 56u);
    sb->state = sp_read_u32(sec + 60u);

    sb->recovery_count = sp_read_u32(sec + 452u);
    storage_pool_disk_sb_set_reserved(sb, sec + 456u, 52u);
    sb->crc32 = sp_read_u32(sec + 508u);

    /* Inline descriptors that fit in the primary 512B sector */
    uint32_t inline_cap = storage_pool_primary_member_capacity();
    uint32_t inline_count = sb->member_count > inline_cap ? inline_cap : sb->member_count;
    for (uint32_t i = 0; i < inline_count; i++) {
        storage_pool_disk_member_t dm;
        storage_pool_disk_member_init(&dm);
        storage_pool_disk_member_from_raw(&dm, sec + STORAGE_POOL_RAW_SB_HDR_SIZE + (size_t)i * STORAGE_POOL_RAW_MEMBER_SIZE);
        storage_pool_disk_sb_add_member(sb, &dm);
        storage_pool_disk_member_free(&dm);
    }
}

void storage_pool_disk_sb_to_raw(const storage_pool_disk_sb_t *sb, void *raw_ptr) {
    if (!sb || !raw_ptr) return;
    uint8_t *sec = (uint8_t *)raw_ptr;
    memset(sec, 0, 512);
    sp_write_u32(sec + 0u, sb->magic);
    if (sb->pool_uuid) memcpy(sec + 4u, sb->pool_uuid, sb->pool_uuid_len < 16u ? sb->pool_uuid_len : 16u);
    if (sb->local_member_uuid)
        memcpy(sec + 20u, sb->local_member_uuid,
               sb->local_member_uuid_len < 16u ? sb->local_member_uuid_len : 16u);
    sp_write_u32(sec + 36u, sb->member_index);
    sp_write_u32(sec + 40u, (uint32_t)sb->members_count);
    sp_write_u64(sec + 44u, sb->total_capacity_sectors);
    sp_write_u32(sec + 52u, sb->chunk_size_sectors);
    sp_write_u32(sec + 56u, sb->generation);
    sp_write_u32(sec + 60u, sb->state);

    /* Serialize inline descriptors; remaining members spill to extended sectors */
    uint32_t inline_cap = storage_pool_primary_member_capacity();
    size_t inline_count = sb->members_count > inline_cap ? inline_cap : sb->members_count;
    for (size_t i = 0; i < inline_count; i++) {
        storage_pool_disk_member_to_raw(&sb->members[i],
                                        sec + STORAGE_POOL_RAW_SB_HDR_SIZE + i * STORAGE_POOL_RAW_MEMBER_SIZE);
    }

    sp_write_u32(sec + 452u, sb->recovery_count);
    if (sb->reserved && sb->reserved_len) {
        size_t r = sb->reserved_len < 52u ? sb->reserved_len : 52u;
        memcpy(sec + 456u, sb->reserved, r);
    }
    sp_write_u32(sec + 508u, sb->crc32);
}
