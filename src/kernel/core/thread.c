#include <kernel/process.h>
#include <kernel/ipc.h>
#include <kernel/smp.h>
#include <arch/context.h>
#include <arch/cpu_regs.h>
#include <system/timer.h>
#include <syscall.h>
#include <memory/kmalloc.h>
#include <memory/address_space.h>
#include <memory/memory_map.h>
#include <stdio.h>
#include <string.h>

#define PROCESS_THREAD_STACK_SIZE (64u * 1024u)
#define THREAD_SYNC_INITIAL_CAPACITY 8u
#define THREAD_SYNC_MUTEX 1u
#define THREAD_SYNC_SEMAPHORE 2u
#define THREAD_SYNC_CONDITION 3u
#define THREAD_SYNC_FUTEX 4u
#define THREAD_SYNC_INIT 1u
#define THREAD_SYNC_DESTROY 2u
#define THREAD_SYNC_LOCK 3u
#define THREAD_SYNC_UNLOCK 4u
#define THREAD_SYNC_WAIT 5u
#define THREAD_SYNC_POST 6u
#define THREAD_SYNC_COND_WAIT 7u
#define THREAD_SYNC_SIGNAL 8u
#define THREAD_SYNC_BROADCAST 9u
#define THREAD_SYNC_TRYLOCK 10u
#define THREAD_SYNC_TIMED_LOCK 11u
#define THREAD_SYNC_COND_TIMEDWAIT 12u
#define THREAD_SYNC_TIMED_WAIT 13u
#define THREAD_SYNC_OPT_RECURSIVE 1u

typedef struct {
    process_t *process;
    uintptr_t address;
    uint32_t type;
    uint32_t count;
    uint32_t owner_depth;
    bool recursive;
    process_thread_t *owner;
    process_thread_t *wait_head;
    process_thread_t *wait_tail;
} thread_sync_slot_t;

static thread_sync_slot_t *thread_sync_slots = NULL;
static uint32_t thread_sync_capacity = 0u;
static spinlock_t s_thread_lock = {0};

static void sync_mutex_unlock(thread_sync_slot_t *slot, process_thread_t *thread);
static bool sync_remove_waiter(thread_sync_slot_t *slot, process_thread_t *target);

static process_thread_t *thread_find(process_t *proc, uint32_t id) {
    if (!proc || id == 0u) return NULL;
    for (process_thread_t *thread = proc->threads; thread; thread = thread->next) {
        if (thread->id == id) return thread;
    }
    return NULL;
}

bool process_thread_init(process_t *proc) {
    if (!proc || proc->stack_ptr == 0u) return false;
    process_thread_t *main_thread = kmalloc(sizeof(*main_thread));
    if (!main_thread) return false;
    memset(main_thread, 0, sizeof(*main_thread));
    main_thread->id = 1u;
    main_thread->context_sp = proc->stack_ptr;
    main_thread->stack_base = proc->stack_base;
    main_thread->stack_size = proc->stack_size;
    main_thread->stack_virtual_top = 0xC0000000u;
    main_thread->stack_virtual_bottom = proc->stack_start ? proc->stack_start : (0xC0000000u - 4096u);
    main_thread->guard_page_addr = main_thread->stack_virtual_bottom - 4096u;
    main_thread->stack_allocated_pages = proc->stack_size ? (proc->stack_size / 4096u) : 1u;
    main_thread->arch_ctx = proc->arch_ctx;
    main_thread->arch_ctx.stack.sp = main_thread->context_sp;
    memset(&proc->arch_ctx.regs, 0, sizeof(proc->arch_ctx.regs));
    memset(&proc->arch_ctx.extensions, 0, sizeof(proc->arch_ctx.extensions));
    main_thread->state = PROCESS_THREAD_RUNNABLE;
    main_thread->is_main = true;
    main_thread->signal_altstack_flags = 2u;
    main_thread->on_cpu = 0xFFFFFFFFu;
    proc->threads = main_thread;
    proc->current_thread = main_thread;
    proc->next_thread_id = 2u;
    return true;
}

bool process_thread_has_runnable(process_t *proc) {
    if (!proc) return false;
    ipo_reg_t flags = spin_lock_irqsave(&s_thread_lock);
    bool found = false;
    for (process_thread_t *thread = proc->threads; thread; thread = thread->next) {
        if (thread->state == PROCESS_THREAD_RUNNABLE &&
            !thread->ipc_waiting &&
            thread->on_cpu == 0xFFFFFFFFu) {
            found = true;
            break;
        }
    }
    spin_unlock_irqrestore(&s_thread_lock, flags);
    return found;
}

bool process_thread_handle_stack_fault(process_t *proc,
                                       process_thread_t *thread,
                                       ipo_vaddr_t fault_address,
                                       ipo_reg_t error_code,
                                       ipo_vaddr_t saved_sp) {
    if (!proc || !proc->address_space || !thread) return false;

    /* Bit 0: 0=not present, 1=protection violation */
    if ((error_code & 1u) != 0u) {
        return false;
    }

    ipo_vaddr_t fault_page = fault_address & ~(ipo_vaddr_t)0xFFFu;

    /* Faults within or above the mapped stack are not growth faults */
    if (fault_page >= thread->stack_virtual_bottom) {
        return false;
    }

    ipo_vaddr_t esp_page = saved_sp & ~(ipo_vaddr_t)0xFFFu;
    ipo_vaddr_t target_lowest_page = (esp_page < fault_page) ? esp_page : fault_page;

    if (target_lowest_page < 0x00100000u ||
        (fault_address < saved_sp && (saved_sp - fault_address) > 0x00400000u)) {
        return false;
    }

    if (saved_sp < thread->stack_virtual_bottom) {
        if (saved_sp < PROCESS_HEAP_START) {
            return false;
        }
        if (proc->mmap_regions && proc->mmap_count > 0u) {
            for (uint32_t i = 0u; i < proc->mmap_count; i++) {
                ipo_vaddr_t mb = proc->mmap_regions[i].base;
                ipo_vaddr_t ml = proc->mmap_regions[i].length;
                if (ml == 0u || mb > IPO_VADDR_MAX - ml) continue;
                if (saved_sp >= mb && saved_sp < mb + ml) {
                    return false;
                }
            }
        }
        if (proc->heap_chunks && proc->heap_chunk_count > 0u) {
            for (uint32_t i = 0u; i < proc->heap_chunk_count; i++) {
                ipo_vaddr_t hb = proc->heap_chunks[i].base;
                ipo_vaddr_t hl = proc->heap_chunks[i].limit;
                if (hl > hb && saved_sp >= hb && saved_sp < hl) {
                    return false;
                }
            }
        }
    }

    ipo_vaddr_t alloc_start = target_lowest_page;
    ipo_vaddr_t alloc_end = thread->stack_virtual_bottom;

    if (proc->heap_chunks && proc->heap_chunk_count > 0u) {
        for (uint32_t i = 0u; i < proc->heap_chunk_count; i++) {
            ipo_vaddr_t hb = proc->heap_chunks[i].base;
            ipo_vaddr_t hl = proc->heap_chunks[i].limit;
            if (hl > hb && alloc_start < hl && alloc_end > hb) {
                return false;
            }
        }
    }

    if (alloc_start < 0x00100000u) {
        serial_printf("[stack-fault] Virtual limit reached: hit low memory guard (CR2=0x%x)\n",
                      (uint32_t)fault_address);
        return false;
    }

    if (proc->binary_base && proc->binary_size > 0u) {
        ipo_vaddr_t bin_start = (ipo_vaddr_t)PROCESS_HEAP_START;
        ipo_vaddr_t bin_end = bin_start + proc->binary_size;
        if (alloc_start < bin_end && alloc_end > bin_start) {
            serial_printf("[stack-fault] Collision with process binary [0x%x - 0x%x]\n",
                          (uint32_t)bin_start, (uint32_t)bin_end);
            return false;
        }
    }

    if (proc->heap_chunks && proc->heap_chunk_count > 0) {
        for (uint32_t i = 0; i < proc->heap_chunk_count; i++) {
            ipo_vaddr_t c_base = proc->heap_chunks[i].base;
            ipo_vaddr_t c_limit = proc->heap_chunks[i].limit;
            if (c_limit > c_base && alloc_start < c_limit && alloc_end > c_base) {
                serial_printf("[stack-fault] Collision with user heap chunk %u [0x%x - 0x%x]\n",
                              i, (uint32_t)c_base, (uint32_t)c_limit);
                return false;
            }
        }
    } else if (proc->user_heap_base && proc->user_heap_limit > proc->user_heap_base) {
        if (alloc_start < proc->user_heap_limit && alloc_end > proc->user_heap_base) {
            serial_printf("[stack-fault] Collision with user heap [0x%x - 0x%x]\n",
                          (uint32_t)proc->user_heap_base, (uint32_t)proc->user_heap_limit);
            return false;
        }
    }

    {
        ipo_reg_t sflags = spin_lock_irqsave(&s_thread_lock);
        bool stack_collision = false;
        for (process_thread_t *other = proc->threads; other; other = other->next) {
            if (other != thread && other->stack_virtual_top != 0u) {
                if (alloc_start < other->stack_virtual_top &&
                    alloc_end > other->stack_virtual_bottom) {
                    serial_printf("[stack-fault] Collision with thread %u stack [0x%x - 0x%x]\n",
                                  other->id, (uint32_t)other->stack_virtual_bottom,
                                  (uint32_t)other->stack_virtual_top);
                    stack_collision = true;
                    break;
                }
            }
        }
        spin_unlock_irqrestore(&s_thread_lock, sflags);
        if (stack_collision) {
            return false;
        }
    }

    if (proc->mmap_regions && proc->mmap_count > 0u) {
        for (uint32_t i = 0u; i < proc->mmap_count; i++) {
            ipo_vaddr_t m_base = proc->mmap_regions[i].base;
            ipo_vaddr_t m_end = m_base + (ipo_vaddr_t)proc->mmap_regions[i].length;
            if (alloc_start < m_end && alloc_end > m_base) {
                return false;
            }
        }
    }

    ipo_vaddr_t start_page = thread->stack_virtual_bottom - 4096u;
    for (ipo_vaddr_t page = start_page; ; page -= 4096u) {
        void *frame = memory_page_alloc();
        if (!frame) {
            serial_printf("[stack-fault] Physical memory exhausted: failed to allocate page for PID %u TID %u\n",
                          proc->pid, thread->id);
            for (ipo_vaddr_t p = start_page; p > page; p -= 4096u) {
                ipo_paddr_t phys = address_space_get_physical(proc->address_space, p);
                address_space_unmap(proc->address_space, p);
                if (phys) {
                    memory_page_free((void *)(ipo_vaddr_t)phys);
                }
                thread->stack_allocated_pages--;
            }
            return false;
        }

        if (!address_space_map(proc->address_space, page,
                               (ipo_paddr_t)(ipo_vaddr_t)frame,
                               ADDRESS_SPACE_PAGE_PRESENT |
                               ADDRESS_SPACE_PAGE_WRITABLE |
                               ADDRESS_SPACE_PAGE_USER)) {
            memory_page_free(frame);
            serial_printf("[stack-fault] Failed to map page at 0x%x\n", (uint32_t)page);
            for (ipo_vaddr_t p = start_page; p > page; p -= 4096u) {
                ipo_paddr_t phys = address_space_get_physical(proc->address_space, p);
                address_space_unmap(proc->address_space, p);
                if (phys) {
                    memory_page_free((void *)(ipo_vaddr_t)phys);
                }
                thread->stack_allocated_pages--;
            }
            return false;
        }

        thread->stack_allocated_pages++;
        if (page == target_lowest_page) {
            break;
        }
    }

    thread->stack_virtual_bottom = target_lowest_page;
    ipo_vaddr_t cand_guard = (target_lowest_page >= 4096u) ? (target_lowest_page - 4096u) : 0u;
    bool guard_conflict = (cand_guard < 0x00100000u);
    if (!guard_conflict && proc->binary_base && proc->binary_size) {
        ipo_vaddr_t b0 = (ipo_vaddr_t)PROCESS_HEAP_START;
        ipo_vaddr_t b1 = (b0 + (ipo_vaddr_t)proc->binary_size + 4095u) & ~(ipo_vaddr_t)4095u;
        if (cand_guard >= b0 && cand_guard < b1) guard_conflict = true;
    }
    if (!guard_conflict && proc->heap_chunks) {
        for (uint32_t hi = 0u; hi < proc->heap_chunk_count; hi++) {
            ipo_vaddr_t h0 = proc->heap_chunks[hi].base & ~(ipo_vaddr_t)4095u;
            ipo_vaddr_t h1 = (proc->heap_chunks[hi].limit + 4095u) & ~(ipo_vaddr_t)4095u;
            if (cand_guard >= h0 && cand_guard < h1) {
                guard_conflict = true;
                break;
            }
        }
    }
    if (!guard_conflict && proc->mmap_regions) {
        for (uint32_t mi = 0u; mi < proc->mmap_count; mi++) {
            ipo_vaddr_t m0 = proc->mmap_regions[mi].base;
            ipo_vaddr_t m1 = m0 + (ipo_vaddr_t)proc->mmap_regions[mi].length;
            if (cand_guard >= m0 && cand_guard < m1) {
                guard_conflict = true;
                break;
            }
        }
    }
    if (!guard_conflict) {
        for (process_thread_t *oth = proc->threads; oth != NULL; oth = oth->next) {
            if (oth == thread || oth->stack_virtual_top == 0u) continue;
            if (cand_guard >= oth->stack_virtual_bottom && cand_guard < oth->stack_virtual_top) {
                guard_conflict = true;
                break;
            }
        }
    }

    thread->guard_page_addr = guard_conflict ? 0u : cand_guard;
    thread->stack_size = (ipo_size_t)(thread->stack_virtual_top - thread->stack_virtual_bottom);
    if (thread->is_main) {
        proc->stack_start = thread->stack_virtual_bottom;
        proc->stack_size = thread->stack_size;
    }

    /* Leave new guard page unmapped only when it does not overlap another region. */
    if (thread->guard_page_addr >= 0x00100000u) {
        address_space_unmap(proc->address_space, thread->guard_page_addr);
        arch_mmu_flush_page(thread->guard_page_addr);
    }

    for (ipo_vaddr_t fp = target_lowest_page; fp <= start_page; fp += 4096u) {
        arch_mmu_flush_page(fp);
        if (fp == start_page) break;
    }
    if (proc->threads && proc->threads->next && target_lowest_page < start_page &&
        smp_get_active_cpu_count() > 1u) {
        smp_tlb_shootdown(address_space_get_root_paddr(proc->address_space), 0u, true);
    }

    serial_printf("[stack-fault] Stack grown: pid=%u tid=%u cr2=0x%x bottom=0x%x pages=%u\n",
                  proc->pid, thread->id, (uint32_t)fault_address,
                  (uint32_t)thread->stack_virtual_bottom,
                  (uint32_t)thread->stack_allocated_pages);
    return true;
}

process_thread_t *process_thread_pick_next(process_t *proc) {
    if (!proc) return NULL;
    ipo_reg_t flags = spin_lock_irqsave(&s_thread_lock);
    if (!proc->threads) {
        proc->current_thread = NULL;
        spin_unlock_irqrestore(&s_thread_lock, flags);
        return NULL;
    }
    /* Re-validate current_thread membership so a reaped pointer can never spin forever. */
    process_thread_t *start = NULL;
    if (proc->current_thread) {
        for (process_thread_t *chk = proc->threads; chk; chk = chk->next) {
            if (chk == proc->current_thread) {
                start = chk->next ? chk->next : proc->threads;
                break;
            }
        }
    }
    if (!start) start = proc->threads;
    process_thread_t *thread = start;
    do {
        if (thread->state == PROCESS_THREAD_RUNNABLE &&
            !thread->ipc_waiting &&
            thread->on_cpu == 0xFFFFFFFFu) {
            thread->on_cpu = smp_get_current_cpu_id();
            proc->current_thread = thread;
            proc->stack_ptr = thread->context_sp;
            spin_unlock_irqrestore(&s_thread_lock, flags);
            return thread;
        }
        thread = thread->next ? thread->next : proc->threads;
    } while (thread && thread != start);
    spin_unlock_irqrestore(&s_thread_lock, flags);
    return NULL;
}

static void thread_free_stack_only(process_t *proc, process_thread_t *target) {
    if (!target) return;
    if (proc && proc->address_space && target->stack_virtual_top != 0u) {
        for (ipo_vaddr_t page = target->stack_virtual_bottom;
             page < target->stack_virtual_top;
             page += 4096u) {
            ipo_paddr_t phys = address_space_get_physical(proc->address_space, page);
            address_space_unmap(proc->address_space, page);
            if (phys) {
                memory_page_free((void *)(ipo_vaddr_t)phys);
            }
        }
        target->stack_virtual_top = 0u;
        target->stack_virtual_bottom = 0u;
        if (target->is_main) {
            proc->stack_base = NULL;
            proc->stack_size = 0u;
            proc->stack_start = 0u;
        }
    } else if (!target->is_main && target->stack_base) {
        kfree(target->stack_base);
        target->stack_base = NULL;
        target->stack_size = 0u;
    }
}

static void thread_free_resources(process_t *proc, process_thread_t *target) {
    if (!target) return;
    thread_free_stack_only(proc, target);
    arch_context_destroy(&target->arch_ctx);
    kfree(target);
}

static void thread_reap_claimed_node(process_t *proc, process_thread_t *target) {
    if (!proc || !target) return;
    /* Unmap and free stack while still in proc->threads so concurrent
     * thread_create() cannot reuse the virtual stack slot mid-unmap. */
    thread_free_stack_only(proc, target);
    ipo_reg_t flags = spin_lock_irqsave(&s_thread_lock);
    process_thread_t *next_node = target->next;
    for (process_thread_t **link = &proc->threads; *link; ) {
        if (*link == target) {
            *link = next_node;
            break;
        }
        link = &(*link)->next;
    }
    if (proc->current_thread == target) {
        proc->current_thread = next_node ? next_node : proc->threads;
    }
    for (process_thread_t *th = proc->threads; th; th = th->next) {
        if (th->joiner == target) {
            th->joiner = NULL;
        }
    }
    target->next = NULL;
    spin_unlock_irqrestore(&s_thread_lock, flags);
    arch_context_destroy(&target->arch_ctx);
    kfree(target);
}

bool process_thread_reap_detached(process_t *proc) {
    if (!proc) return false;
    bool reaped = false;
    for (;;) {
        process_thread_t *victim = NULL;
        ipo_reg_t flags = spin_lock_irqsave(&s_thread_lock);
        for (process_thread_t *th = proc->threads; th; th = th->next) {
            if (!th->is_main && th->detached &&
                th->state == PROCESS_THREAD_EXITED &&
                __atomic_load_n(&th->on_cpu, __ATOMIC_ACQUIRE) == 0xFFFFFFFFu) {
                th->detached = false;
                th->join_claimed = true;
                victim = th;
                break;
            }
        }
        spin_unlock_irqrestore(&s_thread_lock, flags);
        if (!victim) break;
        thread_reap_claimed_node(proc, victim);
        reaped = true;
    }
    return reaped;
}

bool process_thread_wake_sleepers_for_proc(process_t *proc, uint64_t now_ns) {
    if (!proc || !proc->is_running) return false;
    bool woke = false;
    ipo_reg_t flags = spin_lock_irqsave(&s_thread_lock);
    for (process_thread_t *th = proc->threads; th; th = th->next) {
        if (th->state == PROCESS_THREAD_BLOCKED &&
            th->sleep_until_ns != 0ULL &&
            now_ns >= th->sleep_until_ns) {
            th->sleep_until_ns = 0ULL;
            th->sleep_timed_out = true;
            th->state = PROCESS_THREAD_RUNNABLE;
            woke = true;
        }
    }
    spin_unlock_irqrestore(&s_thread_lock, flags);
    return woke;
}

bool process_thread_has_sleeper(process_t *proc) {
    if (!proc || !proc->is_running) return false;
    bool has = false;
    ipo_reg_t flags = spin_lock_irqsave(&s_thread_lock);
    for (process_thread_t *th = proc->threads; th; th = th->next) {
        if (th->state == PROCESS_THREAD_BLOCKED && th->sleep_until_ns != 0ULL) {
            has = true;
            break;
        }
    }
    spin_unlock_irqrestore(&s_thread_lock, flags);
    return has;
}

static bool thread_finish_locked(process_thread_t *thread, void *result) {
    if (!thread || thread->state == PROCESS_THREAD_EXITED) return false;
    bool woke_sync = false;
    thread->result = result;
    thread->sleep_until_ns = 0ULL;
    thread->futex_addr = 0u;
    thread->state = PROCESS_THREAD_EXITED;
    for (uint32_t i = 0u; i < thread_sync_capacity; i++) {
        thread_sync_slot_t *slot = &thread_sync_slots[i];
        if (!slot->process) continue;
        if (slot->type == THREAD_SYNC_MUTEX && slot->owner == thread) {
            slot->owner_depth = 0u;
            sync_mutex_unlock(slot, thread);
            woke_sync = true;
        }
        if (slot->wait_head) {
            sync_remove_waiter(slot, thread);
        }
    }
    if (thread->joiner && thread->joiner->state == PROCESS_THREAD_BLOCKED) {
        thread->joiner->state = PROCESS_THREAD_RUNNABLE;
        thread->joiner = NULL;
        woke_sync = true;
    }
    return woke_sync;
}

static void thread_finish(process_thread_t *thread, void *result) {
    if (!thread) return;
    ipo_reg_t flags = spin_lock_irqsave(&s_thread_lock);
    bool woke_sync = thread_finish_locked(thread, result);
    spin_unlock_irqrestore(&s_thread_lock, flags);
    if (woke_sync) {
        process_signal_ap_work_available();
    }
}

static void __attribute__((noreturn)) thread_bootstrap(void) {
    process_t *proc = process_get_current();
    process_thread_t *thread = process_get_current_thread();
    (void)proc;
    trap_set_user_tls_base(thread ? thread->tls_base : 0u);
    {
        uint16_t tls_sel = 0x40u;
        __asm__ volatile("movw %0, %%fs" : : "r"(tls_sel));
    }
    arch_irq_enable();
    void *result = thread && thread->entry
        ? thread->entry(thread->argument)
        : NULL;
    thread_finish(thread, result);
    for (;;) process_yield_kernel();
}

static bool thread_finish_proc_threads(process_t *proc, uint32_t self_id, uint32_t self_cpu) {
    if (!proc) return false;
    ipo_reg_t flags = spin_lock_irqsave(&s_thread_lock);
    bool woke_sync = false;
    bool has_other_on_cpu = false;
    for (process_thread_t *thread = proc->threads; thread; thread = thread->next) {
        if (thread_finish_locked(thread, thread->result)) {
            woke_sync = true;
        }
        uint32_t oc = __atomic_load_n(&thread->on_cpu, __ATOMIC_ACQUIRE);
        if (thread->id != self_id && oc != 0xFFFFFFFFu && oc != self_cpu) {
            has_other_on_cpu = true;
        }
    }
    spin_unlock_irqrestore(&s_thread_lock, flags);
    if (woke_sync) {
        process_signal_ap_work_available();
    }
    return has_other_on_cpu;
}

void process_abort_threads_nonblocking(process_t *proc) {
    if (!proc) return;
    uint32_t self_id = process_kernel_thread_self();
    uint32_t self_cpu = smp_get_current_cpu_id();
    if (thread_finish_proc_threads(proc, self_id, self_cpu) && arch_irq_is_enabled()) {
        smp_send_ap_preempt_ipi();
    }
}

void process_thread_main_exit(process_t *proc) {
    if (!proc) return;
    uint32_t self_id = process_kernel_thread_self();
    uint32_t self_cpu = smp_get_current_cpu_id();
    bool has_other_on_cpu = thread_finish_proc_threads(proc, self_id, self_cpu);
    if (has_other_on_cpu && arch_irq_is_enabled()) {
        uint32_t start_ms = timer_millis();
        uint32_t last_ipi_ms = start_ms - 1u;
        for (;;) {
            uint32_t now_ms = timer_millis();
            if (now_ms != last_ipi_ms) {
                smp_send_ap_preempt_ipi();
                last_ipi_ms = now_ms;
            }
            bool busy = false;
            ipo_reg_t wflags = spin_lock_irqsave(&s_thread_lock);
            for (process_thread_t *th = proc->threads; th; th = th->next) {
                uint32_t oc = __atomic_load_n(&th->on_cpu, __ATOMIC_ACQUIRE);
                if (th->id != self_id && oc != 0xFFFFFFFFu && oc != self_cpu) {
                    busy = true;
                    break;
                }
            }
            spin_unlock_irqrestore(&s_thread_lock, wflags);
            if (!busy || (uint32_t)(now_ms - start_ms) >= 2000u) {
                break;
            }
            __asm__ volatile("pause" ::: "memory");
        }
    }
}

void process_thread_cleanup(process_t *proc) {
    if (!proc) return;
    ipo_reg_t sflags = spin_lock_irqsave(&s_thread_lock);
    for (uint32_t i = 0u; i < thread_sync_capacity; i++) {
        if (thread_sync_slots[i].process == proc) {
            memset(&thread_sync_slots[i], 0, sizeof(thread_sync_slots[i]));
        }
    }
    process_thread_t *thread = proc->threads;
    proc->threads = NULL;
    proc->current_thread = NULL;
    proc->next_thread_id = 0u;
    spin_unlock_irqrestore(&s_thread_lock, sflags);

    while (thread) {
        process_thread_t *next = thread->next;
        thread_free_resources(proc, thread);
        thread = next;
    }
}

static int thread_create(process_t *proc, void *(*entry)(void *), void *argument,
                         uint32_t *id_out) {
    if (!proc || !proc->is_running || !entry || !id_out ||
        !proc->binary_base || proc->binary_size == 0u) {
        return -1;
    }
    process_thread_reap_detached(proc);

    uintptr_t entry_addr = (uintptr_t)entry;
    uintptr_t binary_start = (uintptr_t)PROCESS_HEAP_START;
    uintptr_t binary_end = binary_start + proc->binary_size;
    uintptr_t loaded_start = (uintptr_t)proc->binary_base;
    uintptr_t loaded_end = loaded_start + proc->binary_size;
    if (proc->address_space) {
        bool in_image = (entry_addr >= binary_start && entry_addr < binary_end);
        bool mapped = (address_space_get_physical(proc->address_space, (ipo_vaddr_t)entry_addr) != 0u);
        if (!mapped && !in_image) {
            return -1;
        }
    } else {
        if (entry_addr >= binary_start && entry_addr < binary_end) {
            entry_addr = loaded_start + (entry_addr - binary_start);
        } else if (entry_addr < loaded_start || entry_addr >= loaded_end) {
            return -1;
        }
        uintptr_t argument_addr = (uintptr_t)argument;
        if (argument_addr >= binary_start && argument_addr < binary_end) {
            argument = (void *)(loaded_start + (argument_addr - binary_start));
        }
    }
    process_thread_t *thread = kmalloc(sizeof(*thread));
    if (!thread) return -1;
    memset(thread, 0, sizeof(*thread));
    thread->on_cpu = 0xFFFFFFFFu;

    /* Place non-main thread stacks in [THREAD_STACK_REGION_END .. 0xC0000000).
     * Reserve 1 MiB virtual window per thread so concurrent Ring-0 syscalls/IRQs
     * never collide with neighbor thread stacks, while mapping only 4 KiB upfront.
     */
#define THREAD_STACK_REGION_END  0x10000000u  /* stay above heaps */
#define THREAD_STACK_SLOT_BYTES  0x00100000u  /* 1 MiB virtual reservation per thread */
#define THREAD_STACK_INITIAL_WIN (2u * 4096u) /* guard + initial 4 KiB page */

    ipo_reg_t tflags = spin_lock_irqsave(&s_thread_lock);
    bool found_slot = false;
    uint32_t new_virtual_top = 0u;

    uint32_t candidate_top = 0xC0000000u;
    while (candidate_top > THREAD_STACK_REGION_END + THREAD_STACK_SLOT_BYTES) {
        uint32_t candidate_slot_bottom = candidate_top - THREAD_STACK_SLOT_BYTES;
        bool collision = false;
        for (process_thread_t *curr = proc->threads; curr; curr = curr->next) {
            if (curr->stack_virtual_top == 0u) continue;
            uint32_t curr_slot_bottom = (curr->stack_virtual_top >= THREAD_STACK_SLOT_BYTES)
                                        ? curr->stack_virtual_top - THREAD_STACK_SLOT_BYTES : 0u;
            if (curr->stack_virtual_bottom < curr_slot_bottom) {
                curr_slot_bottom = (curr->stack_virtual_bottom >= 4096u)
                                   ? curr->stack_virtual_bottom - 4096u : 0u;
            }
            if (candidate_slot_bottom < curr->stack_virtual_top &&
                candidate_top         > curr_slot_bottom) {
                candidate_top = curr_slot_bottom & ~(uint32_t)0xFFFu;
                collision = true;
                break;
            }
        }
        if (!collision && proc->heap_chunks && proc->heap_chunk_count > 0u) {
            for (uint32_t h = 0u; h < proc->heap_chunk_count; h++) {
                uint32_t hb = (uint32_t)proc->heap_chunks[h].base;
                uint32_t hl = (uint32_t)proc->heap_chunks[h].limit;
                if (hl <= hb) continue;
                if (candidate_slot_bottom < hl && candidate_top > hb) {
                    candidate_top = hb & ~(uint32_t)0xFFFu;
                    collision = true;
                    break;
                }
            }
        }
        if (!collision && proc->mmap_regions && proc->mmap_count > 0u) {
            for (uint32_t m = 0u; m < proc->mmap_count; m++) {
                uint32_t mb = (uint32_t)proc->mmap_regions[m].base;
                uint32_t ml = mb + (uint32_t)proc->mmap_regions[m].length;
                if (candidate_slot_bottom < ml && candidate_top > mb) {
                    candidate_top = mb & ~(uint32_t)0xFFFu;
                    collision = true;
                    break;
                }
            }
        }
        if (!collision) {
            new_virtual_top = candidate_top;
            found_slot = true;
            break;
        }
    }

    if (!found_slot) {
        spin_unlock_irqrestore(&s_thread_lock, tflags);
        serial_printf("[thread] Virtual address space exhausted for PID %u — cannot place new stack\n",
                      proc->pid);
        kfree(thread);
        return -1;
    }

#undef THREAD_STACK_REGION_END
#undef THREAD_STACK_SLOT_BYTES
#undef THREAD_STACK_INITIAL_WIN

    uint32_t tid = proc->next_thread_id++;
    while (tid == 0u || thread_find(proc, tid) != NULL) {
        tid = proc->next_thread_id++;
    }

    thread->entry = (void *(*)(void *))entry_addr;
    thread->argument = argument;
    thread->state = PROCESS_THREAD_BLOCKED;
    thread->signal_altstack_flags = 2u;
    thread->id = tid;
    thread->stack_virtual_top = proc->address_space ? new_virtual_top : 0u;
    thread->stack_virtual_bottom = proc->address_space ? (new_virtual_top - 4096u) : 0u;
    process_thread_t **tail = &proc->threads;
    while (*tail) tail = &(*tail)->next;
    *tail = thread;
    spin_unlock_irqrestore(&s_thread_lock, tflags);

    if (proc->address_space) {
        uint32_t stack_virtual_top = new_virtual_top;
        uint32_t initial_page = stack_virtual_top - 4096u;
        uint32_t guard_page = initial_page - 4096u;

        void *frame = memory_page_alloc();
        if (!frame) {
            ipo_reg_t uflags = spin_lock_irqsave(&s_thread_lock);
            process_thread_t **pp = &proc->threads;
            while (*pp && *pp != thread) pp = &(*pp)->next;
            if (*pp == thread) *pp = thread->next;
            spin_unlock_irqrestore(&s_thread_lock, uflags);
            kfree(thread);
            return -1;
        }

        if (!address_space_map(proc->address_space, initial_page,
                               (uint32_t)(uintptr_t)frame,
                               ADDRESS_SPACE_PAGE_PRESENT |
                               ADDRESS_SPACE_PAGE_WRITABLE |
                               ADDRESS_SPACE_PAGE_USER)) {
            memory_page_free(frame);
            ipo_reg_t uflags = spin_lock_irqsave(&s_thread_lock);
            process_thread_t **pp = &proc->threads;
            while (*pp && *pp != thread) pp = &(*pp)->next;
            if (*pp == thread) *pp = thread->next;
            spin_unlock_irqrestore(&s_thread_lock, uflags);
            kfree(thread);
            return -1;
        }

        address_space_unmap(proc->address_space, guard_page);

        thread->stack_base = frame;
        thread->stack_size = 4096u;
        thread->stack_virtual_top = stack_virtual_top;
        thread->stack_virtual_bottom = initial_page;
        thread->guard_page_addr = guard_page;
        thread->stack_allocated_pages = 1u;

        arch_stack_state_t st = {
            .stack_base = (ipo_vaddr_t)(uintptr_t)frame,
            .stack_size = 4096u,
            .virtual_top = stack_virtual_top,
            .virtual_bottom = initial_page,
            .guard_page = guard_page,
            .sp = 0u
        };
        if (arch_context_prepare_phys_page(&thread->arch_ctx, &st,
                                           (ipo_vaddr_t)(uintptr_t)thread_bootstrap,
                                           (ipo_uarg_t)(uintptr_t)argument,
                                           (ipo_paddr_t)(uintptr_t)frame,
                                           &thread->context_sp) < 0) {
            address_space_unmap(proc->address_space, initial_page);
            memory_page_free(frame);
            ipo_reg_t uflags = spin_lock_irqsave(&s_thread_lock);
            process_thread_t **pp = &proc->threads;
            while (*pp && *pp != thread) pp = &(*pp)->next;
            if (*pp == thread) *pp = thread->next;
            spin_unlock_irqrestore(&s_thread_lock, uflags);
            kfree(thread);
            return -1;
        }
    } else {
        thread->stack_base = kmalloc(PROCESS_THREAD_STACK_SIZE);
        if (!thread->stack_base) {
            ipo_reg_t uflags = spin_lock_irqsave(&s_thread_lock);
            process_thread_t **pp = &proc->threads;
            while (*pp && *pp != thread) pp = &(*pp)->next;
            if (*pp == thread) *pp = thread->next;
            spin_unlock_irqrestore(&s_thread_lock, uflags);
            kfree(thread);
            return -1;
        }
        thread->stack_size = PROCESS_THREAD_STACK_SIZE;

        void *raw_top = (void *)((ipo_vaddr_t)(uintptr_t)thread->stack_base + thread->stack_size);
        arch_stack_state_t st = {
            .stack_base = (ipo_vaddr_t)(uintptr_t)thread->stack_base,
            .stack_size = thread->stack_size,
            .virtual_top = (ipo_vaddr_t)(uintptr_t)raw_top,
            .virtual_bottom = (ipo_vaddr_t)(uintptr_t)thread->stack_base,
            .guard_page = 0u,
            .sp = 0u
        };
        if (arch_context_prepare(&thread->arch_ctx, &st,
                                 (ipo_vaddr_t)(uintptr_t)thread_bootstrap,
                                 (ipo_uarg_t)(uintptr_t)argument,
                                 raw_top,
                                 &thread->context_sp) < 0) {
            kfree(thread->stack_base);
            ipo_reg_t uflags = spin_lock_irqsave(&s_thread_lock);
            process_thread_t **pp = &proc->threads;
            while (*pp && *pp != thread) pp = &(*pp)->next;
            if (*pp == thread) *pp = thread->next;
            spin_unlock_irqrestore(&s_thread_lock, uflags);
            kfree(thread);
            return -1;
        }
    }

    __atomic_store_n(&thread->state, PROCESS_THREAD_RUNNABLE, __ATOMIC_RELEASE);
    *id_out = thread->id;
    process_signal_ap_work_available();
    return 0;
}

static thread_sync_slot_t *sync_find(process_t *proc, uintptr_t address,
                                     uint32_t type) {
    for (uint32_t i = 0u; i < thread_sync_capacity; i++) {
        thread_sync_slot_t *slot = &thread_sync_slots[i];
        if (slot->process == proc && slot->address == address &&
            slot->type == type) return slot;
    }
    return NULL;
}

static thread_sync_slot_t *sync_create(process_t *proc, uintptr_t address,
                                       uint32_t type, uint32_t initial_count) {
    thread_sync_slot_t *slot = sync_find(proc, address, type);
    if (slot) return NULL;
    for (uint32_t i = 0u; i < thread_sync_capacity; i++) {
        if (!thread_sync_slots[i].process) {
            slot = &thread_sync_slots[i];
            memset(slot, 0, sizeof(*slot));
            slot->process = proc;
            slot->address = address;
            slot->type = type;
            slot->count = initial_count;
            return slot;
        }
    }
    uint32_t new_cap = (thread_sync_capacity == 0u) ? THREAD_SYNC_INITIAL_CAPACITY
                                                    : (thread_sync_capacity * 2u);
    if (new_cap <= thread_sync_capacity ||
        !ipo_size_mul_ok((ipo_size_t)new_cap, sizeof(thread_sync_slot_t), NULL)) {
        return NULL;
    }
    thread_sync_slot_t *grown = (thread_sync_slot_t *)krealloc(
        thread_sync_slots, new_cap * sizeof(thread_sync_slot_t));
    if (!grown) return NULL;
    memset(grown + thread_sync_capacity, 0,
           (new_cap - thread_sync_capacity) * sizeof(thread_sync_slot_t));
    thread_sync_slots = grown;
    slot = &thread_sync_slots[thread_sync_capacity];
    thread_sync_capacity = new_cap;
    slot->process = proc;
    slot->address = address;
    slot->type = type;
    slot->count = initial_count;
    return slot;
}

static process_thread_t *sync_dequeue(thread_sync_slot_t *slot) {
    process_thread_t *thread = slot->wait_head;
    if (!thread) return NULL;
    slot->wait_head = thread->wait_next;
    if (!slot->wait_head) slot->wait_tail = NULL;
    thread->wait_next = NULL;
    return thread;
}

static void sync_enqueue(thread_sync_slot_t *slot, process_thread_t *thread) {
    thread->wait_next = NULL;
    if (slot->wait_tail) {
        slot->wait_tail->wait_next = thread;
    } else {
        slot->wait_head = thread;
    }
    slot->wait_tail = thread;
}

static void sync_wake_one(thread_sync_slot_t *slot, bool assign_owner) {
    process_thread_t *thread = sync_dequeue(slot);
    if (!thread) return;
    if (assign_owner) {
        slot->owner = thread;
        slot->owner_depth = 1u;
    }
    thread->sleep_until_ns = 0ULL;
    thread->sleep_timed_out = false;
    thread->state = PROCESS_THREAD_RUNNABLE;
}

static bool sync_remove_waiter(thread_sync_slot_t *slot,
                               process_thread_t *target) {
    if (!slot || !target) return false;
    process_thread_t *prev = NULL;
    for (process_thread_t *curr = slot->wait_head; curr; curr = curr->wait_next) {
        if (curr == target) {
            if (prev) prev->wait_next = curr->wait_next;
            else slot->wait_head = curr->wait_next;
            if (slot->wait_tail == curr) slot->wait_tail = prev;
            curr->wait_next = NULL;
            return true;
        }
        prev = curr;
    }
    return false;
}

static void sync_mutex_unlock(thread_sync_slot_t *slot, process_thread_t *thread) {
    if (slot->owner != thread) return;
    if (slot->recursive && slot->owner_depth > 1u) {
        slot->owner_depth--;
        return;
    }
    slot->owner_depth = 0u;
    slot->owner = NULL;
    sync_wake_one(slot, true);
}

static bool sync_mutex_lock_timed(process_t *proc, uintptr_t mutex_addr,
                                  process_thread_t *thread, uint64_t deadline_ns,
                                  bool *out_timed_out) {
    if (out_timed_out) *out_timed_out = false;
    while (proc->is_running) {
        ipo_reg_t sflags = spin_lock_irqsave(&s_thread_lock);
        thread_sync_slot_t *slot = sync_find(proc, mutex_addr, THREAD_SYNC_MUTEX);
        if (!slot) {
            spin_unlock_irqrestore(&s_thread_lock, sflags);
            return false;
        }
        if (slot->owner == thread) {
            if (slot->recursive && slot->owner_depth < UINT32_MAX) {
                slot->owner_depth++;
                spin_unlock_irqrestore(&s_thread_lock, sflags);
                return true;
            }
            spin_unlock_irqrestore(&s_thread_lock, sflags);
            return false;
        }
        if (!slot->owner) {
            slot->owner = thread;
            slot->owner_depth = 1u;
            spin_unlock_irqrestore(&s_thread_lock, sflags);
            return true;
        }
        if (deadline_ns != 0ULL && timer_nanos() >= deadline_ns) {
            spin_unlock_irqrestore(&s_thread_lock, sflags);
            if (out_timed_out) *out_timed_out = true;
            return false;
        }
        sync_enqueue(slot, thread);
        thread->sleep_until_ns = deadline_ns;
        thread->sleep_timed_out = false;
        thread->state = PROCESS_THREAD_BLOCKED;
        spin_unlock_irqrestore(&s_thread_lock, sflags);
        process_yield_kernel();
        sflags = spin_lock_irqsave(&s_thread_lock);
        bool expired = thread->sleep_timed_out;
        thread->sleep_until_ns = 0ULL;
        thread->sleep_timed_out = false;
        slot = sync_find(proc, mutex_addr, THREAD_SYNC_MUTEX);
        if (!slot) {
            spin_unlock_irqrestore(&s_thread_lock, sflags);
            return false;
        }
        if (slot->owner == thread) {
            spin_unlock_irqrestore(&s_thread_lock, sflags);
            return true;
        }
        sync_remove_waiter(slot, thread);
        spin_unlock_irqrestore(&s_thread_lock, sflags);
        if (expired) {
            if (out_timed_out) *out_timed_out = true;
            return false;
        }
    }
    return false;
}

static bool sync_mutex_lock(process_t *proc, uintptr_t mutex_addr,
                            process_thread_t *thread) {
    return sync_mutex_lock_timed(proc, mutex_addr, thread, 0ULL, NULL);
}

static ipo_uarg_t thread_sync_call(process_t *proc, process_thread_t *current_thread,
                                   ipo_uarg_t argc, ipo_uarg_t *argv) {
    ipo_count_t copy_cnt = (argc > 3u) ? 4u : 3u;
    ipo_uarg_t *args = (ipo_uarg_t *)kmalloc((size_t)copy_cnt * sizeof(ipo_uarg_t));
    if (!args) return (ipo_uarg_t)-1;
    memset(args, 0, (size_t)copy_cnt * sizeof(ipo_uarg_t));
    if (!ipc_copy_syscall_args(argc, argv, copy_cnt, args)) {
        kfree(args);
        return (ipo_uarg_t)-1;
    }
    uintptr_t address = (uintptr_t)args[0];
    uint32_t type = (uint32_t)args[1];
    uint32_t op = (uint32_t)args[2];
    uintptr_t extra = (copy_cnt > 3u) ? (uintptr_t)args[3] : 0u;
    kfree(args);
    if (address == 0u || !ipc_user_range((const void *)(ipo_vaddr_t)address, 1u)) {
        return (ipo_uarg_t)-1;
    }

    if (type == 0u || type > THREAD_SYNC_CONDITION) return (uint32_t)-1;

    if (op == THREAD_SYNC_INIT) {
        ipo_reg_t sflags = spin_lock_irqsave(&s_thread_lock);
        uint32_t initial_count = (type == THREAD_SYNC_SEMAPHORE) ? (uint32_t)extra : 0u;
        thread_sync_slot_t *slot = sync_create(proc, address, type, initial_count);
        if (slot && type == THREAD_SYNC_MUTEX && (extra & THREAD_SYNC_OPT_RECURSIVE) != 0u) {
            slot->recursive = true;
        }
        spin_unlock_irqrestore(&s_thread_lock, sflags);
        return slot ? 0u : (uint32_t)-1;
    }

    if (type == THREAD_SYNC_MUTEX) {
        if (op == THREAD_SYNC_LOCK) {
            return sync_mutex_lock(proc, address, current_thread) ? 0u : (uint32_t)-1;
        }
        if (op == THREAD_SYNC_TIMED_LOCK) {
            uint64_t dl = timer_nanos() + ((uint64_t)extra * 1000000ULL);
            return sync_mutex_lock_timed(proc, address, current_thread, dl, NULL) ? 0u : (uint32_t)-1;
        }
        ipo_reg_t sflags = spin_lock_irqsave(&s_thread_lock);
        thread_sync_slot_t *slot = sync_find(proc, address, type);
        if (!slot) {
            spin_unlock_irqrestore(&s_thread_lock, sflags);
            return (uint32_t)-1;
        }
        if (op == THREAD_SYNC_DESTROY) {
            if (slot->owner != NULL || slot->wait_head != NULL) {
                spin_unlock_irqrestore(&s_thread_lock, sflags);
                return (uint32_t)-1;
            }
            memset(slot, 0, sizeof(*slot));
            spin_unlock_irqrestore(&s_thread_lock, sflags);
            return 0u;
        } else if (op == THREAD_SYNC_TRYLOCK) {
            if (slot->owner == NULL) {
                slot->owner = current_thread;
                slot->owner_depth = 1u;
                spin_unlock_irqrestore(&s_thread_lock, sflags);
                return 0u;
            }
            if (slot->owner == current_thread && slot->recursive && slot->owner_depth < UINT32_MAX) {
                slot->owner_depth++;
                spin_unlock_irqrestore(&s_thread_lock, sflags);
                return 0u;
            }
            spin_unlock_irqrestore(&s_thread_lock, sflags);
            return (uint32_t)-1;
        } else if (op == THREAD_SYNC_UNLOCK) {
            if (slot->owner != current_thread) {
                spin_unlock_irqrestore(&s_thread_lock, sflags);
                return (uint32_t)-1;
            }
            sync_mutex_unlock(slot, current_thread);
            spin_unlock_irqrestore(&s_thread_lock, sflags);
            process_signal_ap_work_available();
            return 0u;
        }
        spin_unlock_irqrestore(&s_thread_lock, sflags);
        return (uint32_t)-1;
    }

    if (type == THREAD_SYNC_SEMAPHORE) {
        if (op == THREAD_SYNC_TRYLOCK) {
            ipo_reg_t sflags = spin_lock_irqsave(&s_thread_lock);
            thread_sync_slot_t *slot = sync_find(proc, address, THREAD_SYNC_SEMAPHORE);
            if (!slot || slot->count == 0u) {
                spin_unlock_irqrestore(&s_thread_lock, sflags);
                return (uint32_t)-1;
            }
            slot->count--;
            spin_unlock_irqrestore(&s_thread_lock, sflags);
            return 0u;
        }
        if (op == THREAD_SYNC_WAIT || op == THREAD_SYNC_TIMED_WAIT) {
            uint64_t deadline = (op == THREAD_SYNC_TIMED_WAIT)
                ? (timer_nanos() + ((uint64_t)extra * 1000000ULL)) : 0ULL;
            while (proc->is_running) {
                ipo_reg_t sflags = spin_lock_irqsave(&s_thread_lock);
                thread_sync_slot_t *slot = sync_find(proc, address, THREAD_SYNC_SEMAPHORE);
                if (!slot) {
                    spin_unlock_irqrestore(&s_thread_lock, sflags);
                    return (uint32_t)-1;
                }
                if (slot->count > 0u) {
                    slot->count--;
                    spin_unlock_irqrestore(&s_thread_lock, sflags);
                    return 0u;
                }
                if (deadline != 0ULL && timer_nanos() >= deadline) {
                    spin_unlock_irqrestore(&s_thread_lock, sflags);
                    return (uint32_t)-1;
                }
                sync_enqueue(slot, current_thread);
                current_thread->sleep_until_ns = deadline;
                current_thread->sleep_timed_out = false;
                current_thread->state = PROCESS_THREAD_BLOCKED;
                spin_unlock_irqrestore(&s_thread_lock, sflags);
                process_yield_kernel();
                sflags = spin_lock_irqsave(&s_thread_lock);
                bool expired = current_thread->sleep_timed_out;
                current_thread->sleep_until_ns = 0ULL;
                current_thread->sleep_timed_out = false;
                slot = sync_find(proc, address, THREAD_SYNC_SEMAPHORE);
                if (!slot) {
                    spin_unlock_irqrestore(&s_thread_lock, sflags);
                    return (uint32_t)-1;
                }
                bool still_waiting = sync_remove_waiter(slot, current_thread);
                spin_unlock_irqrestore(&s_thread_lock, sflags);
                if (!still_waiting) {
                    return 0u;
                }
                if (expired) {
                    return (uint32_t)-1;
                }
            }
            return (uint32_t)-1;
        }
        ipo_reg_t sflags = spin_lock_irqsave(&s_thread_lock);
        thread_sync_slot_t *slot = sync_find(proc, address, type);
        if (!slot) {
            spin_unlock_irqrestore(&s_thread_lock, sflags);
            return (uint32_t)-1;
        }
        if (op == THREAD_SYNC_DESTROY) {
            if (slot->owner != NULL || slot->wait_head != NULL) {
                spin_unlock_irqrestore(&s_thread_lock, sflags);
                return (uint32_t)-1;
            }
            memset(slot, 0, sizeof(*slot));
            spin_unlock_irqrestore(&s_thread_lock, sflags);
            return 0u;
        } else if (op == THREAD_SYNC_POST) {
            bool woke = (slot->wait_head != NULL);
            if (woke) {
                sync_wake_one(slot, false);
            } else if (slot->count != 0xFFFFFFFFu) {
                slot->count++;
            }
            spin_unlock_irqrestore(&s_thread_lock, sflags);
            if (woke) process_signal_ap_work_available();
            return 0u;
        }
        spin_unlock_irqrestore(&s_thread_lock, sflags);
        return (uint32_t)-1;
    }

    if (op == THREAD_SYNC_COND_WAIT || op == THREAD_SYNC_COND_TIMEDWAIT) {
        uintptr_t mutex_addr = extra;
        uint64_t deadline = 0ULL;
        if (op == THREAD_SYNC_COND_TIMEDWAIT) {
            if (copy_cnt <= 3u || extra == 0u ||
                !ipc_user_range((const void *)extra, sizeof(ipo_cond_timedwait_req_t))) {
                return (uint32_t)-1;
            }
            const ipo_cond_timedwait_req_t *req = (const ipo_cond_timedwait_req_t *)extra;
            mutex_addr = (uintptr_t)req->mutex_addr;
            deadline = timer_nanos() + ((uint64_t)req->timeout_ms * 1000000ULL);
        } else if (copy_cnt <= 3u || mutex_addr == 0u ||
                   !ipc_user_range((const void *)mutex_addr, 1u)) {
            return (uint32_t)-1;
        }
        ipo_reg_t sflags = spin_lock_irqsave(&s_thread_lock);
        thread_sync_slot_t *slot = sync_find(proc, address, type);
        thread_sync_slot_t *mutex_slot = sync_find(proc, mutex_addr, THREAD_SYNC_MUTEX);
        if (!slot || !mutex_slot || mutex_slot->owner != current_thread) {
            spin_unlock_irqrestore(&s_thread_lock, sflags);
            return (uint32_t)-1;
        }
        uint32_t saved_depth = mutex_slot->owner_depth;
        mutex_slot->owner_depth = 1u;
        sync_enqueue(slot, current_thread);
        current_thread->sleep_until_ns = deadline;
        current_thread->sleep_timed_out = false;
        current_thread->state = PROCESS_THREAD_BLOCKED;
        sync_mutex_unlock(mutex_slot, current_thread);
        spin_unlock_irqrestore(&s_thread_lock, sflags);
        process_signal_ap_work_available();
        process_yield_kernel();
        sflags = spin_lock_irqsave(&s_thread_lock);
        bool expired = current_thread->sleep_timed_out;
        current_thread->sleep_until_ns = 0ULL;
        current_thread->sleep_timed_out = false;
        thread_sync_slot_t *cond_slot = sync_find(proc, address, THREAD_SYNC_CONDITION);
        if (cond_slot) sync_remove_waiter(cond_slot, current_thread);
        spin_unlock_irqrestore(&s_thread_lock, sflags);
        if (!proc->is_running) return (uint32_t)-1;
        if (!sync_mutex_lock(proc, mutex_addr, current_thread)) return (uint32_t)-1;
        if (saved_depth > 1u) {
            sflags = spin_lock_irqsave(&s_thread_lock);
            mutex_slot = sync_find(proc, mutex_addr, THREAD_SYNC_MUTEX);
            if (mutex_slot && mutex_slot->owner == current_thread && mutex_slot->recursive) {
                mutex_slot->owner_depth = saved_depth;
            }
            spin_unlock_irqrestore(&s_thread_lock, sflags);
        }
        return expired ? (uint32_t)-2 : 0u;
    }

    ipo_reg_t sflags = spin_lock_irqsave(&s_thread_lock);
    thread_sync_slot_t *slot = sync_find(proc, address, type);
    if (!slot) {
        spin_unlock_irqrestore(&s_thread_lock, sflags);
        return (uint32_t)-1;
    }
    if (op == THREAD_SYNC_DESTROY) {
        if (slot->owner != NULL || slot->wait_head != NULL) {
            spin_unlock_irqrestore(&s_thread_lock, sflags);
            return (uint32_t)-1;
        }
        memset(slot, 0, sizeof(*slot));
        spin_unlock_irqrestore(&s_thread_lock, sflags);
        return 0u;
    } else if (op == THREAD_SYNC_SIGNAL) {
        bool woke = (slot->wait_head != NULL);
        if (woke) sync_wake_one(slot, false);
        spin_unlock_irqrestore(&s_thread_lock, sflags);
        if (woke) process_signal_ap_work_available();
        return 0u;
    } else if (op == THREAD_SYNC_BROADCAST) {
        bool woke = (slot->wait_head != NULL);
        while (slot->wait_head) {
            sync_wake_one(slot, false);
        }
        spin_unlock_irqrestore(&s_thread_lock, sflags);
        if (woke) process_signal_ap_work_available();
        return 0u;
    }
    spin_unlock_irqrestore(&s_thread_lock, sflags);
    return (uint32_t)-1;
}

static int thread_detach_id(process_t *proc, uint32_t target_id) {
    if (!proc) return -1;
    ipo_reg_t dflags = spin_lock_irqsave(&s_thread_lock);
    process_thread_t *target = thread_find(proc, target_id);
    if (!target || target->is_main || target->join_claimed || target->detached) {
        spin_unlock_irqrestore(&s_thread_lock, dflags);
        return -1;
    }
    target->detached = true;
    bool already_done = (target->state == PROCESS_THREAD_EXITED);
    spin_unlock_irqrestore(&s_thread_lock, dflags);
    if (already_done) {
        process_thread_reap_detached(proc);
    }
    return 0;
}

static void __attribute__((noreturn)) thread_exit_current(process_t *proc,
                                                          process_thread_t *cur_th,
                                                          void *result) {
    if (proc && cur_th) {
        if (cur_th->is_main) {
            proc->exit_code = (int32_t)(ipo_svaddr_t)result;
            process_thread_main_exit(proc);
            proc->is_running = false;
        } else {
            thread_finish(cur_th, result);
        }
    }
    for (;;) process_yield_kernel();
}

int process_kernel_thread_create(process_t *proc, void *(*entry)(void *),
                                 void *argument, uint32_t *out_tid) {
    return thread_create(proc, entry, argument, out_tid);
}

uint32_t process_kernel_thread_self(void) {
    process_thread_t *cur_th = process_get_current_thread();
    return cur_th ? cur_th->id : 0u;
}

int process_kernel_thread_detach(process_t *proc, uint32_t target_id) {
    return thread_detach_id(proc, target_id);
}

void __attribute__((noreturn)) process_kernel_thread_exit(void *result) {
    thread_exit_current(process_get_current(), process_get_current_thread(), result);
}

ipo_uarg_t process_thread_syscall_handler(ipo_uarg_t num, ipo_uarg_t argc,
                                          ipo_uarg_t *argv) {
    process_t *proc = process_get_current();
    process_thread_t *cur_th = process_get_current_thread();
    if (!proc || !cur_th) return (ipo_uarg_t)-1;

    if (num == IPO_SYSCALL_THREAD_SYNC) {
        return thread_sync_call(proc, cur_th, argc, argv);
    }

    size_t args_cnt = (argc > 3u) ? (size_t)argc : 3u;
    ipo_uarg_t *args = (ipo_uarg_t *)kmalloc(args_cnt * sizeof(ipo_uarg_t));
    if (!args) return (ipo_uarg_t)-1;
    memset(args, 0, args_cnt * sizeof(ipo_uarg_t));

    if (num == IPO_SYSCALL_THREAD_CREATE) {
        bool copy_ok = ipc_copy_syscall_args(argc, argv, 3u, args);
        ipo_uarg_t fn = args[0], arg = args[1], out_tid = args[2];
        kfree(args);
        if (!copy_ok || fn == 0u || out_tid == 0u ||
            !ipc_user_range((void *)(ipo_vaddr_t)out_tid, sizeof(uint32_t))) {
            return (ipo_uarg_t)-1;
        }
        uint32_t thread_id = 0u;
        if (thread_create(proc, (void *(*)(void *))(ipo_vaddr_t)fn,
                          (void *)(ipo_vaddr_t)arg, &thread_id) != 0) {
            return (ipo_uarg_t)-1;
        }
        *(uint32_t *)(ipo_vaddr_t)out_tid = thread_id;
        return 0u;
    }

    if (num == IPO_SYSCALL_THREAD_SELF) {
        kfree(args);
        return cur_th->id;
    }

    if (num == IPO_SYSCALL_THREAD_EXIT) {
        void *result = NULL;
        if (argc > 0u) {
            bool copy_ok = ipc_copy_syscall_args(argc, argv, 1u, args);
            result = (void *)(ipo_vaddr_t)args[0];
            kfree(args);
            if (!copy_ok) return (ipo_uarg_t)-1;
        } else {
            kfree(args);
        }
        thread_exit_current(proc, cur_th, result);
    }

    if (num == IPO_SYSCALL_THREAD_JOIN) {
        bool copy_ok = ipc_copy_syscall_args(argc, argv, 2u, args);
        uint32_t target_id = (uint32_t)args[0];
        ipo_uarg_t out_res = args[1];
        kfree(args);
        if (!copy_ok || out_res == 0u ||
            !ipc_user_range((void *)(ipo_vaddr_t)out_res, sizeof(ipo_uarg_t))) {
            return (ipo_uarg_t)-1;
        }
        process_thread_t *current = cur_th;
        ipo_reg_t jflags = spin_lock_irqsave(&s_thread_lock);
        process_thread_t *target = thread_find(proc, target_id);
        if (!target || target == current || target->is_main ||
            target->join_claimed || target->detached ||
            current->state != PROCESS_THREAD_RUNNABLE) {
            spin_unlock_irqrestore(&s_thread_lock, jflags);
            return (ipo_uarg_t)-1;
        }
        target->join_claimed = true;
        while (target->state != PROCESS_THREAD_EXITED) {
            if (proc->is_running) {
                target->joiner = current;
                current->state = PROCESS_THREAD_BLOCKED;
                spin_unlock_irqrestore(&s_thread_lock, jflags);
                process_yield_kernel();
                jflags = spin_lock_irqsave(&s_thread_lock);
            } else {
                break;
            }
        }
        if (target->state != PROCESS_THREAD_EXITED) {
            if (target->joiner == current) target->joiner = NULL;
            target->join_claimed = false;
            spin_unlock_irqrestore(&s_thread_lock, jflags);
            return (ipo_uarg_t)-1;
        }
        spin_unlock_irqrestore(&s_thread_lock, jflags);
        while (__atomic_load_n(&target->on_cpu, __ATOMIC_ACQUIRE) != 0xFFFFFFFFu) {
            arch_cpu_pause();
        }
        *(ipo_uarg_t *)(ipo_vaddr_t)out_res = (ipo_uarg_t)(ipo_vaddr_t)target->result;
        thread_reap_claimed_node(proc, target);
        return 0u;
    }

    if (num == IPO_SYSCALL_THREAD_DETACH) {
        bool copy_ok = ipc_copy_syscall_args(argc, argv, 1u, args);
        uint32_t target_id = (uint32_t)args[0];
        kfree(args);
        if (!copy_ok) return (ipo_uarg_t)-1;
        return (thread_detach_id(proc, target_id) == 0) ? 0u : (ipo_uarg_t)-1;
    }

    if (num == IPO_SYSCALL_THREAD_SET_TLS) {
        bool copy_ok = ipc_copy_syscall_args(argc, argv, 1u, args);
        ipo_vaddr_t tls_base = (ipo_vaddr_t)args[0];
        kfree(args);
        if (!copy_ok) return (ipo_uarg_t)-1;
        cur_th->tls_base = tls_base;
        trap_set_user_tls_base(cur_th->tls_base);
        return 0u;
    }

    if (num == IPO_SYSCALL_THREAD_GET_TLS) {
        kfree(args);
        return (ipo_uarg_t)cur_th->tls_base;
    }

    if (num == IPO_SYSCALL_NANOSLEEP) {
        bool copy_ok = ipc_copy_syscall_args(argc, argv, 2u, args);
        ipo_uarg_t req_arg = args[0], rem_arg = args[1];
        kfree(args);
        if (!copy_ok || req_arg == 0u ||
            !ipc_user_range((const void *)(ipo_vaddr_t)req_arg, sizeof(ipo_timespec_t))) {
            return (ipo_uarg_t)-1;
        }
        const ipo_timespec_t *req = (const ipo_timespec_t *)(ipo_vaddr_t)req_arg;
        ipo_timespec_t *rem = (rem_arg != 0u) ? (ipo_timespec_t *)(ipo_vaddr_t)rem_arg : NULL;
        if (rem && !ipc_user_range(rem, sizeof(ipo_timespec_t))) {
            return (ipo_uarg_t)-1;
        }
        if (req->tv_nsec >= 1000000000ULL) {
            return (ipo_uarg_t)-1;
        }
        uint64_t delay_ns = (req->tv_sec > (UINT64_MAX - req->tv_nsec) / 1000000000ULL)
            ? UINT64_MAX
            : (req->tv_sec * 1000000000ULL + req->tv_nsec);
        if (delay_ns == 0ULL) {
            process_yield_kernel();
            if (rem) { rem->tv_sec = 0; rem->tv_nsec = 0; }
            return 0u;
        }
        uint64_t now_ns = timer_nanos();
        uint64_t deadline = (delay_ns > UINT64_MAX - now_ns) ? UINT64_MAX : (now_ns + delay_ns);
        while (proc->is_running) {
            now_ns = timer_nanos();
            if (now_ns >= deadline) {
                break;
            }
            if ((__atomic_load_n(&proc->signal_pending, __ATOMIC_ACQUIRE) & ~cur_th->signal_mask) != 0ULL) {
                if (rem) {
                    uint64_t left = deadline - now_ns;
                    rem->tv_sec = left / 1000000000ULL;
                    rem->tv_nsec = left % 1000000000ULL;
                }
                return (ipo_uarg_t)-1;
            }
            ipo_reg_t sflags = spin_lock_irqsave(&s_thread_lock);
            cur_th->sleep_until_ns = deadline;
            cur_th->sleep_timed_out = false;
            cur_th->state = PROCESS_THREAD_BLOCKED;
            spin_unlock_irqrestore(&s_thread_lock, sflags);
            process_yield_kernel();
            sflags = spin_lock_irqsave(&s_thread_lock);
            cur_th->sleep_until_ns = 0ULL;
            cur_th->sleep_timed_out = false;
            spin_unlock_irqrestore(&s_thread_lock, sflags);
        }
        if (rem) { rem->tv_sec = 0; rem->tv_nsec = 0; }
        return proc->is_running ? 0u : (ipo_uarg_t)-1;
    }

    if (num == IPO_SYSCALL_FUTEX) {
        size_t fargs_cnt = (argc > 4u) ? (size_t)argc : 4u;
        ipo_uarg_t *fargs = (ipo_uarg_t *)kmalloc(fargs_cnt * sizeof(ipo_uarg_t));
        if (!fargs) {
            kfree(args);
            return (ipo_uarg_t)-1;
        }
        memset(fargs, 0, fargs_cnt * sizeof(ipo_uarg_t));
        bool copy_ok = ipc_copy_syscall_args(argc, argv, 4u, fargs);
        uintptr_t uaddr = (uintptr_t)fargs[0];
        uint32_t op = (uint32_t)fargs[1];
        uint32_t val = (uint32_t)fargs[2];
        ipo_uarg_t timeout_arg = fargs[3];
        kfree(fargs);
        kfree(args);
        if (!copy_ok) return (ipo_uarg_t)-1;
        if (uaddr == 0u || (uaddr & 3u) != 0u ||
            !ipc_user_range((const void *)uaddr, sizeof(uint32_t))) {
            return (ipo_uarg_t)-1;
        }

        if (op == IPO_FUTEX_WAKE) {
            uint32_t woken = 0u;
            ipo_reg_t sflags = spin_lock_irqsave(&s_thread_lock);
            thread_sync_slot_t *slot = sync_find(proc, uaddr, THREAD_SYNC_FUTEX);
            if (slot) {
                while (woken < val && slot->wait_head) {
                    sync_wake_one(slot, false);
                    woken++;
                }
                if (!slot->wait_head) {
                    memset(slot, 0, sizeof(*slot));
                }
            }
            spin_unlock_irqrestore(&s_thread_lock, sflags);
            if (woken > 0u) process_signal_ap_work_available();
            return woken;
        }

        if (op == IPO_FUTEX_WAIT || op == IPO_FUTEX_WAIT_TS) {
            uint64_t deadline = 0ULL;
            if (op == IPO_FUTEX_WAIT_TS) {
                if (timeout_arg != 0u) {
                    if (!ipc_user_range((const void *)(ipo_vaddr_t)timeout_arg, sizeof(ipo_timespec_t))) {
                        return (ipo_uarg_t)-1;
                    }
                    const ipo_timespec_t *ts = (const ipo_timespec_t *)(ipo_vaddr_t)timeout_arg;
                    if (ts->tv_nsec >= 1000000000ULL) return (ipo_uarg_t)-1;
                    uint64_t ns = ts->tv_sec * 1000000000ULL + ts->tv_nsec;
                    deadline = timer_nanos() + (ns == 0ULL ? 1ULL : ns);
                }
            } else if (timeout_arg != 0u) {
                deadline = timer_nanos() + ((uint64_t)timeout_arg * 1000000ULL);
            }

            /* Touch user word outside spinlock to ensure demand/page residency */
            if (proc->address_space &&
                address_space_get_physical(proc->address_space, (ipo_vaddr_t)(uaddr & ~(uintptr_t)0xFFFu)) == 0u) {
                volatile uint32_t probe = *(volatile uint32_t *)uaddr;
                (void)probe;
                if (address_space_get_physical(proc->address_space, (ipo_vaddr_t)(uaddr & ~(uintptr_t)0xFFFu)) == 0u) {
                    return (ipo_uarg_t)-1;
                }
            }

            ipo_reg_t sflags = spin_lock_irqsave(&s_thread_lock);
            if (*(volatile uint32_t *)uaddr != val) {
                spin_unlock_irqrestore(&s_thread_lock, sflags);
                return (ipo_uarg_t)-1;
            }
            thread_sync_slot_t *slot = sync_find(proc, uaddr, THREAD_SYNC_FUTEX);
            if (!slot) slot = sync_create(proc, uaddr, THREAD_SYNC_FUTEX, 0u);
            if (!slot) {
                spin_unlock_irqrestore(&s_thread_lock, sflags);
                return (ipo_uarg_t)-1;
            }
            sync_enqueue(slot, cur_th);
            cur_th->futex_addr = uaddr;
            cur_th->sleep_until_ns = deadline;
            cur_th->sleep_timed_out = false;
            cur_th->state = PROCESS_THREAD_BLOCKED;
            spin_unlock_irqrestore(&s_thread_lock, sflags);

            process_yield_kernel();

            sflags = spin_lock_irqsave(&s_thread_lock);
            bool expired = cur_th->sleep_timed_out;
            cur_th->sleep_until_ns = 0ULL;
            cur_th->sleep_timed_out = false;
            cur_th->futex_addr = 0u;
            slot = sync_find(proc, uaddr, THREAD_SYNC_FUTEX);
            bool removed = false;
            if (slot) {
                removed = sync_remove_waiter(slot, cur_th);
                if (!slot->wait_head) memset(slot, 0, sizeof(*slot));
            }
            spin_unlock_irqrestore(&s_thread_lock, sflags);
            if (!proc->is_running) return (ipo_uarg_t)-1;
            if (expired && removed) return (ipo_uarg_t)-2;
            return 0u;
        }
        return (ipo_uarg_t)-1;
    }

    kfree(args);
    return (ipo_uarg_t)-1;
}
