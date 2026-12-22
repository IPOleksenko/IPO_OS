#include <memory/address_space.h>
#include <memory/memory_map.h>
#include <memory/kmalloc.h>
#include <arch/cpu_regs.h>
#include <arch/context.h>
#include <kernel/smp.h>
#include <syscall.h>
#include <driver/pci.h>
#include <stdio.h>
#include <string.h>

#define PAGE_SIZE         4096ULL
#define PAGE_MASK_32      0xFFFFF000u
#define PAGE_MASK_64      0x000FFFFFFFFFF000ULL
#define IA32_EFER_MSR     0xC0000080u
#define IA32_EFER_LMA     (1ULL << 10)
#define X86_CR4_PSE       (1ULL << 4)
#define X86_CR4_PAE       (1ULL << 5)
#define X86_CR4_LA57      (1ULL << 12)

#define PDE_PRESENT       0x001u
#define PDE_WRITABLE      0x002u
#define PDE_USER          0x004u
#define PDE_PAGE_SIZE     0x080u
#define PDE_ADDRESS       0xFFFFF000u
#define PDE_LARGE_BASE    0xFFC00000u
#define PTE_PRESENT       0x001u
#define PTE_WRITABLE      0x002u
#define PTE_USER          0x004u
#define PTE_PWT           0x008u
#define PTE_PCD           0x010u
#define PTE_ACCESSED      0x020u
#define PTE_DIRTY         0x040u
#define PTE_PAT           0x080u
#define PTE_GLOBAL        0x100u
#define PDE_LARGE_PAT     0x1000u

#define ADDRESS_SPACE_KMAP_BASE         0xC0000000ULL
#define ADDRESS_SPACE_KMAP_SLOTS_PER_CPU 4u
#define ADDRESS_SPACE_TRAMP_BASE        0xC0400000ULL
#define ADDRESS_SPACE_TRAMP_AUDIO_TOP   0xC4000000ULL
#define ADDRESS_SPACE_TRAMP_BATCH_BASE  0xC4000000ULL
#define ADDRESS_SPACE_TRAMP_BATCH_TOP   0xC8000000ULL
#define ADDRESS_SPACE_TRAMP_COPY_BASE   0xC8000000ULL
#define ADDRESS_SPACE_TRAMP_COPY_TOP    0xD0000000ULL
#define ADDRESS_SPACE_TRAMP_SLOTS_32    ((ADDRESS_SPACE_TRAMP_COPY_TOP - ADDRESS_SPACE_TRAMP_BASE) >> 22)
#define ADDRESS_SPACE_TRAMP_SLOTS_64    ((ADDRESS_SPACE_TRAMP_COPY_TOP - ADDRESS_SPACE_TRAMP_BASE) >> 21)

struct address_space {
    ipo_paddr_t root_paddr;
    uint8_t     paging_levels; /* 2 = 32-bit PDE/PTE, 4 = 4-level PML4, 5 = 5-level LA57 */
    void      **owned_pages;
    ipo_count_t owned_count;
    ipo_count_t owned_cap;
    struct address_space *next;
    volatile uint32_t active_refs;
    volatile bool destroying;
};

typedef struct reusable_page {
    struct reusable_page *next;
} reusable_page_t;

static spinlock_t s_address_space_lock = {0};
static volatile int32_t s_as_lock_owner = -1;
static reusable_page_t *s_reusable_pages = NULL;
static ipo_paddr_t s_kernel_root_paddr = 0u;
static uint8_t s_kernel_paging_levels = 0u;
static address_space_t *s_space_list = NULL;
static void **s_tramp_shared_tables = NULL;
static uint32_t s_tramp_shared_cap = 0u;
static ipo_vaddr_t s_tramp_audio_bottom = (ipo_vaddr_t)ADDRESS_SPACE_TRAMP_AUDIO_TOP;
static ipo_vaddr_t s_tramp_batch_bottom = (ipo_vaddr_t)ADDRESS_SPACE_TRAMP_BATCH_TOP;
static ipo_vaddr_t s_tramp_batch_cur_top = (ipo_vaddr_t)ADDRESS_SPACE_TRAMP_BATCH_TOP;
static uint32_t s_tramp_batch_depth = 0u;
static ipo_vaddr_t s_tramp_copy_bottom = (ipo_vaddr_t)ADDRESS_SPACE_TRAMP_COPY_TOP;
static ipo_paddr_t s_tramp_bound_root = 0u;
static bool s_tramp_initialized = false;
static void **s_kmap_pts = NULL;
static size_t s_kmap_pt_count = 0u;
static size_t s_kmap_pt_cap = 0u;
static volatile bool s_kmap_ready = false;

static inline bool kmap_needed_for(ipo_paddr_t paddr) {
    if (!s_kmap_ready) return false;
    if (paddr >= 0x100000000ULL) return true;
    if (paddr < 0x00100000ULL) return false;
    return (arch_mmu_get_root() & PAGE_MASK_64) != (s_kernel_root_paddr & PAGE_MASK_64);
}

static void *kmap_set_slot(ipo_paddr_t paddr, uint32_t slot) {
    uint32_t cpu = smp_get_current_cpu_id();
    uint32_t entries_per_pt = (s_kernel_paging_levels == 2u) ? 1024u : 512u;
    uint32_t idx = cpu * ADDRESS_SPACE_KMAP_SLOTS_PER_CPU + (slot & 3u);
    uint32_t pt_idx = idx / entries_per_pt;
    uint32_t ent_idx = idx % entries_per_pt;
    if (pt_idx >= s_kmap_pt_count || !s_kmap_pts || !s_kmap_pts[pt_idx]) {
        return (void *)(uintptr_t)paddr;
    }
    ipo_vaddr_t va = (ipo_vaddr_t)(ADDRESS_SPACE_KMAP_BASE + ((ipo_vaddr_t)idx << 12));
    if (s_kernel_paging_levels == 2u) {
        volatile uint32_t *pt32 = (volatile uint32_t *)s_kmap_pts[pt_idx];
        pt32[ent_idx] = ((uint32_t)paddr & PAGE_MASK_32) | PTE_PRESENT | PTE_WRITABLE;
    } else {
        volatile uint64_t *pt64 = (volatile uint64_t *)s_kmap_pts[pt_idx];
        pt64[ent_idx] = ((uint64_t)paddr & PAGE_MASK_64) | PTE_PRESENT | PTE_WRITABLE;
    }
    arch_mmu_flush_page(va);
    return (void *)(uintptr_t)(va + (ipo_vaddr_t)(paddr & 0xFFFull));
}

void *address_space_kmap_acquire(ipo_paddr_t paddr, uint32_t slot, bool *out_used_kmap) {
    bool need = kmap_needed_for(paddr);
    if (out_used_kmap) *out_used_kmap = need;
    return need ? kmap_set_slot(paddr, slot) : (void *)(uintptr_t)paddr;
}

void address_space_kmap_release(uint32_t slot, bool used_kmap) {
    if (!used_kmap) return;
    uint32_t cpu = smp_get_current_cpu_id();
    uint32_t entries_per_pt = (s_kernel_paging_levels == 2u) ? 1024u : 512u;
    uint32_t idx = cpu * ADDRESS_SPACE_KMAP_SLOTS_PER_CPU + (slot & 3u);
    uint32_t pt_idx = idx / entries_per_pt;
    uint32_t ent_idx = idx % entries_per_pt;
    if (pt_idx >= s_kmap_pt_count || !s_kmap_pts || !s_kmap_pts[pt_idx]) return;
    ipo_vaddr_t va = (ipo_vaddr_t)(ADDRESS_SPACE_KMAP_BASE + ((ipo_vaddr_t)idx << 12));
    if (s_kernel_paging_levels == 2u) {
        volatile uint32_t *pt32 = (volatile uint32_t *)s_kmap_pts[pt_idx];
        pt32[ent_idx] = 0u;
    } else {
        volatile uint64_t *pt64 = (volatile uint64_t *)s_kmap_pts[pt_idx];
        pt64[ent_idx] = 0ULL;
    }
    arch_mmu_flush_page(va);
}

static ipo_reg_t address_space_lock(void) {
    ipo_reg_t flags = spin_lock_irqsave(&s_address_space_lock);
    __atomic_store_n(&s_as_lock_owner, (int32_t)smp_get_current_cpu_id(), __ATOMIC_RELEASE);
    return flags;
}

static void address_space_unlock(ipo_reg_t flags) {
    __atomic_store_n(&s_as_lock_owner, -1, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&s_address_space_lock, flags);
}

void address_space_force_unlock(void) {
    int32_t self = (int32_t)smp_get_current_cpu_id();
    if (__atomic_load_n(&s_as_lock_owner, __ATOMIC_ACQUIRE) == self) {
        __atomic_store_n(&s_as_lock_owner, -1, __ATOMIC_RELEASE);
        spin_unlock(&s_address_space_lock);
    }
}

static uint8_t detect_hw_paging_levels(void) {
    return (uint8_t)arch_mmu_get_paging_levels();
}

static ipo_paddr_t active_cr3_paddr(uint8_t levels) {
    (void)levels;
    return arch_mmu_get_root();
}

static void flush_active_address_space_local(const address_space_t *space) {
    if (!space || space->root_paddr == 0u) return;
    if (arch_mmu_get_root() == (space->root_paddr & PAGE_MASK_64)) {
        arch_mmu_flush_all();
    }
}

ipo_paddr_t address_space_get_root_paddr(const address_space_t *space) {
    if (!space) return 0u;
    return space->root_paddr & PAGE_MASK_64;
}

static void flush_active_address_space_page_local(const address_space_t *space, ipo_vaddr_t vaddr) {
    if (!space || space->root_paddr == 0u) return;
    if (arch_mmu_get_root() == (space->root_paddr & PAGE_MASK_64)) {
        arch_mmu_flush_page(vaddr);
    }
}

static void *allocate_page(void) {
    reusable_page_t *page = s_reusable_pages;
    if (page) {
        bool mapped = false;
        reusable_page_t *page_va = (reusable_page_t *)address_space_kmap_acquire(
            (ipo_paddr_t)(uintptr_t)page, 1u, &mapped);
        s_reusable_pages = page_va->next;
        memset(page_va, 0, PAGE_SIZE);
        address_space_kmap_release(1u, mapped);
        return (void *)page;
    }
    void *raw = memory_map_alloc((size_t)PAGE_SIZE, (size_t)PAGE_SIZE);
    if (raw) {
        bool mapped = false;
        void *raw_va = address_space_kmap_acquire((ipo_paddr_t)(uintptr_t)raw, 1u, &mapped);
        memset(raw_va, 0, PAGE_SIZE);
        address_space_kmap_release(1u, mapped);
    }
    return raw;
}

static void release_page(void *address) {
    if (!address) return;
    reusable_page_t *page = (reusable_page_t *)address;
    bool mapped = false;
    reusable_page_t *page_va = (reusable_page_t *)address_space_kmap_acquire(
        (ipo_paddr_t)(uintptr_t)page, 1u, &mapped);
    page_va->next = s_reusable_pages;
    address_space_kmap_release(1u, mapped);
    s_reusable_pages = page;
}

static bool space_own_page(address_space_t *space, void *page) {
    if (!space || !page) return false;
    for (ipo_count_t i = 0u; i < space->owned_count; i++) {
        if (space->owned_pages[i] == page) {
            return true;
        }
    }
    if (space->owned_count >= space->owned_cap) {
        ipo_count_t new_cap = space->owned_cap ? (space->owned_cap * 2u) : 16u;
        if (new_cap <= space->owned_cap || new_cap > (IPO_SIZE_MAX / sizeof(void *))) {
            return false;
        }
        void **grown = (void **)krealloc(space->owned_pages, (size_t)new_cap * sizeof(void *));
        if (!grown) {
            return false;
        }
        space->owned_pages = grown;
        space->owned_cap = new_cap;
    }
    space->owned_pages[space->owned_count++] = page;
    return true;
}

static bool space_owns_paddr(const address_space_t *space, ipo_paddr_t paddr) {
    if (!space || paddr == 0u) return false;
    void *ptr = (void *)(uintptr_t)paddr;
    for (ipo_count_t i = 0u; i < space->owned_count; i++) {
        if (space->owned_pages[i] == ptr) {
            return true;
        }
    }
    return false;
}

/* 2-level 32-bit paging helpers */

static uint32_t large_page_to_pte_flags32(uint32_t pde) {
    uint32_t flags = pde & (PTE_PRESENT | PTE_WRITABLE | PTE_USER |
                            PTE_PWT | PTE_PCD | PTE_ACCESSED |
                            PTE_DIRTY | PTE_GLOBAL);
    if (pde & PDE_LARGE_PAT) flags |= PTE_PAT;
    return flags;
}

static ipo_paddr_t make_private_pt_2level(address_space_t *space, uint32_t dir_idx) {
    bool mpd = false;
    uint32_t *pd = (uint32_t *)address_space_kmap_acquire(space->root_paddr, 2u, &mpd);
    uint32_t pde = pd[dir_idx];

    if ((pde & PDE_PRESENT) && !(pde & PDE_PAGE_SIZE) &&
        space_owns_paddr(space, (ipo_paddr_t)(pde & PDE_ADDRESS))) {
        address_space_kmap_release(2u, mpd);
        return (ipo_paddr_t)(pde & PDE_ADDRESS);
    }

    ipo_paddr_t table_paddr = (ipo_paddr_t)(uintptr_t)allocate_page();
    if (!table_paddr) {
        address_space_kmap_release(2u, mpd);
        return 0u;
    }
    if (!space_own_page(space, (void *)(uintptr_t)table_paddr)) {
        release_page((void *)(uintptr_t)table_paddr);
        address_space_kmap_release(2u, mpd);
        return 0u;
    }

    if (pde & PDE_PRESENT) {
        bool mt = false;
        uint32_t *table = (uint32_t *)address_space_kmap_acquire(table_paddr, 1u, &mt);
        if (pde & PDE_PAGE_SIZE) {
            uint32_t phys_base = pde & PDE_LARGE_BASE;
            uint32_t flags = large_page_to_pte_flags32(pde);
            for (uint32_t i = 0u; i < 1024u; i++) {
                table[i] = (phys_base + i * (uint32_t)PAGE_SIZE) | flags;
            }
        } else {
            bool ms = false;
            const uint32_t *shared = (const uint32_t *)address_space_kmap_acquire(
                (ipo_paddr_t)(pde & PDE_ADDRESS), 3u, &ms);
            memcpy(table, shared, (size_t)PAGE_SIZE);
            address_space_kmap_release(3u, ms);
        }
        address_space_kmap_release(1u, mt);
    }

    pd[dir_idx] = ((uint32_t)table_paddr & PDE_ADDRESS) |
                  PDE_PRESENT | PDE_WRITABLE |
                  ((pde & PDE_USER) ? PDE_USER : 0u);
    address_space_kmap_release(2u, mpd);
    return table_paddr;
}

/* 4-level / 5-level long-mode paging helpers */

static uint64_t large_page_to_pte_flags64(uint64_t pde) {
    uint64_t flags = pde & (uint64_t)(PTE_PRESENT | PTE_WRITABLE | PTE_USER |
                                      PTE_PWT | PTE_PCD | PTE_ACCESSED |
                                      PTE_DIRTY | PTE_GLOBAL);
    if (pde & PDE_LARGE_PAT) flags |= PTE_PAT;
    return flags;
}

static ipo_paddr_t ia32e_ensure_private_child(address_space_t *space, ipo_paddr_t parent_paddr,
                                              ipo_count_t idx, uint8_t child_level,
                                              bool create_if_missing, bool propagate_user) {
    bool mp = false;
    uint64_t *parent_tbl = (uint64_t *)address_space_kmap_acquire(parent_paddr, 2u, &mp);
    uint64_t entry = parent_tbl[idx];

    if (!(entry & PTE_PRESENT)) {
        if (!create_if_missing) {
            address_space_kmap_release(2u, mp);
            return 0u;
        }
        ipo_paddr_t tbl_paddr = (ipo_paddr_t)(uintptr_t)allocate_page();
        if (!tbl_paddr) {
            address_space_kmap_release(2u, mp);
            return 0u;
        }
        if (!space_own_page(space, (void *)(uintptr_t)tbl_paddr)) {
            release_page((void *)(uintptr_t)tbl_paddr);
            address_space_kmap_release(2u, mp);
            return 0u;
        }
        parent_tbl[idx] = ((uint64_t)tbl_paddr & PAGE_MASK_64) |
                          PDE_PRESENT | PDE_WRITABLE |
                          (propagate_user ? PDE_USER : 0ULL);
        address_space_kmap_release(2u, mp);
        return tbl_paddr;
    }

    /* Split 1 GiB or 2 MiB large mapping into child table */
    if (entry & PDE_PAGE_SIZE) {
        ipo_paddr_t tbl_paddr = (ipo_paddr_t)(uintptr_t)allocate_page();
        if (!tbl_paddr) {
            address_space_kmap_release(2u, mp);
            return 0u;
        }
        if (!space_own_page(space, (void *)(uintptr_t)tbl_paddr)) {
            release_page((void *)(uintptr_t)tbl_paddr);
            address_space_kmap_release(2u, mp);
            return 0u;
        }
        bool mt = false;
        uint64_t *tbl = (uint64_t *)address_space_kmap_acquire(tbl_paddr, 1u, &mt);
        if (child_level == 1u) {
            uint64_t phys_base = entry & 0x000FFFFFC0000000ULL;
            uint64_t flags = entry & ~(0x000FFFFFC0000000ULL);
            for (uint64_t i = 0u; i < 512u; i++) {
                tbl[i] = (phys_base + i * 0x200000ULL) | flags | PDE_PAGE_SIZE;
            }
        } else {
            uint64_t phys_base = entry & 0x000FFFFFFFE00000ULL;
            uint64_t flags = large_page_to_pte_flags64(entry);
            for (uint64_t i = 0u; i < 512u; i++) {
                tbl[i] = (phys_base + i * PAGE_SIZE) | flags;
            }
        }
        address_space_kmap_release(1u, mt);
        parent_tbl[idx] = ((uint64_t)tbl_paddr & PAGE_MASK_64) |
                          PDE_PRESENT | PDE_WRITABLE |
                          ((entry & PDE_USER) ? PDE_USER : 0ULL) |
                          (propagate_user ? PDE_USER : 0ULL);
        address_space_kmap_release(2u, mp);
        return tbl_paddr;
    }

    ipo_paddr_t child_paddr = (ipo_paddr_t)(entry & PAGE_MASK_64);
    if (space_owns_paddr(space, child_paddr)) {
        if (propagate_user && !(entry & PDE_USER)) {
            parent_tbl[idx] = entry | PDE_USER;
        }
        address_space_kmap_release(2u, mp);
        return child_paddr;
    }

    /* Clone shared kernel sub-table into this address space on write */
    ipo_paddr_t clone_paddr = (ipo_paddr_t)(uintptr_t)allocate_page();
    if (!clone_paddr) {
        address_space_kmap_release(2u, mp);
        return 0u;
    }
    if (!space_own_page(space, (void *)(uintptr_t)clone_paddr)) {
        release_page((void *)(uintptr_t)clone_paddr);
        address_space_kmap_release(2u, mp);
        return 0u;
    }
    bool mc = false, mch = false;
    uint64_t *clone_va = (uint64_t *)address_space_kmap_acquire(clone_paddr, 1u, &mc);
    const uint64_t *child_va = (const uint64_t *)address_space_kmap_acquire(child_paddr, 3u, &mch);
    memcpy(clone_va, child_va, (size_t)PAGE_SIZE);
    address_space_kmap_release(3u, mch);
    address_space_kmap_release(1u, mc);
    parent_tbl[idx] = ((uint64_t)clone_paddr & PAGE_MASK_64) |
                      PDE_PRESENT | PDE_WRITABLE |
                      ((entry & PDE_USER) ? PDE_USER : 0ULL) |
                      (propagate_user ? PDE_USER : 0ULL);
    address_space_kmap_release(2u, mp);
    return clone_paddr;
}

static ipo_paddr_t ia32e_walk_to_level(address_space_t *space, ipo_vaddr_t vaddr,
                                       uint8_t target_level, bool create_if_missing,
                                       bool propagate_user) {
    if (!space || space->root_paddr == 0u || space->paging_levels < 4u) return 0u;
    ipo_paddr_t tbl_paddr = space->root_paddr & PAGE_MASK_64;
    uint8_t lvl = (uint8_t)(space->paging_levels - 1u);
    while (lvl > target_level) {
        unsigned shift = 12u + 9u * (unsigned)lvl;
        ipo_count_t idx = (ipo_count_t)(((uint64_t)vaddr >> shift) & 0x1FFULL);
        tbl_paddr = ia32e_ensure_private_child(space, tbl_paddr, idx, (uint8_t)(lvl - 1u),
                                               create_if_missing, propagate_user);
        if (!tbl_paddr) return 0u;
        lvl--;
    }
    return tbl_paddr;
}

static ipo_paddr_t ia32e_read_pd_for_kernel_vaddr(ipo_paddr_t root_paddr, uint8_t levels,
                                                  ipo_vaddr_t vaddr) {
    if (root_paddr == 0u || levels < 4u) return 0u;
    ipo_paddr_t tbl_paddr = root_paddr & PAGE_MASK_64;
    uint8_t lvl = (uint8_t)(levels - 1u);
    while (lvl > 1u) {
        unsigned shift = 12u + 9u * (unsigned)lvl;
        ipo_count_t idx = (ipo_count_t)(((uint64_t)vaddr >> shift) & 0x1FFULL);
        bool mt = false;
        const uint64_t *tbl = (const uint64_t *)address_space_kmap_acquire(tbl_paddr, 2u, &mt);
        uint64_t entry = tbl[idx];
        address_space_kmap_release(2u, mt);
        if (!(entry & PTE_PRESENT) || (entry & PDE_PAGE_SIZE)) {
            return 0u;
        }
        tbl_paddr = (ipo_paddr_t)(entry & PAGE_MASK_64);
        lvl--;
    }
    return tbl_paddr;
}

/* Shared kernel trampoline window [0xC0400000, 0xD0000000) */

static bool kernel_split_trampoline_pd_locked(void) {
    if (s_kernel_paging_levels < 4u || s_kernel_root_paddr == 0u) {
        return true;
    }

    ipo_paddr_t tbl_paddr = s_kernel_root_paddr & PAGE_MASK_64;
    uint8_t lvl = (uint8_t)(s_kernel_paging_levels - 1u);
    ipo_vaddr_t tramp_base = (ipo_vaddr_t)ADDRESS_SPACE_KMAP_BASE;

    while (lvl > 1u) {
        unsigned shift = 12u + 9u * (unsigned)lvl;
        ipo_count_t idx = (ipo_count_t)(((uint64_t)tramp_base >> shift) & 0x1FFULL);
        bool mt = false;
        uint64_t *tbl = (uint64_t *)address_space_kmap_acquire(tbl_paddr, 2u, &mt);
        uint64_t entry = tbl[idx];
        if (!(entry & PTE_PRESENT)) {
            ipo_paddr_t child_paddr = (ipo_paddr_t)(uintptr_t)allocate_page();
            if (!child_paddr) {
                address_space_kmap_release(2u, mt);
                return false;
            }
            tbl[idx] = ((uint64_t)child_paddr & PAGE_MASK_64) | PDE_PRESENT | PDE_WRITABLE;
            address_space_kmap_release(2u, mt);
            tbl_paddr = child_paddr;
        } else if (entry & PDE_PAGE_SIZE) {
            ipo_paddr_t child_paddr = (ipo_paddr_t)(uintptr_t)allocate_page();
            if (!child_paddr) {
                address_space_kmap_release(2u, mt);
                return false;
            }
            bool mc = false;
            uint64_t *child = (uint64_t *)address_space_kmap_acquire(child_paddr, 1u, &mc);
            uint64_t phys_base = entry & 0x000FFFFFC0000000ULL;
            uint64_t flags = entry & ~(0x000FFFFFC0000000ULL);
            for (uint64_t i = 0u; i < 512u; i++) {
                child[i] = (phys_base + i * 0x200000ULL) | flags | PDE_PAGE_SIZE;
            }
            address_space_kmap_release(1u, mc);
            tbl[idx] = ((uint64_t)child_paddr & PAGE_MASK_64) | PDE_PRESENT | PDE_WRITABLE;
            address_space_kmap_release(2u, mt);
            tbl_paddr = child_paddr;
        } else {
            address_space_kmap_release(2u, mt);
            tbl_paddr = (ipo_paddr_t)(entry & PAGE_MASK_64);
        }
        lvl--;
    }
    return true;
}

static void tramp_sync_slot_locked(ipo_vaddr_t vaddr, ipo_paddr_t pt_paddr, bool present) {
    if (s_kernel_paging_levels == 2u) {
        uint32_t dir_idx = (uint32_t)(vaddr >> 22);
        uint32_t pde_val = present ? (((uint32_t)pt_paddr & PDE_ADDRESS) | PDE_PRESENT | PDE_WRITABLE) : 0u;
        if (s_kernel_root_paddr) {
            bool mk = false;
            uint32_t *kpd = (uint32_t *)address_space_kmap_acquire(s_kernel_root_paddr, 2u, &mk);
            kpd[dir_idx] = pde_val;
            address_space_kmap_release(2u, mk);
        }
        for (address_space_t *s = s_space_list; s; s = s->next) {
            if (s->root_paddr) {
                bool ms = false;
                uint32_t *spd = (uint32_t *)address_space_kmap_acquire(s->root_paddr, 2u, &ms);
                spd[dir_idx] = pde_val;
                address_space_kmap_release(2u, ms);
            }
        }
        return;
    }

    uint32_t pd_idx = (uint32_t)(((uint64_t)vaddr >> 21) & 0x1FFULL);
    uint64_t pde_val = present ? ((pt_paddr & PAGE_MASK_64) | PDE_PRESENT | PDE_WRITABLE) : 0ULL;
    ipo_paddr_t k_pd_paddr = ia32e_read_pd_for_kernel_vaddr(s_kernel_root_paddr, s_kernel_paging_levels, vaddr);
    if (k_pd_paddr) {
        bool mk = false;
        uint64_t *k_pd = (uint64_t *)address_space_kmap_acquire(k_pd_paddr, 2u, &mk);
        k_pd[pd_idx] = pde_val;
        address_space_kmap_release(2u, mk);
    }
    for (address_space_t *s = s_space_list; s; s = s->next) {
        ipo_paddr_t s_pd_paddr = ia32e_read_pd_for_kernel_vaddr(s->root_paddr, s->paging_levels, vaddr);
        if (s_pd_paddr && s_pd_paddr != k_pd_paddr) {
            bool ms = false;
            uint64_t *s_pd = (uint64_t *)address_space_kmap_acquire(s_pd_paddr, 2u, &ms);
            s_pd[pd_idx] = pde_val;
            address_space_kmap_release(2u, ms);
        }
    }
}

static bool tramp_map_page_locked(ipo_vaddr_t page_vaddr) {
    if (page_vaddr < ADDRESS_SPACE_TRAMP_BASE || page_vaddr >= ADDRESS_SPACE_TRAMP_COPY_TOP) {
        return false;
    }

    if (s_kernel_paging_levels == 2u) {
        uint32_t slot = (uint32_t)((page_vaddr - ADDRESS_SPACE_TRAMP_BASE) >> 22);
        if (!s_tramp_shared_tables || slot >= s_tramp_shared_cap) return false;
        uint32_t table_idx = (uint32_t)((page_vaddr >> 12) & 0x3FFu);
        ipo_paddr_t tbl_paddr = (ipo_paddr_t)(uintptr_t)s_tramp_shared_tables[slot];
        if (!tbl_paddr) {
            tbl_paddr = (ipo_paddr_t)(uintptr_t)allocate_page();
            if (!tbl_paddr) return false;
            s_tramp_shared_tables[slot] = (void *)(uintptr_t)tbl_paddr;
            tramp_sync_slot_locked(page_vaddr, tbl_paddr, true);
        }
        bool mt = false;
        uint32_t *table = (uint32_t *)address_space_kmap_acquire(tbl_paddr, 1u, &mt);
        if (table[table_idx] & PTE_PRESENT) {
            address_space_kmap_release(1u, mt);
            bool mpd = false;
            uint32_t *cur_pd = (uint32_t *)address_space_kmap_acquire(active_cr3_paddr(2u), 2u, &mpd);
            cur_pd[page_vaddr >> 22] = ((uint32_t)tbl_paddr & PDE_ADDRESS) | PDE_PRESENT | PDE_WRITABLE;
            address_space_kmap_release(2u, mpd);
            arch_mmu_flush_page(page_vaddr);
            return true;
        }
        void *frame = memory_page_alloc();
        if (!frame) {
            address_space_kmap_release(1u, mt);
            return false;
        }
        table[table_idx] = ((uint32_t)(uintptr_t)frame & PAGE_MASK_32) | PTE_PRESENT | PTE_WRITABLE;
        address_space_kmap_release(1u, mt);
        arch_mmu_flush_page(page_vaddr);
        return true;
    }

    uint32_t slot = (uint32_t)((page_vaddr - ADDRESS_SPACE_TRAMP_BASE) >> 21);
    if (!s_tramp_shared_tables || slot >= s_tramp_shared_cap) return false;
    uint32_t table_idx = (uint32_t)((page_vaddr >> 12) & 0x1FFu);
    ipo_paddr_t tbl_paddr = (ipo_paddr_t)(uintptr_t)s_tramp_shared_tables[slot];
    if (!tbl_paddr) {
        tbl_paddr = (ipo_paddr_t)(uintptr_t)allocate_page();
        if (!tbl_paddr) return false;
        s_tramp_shared_tables[slot] = (void *)(uintptr_t)tbl_paddr;
        tramp_sync_slot_locked(page_vaddr, tbl_paddr, true);
    }
    bool mt = false;
    uint64_t *table = (uint64_t *)address_space_kmap_acquire(tbl_paddr, 1u, &mt);
    if (table[table_idx] & PTE_PRESENT) {
        address_space_kmap_release(1u, mt);
        ipo_paddr_t cur_pd_paddr = ia32e_read_pd_for_kernel_vaddr(
            active_cr3_paddr(s_kernel_paging_levels), s_kernel_paging_levels, page_vaddr);
        if (cur_pd_paddr) {
            bool mpd = false;
            uint64_t *cur_pd = (uint64_t *)address_space_kmap_acquire(cur_pd_paddr, 2u, &mpd);
            uint32_t pd_idx = (uint32_t)(((uint64_t)page_vaddr >> 21) & 0x1FFULL);
            cur_pd[pd_idx] = ((uint64_t)tbl_paddr & PAGE_MASK_64) | PDE_PRESENT | PDE_WRITABLE;
            address_space_kmap_release(2u, mpd);
        }
        arch_mmu_flush_page(page_vaddr);
        return true;
    }
    void *frame = memory_page_alloc();
    if (!frame) {
        address_space_kmap_release(1u, mt);
        return false;
    }
    table[table_idx] = ((uint64_t)(uintptr_t)frame & PAGE_MASK_64) | PTE_PRESENT | PTE_WRITABLE;
    address_space_kmap_release(1u, mt);
    arch_mmu_flush_page(page_vaddr);
    return true;
}

static bool kmap_ensure_pts_locked(uint32_t cpu_count) {
    if (cpu_count == 0u) cpu_count = 1u;
    uint32_t entries_per_pt = (s_kernel_paging_levels == 2u) ? 1024u : 512u;
    uint64_t span = (s_kernel_paging_levels == 2u) ? 0x400000ULL : 0x200000ULL;
    size_t max_window_pts = (size_t)((ADDRESS_SPACE_TRAMP_BASE - ADDRESS_SPACE_KMAP_BASE) / span);
    size_t need_pts = ((size_t)cpu_count * ADDRESS_SPACE_KMAP_SLOTS_PER_CPU + entries_per_pt - 1u) / entries_per_pt;
    if (need_pts == 0u) need_pts = 1u;
    if (need_pts > max_window_pts) need_pts = max_window_pts;
    if (need_pts <= s_kmap_pt_count) return true;

    if (need_pts > s_kmap_pt_cap) {
        size_t ncap = (s_kmap_pt_cap == 0u) ? 2u : s_kmap_pt_cap;
        while (ncap < need_pts) ncap *= 2u;
        void **narr = (void **)krealloc(s_kmap_pts, ncap * sizeof(void *));
        if (!narr) return false;
        s_kmap_pts = narr;
        s_kmap_pt_cap = ncap;
    }

    while (s_kmap_pt_count < need_pts) {
        uintptr_t raw = (uintptr_t)kmalloc((size_t)PAGE_SIZE * 2u);
        if (!raw) return false;
        void *aligned = (void *)(uintptr_t)((raw + (uintptr_t)PAGE_SIZE - 1u) & ~((uintptr_t)PAGE_SIZE - 1u));
        memset(aligned, 0, PAGE_SIZE);
        s_kmap_pts[s_kmap_pt_count] = aligned;
        tramp_sync_slot_locked((ipo_vaddr_t)(ADDRESS_SPACE_KMAP_BASE + (uint64_t)s_kmap_pt_count * span),
                               (ipo_paddr_t)(uintptr_t)aligned,
                               true);
        s_kmap_pt_count++;
    }
    return true;
}

void address_space_kmap_ensure_cpus(uint32_t cpu_count) {
    ipo_reg_t irq_flags = address_space_lock();
    if (s_tramp_initialized) {
        kmap_ensure_pts_locked(cpu_count);
    }
    address_space_unlock(irq_flags);
}

static void tramp_init_locked(void) {
    uint8_t levels = detect_hw_paging_levels();
    if (levels == 0u) return;

    if (s_tramp_initialized && s_tramp_bound_root == s_kernel_root_paddr) {
        if (levels < 4u || !s_kmap_pts || s_kmap_pt_count == 0u || !s_kmap_pts[0]) {
            return;
        }
        bool saved_kmap = s_kmap_ready;
        s_kmap_ready = false;
        ipo_paddr_t k_pd_paddr = ia32e_read_pd_for_kernel_vaddr(
            s_kernel_root_paddr, levels, (ipo_vaddr_t)ADDRESS_SPACE_KMAP_BASE);
        bool kmap_intact = false;
        if (k_pd_paddr) {
            uint64_t pde0 = ((const volatile uint64_t *)(uintptr_t)k_pd_paddr)[0];
            kmap_intact = ((pde0 & PTE_PRESENT) != 0ULL) &&
                          ((pde0 & PDE_PAGE_SIZE) == 0ULL) &&
                          ((pde0 & PAGE_MASK_64) == (ipo_paddr_t)(uintptr_t)s_kmap_pts[0]);
        }
        s_kmap_ready = saved_kmap;
        if (kmap_intact) {
            return;
        }
    }

    s_kmap_ready = false;
    s_kernel_paging_levels = levels;
    if (s_kernel_root_paddr == 0u) {
        s_kernel_root_paddr = active_cr3_paddr(levels);
    }

    uint32_t need_slots = (levels >= 4u)
                        ? (uint32_t)ADDRESS_SPACE_TRAMP_SLOTS_64
                        : (uint32_t)ADDRESS_SPACE_TRAMP_SLOTS_32;
    if (need_slots > s_tramp_shared_cap || !s_tramp_shared_tables) {
        void **grown = (void **)krealloc(s_tramp_shared_tables, (size_t)need_slots * sizeof(void *));
        if (!grown) return;
        for (uint32_t i = s_tramp_shared_cap; i < need_slots; i++) {
            grown[i] = NULL;
        }
        s_tramp_shared_tables = grown;
        s_tramp_shared_cap = need_slots;
    }

    if (levels >= 4u) {
        if (!kernel_split_trampoline_pd_locked()) {
            return;
        }
        for (uint32_t i = 0u; i < need_slots; i++) {
            ipo_paddr_t tbl = s_tramp_initialized
                            ? (ipo_paddr_t)(uintptr_t)s_tramp_shared_tables[i]
                            : 0u;
            if (!s_tramp_initialized) {
                s_tramp_shared_tables[i] = NULL;
            }
            tramp_sync_slot_locked((ipo_vaddr_t)(ADDRESS_SPACE_TRAMP_BASE + ((uint64_t)i << 21)),
                                   tbl, tbl != 0u);
        }
    } else {
        for (uint32_t i = 0u; i < need_slots; i++) {
            ipo_paddr_t tbl = s_tramp_initialized
                            ? (ipo_paddr_t)(uintptr_t)s_tramp_shared_tables[i]
                            : 0u;
            if (!s_tramp_initialized) {
                s_tramp_shared_tables[i] = NULL;
            }
            tramp_sync_slot_locked((ipo_vaddr_t)(ADDRESS_SPACE_TRAMP_BASE + ((uint64_t)i << 22)),
                                   tbl, tbl != 0u);
        }
    }

    uint64_t kmap_span = (levels == 2u) ? 0x400000ULL : 0x200000ULL;
    for (size_t i = 0u; i < s_kmap_pt_count; i++) {
        if (s_kmap_pts && s_kmap_pts[i]) {
            tramp_sync_slot_locked((ipo_vaddr_t)(ADDRESS_SPACE_KMAP_BASE + (uint64_t)i * kmap_span),
                                   (ipo_paddr_t)(uintptr_t)s_kmap_pts[i],
                                   true);
        }
    }

    if (!kmap_ensure_pts_locked(smp_get_cpu_count())) {
        return;
    }
    s_kmap_ready = true;

    s_tramp_audio_bottom = (ipo_vaddr_t)(ADDRESS_SPACE_TRAMP_AUDIO_TOP - PAGE_SIZE);
    tramp_map_page_locked(s_tramp_audio_bottom);

    s_tramp_batch_bottom = (ipo_vaddr_t)(ADDRESS_SPACE_TRAMP_BATCH_TOP - PAGE_SIZE);
    s_tramp_batch_cur_top = (ipo_vaddr_t)ADDRESS_SPACE_TRAMP_BATCH_TOP;
    s_tramp_batch_depth = 0u;
    tramp_map_page_locked(s_tramp_batch_bottom);

    s_tramp_copy_bottom = (ipo_vaddr_t)(ADDRESS_SPACE_TRAMP_COPY_TOP - PAGE_SIZE);
    tramp_map_page_locked(s_tramp_copy_bottom);

    s_tramp_bound_root = s_kernel_root_paddr;
    s_tramp_initialized = true;
    arch_mmu_flush_all();
}

void address_space_trampoline_init(void) {
    ipo_reg_t irq_flags = address_space_lock();
    tramp_init_locked();
    address_space_unlock(irq_flags);
}

#define ADDRESS_SPACE_TRAMP_SLOT_SIZE 0x10000ULL

static uint8_t *s_tramp_batch_used = NULL;
static size_t s_tramp_batch_used_cap = 0u;

void *address_space_get_audio_tramp_stack_top(void) {
    ipo_reg_t irq_flags = address_space_lock();
    tramp_init_locked();
    uint32_t cpu = smp_get_current_cpu_id();
    uint64_t span = ADDRESS_SPACE_TRAMP_AUDIO_TOP - ADDRESS_SPACE_TRAMP_BASE;
    if ((uint64_t)(cpu + 1u) * ADDRESS_SPACE_TRAMP_SLOT_SIZE > span) {
        address_space_unlock(irq_flags);
        return NULL;
    }
    ipo_vaddr_t top = (ipo_vaddr_t)(ADDRESS_SPACE_TRAMP_AUDIO_TOP - (uint64_t)cpu * ADDRESS_SPACE_TRAMP_SLOT_SIZE);
    bool ok = tramp_map_page_locked(top - (ipo_vaddr_t)PAGE_SIZE);
    address_space_unlock(irq_flags);
    return ok ? (void *)(uintptr_t)top : NULL;
}

void *address_space_get_copy_tramp_stack_top(void) {
    ipo_reg_t irq_flags = address_space_lock();
    tramp_init_locked();
    uint32_t cpu = smp_get_current_cpu_id();
    uint64_t span = ADDRESS_SPACE_TRAMP_COPY_TOP - ADDRESS_SPACE_TRAMP_COPY_BASE;
    if ((uint64_t)(cpu + 1u) * ADDRESS_SPACE_TRAMP_SLOT_SIZE > span) {
        address_space_unlock(irq_flags);
        return NULL;
    }
    ipo_vaddr_t top = (ipo_vaddr_t)(ADDRESS_SPACE_TRAMP_COPY_TOP - (uint64_t)cpu * ADDRESS_SPACE_TRAMP_SLOT_SIZE);
    bool ok = tramp_map_page_locked(top - (ipo_vaddr_t)PAGE_SIZE);
    address_space_unlock(irq_flags);
    return ok ? (void *)(uintptr_t)top : NULL;
}

void *address_space_alloc_batch_tramp_stack_top(ipo_vaddr_t *out_saved_top) {
    ipo_reg_t irq_flags = address_space_lock();
    tramp_init_locked();
    uint32_t max_slots = (uint32_t)((ADDRESS_SPACE_TRAMP_BATCH_TOP - ADDRESS_SPACE_TRAMP_BATCH_BASE) /
                                    ADDRESS_SPACE_TRAMP_SLOT_SIZE);
    uint32_t chosen = max_slots;
    for (uint32_t i = 0u; i < s_tramp_batch_used_cap && i < max_slots; i++) {
        if (!s_tramp_batch_used[i]) { chosen = i; break; }
    }
    if (chosen == max_slots) {
        if (s_tramp_batch_used_cap >= max_slots) {
            address_space_unlock(irq_flags);
            return NULL;
        }
        uint32_t want = (uint32_t)(s_tramp_batch_used_cap + 1u);
        if (!kgrow_array((void **)&s_tramp_batch_used, &s_tramp_batch_used_cap,
                         want, sizeof(uint8_t), 8u)) {
            address_space_unlock(irq_flags);
            return NULL;
        }
        chosen = want - 1u;
    }
    ipo_vaddr_t top = (ipo_vaddr_t)(ADDRESS_SPACE_TRAMP_BATCH_TOP - (uint64_t)chosen * ADDRESS_SPACE_TRAMP_SLOT_SIZE);
    if (!tramp_map_page_locked(top - (ipo_vaddr_t)PAGE_SIZE)) {
        address_space_unlock(irq_flags);
        return NULL;
    }
    s_tramp_batch_used[chosen] = 1u;
    if (out_saved_top) *out_saved_top = top;
    address_space_unlock(irq_flags);
    return (void *)(uintptr_t)top;
}

void address_space_free_batch_tramp_stack_top(ipo_vaddr_t saved_top) {
    if (saved_top == 0u || saved_top > ADDRESS_SPACE_TRAMP_BATCH_TOP ||
        saved_top <= ADDRESS_SPACE_TRAMP_BATCH_BASE) {
        return;
    }
    ipo_reg_t irq_flags = address_space_lock();
    uint64_t diff = (uint64_t)(ADDRESS_SPACE_TRAMP_BATCH_TOP - saved_top);
    if ((diff % ADDRESS_SPACE_TRAMP_SLOT_SIZE) == 0u) {
        uint32_t slot = (uint32_t)(diff / ADDRESS_SPACE_TRAMP_SLOT_SIZE);
        if (slot < s_tramp_batch_used_cap) {
            s_tramp_batch_used[slot] = 0u;
        }
    }
    address_space_unlock(irq_flags);
}

bool address_space_is_trampoline_addr(ipo_vaddr_t virtual_address) {
    return (virtual_address >= ADDRESS_SPACE_TRAMP_BASE &&
            virtual_address < ADDRESS_SPACE_TRAMP_COPY_TOP);
}

bool address_space_handle_trampoline_fault(ipo_vaddr_t fault_address,
                                            ipo_reg_t error_code,
                                            ipo_vaddr_t saved_sp) {
    if ((error_code & 1u) != 0u) return false;
    if (!address_space_is_trampoline_addr(fault_address)) return false;

    ipo_reg_t irq_flags = address_space_lock();
    if (!s_tramp_initialized) {
        address_space_unlock(irq_flags);
        return false;
    }

    ipo_vaddr_t reg_base;
    ipo_vaddr_t reg_top;
    ipo_vaddr_t *bottom_ptr;
    if (fault_address < ADDRESS_SPACE_TRAMP_AUDIO_TOP) {
        reg_base = (ipo_vaddr_t)ADDRESS_SPACE_TRAMP_BASE;
        reg_top = (ipo_vaddr_t)ADDRESS_SPACE_TRAMP_AUDIO_TOP;
        bottom_ptr = &s_tramp_audio_bottom;
    } else if (fault_address < ADDRESS_SPACE_TRAMP_BATCH_TOP) {
        reg_base = (ipo_vaddr_t)ADDRESS_SPACE_TRAMP_BATCH_BASE;
        reg_top = (ipo_vaddr_t)ADDRESS_SPACE_TRAMP_BATCH_TOP;
        bottom_ptr = &s_tramp_batch_bottom;
    } else {
        reg_base = (ipo_vaddr_t)ADDRESS_SPACE_TRAMP_COPY_BASE;
        reg_top = (ipo_vaddr_t)ADDRESS_SPACE_TRAMP_COPY_TOP;
        bottom_ptr = &s_tramp_copy_bottom;
    }

    ipo_vaddr_t fault_page = ipo_vaddr_align_down(fault_address, (ipo_size_t)PAGE_SIZE);
    ipo_vaddr_t esp_page = ipo_vaddr_align_down(saved_sp, (ipo_size_t)PAGE_SIZE);
    ipo_vaddr_t target_lowest = fault_page;
    if (saved_sp >= reg_base && saved_sp < reg_top && esp_page < target_lowest) {
        target_lowest = esp_page;
    }

    if (target_lowest < reg_base) {
        address_space_unlock(irq_flags);
        return false;
    }

    /* If already mapped in shared table (stale TLB/PDE on active CPU or non-CPU0 slot), sync and resume */
    (void)bottom_ptr;
    if (s_tramp_shared_tables) {
        if (s_kernel_paging_levels == 2u) {
            uint32_t slot = (uint32_t)((fault_page - ADDRESS_SPACE_TRAMP_BASE) >> 22);
            ipo_paddr_t tbl_paddr = (slot < s_tramp_shared_cap)
                                    ? (ipo_paddr_t)(uintptr_t)s_tramp_shared_tables[slot]
                                    : 0u;
            if (tbl_paddr) {
                bool mt = false;
                const uint32_t *tbl = (const uint32_t *)address_space_kmap_acquire(tbl_paddr, 1u, &mt);
                bool present = (tbl[(fault_page >> 12) & 0x3FFu] & PTE_PRESENT) != 0u;
                address_space_kmap_release(1u, mt);
                if (present) {
                    bool mpd = false;
                    uint32_t *cur_pd = (uint32_t *)address_space_kmap_acquire(
                        active_cr3_paddr(2u), 2u, &mpd);
                    cur_pd[fault_page >> 22] = ((uint32_t)tbl_paddr & PDE_ADDRESS) | PDE_PRESENT | PDE_WRITABLE;
                    address_space_kmap_release(2u, mpd);
                    arch_mmu_flush_page(fault_address);
                    address_space_unlock(irq_flags);
                    return true;
                }
            }
        } else {
            uint32_t slot = (uint32_t)((fault_page - ADDRESS_SPACE_TRAMP_BASE) >> 21);
            ipo_paddr_t tbl_paddr = (slot < s_tramp_shared_cap)
                                    ? (ipo_paddr_t)(uintptr_t)s_tramp_shared_tables[slot]
                                    : 0u;
            if (tbl_paddr) {
                bool mt = false;
                const uint64_t *tbl = (const uint64_t *)address_space_kmap_acquire(tbl_paddr, 1u, &mt);
                bool present = (tbl[(fault_page >> 12) & 0x1FFu] & PTE_PRESENT) != 0ULL;
                address_space_kmap_release(1u, mt);
                if (present) {
                    ipo_paddr_t cur_pd_paddr = ia32e_read_pd_for_kernel_vaddr(
                        active_cr3_paddr(s_kernel_paging_levels), s_kernel_paging_levels, fault_page);
                    if (cur_pd_paddr) {
                        bool mpd = false;
                        uint64_t *cur_pd = (uint64_t *)address_space_kmap_acquire(cur_pd_paddr, 2u, &mpd);
                        uint32_t pd_idx = (uint32_t)(((uint64_t)fault_page >> 21) & 0x1FFULL);
                        cur_pd[pd_idx] = ((uint64_t)tbl_paddr & PAGE_MASK_64) | PDE_PRESENT | PDE_WRITABLE;
                        address_space_kmap_release(2u, mpd);
                        arch_mmu_flush_page(fault_address);
                        address_space_unlock(irq_flags);
                        return true;
                    }
                }
            }
        }
    }

    /* Map the faulted page (bounded to its own 64 KiB slot) instead of looping blindly down */
    ipo_vaddr_t slot_base = ipo_vaddr_align_down(fault_page, (ipo_size_t)ADDRESS_SPACE_TRAMP_SLOT_SIZE);
    if (slot_base < reg_base) slot_base = reg_base;
    if (target_lowest < slot_base) target_lowest = slot_base;
    for (ipo_vaddr_t page = fault_page; ; page -= (ipo_vaddr_t)PAGE_SIZE) {
        if (!tramp_map_page_locked(page)) {
            address_space_unlock(irq_flags);
            return false;
        }
        if (page == target_lowest) {
            break;
        }
    }

    address_space_unlock(irq_flags);
    return true;
}

address_space_t *address_space_create(void) {
    uint8_t levels = detect_hw_paging_levels();
    if (levels == 0u) return NULL;

    ipo_reg_t irq_flags = address_space_lock();
    if (s_kernel_root_paddr == 0u) {
        s_kernel_root_paddr = active_cr3_paddr(levels);
        s_kernel_paging_levels = levels;
    }
    tramp_init_locked();

    address_space_t *space = (address_space_t *)kmalloc(sizeof(*space));
    if (!space) {
        address_space_unlock(irq_flags);
        return NULL;
    }
    memset(space, 0, sizeof(*space));
    space->paging_levels = levels;

    void *root = allocate_page();
    if (!root) {
        kfree(space);
        address_space_unlock(irq_flags);
        return NULL;
    }
    bool mr = false, mk = false;
    void *root_va = address_space_kmap_acquire((ipo_paddr_t)(uintptr_t)root, 1u, &mr);
    const void *kroot_va = address_space_kmap_acquire(s_kernel_root_paddr, 3u, &mk);
    memcpy(root_va, kroot_va, (size_t)PAGE_SIZE);
    address_space_kmap_release(3u, mk);
    address_space_kmap_release(1u, mr);
    space->root_paddr = (ipo_paddr_t)(uintptr_t)root;

    space->next = s_space_list;
    s_space_list = space;
    address_space_unlock(irq_flags);
    return space;
}

bool address_space_destroy(address_space_t *space) {
    if (!space || space->root_paddr == 0u) return false;

    ipo_reg_t irq_flags = address_space_lock();
    if (space->destroying || __atomic_load_n(&space->active_refs, __ATOMIC_ACQUIRE) > 0u) {
        address_space_unlock(irq_flags);
        return false;
    }
    ipo_paddr_t dead_root = space->root_paddr & PAGE_MASK_64;
    if (active_cr3_paddr(space->paging_levels) == dead_root) {
        address_space_unlock(irq_flags);
        return false;
    }
    space->destroying = true;
    address_space_unlock(irq_flags);

    if (smp_is_cr3_in_use_remote(dead_root)) {
        irq_flags = address_space_lock();
        space->destroying = false;
        address_space_unlock(irq_flags);
        return false;
    }

    irq_flags = address_space_lock();
    if (active_cr3_paddr(space->paging_levels) == dead_root ||
        __atomic_load_n(&space->active_refs, __ATOMIC_ACQUIRE) > 0u) {
        space->destroying = false;
        address_space_unlock(irq_flags);
        return false;
    }

    bool found = false;
    address_space_t **link = &s_space_list;
    while (*link) {
        if (*link == space) {
            *link = space->next;
            found = true;
            break;
        }
        link = &(*link)->next;
    }
    if (!found) {
        address_space_unlock(irq_flags);
        return false;
    }

    for (ipo_count_t i = 0u; i < space->owned_count; i++) {
        if (space->owned_pages[i]) {
            release_page(space->owned_pages[i]);
        }
    }
    release_page((void *)(uintptr_t)space->root_paddr);
    if (space->owned_pages) {
        kfree(space->owned_pages);
    }
    kfree(space);
    address_space_unlock(irq_flags);
    return true;
}

bool address_space_activate(address_space_t *space) {
    if (!space || space->root_paddr == 0u) return false;
    if (space->root_paddr & (PAGE_SIZE - 1u)) return false;

    ipo_reg_t irq_flags = address_space_lock();
    if (space->destroying) {
        address_space_unlock(irq_flags);
        return false;
    }
    if ((arch_mmu_get_root() & PAGE_MASK_64) != (space->root_paddr & PAGE_MASK_64)) {
        arch_mmu_set_root(space->root_paddr);
        syscall_update_exception_page_directory();
    }
    address_space_unlock(irq_flags);
    return true;
}

bool address_space_activate_kernel(void) {
    ipo_reg_t irq_flags = address_space_lock();
    if (s_kernel_root_paddr == 0u) {
        address_space_unlock(irq_flags);
        return false;
    }

    if ((arch_mmu_get_root() & PAGE_MASK_64) != (s_kernel_root_paddr & PAGE_MASK_64)) {
        arch_mmu_set_root(s_kernel_root_paddr);
        syscall_update_exception_page_directory();
    }
    address_space_unlock(irq_flags);
    return true;
}

void __attribute__((noinline, used)) _address_space_trampoline_inner(
    ipo_reg_t new_cr3, ipo_reg_t old_cr3, void (*fn)(void *), void *arg) {
    ipo_reg_t irq_flags = address_space_lock();
    arch_mmu_set_root((ipo_paddr_t)new_cr3);
    syscall_update_exception_page_directory();
    address_space_unlock(irq_flags);

    fn(arg);

    irq_flags = address_space_lock();
    arch_mmu_set_root((ipo_paddr_t)old_cr3);
    syscall_update_exception_page_directory();
    address_space_unlock(irq_flags);
}

void address_space_call_on_stack(address_space_t *target, void (*fn)(void *),
                                 void *ctx, void *kstack_top) {
    if (!fn) return;
    ipo_paddr_t cur_root = arch_mmu_get_root();
    ipo_paddr_t target_root = (target && target->root_paddr)
                                  ? target->root_paddr
                                  : s_kernel_root_paddr;

    if (target_root == 0u || cur_root == target_root) {
        fn(ctx);
        return;
    }

    bool pinned = false;
    if (target) {
        ipo_reg_t lflags = address_space_lock();
        if (target->destroying) {
            address_space_unlock(lflags);
            return;
        }
        __atomic_fetch_add(&target->active_refs, 1u, __ATOMIC_ACQ_REL);
        pinned = true;
        address_space_unlock(lflags);
    }

    ipo_vaddr_t cur_sp = arch_stack_get_sp();

    if (cur_sp < (ipo_vaddr_t)0x10000000u ||
        address_space_is_trampoline_addr(cur_sp) ||
        !kstack_top) {
        _address_space_trampoline_inner((ipo_reg_t)target_root, (ipo_reg_t)cur_root, fn, ctx);
        if (pinned) __atomic_fetch_sub(&target->active_refs, 1u, __ATOMIC_ACQ_REL);
        return;
    }

    ipo_vaddr_t aligned_top = ipo_vaddr_align_down((ipo_vaddr_t)(uintptr_t)kstack_top, 16u);
    arch_context_call_on_new_stack(target_root, cur_root,
                                   _address_space_trampoline_inner,
                                   fn, ctx, aligned_top);
    if (pinned) __atomic_fetch_sub(&target->active_refs, 1u, __ATOMIC_ACQ_REL);
}

void address_space_call_with_copy(address_space_t *target, void (*fn)(void *),
                                  void *ctx, size_t ctx_size) {
    if (!fn) return;
    ipo_paddr_t cur_root = arch_mmu_get_root();
    ipo_paddr_t target_root = (target && target->root_paddr)
                                  ? target->root_paddr
                                  : s_kernel_root_paddr;

    if (target_root == 0u || cur_root == target_root) {
        fn(ctx);
        return;
    }

    ipo_vaddr_t cur_sp = arch_stack_get_sp();

    if (cur_sp < (ipo_vaddr_t)0x10000000u || address_space_is_trampoline_addr(cur_sp)) {
        _address_space_trampoline_inner((ipo_reg_t)target_root, (ipo_reg_t)cur_root, fn, ctx);
        return;
    }

    void *kctx = ctx;
    if (ctx && ctx_size > 0u) {
        kctx = kmalloc(ctx_size);
        if (!kctx) {
            fn(ctx);
            return;
        }
        memcpy(kctx, ctx, ctx_size);
    }

    void *kstack_top = address_space_get_copy_tramp_stack_top();
    address_space_call_on_stack(target, fn, kctx, kstack_top);

    if (ctx && ctx_size > 0u) {
        memcpy(ctx, kctx, ctx_size);
        kfree(kctx);
    }
}

bool address_space_map_ex(address_space_t *space, ipo_vaddr_t virtual_address,
                          ipo_paddr_t physical_address, ipo_reg_t flags,
                          bool shootdown) {
    if (!space || space->root_paddr == 0u ||
        (virtual_address & (PAGE_SIZE - 1u)) ||
        (physical_address & (PAGE_SIZE - 1u))) {
        return false;
    }

    ipo_reg_t irq_flags = address_space_lock();
    bool prop_user = (flags & PTE_USER) != 0u;

    if (space->paging_levels == 2u) {
        uint32_t dir_idx = (uint32_t)(virtual_address >> 22);
        uint32_t tbl_idx = (uint32_t)((virtual_address >> 12) & 0x3FFu);
        ipo_paddr_t table_paddr = make_private_pt_2level(space, dir_idx);
        if (!table_paddr) {
            address_space_unlock(irq_flags);
            return false;
        }
        bool mt = false;
        uint32_t *table = (uint32_t *)address_space_kmap_acquire(table_paddr, 2u, &mt);
        uint32_t pte_flags = ((uint32_t)flags & 0x1FFu) | PTE_PRESENT;
        table[tbl_idx] = ((uint32_t)physical_address & PAGE_MASK_32) | pte_flags;
        address_space_kmap_release(2u, mt);
        if (prop_user) {
            bool mpd = false;
            uint32_t *pd = (uint32_t *)address_space_kmap_acquire(space->root_paddr, 2u, &mpd);
            pd[dir_idx] |= PDE_USER;
            address_space_kmap_release(2u, mpd);
        }
    } else {
        ipo_paddr_t pt_paddr = ia32e_walk_to_level(space, virtual_address, 0u, true, prop_user);
        if (!pt_paddr) {
            address_space_unlock(irq_flags);
            return false;
        }
        bool mpt = false;
        uint64_t *pt = (uint64_t *)address_space_kmap_acquire(pt_paddr, 2u, &mpt);
        uint32_t tbl_idx = (uint32_t)(((uint64_t)virtual_address >> 12) & 0x1FFULL);
        uint64_t pte_flags = ((uint64_t)flags & 0x1FFULL) | PTE_PRESENT;
        pt[tbl_idx] = ((uint64_t)physical_address & PAGE_MASK_64) | pte_flags;
        address_space_kmap_release(2u, mpt);
    }

    flush_active_address_space_page_local(space, virtual_address);
    ipo_paddr_t shoot_root = space->root_paddr & PAGE_MASK_64;
    address_space_unlock(irq_flags);
    if (shootdown) {
        smp_tlb_shootdown(shoot_root, virtual_address, false);
    }
    return true;
}

bool address_space_map(address_space_t *space, ipo_vaddr_t virtual_address,
                       ipo_paddr_t physical_address, ipo_reg_t flags) {
    return address_space_map_ex(space, virtual_address, physical_address, flags, true);
}

bool address_space_unmap_ex(address_space_t *space, ipo_vaddr_t virtual_address,
                            bool shootdown) {
    if (!space || space->root_paddr == 0u ||
        (virtual_address & (PAGE_SIZE - 1u))) {
        return false;
    }

    ipo_reg_t irq_flags = address_space_lock();
    if (space->paging_levels == 2u) {
        uint32_t dir_idx = (uint32_t)(virtual_address >> 22);
        uint32_t tbl_idx = (uint32_t)((virtual_address >> 12) & 0x3FFu);
        bool mpd = false;
        const uint32_t *pd = (const uint32_t *)address_space_kmap_acquire(space->root_paddr, 2u, &mpd);
        uint32_t pde = pd[dir_idx];
        address_space_kmap_release(2u, mpd);
        if (!(pde & PDE_PRESENT)) {
            address_space_unlock(irq_flags);
            return false;
        }
        ipo_paddr_t table_paddr = make_private_pt_2level(space, dir_idx);
        if (!table_paddr) {
            address_space_unlock(irq_flags);
            return false;
        }
        bool mt = false;
        uint32_t *table = (uint32_t *)address_space_kmap_acquire(table_paddr, 2u, &mt);
        if (!(table[tbl_idx] & PTE_PRESENT)) {
            address_space_kmap_release(2u, mt);
            address_space_unlock(irq_flags);
            return false;
        }
        table[tbl_idx] = 0u;
        address_space_kmap_release(2u, mt);
    } else {
        ipo_paddr_t pt_paddr = ia32e_walk_to_level(space, virtual_address, 0u, false, false);
        if (!pt_paddr) {
            address_space_unlock(irq_flags);
            return false;
        }
        bool mpt = false;
        uint64_t *pt = (uint64_t *)address_space_kmap_acquire(pt_paddr, 2u, &mpt);
        uint32_t tbl_idx = (uint32_t)(((uint64_t)virtual_address >> 12) & 0x1FFULL);
        if (!(pt[tbl_idx] & PTE_PRESENT)) {
            address_space_kmap_release(2u, mpt);
            address_space_unlock(irq_flags);
            return false;
        }
        pt[tbl_idx] = 0ULL;
        address_space_kmap_release(2u, mpt);
    }

    flush_active_address_space_page_local(space, virtual_address);
    ipo_paddr_t shoot_root = space->root_paddr & PAGE_MASK_64;
    address_space_unlock(irq_flags);
    if (shootdown) {
        smp_tlb_shootdown(shoot_root, virtual_address, false);
    }
    return true;
}

bool address_space_unmap(address_space_t *space, ipo_vaddr_t virtual_address) {
    return address_space_unmap_ex(space, virtual_address, true);
}

bool address_space_set_identity_range(address_space_t *space,
                                      ipo_vaddr_t virtual_address,
                                      ipo_size_t length, bool mapped) {
    ipo_vaddr_t end = 0u;
    if (!space || space->root_paddr == 0u ||
        (virtual_address & (PAGE_SIZE - 1u)) ||
        (length & (PAGE_SIZE - 1u)) ||
        length == 0u ||
        !ipo_vaddr_add_ok(virtual_address, length, &end)) {
        return false;
    }

    ipo_reg_t irq_flags = address_space_lock();

    if (space->paging_levels == 2u) {
        uint32_t first_dir = (uint32_t)(virtual_address >> 22);
        uint32_t last_dir = (uint32_t)((end - 1u) >> 22);
        uint32_t tramp_first = (uint32_t)(ADDRESS_SPACE_KMAP_BASE >> 22);
        uint32_t tramp_end = (uint32_t)(ADDRESS_SPACE_TRAMP_COPY_TOP >> 22);
        bool use_pse = arch_mmu_supports_pse();

        for (uint32_t dir_idx = first_dir; dir_idx <= last_dir; dir_idx++) {
            uint64_t chunk_start = (uint64_t)dir_idx << 22;
            uint64_t chunk_end = chunk_start + 0x400000ULL;
            bool fully_covered = (chunk_start >= virtual_address && chunk_end <= end);
            bool is_tramp = (dir_idx >= tramp_first && dir_idx < tramp_end);
            if (use_pse && dir_idx > 3u && fully_covered && !is_tramp) {
                continue;
            }
            if (!make_private_pt_2level(space, dir_idx)) {
                address_space_unlock(irq_flags);
                return false;
            }
        }

        for (uint32_t dir_idx = first_dir; dir_idx <= last_dir; dir_idx++) {
            uint64_t chunk_start = (uint64_t)dir_idx << 22;
            uint64_t chunk_end = chunk_start + 0x400000ULL;
            uint64_t eff_start = (chunk_start > virtual_address) ? chunk_start : virtual_address;
            uint64_t eff_end = (chunk_end < end) ? chunk_end : end;
            bool fully_covered = (eff_start == chunk_start && eff_end == chunk_end);
            bool is_tramp = (dir_idx >= tramp_first && dir_idx < tramp_end);

            bool mpd = false;
            uint32_t *pd = (uint32_t *)address_space_kmap_acquire(space->root_paddr, 2u, &mpd);
            if (use_pse && dir_idx > 3u && fully_covered && !is_tramp) {
                pd[dir_idx] = mapped ? ((dir_idx << 22) | (PDE_PRESENT | PDE_WRITABLE | PDE_PAGE_SIZE)) : 0u;
                address_space_kmap_release(2u, mpd);
            } else {
                ipo_paddr_t tbl_paddr = (ipo_paddr_t)(pd[dir_idx] & PDE_ADDRESS);
                address_space_kmap_release(2u, mpd);
                bool mt = false;
                uint32_t *table = (uint32_t *)address_space_kmap_acquire(tbl_paddr, 2u, &mt);
                for (uint64_t page = eff_start; page < eff_end; page += PAGE_SIZE) {
                    uint32_t tbl_idx = (uint32_t)((page >> 12) & 0x3FFu);
                    table[tbl_idx] = mapped ? ((uint32_t)page | (PTE_PRESENT | PTE_WRITABLE)) : 0u;
                }
                address_space_kmap_release(2u, mt);
            }
        }
    } else {
        uint64_t cur = (uint64_t)virtual_address;
        uint64_t cached_pd_tag = UINT64_MAX;
        ipo_paddr_t cached_pt_paddr = 0u;
        while (cur < (uint64_t)end) {
            bool in_tramp = (cur >= ADDRESS_SPACE_KMAP_BASE && cur < ADDRESS_SPACE_TRAMP_COPY_TOP);
            uint64_t rem = (uint64_t)end - cur;
            if (!in_tramp && cur >= 0x1000000ULL &&
                (cur & 0x1FFFFFULL) == 0ULL && rem >= 0x200000ULL) {
                ipo_paddr_t pd_paddr = ia32e_walk_to_level(space, (ipo_vaddr_t)cur, 1u, mapped, false);
                if (!pd_paddr) {
                    if (!mapped) {
                        cur += 0x200000ULL;
                        continue;
                    }
                    address_space_unlock(irq_flags);
                    return false;
                }
                bool mpd = false;
                uint64_t *pd = (uint64_t *)address_space_kmap_acquire(pd_paddr, 2u, &mpd);
                uint32_t pd_idx = (uint32_t)((cur >> 21) & 0x1FFULL);
                pd[pd_idx] = mapped ? ((cur & 0x000FFFFFFFE00000ULL) | PDE_PRESENT | PDE_WRITABLE | PDE_PAGE_SIZE) : 0ULL;
                address_space_kmap_release(2u, mpd);
                cached_pd_tag = UINT64_MAX;
                cached_pt_paddr = 0u;
                cur += 0x200000ULL;
            } else {
                uint64_t pd_tag = cur >> 21;
                if (pd_tag != cached_pd_tag) {
                    cached_pt_paddr = ia32e_walk_to_level(space, (ipo_vaddr_t)cur, 0u, mapped, false);
                    cached_pd_tag = pd_tag;
                }
                if (!cached_pt_paddr) {
                    if (!mapped) {
                        uint64_t next_2m = (cur + 0x200000ULL) & ~0x1FFFFFULL;
                        cur = (next_2m < (uint64_t)end && next_2m > cur) ? next_2m : (uint64_t)end;
                        continue;
                    }
                    address_space_unlock(irq_flags);
                    return false;
                }
                bool mpt = false;
                uint64_t *pt = (uint64_t *)address_space_kmap_acquire(cached_pt_paddr, 2u, &mpt);
                uint32_t pt_idx = (uint32_t)((cur >> 12) & 0x1FFULL);
                pt[pt_idx] = mapped ? ((cur & PAGE_MASK_64) | PTE_PRESENT | PTE_WRITABLE) : 0ULL;
                address_space_kmap_release(2u, mpt);
                cur += PAGE_SIZE;
            }
        }
    }

    flush_active_address_space_local(space);
    ipo_paddr_t shoot_root = space->root_paddr & PAGE_MASK_64;
    address_space_unlock(irq_flags);
    smp_tlb_shootdown(shoot_root, 0u, true);
    return true;
}

bool address_space_range_mapped(address_space_t *space,
                                ipo_vaddr_t virtual_address, ipo_size_t length,
                                bool mapped) {
    ipo_vaddr_t end = 0u;
    if (!space || space->root_paddr == 0u || length == 0u ||
        !ipo_vaddr_add_ok(virtual_address, length, &end)) {
        return false;
    }

    ipo_reg_t irq_flags = address_space_lock();
    ipo_vaddr_t start_page = ipo_vaddr_align_down(virtual_address, (ipo_size_t)PAGE_SIZE);

    for (ipo_vaddr_t page = start_page; page < end; ) {
        bool is_mapped = false;
        if (space->paging_levels == 2u) {
            bool mpd = false;
            const uint32_t *pd = (const uint32_t *)address_space_kmap_acquire(space->root_paddr, 2u, &mpd);
            uint32_t pde = pd[(uint32_t)(page >> 22)];
            address_space_kmap_release(2u, mpd);
            is_mapped = (pde & PDE_PRESENT) != 0u;
            if (is_mapped && !(pde & PDE_PAGE_SIZE)) {
                bool mpt = false;
                const uint32_t *pt = (const uint32_t *)address_space_kmap_acquire(
                    (ipo_paddr_t)(pde & PDE_ADDRESS), 2u, &mpt);
                is_mapped = (pt[(page >> 12) & 0x3FFu] & PTE_PRESENT) != 0u;
                address_space_kmap_release(2u, mpt);
            }
            if (is_mapped != mapped) {
                address_space_unlock(irq_flags);
                return false;
            }
            if (page > IPO_VADDR_MAX - (ipo_vaddr_t)PAGE_SIZE) break;
            page += (ipo_vaddr_t)PAGE_SIZE;
        } else {
            ipo_paddr_t tbl_paddr = space->root_paddr & PAGE_MASK_64;
            uint8_t lvl = (uint8_t)(space->paging_levels - 1u);
            while (true) {
                unsigned shift = 12u + 9u * (unsigned)lvl;
                bool mt = false;
                const uint64_t *tbl = (const uint64_t *)address_space_kmap_acquire(tbl_paddr, 2u, &mt);
                uint64_t entry = tbl[(uint32_t)(((uint64_t)page >> shift) & 0x1FFULL)];
                address_space_kmap_release(2u, mt);
                if (!(entry & PTE_PRESENT)) {
                    is_mapped = false;
                    break;
                }
                if (lvl == 0u || (entry & PDE_PAGE_SIZE)) {
                    is_mapped = true;
                    break;
                }
                tbl_paddr = (ipo_paddr_t)(entry & PAGE_MASK_64);
                lvl--;
            }
            if (is_mapped != mapped) {
                address_space_unlock(irq_flags);
                return false;
            }
            if (page > IPO_VADDR_MAX - (ipo_vaddr_t)PAGE_SIZE) break;
            page += (ipo_vaddr_t)PAGE_SIZE;
        }
    }

    address_space_unlock(irq_flags);
    return true;
}

static ipo_paddr_t address_space_get_physical_from_root(ipo_paddr_t root_paddr, uint8_t levels,
                                                      ipo_vaddr_t virtual_address, bool require_writable) {
    if (root_paddr == 0u) return 0u;
    ipo_reg_t irq_flags = address_space_lock();

    if (levels == 2u) {
        bool mpd = false;
        const uint32_t *pd = (const uint32_t *)address_space_kmap_acquire(root_paddr & PAGE_MASK_64, 2u, &mpd);
        uint32_t pde = pd[(uint32_t)(virtual_address >> 22)];
        address_space_kmap_release(2u, mpd);
        if (!(pde & PDE_PRESENT)) {
            address_space_unlock(irq_flags);
            return 0u;
        }
        if (pde & PDE_PAGE_SIZE) {
            address_space_unlock(irq_flags);
            if (require_writable && !(pde & PDE_WRITABLE)) return 0u;
            return (ipo_paddr_t)((pde & PDE_LARGE_BASE) + (virtual_address & 0x003FFFFFu));
        }
        ipo_paddr_t pt_paddr = (ipo_paddr_t)(pde & PDE_ADDRESS);
        if (!pt_paddr) {
            address_space_unlock(irq_flags);
            return 0u;
        }
        bool mpt = false;
        const uint32_t *pt = (const uint32_t *)address_space_kmap_acquire(pt_paddr, 2u, &mpt);
        uint32_t pte = pt[(virtual_address >> 12) & 0x3FFu];
        address_space_kmap_release(2u, mpt);
        address_space_unlock(irq_flags);
        if (!(pte & PTE_PRESENT)) return 0u;
        if (require_writable && (!(pde & PDE_WRITABLE) || !(pte & PTE_WRITABLE))) return 0u;
        return (ipo_paddr_t)((pte & PAGE_MASK_32) | (virtual_address & (PAGE_SIZE - 1u)));
    }

    ipo_paddr_t tbl_paddr = root_paddr & PAGE_MASK_64;
    uint8_t lvl = (uint8_t)(levels - 1u);
    bool writable = true;
    while (true) {
        unsigned shift = 12u + 9u * (unsigned)lvl;
        bool mt = false;
        const uint64_t *tbl = (const uint64_t *)address_space_kmap_acquire(tbl_paddr, 2u, &mt);
        uint64_t entry = tbl[(uint32_t)(((uint64_t)virtual_address >> shift) & 0x1FFULL)];
        address_space_kmap_release(2u, mt);
        if (!(entry & PTE_PRESENT)) {
            address_space_unlock(irq_flags);
            return 0u;
        }
        if (!(entry & PTE_WRITABLE)) {
            writable = false;
        }
        if (lvl == 0u || (entry & PDE_PAGE_SIZE)) {
            uint64_t offset_mask = (1ULL << shift) - 1ULL;
            uint64_t base_mask = PAGE_MASK_64 & ~offset_mask;
            address_space_unlock(irq_flags);
            if (require_writable && !writable) return 0u;
            return (ipo_paddr_t)((entry & base_mask) | ((uint64_t)virtual_address & offset_mask));
        }
        tbl_paddr = (ipo_paddr_t)(entry & PAGE_MASK_64);
        lvl--;
    }
}

ipo_paddr_t address_space_get_physical(address_space_t *space, ipo_vaddr_t virtual_address) {
    if (!space || space->root_paddr == 0u) return 0u;
    return address_space_get_physical_from_root(space->root_paddr, space->paging_levels,
                                                virtual_address, false);
}

ipo_paddr_t address_space_virt_to_phys(ipo_vaddr_t virtual_address, bool require_writable) {
    if (!arch_mmu_is_paging_enabled()) {
        return (ipo_paddr_t)virtual_address;
    }
    ipo_paddr_t root = arch_mmu_get_root();
    uint32_t levels = arch_mmu_get_paging_levels();
    if (root == 0u || levels < 2u || levels > 5u) {
        return (ipo_paddr_t)virtual_address;
    }
    return address_space_get_physical_from_root(root, (uint8_t)levels, virtual_address, require_writable);
}

extern uint8_t _kernel_text_start[];
extern uint8_t _kernel_rodata_end[];

static bool is_guard_low_page(uint32_t page) {
    return (page == 0u || (page >= 2u && page <= 5u) ||
            page == 7u || (page >= 9u && page <= 15u));
}

static bool map_range_2level_no_pse(uint32_t *page_dir, uint64_t base, uint64_t size) {
    if (!page_dir || size == 0ULL || base >= 0x100000000ULL) return true;
    uint64_t start = base & ~0xFFFULL;
    uint64_t max_len = 0x100000000ULL - start;
    uint64_t end = (size > max_len) ? 0x100000000ULL : ((base + size + 0xFFFULL) & ~0xFFFULL);
    if (end > 0x100000000ULL || end < start) end = 0x100000000ULL;
    if (start < 0x01000000ULL) start = 0x01000000ULL;
    if (start >= end) return true;

    for (uint64_t addr = start; addr < end; ) {
        uint32_t pde = (uint32_t)(addr >> 22);
        uint64_t pde_end = ((uint64_t)(pde + 1u)) << 22;
        uint64_t seg_end = (pde_end < end) ? pde_end : end;
        if (!(page_dir[pde] & PDE_PRESENT)) {
            uint32_t *pt = (uint32_t *)memory_map_alloc((size_t)PAGE_SIZE, (size_t)PAGE_SIZE);
            if (!pt) {
                serial_printf("[paging] Failed to allocate 4 KiB PT for PDE %u\n", pde);
                return false;
            }
            memset(pt, 0, (size_t)PAGE_SIZE);
            page_dir[pde] = ((uint32_t)(uintptr_t)pt) | PDE_PRESENT | PDE_WRITABLE;
        }
        if ((page_dir[pde] & PDE_PAGE_SIZE) == 0u) {
            uint32_t *pt = (uint32_t *)(uintptr_t)(page_dir[pde] & PDE_ADDRESS);
            for (uint64_t p = addr; p < seg_end; p += PAGE_SIZE) {
                uint32_t tbl_idx = (uint32_t)((p >> 12) & 0x3FFu);
                pt[tbl_idx] = (uint32_t)p | PTE_PRESENT | PTE_WRITABLE;
            }
        }
        addr = seg_end;
    }
    return true;
}

static void paging_init_2level(ipo_vaddr_t ktext_start, ipo_vaddr_t krodata_end) {
    uint32_t *page_dir = (uint32_t *)memory_map_alloc((size_t)PAGE_SIZE, (size_t)PAGE_SIZE);
    uint32_t *pt_low   = (uint32_t *)memory_map_alloc((size_t)(4u * PAGE_SIZE), (size_t)PAGE_SIZE);
    if (!page_dir || !pt_low) {
        serial_printf("[paging] Failed to allocate 2-level page tables\n");
        return;
    }

    memset(page_dir, 0, (size_t)PAGE_SIZE);
    memset(pt_low, 0, (size_t)(4u * PAGE_SIZE));

    for (uint32_t page = 0u; page < 4096u; page++) {
        uint32_t addr = page * (uint32_t)PAGE_SIZE;
        if (is_guard_low_page(page)) {
            pt_low[page] = 0u;
        } else if (addr >= ktext_start && addr < krodata_end) {
            pt_low[page] = addr | PTE_PRESENT;
        } else if (addr >= 0x000A0000u && addr < 0x000C0000u) {
            pt_low[page] = addr | PTE_PRESENT | PTE_WRITABLE | PTE_PWT | PTE_PCD;
        } else if (addr >= 0x000C0000u && addr < 0x00100000u) {
            pt_low[page] = addr | PTE_PRESENT;
        } else {
            pt_low[page] = addr | PTE_PRESENT | PTE_WRITABLE;
        }
    }

    for (uint32_t pde = 0u; pde < 4u; pde++) {
        page_dir[pde] = ((uint32_t)(uintptr_t)&pt_low[pde * 1024u]) | PDE_PRESENT | PDE_WRITABLE;
    }

    bool use_pse = arch_mmu_supports_pse();
    if (use_pse) {
        for (uint32_t pde = 4u; pde < 1024u; pde++) {
            page_dir[pde] = (pde << 22) | PDE_PRESENT | PDE_WRITABLE | PDE_PAGE_SIZE;
        }
    } else {
        /* When large pages are unsupported, allocate regular 4 KiB page tables
           for memory map, system MMIO, and PCI BAR ranges. */
        uint32_t raw_cnt = memory_map_get_raw_e820_count();
        for (uint32_t i = 0u; i < raw_cnt; i++) {
            const e820_entry_t *e = memory_map_get_raw_e820_entry(i);
            if (!e || e->length == 0ULL) continue;
            if (!map_range_2level_no_pse(page_dir, e->base, e->length)) return;
        }
        uint32_t reg_cnt = memory_map_get_region_count();
        for (uint32_t i = 0u; i < reg_cnt; i++) {
            const memory_region_t *r = memory_map_get_region(i);
            if (!r || r->size == 0u) continue;
            if (!map_range_2level_no_pse(page_dir, (uint64_t)r->base, (uint64_t)r->size)) return;
        }
        if (!map_range_2level_no_pse(page_dir, 0xFEB00000ULL, 0x01500000ULL)) return;
        uint32_t pcnt = pci_get_count();
        for (uint32_t i = 0u; i < pcnt; i++) {
            const pci_device_t *dev = pci_get_device(i);
            if (!dev) continue;
            for (size_t bi = 0u; bi < dev->bar_count; bi++) {
                if (pci_bar_is_io(dev, (uint8_t)bi)) continue;
                uint64_t baddr = pci_get_bar_addr(dev, (uint8_t)bi);
                uint64_t bsz = pci_get_bar_size(dev, (uint8_t)bi);
                if (baddr != 0ULL && bsz != 0ULL && baddr < 0x100000000ULL) {
                    if (!(baddr >= ADDRESS_SPACE_KMAP_BASE && baddr < ADDRESS_SPACE_TRAMP_COPY_TOP)) {
                        if (!map_range_2level_no_pse(page_dir, baddr, bsz)) return;
                    }
                }
                if (pci_bar_is_64bit(dev, (uint8_t)bi)) bi++;
            }
        }
    }

    s_kernel_paging_levels = 2u;
    s_kernel_root_paddr = (ipo_paddr_t)(uintptr_t)page_dir;

    arch_mmu_enable_paging(s_kernel_root_paddr, 2u);

    s_tramp_initialized = false;
    s_kmap_ready = false;
    address_space_trampoline_init();
    smp_sync_paging(s_kernel_root_paddr);
}

typedef struct {
    ipo_vaddr_t vaddr;
    ipo_paddr_t paddr;
    uint64_t    pte_flags;
} kernel_mmio_map_t;

static kernel_mmio_map_t *s_kmaps = NULL;
static size_t s_kmap_count = 0u;
static size_t s_kmap_cap = 0u;

static void record_kernel_mmio_map_locked(ipo_vaddr_t vaddr, ipo_paddr_t paddr, uint64_t pte_flags) {
    for (size_t i = 0u; i < s_kmap_count; i++) {
        if (s_kmaps[i].vaddr == vaddr) {
            s_kmaps[i].paddr = paddr;
            s_kmaps[i].pte_flags = pte_flags;
            return;
        }
    }
    if (s_kmap_count >= s_kmap_cap) {
        size_t new_cap = (s_kmap_cap == 0u) ? 16u : (s_kmap_cap * 2u);
        if (new_cap > SIZE_MAX / sizeof(*s_kmaps)) return;
        kernel_mmio_map_t *nb = (kernel_mmio_map_t *)krealloc(
            s_kmaps, new_cap * sizeof(*s_kmaps));
        if (!nb) return;
        s_kmaps = nb;
        s_kmap_cap = new_cap;
    }
    s_kmaps[s_kmap_count].vaddr = vaddr;
    s_kmaps[s_kmap_count].paddr = paddr;
    s_kmaps[s_kmap_count].pte_flags = pte_flags;
    s_kmap_count++;
}

static bool map_kernel_page_in_root_ia32e_locked(ipo_paddr_t root_paddr, uint8_t levels,
                                               ipo_vaddr_t vaddr, ipo_paddr_t paddr,
                                               uint64_t pte_flags);

static void paging_init_ia32e(uint8_t levels, ipo_vaddr_t ktext_start, ipo_vaddr_t krodata_end) {
    /* Always identity-map at least 4 GiB (MMIO/LAPIC/APIC/trampolines) plus detected RAM */
    uint64_t map_top = 0x100000000ULL;
    size_t reg_count = memory_map_get_region_count();
    for (size_t i = 0u; i < reg_count; i++) {
        const memory_region_t *reg = memory_map_get_region(i);
        if (reg && reg->is_usable && reg->size > 0u) {
            uint64_t r_end = reg->base + reg->size;
            if (r_end > map_top) {
                map_top = r_end;
            }
        }
    }
    /* Round up to 1 GiB boundary so whole PDs cover map_top */
    uint64_t gb_count = (map_top + 0x3FFFFFFFULL) >> 30;
    if (gb_count > 512ULL) {
        gb_count = 512ULL; /* 512 GiB identity span across single PDPT */
    }

    uint64_t *pml5 = (levels == 5u) ? (uint64_t *)memory_map_alloc((size_t)PAGE_SIZE, (size_t)PAGE_SIZE) : NULL;
    uint64_t *pml4 = (uint64_t *)memory_map_alloc((size_t)PAGE_SIZE, (size_t)PAGE_SIZE);
    uint64_t *pdpt = (uint64_t *)memory_map_alloc((size_t)PAGE_SIZE, (size_t)PAGE_SIZE);
    uint64_t *pt_low = (uint64_t *)memory_map_alloc((size_t)(8u * PAGE_SIZE), (size_t)PAGE_SIZE);
    if ((levels == 5u && !pml5) || !pml4 || !pdpt || !pt_low) {
        serial_printf("[paging] Failed to allocate %u-level page tables\n", levels);
        return;
    }

    if (pml5) memset(pml5, 0, (size_t)PAGE_SIZE);
    memset(pml4, 0, (size_t)PAGE_SIZE);
    memset(pdpt, 0, (size_t)PAGE_SIZE);
    memset(pt_low, 0, (size_t)(8u * PAGE_SIZE));

    /* First 16 MiB using 8 x 4 KiB PT tables (8 * 512 = 4096 pages) */
    for (uint32_t page = 0u; page < 4096u; page++) {
        uint64_t addr = (uint64_t)page * PAGE_SIZE;
        if (is_guard_low_page(page)) {
            pt_low[page] = 0ULL;
        } else if (addr >= ktext_start && addr < krodata_end) {
            pt_low[page] = addr | PTE_PRESENT;
        } else if (addr >= 0x000A0000ULL && addr < 0x000C0000ULL) {
            pt_low[page] = addr | PTE_PRESENT | PTE_WRITABLE | PTE_PWT | PTE_PCD;
        } else if (addr >= 0x000C0000ULL && addr < 0x00100000ULL) {
            pt_low[page] = addr | PTE_PRESENT;
        } else {
            pt_low[page] = addr | PTE_PRESENT | PTE_WRITABLE;
        }
    }

    for (uint64_t gb = 0u; gb < gb_count; gb++) {
        uint64_t *pd = (uint64_t *)memory_map_alloc((size_t)PAGE_SIZE, (size_t)PAGE_SIZE);
        if (!pd) {
            serial_printf("[paging] Failed to allocate PD for GiB %llu\n", (unsigned long long)gb);
            return;
        }
        memset(pd, 0, (size_t)PAGE_SIZE);
        uint64_t gb_base = gb << 30;
        for (uint64_t idx = 0u; idx < 512u; idx++) {
            uint64_t phys = gb_base + (idx << 21);
            if (gb == 0u && idx < 8u) {
                pd[idx] = ((uint64_t)(uintptr_t)&pt_low[idx * 512u]) | PDE_PRESENT | PDE_WRITABLE;
            } else {
                pd[idx] = phys | PDE_PRESENT | PDE_WRITABLE | PDE_PAGE_SIZE;
            }
        }
        pdpt[gb] = ((uint64_t)(uintptr_t)pd & PAGE_MASK_64) | PDE_PRESENT | PDE_WRITABLE;
    }

    pml4[0] = ((uint64_t)(uintptr_t)pdpt & PAGE_MASK_64) | PDE_PRESENT | PDE_WRITABLE;
    if (pml5) {
        pml5[0] = ((uint64_t)(uintptr_t)pml4 & PAGE_MASK_64) | PDE_PRESENT | PDE_WRITABLE;
        s_kernel_root_paddr = (ipo_paddr_t)(uintptr_t)pml5;
    } else {
        s_kernel_root_paddr = (ipo_paddr_t)(uintptr_t)pml4;
    }
    s_kernel_paging_levels = levels;

    /* Replay kernel MMIO mappings created before paging_init() (e.g., >4 GiB PCI BARs). */
    ipo_reg_t kmap_flags = address_space_lock();
    for (size_t i = 0u; i < s_kmap_count; i++) {
        (void)map_kernel_page_in_root_ia32e_locked(
            s_kernel_root_paddr, levels,
            s_kmaps[i].vaddr, s_kmaps[i].paddr, s_kmaps[i].pte_flags);
    }
    address_space_unlock(kmap_flags);

    arch_mmu_enable_paging(s_kernel_root_paddr, levels);

    s_tramp_initialized = false;
    s_kmap_ready = false;
    address_space_trampoline_init();
    smp_sync_paging(s_kernel_root_paddr);
}

static bool s_pat_wc_ready = false;

static bool pat_enable_wc_slot4_local(void) {
    if (!arch_cpu_has_cpuid()) return false;
    uint32_t eax = 1u, ebx = 0u, ecx = 0u, edx = 0u;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    if ((edx & (1u << 16)) == 0u) {
        return false; /* CPU lacks IA32_PAT */
    }
    uint32_t lo = 0u, hi = 0u;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x277u));
    /* Set PAT entry 4 (bits 7:0 of EDX = PA4) to 0x01 (Write-Combining). */
    uint32_t new_hi = (hi & ~0xFFu) | 0x01u;
    if (new_hi != hi) {
        __asm__ volatile("wbinvd" ::: "memory");
        __asm__ volatile("wrmsr" : : "a"(lo), "d"(new_hi), "c"(0x277u));
        arch_mmu_flush_all();
    }
    return true;
}

void address_space_pat_init_cpu(void) {
    (void)pat_enable_wc_slot4_local();
}

static bool pat_enable_wc_slot4(void) {
    if (!pat_enable_wc_slot4_local()) return false;
    s_pat_wc_ready = true;
    return true;
}

static void mark_lfb_wc_in_root(ipo_paddr_t root_paddr, uint8_t levels,
                                 ipo_paddr_t lfb_base, ipo_size_t bytes) {
    if (root_paddr == 0u || bytes == 0u) return;
    uint64_t end = (uint64_t)lfb_base + (uint64_t)bytes;
    if (levels == 2u) {
        bool mpd = false;
        uint32_t *pd = (uint32_t *)address_space_kmap_acquire(root_paddr, 2u, &mpd);
        uint32_t first = (uint32_t)((uint64_t)lfb_base >> 22);
        uint32_t last = (uint32_t)((end - 1ULL) >> 22);
        if (first < 4u) first = 4u;
        if (last >= 1024u) last = 1023u;
        for (uint32_t pde = first; pde <= last; pde++) {
            if ((pd[pde] & (PDE_PRESENT | PDE_PAGE_SIZE)) == (PDE_PRESENT | PDE_PAGE_SIZE)) {
                pd[pde] = (pd[pde] & ~(PTE_PWT | PTE_PCD)) | PDE_LARGE_PAT;
            }
        }
        address_space_kmap_release(2u, mpd);
    } else if (levels >= 4u) {
        ipo_paddr_t tbl_paddr = root_paddr & PAGE_MASK_64;
        if (levels == 5u) {
            bool m5 = false;
            const uint64_t *pml5 = (const uint64_t *)address_space_kmap_acquire(tbl_paddr, 2u, &m5);
            uint64_t p5 = pml5[0];
            address_space_kmap_release(2u, m5);
            if (!(p5 & PDE_PRESENT)) return;
            tbl_paddr = (ipo_paddr_t)(p5 & PAGE_MASK_64);
        }
        bool m4 = false;
        const uint64_t *pml4 = (const uint64_t *)address_space_kmap_acquire(tbl_paddr, 2u, &m4);
        uint64_t p4 = pml4[0];
        address_space_kmap_release(2u, m4);
        if (!(p4 & PDE_PRESENT)) return;
        ipo_paddr_t pdpt_paddr = (ipo_paddr_t)(p4 & PAGE_MASK_64);
        uint64_t first_2m = (uint64_t)lfb_base >> 21;
        uint64_t last_2m = (end - 1ULL) >> 21;
        for (uint64_t idx2m = first_2m; idx2m <= last_2m; idx2m++) {
            uint64_t gb = idx2m >> 9;
            if (gb >= 512ULL) continue;
            bool m3 = false;
            const uint64_t *pdpt = (const uint64_t *)address_space_kmap_acquire(pdpt_paddr, 2u, &m3);
            uint64_t p3 = pdpt[gb];
            address_space_kmap_release(2u, m3);
            if (!(p3 & PDE_PRESENT)) continue;
            bool m2 = false;
            uint64_t *pd = (uint64_t *)address_space_kmap_acquire((ipo_paddr_t)(p3 & PAGE_MASK_64), 2u, &m2);
            uint64_t pdi = idx2m & 0x1FFULL;
            if ((pd[pdi] & (PDE_PRESENT | PDE_PAGE_SIZE)) == (PDE_PRESENT | PDE_PAGE_SIZE)) {
                pd[pdi] = (pd[pdi] & ~((uint64_t)(PTE_PWT | PTE_PCD))) | (uint64_t)PDE_LARGE_PAT;
            }
            address_space_kmap_release(2u, m2);
        }
    }
}

static bool map_kernel_page_in_root_ia32e_locked(ipo_paddr_t root_paddr, uint8_t levels,
                                               ipo_vaddr_t vaddr, ipo_paddr_t paddr,
                                               uint64_t pte_flags) {
    if (root_paddr == 0u || levels < 4u) return false;
    ipo_paddr_t tbl_paddr = root_paddr & PAGE_MASK_64;
    uint8_t lvl = (uint8_t)(levels - 1u);

    while (lvl > 0u) {
        unsigned shift = 12u + 9u * (unsigned)lvl;
        ipo_count_t idx = (ipo_count_t)(((uint64_t)vaddr >> shift) & 0x1FFULL);
        bool mt = false;
        uint64_t *tbl = (uint64_t *)address_space_kmap_acquire(tbl_paddr, 2u, &mt);
        uint64_t entry = tbl[idx];
        if (!(entry & PTE_PRESENT)) {
            ipo_paddr_t child_paddr = (ipo_paddr_t)(uintptr_t)allocate_page();
            if (!child_paddr) {
                address_space_kmap_release(2u, mt);
                return false;
            }
            tbl[idx] = ((uint64_t)child_paddr & PAGE_MASK_64) | PDE_PRESENT | PDE_WRITABLE;
            address_space_kmap_release(2u, mt);
            tbl_paddr = child_paddr;
        } else if (entry & PDE_PAGE_SIZE) {
            ipo_paddr_t child_paddr = (ipo_paddr_t)(uintptr_t)allocate_page();
            if (!child_paddr) {
                address_space_kmap_release(2u, mt);
                return false;
            }
            bool mc = false;
            uint64_t *child = (uint64_t *)address_space_kmap_acquire(child_paddr, 1u, &mc);
            if (lvl == 2u) {
                uint64_t phys_base = entry & 0x000FFFFFC0000000ULL;
                uint64_t lflags = entry & ~(0x000FFFFFC0000000ULL);
                for (uint64_t i = 0u; i < 512u; i++) {
                    child[i] = (phys_base + i * 0x200000ULL) | lflags | PDE_PAGE_SIZE;
                }
            } else {
                uint64_t phys_base = entry & 0x000FFFFFFFE00000ULL;
                uint64_t sflags = large_page_to_pte_flags64(entry);
                for (uint64_t i = 0u; i < 512u; i++) {
                    child[i] = (phys_base + i * PAGE_SIZE) | sflags;
                }
            }
            address_space_kmap_release(1u, mc);
            tbl[idx] = ((uint64_t)child_paddr & PAGE_MASK_64) | PDE_PRESENT | PDE_WRITABLE;
            address_space_kmap_release(2u, mt);
            tbl_paddr = child_paddr;
        } else {
            address_space_kmap_release(2u, mt);
            tbl_paddr = (ipo_paddr_t)(entry & PAGE_MASK_64);
        }
        lvl--;
    }

    bool mpt = false;
    uint64_t *pt = (uint64_t *)address_space_kmap_acquire(tbl_paddr, 2u, &mpt);
    uint32_t pt_idx = (uint32_t)(((uint64_t)vaddr >> 12) & 0x1FFULL);
    pt[pt_idx] = (paddr & PAGE_MASK_64) | pte_flags | PTE_PRESENT;
    address_space_kmap_release(2u, mpt);
    return true;
}

bool address_space_map_kernel(ipo_vaddr_t virtual_address,
                              ipo_paddr_t physical_address, ipo_reg_t flags) {
    if ((virtual_address & (PAGE_SIZE - 1u)) || (physical_address & (PAGE_SIZE - 1u))) {
        return false;
    }

    ipo_reg_t irq_flags = address_space_lock();
    if (s_kernel_root_paddr == 0u || s_kernel_paging_levels == 0u) {
        s_kernel_paging_levels = detect_hw_paging_levels();
        s_kernel_root_paddr = active_cr3_paddr(s_kernel_paging_levels);
    }
    if (s_kernel_root_paddr == 0u || s_kernel_paging_levels < 4u) {
        address_space_unlock(irq_flags);
        return false;
    }

    uint64_t pte_flags = PTE_PRESENT | PTE_WRITABLE;
    if (flags & ADDRESS_SPACE_PAGE_WRITE_THROUGH) pte_flags |= PTE_PWT;
    if (flags & ADDRESS_SPACE_PAGE_CACHE_DISABLE) pte_flags |= PTE_PCD;
    if (flags & ADDRESS_SPACE_PAGE_GLOBAL) pte_flags |= PTE_GLOBAL;

    bool ok = map_kernel_page_in_root_ia32e_locked(
        s_kernel_root_paddr, s_kernel_paging_levels, virtual_address, physical_address, pte_flags);
    if (ok) {
        record_kernel_mmio_map_locked(virtual_address, physical_address, pte_flags);
        for (address_space_t *s = s_space_list; s; s = s->next) {
            if (s->paging_levels >= 4u) {
                (void)map_kernel_page_in_root_ia32e_locked(
                    s->root_paddr, s->paging_levels, virtual_address, physical_address, pte_flags);
            }
        }
        arch_mmu_flush_page(virtual_address);
    }
    address_space_unlock(irq_flags);
    if (ok) {
        smp_tlb_shootdown(s_kernel_root_paddr & PAGE_MASK_64, virtual_address, false);
    }
    return ok;
}

bool address_space_mark_lfb_wc(ipo_paddr_t lfb_base, ipo_size_t bytes) {
    if (lfb_base < 0x01000000ULL || bytes == 0u || s_kernel_root_paddr == 0u) return false;
    ipo_reg_t irq_flags = address_space_lock();
    if (!pat_enable_wc_slot4()) {
        address_space_unlock(irq_flags);
        return false;
    }
    mark_lfb_wc_in_root(s_kernel_root_paddr, s_kernel_paging_levels, lfb_base, bytes);
    for (address_space_t *s = s_space_list; s; s = s->next) {
        mark_lfb_wc_in_root(s->root_paddr, s->paging_levels, lfb_base, bytes);
    }
    arch_mmu_flush_all();
    address_space_unlock(irq_flags);
    /* Synchronize TLB attributes across all online APs */
    smp_tlb_shootdown(s_kernel_root_paddr & PAGE_MASK_64, 0u, true);
    return true;
}

void paging_init(void) {
    ipo_vaddr_t ktext_start = (ipo_vaddr_t)(uintptr_t)_kernel_text_start;
    ipo_vaddr_t krodata_end = ipo_vaddr_align_down((ipo_vaddr_t)(uintptr_t)_kernel_rodata_end,
                                                   (ipo_size_t)PAGE_SIZE);
    uint8_t active_levels = detect_hw_paging_levels();

    if (active_levels >= 4u) {
        paging_init_ia32e(active_levels, ktext_start, krodata_end);
    } else {
        paging_init_2level(ktext_start, krodata_end);
    }

    serial_printf("[paging] Paging enabled (%u-level, CR3=0x%llx, RO [0x%llx - 0x%llx])\n",
                  s_kernel_paging_levels,
                  (unsigned long long)s_kernel_root_paddr,
                  (unsigned long long)ktext_start,
                  (unsigned long long)krodata_end);
}

bool address_space_handle_dontneed_fault(uint64_t fault_vaddr, uint32_t error_code) {
    if ((error_code & 1u) != 0u || s_kernel_paging_levels < 4u || fault_vaddr < 0x100000ULL) {
        return false;
    }
    ipo_paddr_t orig_root = arch_mmu_get_root();
    uint64_t cur_root = (uint64_t)(orig_root & PAGE_MASK_64);
    if (!cur_root) return false;

    uint64_t pml4_pa = cur_root;
    if (s_kernel_paging_levels == 5u) {
        bool m5 = false;
        const uint64_t *pml5 = (const uint64_t *)address_space_kmap_acquire((ipo_paddr_t)cur_root, 0u, &m5);
        uint64_t e5 = pml5[(fault_vaddr >> 48) & 0x1FFu];
        address_space_kmap_release(0u, m5);
        if (!(e5 & PTE_PRESENT)) return false;
        pml4_pa = e5 & PAGE_MASK_64;
    }

    bool m4 = false;
    const uint64_t *pml4 = (const uint64_t *)address_space_kmap_acquire((ipo_paddr_t)pml4_pa, 0u, &m4);
    uint64_t e4 = pml4[(fault_vaddr >> 39) & 0x1FFu];
    address_space_kmap_release(0u, m4);
    if (!(e4 & PTE_PRESENT)) return false;

    bool m3 = false;
    const uint64_t *pdpt = (const uint64_t *)address_space_kmap_acquire((ipo_paddr_t)(e4 & PAGE_MASK_64), 0u, &m3);
    uint64_t e3 = pdpt[(fault_vaddr >> 30) & 0x1FFu];
    address_space_kmap_release(0u, m3);
    if (!(e3 & PTE_PRESENT) || (e3 & PDE_PAGE_SIZE)) return false;

    bool m2 = false;
    const uint64_t *pd = (const uint64_t *)address_space_kmap_acquire((ipo_paddr_t)(e3 & PAGE_MASK_64), 0u, &m2);
    uint64_t e2 = pd[(fault_vaddr >> 21) & 0x1FFu];
    address_space_kmap_release(0u, m2);
    if (!(e2 & PTE_PRESENT) || (e2 & PDE_PAGE_SIZE)) return false;

    ipo_paddr_t pt_pa = (ipo_paddr_t)(e2 & PAGE_MASK_64);
    uint32_t i1 = (uint32_t)((fault_vaddr >> 12) & 0x1FFu);

    bool m1 = false;
    volatile uint64_t *pt = (volatile uint64_t *)address_space_kmap_acquire(pt_pa, 0u, &m1);
    uint64_t expected = __atomic_load_n(&pt[i1], __ATOMIC_ACQUIRE);
    address_space_kmap_release(0u, m1);

    if ((expected & PTE_PRESENT) != 0ULL) {
        if ((error_code & 2u) != 0u && (expected & PTE_WRITABLE) == 0ULL) return false;
        arch_mmu_set_root(orig_root);
        return true;
    }
    if ((expected & 0x200ULL) == 0ULL) return false;
    if ((error_code & 2u) != 0u && (expected & PTE_WRITABLE) == 0ULL) return false;

    void *frame = memory_page_alloc();
    if (!frame) return false;
    bool mf = false;
    void *kf = address_space_kmap_acquire((ipo_paddr_t)(uintptr_t)frame, 1u, &mf);
    memset(kf, 0, 4096u);
    address_space_kmap_release(1u, mf);

    uint64_t new_pte = ((uint64_t)(uint32_t)(uintptr_t)frame & PAGE_MASK_64) |
                       PTE_PRESENT | PTE_USER | (expected & PTE_WRITABLE);
    bool m1b = false;
    volatile uint64_t *pt2 = (volatile uint64_t *)address_space_kmap_acquire(pt_pa, 0u, &m1b);
    bool swapped = __atomic_compare_exchange_n(
        &pt2[i1], &expected, new_pte, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    address_space_kmap_release(0u, m1b);

    if (swapped) {
        arch_mmu_set_root(orig_root);
        return true;
    }

    memory_page_free(frame);
    if ((expected & PTE_PRESENT) != 0ULL &&
        ((error_code & 2u) == 0u || (expected & PTE_WRITABLE) != 0ULL)) {
        arch_mmu_set_root(orig_root);
        return true;
    }
    return false;
}
