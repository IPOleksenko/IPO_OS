#include <memory/kmalloc.h>
#include <memory/memory_map.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <kernel/smp.h>

static spinlock_t s_kmalloc_lock = {0};

#define KMALLOC_MAGIC       (0xDEADBEEFu)
#define KMALLOC_FREED_MAGIC (0xDEADC0DEu)

#define KM_FLAG_FREE        (1u)
#define KM_FLAG_PREV_FREE   (2u)
#define KMALLOC_NUM_BINS    (32u)

ipo_vaddr_t kmalloc_get_heap_start(void) {
    return (ipo_vaddr_t)memory_map_get_kmalloc_base();
}

size_t kmalloc_get_heap_capacity(void) {
    return (size_t)memory_map_get_kmalloc_capacity();
}

typedef struct __attribute__((aligned(16))) {
    size_t    size;      /* Total block size including header */
    uint32_t  magic;     /* KMALLOC_MAGIC or KMALLOC_FREED_MAGIC */
    uint32_t  flags;     /* KM_FLAG_FREE | KM_FLAG_PREV_FREE */
    uintptr_t padding;   /* Pad header to 16-byte boundary */
} kmalloc_block_t;

IPO_STATIC_ASSERT((sizeof(kmalloc_block_t) % 16u) == 0u, "kmalloc_block_t must stay 16-byte aligned");

typedef struct kmalloc_arena {
    uint8_t *base;
    size_t capacity;
    size_t used;
    struct kmalloc_arena *next;
} kmalloc_arena_t;

/* Intrusive node + trailing boundary tag stored inside free block payload only */
typedef struct {
    kmalloc_block_t *prev;
    kmalloc_block_t *next;
    kmalloc_arena_t *arena;
} kmalloc_free_node_t;

#define BLOCK_HEADER_SIZE (sizeof(kmalloc_block_t))
#define MIN_PAYLOAD_SIZE  ((sizeof(kmalloc_free_node_t) + sizeof(size_t) + 15u) & ~(size_t)15u)

static kmalloc_arena_t  s_primary_arena = {0};
static kmalloc_block_t *s_free_bins[KMALLOC_NUM_BINS];
static uint32_t         s_bin_bitmap = 0u;

static inline kmalloc_free_node_t *blk_free_node(kmalloc_block_t *b) {
    return (kmalloc_free_node_t *)((uint8_t *)b + BLOCK_HEADER_SIZE);
}

static inline void blk_write_footer(kmalloc_block_t *b) {
    size_t *footer = (size_t *)((uint8_t *)b + b->size - sizeof(size_t));
    *footer = b->size;
}

static inline kmalloc_block_t *blk_prev_phys(kmalloc_block_t *b) {
    size_t prev_sz = *(const size_t *)((const uint8_t *)b - sizeof(size_t));
    return (kmalloc_block_t *)((uint8_t *)b - prev_sz);
}

static inline uint32_t kmalloc_bin_index(size_t user_size) {
    if (user_size <= 16u) return 0u;
    if (user_size <= 128u) return (uint32_t)((user_size - 16u) >> 4);
    uint64_t scaled = (uint64_t)(user_size >> 7);
    uint32_t msb = 0u;
    if (scaled > 0xFFFFFFFFULL) {
        msb = 32u + (uint32_t)(31 - __builtin_clz((uint32_t)(scaled >> 32)));
    } else {
        msb = (uint32_t)(31 - __builtin_clz((uint32_t)scaled));
    }
    uint32_t bin = 7u + msb;
    return (bin >= KMALLOC_NUM_BINS) ? (KMALLOC_NUM_BINS - 1u) : bin;
}

static void bin_insert(kmalloc_arena_t *a, kmalloc_block_t *b) {
    size_t user_size = b->size - BLOCK_HEADER_SIZE;
    uint32_t bin = kmalloc_bin_index(user_size);
    kmalloc_free_node_t *n = blk_free_node(b);
    kmalloc_block_t *head = s_free_bins[bin];

    n->prev = NULL;
    n->next = head;
    n->arena = a;
    if (head) {
        blk_free_node(head)->prev = b;
    }
    s_free_bins[bin] = b;
    s_bin_bitmap |= (1u << bin);

    b->flags |= KM_FLAG_FREE;
    b->magic = KMALLOC_FREED_MAGIC;
    blk_write_footer(b);

    uint8_t *end = (uint8_t *)b + b->size;
    if (end < a->base + a->used) {
        kmalloc_block_t *next_phys = (kmalloc_block_t *)end;
        next_phys->flags |= KM_FLAG_PREV_FREE;
    }
}

static void bin_remove(kmalloc_block_t *b) {
    size_t user_size = b->size - BLOCK_HEADER_SIZE;
    uint32_t bin = kmalloc_bin_index(user_size);
    kmalloc_free_node_t *n = blk_free_node(b);

    if (n->prev) {
        blk_free_node(n->prev)->next = n->next;
    } else {
        s_free_bins[bin] = n->next;
        if (!n->next) {
            s_bin_bitmap &= ~(1u << bin);
        }
    }
    if (n->next) {
        blk_free_node(n->next)->prev = n->prev;
    }
    n->prev = NULL;
    n->next = NULL;
}

static size_t arena_capacity(kmalloc_arena_t *a) {
    if (!a) return 0u;
    if (a == &s_primary_arena && a->capacity == 0u) {
        a->capacity = KMALLOC_HEAP_SIZE;
    }
    return a->capacity;
}

void kmalloc_init(void) {
    memset(&s_primary_arena, 0, sizeof(s_primary_arena));
    memset(s_free_bins, 0, sizeof(s_free_bins));
    s_bin_bitmap = 0u;
    s_primary_arena.base = (uint8_t *)(uintptr_t)KMALLOC_HEAP_START;
    s_primary_arena.capacity = KMALLOC_HEAP_SIZE;
}

static size_t kmalloc_align_size(size_t size) {
    if (size == 0u || size > SIZE_MAX - 15u) {
        return 0u;
    }
    size_t aligned = (size + 15u) & ~(size_t)15u;
    if (aligned < MIN_PAYLOAD_SIZE) aligned = MIN_PAYLOAD_SIZE;
    return aligned;
}

static kmalloc_block_t *find_free_block(size_t total_needed, size_t aligned_user, kmalloc_arena_t **out_arena) {
    uint32_t start_bin = kmalloc_bin_index(aligned_user);

    /* Search target bin first-fit (entries may round down into this bin) */
    for (kmalloc_block_t *b = s_free_bins[start_bin]; b != NULL; b = blk_free_node(b)->next) {
        if (b->size >= total_needed) {
            *out_arena = blk_free_node(b)->arena;
            return b;
        }
    }

    /* Jump in O(1) to the smallest non-empty strictly higher bin (guaranteed >= aligned_user) */
    if (start_bin + 1u < KMALLOC_NUM_BINS) {
        uint32_t mask = ~0u << (start_bin + 1u);
        uint32_t avail = s_bin_bitmap & mask;
        if (avail != 0u) {
            uint32_t hb = (uint32_t)__builtin_ctz(avail);
            for (kmalloc_block_t *b = s_free_bins[hb]; b != NULL; b = blk_free_node(b)->next) {
                if (b->size >= total_needed) {
                    *out_arena = blk_free_node(b)->arena;
                    return b;
                }
            }
        }
    }

    return NULL;
}

static void split_block_arena(kmalloc_arena_t *a, kmalloc_block_t *block, size_t total_needed) {
    if (block->size < total_needed + BLOCK_HEADER_SIZE + MIN_PAYLOAD_SIZE) {
        return;
    }
    size_t remainder_size = block->size - total_needed;
    kmalloc_block_t *remainder = (kmalloc_block_t *)((uint8_t *)block + total_needed);
    remainder->size = remainder_size;
    remainder->magic = KMALLOC_FREED_MAGIC;
    remainder->flags = 0u; /* prev (block) is allocated */
    remainder->padding = 0u;

    block->size = total_needed;
    bin_insert(a, remainder);
}

static kmalloc_arena_t *kmalloc_find_arena_for_ptr(const void *ptr) {
    uintptr_t p = (uintptr_t)ptr;
    for (kmalloc_arena_t *a = &s_primary_arena; a != NULL; a = a->next) {
        if (!a->base) continue;
        uintptr_t start = (uintptr_t)a->base;
        uintptr_t end = start + a->used;
        if (p >= start + BLOCK_HEADER_SIZE && p < end) {
            return a;
        }
    }
    return NULL;
}

static void *kmalloc_locked(size_t aligned_size, size_t *out_user_size) {
    if (aligned_size == 0u || aligned_size > SIZE_MAX - BLOCK_HEADER_SIZE - 15u) {
        return NULL;
    }
    if (s_primary_arena.base == NULL) {
        kmalloc_init();
    }

    size_t total_needed = (aligned_size + BLOCK_HEADER_SIZE + 15u) & ~(size_t)15u;
    kmalloc_arena_t *chosen_arena = NULL;
    kmalloc_block_t *block = find_free_block(total_needed, aligned_size, &chosen_arena);

    if (block != NULL && chosen_arena != NULL) {
        bin_remove(block);
        block->flags &= ~KM_FLAG_FREE;
        block->magic = KMALLOC_MAGIC;
        uint8_t *end = (uint8_t *)block + block->size;
        if (end < chosen_arena->base + chosen_arena->used) {
            ((kmalloc_block_t *)end)->flags &= ~KM_FLAG_PREV_FREE;
        }
        split_block_arena(chosen_arena, block, total_needed);
    } else {
        for (kmalloc_arena_t *a = &s_primary_arena; a != NULL; a = a->next) {
            size_t cap = arena_capacity(a);
            if (total_needed <= cap && a->used <= cap - total_needed) {
                chosen_arena = a;
                block = (kmalloc_block_t *)(a->base + a->used);
                block->size = total_needed;
                block->magic = KMALLOC_MAGIC;
                block->flags = 0u; /* prev physical block is never free when appending */
                block->padding = 0u;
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
            block->flags = 0u;
            block->padding = 0u;
            na->used += total_needed;
        }
    }

    if (block == NULL || chosen_arena == NULL) {
        return NULL;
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
    if (block->magic != KMALLOC_MAGIC || (block->flags & KM_FLAG_FREE)) {
        return;
    }

    /* O(1) coalesce with previous free physical block via boundary tag */
    if ((block->flags & KM_FLAG_PREV_FREE) && (uint8_t *)block > a->base) {
        kmalloc_block_t *prev = blk_prev_phys(block);
        if ((uint8_t *)prev >= a->base && prev->magic == KMALLOC_FREED_MAGIC && (prev->flags & KM_FLAG_FREE)) {
            bin_remove(prev);
            prev->size += block->size;
            block = prev;
        }
    }

    /* O(1) coalesce with next free physical block */
    uint8_t *end = (uint8_t *)block + block->size;
    if (end < a->base + a->used) {
        kmalloc_block_t *next = (kmalloc_block_t *)end;
        if (next->magic == KMALLOC_FREED_MAGIC && (next->flags & KM_FLAG_FREE)) {
            bin_remove(next);
            block->size += next->size;
            end = (uint8_t *)block + block->size;
        }
    }

    /* Shrink arena watermark if merged block sits at the arena tail */
    if (end == a->base + a->used) {
        a->used = (size_t)((uint8_t *)block - a->base);
        return;
    }

    bin_insert(a, block);
}

void *kmalloc(size_t size) {
    size_t aligned_size = kmalloc_align_size(size);
    if (aligned_size == 0u) {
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
    if (size == 0u) {
        kfree(ptr);
        return NULL;
    }

    size_t aligned_size = kmalloc_align_size(size);
    if (aligned_size == 0u || aligned_size > SIZE_MAX - BLOCK_HEADER_SIZE - 15u) {
        return NULL;
    }

    ipo_reg_t irq_flags = spin_lock_irqsave(&s_kmalloc_lock);
    kmalloc_arena_t *a = kmalloc_find_arena_for_ptr(ptr);
    if (!a) {
        spin_unlock_irqrestore(&s_kmalloc_lock, irq_flags);
        return NULL;
    }

    kmalloc_block_t *block = (kmalloc_block_t *)ptr - 1;
    if (block->magic != KMALLOC_MAGIC || (block->flags & KM_FLAG_FREE)) {
        spin_unlock_irqrestore(&s_kmalloc_lock, irq_flags);
        return NULL;
    }

    size_t old_user_size = block->size > BLOCK_HEADER_SIZE ? (block->size - BLOCK_HEADER_SIZE) : 0u;
    if (size <= old_user_size) {
        spin_unlock_irqrestore(&s_kmalloc_lock, irq_flags);
        return ptr;
    }

    /* Try O(1) in-place expansion into an immediately following free block */
    size_t total_needed = (aligned_size + BLOCK_HEADER_SIZE + 15u) & ~(size_t)15u;
    uint8_t *end = (uint8_t *)block + block->size;
    if (end < a->base + a->used) {
        kmalloc_block_t *next = (kmalloc_block_t *)end;
        if (next->magic == KMALLOC_FREED_MAGIC && (next->flags & KM_FLAG_FREE) &&
            block->size <= SIZE_MAX - next->size &&
            block->size + next->size >= total_needed) {
            bin_remove(next);
            block->size += next->size;
            uint8_t *new_end = (uint8_t *)block + block->size;
            if (new_end < a->base + a->used) {
                ((kmalloc_block_t *)new_end)->flags &= ~KM_FLAG_PREV_FREE;
            }
            split_block_arena(a, block, total_needed);
            size_t new_user_size = block->size - BLOCK_HEADER_SIZE;
            if (new_user_size > old_user_size) {
                memset((uint8_t *)ptr + old_user_size, 0, new_user_size - old_user_size);
            }
            spin_unlock_irqrestore(&s_kmalloc_lock, irq_flags);
            return ptr;
        }
    }

    size_t new_user_size = 0u;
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
    if (!ptr || !cap || elem_size == 0u) {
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
    size_t new_cap = (old_cap > 0u) ? old_cap : (init_cap > 0u ? init_cap : 8u);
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
            if (block->flags & KM_FLAG_FREE) {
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
