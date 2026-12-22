#include <memory/memory_map.h>
#include <memory/address_space.h>
#include <memory/kmalloc.h>
#include <arch/cpu_regs.h>
#include <kernel/smp.h>
#include <stdio.h>
#include <string.h>

static spinlock_t s_memory_map_lock = {0};

static memory_region_t *regions = NULL;
static uint32_t region_count = 0;
static uint32_t region_capacity = 0;
static uint64_t total_usable_ram = 0;

static e820_entry_t *s_raw_e820_entries = NULL;
static uint32_t s_raw_e820_count = 0;
static uint32_t s_raw_e820_capacity = 0;
static ipo_paddr_t memory_pointer_ceiling(void);

static const ipo_boot_handover_t *s_boot_handover = NULL;
extern char _kernel_bss_end[];

static bool s_layout_ready = false;
static ipo_paddr_t s_kmalloc_base = 0u;
static ipo_size_t s_kmalloc_cap = 0u;
static ipo_paddr_t s_pool_floor = 0u;

#define MEMORY_PAGE_SIZE 4096u
#define MEMORY_PROC_HEAP_START 0x00800000ULL
#define MEMORY_PROC_RESERVE_CAP (56ULL * 1024ULL * 1024ULL)
#define MEMORY_KMALLOC_PRIMARY_CAP (64ULL * 1024ULL * 1024ULL)

static bool memory_read_boot_source(bool *out_have_e820, const e820_entry_t **out_entries,
                                    uint32_t *out_count, uint64_t *out_ptr_val,
                                    uint64_t *out_fallback_ram) {
    if (s_boot_handover &&
        s_boot_handover->magic == IPO_BOOT_HANDOVER_SIG_U64 &&
        s_boot_handover->e820_count > 0u &&
        s_boot_handover->e820_table_paddr != 0u) {
        *out_have_e820 = true;
        *out_count = s_boot_handover->e820_count;
        *out_ptr_val = s_boot_handover->e820_table_paddr;
        *out_entries = (const e820_entry_t *)(uintptr_t)s_boot_handover->e820_table_paddr;
        *out_fallback_ram = s_boot_handover->total_usable_ram;
        return true;
    }

    uint32_t magic = *(volatile uint32_t *)(uintptr_t)E820_MAGIC_ADDR;
    uint32_t raw_count = *(volatile uint32_t *)(uintptr_t)E820_COUNT_ADDR;
    uint64_t ptr_val = ((uint64_t)*(volatile uint32_t *)(uintptr_t)(E820_PTR_ADDR + 4)) << 32 |
                       (uint64_t)*(volatile uint32_t *)(uintptr_t)E820_PTR_ADDR;
    uint64_t fallback_ram = ((uint64_t)*(volatile uint32_t *)(uintptr_t)E820_RAM_HIGH_ADDR << 32) |
                            (uint64_t)*(volatile uint32_t *)(uintptr_t)E820_RAM_LOW_ADDR;
    *out_count = raw_count;
    *out_ptr_val = ptr_val;
    *out_fallback_ram = fallback_ram;
    if (magic == E820_MAGIC_VAL && raw_count > 0u && ptr_val != 0u) {
        *out_have_e820 = true;
        *out_entries = (const e820_entry_t *)(uintptr_t)ptr_val;
    } else {
        *out_have_e820 = false;
        *out_entries = NULL;
    }
    return true;
}

static uint64_t memory_align_up_u64(uint64_t v, uint64_t align) {
    uint64_t rem = v % align;
    if (rem == 0ULL) return v;
    if (v > UINT64_MAX - (align - rem)) return UINT64_MAX;
    return v + (align - rem);
}

static uint64_t memory_align_down_u64(uint64_t v, uint64_t align) {
    return v - (v % align);
}

static void memory_find_largest_usable_span(bool have_e820, const e820_entry_t *entries,
                                            uint32_t raw_count, uint64_t fallback_ram,
                                            uint64_t min_base, uint64_t max_ptr_addr,
                                            uint64_t *out_start, uint64_t *out_end) {
    uint64_t best_s = 0ULL, best_e = 0ULL;
    if (!have_e820 || !entries || raw_count == 0u) {
        uint64_t end = (fallback_ram > max_ptr_addr) ? max_ptr_addr : fallback_ram;
        end = memory_align_down_u64(end, MEMORY_PAGE_SIZE);
        uint64_t start = memory_align_up_u64(min_base, MEMORY_PAGE_SIZE);
        if (end > start) {
            best_s = start;
            best_e = end;
        }
        *out_start = best_s;
        *out_end = best_e;
        return;
    }

    for (uint32_t i = 0u; i < raw_count; i++) {
        if (entries[i].type != E820_TYPE_USABLE || entries[i].length == 0ULL) continue;
        uint64_t s = entries[i].base;
        uint64_t e = (entries[i].length > UINT64_MAX - s) ? UINT64_MAX : (s + entries[i].length);
        if (e > max_ptr_addr) e = max_ptr_addr;
        if (e <= min_base) continue;
        if (s < min_base) s = min_base;

        bool merged;
        do {
            merged = false;
            for (uint32_t j = 0u; j < raw_count; j++) {
                if (entries[j].type != E820_TYPE_USABLE || entries[j].length == 0ULL) continue;
                uint64_t js = entries[j].base;
                uint64_t je = (entries[j].length > UINT64_MAX - js) ? UINT64_MAX : (js + entries[j].length);
                if (je > max_ptr_addr) je = max_ptr_addr;
                if (js <= e && je > e) {
                    e = je;
                    merged = true;
                }
            }
        } while (merged);

        uint64_t as = memory_align_up_u64(s, MEMORY_PAGE_SIZE);
        uint64_t ae = memory_align_down_u64(e, MEMORY_PAGE_SIZE);
        if (ae > as && (ae - as) > (best_e - best_s)) {
            best_s = as;
            best_e = ae;
        }
    }
    *out_start = best_s;
    *out_end = best_e;
}

/* Compute dynamic kernel heap and page-pool boundaries straight from bios RAM map
 * without allocating memory, eliminating hardcoded 64 MiB / 128 MiB RAM floors. */
static void memory_map_ensure_layout(void) {
    if (s_layout_ready) return;

    bool have_e820 = false;
    const e820_entry_t *entries = NULL;
    uint32_t raw_count = 0u;
    uint64_t ptr_val = 0ULL;
    uint64_t fallback_ram = 0ULL;
    memory_read_boot_source(&have_e820, &entries, &raw_count, &ptr_val, &fallback_ram);

    const uint64_t max_ptr_addr = (uint64_t)memory_pointer_ceiling();
    uint64_t kernel_end = memory_align_up_u64((uint64_t)(uintptr_t)_kernel_bss_end, MEMORY_PAGE_SIZE);
    uint64_t low_floor = (kernel_end > 0x00500000ULL) ? kernel_end : 0x00500000ULL;

    uint64_t span_s = 0ULL, span_e = 0ULL;
    bool above_proc_heap = true;
    memory_find_largest_usable_span(have_e820, entries, raw_count, fallback_ram,
                                    MEMORY_PROC_HEAP_START, max_ptr_addr, &span_s, &span_e);
    if (span_e <= span_s || (span_e - span_s) < (MEMORY_PAGE_SIZE * 16ULL)) {
        above_proc_heap = false;
        memory_find_largest_usable_span(have_e820, entries, raw_count, fallback_ram,
                                        low_floor, max_ptr_addr, &span_s, &span_e);
    }

    if (span_e <= span_s) {
        s_kmalloc_base = 0u;
        s_kmalloc_cap = 0u;
        s_pool_floor = (ipo_paddr_t)low_floor;
        s_layout_ready = true;
        return;
    }

    uint64_t span_len = span_e - span_s;
    uint64_t proc_reserve = 0ULL;
    if (above_proc_heap && span_s == MEMORY_PROC_HEAP_START) {
        proc_reserve = span_len / 4ULL;
        if (proc_reserve > MEMORY_PROC_RESERVE_CAP) {
            proc_reserve = MEMORY_PROC_RESERVE_CAP;
        }
        proc_reserve = memory_align_down_u64(proc_reserve, MEMORY_PAGE_SIZE);
    }

    uint64_t km_base = span_s + proc_reserve;
    uint64_t after_proc = (span_e > km_base) ? (span_e - km_base) : 0ULL;
    uint64_t km_cap = after_proc / 3ULL;
    if (km_cap > MEMORY_KMALLOC_PRIMARY_CAP) {
        km_cap = MEMORY_KMALLOC_PRIMARY_CAP;
    }
    km_cap = memory_align_down_u64(km_cap, MEMORY_PAGE_SIZE);
    if (km_cap > (uint64_t)SIZE_MAX) {
        km_cap = memory_align_down_u64((uint64_t)SIZE_MAX, MEMORY_PAGE_SIZE);
    }

    s_kmalloc_base = (ipo_paddr_t)km_base;
    s_kmalloc_cap = (ipo_size_t)km_cap;
    s_pool_floor = (ipo_paddr_t)(km_base + km_cap);
    s_layout_ready = true;
}

ipo_paddr_t memory_map_get_kmalloc_base(void) {
    memory_map_ensure_layout();
    return s_kmalloc_base;
}

ipo_size_t memory_map_get_kmalloc_capacity(void) {
    memory_map_ensure_layout();
    return s_kmalloc_cap;
}

ipo_paddr_t memory_map_get_pool_base(void) {
    memory_map_ensure_layout();
    return s_pool_floor;
}

typedef struct reusable_frame {
    struct reusable_frame *next;
} reusable_frame_t;

static spinlock_t s_frame_lock = {0};
static uint64_t *s_frame_bitmap = NULL;
static size_t s_frame_bitmap_words = 0u;
static reusable_frame_t *s_free_frames = NULL;

typedef struct {
    uint64_t base;
    uint64_t end;
    uint64_t cursor;
} highmem_span_t;

static highmem_span_t *s_hm_spans = NULL;
static uint32_t s_hm_span_count = 0u;
static uint32_t s_hm_span_cap = 0u;
static uint64_t *s_hm_free = NULL;
static size_t s_hm_free_count = 0u;
static size_t s_hm_free_cap = 0u;
static uint64_t s_hm_total_bytes = 0ULL;
static uint64_t s_hm_free_bytes = 0ULL;

static void memory_highmem_add_span(uint64_t base, uint64_t end) {
    if (end <= 0x100000000ULL) return;
    if (base < 0x100000000ULL) base = 0x100000000ULL;
    uint64_t abase = memory_align_up_u64(base, MEMORY_PAGE_SIZE);
    uint64_t aend = memory_align_down_u64(end, MEMORY_PAGE_SIZE);
    if (aend <= abase) return;
    if (s_hm_span_count >= s_hm_span_cap) {
        uint32_t nc = s_hm_span_cap ? (s_hm_span_cap * 2u) : 4u;
        highmem_span_t *na = (highmem_span_t *)krealloc(s_hm_spans, (size_t)nc * sizeof(highmem_span_t));
        if (!na) return;
        s_hm_spans = na;
        s_hm_span_cap = nc;
    }
    s_hm_spans[s_hm_span_count].base = abase;
    s_hm_spans[s_hm_span_count].end = aend;
    s_hm_spans[s_hm_span_count].cursor = abase;
    s_hm_span_count++;
    uint64_t sz = aend - abase;
    s_hm_total_bytes += sz;
    s_hm_free_bytes += sz;
}

static ipo_paddr_t memory_pointer_ceiling(void) {
    if (sizeof(void *) >= 8u) {
        return UINT64_MAX;
    }
    return 0x100000000ULL;
}

static bool memory_frame_ensure_word(uint64_t word_index) {
    if (word_index < (uint64_t)s_frame_bitmap_words && s_frame_bitmap != NULL) {
        return true;
    }
    size_t old_words = s_frame_bitmap_words;
    size_t new_words = old_words ? old_words : 512u;
    while ((uint64_t)new_words <= word_index) {
        if (new_words > SIZE_MAX / 2u) return false;
        new_words *= 2u;
    }
    if (new_words > SIZE_MAX / sizeof(uint64_t)) return false;
    uint64_t *nb = (uint64_t *)krealloc(s_frame_bitmap, new_words * sizeof(uint64_t));
    if (!nb) return false;
    for (size_t i = old_words; i < new_words; i++) {
        nb[i] = 0ULL;
    }
    s_frame_bitmap = nb;
    s_frame_bitmap_words = new_words;
    return true;
}

static bool memory_frame_is_allocated(uint64_t frame_index) {
    uint64_t word_index = frame_index >> 6;
    if (!s_frame_bitmap || word_index >= (uint64_t)s_frame_bitmap_words) {
        return false;
    }
    return (s_frame_bitmap[word_index] & (1ULL << (frame_index & 63u))) != 0ULL;
}

static bool memory_frame_set_allocated(uint64_t frame_index, bool allocated) {
    uint64_t word_index = frame_index >> 6;
    if (allocated) {
        if (!memory_frame_ensure_word(word_index)) {
            return false;
        }
        s_frame_bitmap[word_index] |= (1ULL << (frame_index & 63u));
        return true;
    }
    if (!s_frame_bitmap || word_index >= (uint64_t)s_frame_bitmap_words) {
        return false;
    }
    s_frame_bitmap[word_index] &= ~(1ULL << (frame_index & 63u));
    return true;
}

static bool memory_map_add_region(ipo_paddr_t base, ipo_uoff_t size, ipo_uoff_t used, bool is_usable) {
    if (region_count >= region_capacity) {
        uint32_t new_cap = (region_capacity == 0u) ? 8u : (region_capacity * 2u);
        memory_region_t *new_buf = (memory_region_t *)krealloc(
            regions, (size_t)new_cap * sizeof(memory_region_t));
        if (!new_buf) return false;
        regions = new_buf;
        region_capacity = new_cap;
    }
    regions[region_count].base = base;
    regions[region_count].size = size;
    regions[region_count].used = used;
    regions[region_count].is_usable = is_usable;
    region_count++;
    return true;
}

static bool memory_map_add_raw_e820(const e820_entry_t *entry) {
    if (!entry) return false;
    if (s_raw_e820_count >= s_raw_e820_capacity) {
        uint32_t new_cap = (s_raw_e820_capacity == 0u) ? 16u : (s_raw_e820_capacity * 2u);
        e820_entry_t *new_buf = (e820_entry_t *)krealloc(
            s_raw_e820_entries, (size_t)new_cap * sizeof(e820_entry_t));
        if (!new_buf) return false;
        s_raw_e820_entries = new_buf;
        s_raw_e820_capacity = new_cap;
    }
    s_raw_e820_entries[s_raw_e820_count++] = *entry;
    return true;
}

const char *memory_map_e820_type_name(uint32_t type) {
    switch (type) {
        case E820_TYPE_USABLE:       return "Usable RAM";
        case E820_TYPE_RESERVED:     return "Reserved";
        case E820_TYPE_ACPI_RECLAIM: return "ACPI Reclaim";
        case E820_TYPE_ACPI_NVS:     return "ACPI NVS";
        case E820_TYPE_BAD:          return "Bad Memory";
        default:                     return "Unknown";
    }
}

uint32_t memory_map_get_raw_e820_count(void) {
    return s_raw_e820_count;
}

const e820_entry_t *memory_map_get_raw_e820_entry(uint32_t index) {
    if (index >= s_raw_e820_count) return NULL;
    return &s_raw_e820_entries[index];
}

void memory_map_init_handover(const ipo_boot_handover_t *handover) {
    s_boot_handover = handover;
    memory_map_init();
}

void memory_map_init(void) {
    uint32_t raw_count = 0u;
    uint64_t ptr_val = 0u;
    uint64_t fallback_ram = 0u;
    bool have_e820 = false;
    const e820_entry_t *entries = NULL;

    memory_read_boot_source(&have_e820, &entries, &raw_count, &ptr_val, &fallback_ram);
    memory_map_ensure_layout();

    region_count = 0u;
    total_usable_ram = 0u;
    s_raw_e820_count = 0u;
    s_hm_span_count = 0u;
    s_hm_free_count = 0u;
    s_hm_total_bytes = 0ULL;
    s_hm_free_bytes = 0ULL;

    const ipo_paddr_t max_ptr_addr = memory_pointer_ceiling();
    const ipo_paddr_t pool_floor = s_pool_floor;

    if (have_e820 && entries) {
        printf("[mem] BIOS E820 Memory Map: %u entries at 0x%llx\n",
               raw_count, (unsigned long long)ptr_val);

        for (uint32_t i = 0u; i < raw_count; i++) {
            memory_map_add_raw_e820(&entries[i]);
            uint64_t base = entries[i].base;
            uint64_t len = entries[i].length;
            uint32_t type = entries[i].type;

            if (len == 0u) continue;

            uint64_t kib = len / 1024ULL;
            char kib_buf[32];
            size_t kpos = 0u;
            if (kib == 0ULL) {
                kib_buf[kpos++] = '0';
            } else {
                char rev[32];
                size_t rpos = 0u;
                uint64_t v = kib;
                while (v > 0ULL && rpos < sizeof(rev)) {
                    rev[rpos++] = (char)('0' + (v % 10ULL));
                    v /= 10ULL;
                }
                while (rpos > 0u) {
                    kib_buf[kpos++] = rev[--rpos];
                }
            }
            kib_buf[kpos] = '\0';
            printf("[mem]   Entry %u: 0x%llx - 0x%llx (%s KiB) [%s]\n",
                   i, (unsigned long long)base, (unsigned long long)(base + len),
                   kib_buf, memory_map_e820_type_name(type));

            if (type == E820_TYPE_USABLE) {
                total_usable_ram += len;

                /* Dynamic split: reserve below pool_floor for kernel/process/kmalloc primary arena. */
                if (base >= pool_floor && base < max_ptr_addr) {
                    uint64_t usable_len = len;
                    if (usable_len > max_ptr_addr - base) {
                        usable_len = max_ptr_addr - base;
                    }
                    memory_map_add_region(base, usable_len, 0u, true);
                } else if (base < pool_floor && len > pool_floor - base) {
                    ipo_paddr_t start = pool_floor;
                    uint64_t usable_len = (base + len) - pool_floor;
                    if (usable_len > max_ptr_addr - start) {
                        usable_len = max_ptr_addr - start;
                    }
                    memory_map_add_region(start, usable_len, 0u, true);
                }
                if (sizeof(void *) < 8u) {
                    uint64_t end = (len > UINT64_MAX - base) ? UINT64_MAX : (base + len);
                    if (end > 0x100000000ULL) {
                        memory_highmem_add_span(base, end);
                    }
                }
            }
        }
    } else {
        printf("[mem] Fallback memory detection: %llu bytes\n", (unsigned long long)fallback_ram);
        total_usable_ram = fallback_ram;

        if (total_usable_ram > pool_floor) {
            uint64_t clamped = (total_usable_ram > max_ptr_addr) ? max_ptr_addr : total_usable_ram;
            uint64_t sz = clamped - pool_floor;
            memory_map_add_region(pool_floor, sz, 0u, true);
        }
    }

    char *total_mib_str = format_size_mib_exact_dynamic(total_usable_ram);
    printf("[mem] Total Usable RAM: %s (%llu bytes) across %u usable allocatable regions\n",
           total_mib_str ? total_mib_str : "0 MiB",
           (unsigned long long)total_usable_ram,
           region_count);
    if (total_mib_str) kfree(total_mib_str);
    serial_printf("[mem] Dynamic split: kmalloc=0x%llx (+0x%llx B), page_pool=0x%llx+\n",
                  (unsigned long long)s_kmalloc_base,
                  (unsigned long long)s_kmalloc_cap,
                  (unsigned long long)s_pool_floor);
    for (uint32_t r = 0u; r < region_count; r++) {
        char *pool_sz_str = format_size_mib_exact_dynamic((uint64_t)regions[r].size);
        char *pool_used_str = format_size_mib_exact_dynamic((uint64_t)regions[r].used);
        serial_printf("[mem]   Pool %u: 0x%llx - 0x%llx (%s, used/reserved: %s)\n",
                      r,
                      (unsigned long long)regions[r].base,
                      (unsigned long long)(regions[r].base + regions[r].size),
                      pool_sz_str ? pool_sz_str : "0 MiB",
                      pool_used_str ? pool_used_str : "0 MiB");
        if (pool_sz_str) kfree(pool_sz_str);
        if (pool_used_str) kfree(pool_used_str);
    }
    if (s_hm_total_bytes > 0ULL) {
        char *hm_str = format_size_mib_exact_dynamic(s_hm_total_bytes);
        serial_printf("[mem]   Highmem (>4 GiB via kmap): %s across %u region(s)\n",
                      hm_str ? hm_str : "0 MiB", s_hm_span_count);
        if (hm_str) kfree(hm_str);
    }
}

uint32_t memory_map_get_region_count(void) {
    return region_count;
}

const memory_region_t *memory_map_get_region(uint32_t index) {
    if (index >= region_count) return NULL;
    return &regions[index];
}

uint64_t memory_map_get_total_ram(void) {
    if (total_usable_ram == 0u) {
        memory_map_init();
    }
    return total_usable_ram;
}

void *memory_map_alloc(ipo_size_t size, ipo_size_t alignment) {
    if (size == 0u) return NULL;
    if (alignment == 0u) alignment = 16u;

    ipo_reg_t irq_flags = spin_lock_irqsave(&s_memory_map_lock);
    if (region_count == 0u) {
        spin_unlock_irqrestore(&s_memory_map_lock, irq_flags);
        memory_map_init();
        irq_flags = spin_lock_irqsave(&s_memory_map_lock);
    }

    const ipo_paddr_t max_ptr_addr = memory_pointer_ceiling();

    for (uint32_t i = 0u; i < region_count; i++) {
        if (!regions[i].is_usable) continue;

        ipo_paddr_t reg_base = regions[i].base;
        ipo_uoff_t reg_size = regions[i].size;
        ipo_paddr_t current_addr = reg_base + regions[i].used;
        ipo_paddr_t rem = current_addr % (ipo_paddr_t)alignment;
        ipo_paddr_t aligned_addr = rem ? current_addr + ((ipo_paddr_t)alignment - rem) : current_addr;
        if (aligned_addr < current_addr || aligned_addr >= max_ptr_addr) {
            continue;
        }

        ipo_uoff_t offset = aligned_addr - reg_base;
        if ((ipo_uoff_t)size <= reg_size && offset <= reg_size - (ipo_uoff_t)size) {
            if (max_ptr_addr != UINT64_MAX && aligned_addr + (ipo_uoff_t)size > max_ptr_addr) {
                continue;
            }
            regions[i].used = offset + (ipo_uoff_t)size;
            spin_unlock_irqrestore(&s_memory_map_lock, irq_flags);
            return (void *)(uintptr_t)aligned_addr;
        }
    }

    spin_unlock_irqrestore(&s_memory_map_lock, irq_flags);
    return NULL;
}

typedef struct {
    ipo_paddr_t base;
    ipo_paddr_t end;
} low_alloc_range_t;

static low_alloc_range_t *s_low_allocs = NULL;
static uint32_t s_low_alloc_count = 0u;
static uint32_t s_low_alloc_cap = 0u;

/* Allocate physically contiguous RAM strictly below max_addr (e.g. 16 MiB for ISA DMA)
 * without crossing a power-of-2 boundary (e.g. 128 KiB), avoiding kernel image and BSP stack. */
void *memory_map_alloc_low(ipo_size_t size, ipo_size_t alignment, ipo_paddr_t max_addr, ipo_size_t boundary) {
    if (size == 0u || max_addr == 0u) return NULL;
    if (alignment == 0u) alignment = MEMORY_PAGE_SIZE;

    ipo_reg_t irq_flags = spin_lock_irqsave(&s_memory_map_lock);
    if (s_raw_e820_count == 0u) {
        spin_unlock_irqrestore(&s_memory_map_lock, irq_flags);
        return NULL;
    }

    ipo_paddr_t kernel_end = ((ipo_paddr_t)(uintptr_t)_kernel_bss_end + MEMORY_PAGE_SIZE - 1u) & ~(ipo_paddr_t)(MEMORY_PAGE_SIZE - 1u);
    if (kernel_end < 0x00200000ULL) kernel_end = 0x00200000ULL;
    const ipo_paddr_t bsp_stk_lo = 0x004FC000ULL;
    const ipo_paddr_t bsp_stk_hi = 0x00500000ULL;
    /* Keep ISA DMA strictly below process/kmalloc heap arenas */
    ipo_paddr_t dma_cap = MEMORY_PROC_HEAP_START;
    if (s_kmalloc_base > 0u && s_kmalloc_base < dma_cap) dma_cap = s_kmalloc_base;
    if (max_addr > dma_cap) max_addr = dma_cap;
    const ipo_paddr_t ptr_ceil = memory_pointer_ceiling();
    if (max_addr > ptr_ceil) max_addr = ptr_ceil;

    for (;;) {
        for (uint32_t i = 0u; i < s_raw_e820_count; i++) {
            if (s_raw_e820_entries[i].type != E820_TYPE_USABLE) continue;
            ipo_paddr_t r_base = s_raw_e820_entries[i].base;
            ipo_paddr_t r_end  = r_base + s_raw_e820_entries[i].length;
            if (r_end < r_base) r_end = ptr_ceil;
            if (r_base < kernel_end) r_base = kernel_end;
            if (r_end > max_addr) r_end = max_addr;
            if (r_end <= r_base || r_end - r_base < (ipo_paddr_t)size) continue;

            ipo_paddr_t cand = r_base;
            while (cand < r_end && (ipo_paddr_t)size <= r_end - cand) {
                ipo_paddr_t rem = cand % (ipo_paddr_t)alignment;
                if (rem != 0u) {
                    ipo_paddr_t step = (ipo_paddr_t)alignment - rem;
                    if (step > r_end - cand) break;
                    cand += step;
                    continue;
                }
                if (boundary > 0u) {
                    ipo_paddr_t b_start = cand / (ipo_paddr_t)boundary;
                    ipo_paddr_t b_end = (cand + (ipo_paddr_t)size - 1u) / (ipo_paddr_t)boundary;
                    if (b_start != b_end) {
                        ipo_paddr_t next_b = (b_start + 1u) * (ipo_paddr_t)boundary;
                        if (next_b <= cand || next_b >= r_end) break;
                        cand = next_b;
                        continue;
                    }
                }
                ipo_paddr_t cand_end = cand + (ipo_paddr_t)size;
                if (cand < bsp_stk_hi && cand_end > bsp_stk_lo) {
                    cand = bsp_stk_hi;
                    continue;
                }
                bool overlap = false;
                for (uint32_t j = 0u; j < s_low_alloc_count; j++) {
                    if (cand < s_low_allocs[j].end && cand_end > s_low_allocs[j].base) {
                        cand = s_low_allocs[j].end;
                        overlap = true;
                        break;
                    }
                }
                if (overlap) continue;

                /* Grow tracking array outside s_memory_map_lock to avoid lock-order inversion with kmalloc */
                if (s_low_alloc_count >= s_low_alloc_cap) {
                    uint32_t want_cap = (s_low_alloc_cap == 0u) ? 8u : (s_low_alloc_cap * 2u);
                    if (want_cap > s_low_alloc_cap && want_cap <= (UINT32_MAX / sizeof(low_alloc_range_t))) {
                        spin_unlock_irqrestore(&s_memory_map_lock, irq_flags);
                        low_alloc_range_t *new_arr = (low_alloc_range_t *)kmalloc((size_t)want_cap * sizeof(low_alloc_range_t));
                        irq_flags = spin_lock_irqsave(&s_memory_map_lock);
                        if (new_arr) {
                            if (want_cap > s_low_alloc_cap) {
                                if (s_low_allocs && s_low_alloc_count > 0u) {
                                    memcpy(new_arr, s_low_allocs, (size_t)s_low_alloc_count * sizeof(low_alloc_range_t));
                                }
                                low_alloc_range_t *old_arr = s_low_allocs;
                                s_low_allocs = new_arr;
                                s_low_alloc_cap = want_cap;
                                if (old_arr) {
                                    spin_unlock_irqrestore(&s_memory_map_lock, irq_flags);
                                    kfree(old_arr);
                                    irq_flags = spin_lock_irqsave(&s_memory_map_lock);
                                }
                            } else {
                                spin_unlock_irqrestore(&s_memory_map_lock, irq_flags);
                                kfree(new_arr);
                                irq_flags = spin_lock_irqsave(&s_memory_map_lock);
                            }
                            /* Re-scan because s_low_allocs may have changed while unlocked */
                            goto rescan_low;
                        }
                    }
                }
                if (s_low_alloc_count >= s_low_alloc_cap) {
                    spin_unlock_irqrestore(&s_memory_map_lock, irq_flags);
                    return NULL;
                }
                s_low_allocs[s_low_alloc_count].base = cand;
                s_low_allocs[s_low_alloc_count].end  = cand_end;
                s_low_alloc_count++;
                spin_unlock_irqrestore(&s_memory_map_lock, irq_flags);
                return (void *)(uintptr_t)cand;
            }
        }
        break;
    rescan_low:
        continue;
    }

    spin_unlock_irqrestore(&s_memory_map_lock, irq_flags);
    return NULL;
}

/* Allocate physically contiguous pages tracked in s_frame_bitmap so memory_page_free() reclaims them. */
void *memory_pages_alloc_contiguous(ipo_size_t size, ipo_size_t alignment) {
    if (size == 0u || size > SIZE_MAX - (MEMORY_PAGE_SIZE - 1u)) return NULL;
    ipo_size_t aligned_size = (size + MEMORY_PAGE_SIZE - 1u) & ~(ipo_size_t)(MEMORY_PAGE_SIZE - 1u);
    if (alignment < MEMORY_PAGE_SIZE) alignment = MEMORY_PAGE_SIZE;

    void *ptr = memory_map_alloc(aligned_size, alignment);
    if (!ptr) return NULL;

    ipo_reg_t irq_flags = spin_lock_irqsave(&s_frame_lock);
    ipo_paddr_t base = (ipo_paddr_t)(uintptr_t)ptr;
    ipo_size_t pages = aligned_size / MEMORY_PAGE_SIZE;
    for (ipo_size_t p = 0u; p < pages; p++) {
        uint64_t fidx = (uint64_t)(base + p * MEMORY_PAGE_SIZE) / MEMORY_PAGE_SIZE;
        (void)memory_frame_set_allocated(fidx, true);
    }
    spin_unlock_irqrestore(&s_frame_lock, irq_flags);
    return ptr;
}

void *memory_page_alloc(void) {
    ipo_reg_t irq_flags = spin_lock_irqsave(&s_frame_lock);
    bool from_freelist = false;
    void *page;
    if (s_free_frames) {
        reusable_frame_t *frame = s_free_frames;
        bool mapped = false;
        reusable_frame_t *frame_va = (reusable_frame_t *)address_space_kmap_acquire(
            (ipo_paddr_t)(uintptr_t)frame, 0u, &mapped);
        s_free_frames = frame_va->next;
        address_space_kmap_release(0u, mapped);
        page = frame;
        from_freelist = true;
    } else {
        page = memory_map_alloc(MEMORY_PAGE_SIZE, MEMORY_PAGE_SIZE);
    }

    if (!page) {
        spin_unlock_irqrestore(&s_frame_lock, irq_flags);
        return NULL;
    }

    uint64_t frame_index = (uint64_t)(uintptr_t)page / MEMORY_PAGE_SIZE;
    if (memory_frame_is_allocated(frame_index)) {
        serial_printf("[mem] page allocator returned an already allocated frame at 0x%llx\n",
                      (unsigned long long)(uintptr_t)page);
        spin_unlock_irqrestore(&s_frame_lock, irq_flags);
        return NULL;
    }
    if (!memory_frame_set_allocated(frame_index, true)) {
        if (from_freelist) {
            reusable_frame_t *rf = (reusable_frame_t *)page;
            bool m_rf = false;
            reusable_frame_t *rf_va = (reusable_frame_t *)address_space_kmap_acquire(
                (ipo_paddr_t)(uintptr_t)rf, 0u, &m_rf);
            rf_va->next = s_free_frames;
            address_space_kmap_release(0u, m_rf);
            s_free_frames = rf;
        }
        spin_unlock_irqrestore(&s_frame_lock, irq_flags);
        return NULL;
    }
    bool mapped = false;
    void *page_va = address_space_kmap_acquire((ipo_paddr_t)(uintptr_t)page, 0u, &mapped);
    if (mapped) {
        memset(page_va, 0, MEMORY_PAGE_SIZE);
        address_space_kmap_release(0u, true);
        spin_unlock_irqrestore(&s_frame_lock, irq_flags);
    } else {
        spin_unlock_irqrestore(&s_frame_lock, irq_flags);
        memset(page, 0, MEMORY_PAGE_SIZE);
    }
    return page;
}

bool memory_page_free(void *page) {
    ipo_vaddr_t address = (ipo_vaddr_t)page;
    if (!page || (address & (MEMORY_PAGE_SIZE - 1u)) != 0u ||
        !memory_map_is_valid_ram((ipo_paddr_t)address, MEMORY_PAGE_SIZE)) {
        return false;
    }

    uint64_t frame_index = (uint64_t)address / MEMORY_PAGE_SIZE;
    ipo_reg_t irq_flags = spin_lock_irqsave(&s_frame_lock);
    if (!memory_frame_is_allocated(frame_index)) {
        spin_unlock_irqrestore(&s_frame_lock, irq_flags);
        return false;
    }

    reusable_frame_t *frame = (reusable_frame_t *)page;
    bool mapped = false;
    reusable_frame_t *frame_va = (reusable_frame_t *)address_space_kmap_acquire(
        (ipo_paddr_t)(uintptr_t)frame, 0u, &mapped);
    frame_va->next = s_free_frames;
    address_space_kmap_release(0u, mapped);
    s_free_frames = frame;
    memory_frame_set_allocated(frame_index, false);
    spin_unlock_irqrestore(&s_frame_lock, irq_flags);
    return true;
}

uint64_t memory_highmem_get_total_bytes(void) {
    return s_hm_total_bytes;
}

uint64_t memory_highmem_get_free_bytes(void) {
    return s_hm_free_bytes;
}

uint64_t memory_highmem_alloc_page(void) {
    if (arch_mmu_get_paging_levels() < 4u || s_hm_span_count == 0u) return 0ULL;
    ipo_reg_t flags = spin_lock_irqsave(&s_frame_lock);
    uint64_t paddr = 0ULL;
    if (s_hm_free_count > 0u) {
        paddr = s_hm_free[--s_hm_free_count];
    } else {
        for (uint32_t i = 0u; i < s_hm_span_count; i++) {
            if (s_hm_spans[i].cursor + MEMORY_PAGE_SIZE <= s_hm_spans[i].end) {
                paddr = s_hm_spans[i].cursor;
                s_hm_spans[i].cursor += MEMORY_PAGE_SIZE;
                break;
            }
        }
    }
    if (paddr == 0ULL) {
        spin_unlock_irqrestore(&s_frame_lock, flags);
        return 0ULL;
    }
    if (s_hm_free_bytes >= MEMORY_PAGE_SIZE) s_hm_free_bytes -= MEMORY_PAGE_SIZE;
    bool mapped = false;
    void *va = address_space_kmap_acquire((ipo_paddr_t)paddr, 0u, &mapped);
    if (!mapped) {
        /* kmap unavailable — return page unused rather than dereferencing >4 GiB directly */
        if (s_hm_free_count < s_hm_free_cap) s_hm_free[s_hm_free_count++] = paddr;
        else {
            for (uint32_t i = 0u; i < s_hm_span_count; i++) {
                if (s_hm_spans[i].cursor == paddr + MEMORY_PAGE_SIZE) {
                    s_hm_spans[i].cursor = paddr;
                    break;
                }
            }
        }
        s_hm_free_bytes += MEMORY_PAGE_SIZE;
        spin_unlock_irqrestore(&s_frame_lock, flags);
        return 0ULL;
    }
    memset(va, 0, MEMORY_PAGE_SIZE);
    address_space_kmap_release(0u, true);
    spin_unlock_irqrestore(&s_frame_lock, flags);
    return paddr;
}

bool memory_highmem_free_page(uint64_t paddr) {
    if (paddr < 0x100000000ULL || (paddr & (MEMORY_PAGE_SIZE - 1u)) != 0ULL) return false;
    bool valid = false;
    for (uint32_t i = 0u; i < s_hm_span_count; i++) {
        if (paddr >= s_hm_spans[i].base && paddr + MEMORY_PAGE_SIZE <= s_hm_spans[i].end) {
            valid = true;
            break;
        }
    }
    if (!valid) return false;

    ipo_reg_t flags = spin_lock_irqsave(&s_frame_lock);
    for (size_t i = 0u; i < s_hm_free_count; i++) {
        if (s_hm_free[i] == paddr) {
            spin_unlock_irqrestore(&s_frame_lock, flags);
            return false;
        }
    }
    if (s_hm_free_count >= s_hm_free_cap) {
        size_t nc = s_hm_free_cap ? (s_hm_free_cap * 2u) : 64u;
        spin_unlock_irqrestore(&s_frame_lock, flags);
        uint64_t *nb = (uint64_t *)kmalloc(nc * sizeof(uint64_t));
        if (!nb) return false;
        flags = spin_lock_irqsave(&s_frame_lock);
        if (nc > s_hm_free_cap) {
            if (s_hm_free && s_hm_free_count > 0u) {
                memcpy(nb, s_hm_free, s_hm_free_count * sizeof(uint64_t));
            }
            uint64_t *old = s_hm_free;
            s_hm_free = nb;
            s_hm_free_cap = nc;
            if (old) {
                spin_unlock_irqrestore(&s_frame_lock, flags);
                kfree(old);
                flags = spin_lock_irqsave(&s_frame_lock);
            }
        } else {
            spin_unlock_irqrestore(&s_frame_lock, flags);
            kfree(nb);
            flags = spin_lock_irqsave(&s_frame_lock);
        }
    }
    if (s_hm_free_count < s_hm_free_cap) {
        s_hm_free[s_hm_free_count++] = paddr;
        s_hm_free_bytes += MEMORY_PAGE_SIZE;
    }
    spin_unlock_irqrestore(&s_frame_lock, flags);
    return true;
}

bool memory_map_is_valid_ram(ipo_paddr_t addr, ipo_size_t len) {
    if (len == 0u) return true;
    if (region_count == 0u) memory_map_init();

    const ipo_paddr_t max_ptr_addr = memory_pointer_ceiling();
    ipo_paddr_t req_end = 0u;
    if (!ipo_paddr_add_ok(addr, (ipo_uoff_t)len, &req_end)) {
        return false;
    }
    if (max_ptr_addr != UINT64_MAX && req_end > max_ptr_addr) {
        return false;
    }

    for (uint32_t i = 0u; i < region_count; i++) {
        ipo_paddr_t reg_start = regions[i].base;
        ipo_paddr_t reg_end = regions[i].base + regions[i].size;
        if (addr >= reg_start && req_end <= reg_end) {
            return true;
        }
    }

    memory_map_ensure_layout();
    if (addr >= 0x10000ull && req_end <= s_pool_floor) {
        if (req_end > 0x000A0000ull && addr < 0x00100000ull) {
            return false;
        }
        if (s_raw_e820_count == 0u) {
            return true;
        }
        for (uint32_t i = 0u; i < s_raw_e820_count; i++) {
            if (s_raw_e820_entries[i].type != E820_TYPE_USABLE ||
                s_raw_e820_entries[i].length == 0u) {
                continue;
            }
            uint64_t e_start = s_raw_e820_entries[i].base;
            uint64_t e_end = (s_raw_e820_entries[i].length > UINT64_MAX - e_start)
                                 ? UINT64_MAX
                                 : e_start + s_raw_e820_entries[i].length;
            if (addr >= e_start && req_end <= e_end) {
                return true;
            }
        }
    }

    return false;
}
