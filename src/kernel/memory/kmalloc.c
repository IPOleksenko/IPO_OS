#include <memory/kmalloc.h>
#include <memory/memory_map.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <kernel/smp.h>

static spinlock_t s_kmalloc_lock = {0};

#define KMALLOC_MAGIC       (0xDEADBEEF)
#define KMALLOC_FREED_MAGIC (0xDEADC0DE)

size_t kmalloc_get_heap_capacity(void) {
    uint32_t magic = *(volatile uint32_t *)(uintptr_t)E820_MAGIC_ADDR;
    uint32_t raw_count = *(volatile uint32_t *)(uintptr_t)E820_COUNT_ADDR;
    uint64_t ptr_val = ((uint64_t)*(volatile uint32_t *)(uintptr_t)(E820_PTR_ADDR + 4)) << 32 |
                       (uint64_t)*(volatile uint32_t *)(uintptr_t)E820_PTR_ADDR;
    const uint64_t heap_start = KMALLOC_HEAP_START;
    const uint64_t heap_limit = 0x08000000ull;

    if (magic == E820_MAGIC_VAL && raw_count > 0 && ptr_val != 0) {
        const e820_entry_t *entries = (const e820_entry_t *)(uintptr_t)ptr_val;
        uint64_t covered_end = heap_start;
        bool advanced;
        do {
            advanced = false;
            for (uint32_t i = 0; i < raw_count; i++) {
                if (entries[i].type != E820_TYPE_USABLE ||
                    entries[i].base > covered_end ||
                    entries[i].base + entries[i].length <= covered_end) {
                    continue;
                }
                covered_end = entries[i].base + entries[i].length;
                if (covered_end > heap_limit) covered_end = heap_limit;
                advanced = true;
            }
        } while (advanced && covered_end < heap_limit);
        return covered_end > heap_start
            ? (size_t)(covered_end - heap_start)
            : 0u;
    }

    uint64_t fallback_ram = *(volatile uint32_t *)(uintptr_t)E820_RAM_LOW_ADDR;
    if (fallback_ram <= heap_start) return 0u;
    uint64_t heap_end = fallback_ram < heap_limit ? fallback_ram : heap_limit;
    return (size_t)(heap_end - heap_start);
}

typedef struct __attribute__((aligned(16))) {
    size_t size;           // Total size including this header
    uint32_t magic;        // KMALLOC_MAGIC or KMALLOC_FREED_MAGIC
    uint32_t is_free;      // 1 if free, 0 if allocated
    uintptr_t padding;     // Pad header to 16-byte boundary
} kmalloc_block_t;

IPO_STATIC_ASSERT((sizeof(kmalloc_block_t) % 16u) == 0u, "kmalloc_block_t must stay 16-byte aligned");

#define BLOCK_HEADER_SIZE (sizeof(kmalloc_block_t))

typedef struct kmalloc_arena {
    uint8_t *base;
    size_t capacity;
    size_t used;
    size_t free_block_count;
    size_t first_free_offset;
    bool coalesce_pending;
    struct kmalloc_arena *next;
} kmalloc_arena_t;

static kmalloc_arena_t s_primary_arena = {0};

static size_t arena_capacity(const kmalloc_arena_t *a) {
    if (!a) return 0u;
    if (a == &s_primary_arena && a->capacity == 0u) {
        return KMALLOC_HEAP_SIZE;
    }
    return a->capacity;
}

void kmalloc_init(void) {
    memset(&s_primary_arena, 0, sizeof(s_primary_arena));
    s_primary_arena.base = (uint8_t *)(uintptr_t)KMALLOC_HEAP_START;
}

static void kmalloc_coalesce_and_shrink_arena(kmalloc_arena_t *a) {
    if (!a || a->base == NULL || a->used == 0 || !a->coalesce_pending) return;

    size_t scan_off = (a->first_free_offset < a->used) ? a->first_free_offset : 0u;
    uint8_t *ptr = a->base + scan_off;
    kmalloc_block_t *last_free = NULL;
    size_t new_free_count = 0;
    size_t new_first_free = SIZE_MAX;

    while ((size_t)(ptr - a->base) < a->used) {
        kmalloc_block_t *block = (kmalloc_block_t *)ptr;
        if (block->magic != KMALLOC_MAGIC && block->magic != KMALLOC_FREED_MAGIC) {
            break;
        }
        if (block->size < BLOCK_HEADER_SIZE) {
            break;
        }

        if (block->is_free) {
            size_t off = (size_t)(ptr - a->base);
            if (last_free != NULL) {
                last_free->size += block->size;
            } else {
                last_free = block;
                new_free_count++;
                if (off < new_first_free) new_first_free = off;
            }
        } else {
            last_free = NULL;
        }

        ptr += block->size;
    }

    if (last_free != NULL && ((uint8_t *)last_free + last_free->size == a->base + a->used)) {
        a->used = (size_t)((uint8_t *)last_free - a->base);
        if (new_free_count > 0u) new_free_count--;
        if (new_free_count == 0u) new_first_free = SIZE_MAX;
    }

    a->free_block_count = new_free_count;
    a->first_free_offset = (new_first_free == SIZE_MAX) ? a->used : new_first_free;
    a->coalesce_pending = false;
}

static kmalloc_block_t *find_free_block_arena(kmalloc_arena_t *a, size_t size) {
    if (!a || a->free_block_count == 0u) return NULL;
    kmalloc_coalesce_and_shrink_arena(a);
    if (a->free_block_count == 0u) return NULL;

    size_t scan_off = (a->first_free_offset < a->used) ? a->first_free_offset : a->used;
    uint8_t *ptr = a->base + scan_off;
    bool found_earlier_free = false;
    size_t next_first_free = a->used;

    while ((size_t)(ptr - a->base) < a->used) {
        kmalloc_block_t *block = (kmalloc_block_t *)ptr;

        if (block->magic != KMALLOC_MAGIC && block->magic != KMALLOC_FREED_MAGIC) {
            return NULL;
        }
        if (block->size < BLOCK_HEADER_SIZE) {
            return NULL;
        }

        if (block->is_free) {
            size_t off = (size_t)(ptr - a->base);
            if (block->size >= (size + BLOCK_HEADER_SIZE)) {
                if (!found_earlier_free) {
                    a->first_free_offset = off;
                }
                return block;
            }
            if (!found_earlier_free) {
                found_earlier_free = true;
                next_first_free = off;
            }
        }
        ptr += block->size;
    }

    a->first_free_offset = found_earlier_free ? next_first_free : a->used;
    return NULL;
}

static void split_block_arena(kmalloc_arena_t *a, kmalloc_block_t *block, size_t needed_size) {
    size_t total_needed = (needed_size + BLOCK_HEADER_SIZE + 15u) & ~15u;

    if (block->size < total_needed + BLOCK_HEADER_SIZE + 16u) {
        return;
    }

    size_t remainder_size = block->size - total_needed;
    kmalloc_block_t *remainder = (kmalloc_block_t *)((uint8_t *)block + total_needed);

    remainder->size = remainder_size;
    remainder->magic = KMALLOC_FREED_MAGIC;
    remainder->is_free = 1;
    remainder->padding = 0;

    block->size = total_needed;
    a->free_block_count++;
    size_t rem_off = (size_t)((uint8_t *)remainder - a->base);
    if (rem_off < a->first_free_offset) {
        a->first_free_offset = rem_off;
    }
    a->coalesce_pending = true;
}

static size_t kmalloc_align_size(size_t size) {
    if (size == 0 || size > SIZE_MAX - 15u) {
        return 0;
    }
    return (size + 15u) & ~15u;
}

static kmalloc_arena_t *kmalloc_find_arena_for_ptr(const void *ptr) {
    uintptr_t p = (uintptr_t)ptr;
    for (kmalloc_arena_t *a = &s_primary_arena; a != NULL; a = a->next) {
        if (!a->base) continue;
        uintptr_t start = (uintptr_t)a->base;
        uintptr_t end = start + a->used;
        if (p >= start + BLOCK_HEADER_SIZE && p <= end) {
            return a;
        }
    }
    return NULL;
}

static void *kmalloc_locked(size_t aligned_size, size_t *out_user_size) {
    if (aligned_size == 0 || aligned_size > SIZE_MAX - BLOCK_HEADER_SIZE - 15u) {
        return NULL;
    }

    if (s_primary_arena.base == NULL) {
        kmalloc_init();
    }

    size_t total_needed = (aligned_size + BLOCK_HEADER_SIZE + 15u) & ~15u;
    kmalloc_arena_t *chosen_arena = NULL;
    kmalloc_block_t *block = NULL;

    for (kmalloc_arena_t *a = &s_primary_arena; a != NULL; a = a->next) {
        block = find_free_block_arena(a, aligned_size);
        if (block != NULL) {
            chosen_arena = a;
            break;
        }
    }

    if (block == NULL) {
        for (kmalloc_arena_t *a = &s_primary_arena; a != NULL; a = a->next) {
            size_t cap = arena_capacity(a);
            if (total_needed <= cap && a->used <= cap - total_needed) {
                chosen_arena = a;
                block = (kmalloc_block_t *)(a->base + a->used);
                block->size = total_needed;
                block->magic = KMALLOC_MAGIC;
                block->is_free = 0;
                block->padding = 0;
                a->used += total_needed;
                break;
            }
        }
    }

    /* Dynamically allocate overflow heap arenas above 128 MiB if primary fills up */
    if (block == NULL && memory_map_get_region_count() > 0u) {
        size_t hdr_bytes = (sizeof(kmalloc_arena_t) + 15u) & ~(size_t)15u;
        size_t min_chunk = 4u * 1024u * 1024u;
        size_t want_payload = (total_needed > min_chunk) ? total_needed : min_chunk;
        void *raw = NULL;
        size_t alloc_sz = 0u;
        if (want_payload <= SIZE_MAX - hdr_bytes) {
            alloc_sz = hdr_bytes + want_payload;
            raw = memory_map_alloc(alloc_sz, 16u);
        }
        if (!raw && want_payload > total_needed && total_needed <= SIZE_MAX - hdr_bytes) {
            alloc_sz = hdr_bytes + total_needed;
            raw = memory_map_alloc(alloc_sz, 16u);
        }
        if (raw) {
            kmalloc_arena_t *na = (kmalloc_arena_t *)raw;
            memset(na, 0, hdr_bytes);
            na->base = (uint8_t *)raw + hdr_bytes;
            na->capacity = alloc_sz - hdr_bytes;
            kmalloc_arena_t *tail = &s_primary_arena;
            while (tail->next) tail = tail->next;
            tail->next = na;
            chosen_arena = na;
            block = (kmalloc_block_t *)(na->base + na->used);
            block->size = total_needed;
            block->magic = KMALLOC_MAGIC;
            block->is_free = 0;
            block->padding = 0;
            na->used += total_needed;
        }
    }

    if (block == NULL || chosen_arena == NULL) {
        return NULL;
    }

    if (block->is_free) {
        if (chosen_arena->free_block_count > 0u) chosen_arena->free_block_count--;
        block->magic = KMALLOC_MAGIC;
        block->is_free = 0;
        size_t blk_off = (size_t)((uint8_t *)block - chosen_arena->base);
        split_block_arena(chosen_arena, block, aligned_size);
        if (chosen_arena->free_block_count == 0u) {
            chosen_arena->first_free_offset = chosen_arena->used;
        } else if (blk_off == chosen_arena->first_free_offset) {
            chosen_arena->first_free_offset = blk_off + block->size;
        }
    }

    if (out_user_size) {
        *out_user_size = block->size > BLOCK_HEADER_SIZE
                             ? (block->size - BLOCK_HEADER_SIZE)
                             : aligned_size;
    }
    return (void *)((uint8_t *)block + BLOCK_HEADER_SIZE);
}

static void kfree_locked(void *ptr) {
    if (ptr == NULL) return;
    kmalloc_arena_t *a = kmalloc_find_arena_for_ptr(ptr);
    if (!a) return;

    kmalloc_block_t *block = (kmalloc_block_t *)ptr - 1;
    if (block->magic != KMALLOC_MAGIC || block->is_free) {
        return;
    }

    size_t off = (size_t)((uint8_t *)block - a->base);
    if (off + block->size == a->used && a->free_block_count == 0u) {
        a->used = off;
        a->first_free_offset = a->used;
        return;
    }

    block->is_free = 1;
    block->magic = KMALLOC_FREED_MAGIC;
    a->free_block_count++;
    if (off < a->first_free_offset) {
        a->first_free_offset = off;
    }
    a->coalesce_pending = true;
    if (off + block->size == a->used) {
        kmalloc_coalesce_and_shrink_arena(a);
    }
}

void *kmalloc(size_t size) {
    size_t aligned_size = kmalloc_align_size(size);
    if (aligned_size == 0) {
        return NULL;
    }

    ipo_reg_t irq_flags = spin_lock_irqsave(&s_kmalloc_lock);
    void *user_ptr = kmalloc_locked(aligned_size, NULL);
    spin_unlock_irqrestore(&s_kmalloc_lock, irq_flags);

    if (user_ptr) {
        memset(user_ptr, 0, aligned_size);
    }
    return user_ptr;
}

void kfree(void *ptr) {
    if (ptr == NULL) {
        return;
    }

    ipo_reg_t irq_flags = spin_lock_irqsave(&s_kmalloc_lock);
    kfree_locked(ptr);
    spin_unlock_irqrestore(&s_kmalloc_lock, irq_flags);
}

void *krealloc(void *ptr, size_t size) {
    if (ptr == NULL) {
        return kmalloc(size);
    }
    if (size == 0) {
        kfree(ptr);
        return NULL;
    }

    size_t aligned_size = kmalloc_align_size(size);
    if (aligned_size == 0) {
        return NULL;
    }

    ipo_reg_t irq_flags = spin_lock_irqsave(&s_kmalloc_lock);
    kmalloc_arena_t *a = kmalloc_find_arena_for_ptr(ptr);
    if (!a) {
        spin_unlock_irqrestore(&s_kmalloc_lock, irq_flags);
        return NULL;
    }

    kmalloc_block_t *block = (kmalloc_block_t *)ptr - 1;
    if (block->magic != KMALLOC_MAGIC || block->is_free) {
        spin_unlock_irqrestore(&s_kmalloc_lock, irq_flags);
        return NULL;
    }

    size_t old_user_size = block->size > BLOCK_HEADER_SIZE ? (block->size - BLOCK_HEADER_SIZE) : 0;
    if (size <= old_user_size) {
        spin_unlock_irqrestore(&s_kmalloc_lock, irq_flags);
        return ptr;
    }

    size_t new_user_size = 0;
    void *new_ptr = kmalloc_locked(aligned_size, &new_user_size);
    if (!new_ptr) {
        spin_unlock_irqrestore(&s_kmalloc_lock, irq_flags);
        return NULL;
    }

    memcpy(new_ptr, ptr, old_user_size);
    if (new_user_size > old_user_size) {
        memset((uint8_t *)new_ptr + old_user_size, 0, new_user_size - old_user_size);
    }
    kfree_locked(ptr);
    spin_unlock_irqrestore(&s_kmalloc_lock, irq_flags);
    return new_ptr;
}

bool kgrow_array(void **ptr, size_t *cap, size_t min_cap, size_t elem_size, size_t init_cap) {
    if (!ptr || !cap || elem_size == 0) {
        return false;
    }
    if (min_cap > SIZE_MAX / elem_size) {
        return false;
    }
    if (*ptr != NULL && *cap >= min_cap) {
        return true;
    }

    size_t old_cap = *cap;
    size_t max_elems = SIZE_MAX / elem_size;
    size_t new_cap = (old_cap > 0) ? old_cap : (init_cap > 0 ? init_cap : 8u);
    if (new_cap > max_elems) {
        new_cap = max_elems;
    }
    while (new_cap < min_cap) {
        if (new_cap > max_elems / 2u) {
            new_cap = min_cap;
            break;
        }
        new_cap *= 2u;
    }

    void *grown = krealloc(*ptr, new_cap * elem_size);
    if (!grown) {
        return false;
    }
    if (new_cap > old_cap && *ptr != NULL) {
        memset((uint8_t *)grown + old_cap * elem_size, 0, (new_cap - old_cap) * elem_size);
    }
    *ptr = grown;
    *cap = new_cap;
    return true;
}

void kmalloc_get_stats(kmalloc_stats_t *out) {
    if (out == NULL) return;

    ipo_reg_t irq_flags = spin_lock_irqsave(&s_kmalloc_lock);

    out->heap_total   = 0;
    out->heap_used    = 0;
    out->alloc_bytes  = 0;
    out->free_bytes   = 0;
    out->alloc_blocks = 0;
    out->free_blocks  = 0;
    out->block_header = BLOCK_HEADER_SIZE;

    for (kmalloc_arena_t *a = &s_primary_arena; a != NULL; a = a->next) {
        out->heap_total += arena_capacity(a);
        out->heap_used  += a->used;
        if (a->base == NULL) continue;
        uint8_t *ptr = a->base;
        while ((size_t)(ptr - a->base) < a->used) {
            kmalloc_block_t *block = (kmalloc_block_t *)ptr;
            if (block->magic != KMALLOC_MAGIC && block->magic != KMALLOC_FREED_MAGIC) {
                break;
            }
            if (block->size < BLOCK_HEADER_SIZE) {
                break;
            }
            size_t user_size = block->size > BLOCK_HEADER_SIZE
                               ? block->size - BLOCK_HEADER_SIZE : 0;
            if (block->is_free) {
                out->free_bytes  += user_size;
                out->free_blocks += 1;
            } else {
                out->alloc_bytes  += user_size;
                out->alloc_blocks += 1;
            }
            ptr += block->size;
        }
    }

    spin_unlock_irqrestore(&s_kmalloc_lock, irq_flags);
}
