#include <driver/storage/partition.h>
#include <kernel/smp.h>
#include <memory/kmalloc.h>
#include <string.h>
#include <stdio.h>

static uint32_t crc32_update(uint32_t crc, const uint8_t *p, size_t length) {
    static uint32_t *table = NULL;
    static spinlock_t s_crc_lock = {0};

    if (!__atomic_load_n(&table, __ATOMIC_ACQUIRE)) {
        ipo_reg_t flags = spin_lock_irqsave(&s_crc_lock);
        if (!table) {
            uint32_t *allocated = (uint32_t *)kmalloc(256u * sizeof(uint32_t));
            if (allocated) {
                for (uint32_t i = 0; i < 256u; i++) {
                    uint32_t rem = i;
                    for (int j = 0; j < 8; j++) {
                        rem = (rem & 1u) ? ((rem >> 1) ^ 0xEDB88320u) : (rem >> 1);
                    }
                    allocated[i] = rem;
                }
                __atomic_store_n(&table, allocated, __ATOMIC_RELEASE);
            }
        }
        spin_unlock_irqrestore(&s_crc_lock, flags);
    }

    const uint32_t *tbl = __atomic_load_n(&table, __ATOMIC_ACQUIRE);
    if (tbl) {
        for (size_t i = 0; i < length; i++) {
            crc = (crc >> 8) ^ tbl[(crc & 0xFFu) ^ p[i]];
        }
    } else {
        for (size_t i = 0; i < length; i++) {
            crc ^= p[i];
            for (int j = 0; j < 8; j++) {
                crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
            }
        }
    }
    return crc;
}

/* IEEE 802.3 CRC32 (poly 0xEDB88320) */
uint32_t partition_crc32(const void *data, size_t length) {
    return ~crc32_update(0xFFFFFFFFu, (const uint8_t *)data, length);
}

static inline uint32_t part_le32(const uint8_t *p) {
    uint32_t v = 0u;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint64_t part_le64(const uint8_t *p) {
    uint64_t v = 0ULL;
    memcpy(&v, p, sizeof(v));
    return v;
}

typedef struct {
    uint8_t  status;
    uint8_t  type;
    uint32_t lba_start;
    uint32_t sector_count;
} mbr_entry_raw_t;

typedef struct {
    uint32_t header_size;
    uint64_t first_usable_lba;
    uint64_t last_usable_lba;
    uint64_t partition_entries_lba;
    uint32_t num_partition_entries;
    uint32_t sizeof_partition_entry;
} gpt_header_raw_t;

static int part_buf_assign(void **dst, size_t *dst_len, size_t *dst_cap,
                           const void *src, size_t elem_size, size_t count, bool nul_term) {
    if (!dst || !dst_len || !dst_cap) return -1;
    if (*dst) {
        kfree(*dst);
        *dst = NULL;
    }
    *dst_len = 0;
    *dst_cap = 0;
    if (!src || (count == 0 && !nul_term)) return 0;

    size_t total_elems = count + (nul_term ? 1u : 0u);
    if (total_elems < count || elem_size == 0u || total_elems > SIZE_MAX / elem_size) return -1;
    size_t alloc_bytes = total_elems * elem_size;
    if (alloc_bytes == 0) return 0;

    void *buf = kmalloc(alloc_bytes);
    if (!buf) return -1;
    if (count > 0) {
        memcpy(buf, src, count * elem_size);
    }
    if (nul_term && elem_size == 1u) {
        ((char *)buf)[count] = '\0';
    }
    *dst = buf;
    *dst_len = count;
    *dst_cap = alloc_bytes;
    return 0;
}

static bool check_overlap(uint64_t s1, uint64_t c1, uint64_t s2, uint64_t c2) {
    if (c1 == 0 || c2 == 0) return false;
    uint64_t e1 = ((c1 - 1u) <= UINT64_MAX - s1) ? (s1 + c1 - 1u) : UINT64_MAX;
    uint64_t e2 = ((c2 - 1u) <= UINT64_MAX - s2) ? (s2 + c2 - 1u) : UINT64_MAX;
    return !(e1 < s2 || e2 < s1);
}

static int parse_gpt_at_lba(block_device_t *bdev, uint64_t hdr_lba, partition_table_t *table) {
    uint32_t sec_sz = (bdev->sector_size >= 512u && (bdev->sector_size & (bdev->sector_size - 1u)) == 0u)
                      ? bdev->sector_size : 512u;
    uint8_t *sector_buf = (uint8_t *)kmalloc(sec_sz);
    if (!sector_buf) return -1;

    if (!block_dev_read(bdev, hdr_lba, 1, sector_buf)) {
        kfree(sector_buf);
        return -1;
    }

    if (memcmp(sector_buf, "EFI PART", 8) != 0) {
        kfree(sector_buf);
        return -2;
    }

    uint32_t orig_crc = part_le32(sector_buf + 16);
    uint32_t hdr_size = part_le32(sector_buf + 12);
    if (hdr_size < 92u || hdr_size > sec_sz) {
        kfree(sector_buf);
        return -3;
    }
    memset(sector_buf + 16, 0, 4u);
    uint32_t calc_crc = partition_crc32(sector_buf, hdr_size);
    memcpy(sector_buf + 16, &orig_crc, 4u);

    if (calc_crc != orig_crc) {
        serial_printf("[partition] GPT header CRC mismatch at LBA %llu: calc 0x%08x vs hdr 0x%08x\n",
                      (unsigned long long)hdr_lba, calc_crc, orig_crc);
        kfree(sector_buf);
        return -3;
    }

    uint64_t my_lba = part_le64(sector_buf + 24);
    if (my_lba != hdr_lba) {
        kfree(sector_buf);
        return -3;
    }

    gpt_header_raw_t hdr;
    hdr.header_size = hdr_size;
    hdr.first_usable_lba = part_le64(sector_buf + 40);
    hdr.last_usable_lba = part_le64(sector_buf + 48);
    hdr.partition_entries_lba = part_le64(sector_buf + 72);
    hdr.num_partition_entries = part_le32(sector_buf + 80);
    hdr.sizeof_partition_entry = part_le32(sector_buf + 84);
    uint32_t entries_crc = part_le32(sector_buf + 88);

    /* UEFI GPT requires sizeof_partition_entry = 128 * 2^n */
    if (hdr.num_partition_entries == 0u || hdr.sizeof_partition_entry < 128u ||
        (hdr.sizeof_partition_entry & (hdr.sizeof_partition_entry - 1u)) != 0u ||
        hdr.first_usable_lba > hdr.last_usable_lba) {
        kfree(sector_buf);
        return -4;
    }
    if (bdev->total_sectors > 0ULL && hdr.last_usable_lba >= bdev->total_sectors) {
        kfree(sector_buf);
        return -4;
    }
    uint64_t array_bytes = (uint64_t)hdr.num_partition_entries * (uint64_t)hdr.sizeof_partition_entry;
    if (hdr.num_partition_entries > UINT64_MAX / hdr.sizeof_partition_entry) {
        kfree(sector_buf);
        return -4;
    }
    uint64_t total_sectors = (array_bytes + (uint64_t)sec_sz - 1ULL) / (uint64_t)sec_sz;
    if (bdev->total_sectors > 0ULL &&
        (hdr.partition_entries_lba > bdev->total_sectors ||
         total_sectors > bdev->total_sectors - hdr.partition_entries_lba)) {
        kfree(sector_buf);
        return -4;
    }

    /* Streaming CRC32 verification of the entire Partition Entry Array */
    uint32_t crc_state = 0xFFFFFFFFu;
    uint64_t rem_bytes = array_bytes;
    for (uint64_t s = 0ULL; s < total_sectors; s++) {
        if (!block_dev_read(bdev, hdr.partition_entries_lba + s, 1, sector_buf)) {
            kfree(sector_buf);
            return -5;
        }
        size_t take = (rem_bytes > (uint64_t)sec_sz) ? sec_sz : (size_t)rem_bytes;
        crc_state = crc32_update(crc_state, sector_buf, take);
        rem_bytes -= take;
    }
    if (~crc_state != entries_crc) {
        serial_printf("[partition] GPT entry array CRC mismatch: calc 0x%08x vs hdr 0x%08x\n",
                      ~crc_state, entries_crc);
        kfree(sector_buf);
        return -5;
    }

    table->type = PARTITION_TABLE_GPT;
    table->count = 0;

    uint8_t *ent_buf = (uint8_t *)kmalloc(hdr.sizeof_partition_entry);
    if (!ent_buf) {
        kfree(sector_buf);
        return -5;
    }

    uint64_t cur_sec = UINT64_MAX;
    for (uint32_t idx = 0u; idx < hdr.num_partition_entries; idx++) {
        uint64_t byte_off = (uint64_t)idx * (uint64_t)hdr.sizeof_partition_entry;
        uint32_t copied = 0u;
        while (copied < hdr.sizeof_partition_entry) {
            uint64_t lba = hdr.partition_entries_lba + (byte_off + copied) / (uint64_t)sec_sz;
            uint32_t off = (uint32_t)((byte_off + copied) % (uint64_t)sec_sz);
            if (lba != cur_sec) {
                if (!block_dev_read(bdev, lba, 1, sector_buf)) {
                    kfree(ent_buf);
                    kfree(sector_buf);
                    return -5;
                }
                cur_sec = lba;
            }
            uint32_t part = hdr.sizeof_partition_entry - copied;
            if (part > sec_sz - off) part = sec_sz - off;
            memcpy(ent_buf + copied, sector_buf + off, part);
            copied += part;
        }

        const uint8_t *type_guid = ent_buf;
        const uint8_t *unique_guid = ent_buf + 16;
        uint64_t start_lba = part_le64(ent_buf + 32);
        uint64_t end_lba = part_le64(ent_buf + 40);
        uint64_t attributes = part_le64(ent_buf + 48);

        bool is_empty = true;
        for (size_t b = 0; b < 16; b++) {
            if (type_guid[b] != 0) { is_empty = false; break; }
        }
        if (is_empty) continue;

        if (start_lba > end_lba ||
            start_lba < hdr.first_usable_lba ||
            end_lba > hdr.last_usable_lba ||
            (start_lba == 0ULL && end_lba == UINT64_MAX)) {
            serial_printf("[partition] GPT entry %u invalid bounds: [%llu..%llu]\n",
                          idx + 1u, (unsigned long long)start_lba, (unsigned long long)end_lba);
            continue;
        }

        uint64_t count = end_lba - start_lba + 1u;

        bool overlap = false;
        for (uint32_t p = 0; p < table->count; p++) {
            if (check_overlap(start_lba, count, table->partitions[p].start_lba, table->partitions[p].sector_count)) {
                serial_printf("[partition] GPT partition %u overlaps with partition %u\n", idx + 1u, p + 1);
                overlap = true;
                break;
            }
        }
        if (overlap) continue;

        partition_info_t p;
        partition_info_init(&p);
        p.part_number = table->count + 1;
        p.start_lba = start_lba;
        p.sector_count = count;
        partition_info_set_gpt_type_guid(&p, type_guid, 16);
        partition_info_set_unique_guid(&p, unique_guid, 16);
        p.flags = (uint32_t)(attributes & 0xFFFFFFFFu);
        p.valid = true;

        size_t name_units = (hdr.sizeof_partition_entry > 56u) ? (hdr.sizeof_partition_entry - 56u) / 2u : 0u;
        if (name_units > 0u) {
            char *tmp_name = (char *)kmalloc(name_units + 1u);
            if (tmp_name) {
                size_t c;
                for (c = 0; c < name_units; c++) {
                    uint16_t ch = 0u;
                    memcpy(&ch, ent_buf + 56u + c * 2u, 2u);
                    if (ch == 0) break;
                    tmp_name[c] = (ch < 128u) ? (char)ch : '?';
                }
                tmp_name[c] = '\0';
                if (tmp_name[0] != '\0') {
                    partition_info_set_name(&p, tmp_name);
                }
                kfree(tmp_name);
            }
        }

        if (partition_table_add(table, &p) != 0) {
            partition_info_free(&p);
            break;
        }
        partition_info_free(&p);
    }

    kfree(ent_buf);
    kfree(sector_buf);
    return (table->count > 0) ? 0 : -5;
}

static int parse_gpt(block_device_t *bdev, partition_table_t *table) {
    int rc = parse_gpt_at_lba(bdev, 1ULL, table);
    if (rc == 0 && table->count > 0u) return 0;
    if (bdev->total_sectors > 2ULL) {
        table->count = 0u;
        rc = parse_gpt_at_lba(bdev, bdev->total_sectors - 1ULL, table);
    }
    return rc;
}

static void part_add_mbr_entry(block_device_t *bdev, partition_table_t *out_table,
                               uint64_t lba_start, uint64_t sector_count,
                               uint8_t type, uint8_t status) {
    if (type == 0u || sector_count == 0ULL) return;
    if (bdev->total_sectors > 0ULL &&
        (lba_start > bdev->total_sectors || sector_count > bdev->total_sectors - lba_start)) {
        serial_printf("[partition] MBR/EBR entry out of bounds: lba=%llu count=%llu total=%llu\n",
                      (unsigned long long)lba_start, (unsigned long long)sector_count,
                      (unsigned long long)bdev->total_sectors);
        return;
    }
    for (uint32_t p = 0; p < out_table->count; p++) {
        if (check_overlap(lba_start, sector_count,
                          out_table->partitions[p].start_lba,
                          out_table->partitions[p].sector_count)) {
            return;
        }
    }

    partition_info_t p;
    partition_info_init(&p);
    p.part_number = out_table->count + 1;
    p.start_lba = lba_start;
    p.sector_count = sector_count;
    p.mbr_type = type;
    p.flags = (status & 0x80u) ? 1u : 0u;
    p.valid = true;

    uint8_t *pbuf = (uint8_t *)kmalloc(512u);
    if (pbuf && block_dev_read(bdev, lba_start, 1, pbuf)) {
        size_t sig_len = 0;
        while (sig_len < 16 && pbuf[sig_len] >= 0x21 && pbuf[sig_len] <= 0x7E) {
            sig_len++;
        }
        if (sig_len >= 3) {
            char *sig = (char *)kmalloc(sig_len + 1u);
            if (sig) {
                memcpy(sig, pbuf, sig_len);
                sig[sig_len] = '\0';
                partition_info_set_name(&p, sig);
                kfree(sig);
            }
        }
    }
    if (pbuf) kfree(pbuf);
    (void)partition_table_add(out_table, &p);
    partition_info_free(&p);
}

static void part_scan_ebr(block_device_t *bdev, partition_table_t *out_table, uint64_t ext_base) {
    uint64_t *visited = NULL;
    size_t v_cnt = 0u, v_cap = 0u;
    uint8_t *ebr = (uint8_t *)kmalloc(512u);
    if (!ebr) return;

    uint64_t cur_lba = ext_base;
    while (cur_lba != 0ULL && (bdev->total_sectors == 0ULL || cur_lba < bdev->total_sectors)) {
        bool seen = false;
        for (size_t i = 0u; i < v_cnt; i++) {
            if (visited[i] == cur_lba) { seen = true; break; }
        }
        if (seen) break;
        if (!kgrow_array((void **)&visited, &v_cap, v_cnt + 1u, sizeof(uint64_t), 8u)) break;
        visited[v_cnt++] = cur_lba;

        if (!block_dev_read(bdev, cur_lba, 1, ebr)) break;
        if (ebr[510] != 0x55u || ebr[511] != 0xAAu) break;

        const uint8_t *e0 = ebr + 446u;
        const uint8_t *e1 = ebr + 462u;
        uint8_t t0 = e0[4];
        uint32_t s0 = part_le32(e0 + 8);
        uint32_t c0 = part_le32(e0 + 12);
        if (t0 != 0u && c0 != 0u && s0 <= UINT64_MAX - cur_lba) {
            part_add_mbr_entry(bdev, out_table, cur_lba + (uint64_t)s0, (uint64_t)c0, t0, e0[0]);
        }
        uint8_t t1 = e1[4];
        uint32_t s1 = part_le32(e1 + 8);
        if ((t1 == 0x05u || t1 == 0x0Fu || t1 == 0x85u) && s1 != 0u && s1 <= UINT64_MAX - ext_base) {
            cur_lba = ext_base + (uint64_t)s1;
        } else {
            break;
        }
    }
    if (visited) kfree(visited);
    kfree(ebr);
}

int partition_scan(block_device_t *bdev, partition_table_t *out_table) {
    if (!bdev || !out_table) return -1;

    memset(out_table, 0, sizeof(*out_table));
    if (bdev->name) {
        size_t blen = strlen(bdev->name);
        out_table->bdev_name = (char *)kmalloc(blen + 1u);
        if (out_table->bdev_name) {
            memcpy(out_table->bdev_name, bdev->name, blen + 1u);
            out_table->bdev_name_len = blen;
            out_table->bdev_name_cap = blen + 1u;
        }
    }
    out_table->type = PARTITION_TABLE_NONE;

    uint8_t *mbr_buf = (uint8_t *)kmalloc(512u);
    if (!mbr_buf) return -2;
    if (!block_dev_read(bdev, 0, 1, mbr_buf)) {
        kfree(mbr_buf);
        serial_printf("[partition] Failed to read LBA 0 from '%s'\n", bdev->name ? bdev->name : "");
        return -2;
    }

    if (mbr_buf[510] != 0x55 || mbr_buf[511] != 0xAA) {
        kfree(mbr_buf);
        serial_printf("[partition] Device '%s': No MBR signature 0xAA55\n", bdev->name ? bdev->name : "");
        return 0;
    }

    size_t mbr_entries_cap = 0u;
    size_t mbr_entries_cnt = (510u - 446u) / 16u;
    mbr_entry_raw_t *mbr_entries = NULL;
    if (!kgrow_array((void **)&mbr_entries, &mbr_entries_cap, mbr_entries_cnt, sizeof(mbr_entry_raw_t), 4u)) {
        kfree(mbr_buf);
        return -2;
    }
    for (size_t i = 0u; i < mbr_entries_cnt; i++) {
        const uint8_t *raw = mbr_buf + 446u + (i * 16u);
        mbr_entries[i].status = raw[0];
        mbr_entries[i].type = raw[4];
        mbr_entries[i].lba_start = (uint32_t)raw[8] | ((uint32_t)raw[9] << 8) |
                                   ((uint32_t)raw[10] << 16) | ((uint32_t)raw[11] << 24);
        mbr_entries[i].sector_count = (uint32_t)raw[12] | ((uint32_t)raw[13] << 8) |
                                      ((uint32_t)raw[14] << 16) | ((uint32_t)raw[15] << 24);
    }
    kfree(mbr_buf);

    bool has_protective = false;
    for (size_t i = 0u; i < mbr_entries_cnt; i++) {
        if (mbr_entries[i].type == 0xEEu) { has_protective = true; break; }
    }
    if (has_protective) {
        if (parse_gpt(bdev, out_table) == 0 && out_table->count > 0) {
            kfree(mbr_entries);
            return (int)out_table->count;
        }
    }

    out_table->type = PARTITION_TABLE_MBR;
    out_table->count = 0;

    for (uint32_t i = 0; i < (uint32_t)mbr_entries_cnt; i++) {
        mbr_entry_raw_t *e = &mbr_entries[i];
        if (e->type == 0u || e->sector_count == 0u) continue;
        if (e->type == 0x05u || e->type == 0x0Fu || e->type == 0x85u) {
            part_scan_ebr(bdev, out_table, (uint64_t)e->lba_start);
            continue;
        }
        part_add_mbr_entry(bdev, out_table, (uint64_t)e->lba_start, (uint64_t)e->sector_count, e->type, e->status);
    }

    kfree(mbr_entries);
    return (int)out_table->count;
}

void partition_info_init(partition_info_t *p) {
    if (!p) return;
    memset(p, 0, sizeof(*p));
}

void partition_info_free(partition_info_t *p) {
    if (!p) return;
    if (p->gpt_type_guid) {
        kfree(p->gpt_type_guid);
        p->gpt_type_guid = NULL;
    }
    p->gpt_type_guid_len = 0;
    p->gpt_type_guid_cap = 0;

    if (p->unique_guid) {
        kfree(p->unique_guid);
        p->unique_guid = NULL;
    }
    p->unique_guid_len = 0;
    p->unique_guid_cap = 0;

    if (p->name) {
        kfree(p->name);
        p->name = NULL;
    }
    p->name_len = 0;
    p->name_cap = 0;
    p->valid = false;
}

int partition_info_set_name(partition_info_t *p, const char *name) {
    if (!p) return -1;
    void *ptr = p->name;
    size_t len = p->name_len;
    size_t cap = p->name_cap;
    int rc = part_buf_assign(&ptr, &len, &cap, name, 1u, name ? strlen(name) : 0u, name != NULL);
    p->name = (char *)ptr;
    p->name_len = len;
    p->name_cap = cap;
    return rc;
}

int partition_info_set_gpt_type_guid(partition_info_t *p, const uint8_t *guid, size_t len) {
    if (!p) return -1;
    void *ptr = p->gpt_type_guid;
    size_t g_len = p->gpt_type_guid_len;
    size_t g_cap = p->gpt_type_guid_cap;
    int rc = part_buf_assign(&ptr, &g_len, &g_cap, guid, 1u, (guid && len > 0) ? len : 0u, false);
    p->gpt_type_guid = (uint8_t *)ptr;
    p->gpt_type_guid_len = g_len;
    p->gpt_type_guid_cap = g_cap;
    return rc;
}

int partition_info_set_unique_guid(partition_info_t *p, const uint8_t *guid, size_t len) {
    if (!p) return -1;
    void *ptr = p->unique_guid;
    size_t g_len = p->unique_guid_len;
    size_t g_cap = p->unique_guid_cap;
    int rc = part_buf_assign(&ptr, &g_len, &g_cap, guid, 1u, (guid && len > 0) ? len : 0u, false);
    p->unique_guid = (uint8_t *)ptr;
    p->unique_guid_len = g_len;
    p->unique_guid_cap = g_cap;
    return rc;
}

int partition_info_copy(partition_info_t *dst, const partition_info_t *src) {
    if (!dst) return -1;
    partition_info_free(dst);
    if (!src) return 0;

    dst->part_number = src->part_number;
    dst->start_lba = src->start_lba;
    dst->sector_count = src->sector_count;
    dst->mbr_type = src->mbr_type;
    dst->flags = src->flags;
    dst->valid = src->valid;

    if (src->gpt_type_guid && src->gpt_type_guid_len > 0) {
        if (partition_info_set_gpt_type_guid(dst, src->gpt_type_guid, src->gpt_type_guid_len) != 0) {
            partition_info_free(dst);
            return -1;
        }
    }
    if (src->unique_guid && src->unique_guid_len > 0) {
        if (partition_info_set_unique_guid(dst, src->unique_guid, src->unique_guid_len) != 0) {
            partition_info_free(dst);
            return -1;
        }
    }
    if (src->name) {
        if (partition_info_set_name(dst, src->name) != 0) {
            partition_info_free(dst);
            return -1;
        }
    }
    return 0;
}

void partition_print_table(const partition_table_t *table) {
    if (!table) return;

    const char *type_name = "None";
    if (table->type == PARTITION_TABLE_MBR) type_name = "MBR (Master Boot Record)";
    else if (table->type == PARTITION_TABLE_GPT) type_name = "GPT (GUID Partition Table)";

    printf("  Device: %s  Partition Table: %s  Partitions: %u\n",
           table->bdev_name ? table->bdev_name : "(unknown)", type_name, table->count);

    if (table->count == 0) {
        printf("    No valid partitions detected.\n");
        return;
    }

    printf("    #  Boot  Start LBA       End LBA         Sectors     Size (MiB) Type/Label\n");
    printf("    --------------------------------------------------------------------------\n");

    for (uint32_t i = 0; i < table->count; i++) {
        const partition_info_t *p = &table->partitions[i];
        if (!p->valid || p->sector_count == 0) continue;

        uint64_t end_lba = p->start_lba + p->sector_count - 1;
        uint64_t size_mib = p->sector_count / 2048ull;

        printf("    %u   %s   %-15llu %-15llu %-11llu %-10llu ",
               p->part_number,
               (p->flags & 1) ? "*" : " ",
               (unsigned long long)p->start_lba,
               (unsigned long long)end_lba,
               (unsigned long long)p->sector_count,
               (unsigned long long)size_mib);
        if (table->type == PARTITION_TABLE_MBR) {
            if (p->name && p->name[0]) {
                printf("0x%02X (%s)\n", p->mbr_type, p->name);
            } else {
                printf("0x%02X (Unknown)\n", p->mbr_type);
            }
        } else {
            printf("%s\n", (p->name && p->name[0]) ? p->name : "Unknown");
        }
    }
}

void partition_free_table(partition_table_t *table) {
    if (!table) return;
    if (table->bdev_name) {
        kfree(table->bdev_name);
        table->bdev_name = NULL;
    }
    table->bdev_name_len = 0;
    table->bdev_name_cap = 0;
    if (table->partitions) {
        for (uint32_t i = 0; i < table->count; i++) {
            partition_info_free(&table->partitions[i]);
        }
        kfree(table->partitions);
        table->partitions = NULL;
        table->count = 0;
        table->capacity = 0;
    }
}

int partition_table_add(partition_table_t *table, const partition_info_t *part) {
    if (!table || !part) return -1;
    if (table->count >= table->capacity) {
        if (table->capacity > UINT32_MAX / 2u) return -1;
        uint32_t new_cap = (table->capacity == 0u) ? 4u : (table->capacity * 2u);
        if ((size_t)new_cap > SIZE_MAX / sizeof(partition_info_t)) return -1;
        partition_info_t *new_buf = (partition_info_t *)krealloc(table->partitions, (size_t)new_cap * sizeof(partition_info_t));
        if (!new_buf) return -1;
        memset(new_buf + table->count, 0, (size_t)(new_cap - table->count) * sizeof(partition_info_t));
        table->partitions = new_buf;
        table->capacity = new_cap;
    }
    partition_info_init(&table->partitions[table->count]);
    if (partition_info_copy(&table->partitions[table->count], part) != 0) {
        return -1;
    }
    table->partitions[table->count].valid = true;
    table->count++;
    return 0;
}

