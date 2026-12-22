#include <driver/storage/block_dev.h>
#include <kernel/smp.h>
#include <memory/address_space.h>
#include <memory/kmalloc.h>
#include <string.h>
#include <stdio.h>

static block_device_t *s_block_dev_head = NULL;
static spinlock_t      s_block_dev_lock = {0};
static uint32_t        s_next_bdev_id = 1;
static bool            s_bdev_initialized = false;

void block_dev_init(void) {
    if (__atomic_load_n(&s_bdev_initialized, __ATOMIC_ACQUIRE)) return;
    spinlock_init(&s_block_dev_lock);
    s_block_dev_head = NULL;
    s_next_bdev_id = 1;
    __atomic_store_n(&s_bdev_initialized, true, __ATOMIC_RELEASE);
    printf("[block_dev] Subsystem initialized.\n");
}

int block_dev_register(block_device_t *bdev) {
    if (!bdev || !bdev->name || !bdev->name[0] || !bdev->ops) {
        return -1;
    }

    if (!s_bdev_initialized) {
        block_dev_init();
    }

    spin_lock_nopreempt(&s_block_dev_lock);

    block_device_t *curr = s_block_dev_head;
    while (curr) {
        if (curr->name && strcmp(curr->name, bdev->name) == 0 &&
            curr->ops == bdev->ops && curr->priv_data == bdev->priv_data) {
            curr->total_sectors = bdev->total_sectors;
            curr->sector_size = (bdev->sector_size > 0) ? bdev->sector_size : 512;
            curr->flags = bdev->flags;
            curr->ops = bdev->ops;
            curr->priv_data = bdev->priv_data;
            curr->device_node_id = bdev->device_node_id;
            spin_unlock_nopreempt(&s_block_dev_lock);
            serial_printf("[block_dev] Updated device '%s' (%llu sectors)\n",
                          curr->name, curr->total_sectors);
            return 0;
        }
        curr = curr->next;
    }

    char *unique_name = NULL;
    size_t base_len = strlen(bdev->name);
    for (uint32_t suffix = 0u; ; suffix++) {
        if (base_len > SIZE_MAX - 16u) break;
        size_t need = base_len + 16u;
        char *cand = (char *)kmalloc(need);
        if (!cand) break;
        if (suffix == 0u) {
            memcpy(cand, bdev->name, base_len + 1u);
        } else {
            snprintf(cand, need, "%s#%u", bdev->name, suffix);
        }
        bool clash = false;
        for (block_device_t *c = s_block_dev_head; c; c = c->next) {
            if (c->name && strcmp(c->name, cand) == 0) {
                clash = true;
                break;
            }
        }
        if (!clash) {
            unique_name = cand;
            break;
        }
        kfree(cand);
        if (suffix == UINT32_MAX) break;
    }

    if (!unique_name) {
        spin_unlock_nopreempt(&s_block_dev_lock);
        return -2;
    }
    block_device_t *node = (block_device_t *)kmalloc(sizeof(block_device_t));
    if (!node) {
        kfree(unique_name);
        spin_unlock_nopreempt(&s_block_dev_lock);
        return -2;
    }

    memcpy(node, bdev, sizeof(block_device_t));
    node->name = unique_name;
    if (bdev->id != 0u) {
        node->id = bdev->id;
    } else {
        if (s_next_bdev_id == 0u) s_next_bdev_id = 1u;
        node->id = s_next_bdev_id++;
        if (s_next_bdev_id == 0u) s_next_bdev_id = 1u;
    }
    if (bdev->id >= s_next_bdev_id && bdev->id < UINT32_MAX) {
        s_next_bdev_id = bdev->id + 1u;
    }
    if (node->sector_size == 0) node->sector_size = 512;
    node->next = NULL;

    if (!s_block_dev_head) {
        s_block_dev_head = node;
    } else {
        block_device_t *tail = s_block_dev_head;
        while (tail->next) {
            tail = tail->next;
        }
        tail->next = node;
    }

    spin_unlock_nopreempt(&s_block_dev_lock);

    serial_printf("[block_dev] Registered '%s' (id=%u, %llu sectors, %u bytes/sec)\n",
                  node->name, node->id, node->total_sectors, node->sector_size);
    return 0;
}

int block_dev_unregister(const char *name) {
    if (!name || !*name) return -1;

    spin_lock_nopreempt(&s_block_dev_lock);
    block_device_t *curr = s_block_dev_head;
    block_device_t *prev = NULL;

    while (curr) {
        if (curr->name && strcmp(curr->name, name) == 0) {
            if (prev) {
                prev->next = curr->next;
            } else {
                s_block_dev_head = curr->next;
            }
            spin_unlock_nopreempt(&s_block_dev_lock);
            if (curr->name) {
                kfree(curr->name);
                curr->name = NULL;
            }
            kfree(curr);
            serial_printf("[block_dev] Unregistered '%s'\n", name);
            return 0;
        }
        prev = curr;
        curr = curr->next;
    }

    spin_unlock_nopreempt(&s_block_dev_lock);
    return -2;
}

block_device_t *block_dev_get(const char *name) {
    if (!name || !*name) return NULL;

    spin_lock_nopreempt(&s_block_dev_lock);
    block_device_t *curr = s_block_dev_head;
    while (curr) {
        if (curr->name && strcmp(curr->name, name) == 0) {
            spin_unlock_nopreempt(&s_block_dev_lock);
            return curr;
        }
        curr = curr->next;
    }

    /* Also allow lookup by numeric index ("0", "1") or "ata0", "ata1" */
    const char *num_str = NULL;
    if (name[0] >= '0' && name[0] <= '9') {
        num_str = name;
    } else if (name[0] == 'a' && name[1] == 't' && name[2] == 'a' && name[3] >= '0' && name[3] <= '9') {
        num_str = name + 3;
    }
    if (num_str) {
        uint32_t idx = 0;
        bool valid_num = true;
        for (size_t i = 0; num_str[i] != '\0'; i++) {
            if (num_str[i] < '0' || num_str[i] > '9' || idx > (UINT32_MAX - 9u) / 10u) {
                valid_num = false;
                break;
            }
            idx = idx * 10u + (uint32_t)(num_str[i] - '0');
        }
        if (valid_num) {
            curr = s_block_dev_head;
            while (curr) {
                /* Restrict numeric/ataN fallback to ATA devices to avoid pointer truncation aliasing */
                if (curr->name && strncmp(curr->name, "ata", 3u) == 0 &&
                    (uint32_t)(uintptr_t)curr->priv_data == idx) {
                    spin_unlock_nopreempt(&s_block_dev_lock);
                    return curr;
                }
                curr = curr->next;
            }
        }
    }

    spin_unlock_nopreempt(&s_block_dev_lock);
    return NULL;
}

block_device_t *block_dev_get_by_id(uint32_t id) {
    if (id == 0) return NULL;

    spin_lock_nopreempt(&s_block_dev_lock);
    block_device_t *curr = s_block_dev_head;
    while (curr) {
        if (curr->id == id) {
            spin_unlock_nopreempt(&s_block_dev_lock);
            return curr;
        }
        curr = curr->next;
    }
    spin_unlock_nopreempt(&s_block_dev_lock);
    return NULL;
}

block_device_t *block_dev_get_list(void) {
    return s_block_dev_head;
}

uint32_t block_dev_count(void) {
    spin_lock_nopreempt(&s_block_dev_lock);
    uint32_t count = 0;
    block_device_t *curr = s_block_dev_head;
    while (curr) {
        count++;
        curr = curr->next;
    }
    spin_unlock_nopreempt(&s_block_dev_lock);
    return count;
}

bool block_dev_read(block_device_t *bdev, uint64_t lba, uint64_t count, void *buf) {
    if (!bdev) { serial_printf("bdev_read: bdev NULL\n"); return false; }
    if (count == 0ULL) { serial_printf("bdev_read: count 0\n"); return false; }
    if (!buf) { serial_printf("bdev_read: buf NULL\n"); return false; }
    if (!bdev->ops || !bdev->ops->read_sectors) {
        serial_printf("bdev_read: ops/read_sectors NULL\n");
        return false;
    }

    if (bdev->total_sectors > 0 &&
        (count > bdev->total_sectors || lba > bdev->total_sectors - count)) {
        serial_printf("[block_dev] Read out of bounds: lba=%llu count=%llu total=%llu\n",
                      lba, count, bdev->total_sectors);
        return false;
    }

    return bdev->ops->read_sectors(bdev, lba, count, buf);
}

bool block_dev_write(block_device_t *bdev, uint64_t lba, uint64_t count, const void *buf) {
    if (!bdev || count == 0ULL || !buf) return false;
    if (bdev->flags & BLOCK_DEV_READONLY) {
        serial_printf("[block_dev] Write rejected: device '%s' is read-only\n", bdev->name);
        return false;
    }
    if (!bdev->ops || !bdev->ops->write_sectors) return false;

    if (bdev->total_sectors > 0 &&
        (count > bdev->total_sectors || lba > bdev->total_sectors - count)) {
        serial_printf("[block_dev] Write out of bounds: lba=%llu count=%llu total=%llu\n",
                      lba, count, bdev->total_sectors);
        return false;
    }

    return bdev->ops->write_sectors(bdev, lba, count, buf);
}

bool block_dev_next_phys_run(const void *buf, size_t offset, size_t total_bytes,
                             bool require_writable, uint64_t *out_paddr, size_t *out_len) {
    if (!buf || !out_paddr || !out_len || offset >= total_bytes) return false;
    if ((uintptr_t)buf > UINTPTR_MAX - offset) return false;
    ipo_vaddr_t vaddr = (ipo_vaddr_t)(uintptr_t)buf + (ipo_vaddr_t)offset;
    ipo_paddr_t p0 = address_space_virt_to_phys(vaddr, require_writable);
    if (p0 == 0u) return false;

    size_t page_off = (size_t)(vaddr & 0xFFFu);
    size_t run = 4096u - page_off;
    if (run > total_bytes - offset) run = total_bytes - offset;

    while (offset + run < total_bytes) {
        if (vaddr > (ipo_vaddr_t)UINTPTR_MAX - run || p0 > (ipo_paddr_t)UINT64_MAX - run) break;
        ipo_vaddr_t next_va = vaddr + (ipo_vaddr_t)run;
        ipo_paddr_t next_pa = address_space_virt_to_phys(next_va, require_writable);
        if (next_pa != p0 + (ipo_paddr_t)run) {
            break;
        }
        size_t step = 4096u;
        if (step > total_bytes - (offset + run)) {
            step = total_bytes - (offset + run);
        }
        run += step;
    }

    *out_paddr = (uint64_t)p0;
    *out_len = run;
    return true;
}

bool block_dev_flush(block_device_t *bdev) {
    if (!bdev) return false;
    if (bdev->ops && bdev->ops->flush) {
        return bdev->ops->flush(bdev);
    }
    return true;
}
