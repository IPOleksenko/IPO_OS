#include <kernel/process.h>
#include <kernel/async.h>
#include <kernel/ipc.h>
#include <kernel/terminal.h>
#include <system/state.h>
#include <system/timer.h>
#include <file_system/ipo_fs.h>
#include <memory/kmalloc.h>
#include <memory/address_space.h>
#include <memory/memory_map.h>
#include <driver/input/keymap/keymap.h>
#include <driver/input/keymap/dynamic_keymap.h>
#include <driver/input/keyboard.h>
#include <vga.h>
#include <vga_gfx.h>
#include <driver/vbe_bga.h>
#include <driver/virtio_gpu.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <wm.h>
#include <syscall.h>
#include <udt/udt_runtime.h>
#include <driver/input/mouse.h>
#include <driver/audio_core.h>
#include <ioport.h>
#include <kernel/driver.h>
#include <kernel/input_ext.h>
#include <kernel/irq.h>
#include <kernel/smp.h>
#include <kernel/dynmod.h>
#include <arch/context.h>


typedef struct {
    void *base;
    ipo_size_t size;
    uint32_t pid;           /* 0 = free */
} memory_block_t;

static int last_exit_code = 0;
static process_return_value_t last_return_val;
static process_return_value_t *last_batch_return_vals = NULL;
static int last_batch_return_vals_cap = 0;

typedef struct {
    process_t *cur_proc;
    process_thread_t *current_thread;
    ipo_vaddr_t scheduler_esp;
    bool in_process_context;
} cpu_sched_t;

static cpu_sched_t s_boot_cpu_sched = {0};
static cpu_sched_t *s_cpu_sched = NULL;
static uint32_t s_cpu_sched_cap = 0u;
static spinlock_t s_sched_lock = {0};
static spinlock_t s_proc_lock = {0};
static spinlock_t s_demand_lock = {0};
static spinlock_t s_binfmt_lock = {0};
static spinlock_t s_mmap_lock = {0};
static spinlock_t s_heap_layout_lock = {0};

void process_heap_lock(void) {
    spin_lock_nopreempt(&s_heap_layout_lock);
}

void process_heap_unlock(void) {
    spin_unlock_nopreempt(&s_heap_layout_lock);
}
static volatile uint32_t s_ap_active_workers = 0u;
static volatile uint32_t s_ap_batch_workers = 0u;
static volatile uint32_t s_batch_generation = 0u;
static int s_global_rr_cursor = 0;
static uint32_t s_global_proc_rr_cursor = 0u;

static inline cpu_sched_t *get_cpu_sched_for(uint32_t cpu_id) {
    cpu_sched_t *arr = __atomic_load_n(&s_cpu_sched, __ATOMIC_ACQUIRE);
    uint32_t cap = __atomic_load_n(&s_cpu_sched_cap, __ATOMIC_ACQUIRE);
    if (arr && cpu_id < cap) {
        return &arr[cpu_id];
    }
    return &s_boot_cpu_sched;
}

static inline cpu_sched_t *get_cpu_sched(void) {
    return get_cpu_sched_for(smp_get_current_cpu_id());
}

static spinlock_t s_cpu_sched_init_lock = {0};

static void process_ensure_cpu_sched(void) {
    uint32_t needed = smp_get_cpu_count();
    if (needed == 0u) needed = 1u;
    if (__atomic_load_n(&s_cpu_sched, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&s_cpu_sched_cap, __ATOMIC_ACQUIRE) >= needed) {
        return;
    }
    ipo_reg_t flags = spin_lock_irqsave(&s_cpu_sched_init_lock);
    if (__atomic_load_n(&s_cpu_sched, __ATOMIC_RELAXED) &&
        __atomic_load_n(&s_cpu_sched_cap, __ATOMIC_RELAXED) >= needed) {
        spin_unlock_irqrestore(&s_cpu_sched_init_lock, flags);
        return;
    }
    cpu_sched_t *arr = (cpu_sched_t *)kmalloc((size_t)needed * sizeof(cpu_sched_t));
    if (!arr) {
        spin_unlock_irqrestore(&s_cpu_sched_init_lock, flags);
        return;
    }
    memset(arr, 0, (size_t)needed * sizeof(cpu_sched_t));
    arr[0] = s_boot_cpu_sched;
    __atomic_store_n(&s_cpu_sched_cap, needed, __ATOMIC_RELEASE);
    __atomic_store_n(&s_cpu_sched, arr, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&s_cpu_sched_init_lock, flags);
}

static inline process_t *process_cur_slot(void) {
    return get_cpu_sched()->cur_proc;
}

uintptr_t process_current_context_token(void) {
    process_t *cur = process_get_current();
    return cur ? (uintptr_t)cur : (uintptr_t)1u;
}
static process_t *process_list = NULL;

static uint64_t get_process_heap_capacity(void);
static ipo_vaddr_t get_user_heap_start(uint64_t total_ram);

bool process_update_memory_mappings(process_t *proc, ipo_vaddr_t address,
                                    ipo_size_t length, bool allocated) {
    ipo_vaddr_t map_end = 0u;
    if (!proc || !length || (address & 0xFFFu) || (length & 0xFFFu) ||
        !ipo_vaddr_add_ok(address, length, &map_end))
        return false;
    (void)map_end;

    if (proc->address_space) {
        if (!address_space_set_identity_range(proc->address_space, address,
                                              length, allocated)) {
            return false;
        }
    }

    /* User heap ranges stay unmapped in sibling processes until they allocate them. */
    if (!allocated && address >= (ipo_vaddr_t)KMALLOC_HEAP_START) {
        return true;
    }

    for (process_t *other = process_list; other; other = other->next) {
        if (other == proc || !other->address_space) continue;
        if (!address_space_set_identity_range(other->address_space, address,
                                              length, !allocated)) {
            for (process_t *restore = process_list; restore != other; restore = restore->next) {
                if (restore != proc && restore->address_space) {
                    (void)address_space_set_identity_range(
                        restore->address_space, address, length, allocated);
                }
            }
            if (proc->address_space) {
                (void)address_space_set_identity_range(
                    proc->address_space, address, length, !allocated);
            }
            return false;
        }
    }
    return true;
}

static bool process_address_space_initialize(process_t *proc) {
    if (!proc || !proc->address_space) return false;

    uint64_t total_ram = get_process_heap_capacity();
    ipo_vaddr_t unalloc_start = get_user_heap_start(total_ram);
    unalloc_start = (unalloc_start + 0x1FFFFFu) & ~(ipo_vaddr_t)0x1FFFFFu;
    ipo_vaddr_t pool_base = (ipo_vaddr_t)memory_map_get_pool_base();
    if (unalloc_start >= pool_base && unalloc_start < (ipo_vaddr_t)0xC0000000u) {
        if (!address_space_set_identity_range(
                proc->address_space,
                unalloc_start,
                (ipo_size_t)((ipo_vaddr_t)0xC0000000u - unalloc_start),
                false)) {
            return false;
        }
    }

    for (process_t *other = process_list; other; other = other->next) {
        if (other == proc) continue;
        if (other->heap_chunks && other->heap_chunk_count > 0) {
            for (uint32_t i = 0; i < other->heap_chunk_count; i++) {
                if (other->heap_chunks[i].limit > other->heap_chunks[i].base) {
                    ipo_vaddr_t start = ipo_vaddr_align_down(other->heap_chunks[i].base, 4096u);
                    ipo_vaddr_t end = 0u;
                    if (!ipo_vaddr_align_up_ok(other->heap_chunks[i].limit, 4096u, &end))
                        return false;
                    if (end > start &&
                        (start < unalloc_start || end > (ipo_vaddr_t)0xC0000000u) &&
                        !address_space_set_identity_range(
                            proc->address_space, start,
                            (ipo_size_t)(end - start), false))
                        return false;
                }
            }
        } else if (other->user_heap_limit > other->user_heap_base) {
            ipo_vaddr_t start = ipo_vaddr_align_down(other->user_heap_base, 4096u);
            ipo_vaddr_t end = 0u;
            if (!ipo_vaddr_align_up_ok(other->user_heap_limit, 4096u, &end))
                return false;
            if (end > start &&
                (start < unalloc_start || end > (ipo_vaddr_t)0xC0000000u) &&
                !address_space_set_identity_range(
                    proc->address_space, start,
                    (ipo_size_t)(end - start), false))
                return false;
        }
        if (other->binary_base && other->binary_size &&
            (ipo_vaddr_t)(uintptr_t)other->binary_base != PROCESS_HEAP_START) {
            address_space_set_identity_range(
                proc->address_space,
                (ipo_vaddr_t)(uintptr_t)other->binary_base,
                other->binary_size, false);
        }
    }

    if (proc->binary_base && proc->binary_size) {
        for (ipo_size_t off = 0; off < proc->binary_size; off += 4096u) {
            if (!address_space_map(proc->address_space,
                                  (ipo_vaddr_t)PROCESS_HEAP_START + (ipo_vaddr_t)off,
                                  (ipo_paddr_t)(uintptr_t)proc->binary_base + (ipo_paddr_t)off,
                                  ADDRESS_SPACE_PAGE_PRESENT |
                                  ADDRESS_SPACE_PAGE_WRITABLE |
                                  ADDRESS_SPACE_PAGE_USER)) {
                return false;
            }
        }
        if ((ipo_vaddr_t)(uintptr_t)proc->binary_base != PROCESS_HEAP_START) {
            for (process_t *other = process_list; other; other = other->next) {
                if (other != proc && other->address_space) {
                    address_space_set_identity_range(
                        other->address_space,
                        (ipo_vaddr_t)(uintptr_t)proc->binary_base,
                        proc->binary_size, false);
                }
            }
        }
        /* Hide any tail of a PROCESS_HEAP_START resident binary beyond proc->binary_size. */
        for (process_t *other = process_list; other; other = other->next) {
            if (other != proc &&
                other->binary_base && other->binary_size &&
                (ipo_vaddr_t)(uintptr_t)other->binary_base == PROCESS_HEAP_START &&
                other->binary_size > proc->binary_size) {
                address_space_set_identity_range(
                    proc->address_space,
                    (ipo_vaddr_t)PROCESS_HEAP_START + (ipo_vaddr_t)proc->binary_size,
                    other->binary_size - proc->binary_size, false);
            }
        }
        if (!address_space_range_mapped(
                proc->address_space,
                PROCESS_HEAP_START,
                proc->binary_size, true))
            return false;
    }
    serial_printf("[paging] pid=%u private image mapping verified\n", proc->pid);
    return true;
}

void process_return_val_init(process_return_value_t *val) {
    if (!val) return;
    memset(val, 0, sizeof(process_return_value_t));
}

void process_return_val_free_fields(process_return_value_t *val) {
    if (!val) return;
    if (val->type_name) {
        kfree(val->type_name);
        val->type_name = NULL;
    }
    val->type_name_len = 0;
    val->type_name_cap = 0;

    if (val->str_val) {
        kfree(val->str_val);
        val->str_val = NULL;
    }
    val->str_val_len = 0;
    val->str_val_cap = 0;

    if (val->struct_data) {
        kfree(val->struct_data);
        val->struct_data = NULL;
    }
    val->struct_size = 0;
    val->struct_data_cap = 0;

    if (val->arg_vals) {
        for (uint32_t i = 0; i < val->arg_count; i++) {
            if (val->arg_vals[i]) kfree(val->arg_vals[i]);
        }
        kfree(val->arg_vals);
        val->arg_vals = NULL;
    }
    val->arg_count = 0;
    val->arg_cap = 0;
}

void process_return_val_reset(process_return_value_t *val) {
    if (!val) return;
    process_return_val_free_fields(val);
    memset(val, 0, sizeof(process_return_value_t));
}

void process_return_val_set_type_name(process_return_value_t *val, const char *name) {
    if (!val) return;
    if (!name || name[0] == '\0') {
        if (val->type_name) val->type_name[0] = '\0';
        val->type_name_len = 0;
        return;
    }
    uint32_t len = (uint32_t)strlen(name);
    if (len + 1 > val->type_name_cap) {
        uint32_t new_cap = (val->type_name_cap == 0) ? 32 : (val->type_name_cap * 2);
        while (new_cap < len + 1) new_cap *= 2;
        char *new_buf = (char *)kmalloc(new_cap);
        if (!new_buf) return;
        if (val->type_name) kfree(val->type_name);
        val->type_name = new_buf;
        val->type_name_cap = new_cap;
    }
    memcpy(val->type_name, name, len + 1);
    val->type_name_len = len;
}

void process_return_val_set_str(process_return_value_t *val, const char *str) {
    if (!val) return;
    if (!str) {
        if (val->str_val) val->str_val[0] = '\0';
        val->str_val_len = 0;
        return;
    }
    uint32_t len = (uint32_t)strlen(str);
    if (len + 1 > val->str_val_cap) {
        uint32_t new_cap = (val->str_val_cap == 0) ? 64 : (val->str_val_cap * 2);
        while (new_cap < len + 1) new_cap *= 2;
        char *new_buf = (char *)kmalloc(new_cap);
        if (!new_buf) return;
        if (val->str_val) kfree(val->str_val);
        val->str_val = new_buf;
        val->str_val_cap = new_cap;
    }
    memcpy(val->str_val, str, len + 1);
    val->str_val_len = len;
}

void process_return_val_append_str(process_return_value_t *val, const char *str) {
    if (!val || !str || str[0] == '\0') return;
    uint32_t slen = (uint32_t)strlen(str);
    uint32_t needed = val->str_val_len + slen + 1;
    if (needed > val->str_val_cap) {
        uint32_t new_cap = (val->str_val_cap == 0) ? 64 : (val->str_val_cap * 2);
        while (new_cap < needed) new_cap *= 2;
        char *new_buf = (char *)kmalloc(new_cap);
        if (!new_buf) return;
        if (val->str_val) {
            memcpy(new_buf, val->str_val, val->str_val_len);
            kfree(val->str_val);
        } else {
            val->str_val_len = 0;
        }
        val->str_val = new_buf;
        val->str_val_cap = new_cap;
    }
    memcpy(val->str_val + val->str_val_len, str, slen + 1);
    val->str_val_len += slen;
}

void process_return_val_set_struct_data(process_return_value_t *val, const void *data, uint32_t size) {
    if (!val) return;
    if (!data || size == 0) {
        val->struct_size = 0;
        return;
    }
    if (size > val->struct_data_cap) {
        uint32_t new_cap = (val->struct_data_cap == 0) ? 64 : (val->struct_data_cap * 2);
        while (new_cap < size) new_cap *= 2;
        uint8_t *new_buf = (uint8_t *)kmalloc(new_cap);
        if (!new_buf) return;
        if (val->struct_data) kfree(val->struct_data);
        val->struct_data = new_buf;
        val->struct_data_cap = new_cap;
    }
    memcpy(val->struct_data, data, size);
    val->struct_size = size;
}

void process_return_val_add_arg(process_return_value_t *val, const char *arg) {
    if (!val || !arg) return;
    if (val->arg_count + 1 > val->arg_cap) {
        uint32_t new_cap = (val->arg_cap == 0) ? 4 : (val->arg_cap * 2);
        char **new_arr = (char **)kmalloc(new_cap * sizeof(char *));
        if (!new_arr) return;
        for (uint32_t i = 0; i < val->arg_count; i++) {
            new_arr[i] = val->arg_vals[i];
        }
        if (val->arg_vals) kfree(val->arg_vals);
        val->arg_vals = new_arr;
        val->arg_cap = new_cap;
    }
    uint32_t len = (uint32_t)strlen(arg);
    char *copy = (char *)kmalloc(len + 1);
    if (!copy) return;
    memcpy(copy, arg, len + 1);
    val->arg_vals[val->arg_count++] = copy;
}

void process_return_val_copy(process_return_value_t *dst, const process_return_value_t *src) {
    if (!dst || !src) return;
    process_return_val_free_fields(dst);
    dst->type = src->type;
    dst->int_val = src->int_val;
    dst->raw_eax = src->raw_eax;
    dst->raw_edx = src->raw_edx;
    if (src->type_name && src->type_name_len > 0) {
        process_return_val_set_type_name(dst, src->type_name);
    }
    if (src->str_val && src->str_val_len > 0) {
        process_return_val_set_str(dst, src->str_val);
    }
    if (src->struct_data && src->struct_size > 0) {
        process_return_val_set_struct_data(dst, src->struct_data, src->struct_size);
    }
    for (uint32_t i = 0; i < src->arg_count; i++) {
        process_return_val_add_arg(dst, src->arg_vals[i]);
    }
}

/* Cooperative and preemptive SMP scheduler state */
static process_t **batch_procs = NULL;
static int batch_proc_count = 0;
static int batch_current_idx = 0;
static bool batch_active = false;
static bool batch_separate_windows = false;
static bool batch_shared_console_view = false;
static bool batch_wm_was_active = false;
static process_t *batch_foreground_proc = NULL;
static process_t *batch_displayed_fg = NULL;
static process_t *currently_mapped_app = NULL;
static volatile uint32_t s_batch_owner_cpu = 0u;

static void process_sync_shared_context_ex(bool force) {
    uint32_t cpu = smp_get_current_cpu_id();
    uint32_t owner = __atomic_load_n(&s_batch_owner_cpu, __ATOMIC_ACQUIRE);
    if (!force && cpu != 0u && !(batch_active && cpu == owner)) return;
    process_shared_ctx_t *ctx = process_get_shared_context();
    ctx->magic = PROCESS_SHARED_MAGIC;
    if (cpu == 0u) {
        ctx->current_process = get_cpu_sched_for(0u)->cur_proc;
    }
    ctx->batch_foreground_proc = batch_foreground_proc;
    ctx->batch_displayed_fg = batch_displayed_fg;
    ctx->batch_active = batch_active;
    ctx->batch_separate_windows = batch_separate_windows;
}

static void process_sync_shared_context(void) {
    process_sync_shared_context_ex(false);
}

void process_map_app(process_t *proc) {
    currently_mapped_app = proc;
}

process_t *process_get_mapped_app(void) {
    return currently_mapped_app;
}

static void process_switch_context(ipo_vaddr_t *old_esp, ipo_vaddr_t new_esp) {
    arch_context_switch_raw(old_esp, new_esp);
}

bool process_in_process_context(void) {
    ipo_reg_t flags = irq_save();
    bool in_ctx = get_cpu_sched()->in_process_context;
    irq_restore(flags);
    return in_ctx;
}

process_thread_t *process_get_current_thread(void) {
    ipo_reg_t flags = irq_save();
    cpu_sched_t *cs = get_cpu_sched();
    process_thread_t *ret = cs->current_thread;
    if (!ret && cs->cur_proc) {
        ret = cs->cur_proc->current_thread;
    }
    irq_restore(flags);
    return ret;
}

void process_yield_kernel(void) {
    process_t *peek_cur = process_get_current();
    if (peek_cur && peek_cur->demand_loading) {
        process_demand_load_step(peek_cur);
    }

    ipo_reg_t yflags = irq_save();
    cpu_sched_t *cs = get_cpu_sched();
    process_t *cur = cs->cur_proc;
    if (!cs->in_process_context || cs->scheduler_esp == 0u || !cur) {
        irq_restore(yflags);
        return;
    }

    if (!cur->is_running && cur->async_task_count == 0) {
        ipc_process_terminated(cur->pid);
    }

    process_t *fg = process_get_foreground();
    if (smp_get_current_cpu_id() == 0u && cur != fg && !wm_session_active()) {
        irq_restore(yflags);
        io_wait();
        yflags = irq_save();
        cs = get_cpu_sched();
        cur = cs->cur_proc;
        if (!cs->in_process_context || cs->scheduler_esp == 0u || !cur) {
            irq_restore(yflags);
            return;
        }
    }

    cs->in_process_context = false;
    process_thread_t *th = cs->current_thread ? cs->current_thread : cur->current_thread;
    if (th) {
        process_switch_context(&th->context_sp, cs->scheduler_esp);
    } else {
        process_switch_context(&cur->stack_ptr, cs->scheduler_esp);
    }
    get_cpu_sched()->in_process_context = true;
    irq_restore(yflags);
}

void process_ipc_set_waiting(process_t *proc, uint32_t endpoint_id, uint8_t wait_kind) {
    if (!proc) return;
    ipo_reg_t sflags = spin_lock_irqsave(&s_sched_lock);
    if (!batch_active || !proc->is_running) {
        spin_unlock_irqrestore(&s_sched_lock, sflags);
        return;
    }
    process_thread_t *thread = process_get_current_thread();
    if (thread && process_in_process_context()) {
        thread->ipc_wait_endpoint = endpoint_id;
        thread->ipc_wait_kind = wait_kind;
        thread->ipc_wait_cancelled = false;
        thread->ipc_waiting = true;
        thread->state = PROCESS_THREAD_BLOCKED;
        spin_unlock_irqrestore(&s_sched_lock, sflags);
        return;
    }
    proc->ipc_wait_endpoint = endpoint_id;
    proc->ipc_wait_kind = wait_kind;
    proc->ipc_wait_cancelled = false;
    proc->ipc_waiting = true;
    spin_unlock_irqrestore(&s_sched_lock, sflags);
}

void process_ipc_wake_waiters(uint32_t endpoint_id, uint8_t wait_kind) {
    ipo_reg_t sflags = spin_lock_irqsave(&s_sched_lock);
    if (!batch_active || !batch_procs) {
        spin_unlock_irqrestore(&s_sched_lock, sflags);
        return;
    }
    for (int i = 0; i < batch_proc_count; i++) {
        process_t *proc = batch_procs[i];
        if (!proc) continue;
        if (proc->ipc_waiting && proc->ipc_wait_endpoint == endpoint_id &&
            (wait_kind == 0u || proc->ipc_wait_kind == wait_kind)) {
            proc->ipc_waiting = false;
            proc->ipc_wait_cancelled = false;
            proc->ipc_wait_endpoint = 0u;
            proc->ipc_wait_kind = 0u;
        }
        for (process_thread_t *thread = proc->threads; thread;
             thread = thread->next) {
            if (!thread->ipc_waiting ||
                thread->ipc_wait_endpoint != endpoint_id ||
                (wait_kind != 0u && thread->ipc_wait_kind != wait_kind))
                continue;
            thread->ipc_waiting = false;
            thread->ipc_wait_cancelled = false;
            thread->ipc_wait_endpoint = 0u;
            thread->ipc_wait_kind = 0u;
            if (thread->state == PROCESS_THREAD_BLOCKED)
                thread->state = PROCESS_THREAD_RUNNABLE;
        }
    }
    spin_unlock_irqrestore(&s_sched_lock, sflags);
}

void process_ipc_cancel_batch_waiters(void) {
    if (!batch_active || !batch_procs) return;
    for (int i = 0; i < batch_proc_count; i++) {
        process_t *proc = batch_procs[i];
        if (!proc || !proc->is_running) continue;
        if (proc->ipc_waiting) {
            proc->ipc_waiting = false;
            proc->ipc_wait_cancelled = true;
            proc->ipc_wait_endpoint = 0u;
            proc->ipc_wait_kind = 0u;
        }
        for (process_thread_t *thread = proc->threads; thread;
             thread = thread->next) {
            if (!thread->ipc_waiting) continue;
            thread->ipc_waiting = false;
            thread->ipc_wait_cancelled = true;
            thread->ipc_wait_endpoint = 0u;
            thread->ipc_wait_kind = 0u;
            if (thread->state == PROCESS_THREAD_BLOCKED)
                thread->state = PROCESS_THREAD_RUNNABLE;
        }
    }
}

bool process_ipc_consume_wait_cancelled(void) {
    process_t *proc = process_cur_slot();
    if (!proc) return false;
    if (proc->current_thread && proc->current_thread->ipc_wait_cancelled) {
        proc->current_thread->ipc_wait_cancelled = false;
        return true;
    }
    if (!proc->ipc_wait_cancelled) return false;
    proc->ipc_wait_cancelled = false;
    return true;
}

bool process_is_active_or_has_windows(process_t *p) {
    if (!p) return false;
    if (p->is_running) return true;
    if (p->is_wm_app) {
        if (p->completed_and_acknowledged) return false;
        return (p->pid != 0 && wm_has_windows_for_pid(p->pid));
    }
    if (p->wants_graphics) {
        return false;
    }
    if (process_get_separate_windows()) {
        if (p->text_vram_backup != NULL && !p->completed_and_acknowledged) {
            if (batch_active && batch_procs) {
                bool ws_had_closed_wm = false;
                bool ws_has_open_wm = false;
                for (int i = 0; i < batch_proc_count; i++) {
                    process_t *other = batch_procs[i];
                    if (other && other != p && other->window_id == p->window_id && other->is_wm_app) {
                        if (other->is_running || (other->pid != 0 && wm_has_windows_for_pid(other->pid))) {
                            ws_has_open_wm = true;
                        } else if (other->completed_and_acknowledged) {
                            ws_had_closed_wm = true;
                        }
                    }
                }
                if (ws_had_closed_wm && !ws_has_open_wm) {
                    p->completed_and_acknowledged = true;
                    return false;
                }
            }
            return true;
        }
    }
    return false;
}

static bool process_proc_wants_active_gfx(const process_t *p) {
    if (!p) return false;
    if (p->is_wm_app) {
        return p->wants_graphics &&
               wm_session_active() &&
               (wm_has_windows_for_pid(p->pid) || p == process_get_current());
    }
    return p->wants_graphics;
}

static process_t *pick_workspace_active_proc(int wid) {
    if (!batch_active || !batch_procs) return NULL;
    for (int i = 0; i < batch_proc_count; i++) {
        process_t *p = batch_procs[i];
        if (p && p->window_id == wid && process_proc_wants_active_gfx(p) && process_is_active_or_has_windows(p)) {
            return p;
        }
    }
    for (int i = 0; i < batch_proc_count; i++) {
        process_t *p = batch_procs[i];
        if (p && p->window_id == wid && p->is_running) {
            return p;
        }
    }
    for (int i = 0; i < batch_proc_count; i++) {
        process_t *p = batch_procs[i];
        if (p && p->window_id == wid && process_is_active_or_has_windows(p)) {
            return p;
        }
    }
    return NULL;
}

static bool workspace_has_wm_app(int wid) {
    if (!batch_active || !batch_procs) return false;
    for (int i = 0; i < batch_proc_count; i++) {
        process_t *p = batch_procs[i];
        if (p && p->window_id == wid && p->is_wm_app &&
            process_proc_wants_active_gfx(p) && process_is_active_or_has_windows(p)) {
            return true;
        }
    }
    return false;
}

static bool workspace_has_wm_or_bridge(int wid) {
    return workspace_has_wm_app(wid);
}

int process_workspace_get_proc_count(int wid) {
    int cnt = 0;
    if (batch_active && batch_procs) {
        for (int i = 0; i < batch_proc_count; i++) {
            process_t *p = batch_procs[i];
            if (p && p->window_id == wid &&
                (p->is_running || process_is_active_or_has_windows(p))) {
                cnt++;
            }
        }
        return cnt;
    }
    process_t *curp = process_cur_slot();
    if (curp && curp->window_id == wid && curp->is_running) {
        return 1;
    }
    return 0;
}

static bool workspace_wants_graphics(int wid) {
    if (!batch_active || !batch_procs) return false;
    for (int i = 0; i < batch_proc_count; i++) {
        process_t *p = batch_procs[i];
        if (p && p->window_id == wid && process_proc_wants_active_gfx(p) && process_is_active_or_has_windows(p)) {
            return true;
        }
    }
    return false;
}

process_t *process_get_displayed_foreground(void) {
    process_shared_ctx_t *ctx = process_get_shared_context();
    if (ctx && ctx->magic == PROCESS_SHARED_MAGIC && ctx->batch_active) {
        if (ctx->batch_displayed_fg && process_is_active_or_has_windows(ctx->batch_displayed_fg)) {
            return ctx->batch_displayed_fg;
        }
        if (ctx->batch_displayed_fg) {
            process_t *alt = pick_workspace_active_proc(ctx->batch_displayed_fg->window_id);
            if (alt) return alt;
        }
    }
    if (batch_active && batch_displayed_fg && process_is_active_or_has_windows(batch_displayed_fg)) {
        return batch_displayed_fg;
    }
    if (batch_active && batch_displayed_fg) {
        process_t *alt = pick_workspace_active_proc(batch_displayed_fg->window_id);
        if (alt) return alt;
    }
    return process_get_foreground();
}

process_t *process_get_foreground(void) {
    process_shared_ctx_t *ctx = process_get_shared_context();
    if (ctx && ctx->magic == PROCESS_SHARED_MAGIC) {
        if (!ctx->batch_active) {
            return ctx->current_process ? ctx->current_process : process_cur_slot();
        }
        if (ctx->batch_foreground_proc && process_is_active_or_has_windows(ctx->batch_foreground_proc)) {
            if (!ctx->batch_foreground_proc->is_running && !ctx->batch_foreground_proc->is_wm_app) {
                process_t *alt = pick_workspace_active_proc(ctx->batch_foreground_proc->window_id);
                if (alt) return alt;
            }
            return ctx->batch_foreground_proc;
        }
        if (ctx->batch_foreground_proc) {
            process_t *alt = pick_workspace_active_proc(ctx->batch_foreground_proc->window_id);
            if (alt) return alt;
        }
    }
    if (!batch_active) {
        return process_cur_slot();
    }
    if (batch_foreground_proc && process_is_active_or_has_windows(batch_foreground_proc)) {
        if (!batch_foreground_proc->is_running && !batch_foreground_proc->is_wm_app) {
            process_t *alt = pick_workspace_active_proc(batch_foreground_proc->window_id);
            if (alt) return alt;
        }
        return batch_foreground_proc;
    }
    if (batch_foreground_proc) {
        process_t *alt = pick_workspace_active_proc(batch_foreground_proc->window_id);
        if (alt) return alt;
    }
    for (int i = 0; i < batch_proc_count; i++) {
        if (batch_procs && batch_procs[i] && process_is_active_or_has_windows(batch_procs[i])) {
            return pick_workspace_active_proc(batch_procs[i]->window_id);
        }
    }
    return NULL;
}

static volatile int s_ws_switch_depth = 0;
static volatile uint32_t s_ws_lock_owner_cpu = 0xFFFFFFFFu;
static volatile int32_t  s_ws_lock_depth = 0;

static void ws_switch_lock(void) {
    wm_acquire_lock();
    for (;;) {
        ipo_reg_t flags = irq_save();
        uint32_t cpu = smp_get_current_cpu_id();
        if (__atomic_load_n(&s_ws_lock_owner_cpu, __ATOMIC_ACQUIRE) == cpu) {
            __atomic_add_fetch(&s_ws_lock_depth, 1, __ATOMIC_RELAXED);
            irq_restore(flags);
            return;
        }
        uint32_t expected = 0xFFFFFFFFu;
        if (__atomic_compare_exchange_n(&s_ws_lock_owner_cpu, &expected, cpu,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&s_ws_lock_depth, 1, __ATOMIC_RELEASE);
            smp_preempt_disable();
            irq_restore(flags);
            return;
        }
        irq_restore(flags);
        arch_cpu_pause();
    }
}

static void ws_switch_unlock(void) {
    ipo_reg_t flags = irq_save();
    uint32_t cpu = smp_get_current_cpu_id();
    if (__atomic_load_n(&s_ws_lock_owner_cpu, __ATOMIC_ACQUIRE) == cpu) {
        int32_t depth = __atomic_sub_fetch(&s_ws_lock_depth, 1, __ATOMIC_ACQ_REL);
        if (depth <= 0) {
            __atomic_store_n(&s_ws_lock_depth, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_ws_lock_owner_cpu, 0xFFFFFFFFu, __ATOMIC_RELEASE);
            smp_preempt_enable();
        }
    }
    irq_restore(flags);
    wm_release_lock();
}

static void ws_switch_force_unlock_self(void) {
    ipo_reg_t flags = irq_save();
    uint32_t cpu = smp_get_current_cpu_id();
    if (__atomic_load_n(&s_ws_lock_owner_cpu, __ATOMIC_ACQUIRE) == cpu) {
        bool was_locked = (__atomic_load_n(&s_ws_lock_depth, __ATOMIC_ACQUIRE) > 0);
        __atomic_store_n(&s_ws_lock_depth, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s_ws_lock_owner_cpu, 0xFFFFFFFFu, __ATOMIC_RELEASE);
        if (was_locked) {
            smp_preempt_enable();
        }
    }
    irq_restore(flags);
}

bool process_in_ws_switch(void) {
    return __atomic_load_n(&s_ws_switch_depth, __ATOMIC_ACQUIRE) > 0;
}

static void process_switch_workspace_screen_impl(process_t *old_fg, process_t *new_fg) {
    if (old_fg == new_fg) return;
    if (!process_get_separate_windows()) return;

    process_shared_ctx_t *ctx = process_get_shared_context();

    /* Same workspace shares screen state; skip mode switch and VRAM swap. */
    if (old_fg && new_fg && old_fg->window_id == new_fg->window_id) {
        batch_foreground_proc = new_fg;
        batch_displayed_fg = new_fg;
        if (ctx && ctx->magic == PROCESS_SHARED_MAGIC) {
            ctx->batch_foreground_proc = new_fg;
            ctx->batch_displayed_fg = new_fg;
        }
        process_sync_shared_context_ex(true);
        if (wm_session_active() && (new_fg->is_wm_app || workspace_has_wm_or_bridge(new_fg->window_id))) {
            wm_focus_window_for_pid(new_fg->pid);
            wm_invalidate_all();
        }
        return;
    }

    serial_printf("[proc] switch_workspace_screen: %s -> %s\n",
                  old_fg ? old_fg->name : "none",
                  new_fg ? new_fg->name : "none");

    /* Save outgoing screen state before flipping batch_displayed_fg or VGA mode */
    bool published_under_lock = false;
    if (old_fg && !old_fg->completed_and_acknowledged) {
        bool old_uses_wm = old_fg->is_wm_app ||
                           workspace_has_wm_or_bridge(old_fg->window_id);
        if (old_uses_wm || old_fg->wants_graphics || workspace_wants_graphics(old_fg->window_id)) {
            if (!old_uses_wm && vga_is_graphics_mode() && !vbe_bga_is_enabled()) {
                int hw_w = vga_gfx_get_mode13h_width();
                int hw_h = vga_gfx_get_mode13h_height();
                if (hw_w > 0 && hw_h > 0 && (size_t)hw_w <= SIZE_MAX / (size_t)hw_h) {
                    size_t hw_sz = (size_t)hw_w * (size_t)hw_h;
                    if (!old_fg->gfx_vram_backup ||
                        old_fg->gfx_vram_backup_w != hw_w ||
                        old_fg->gfx_vram_backup_h != hw_h) {
                        uint8_t *nb = (uint8_t *)krealloc(old_fg->gfx_vram_backup, hw_sz);
                        if (nb) {
                            old_fg->gfx_vram_backup = nb;
                            old_fg->gfx_vram_backup_w = hw_w;
                            old_fg->gfx_vram_backup_h = hw_h;
                        }
                    }
                    if (old_fg->gfx_vram_backup &&
                        old_fg->gfx_vram_backup_w == hw_w &&
                        old_fg->gfx_vram_backup_h == hw_h) {
                        memcpy(old_fg->gfx_vram_backup, (const void *)VGA_GFX_VRAM_ADDR, hw_sz);
                    }
                }
                if (!old_fg->gfx_palette_backup) {
                    old_fg->gfx_palette_backup = (uint8_t *)kmalloc(768);
                }
                if (old_fg->gfx_palette_backup) {
                    for (int i = 0; i < 256; i++) {
                        outb(0x3C7, (uint8_t)i);
                        old_fg->gfx_palette_backup[i * 3 + 0] = inb(0x3C9);
                        old_fg->gfx_palette_backup[i * 3 + 1] = inb(0x3C9);
                        old_fg->gfx_palette_backup[i * 3 + 2] = inb(0x3C9);
                    }
                }
            }
            process_sync_workspace_text_state(old_fg);
        } else if (!vga_is_graphics_mode()) {
            ipo_reg_t out_flags = putchar_acquire_lock();
            if (!vga_is_graphics_mode()) {
                if (old_fg->scroll_bottom_count > 0) {
                    terminal_return_to_present();
                }
                if (old_fg->text_vram_backup) {
                    memcpy(old_fg->text_vram_backup, (const void *)VGA_MEMORY, (size_t)VGA_WIDTH * (size_t)VGA_HEIGHT * sizeof(uint16_t));
                    old_fg->text_cursor_pos = vga_get_cursor_position();
                    old_fg->text_cursor_visible = vga_is_cursor_visible();
                    process_sync_workspace_text_state(old_fg);
                }
            }
            batch_foreground_proc = new_fg;
            batch_displayed_fg = new_fg;
            if (ctx && ctx->magic == PROCESS_SHARED_MAGIC) {
                ctx->batch_foreground_proc = new_fg;
                ctx->batch_displayed_fg = new_fg;
            }
            published_under_lock = true;
            putchar_release_lock(out_flags);
        }
    }

    if (!published_under_lock) {
        batch_foreground_proc = new_fg;
        batch_displayed_fg = new_fg;
        if (ctx && ctx->magic == PROCESS_SHARED_MAGIC) {
            ctx->batch_foreground_proc = new_fg;
            ctx->batch_displayed_fg = new_fg;
        }
    }
    process_sync_shared_context_ex(true);

    keyboard_reset_for_ws_switch();

    /* Restore incoming screen state */
    if (new_fg == NULL) {
        keyboard_set_app_input_mode(false);
        if (process_wm_has_focus()) {
            vga_set_mode_13h_hardware();
            vga_gfx_init_default_palette();
            mouse_set_bounds_from_display();
            wm_invalidate_all();
        } else if (vga_is_graphics_mode()) {
            vga_set_mode_text_hardware();
            dynamic_keymap_reapply_fonts();
            mouse_set_bounds_from_display();
        }
    } else {
        new_fg->waiting_for_input = false;
        keyboard_set_app_input_mode(true);
        bool wm_view_active = batch_separate_windows
            ? (workspace_has_wm_or_bridge(new_fg->window_id) ||
               (new_fg->is_wm_app && process_proc_wants_active_gfx(new_fg)))
            : process_wm_has_focus();
        bool raw_gfx_view = !wm_view_active &&
            (batch_separate_windows
                ? (!new_fg->is_wm_app && (new_fg->wants_graphics || workspace_wants_graphics(new_fg->window_id)))
                : (!batch_shared_console_view && !new_fg->is_wm_app && new_fg->wants_graphics));
        if (wm_view_active) {
            vga_set_mode_13h_hardware();
            vga_gfx_init_default_palette();
            mouse_set_bounds_from_display();
            wm_focus_window_for_pid(new_fg->pid);
            wm_invalidate_all();
            wm_compositor_tick();
        } else if (raw_gfx_view) {
            vga_set_mode_13h_hardware();
            vga_gfx_restore_palette(new_fg->gfx_palette_backup);
            mouse_set_bounds_from_display();
            if (new_fg->gfx_vram_backup &&
                new_fg->gfx_vram_backup_w > 0 &&
                new_fg->gfx_vram_backup_h > 0) {
                vga_gfx_blit_hardware(new_fg->gfx_vram_backup, true,
                                      new_fg->gfx_vram_backup_w,
                                      new_fg->gfx_vram_backup_h);
            }
        } else {
            if (vga_is_graphics_mode()) {
                vga_set_mode_text_hardware();
                dynamic_keymap_reapply_fonts();
                mouse_set_bounds_from_display();
            }
            if (new_fg->text_vram_backup) {
                ipo_reg_t out_flags = putchar_acquire_lock();
                memcpy((void *)VGA_MEMORY, new_fg->text_vram_backup, (size_t)VGA_WIDTH * (size_t)VGA_HEIGHT * sizeof(uint16_t));
                vga_set_cursor(new_fg->text_cursor_pos);
                if (new_fg->text_cursor_visible) {
                    vga_show_cursor();
                } else {
                    vga_hide_cursor();
                }
                putchar_release_lock(out_flags);
            }
        }
    }

}

static void process_switch_workspace_screen(process_t *old_fg, process_t *new_fg) {
    if (old_fg == new_fg || !process_get_separate_windows()) return;
    ws_switch_lock();
    __atomic_add_fetch(&s_ws_switch_depth, 1, __ATOMIC_ACQ_REL);
    process_switch_workspace_screen_impl(old_fg, new_fg);
    __atomic_sub_fetch(&s_ws_switch_depth, 1, __ATOMIC_ACQ_REL);
    ws_switch_unlock();
}

void process_set_foreground(process_t *proc) {
    if (!proc) return;
    ws_switch_lock();
    if (process_is_batch_active()) {
        for (int i = 0; i < batch_proc_count; i++) {
            if (batch_procs && batch_procs[i] == proc) {
                batch_current_idx = i;
                proc->waiting_for_input = false;
                break;
            }
        }
        if (process_get_separate_windows()) {
            process_shared_ctx_t *ctx = process_get_shared_context();
            process_t *cur_disp = (ctx && ctx->magic == PROCESS_SHARED_MAGIC && ctx->batch_displayed_fg)
                                  ? ctx->batch_displayed_fg : batch_displayed_fg;
            if (cur_disp != proc) {
                __atomic_add_fetch(&s_ws_switch_depth, 1, __ATOMIC_ACQ_REL);
                process_switch_workspace_screen_impl(cur_disp, proc);
                __atomic_sub_fetch(&s_ws_switch_depth, 1, __ATOMIC_ACQ_REL);
            } else {
                batch_foreground_proc = proc;
                process_sync_shared_context_ex(true);
            }
        } else {
            batch_foreground_proc = proc;
            process_sync_shared_context_ex(true);
        }
    } else {
        batch_foreground_proc = proc;
        process_sync_shared_context_ex(true);
    }
    ws_switch_unlock();
}

bool process_is_batch_active(void) {
    process_shared_ctx_t *ctx = process_get_shared_context();
    if (ctx && ctx->magic == PROCESS_SHARED_MAGIC) {
        return ctx->batch_active;
    }
    return batch_active;
}

bool process_get_separate_windows(void) {
    process_shared_ctx_t *ctx = process_get_shared_context();
    if (ctx && ctx->magic == PROCESS_SHARED_MAGIC) {
        return ctx->batch_active ? ctx->batch_separate_windows : false;
    }
    return batch_active ? batch_separate_windows : false;
}

void process_init_text_screen(process_t *proc) {
    if (!proc) return;
    size_t vga_w = (size_t)VGA_WIDTH;
    size_t vga_h = (size_t)VGA_HEIGHT;
    size_t cells = vga_w * vga_h;
    if (!proc->text_vram_backup) {
        proc->text_vram_backup = (uint16_t *)kmalloc(cells * sizeof(uint16_t));
    }
    if (!proc->text_vram_backup) return;

    if (!proc->scroll_top_buffer) {
        proc->scroll_top_capacity = 128;
        proc->scroll_top_buffer = (uint16_t *)kmalloc((size_t)proc->scroll_top_capacity * vga_w * sizeof(uint16_t));
        if (proc->scroll_top_buffer) {
            for (size_t i = 0; i < (size_t)proc->scroll_top_capacity * vga_w; i++) {
                proc->scroll_top_buffer[i] = 0x0720;
            }
        }
    }
    if (!proc->scroll_bottom_buffer) {
        proc->scroll_bottom_capacity = 128;
        proc->scroll_bottom_buffer = (uint16_t *)kmalloc((size_t)proc->scroll_bottom_capacity * vga_w * sizeof(uint16_t));
        if (proc->scroll_bottom_buffer) {
            for (size_t i = 0; i < (size_t)proc->scroll_bottom_capacity * vga_w; i++) {
                proc->scroll_bottom_buffer[i] = 0x0720;
            }
        }
    }
    proc->scroll_top_count = 0;
    proc->scroll_bottom_count = 0;

    for (size_t i = 0; i < cells; i++) {
        proc->text_vram_backup[i] = 0x0720;
    }

    print_header_row(proc->text_vram_backup, vga_w);

    /* Start below header rows (row 2, col 0) */
    proc->text_cursor_pos = (uint16_t)VGA_START_CURSOR_POSITION;
    proc->text_cursor_visible = true;
}

void process_workspace_auto_scroll(process_t *proc) {
    if (!proc || !proc->text_vram_backup) return;

    uint16_t vga_w = VGA_WIDTH;
    uint16_t top_row = VGA_START_CURSOR_POSITION / vga_w;
    uint16_t terminal_rows = VGA_HEIGHT - top_row;
    uint16_t last_line_start = (top_row + terminal_rows - 1) * vga_w;

    if (proc->scroll_top_count >= proc->scroll_top_capacity &&
        proc->scroll_top_capacity < 2048 &&
        !proc->text_screen_shared &&
        (proc->window_id <= 0 || process_workspace_get_proc_count(proc->window_id) <= 1)) {
        int new_cap = (proc->scroll_top_capacity == 0) ? 128 : (proc->scroll_top_capacity * 2);
        if (new_cap > 2048) new_cap = 2048;
        uint16_t *new_buf = (uint16_t *)krealloc(proc->scroll_top_buffer, (size_t)new_cap * (size_t)vga_w * sizeof(uint16_t));
        if (new_buf) {
            uint16_t blank = (uint16_t)(((uint16_t)0x07u << 8) | ' ');
            for (size_t i = (size_t)proc->scroll_top_capacity * (size_t)vga_w;
                 i < (size_t)new_cap * (size_t)vga_w; i++) {
                new_buf[i] = blank;
            }
            proc->scroll_top_buffer = new_buf;
            proc->scroll_top_capacity = new_cap;
        }
    }
    if (proc->scroll_top_buffer && proc->scroll_top_capacity > 0) {
        if (proc->scroll_top_count < proc->scroll_top_capacity) {
            memcpy(&proc->scroll_top_buffer[(size_t)proc->scroll_top_count * (size_t)vga_w],
                   &proc->text_vram_backup[(size_t)top_row * (size_t)vga_w],
                   (size_t)vga_w * sizeof(uint16_t));
            proc->scroll_top_count++;
        } else {
            /* Buffer full: evict oldest row and store newest row at tail */
            if (proc->scroll_top_capacity > 1) {
                memmove(proc->scroll_top_buffer,
                        proc->scroll_top_buffer + (size_t)vga_w,
                        (size_t)(proc->scroll_top_capacity - 1) * (size_t)vga_w * sizeof(uint16_t));
            }
            memcpy(&proc->scroll_top_buffer[(size_t)(proc->scroll_top_capacity - 1) * (size_t)vga_w],
                   &proc->text_vram_backup[(size_t)top_row * (size_t)vga_w],
                   (size_t)vga_w * sizeof(uint16_t));
        }
    }
    proc->scroll_bottom_count = 0;

    for (uint16_t r = top_row; r < top_row + terminal_rows - 1; r++) {
        memcpy((void *)&proc->text_vram_backup[(size_t)r * (size_t)vga_w],
               (const void *)&proc->text_vram_backup[(size_t)(r + 1) * (size_t)vga_w],
               (size_t)vga_w * sizeof(uint16_t));
    }
    for (uint16_t col = 0; col < vga_w; col++) {
        proc->text_vram_backup[last_line_start + col] = 0x0720;
    }
    process_sync_workspace_text_state(proc);
}

void process_sync_workspace_text_state(process_t *proc) {
    if (!proc || !batch_active || !batch_procs) return;
    for (int i = 0; i < batch_proc_count; i++) {
        process_t *other = batch_procs[i];
        if (other && other != proc && other->window_id == proc->window_id) {
            if (proc->text_vram_backup && other->text_vram_backup == proc->text_vram_backup) {
                other->text_cursor_pos = proc->text_cursor_pos;
                other->text_cursor_visible = proc->text_cursor_visible;
                other->scroll_top_buffer = proc->scroll_top_buffer;
                other->scroll_top_count = proc->scroll_top_count;
                other->scroll_top_capacity = proc->scroll_top_capacity;
                other->scroll_bottom_buffer = proc->scroll_bottom_buffer;
                other->scroll_bottom_count = proc->scroll_bottom_count;
                other->scroll_bottom_capacity = proc->scroll_bottom_capacity;
            }
        }
    }
}

static volatile bool s_batch_user_selected_ws = false;

static void process_switch_foreground_step_impl(int step) {
    if (!batch_active || batch_proc_count <= 1) return;
    if (!batch_separate_windows) {
        if (!wm_session_active() || !process_batch_has_terminal_procs()) {
            return;
        }
        keyboard_flush_hardware();
        keyboard_flush_queue();
        keyboard_flush_app_queue();
        batch_shared_console_view = !batch_shared_console_view;
        if (batch_shared_console_view) {
            if (vga_is_graphics_mode()) {
                vga_set_mode_text_hardware();
            }
            dynamic_keymap_reapply_fonts();
            mouse_set_bounds_from_display();
        } else {
            if (!vga_is_graphics_mode()) {
                vga_set_mode_13h_hardware();
            }
            vga_gfx_init_default_palette();
            mouse_set_bounds_from_display();
            wm_invalidate_all();
        }
        process_sync_shared_context_ex(true);
        return;
    }
    process_t *cur_fg = process_get_foreground();

    int *unique_wins = (int *)kmalloc((size_t)batch_proc_count * sizeof(int));
    if (!unique_wins) return;
    int unique_count = 0;
    for (int i = 0; i < batch_proc_count; i++) {
        if (batch_procs && batch_procs[i] && process_is_active_or_has_windows(batch_procs[i])) {
            int wid = batch_procs[i]->window_id;
            bool exists = false;
            for (int u = 0; u < unique_count; u++) {
                if (unique_wins[u] == wid) {
                    exists = true;
                    break;
                }
            }
            if (!exists) {
                unique_wins[unique_count++] = wid;
            }
        }
    }

    if (unique_count <= 1) {
        kfree(unique_wins);
        return;
    }

    int cur_wid = cur_fg ? cur_fg->window_id : unique_wins[0];
    int cur_win_idx = 0;
    for (int u = 0; u < unique_count; u++) {
        if (unique_wins[u] == cur_wid) {
            cur_win_idx = u;
            break;
        }
    }

    int target_idx = ((cur_win_idx + step) % unique_count + unique_count) % unique_count;
    int target_wid = unique_wins[target_idx];
    kfree(unique_wins);

    process_t *target_proc = pick_workspace_active_proc(target_wid);
    if (!target_proc) return;

    serial_printf("[proc] switch_fg(%+d): %s -> %s (win %d -> %d)\n",
        step,
        cur_fg ? cur_fg->name : "none",
        target_proc->name,
        cur_fg ? cur_fg->window_id : 0,
        target_wid);

    __atomic_store_n(&s_batch_user_selected_ws, true, __ATOMIC_RELEASE);
    process_set_foreground(target_proc);
    if (wm_session_active() && (!process_get_separate_windows() || target_proc->is_wm_app || workspace_has_wm_app(target_wid))) {
        wm_focus_window_for_pid(target_proc->pid);
        wm_invalidate_all();
    }
}

static void process_switch_foreground_step(int step) {
    if (!batch_active || batch_proc_count <= 1) return;
    ws_switch_lock();
    __atomic_add_fetch(&s_ws_switch_depth, 1, __ATOMIC_ACQ_REL);
    process_switch_foreground_step_impl(step);
    __atomic_sub_fetch(&s_ws_switch_depth, 1, __ATOMIC_ACQ_REL);
    ws_switch_unlock();
    process_yield_kernel();
}

static volatile int s_pending_ws_switch_step = 0;

void process_maybe_auto_focus_gfx(process_t *proc) {
    if (!proc || !batch_active || !batch_separate_windows) {
        return;
    }
    ws_switch_lock();
    process_t *fg = process_get_foreground();
    if (!fg) {
        process_set_foreground(proc);
        ws_switch_unlock();
        return;
    }
    if (__atomic_load_n(&s_batch_user_selected_ws, __ATOMIC_ACQUIRE)) {
        ws_switch_unlock();
        return;
    }
    if (proc->window_id != fg->window_id &&
        !process_proc_wants_active_gfx(fg) &&
        !workspace_wants_graphics(fg->window_id)) {
        process_set_foreground(proc);
    }
    ws_switch_unlock();
}

void process_request_ws_switch(int step) {
    if (step == 0) return;
    __atomic_fetch_add(&s_pending_ws_switch_step, step, __ATOMIC_SEQ_CST);
}

bool process_has_pending_ws_switch(void) {
    return __atomic_load_n(&s_pending_ws_switch_step, __ATOMIC_ACQUIRE) != 0;
}

void process_service_pending_ws_switch(void) {
    if (process_in_ws_switch()) return;
    int step = __atomic_exchange_n(&s_pending_ws_switch_step, 0, __ATOMIC_SEQ_CST);
    if (step == 0) return;
    if (!batch_active || batch_proc_count <= 1) return;
    while (step > 0) {
        process_switch_foreground_step(1);
        step--;
    }
    while (step < 0) {
        process_switch_foreground_step(-1);
        step++;
    }
    process_t *nfg = process_get_foreground();
    if (process_wm_has_focus() && nfg && (nfg->is_wm_app || !process_get_separate_windows())) {
        wm_focus_window_for_pid(nfg->pid);
        wm_invalidate_all();
    }
}

bool process_is_interrupted_for(const process_t *p) {
    if (!system_is_interrupted_raw()) {
        return false;
    }
    if (!p) {
        return true;
    }
    bool app_wants_ctrl_c = (p->hotkey_mode & IPO_HOTKEY_MODE_INCLUDE_CTRL_C) != 0u;
    if (!app_wants_ctrl_c && (p->is_wm_app || p->wants_graphics)) {
        return false;
    }
    if (batch_active) {
        process_t *fg = process_get_foreground();
        if (batch_separate_windows) {
            if (!fg || p->window_id != fg->window_id) {
                return false;
            }
            if (!app_wants_ctrl_c &&
                (vga_is_graphics_mode() ||
                 process_proc_wants_active_gfx(fg) ||
                 workspace_wants_graphics(fg->window_id))) {
                return false;
            }
        } else if (!app_wants_ctrl_c && fg &&
                   (process_wm_has_focus() || vga_is_graphics_mode() ||
                    (!batch_shared_console_view &&
                     (process_proc_wants_active_gfx(fg) ||
                      workspace_wants_graphics(fg->window_id))))) {
            return false;
        }
    }
    return true;
}

void process_switch_foreground_next(void) {
    process_switch_foreground_step(1);
}

void process_switch_foreground_prev(void) {
    process_switch_foreground_step(-1);
}

void process_switch_foreground_to_workspace(int target_wid) {
    if (!batch_active || batch_proc_count <= 1) return;
    if (!batch_separate_windows) return;

    ws_switch_lock();
    process_t *cur_fg = process_get_foreground();
    if (cur_fg && cur_fg->window_id == target_wid) {
        ws_switch_unlock();
        return;
    }

    process_t *target_proc = pick_workspace_active_proc(target_wid);
    if (!target_proc) {
        ws_switch_unlock();
        return;
    }

    serial_printf("[proc] switch_to_workspace: %s (win %d) -> %s (win %d)\n",
        cur_fg ? cur_fg->name : "none",
        cur_fg ? cur_fg->window_id : 0,
        target_proc->name,
        target_wid);

    __atomic_add_fetch(&s_ws_switch_depth, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&s_batch_user_selected_ws, true, __ATOMIC_RELEASE);
    process_set_foreground(target_proc);
    if (wm_session_active() && (!process_get_separate_windows() || target_proc->is_wm_app || workspace_has_wm_app(target_wid))) {
        wm_focus_window_for_pid(target_proc->pid);
        wm_invalidate_all();
    }
    __atomic_sub_fetch(&s_ws_switch_depth, 1, __ATOMIC_ACQ_REL);
    ws_switch_unlock();
    process_yield_kernel();
}

bool process_batch_has_terminal_procs(void) {
    if (!batch_active || !batch_procs || batch_proc_count <= 0) {
        return false;
    }
    for (int i = 0; i < batch_proc_count; i++) {
        process_t *p = batch_procs[i];
        if (p && !p->is_wm_app && !p->wants_graphics) {
            return true;
        }
    }
    return false;
}

bool process_get_batch_wm_was_active(void) {
    return batch_wm_was_active;
}

bool process_wm_has_focus(void) {
    if (!wm_session_active()) {
        return false;
    }
    if (!batch_active) {
        return true;
    }
    if (batch_separate_windows) {
        process_t *fg = process_get_displayed_foreground();
        if (!fg) fg = process_get_foreground();
        if (!fg) {
            return vga_is_graphics_mode();
        }
        return (workspace_has_wm_or_bridge(fg->window_id) ||
                (fg->is_wm_app && process_proc_wants_active_gfx(fg)));
    }
    return !batch_shared_console_view;
}

void process_on_wm_window_created(process_t *owner) {
    if (!batch_active) {
        return;
    }
    if (!batch_separate_windows) {
        batch_shared_console_view = false;
        return;
    }
    if (owner) {
        process_maybe_auto_focus_gfx(owner);
    }
}

bool process_batch_has_live_work(void) {
    if (!batch_active || !batch_procs || batch_proc_count <= 0) {
        return false;
    }
    for (int i = 0; i < batch_proc_count; i++) {
        process_t *p = batch_procs[i];
        if (!p) continue;
        if (p->is_running || p->async_task_count > 0) {
            return true;
        }
        if (p->is_wm_app && !p->completed_and_acknowledged &&
            p->pid != 0 && wm_has_windows_for_pid(p->pid)) {
            return true;
        }
    }
    return false;
}

void process_on_wm_windows_empty(void) {
    batch_shared_console_view = false;
    if (!batch_active) {
        return;
    }
    process_t *fg = process_get_foreground();
    if (!batch_separate_windows) {
        if (fg && !fg->is_wm_app && !fg->wants_graphics && fg->is_running) {
            return;
        }
        if (batch_procs) {
            for (int i = 0; i < batch_proc_count; i++) {
                process_t *p = batch_procs[i];
                if (p && p->is_running && !p->is_wm_app && !p->wants_graphics && p->waiting_for_input) {
                    process_set_foreground(p);
                    return;
                }
            }
            for (int i = 0; i < batch_proc_count; i++) {
                process_t *p = batch_procs[i];
                if (p && p->is_running && !p->is_wm_app && !p->wants_graphics) {
                    process_set_foreground(p);
                    return;
                }
            }
        }
        return;
    }
    if (fg && !fg->is_wm_app && !fg->wants_graphics && process_is_active_or_has_windows(fg)) {
        return;
    }
    if (batch_procs) {
        for (int i = 0; i < batch_proc_count; i++) {
            process_t *p = batch_procs[i];
            if (p && p->is_running && !p->is_wm_app && !p->wants_graphics) {
                process_set_foreground(p);
                return;
            }
        }
        if (process_batch_has_live_work()) {
            /* Under separate workspaces (&) while another process still runs, keep
             * finished text workspaces accessible instead of leaving foreground on a
             * closing WM process. */
            for (int i = 0; i < batch_proc_count; i++) {
                process_t *p = batch_procs[i];
                if (p && !p->is_wm_app && !p->wants_graphics && process_is_active_or_has_windows(p)) {
                    process_set_foreground(p);
                    return;
                }
            }
        } else {
            for (int i = 0; i < batch_proc_count; i++) {
                process_t *p = batch_procs[i];
                if (p && !p->is_running && p->async_task_count == 0 && !p->completed_and_acknowledged) {
                    p->completed_and_acknowledged = true;
                }
            }
        }
    }
}

void process_append_text_output(process_t *proc, const char *str, uint32_t len) {
    if (!proc || !str || len == 0u) {
        return;
    }
    if (len > UINT32_MAX - 1u - proc->text_output_len) {
        return;
    }
    uint32_t needed = proc->text_output_len + len + 1u;
    if (needed > proc->text_output_cap) {
        uint32_t ncap = proc->text_output_cap ? proc->text_output_cap : 256u;
        while (ncap < needed) {
            if (ncap > UINT32_MAX / 2u) {
                ncap = needed;
                break;
            }
            ncap *= 2u;
        }
        char *nb = (char *)krealloc(proc->text_output_buf, (size_t)ncap);
        if (!nb) {
            return;
        }
        proc->text_output_buf = nb;
        proc->text_output_cap = ncap;
    }
    if (proc->text_output_buf && proc->text_output_len + len < proc->text_output_cap) {
        memcpy(proc->text_output_buf + proc->text_output_len, str, len);
        proc->text_output_len += len;
        proc->text_output_buf[proc->text_output_len] = '\0';
    }
}

bool process_is_foreground(void) {
    if (!batch_active || !process_in_process_context()) {
        return true;
    }
    process_t *cur = process_get_current();
    if (batch_separate_windows) {
        process_t *fg = process_get_displayed_foreground();
        if (!fg) fg = process_get_foreground();
        if (!fg || !cur) return true;
        return (cur == fg || cur->window_id == fg->window_id);
    }
    if (process_wm_has_focus()) {
        if (!cur) return false;
        return (cur->is_wm_app || cur->wants_graphics);
    }
    if (cur && (cur->is_wm_app || cur->wants_graphics)) {
        return false;
    }
    return true;
}

void process_yield(void) {
    process_t *curp = process_cur_slot();
    if (curp && curp->demand_loading) {
        process_demand_load_step(curp);
    }
    process_yield_kernel();
}

static char *default_env[] = {
    NULL
};

static char *kstrdup(const char *s) {
    if (!s) return NULL;
    size_t len = strlen(s);
    char *copy = (char *)kmalloc(len + 1);
    if (!copy) return NULL;
    memcpy(copy, s, len + 1);
    return copy;
}

static char *format_uint_dynamic(uint64_t num) {
    uint64_t temp = num;
    size_t len = 0;
    if (temp == 0) len = 1;
    else {
        while (temp > 0) {
            temp /= 10;
            len++;
        }
    }
    char *str = (char*)kmalloc(len + 1);
    if (!str) return NULL;
    str[len] = '\0';
    if (num == 0) {
        str[0] = '0';
        return str;
    }
    for (int j = (int)len - 1; j >= 0; j--) {
        str[j] = '0' + (char)(num % 10);
        num /= 10;
    }
    return str;
}

static char *format_int_dynamic(int64_t val) {
    bool neg = false;
    uint64_t num;
    if (val < 0) {
        neg = true;
        num = (uint64_t)0 - (uint64_t)val;
    } else {
        num = (uint64_t)val;
    }
    uint64_t temp = num;
    size_t len = 0;
    if (temp == 0) len = 1;
    else {
        while (temp > 0) {
            temp /= 10;
            len++;
        }
    }
    if (neg) len++;
    char *str = (char*)kmalloc(len + 1);
    if (!str) return NULL;
    str[len] = '\0';
    if (num == 0) {
        str[0] = '0';
        return str;
    }
    int j = (int)len - 1;
    while (num > 0) {
        str[j--] = '0' + (char)(num % 10);
        num /= 10;
    }
    if (neg) str[0] = '-';
    return str;
}

static char *format_hex_dynamic(uint64_t val) {
    uint64_t temp = val;
    size_t hex_len = 0;
    if (temp == 0) hex_len = 1;
    else {
        while (temp > 0) {
            temp /= 16;
            hex_len++;
        }
    }
    size_t total_len = 2 + hex_len; /* "0x" + hex digits */
    char *str = (char*)kmalloc(total_len + 1);
    if (!str) return NULL;
    str[0] = '0';
    str[1] = 'x';
    str[total_len] = '\0';
    if (val == 0) {
        str[2] = '0';
        return str;
    }
    for (int j = (int)total_len - 1; j >= 2; j--) {
        uint32_t d = (uint32_t)(val % 16);
        str[j] = (d < 10) ? ('0' + d) : ('a' + (d - 10));
        val /= 16;
    }
    return str;
}

static bool is_valid_string_pointer(const void *ptr, uint32_t *out_len) {
    if (out_len) *out_len = 0;
    if (!ptr) return false;
    uint64_t addr = (uint64_t)(uintptr_t)ptr;
    if (addr < 0x1000ULL) return false;

    if (!ipo_syscall_user_buf_ok(ptr, 1u) &&
        (addr > 0xFFFFFFFFULL || !memory_map_is_valid_ram((uint32_t)addr, 1))) {
        return false;
    }

    const uint8_t *s = (const uint8_t *)ptr;
    if (s[0] == '\0') {
        return false;
    }

    uint32_t len = 0;
    for (;;) {
        if (addr > UINT64_MAX - len) {
            return false;
        }
        /* Re-check RAM validity on each 4 KiB page crossing */
        if (len > 0 && ((addr + len) & 0xFFFULL) == 0) {
            uint64_t paddr = addr + len;
            const void *pptr = (const void *)(uintptr_t)paddr;
            if (!ipo_syscall_user_buf_ok(pptr, 1u) &&
                (paddr > 0xFFFFFFFFULL || !memory_map_is_valid_ram((uint32_t)paddr, 1))) {
                return false;
            }
        }

        uint8_t c = s[len];
        if (c == '\0') {
            break;
        }

        if ((c >= 0x20 && c <= 0x7E) || c == '\n' || c == '\r' || c == '\t' || c >= 0x80) {
            if (len == UINT32_MAX) {
                return false;
            }
            len++;
            continue;
        }

        return false;
    }

    if (len > 0 && s[len] == '\0') {
        if (out_len) *out_len = len;
        return true;
    }
    return false;
}

static inline uint8_t struct_read_u8(const uint8_t *p) {
    return *p;
}

static inline int8_t struct_read_i8(const uint8_t *p) {
    return (int8_t)*p;
}

static inline uint16_t struct_read_u16(const uint8_t *p) {
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline int16_t struct_read_i16(const uint8_t *p) {
    int16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint32_t struct_read_u32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline int32_t struct_read_i32(const uint8_t *p) {
    int32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint64_t struct_read_u64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline int64_t struct_read_i64(const uint8_t *p) {
    int64_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static char *format_float_dynamic(uint32_t bits) {
    uint32_t s = (bits >> 31) & 1;
    uint32_t raw_exp = (bits >> 23) & 0xFF;
    uint32_t raw_mant = bits & 0x7FFFFF;

    if (raw_exp == 255) {
        if (raw_mant == 0) return kstrdup(s ? "-Inf" : "+Inf");
        return kstrdup("NaN");
    }
    if (raw_exp == 0 && raw_mant == 0) {
        return kstrdup(s ? "-0.0" : "0.0");
    }

    int32_t exp;
    uint32_t mant;
    if (raw_exp == 0) {
        exp = -126;
        mant = raw_mant;
    } else {
        exp = (int32_t)raw_exp - 127;
        mant = raw_mant | 0x800000;
    }

    int32_t shift = 23 - exp;
    uint64_t int_part = 0;
    uint64_t frac_part = 0;

    if (shift <= 0) {
        int_part = (uint64_t)mant << (-shift);
        frac_part = 0;
    } else if (shift < 32) {
        int_part = mant >> shift;
        uint32_t frac_mask = (1u << shift) - 1u;
        uint64_t frac_raw = mant & frac_mask;
        frac_part = (frac_raw * 1000000ULL) >> shift;
    } else if (shift < 64) {
        int_part = 0;
        frac_part = ((uint64_t)mant * 1000000ULL) >> shift;
    } else {
        int_part = 0;
        frac_part = 0;
    }

    char *frac_str = (char *)kmalloc(32u);
    if (!frac_str) {
        return NULL;
    }
    snprintf(frac_str, 32u, "%06u", (uint32_t)frac_part);
    int flen = (int)strlen(frac_str);
    while (flen > 1 && frac_str[flen - 1] == '0') {
        frac_str[--flen] = '\0';
    }

    size_t out_cap = 32u + (size_t)flen + 4u;
    char *buf = (char *)kmalloc(out_cap);
    if (buf) {
        snprintf(buf, out_cap, "%s%u.%s", s ? "-" : "", (uint32_t)int_part, frac_str);
    }
    kfree(frac_str);
    return buf;
}

static char *format_double_dynamic(uint64_t bits) {
    uint32_t s = (bits >> 63) & 1;
    uint32_t raw_exp = (bits >> 52) & 0x7FF;
    uint64_t raw_mant = bits & 0x000FFFFFFFFFFFFFULL;

    if (raw_exp == 2047) {
        if (raw_mant == 0) return kstrdup(s ? "-Inf" : "+Inf");
        return kstrdup("NaN");
    }
    if (raw_exp == 0 && raw_mant == 0) {
        return kstrdup(s ? "-0.0" : "0.0");
    }

    int32_t exp;
    uint64_t mant;
    if (raw_exp == 0) {
        exp = -1022;
        mant = raw_mant;
    } else {
        exp = (int32_t)raw_exp - 1023;
        mant = raw_mant | 0x0010000000000000ULL;
    }

    int32_t shift = 52 - exp;
    uint64_t int_part = 0;

    size_t frac_cap = 16u;
    char *frac_str = (char *)kmalloc(frac_cap);
    if (!frac_str) {
        return NULL;
    }
    int flen = 0;

    if (shift <= 0) {
        int_part = mant << (-shift);
        frac_str[flen++] = '0';
    } else if (shift < 60) {
        int_part = mant >> shift;
        uint64_t rem = mant & ((1ULL << shift) - 1ULL);
        for (int i = 0; i < 6; i++) {
            rem *= 10ULL;
            uint64_t digit = rem >> shift;
            frac_str[flen++] = '0' + (char)digit;
            rem &= ((1ULL << shift) - 1ULL);
        }
    } else {
        int_part = 0;
        frac_str[flen++] = '0';
    }
    frac_str[flen] = '\0';

    while (flen > 1 && frac_str[flen - 1] == '0') {
        frac_str[--flen] = '\0';
    }

    size_t out_cap = 32u + (size_t)flen + 4u;
    char *buf = (char *)kmalloc(out_cap);
    if (buf) {
        snprintf(buf, out_cap, "%s%llu.%s", s ? "-" : "", (unsigned long long)int_part, frac_str);
    }
    kfree(frac_str);
    return buf;
}

static bool is_entry_struct_return(void *entry_ptr) {
    if (!entry_ptr) return false;
    const uint8_t *code = (const uint8_t *)entry_ptr;
    for (int step = 0; step < 5; step++) {
        if (!memory_map_is_valid_ram((uint32_t)(uintptr_t)code, 5)) {
            return false;
        }
        if (code[0] == 0xE9) {
            int32_t rel = struct_read_i32(code + 1);
            code = code + 5 + rel;
        } else if (code[0] == 0xEB) {
            int8_t rel = (int8_t)code[1];
            code = code + 2 + rel;
        } else {
            break;
        }
    }
    if (!memory_map_is_valid_ram((uint32_t)(uintptr_t)code, 516)) {
        return false;
    }
    for (int i = 0; i < 512; i++) {
        if (code[i] == 0xC2 && code[i + 1] == 0x04 && code[i + 2] == 0x00) {
            return true;
        }
        if (code[i] == 0xC3) {
            if (i + 3 < 512 && code[i + 1] == 0x55 && code[i + 2] == 0x89 && code[i + 3] == 0xE5) {
                return false;
            }
        }
    }
    return false;
}

static inline bool is_char_byte(uint8_t c) {
    return (c >= 0x20 && c <= 0x7E) || (c >= 0x80 && c != 0xDD);
}

static char *format_char_dynamic(uint8_t c) {
    if (c >= 0x20 && c <= 0x7E) {
        char *s = (char *)kmalloc(4);
        if (!s) return NULL;
        s[0] = '\'';
        s[1] = (char)c;
        s[2] = '\'';
        s[3] = '\0';
        return s;
    }
    if ((c >= 0x80 && c <= 0x8F) || c == 0x91) {
        char *s = (char *)kmalloc(5);
        if (!s) return NULL;
        s[0] = '\'';
        s[1] = (char)0xD1;
        s[2] = (char)c;
        s[3] = '\'';
        s[4] = '\0';
        return s;
    }
    if ((c >= 0x90 && c <= 0xBF) || c == 0x81) {
        char *s = (char *)kmalloc(5);
        if (!s) return NULL;
        s[0] = '\'';
        s[1] = (char)0xD0;
        s[2] = (char)c;
        s[3] = '\'';
        s[4] = '\0';
        return s;
    }
    if (c >= 0xE0 && c <= 0xEF) {
        char *s = (char *)kmalloc(5);
        if (!s) return NULL;
        s[0] = '\'';
        s[1] = (char)0xD1;
        s[2] = (char)(c - 0xE0 + 0x80);
        s[3] = '\'';
        s[4] = '\0';
        return s;
    }
    if (c >= 0xC0 && c <= 0xDF) {
        char *s = (char *)kmalloc(5);
        if (!s) return NULL;
        s[0] = '\'';
        s[1] = (char)0xD0;
        s[2] = (char)(c - 0xC0 + 0x90);
        s[3] = '\'';
        s[4] = '\0';
        return s;
    }
    if (c >= 0xF0) {
        char *s = (char *)kmalloc(5);
        if (!s) return NULL;
        s[0] = '\'';
        s[1] = (char)0xD1;
        s[2] = (char)(c - 0xF0 + 0x80);
        s[3] = '\'';
        s[4] = '\0';
        return s;
    }
    if (c == '\0') return kstrdup("'\\0'");
    if (c == '\n') return kstrdup("'\\n'");
    if (c == '\t') return kstrdup("'\\t'");
    if (c == '\r') return kstrdup("'\\r'");
    return format_int_dynamic((int8_t)c);
}

static char *format_char_arg_dynamic(uint8_t c) {
    if (c >= 0x20 && c <= 0x7E) {
        char *s = (char *)kmalloc(2);
        if (!s) return NULL;
        s[0] = (char)c;
        s[1] = '\0';
        return s;
    }
    if ((c >= 0x80 && c <= 0x8F) || c == 0x91) {
        char *s = (char *)kmalloc(3);
        if (!s) return NULL;
        s[0] = (char)0xD1;
        s[1] = (char)c;
        s[2] = '\0';
        return s;
    }
    if ((c >= 0x90 && c <= 0xBF) || c == 0x81) {
        char *s = (char *)kmalloc(3);
        if (!s) return NULL;
        s[0] = (char)0xD0;
        s[1] = (char)c;
        s[2] = '\0';
        return s;
    }
    if (c >= 0xE0 && c <= 0xEF) {
        char *s = (char *)kmalloc(3);
        if (!s) return NULL;
        s[0] = (char)0xD1;
        s[1] = (char)(c - 0xE0 + 0x80);
        s[2] = '\0';
        return s;
    }
    if (c >= 0xC0 && c <= 0xDF) {
        char *s = (char *)kmalloc(3);
        if (!s) return NULL;
        s[0] = (char)0xD0;
        s[1] = (char)(c - 0xC0 + 0x90);
        s[2] = '\0';
        return s;
    }
    if (c >= 0xF0) {
        char *s = (char *)kmalloc(3);
        if (!s) return NULL;
        s[0] = (char)0xD1;
        s[1] = (char)(c - 0xF0 + 0x80);
        s[2] = '\0';
        return s;
    }
    return format_int_dynamic((int8_t)c);
}

static inline bool match_keyword(const char *p, const char *kw, size_t kw_len) {
    if (strncmp(p, kw, kw_len) != 0) return false;
    char next = p[kw_len];
    if ((next >= 'a' && next <= 'z') || (next >= 'A' && next <= 'Z') || (next >= '0' && next <= '9') || next == '_') {
        return false;
    }
    return true;
}

static void format_struct_fields_internal(process_return_value_t *ret_val,
                                          const uint8_t *buf,
                                          uint32_t size,
                                          const char **fmt_ptr,
                                          uint32_t *off_ptr,
                                          uint32_t *bit_off_ptr,
                                          bool is_packed,
                                          int depth) {
    if (!ret_val || !buf || !fmt_ptr || !*fmt_ptr || !off_ptr || !bit_off_ptr) return;

    const char *p = *fmt_ptr;
    bool first_elem = true;

    while (*p && *p != '}' && *p != ']') {
        while (*p == ' ' || *p == '\t' || *p == ',' || *p == ';') p++;
        if (!*p || *p == '}' || *p == ']') break;

        if (match_keyword(p, "packed", 6)) {
            is_packed = true;
            p += 6;
            continue;
        }
        if (*p == '!') {
            is_packed = true;
            p++;
            continue;
        }

        if (*p == '{') {
            p++;
            if (*bit_off_ptr > 0) {
                *off_ptr += (*bit_off_ptr + 7) / 8;
                *bit_off_ptr = 0;
            }
            if (!first_elem) {
                process_return_val_append_str(ret_val, ", ");
            }
            process_return_val_append_str(ret_val, "{ ");
            format_struct_fields_internal(ret_val, buf, size, &p, off_ptr, bit_off_ptr, is_packed, depth + 1);
            process_return_val_append_str(ret_val, " }");
            first_elem = false;
            if (*p == '}') p++;
            /* Skip trailing field name, e.g. "} inner_var;" */
            while (*p == ' ' || *p == '\t') p++;
            if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '_') {
                while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_') p++;
            }
            continue;
        }

        /* Field name prefix ("name: type"); bit-fields have a digit after ':' */
        const char *scan = p;
        while (*scan && *scan != ':' && *scan != ',' && *scan != ';' && *scan != '{' && *scan != '}' && *scan != '[' && *scan != ']') scan++;
        if (*scan == ':') {
            const char *after = scan + 1;
            while (*after == ' ' || *after == '\t') after++;
            if (!(*after >= '0' && *after <= '9')) {
                p = after;
            }
        }

        /* Array count prefix: e.g. [4i] or [16c] */
        uint32_t count = 1;
        bool has_count_prefix = false;
        if (*p == '[') {
            p++;
            has_count_prefix = true;
            uint32_t cnt = 0;
            while (*p >= '0' && *p <= '9') {
                cnt = cnt * 10 + (*p++ - '0');
            }
            if (cnt > 0) count = cnt;
            while (*p == ' ' || *p == '\t') p++;
        }

        if (match_keyword(p, "const", 5)) {
            p += 5;
            while (*p == ' ' || *p == '\t') p++;
        }

        char type_char = '\0';
        uint32_t elem_size = 1;
        uint32_t elem_align = 1;

        if (match_keyword(p, "char", 4)) {
            p += 4;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '*') {
                p++;
                type_char = 's';
                elem_size = 4; elem_align = 4;
            } else {
                type_char = 'c';
                elem_size = 1; elem_align = 1;
            }
        } else if (match_keyword(p, "string", 6) || strncmp(p, "char*", 5) == 0) {
            type_char = 's';
            elem_size = 4; elem_align = 4;
            p += (strncmp(p, "char*", 5) == 0) ? 5 : 6;
        } else if (match_keyword(p, "void", 4) || strncmp(p, "void*", 5) == 0 || match_keyword(p, "ptr", 3) || match_keyword(p, "pointer", 7)) {
            type_char = 'p';
            elem_size = 4; elem_align = 4;
            if (strncmp(p, "void*", 5) == 0) p += 5;
            else if (match_keyword(p, "void", 4)) {
                p += 4;
                while (*p == ' ' || *p == '\t') p++;
                if (*p == '*') p++;
            } else if (match_keyword(p, "pointer", 7)) p += 7;
            else p += 3;
        } else if (match_keyword(p, "int8", 4) || match_keyword(p, "int8_t", 6) || match_keyword(p, "signed char", 11)) {
            type_char = 'b';
            elem_size = 1; elem_align = 1;
            p += match_keyword(p, "int8_t", 6) ? 6 : (match_keyword(p, "int8", 4) ? 4 : 11);
        } else if (match_keyword(p, "uint8", 5) || match_keyword(p, "uint8_t", 7) || match_keyword(p, "unsigned char", 13) || match_keyword(p, "byte", 4)) {
            type_char = 'B';
            elem_size = 1; elem_align = 1;
            p += match_keyword(p, "uint8_t", 7) ? 7 : (match_keyword(p, "uint8", 5) ? 5 : (match_keyword(p, "byte", 4) ? 4 : 13));
        } else if (match_keyword(p, "short", 5) || match_keyword(p, "int16", 5) || match_keyword(p, "int16_t", 7) || match_keyword(p, "signed short", 12)) {
            type_char = 'h';
            elem_size = 2; elem_align = 2;
            p += match_keyword(p, "int16_t", 7) ? 7 : (match_keyword(p, "signed short", 12) ? 12 : 5);
        } else if (match_keyword(p, "ushort", 6) || match_keyword(p, "uint16", 6) || match_keyword(p, "uint16_t", 8) || match_keyword(p, "unsigned short", 14)) {
            type_char = 'H';
            elem_size = 2; elem_align = 2;
            p += match_keyword(p, "unsigned short", 14) ? 14 : (match_keyword(p, "uint16_t", 8) ? 8 : 6);
        } else if (match_keyword(p, "long long", 9) || match_keyword(p, "int64", 5) || match_keyword(p, "int64_t", 7) || match_keyword(p, "signed long long", 16)) {
            type_char = 'q';
            elem_size = 8; elem_align = 4;
            p += match_keyword(p, "signed long long", 16) ? 16 : (match_keyword(p, "long long", 9) ? 9 : (match_keyword(p, "int64_t", 7) ? 7 : 5));
        } else if (match_keyword(p, "ulong long", 10) || match_keyword(p, "unsigned long long", 18) || match_keyword(p, "uint64", 6) || match_keyword(p, "uint64_t", 8)) {
            type_char = 'Q';
            elem_size = 8; elem_align = 4;
            p += match_keyword(p, "unsigned long long", 18) ? 18 : (match_keyword(p, "ulong long", 10) ? 10 : (match_keyword(p, "uint64_t", 8) ? 8 : 6));
        } else if (match_keyword(p, "size_t", 6) || match_keyword(p, "uint32", 6) || match_keyword(p, "uint32_t", 8) || match_keyword(p, "uint", 4) ||
                   match_keyword(p, "unsigned int", 12) || match_keyword(p, "ulong", 5) || match_keyword(p, "unsigned long", 13) || match_keyword(p, "uintptr_t", 9)) {
            type_char = 'u';
            elem_size = 4; elem_align = 4;
            if (match_keyword(p, "unsigned long", 13)) p += 13;
            else if (match_keyword(p, "unsigned int", 12)) p += 12;
            else if (match_keyword(p, "uintptr_t", 9)) p += 9;
            else if (match_keyword(p, "uint32_t", 8)) p += 8;
            else if (match_keyword(p, "size_t", 6) || match_keyword(p, "uint32", 6)) p += 6;
            else if (match_keyword(p, "ulong", 5)) p += 5;
            else p += 4;
        } else if (match_keyword(p, "int32", 5) || match_keyword(p, "int32_t", 7) || match_keyword(p, "int", 3) || match_keyword(p, "signed int", 10) ||
                   match_keyword(p, "long", 4) || match_keyword(p, "signed long", 11) || match_keyword(p, "ptrdiff_t", 9) || match_keyword(p, "intptr_t", 8) || match_keyword(p, "enum", 4)) {
            type_char = 'i';
            elem_size = 4; elem_align = 4;
            if (match_keyword(p, "signed long", 11)) p += 11;
            else if (match_keyword(p, "signed int", 10)) p += 10;
            else if (match_keyword(p, "ptrdiff_t", 9)) p += 9;
            else if (match_keyword(p, "intptr_t", 8)) p += 8;
            else if (match_keyword(p, "int32_t", 7)) p += 7;
            else if (match_keyword(p, "int32", 5)) p += 5;
            else if (match_keyword(p, "long", 4) || match_keyword(p, "enum", 4)) p += 4;
            else p += 3;
        } else if (match_keyword(p, "float", 5)) {
            type_char = 'f';
            elem_size = 4; elem_align = 4;
            p += 5;
        } else if (match_keyword(p, "double", 6)) {
            type_char = 'd';
            elem_size = 8; elem_align = 4;
            p += 6;
        } else if (match_keyword(p, "bool", 4) || match_keyword(p, "_Bool", 5)) {
            type_char = '?';
            elem_size = 1; elem_align = 1;
            p += match_keyword(p, "_Bool", 5) ? 5 : 4;
        } else {
            /* Single character code or custom identifier */
            char ch = *p;
            switch (ch) {
                case 'c': type_char = 'c'; elem_size = 1; elem_align = 1; p++; break;
                case 'b': type_char = 'b'; elem_size = 1; elem_align = 1; p++; break;
                case 'B': type_char = 'B'; elem_size = 1; elem_align = 1; p++; break;
                case '?': type_char = '?'; elem_size = 1; elem_align = 1; p++; break;
                case 'h': type_char = 'h'; elem_size = 2; elem_align = 2; p++; break;
                case 'H': type_char = 'H'; elem_size = 2; elem_align = 2; p++; break;
                case 'i': case 'l': type_char = 'i'; elem_size = 4; elem_align = 4; p++; break;
                case 'u': case 'I': case 'L': type_char = 'u'; elem_size = 4; elem_align = 4; p++; break;
                case 'q': type_char = 'q'; elem_size = 8; elem_align = 4; p++; break;
                case 'Q': type_char = 'Q'; elem_size = 8; elem_align = 4; p++; break;
                case 'f': type_char = 'f'; elem_size = 4; elem_align = 4; p++; break;
                case 'd': type_char = 'd'; elem_size = 8; elem_align = 4; p++; break;
                case 'p': type_char = 'p'; elem_size = 4; elem_align = 4; p++; break;
                case 's': type_char = 's'; elem_size = 4; elem_align = 4; p++; break;
                default: {
                    /* Custom struct or typedef name */
                    while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_') p++;
                    while (*p == ' ' || *p == '\t') p++;
                    if (*p == '*') {
                        p++;
                        type_char = 'p';
                        elem_size = 4; elem_align = 4;
                    } else {
                        type_char = 'i';
                        elem_size = 4; elem_align = 4;
                    }
                    break;
                }
            }
        }

        while (*p == ' ' || *p == '\t') p++;
        if (*p == '*') {
            p++;
            if (type_char != 's') {
                type_char = 'p';
                elem_size = 4;
                elem_align = 4;
            }
        }

        while (*p == ' ' || *p == '\t') p++;
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '_') {
            while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_') p++;
        }

        while (*p == ' ' || *p == '\t') p++;
        if (*p == '[') {
            p++;
            uint32_t cnt = 0;
            while (*p >= '0' && *p <= '9') {
                cnt = cnt * 10 + (*p++ - '0');
            }
            if (cnt > 0) count = cnt;
            while (*p && *p != ']') p++;
            if (*p == ']') p++;
        } else if (has_count_prefix) {
            while (*p && *p != ']') p++;
            if (*p == ']') p++;
        }

        while (*p == ' ' || *p == '\t') p++;
        uint32_t bit_width = 0;
        if (*p == ':') {
            p++;
            while (*p == ' ' || *p == '\t') p++;
            while (*p >= '0' && *p <= '9') {
                bit_width = bit_width * 10 + (*p++ - '0');
            }
        }

        while (*p && *p != ',' && *p != ';' && *p != '}' && *p != ']') p++;
        if (*p == ',' || *p == ';') p++;

        if (is_packed) {
            elem_align = 1;
        }

        if (bit_width > 0) {
            uint32_t bit_off = *bit_off_ptr;
            uint32_t cur_off = *off_ptr;
            if (bit_off == 0 && elem_align > 1 && !is_packed) {
                cur_off = (cur_off + elem_align - 1) & ~(elem_align - 1);
                *off_ptr = cur_off;
            }
            if (cur_off + elem_size <= size) {
                uint64_t container = 0;
                if (elem_size == 1) container = buf[cur_off];
                else if (elem_size == 2) container = struct_read_u16(buf + cur_off);
                else if (elem_size == 8) container = struct_read_u64(buf + cur_off);
                else container = struct_read_u32(buf + cur_off);

                uint64_t val = (container >> bit_off) & ((bit_width >= 64) ? ~0ULL : ((1ULL << bit_width) - 1ULL));
                char *field_str = format_uint_dynamic(val);
                if (field_str) {
                    if (!first_elem) process_return_val_append_str(ret_val, ", ");
                    process_return_val_append_str(ret_val, field_str);
                    process_return_val_add_arg(ret_val, field_str);
                    first_elem = false;
                    kfree(field_str);
                }
                bit_off += bit_width;
                if (bit_off >= elem_size * 8) {
                    *off_ptr = cur_off + elem_size;
                    bit_off = 0;
                }
                *bit_off_ptr = bit_off;
            }
            continue;
        }

        /* Flush partial bit-field byte before byte-aligned fields */
        if (*bit_off_ptr > 0) {
            *off_ptr += (*bit_off_ptr + 7) / 8;
            *bit_off_ptr = 0;
        }

        /* Treat NUL-terminated char[] as a string */
        if (type_char == 'c' && count > 1) {
            uint32_t cur_off = *off_ptr;
            if (elem_align > 1) {
                cur_off = (cur_off + elem_align - 1) & ~(elem_align - 1);
            }
            if (cur_off + count <= size) {
                const char *arr_str = (const char *)(buf + cur_off);
                bool is_str = false;
                for (size_t s_idx = 0; s_idx < count; s_idx++) {
                    if (arr_str[s_idx] == '\0') {
                        is_str = true;
                        break;
                    }
                }
                if (is_str) {
                    if (!first_elem) process_return_val_append_str(ret_val, ", ");
                    process_return_val_append_str(ret_val, "\"");
                    process_return_val_append_str(ret_val, arr_str);
                    process_return_val_append_str(ret_val, "\"");
                    process_return_val_add_arg(ret_val, arr_str);
                    first_elem = false;
                    *off_ptr = cur_off + count;
                    continue;
                }
            }
        }

        bool is_array = (count > 1);
        if (is_array) {
            if (!first_elem) process_return_val_append_str(ret_val, ", ");
            process_return_val_append_str(ret_val, "[ ");
        }

        for (uint32_t idx = 0; idx < count; idx++) {
            uint32_t cur_off = *off_ptr;
            if (elem_align > 1) {
                cur_off = (cur_off + elem_align - 1) & ~(elem_align - 1);
            }
            if (cur_off + elem_size > size) {
                break;
            }

            char *field_str = NULL;
            char *field_arg = NULL;

            switch (type_char) {
                case 'c': {
                    uint8_t c = buf[cur_off];
                    field_str = format_char_dynamic(c);
                    field_arg = format_char_arg_dynamic(c);
                    break;
                }
                case 'b': {
                    int8_t v = (int8_t)buf[cur_off];
                    field_str = format_int_dynamic((int64_t)v);
                    break;
                }
                case 'B': {
                    uint8_t v = buf[cur_off];
                    field_str = format_uint_dynamic((uint64_t)v);
                    break;
                }
                case '?': {
                    uint8_t v = buf[cur_off];
                    field_str = kstrdup(v ? "true" : "false");
                    break;
                }
                case 'h': {
                    int16_t v = struct_read_i16(buf + cur_off);
                    field_str = format_int_dynamic((int64_t)v);
                    break;
                }
                case 'H': {
                    uint16_t v = struct_read_u16(buf + cur_off);
                    field_str = format_uint_dynamic((uint64_t)v);
                    break;
                }
                case 'i': case 'l': {
                    int32_t v = struct_read_i32(buf + cur_off);
                    field_str = format_int_dynamic((int64_t)v);
                    break;
                }
                case 'u': case 'I': case 'L': {
                    uint32_t v = struct_read_u32(buf + cur_off);
                    field_str = format_uint_dynamic((uint64_t)v);
                    break;
                }
                case 'q': {
                    int64_t v = struct_read_i64(buf + cur_off);
                    field_str = format_int_dynamic(v);
                    break;
                }
                case 'Q': {
                    uint64_t v = struct_read_u64(buf + cur_off);
                    field_str = format_uint_dynamic(v);
                    break;
                }
                case 'f': {
                    uint32_t bits = struct_read_u32(buf + cur_off);
                    field_str = format_float_dynamic(bits);
                    break;
                }
                case 'd': {
                    uint64_t bits = struct_read_u64(buf + cur_off);
                    field_str = format_double_dynamic(bits);
                    break;
                }
                case 'p': {
                    ipo_vaddr_t ptr = (sizeof(void *) >= 8u)
                        ? (ipo_vaddr_t)struct_read_u64(buf + cur_off)
                        : (ipo_vaddr_t)struct_read_u32(buf + cur_off);
                    if (ptr == 0u) field_str = kstrdup("NULL");
                    else field_str = format_hex_dynamic((uint64_t)ptr);
                    break;
                }
                case 's': {
                    ipo_vaddr_t ptr = (sizeof(void *) >= 8u)
                        ? (ipo_vaddr_t)struct_read_u64(buf + cur_off)
                        : (ipo_vaddr_t)struct_read_u32(buf + cur_off);
                    uint32_t slen = 0;
                    if (ptr == 0u) {
                        field_str = kstrdup("NULL");
                        field_arg = kstrdup("NULL");
                    } else if (is_valid_string_pointer((const void*)ptr, &slen)) {
                        const char *src_str = (const char*)ptr;
                        field_str = (char*)kmalloc(slen + 3);
                        if (field_str) {
                            field_str[0] = '"';
                            memcpy(field_str + 1, src_str, slen);
                            field_str[slen + 1] = '"';
                            field_str[slen + 2] = '\0';
                        }
                        field_arg = kstrdup(src_str);
                    } else {
                        field_str = format_hex_dynamic((uint64_t)ptr);
                        field_arg = kstrdup(field_str);
                    }
                    break;
                }
                default: {
                    int32_t v = struct_read_i32(buf + cur_off);
                    field_str = format_int_dynamic((int64_t)v);
                    break;
                }
            }

            if (field_str) {
                if (is_array) {
                    if (idx > 0) process_return_val_append_str(ret_val, ", ");
                } else {
                    if (!first_elem) process_return_val_append_str(ret_val, ", ");
                }
                process_return_val_append_str(ret_val, field_str);
                process_return_val_add_arg(ret_val, field_arg ? field_arg : field_str);
                if (!is_array) first_elem = false;
            }

            if (field_str) kfree(field_str);
            if (field_arg) kfree(field_arg);

            *off_ptr = cur_off + elem_size;
        }

        if (is_array) {
            process_return_val_append_str(ret_val, " ]");
            first_elem = false;
        }
    }

    *fmt_ptr = p;
}

static void format_struct_fields(process_return_value_t *ret_val,
                                 const uint8_t *buf,
                                 uint32_t size,
                                 const char *fmt) {
    if (!ret_val) return;
    if (!buf || size == 0 || !fmt || fmt[0] == '\0') {
        process_return_val_set_str(ret_val, "{ }");
        return;
    }

    process_return_val_set_str(ret_val, "{ ");
    const char *p = fmt;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '{') p++;

    uint32_t off = 0;
    uint32_t bit_off = 0;
    format_struct_fields_internal(ret_val, buf, size, &p, &off, &bit_off, false, 0);
    process_return_val_append_str(ret_val, " }");
}

static void format_struct_fields_universal(process_return_value_t *ret_val, const uint8_t *struct_buf, uint32_t written_size) {
    if (!ret_val || !struct_buf || written_size == 0) {
        if (ret_val) process_return_val_set_str(ret_val, "{ }");
        return;
    }

    process_return_val_set_str(ret_val, "{ ");
    uint32_t off = 0;
    bool first_field = true;

    while (off < written_size) {
        /* Skip 0xDD poison bytes and alignment padding */
        while (off < written_size && (struct_buf[off] == 0xDD || ((off % 4 != 0) && struct_buf[off] == 0))) {
            off++;
        }
        if (off >= written_size) {
            break;
        }

        uint32_t rem = written_size - off;
        char *field_str = NULL;
        char *field_arg = NULL;
        uint32_t advance = 0;

        /* Unaligned offset: 32-bit ABI ints/pointers are 4-byte aligned, so this is char/int8 or 2-byte short */
        if (off % 4 != 0) {
            if ((off % 2 == 0) && rem >= 2 && struct_buf[off + 1] != 0xDD &&
                !is_char_byte(struct_buf[off])) {
                int16_t sval = struct_read_i16(struct_buf + off);
                field_str = format_int_dynamic((int32_t)sval);
                if (field_str) field_arg = kstrdup(field_str);
                advance = 2;
            } else {
                uint8_t c = struct_buf[off];
                if (c == 1 && (off + 1 >= written_size || struct_buf[off + 1] == 0 || struct_buf[off + 1] == 0xDD)) {
                    field_str = kstrdup("true");
                    if (field_str) field_arg = kstrdup(field_str);
                } else if (is_char_byte(c)) {
                    field_str = format_char_dynamic(c);
                    field_arg = format_char_arg_dynamic(c);
                } else {
                    field_str = format_int_dynamic((int8_t)c);
                    if (field_str) field_arg = kstrdup(field_str);
                }
                advance = 1;
            }
        }
        /* 1 byte left, or followed by 0xDD poison sentinel */
        else if (rem == 1 || (off + 1 < written_size && struct_buf[off + 1] == 0xDD)) {
            uint8_t c = struct_buf[off];
            if (is_char_byte(c)) {
                field_str = format_char_dynamic(c);
                field_arg = format_char_arg_dynamic(c);
            } else {
                field_str = format_int_dynamic((int8_t)c);
                if (field_str) field_arg = kstrdup(field_str);
            }
            advance = 1;
        }
        else if (rem >= 4) {
            uint32_t val32 = struct_read_u32(struct_buf + off);
            ipo_vaddr_t ptr_cand = (sizeof(void *) >= 8u && rem >= 8 && (off % 8 == 0))
                ? (ipo_vaddr_t)struct_read_u64(struct_buf + off)
                : (ipo_vaddr_t)val32;
            uint32_t str_len = 0;

            if (is_valid_string_pointer((const void*)ptr_cand, &str_len)) {
                const char *src_str = (const char*)ptr_cand;
                field_str = (char*)kmalloc(str_len + 3);
                if (field_str) {
                    field_str[0] = '"';
                    memcpy(field_str + 1, src_str, str_len);
                    field_str[str_len + 1] = '"';
                    field_str[str_len + 2] = '\0';
                }
                field_arg = kstrdup(src_str);
                advance = (sizeof(void *) >= 8u && rem >= 8 && (off % 8 == 0)) ? 8u : 4u;
            }
            else if (rem >= 2 &&
                     is_char_byte(struct_buf[off]) &&
                     is_char_byte(struct_buf[off + 1])) {
                uint8_t c = struct_buf[off];
                field_str = format_char_dynamic(c);
                field_arg = format_char_arg_dynamic(c);
                advance = 1;
            }
            /* 64-bit integer (negative sign-extended or native 64-bit) */
            else if (rem >= 8 && (off % 8 == 0) &&
                     (sizeof(void *) > 4u ||
                      ((int32_t)struct_read_u32(struct_buf + off + 4) == -1 && (int32_t)val32 < 0))) {
                int64_t val64 = struct_read_i64(struct_buf + off);
                field_str = format_int_dynamic(val64);
                if (field_str) field_arg = kstrdup(field_str);
                advance = 8;
            }
            else if (val32 >= 0x01000000u && memory_map_is_valid_ram(val32, 1) && (val32 % 4 == 0) &&
                     !is_valid_string_pointer((const void*)(ipo_vaddr_t)val32, NULL)) {
                field_str = format_hex_dynamic(val32);
                if (field_str) field_arg = kstrdup(field_str);
                advance = 4;
            }
            else {
                field_str = format_int_dynamic((int32_t)val32);
                if (field_str) field_arg = kstrdup(field_str);
                advance = 4;
            }
        }
        else {
            uint8_t c = struct_buf[off];
            if (is_char_byte(c)) {
                field_str = format_char_dynamic(c);
                field_arg = format_char_arg_dynamic(c);
            } else {
                field_str = format_int_dynamic((int8_t)c);
                if (field_str) field_arg = kstrdup(field_str);
            }
            advance = 1;
        }

        if (field_str) {
            if (!first_field) {
                process_return_val_append_str(ret_val, ", ");
            }
            process_return_val_append_str(ret_val, field_str);
            if (field_arg) {
                process_return_val_add_arg(ret_val, field_arg);
            }
            first_field = false;
        }

        if (field_str) kfree(field_str);
        if (field_arg) kfree(field_arg);

        if (advance == 0) advance = 1;
        off += advance;
    }

    process_return_val_append_str(ret_val, " }");
}

static void process_trampoline(void) {
    process_t *proc = process_cur_slot();
    char **argv = (char**)proc->argv_kernel;

    serial_printf("[process] pid=%u start trampoline\n", proc->pid);

    size_t struct_buf_cap = 8192;
    uint8_t *struct_buf = (uint8_t*)kmalloc(struct_buf_cap);
    if (struct_buf) memset(struct_buf, 0xDD, struct_buf_cap);

    bool is_struct = is_entry_struct_return((void*)proc->entry_point);
    ipo_reg_t ret_eax = 0;
    ipo_reg_t ret_edx = 0;
    long double ret_ld = 0.0L;
    bool has_fpu_ret = false;

    if (proc->entry_point != 0) {
        process_thread_t *cur_th = process_get_current_thread();
        trap_set_user_tls_base(cur_th ? cur_th->tls_base : 0u);
        {
            uint16_t tls_sel = 0x40u;
            __asm__ volatile("movw %0, %%fs" : : "r"(tls_sel));
        }
        ipo_vaddr_t saved_sp = arch_stack_get_sp();
        serial_printf("[process] pid=%u calling entry=0x%llx sp=0x%llx is_struct=%d\n",
                      proc->pid, (unsigned long long)proc->entry_point,
                      (unsigned long long)saved_sp, (int)is_struct);

        arch_context_exec_user_entry_fpu(
            proc->entry_point, struct_buf, is_struct,
            proc->argc, argv, default_env,
            &ret_eax, &ret_edx, &ret_ld, &has_fpu_ret);
    }

    if (!proc->return_val_explicit) {
        process_return_val_reset(&proc->return_val);

        /* Check for embedded 'IPOR' return-format descriptor */
        const char *embedded_fmt = proc->return_format;
        if (!embedded_fmt && proc->binary_base && proc->binary_size >= 8) {
            const uint8_t *bin = (const uint8_t *)proc->binary_base;
            ipo_size_t limit = proc->binary_size - (ipo_size_t)sizeof(void *) - 4u;
            for (ipo_size_t i = 0; i <= limit; i++) {
                if (bin[i] == 0x49 && bin[i+1] == 0x50 && bin[i+2] == 0x4F && bin[i+3] == 0x52) {
                    ipo_vaddr_t str_ptr = (sizeof(void *) >= 8u)
                        ? (ipo_vaddr_t)struct_read_u64(bin + i + 4)
                        : (ipo_vaddr_t)struct_read_u32(bin + i + 4);
                    const char *candidate = NULL;
                    ipo_vaddr_t base = (ipo_vaddr_t)(uintptr_t)proc->binary_base;
                    if (str_ptr >= base && str_ptr < base + proc->binary_size) {
                        candidate = (const char *)(bin + (str_ptr - base));
                    } else if (is_valid_string_pointer((const void*)str_ptr, NULL)) {
                        candidate = (const char *)str_ptr;
                    }
                    if (candidate && candidate[0] != '\0') {
                        embedded_fmt = candidate;
                        break;
                    }
                }
            }
        }

        if (is_struct && struct_buf) {
            /* Scan backwards over 0xDD poison to find written struct size */
            int last_written = -1;
            for (int i = (int)struct_buf_cap - 1; i >= 0; i--) {
                if (struct_buf[i] != 0xDD) {
                    last_written = i;
                    break;
                }
            }
            uint32_t written_size = (last_written >= 0) ? (uint32_t)(last_written + 1) : 0;

            proc->return_val.type = PROC_RET_STRUCT;
            if (embedded_fmt && embedded_fmt[0] != '\0') {
                process_return_val_set_type_name(&proc->return_val, embedded_fmt);
            } else {
                process_return_val_set_type_name(&proc->return_val, "struct");
            }
            process_return_val_set_struct_data(&proc->return_val, struct_buf, written_size);
            proc->return_val.raw_eax = (ipo_reg_t)(uintptr_t)struct_buf;
            proc->return_val.raw_edx = 0;
            proc->return_val.int_val = 0;
            proc->exit_code = 0;

            if (embedded_fmt && embedded_fmt[0] != '\0') {
                format_struct_fields(&proc->return_val, struct_buf, written_size, embedded_fmt);
            } else {
                format_struct_fields_universal(&proc->return_val, struct_buf, written_size);
            }
        } else {
            uint32_t str_len = 0;
            if (embedded_fmt && strcmp(embedded_fmt, "void") == 0) {
                proc->return_val.type = PROC_RET_INT;
                process_return_val_set_type_name(&proc->return_val, "void");
                proc->return_val.int_val = 0;
                proc->return_val.raw_eax = 0;
                proc->return_val.raw_edx = 0;
                proc->exit_code = 0;
            } else if (embedded_fmt && (strcmp(embedded_fmt, "bool") == 0 || strcmp(embedded_fmt, "_Bool") == 0)) {
                proc->return_val.type = PROC_RET_INT;
                process_return_val_set_type_name(&proc->return_val, "bool");
                proc->return_val.int_val = (ret_eax != 0) ? 1 : 0;
                proc->return_val.raw_eax = ret_eax;
                proc->return_val.raw_edx = ret_edx;
                proc->exit_code = (int32_t)ret_eax;
                process_return_val_set_str(&proc->return_val, (ret_eax != 0) ? "true" : "false");
                process_return_val_add_arg(&proc->return_val, (ret_eax != 0) ? "true" : "false");
            } else if (embedded_fmt && (strcmp(embedded_fmt, "char") == 0 || strcmp(embedded_fmt, "c") == 0)) {
                uint8_t cb = (uint8_t)(ret_eax & 0xFF);
                char *c_str = format_char_dynamic(cb);
                char *c_arg = format_char_arg_dynamic(cb);
                proc->return_val.type = PROC_RET_INT;
                process_return_val_set_type_name(&proc->return_val, "char");
                proc->return_val.int_val = (int32_t)ret_eax;
                proc->return_val.raw_eax = ret_eax;
                proc->return_val.raw_edx = ret_edx;
                proc->exit_code = (int32_t)ret_eax;
                if (c_str) {
                    process_return_val_set_str(&proc->return_val, c_str);
                    kfree(c_str);
                }
                if (c_arg) {
                    process_return_val_add_arg(&proc->return_val, c_arg);
                    kfree(c_arg);
                }
            } else if (embedded_fmt && (strcmp(embedded_fmt, "float") == 0 || strcmp(embedded_fmt, "f") == 0)) {
                if (has_fpu_ret) {
                    float ftmp = (float)ret_ld;
                    memcpy(&ret_eax, &ftmp, sizeof(ftmp));
                }
                proc->return_val.type = PROC_RET_INT;
                process_return_val_set_type_name(&proc->return_val, "float");
                proc->return_val.int_val = (int32_t)ret_eax;
                proc->return_val.raw_eax = ret_eax;
                proc->return_val.raw_edx = ret_edx;
                proc->exit_code = (int32_t)ret_eax;
                char *f_str = format_float_dynamic(ret_eax);
                if (f_str) {
                    process_return_val_set_str(&proc->return_val, f_str);
                    process_return_val_add_arg(&proc->return_val, f_str);
                    kfree(f_str);
                }
            } else if (embedded_fmt && (strcmp(embedded_fmt, "double") == 0 || strcmp(embedded_fmt, "d") == 0)) {
                if (has_fpu_ret) {
                    double dtmp = (double)ret_ld;
                    uint64_t dbits_tmp = 0ULL;
                    memcpy(&dbits_tmp, &dtmp, sizeof(dbits_tmp));
                    ret_eax = (ipo_reg_t)(uint32_t)dbits_tmp;
                    ret_edx = (ipo_reg_t)(uint32_t)(dbits_tmp >> 32);
                }
                uint64_t d_bits = ((uint64_t)ret_edx << 32) | ret_eax;
                proc->return_val.type = PROC_RET_INT;
                process_return_val_set_type_name(&proc->return_val, "double");
                proc->return_val.int_val = (int32_t)ret_eax;
                proc->return_val.raw_eax = ret_eax;
                proc->return_val.raw_edx = ret_edx;
                proc->exit_code = (int32_t)ret_eax;
                char *d_str = format_double_dynamic(d_bits);
                if (d_str) {
                    process_return_val_set_str(&proc->return_val, d_str);
                    process_return_val_add_arg(&proc->return_val, d_str);
                    kfree(d_str);
                }
            } else if (embedded_fmt && (strcmp(embedded_fmt, "long double") == 0 || strcmp(embedded_fmt, "ld") == 0)) {
                udt_val_t ld_u = udt_make_fld(UDT_KIND_LDOUBLE, has_fpu_ret ? ret_ld : 0.0L);
                size_t dlen = udt_to_dec_str(ld_u, NULL, 0u);
                char *dbuf = (char *)kmalloc(dlen + 1u);
                proc->return_val.type = PROC_RET_STRING;
                process_return_val_set_type_name(&proc->return_val, "long double");
                proc->return_val.int_val = (int32_t)udt_to_i64_abi(ld_u);
                proc->exit_code = proc->return_val.int_val;
                if (dbuf) {
                    udt_to_dec_str(ld_u, dbuf, dlen + 1u);
                    process_return_val_set_str(&proc->return_val, dbuf);
                    process_return_val_add_arg(&proc->return_val, dbuf);
                    kfree(dbuf);
                }
                udt_val_destroy(&ld_u);
            } else if (embedded_fmt && (strcmp(embedded_fmt, "unsigned") == 0 || strcmp(embedded_fmt, "unsigned int") == 0 ||
                                        strcmp(embedded_fmt, "uint32_t") == 0 || strcmp(embedded_fmt, "unsigned long") == 0)) {
                proc->return_val.type = PROC_RET_INT;
                process_return_val_set_type_name(&proc->return_val, embedded_fmt);
                proc->return_val.int_val = (int32_t)ret_eax;
                proc->return_val.raw_eax = ret_eax;
                proc->return_val.raw_edx = ret_edx;
                proc->exit_code = (int32_t)ret_eax;
                char ubuf[16];
                snprintf(ubuf, sizeof(ubuf), "%u", (unsigned int)ret_eax);
                process_return_val_set_str(&proc->return_val, ubuf);
                process_return_val_add_arg(&proc->return_val, ubuf);
            } else if (embedded_fmt && (strcmp(embedded_fmt, "long long") == 0 || strcmp(embedded_fmt, "int64_t") == 0 ||
                                        strcmp(embedded_fmt, "unsigned long long") == 0 || strcmp(embedded_fmt, "uint64_t") == 0)) {
                uint64_t v64 = ((uint64_t)ret_edx << 32) | (uint64_t)ret_eax;
                bool is_u = (embedded_fmt[0] == 'u');
                proc->return_val.type = PROC_RET_INT;
                process_return_val_set_type_name(&proc->return_val, embedded_fmt);
                proc->return_val.int_val = (int32_t)ret_eax;
                proc->return_val.raw_eax = ret_eax;
                proc->return_val.raw_edx = ret_edx;
                proc->exit_code = (int32_t)ret_eax;
                char ubuf[32];
                if (is_u) snprintf(ubuf, sizeof(ubuf), "%llu", (unsigned long long)v64);
                else snprintf(ubuf, sizeof(ubuf), "%lld", (long long)(int64_t)v64);
                process_return_val_set_str(&proc->return_val, ubuf);
                process_return_val_add_arg(&proc->return_val, ubuf);
            } else if (embedded_fmt && (strcmp(embedded_fmt, "char*") == 0 || strcmp(embedded_fmt, "string") == 0)) {
                proc->return_val.type = PROC_RET_STRING;
                proc->return_val.int_val = 0;
                proc->return_val.raw_eax = ret_eax;
                proc->return_val.raw_edx = ret_edx;
                proc->exit_code = 0;
                process_return_val_set_type_name(&proc->return_val, "char*");
                if (ret_eax == 0) {
                    process_return_val_set_str(&proc->return_val, "NULL");
                    process_return_val_add_arg(&proc->return_val, "NULL");
                } else {
                    process_return_val_set_str(&proc->return_val, "\"");
                    process_return_val_append_str(&proc->return_val, (const char*)(uintptr_t)ret_eax);
                    process_return_val_append_str(&proc->return_val, "\"");
                    process_return_val_add_arg(&proc->return_val, (const char*)(uintptr_t)ret_eax);
                }
            } else if (embedded_fmt && embedded_fmt[0] == '{') {
                uint8_t *reg_buf = (uint8_t *)kmalloc(8u);
                if (reg_buf) {
                    memcpy(reg_buf, &ret_eax, 4);
                    memcpy(reg_buf + 4, &ret_edx, 4);
                    proc->return_val.type = PROC_RET_STRUCT;
                    process_return_val_set_type_name(&proc->return_val, embedded_fmt);
                    process_return_val_set_struct_data(&proc->return_val, reg_buf, 8);
                    proc->return_val.raw_eax = ret_eax;
                    proc->return_val.raw_edx = ret_edx;
                    proc->return_val.int_val = (int32_t)ret_eax;
                    proc->exit_code = (int32_t)ret_eax;
                    format_struct_fields(&proc->return_val, reg_buf, 8, embedded_fmt);
                    kfree(reg_buf);
                }
            } else if (embedded_fmt && (strcmp(embedded_fmt, "void*") == 0 || strcmp(embedded_fmt, "const void*") == 0)) {
                proc->return_val.type = PROC_RET_POINTER;
                process_return_val_set_type_name(&proc->return_val, "void*");
                proc->return_val.raw_eax = ret_eax;
                proc->return_val.raw_edx = ret_edx;
                proc->return_val.int_val = 0;
                proc->exit_code = 0;
                if (ret_eax == 0) {
                    process_return_val_set_str(&proc->return_val, "NULL");
                    process_return_val_add_arg(&proc->return_val, "NULL");
                } else {
                    char *hex_str = format_hex_dynamic((uint64_t)ret_eax);
                    if (hex_str) {
                        process_return_val_set_str(&proc->return_val, hex_str);
                        process_return_val_add_arg(&proc->return_val, hex_str);
                        kfree(hex_str);
                    }
                }
            } else if (embedded_fmt && (strcmp(embedded_fmt, "int") == 0 || strcmp(embedded_fmt, "signed") == 0 ||
                                        strcmp(embedded_fmt, "signed int") == 0 || strcmp(embedded_fmt, "int32_t") == 0 ||
                                        strcmp(embedded_fmt, "long") == 0 || strcmp(embedded_fmt, "i") == 0 ||
                                        strcmp(embedded_fmt, "short") == 0 || strcmp(embedded_fmt, "int16_t") == 0 ||
                                        strcmp(embedded_fmt, "int8_t") == 0 || strcmp(embedded_fmt, "signed char") == 0 ||
                                        strcmp(embedded_fmt, "uint16_t") == 0 || strcmp(embedded_fmt, "unsigned short") == 0 ||
                                        strcmp(embedded_fmt, "uint8_t") == 0 || strcmp(embedded_fmt, "unsigned char") == 0)) {
                int32_t iv = (int32_t)ret_eax;
                bool is_u16 = (strcmp(embedded_fmt, "uint16_t") == 0 || strcmp(embedded_fmt, "unsigned short") == 0);
                bool is_u8 = (strcmp(embedded_fmt, "uint8_t") == 0 || strcmp(embedded_fmt, "unsigned char") == 0);
                if (strcmp(embedded_fmt, "short") == 0 || strcmp(embedded_fmt, "int16_t") == 0) iv = (int32_t)(int16_t)ret_eax;
                else if (strcmp(embedded_fmt, "int8_t") == 0 || strcmp(embedded_fmt, "signed char") == 0) iv = (int32_t)(int8_t)ret_eax;
                else if (is_u16) iv = (int32_t)(uint16_t)ret_eax;
                else if (is_u8) iv = (int32_t)(uint8_t)ret_eax;
                proc->return_val.type = PROC_RET_INT;
                process_return_val_set_type_name(&proc->return_val, embedded_fmt);
                proc->return_val.int_val = iv;
                proc->return_val.raw_eax = ret_eax;
                proc->return_val.raw_edx = ret_edx;
                proc->exit_code = iv;
                char ibuf[24];
                if (is_u16 || is_u8) snprintf(ibuf, sizeof(ibuf), "%u", (unsigned int)(uint32_t)iv);
                else snprintf(ibuf, sizeof(ibuf), "%d", iv);
                process_return_val_set_str(&proc->return_val, ibuf);
                process_return_val_add_arg(&proc->return_val, ibuf);
            } else if (ret_eax == 0) {
                proc->return_val.type = PROC_RET_INT;
                proc->return_val.int_val = 0;
                proc->return_val.raw_eax = 0;
                proc->return_val.raw_edx = ret_edx;
                proc->exit_code = 0;
                process_return_val_set_type_name(&proc->return_val, "int");
                process_return_val_set_str(&proc->return_val, "0");
                process_return_val_add_arg(&proc->return_val, "0");
            } else if (ret_eax >= 0x1000u &&
                       (ipo_syscall_user_buf_ok((const void *)(uintptr_t)ret_eax, 24u) || memory_map_is_valid_ram(ret_eax, 24)) &&
                       memcmp((const void *)(uintptr_t)ret_eax, "UDT1", 4) == 0) {
                const uint8_t *ubuf = (const uint8_t *)(uintptr_t)ret_eax;
                uint32_t flags32 = 0u;
                uint64_t cc64 = 0ULL;
                memcpy(&flags32, ubuf + 8u, 4u);
                memcpy(&cc64, ubuf + 16u, 8u);
                uint8_t cb = (uint8_t)(flags32 & 0xFFu);
                udt_val_t u;
                bool decoded_udt = false;
                if (cc64 > 0ULL && cb > 0u && cc64 <= (uint64_t)((0xFFFFFFFFu - 24u) / (uint32_t)cb)) {
                    uint32_t total = 24u + (uint32_t)cc64 * (uint32_t)cb;
                    if ((ipo_syscall_user_buf_ok(ubuf, total) || memory_map_is_valid_ram(ret_eax, total)) &&
                        udt_deserialize(ubuf, total, &u)) {
                        decoded_udt = true;
                    }
                }
                if (decoded_udt) {
                    proc->return_val.type = PROC_RET_STRING;
                    proc->return_val.raw_eax = ret_eax;
                    proc->return_val.raw_edx = ret_edx;
                    if (u.kind == UDT_KIND_BOOL) {
                        bool b = udt_to_bool(u);
                        proc->return_val.int_val = b ? 1 : 0;
                        proc->exit_code = b ? 1 : 0;
                        process_return_val_set_type_name(&proc->return_val, "bool");
                        process_return_val_set_str(&proc->return_val, b ? "true" : "false");
                        process_return_val_add_arg(&proc->return_val, b ? "true" : "false");
                    } else {
                        size_t dlen = udt_to_dec_str(u, NULL, 0u);
                        char *dbuf = (char *)kmalloc(dlen + 1u);
                        const char *kname = udt_kind_name(u.kind);
                        proc->return_val.int_val = (int32_t)udt_to_i64_abi(u);
                        proc->exit_code = proc->return_val.int_val;
                        process_return_val_set_type_name(&proc->return_val, kname ? kname : "udt");
                        if (dbuf) {
                            udt_to_dec_str(u, dbuf, dlen + 1u);
                            process_return_val_set_str(&proc->return_val, dbuf);
                            process_return_val_add_arg(&proc->return_val, dbuf);
                            kfree(dbuf);
                        }
                    }
                    udt_val_destroy(&u);
                } else {
                    proc->return_val.type = PROC_RET_POINTER;
                    process_return_val_set_type_name(&proc->return_val, "void*");
                    proc->return_val.raw_eax = ret_eax;
                    proc->return_val.raw_edx = ret_edx;
                    proc->return_val.int_val = 0;
                    proc->exit_code = 0;
                    char *hex_str = format_hex_dynamic((uint64_t)ret_eax);
                    if (hex_str) {
                        process_return_val_set_str(&proc->return_val, hex_str);
                        process_return_val_add_arg(&proc->return_val, hex_str);
                        kfree(hex_str);
                    }
                }
            } else if (is_valid_string_pointer((const void*)(uintptr_t)ret_eax, &str_len)) {
                proc->return_val.type = PROC_RET_STRING;
                proc->return_val.int_val = 0;
                proc->return_val.raw_eax = ret_eax;
                proc->return_val.raw_edx = ret_edx;
                proc->exit_code = 0;
                process_return_val_set_type_name(&proc->return_val, "char*");
                process_return_val_set_str(&proc->return_val, "\"");
                process_return_val_append_str(&proc->return_val, (const char*)(uintptr_t)ret_eax);
                process_return_val_append_str(&proc->return_val, "\"");
                process_return_val_add_arg(&proc->return_val, (const char*)(uintptr_t)ret_eax);
            } else if (ret_eax >= 0x01000000u && memory_map_is_valid_ram(ret_eax, 1) && (ret_eax % 4 == 0)) {
                proc->return_val.type = PROC_RET_POINTER;
                process_return_val_set_type_name(&proc->return_val, "void*");
                proc->return_val.raw_eax = ret_eax;
                proc->return_val.raw_edx = ret_edx;
                proc->return_val.int_val = 0;
                proc->exit_code = 0;
                char *hex_str = format_hex_dynamic(ret_eax);
                if (hex_str) {
                    process_return_val_set_str(&proc->return_val, hex_str);
                    process_return_val_add_arg(&proc->return_val, hex_str);
                    kfree(hex_str);
                }
            } else {
                /* Check if scalar return is a 2-byte UTF-8 character constant */
                if (((ret_eax >> 8) & 0xE0) == 0xC0 && (ret_eax & 0xC0) == 0x80) {
                    char *c_str = (char *)kmalloc(5u);
                    char *c_arg = (char *)kmalloc(3u);
                    if (c_str && c_arg) {
                        c_str[0] = '\'';
                        c_str[1] = (char)((ret_eax >> 8) & 0xFF);
                        c_str[2] = (char)(ret_eax & 0xFF);
                        c_str[3] = '\'';
                        c_str[4] = '\0';
                        c_arg[0] = (char)((ret_eax >> 8) & 0xFF);
                        c_arg[1] = (char)(ret_eax & 0xFF);
                        c_arg[2] = '\0';
                        process_return_val_set_str(&proc->return_val, c_str);
                        process_return_val_add_arg(&proc->return_val, c_arg);
                    }
                    if (c_str) kfree(c_str);
                    if (c_arg) kfree(c_arg);
                    proc->return_val.type = PROC_RET_INT;
                    process_return_val_set_type_name(&proc->return_val, "char");
                    proc->return_val.int_val = (int32_t)ret_eax;
                    proc->return_val.raw_eax = ret_eax;
                    proc->return_val.raw_edx = ret_edx;
                    proc->exit_code = (int32_t)ret_eax;
                } else if ((int32_t)ret_eax >= -128 && (int32_t)ret_eax < 0 && is_char_byte((uint8_t)ret_eax)) {
                    /* Sign-extended 8-bit character return */
                    uint8_t cb = (uint8_t)(ret_eax & 0xFF);
                    char *c_str = format_char_dynamic(cb);
                    char *c_arg = format_char_arg_dynamic(cb);
                    proc->return_val.type = PROC_RET_INT;
                    process_return_val_set_type_name(&proc->return_val, "char");
                    proc->return_val.int_val = (int32_t)ret_eax;
                    proc->return_val.raw_eax = ret_eax;
                    proc->return_val.raw_edx = ret_edx;
                    proc->exit_code = (int32_t)ret_eax;
                    if (c_str) {
                        process_return_val_set_str(&proc->return_val, c_str);
                        kfree(c_str);
                    }
                    if (c_arg) {
                        process_return_val_add_arg(&proc->return_val, c_arg);
                        kfree(c_arg);
                    }
                } else {
                    proc->return_val.type = PROC_RET_INT;
                    process_return_val_set_type_name(&proc->return_val, "int");
                    proc->return_val.int_val = (int32_t)ret_eax;
                    proc->return_val.raw_eax = ret_eax;
                    proc->return_val.raw_edx = ret_edx;
                    proc->exit_code = (int32_t)ret_eax;
                    char *int_str = format_int_dynamic((int32_t)ret_eax);
                    if (int_str) {
                        process_return_val_set_str(&proc->return_val, int_str);
                        process_return_val_add_arg(&proc->return_val, int_str);
                        kfree(int_str);
                    }
                }
            }
        }
    } else {
        if (proc->return_val.type == PROC_RET_STRUCT || proc->return_val.type == PROC_RET_STRING || proc->return_val.type == PROC_RET_POINTER) {
            proc->exit_code = 0;
        } else {
            proc->exit_code = proc->return_val.int_val;
        }
    }

    if (struct_buf) {
        kfree(struct_buf);
        struct_buf = NULL;
    }

    process_thread_main_exit(proc);
    if (!process_get_separate_windows() ||
        (proc->is_wm_app && !wm_has_windows_for_pid(proc->pid)) ||
        (proc->wants_graphics && !proc->is_wm_app)) {
        proc->completed_and_acknowledged = true;
    }
    last_exit_code = proc->exit_code;
    process_return_val_copy(&last_return_val, &proc->return_val);

    if (!vga_is_graphics_mode()) {
        vga_sanitize_text_vram();
    }

    serial_printf("[process] pid=%u trampoline type=%d exit_code=%d str='%s'\n",
                  proc->pid, (int)proc->return_val.type, proc->exit_code,
                  proc->return_val.str_val ? proc->return_val.str_val : "");

    __atomic_store_n(&proc->is_running, 0, __ATOMIC_RELEASE);
    process_yield();

    while (1) {
        process_yield();
    }
}

static uint32_t allocate_pid(void) {
    uint32_t candidate = 1;
    while (1) {
        bool in_use = false;
        process_t *curr = process_list;
        while (curr) {
            if (curr->pid == candidate) {
                in_use = true;
                break;
            }
            curr = curr->next;
        }
        if (!in_use) {
            return candidate;
        }
        candidate++;
    }
}

static memory_block_t *allocated_blocks = NULL;
static int block_count = 0;
static int max_blocks = 0;
static uint64_t global_process_heap_used = 0;

static uint64_t get_process_heap_capacity(void) {
    uint64_t total = memory_map_get_total_ram();
    if (total > 0) {
        return total;
    }
    volatile uint32_t *ram_size_ptr = (volatile uint32_t *)0x8FF0;
    uint32_t detected = *ram_size_ptr;
    return (uint64_t)detected;
}

static uint64_t get_active_process_memory_used(void) {
    uint64_t used = 0;
    ipo_reg_t pflags = spin_lock_irqsave(&s_proc_lock);
    for (int i = 0; i < block_count; i++) {
        if (allocated_blocks[i].pid != 0) {
            used += allocated_blocks[i].size;
        }
    }
    process_t *curr = process_list;
    while (curr) {
        if (curr->heap_chunks && curr->heap_chunk_count > 0) {
            for (uint32_t i = 0; i < curr->heap_chunk_count; i++) {
                if (curr->heap_chunks[i].limit > curr->heap_chunks[i].base) {
                    used += (uint64_t)(curr->heap_chunks[i].limit - curr->heap_chunks[i].base);
                }
            }
        } else if (curr->user_heap_base > 0 && curr->user_heap_limit > curr->user_heap_base) {
            used += (uint64_t)(curr->user_heap_limit - curr->user_heap_base);
        }
        if (curr->mmap_regions && curr->mmap_count > 0u) {
            for (uint32_t i = 0u; i < curr->mmap_count; i++) {
                used += (uint64_t)curr->mmap_regions[i].length;
            }
        }
        curr = curr->next;
    }
    spin_unlock_irqrestore(&s_proc_lock, pflags);
    return used;
}

static void log_process_heap_state(const char *stage) {
    uint64_t total = get_process_heap_capacity();
    uint64_t used = get_active_process_memory_used();
    if (used > total) {
        used = total;
    }

    uint64_t remaining = (used < total) ? (total - used) : 0;
    char *used_s = format_size_mib_exact_dynamic(used);
    char *total_s = format_size_mib_exact_dynamic(total);
    char *rem_s = format_size_mib_exact_dynamic(remaining);
    char *pct_s = format_pct_dynamic(used, total);

    serial_printf("[process] %s: used=%s (%llu B) total=%s (%llu B) used_pct=%s remaining=%s (%llu B)\n",
                  stage,
                  used_s ? used_s : "0 MiB", (unsigned long long)used,
                  total_s ? total_s : "0 MiB", (unsigned long long)total,
                  pct_s ? pct_s : "0%",
                  rem_s ? rem_s : "0 MiB", (unsigned long long)remaining);
    if (used_s) kfree(used_s);
    if (total_s) kfree(total_s);
    if (rem_s) kfree(rem_s);
    if (pct_s) kfree(pct_s);
}

typedef struct {
    ipo_vaddr_t start;
    ipo_vaddr_t end;
} mem_interval_t;

static bool mem_interval_push(mem_interval_t **arr, int *count, int *cap, ipo_vaddr_t start, ipo_vaddr_t end) {
    if (*count >= *cap) {
        int new_cap = *cap > 0 ? (*cap * 2) : 16;
        mem_interval_t *grown = (mem_interval_t *)krealloc(*arr, (size_t)new_cap * sizeof(mem_interval_t));
        if (!grown) return false;
        *arr = grown;
        *cap = new_cap;
    }
    (*arr)[*count].start = start;
    (*arr)[*count].end = end;
    (*count)++;
    return true;
}

bool process_heap_ensure_capacity(process_t *proc, uint32_t min_chunks) {
    if (!proc) return false;
    if (proc->heap_chunks && proc->heap_chunk_cap >= min_chunks) {
        return true;
    }
    uint32_t new_cap = proc->heap_chunk_cap > 0 ? proc->heap_chunk_cap : 4u;
    while (new_cap < min_chunks) {
        if (new_cap > UINT32_MAX / 2u) {
            new_cap = min_chunks;
            break;
        }
        new_cap *= 2u;
    }
    process_heap_chunk_t *grown = (process_heap_chunk_t *)krealloc(
        proc->heap_chunks, (size_t)new_cap * sizeof(process_heap_chunk_t));
    if (!grown) {
        return false;
    }
    if (new_cap > proc->heap_chunk_cap) {
        memset(&grown[proc->heap_chunk_cap], 0,
               (size_t)(new_cap - proc->heap_chunk_cap) * sizeof(process_heap_chunk_t));
    }
    proc->heap_chunks = grown;
    proc->heap_chunk_cap = new_cap;
    return true;
}

static ipo_vaddr_t get_user_heap_start(uint64_t total_ram) {
    ipo_vaddr_t heap_start = (ipo_vaddr_t)USER_HEAP_START;
    if (total_ram > 0 && total_ram <= heap_start) {
        /* On low-RAM systems (<= 256 MiB), start user identity heaps dynamically
         * right above the kernel page-pool base and active kernel allocations. */
        ipo_vaddr_t pool_base = (ipo_vaddr_t)memory_map_get_pool_base();
        heap_start = (pool_base + 0x003FFFFFu) & ~(ipo_vaddr_t)0x003FFFFFu;
    }
    uint32_t rc = memory_map_get_region_count();
    for (uint32_t i = 0u; i < rc; i++) {
        const memory_region_t *reg = memory_map_get_region(i);
        if (reg && reg->is_usable && reg->used > 0u && reg->base < (ipo_paddr_t)0x40000000ULL) {
            ipo_vaddr_t reg_used_end = (ipo_vaddr_t)(reg->base + reg->used);
            ipo_vaddr_t margin = (total_ram > 0ULL && total_ram <= 0x08000000ULL)
                ? 0x001FFFFFu : 0x003FFFFFu;
            ipo_vaddr_t min_start = (ipo_vaddr_t)((reg_used_end + margin + 0x001FFFFFu) & ~0x001FFFFFu);
            if (min_start > heap_start && min_start < (ipo_vaddr_t)0x70000000u) {
                heap_start = min_start;
            }
        }
    }
    return heap_start;
}

static void process_push_clamped_interval(mem_interval_t **arr, int *count, int *cap,
                                          uint64_t s, uint64_t e,
                                          ipo_vaddr_t win_start, ipo_vaddr_t win_end) {
    if (e <= s) return;
    if (e <= (uint64_t)win_start || s >= (uint64_t)win_end) return;
    ipo_vaddr_t cs = (s < (uint64_t)win_start) ? win_start : (ipo_vaddr_t)s;
    ipo_vaddr_t ce = (e > (uint64_t)win_end) ? win_end : (ipo_vaddr_t)e;
    if (ce > cs) mem_interval_push(arr, count, cap, cs, ce);
}

static void process_collect_occupied_intervals(process_t *skip_proc,
                                               process_t *self_proc,
                                               bool skip_empty_active,
                                               uint32_t empty_active_idx,
                                               ipo_vaddr_t win_start,
                                               ipo_vaddr_t win_end,
                                               mem_interval_t **out_arr,
                                               int *out_count) {
    int count = 0;
    int cap = 0;
    mem_interval_t *arr = NULL;

    uint32_t rc = memory_map_get_region_count();
    for (uint32_t i = 0u; i < rc; i++) {
        const memory_region_t *reg = memory_map_get_region(i);
        if (!reg) continue;
        if (reg->is_usable && reg->used > 0u) {
            process_push_clamped_interval(&arr, &count, &cap,
                                          reg->base, reg->base + reg->used,
                                          win_start, win_end);
        } else if (!reg->is_usable && reg->size > 0u) {
            process_push_clamped_interval(&arr, &count, &cap,
                                          reg->base, reg->base + reg->size,
                                          win_start, win_end);
        }
    }
    uint32_t e820_cnt = memory_map_get_raw_e820_count();
    for (uint32_t i = 0u; i < e820_cnt; i++) {
        const e820_entry_t *e = memory_map_get_raw_e820_entry(i);
        if (!e || e->length == 0u || e->type == E820_TYPE_USABLE) continue;
        process_push_clamped_interval(&arr, &count, &cap,
                                      e->base, e->base + e->length,
                                      win_start, win_end);
    }

    /* Two-pass snapshot: count under s_proc_lock, grow outside lock (avoids lock inversion with kmalloc). */
    int base_count = count;
    for (;;) {
        int proc_need = 0;
        ipo_reg_t pflags = spin_lock_irqsave(&s_proc_lock);
        for (process_t *curr = process_list; curr; curr = curr->next) {
            if (curr == skip_proc) continue;
            if (curr->binary_base && curr->binary_size) proc_need++;
            if (curr->heap_chunks && curr->heap_chunk_count > 0u) {
                proc_need += (int)curr->heap_chunk_count;
            } else if (curr->user_heap_base > 0u && !(curr == self_proc && skip_empty_active)) {
                proc_need++;
            }
            if (curr->mmap_regions && curr->mmap_count > 0u) {
                proc_need += (int)curr->mmap_count;
            }
            for (process_thread_t *th = curr->threads; th; th = th->next) {
                if (th->stack_virtual_top > th->stack_virtual_bottom) proc_need++;
            }
        }
        int total_need = base_count + proc_need;
        if (total_need <= cap || proc_need == 0) {
            count = base_count;
            for (process_t *curr = process_list; curr; curr = curr->next) {
                if (curr == skip_proc) continue;
                if (curr->binary_base && curr->binary_size) {
                    ipo_vaddr_t b_start = (ipo_vaddr_t)(uintptr_t)curr->binary_base;
                    ipo_vaddr_t b_end = 0u;
                    if (ipo_vaddr_add_ok(b_start, curr->binary_size, &b_end) &&
                        ipo_vaddr_align_up_ok(b_end, 4096u, &b_end) &&
                        b_end > (uint64_t)win_start && b_start < (uint64_t)win_end) {
                        ipo_vaddr_t cs = (b_start < win_start) ? win_start : b_start;
                        ipo_vaddr_t ce = (b_end > win_end) ? win_end : b_end;
                        if (ce > cs && count < cap) arr[count++] = (mem_interval_t){cs, ce};
                    }
                }
                if (curr->heap_chunks && curr->heap_chunk_count > 0u) {
                    for (uint32_t i = 0u; i < curr->heap_chunk_count; i++) {
                        if (curr == self_proc && skip_empty_active && i == empty_active_idx) continue;
                        ipo_vaddr_t b = curr->heap_chunks[i].base;
                        ipo_vaddr_t lim = curr->heap_chunks[i].limit > b ? curr->heap_chunks[i].limit : (b + 4096u);
                        if (b > 0u && lim > win_start && b < win_end) {
                            ipo_vaddr_t cs = (b < win_start) ? win_start : b;
                            ipo_vaddr_t ce = (lim > win_end) ? win_end : lim;
                            if (ce > cs && count < cap) arr[count++] = (mem_interval_t){cs, ce};
                        }
                    }
                } else if (curr->user_heap_base > 0u && !(curr == self_proc && skip_empty_active)) {
                    ipo_vaddr_t b = curr->user_heap_base;
                    ipo_vaddr_t lim = curr->user_heap_limit > b ? curr->user_heap_limit : (b + 4096u);
                    if (lim > win_start && b < win_end) {
                        ipo_vaddr_t cs = (b < win_start) ? win_start : b;
                        ipo_vaddr_t ce = (lim > win_end) ? win_end : lim;
                        if (ce > cs && count < cap) arr[count++] = (mem_interval_t){cs, ce};
                    }
                }
                if (curr->mmap_regions && curr->mmap_count > 0u) {
                    for (uint32_t i = 0u; i < curr->mmap_count; i++) {
                        uint64_t ms = curr->mmap_regions[i].base;
                        uint64_t me = ms + (uint64_t)curr->mmap_regions[i].length;
                        if (me > (uint64_t)win_start && ms < (uint64_t)win_end) {
                            ipo_vaddr_t cs = (ms < (uint64_t)win_start) ? win_start : (ipo_vaddr_t)ms;
                            ipo_vaddr_t ce = (me > (uint64_t)win_end) ? win_end : (ipo_vaddr_t)me;
                            if (ce > cs && count < cap) arr[count++] = (mem_interval_t){cs, ce};
                        }
                    }
                }
                for (process_thread_t *th = curr->threads; th; th = th->next) {
                    if (th->stack_virtual_top > th->stack_virtual_bottom) {
                        ipo_vaddr_t sb = (th->stack_virtual_bottom >= 4096u) ? (th->stack_virtual_bottom - 4096u) : 0u;
                        if (th->stack_virtual_top > win_start && sb < win_end) {
                            ipo_vaddr_t cs = (sb < win_start) ? win_start : sb;
                            ipo_vaddr_t ce = (th->stack_virtual_top > win_end) ? win_end : th->stack_virtual_top;
                            if (ce > cs && count < cap) arr[count++] = (mem_interval_t){cs, ce};
                        }
                    }
                }
            }
            spin_unlock_irqrestore(&s_proc_lock, pflags);
            break;
        }
        spin_unlock_irqrestore(&s_proc_lock, pflags);

        int new_cap = cap > 0 ? cap : 16;
        while (new_cap < total_need) {
            if (new_cap > INT32_MAX / 2) { new_cap = total_need; break; }
            new_cap *= 2;
        }
        mem_interval_t *grown = (mem_interval_t *)krealloc(arr, (size_t)new_cap * sizeof(mem_interval_t));
        if (!grown) {
            count = base_count;
            break;
        }
        arr = grown;
        cap = new_cap;
    }

    for (int i = 0; i < count - 1; i++) {
        for (int j = i + 1; j < count; j++) {
            if (arr[j].start < arr[i].start) {
                mem_interval_t tmp = arr[i];
                arr[i] = arr[j];
                arr[j] = tmp;
            }
        }
    }
    *out_arr = arr;
    *out_count = count;
}

bool process_heap_init(process_t *proc) {
    if (!proc) return false;
    process_heap_lock();

    uint64_t total_ram = get_process_heap_capacity();
    uint32_t heap_start = get_user_heap_start(total_ram);

    uint32_t heap_end = (total_ram > 0 && total_ram < 0xB0000000ULL)
        ? (uint32_t)total_ram : 0x7FFE0000u;

    if (heap_end <= heap_start || (heap_end - heap_start) < 4096u) {
        serial_printf("[process] Not enough RAM for user heaps: start=0x%x end=0x%x\n",
                      heap_start, heap_end);
        process_heap_unlock();
        return false;
    }

    if (!process_heap_ensure_capacity(proc, 1)) {
        process_heap_unlock();
        return false;
    }

    mem_interval_t *active = NULL;
    int count = 0;
    process_collect_occupied_intervals(proc, NULL, false, 0u,
                                       heap_start, heap_end, &active, &count);

    if (count == 0) {
        if (active) kfree(active);
        proc->heap_chunk_count = 1;
        proc->heap_chunks[0].base = heap_start;
        proc->heap_chunks[0].limit = heap_start;
        proc->heap_chunks[0].brk = heap_start;

        proc->user_heap_slot = 0;
        proc->user_heap_base = heap_start;
        proc->user_heap_break = heap_start;
        proc->user_heap_limit = heap_start;
        char *total_ram_str = format_size_mib_exact_dynamic(total_ram);
        serial_printf("[process] Initialized dynamic on-demand heap for pid=%u at base=0x%x (slot=0, single proc, total_ram=%s)\n",
                      proc->pid, proc->user_heap_base,
                      total_ram_str ? total_ram_str : "0 MiB");
        if (total_ram_str) kfree(total_ram_str);
        process_heap_unlock();
        return true;
    }

    uint32_t best_gap_start = 0;
    uint32_t best_gap_end = 0;
    uint32_t best_gap_size = 0;

    if (active[0].start > heap_start) {
        uint32_t sz = active[0].start - heap_start;
        if (sz > best_gap_size) {
            best_gap_size = sz;
            best_gap_start = heap_start;
            best_gap_end = active[0].start;
        }
    }

    for (int i = 0; i < count - 1; i++) {
        uint32_t gap_s = active[i].end > active[i].start ? active[i].end : active[i].start;
        uint32_t gap_e = active[i + 1].start;
        if (gap_e > gap_s) {
            uint32_t sz = gap_e - gap_s;
            if (sz > best_gap_size) {
                best_gap_size = sz;
                best_gap_start = gap_s;
                best_gap_end = gap_e;
            }
        }
    }

    uint32_t last_end = active[count - 1].end > active[count - 1].start ?
                        active[count - 1].end : active[count - 1].start;
    if (heap_end > last_end) {
        uint32_t sz = heap_end - last_end;
        if (sz > best_gap_size) {
            best_gap_size = sz;
            best_gap_start = last_end;
            best_gap_end = heap_end;
        }
    }

    if (best_gap_size < 4096u) {
        if (active) kfree(active);
        char *gap_kib = format_size_kib_exact_dynamic((uint64_t)best_gap_size);
        serial_printf("[process] Physical RAM exhausted for pid=%u heap (best gap=%s)\n",
                      proc->pid, gap_kib ? gap_kib : "0 KiB");
        if (gap_kib) kfree(gap_kib);
        process_heap_unlock();
        return false;
    }

    uint32_t candidate_base;
    if (best_gap_start == heap_start && active[0].start > heap_start) {
        candidate_base = heap_start;
    } else if (best_gap_size >= 0x00800000u) {
        /* Split gap in half (4 MiB aligned) so adjacent heap can still grow */
        uint32_t mid = best_gap_start + (best_gap_end - best_gap_start) / 2u;
        candidate_base = (mid + 0x003FFFFFu) & ~0x003FFFFFu;
        if (candidate_base >= best_gap_end - 0x00400000u) {
            candidate_base = (best_gap_start + 0x003FFFFFu) & ~0x003FFFFFu;
        }
    } else {
        uint32_t mid = best_gap_start + (best_gap_end - best_gap_start) / 2u;
        candidate_base = mid & ~0xFFFu;
        if (candidate_base < best_gap_start) candidate_base = (best_gap_start + 0xFFFu) & ~0xFFFu;
        if (candidate_base >= best_gap_end) candidate_base = best_gap_start;
    }

    if (active) kfree(active);

    proc->heap_chunk_count = 1;
    proc->heap_chunks[0].base = candidate_base;
    proc->heap_chunks[0].limit = candidate_base;
    proc->heap_chunks[0].brk = candidate_base;

    proc->user_heap_slot = count;
    proc->user_heap_base = candidate_base;
    proc->user_heap_break = candidate_base;
    proc->user_heap_limit = candidate_base;

    char *gap_mib_str = format_size_mib_exact_dynamic((uint64_t)best_gap_size);
    char *total_ram_str = format_size_mib_exact_dynamic(total_ram);
    serial_printf("[process] Initialized dynamic on-demand heap for pid=%u at base=0x%x (gap_size=%s, total_ram=%s)\n",
                  proc->pid, proc->user_heap_base,
                  gap_mib_str ? gap_mib_str : "0 MiB",
                  total_ram_str ? total_ram_str : "0 MiB");
    if (gap_mib_str) kfree(gap_mib_str);
    if (total_ram_str) kfree(total_ram_str);
    process_heap_unlock();
    return true;
}

static inline void process_free_user_frame(ipo_paddr_t phys) {
    if (phys >= 0x100000000ULL) {
        (void)memory_highmem_free_page((uint64_t)phys);
    } else if (phys) {
        memory_page_free((void *)(uintptr_t)phys);
    }
}

static bool process_unmap_page_range(address_space_t *space, ipo_vaddr_t start,
                                     ipo_vaddr_t end, bool *out_unmapped) {
    if (!space || start >= end) return false;
    bool any_freed = false;
    for (ipo_vaddr_t p = start; p < end; p += 4096u) {
        ipo_paddr_t phys = address_space_get_physical(space, p);
        if (phys) {
            if (address_space_unmap_ex(space, p, false)) {
                if (out_unmapped) *out_unmapped = true;
            }
            process_free_user_frame(phys);
            any_freed = true;
        }
    }
    return any_freed;
}

void process_mmap_cleanup(process_t *proc) {
    if (!proc) return;
    ipo_reg_t mflags = spin_lock_irqsave(&s_mmap_lock);
    process_mmap_region_t *regs = proc->mmap_regions;
    uint32_t count = proc->mmap_count;
    proc->mmap_regions = NULL;
    proc->mmap_count = 0u;
    proc->mmap_cap = 0u;
    spin_unlock_irqrestore(&s_mmap_lock, mflags);

    if (regs) {
        if (proc->address_space) {
            bool unmapped_any = false;
            for (uint32_t i = 0u; i < count; i++) {
                ipo_vaddr_t start = regs[i].base;
                ipo_vaddr_t end = start + (ipo_vaddr_t)regs[i].length;
                if (end > start) {
                    (void)process_unmap_page_range(proc->address_space, start, end, &unmapped_any);
                }
            }
            if (unmapped_any) {
                smp_tlb_shootdown(address_space_get_root_paddr(proc->address_space) & ~(ipo_paddr_t)0xFFFu, 0u, true);
            }
        }
        kfree(regs);
    }
}

static bool process_mmap_ensure_cap_locked(process_t *proc, uint32_t need) {
    if (proc->mmap_regions && proc->mmap_cap >= need) return true;
    uint32_t ncap = (proc->mmap_cap == 0u) ? 8u : proc->mmap_cap;
    while (ncap < need) {
        if (ncap > UINT32_MAX / 2u) { ncap = need; break; }
        ncap *= 2u;
    }
    process_mmap_region_t *grown = (process_mmap_region_t *)krealloc(
        proc->mmap_regions, (size_t)ncap * sizeof(process_mmap_region_t));
    if (!grown) return false;
    proc->mmap_regions = grown;
    proc->mmap_cap = ncap;
    return true;
}

static bool process_range_free_for_mmap(process_t *proc, ipo_vaddr_t start, ipo_size_t aligned_len) {
    ipo_vaddr_t end = 0u;
    if (!ipo_vaddr_add_ok(start, aligned_len, &end)) return false;
    if (start < 0x100000u || end > (ipo_vaddr_t)0xBF000000u) return false;
    if (proc->binary_base && proc->binary_size) {
        ipo_vaddr_t b0 = (ipo_vaddr_t)PROCESS_HEAP_START;
        ipo_vaddr_t b1 = (b0 + (ipo_vaddr_t)proc->binary_size + 4095u) & ~(ipo_vaddr_t)4095u;
        if (start < b1 && end > b0) return false;
    }
    if (proc->heap_chunks) {
        for (uint32_t i = 0u; i < proc->heap_chunk_count; i++) {
            ipo_vaddr_t h0 = proc->heap_chunks[i].base;
            ipo_vaddr_t h1 = proc->heap_chunks[i].limit > h0 ? proc->heap_chunks[i].limit : (h0 + 4096u);
            if (start < h1 && end > h0) return false;
        }
    }
    for (process_thread_t *th = proc->threads; th; th = th->next) {
        if (th->stack_virtual_top > th->stack_virtual_bottom) {
            ipo_vaddr_t s0 = th->stack_virtual_top > 0x00100000u ? (th->stack_virtual_top - 0x00100000u) : 0u;
            if (th->stack_virtual_bottom >= 4096u && th->stack_virtual_bottom - 4096u < s0) {
                s0 = th->stack_virtual_bottom - 4096u;
            }
            if (start < th->stack_virtual_top && end > s0) return false;
        }
    }
    if (proc->mmap_regions) {
        for (uint32_t i = 0u; i < proc->mmap_count; i++) {
            ipo_vaddr_t m0 = proc->mmap_regions[i].base;
            ipo_vaddr_t m1 = m0 + (ipo_vaddr_t)proc->mmap_regions[i].length;
            if (start < m1 && end > m0) return false;
        }
    }
    return true;
}

static uint32_t process_mmap_pte_flags(uint32_t prot) {
    uint32_t pte = ADDRESS_SPACE_PAGE_PRESENT | ADDRESS_SPACE_PAGE_USER;
    if (prot & IPO_PROT_WRITE) pte |= ADDRESS_SPACE_PAGE_WRITABLE;
    return pte;
}

ipo_vaddr_t process_mmap(process_t *proc, ipo_vaddr_t hint, ipo_size_t len, uint32_t prot, uint32_t flags) {
    if (!proc || !proc->address_space || len == 0u) return (ipo_vaddr_t)-1;
    ipo_size_t aligned_len = 0u;
    if (len > SIZE_MAX - 4095u) return (ipo_vaddr_t)-1;
    aligned_len = (len + 4095u) & ~(ipo_size_t)4095u;
    if (aligned_len == 0u) return (ipo_vaddr_t)-1;

    if ((flags & IPO_MAP_FIXED) != 0u) {
        if ((hint & 4095u) != 0u) return (ipo_vaddr_t)-1;
        if (process_munmap(proc, hint, aligned_len) < 0) {
            /* If not inside an existing mmap, ensure free below */
        }
    }

    ipo_reg_t mflags = spin_lock_irqsave(&s_mmap_lock);
    ipo_vaddr_t chosen = 0u;
    if ((flags & IPO_MAP_FIXED) != 0u) {
        if (process_range_free_for_mmap(proc, hint, aligned_len)) chosen = hint;
    } else {
        if (hint >= 0x40000000u && (hint & 4095u) == 0u &&
            process_range_free_for_mmap(proc, hint, aligned_len)) {
            chosen = hint;
        }
        if (chosen == 0u) {
            ipo_vaddr_t cur = 0x40000000u;
            while (cur < (ipo_vaddr_t)0xBF000000u) {
                ipo_vaddr_t end = 0u;
                if (!ipo_vaddr_add_ok(cur, aligned_len, &end) || end > (ipo_vaddr_t)0xBF000000u) break;
                if (process_range_free_for_mmap(proc, cur, aligned_len)) {
                    chosen = cur;
                    break;
                }
                ipo_vaddr_t jump = cur + 4096u;
                for (uint32_t i = 0u; i < proc->mmap_count; i++) {
                    ipo_vaddr_t m0 = proc->mmap_regions[i].base;
                    ipo_vaddr_t m1 = m0 + (ipo_vaddr_t)proc->mmap_regions[i].length;
                    if (cur < m1 && end > m0 && m1 > jump) jump = m1;
                }
                if (proc->heap_chunks) {
                    for (uint32_t i = 0u; i < proc->heap_chunk_count; i++) {
                        ipo_vaddr_t h0 = proc->heap_chunks[i].base;
                        ipo_vaddr_t h1 = proc->heap_chunks[i].limit > h0 ? proc->heap_chunks[i].limit : (h0 + 4096u);
                        if (cur < h1 && end > h0 && h1 > jump) jump = h1;
                    }
                }
                cur = (jump + 4095u) & ~(ipo_vaddr_t)4095u;
            }
        }
    }

    if (chosen == 0u || !process_mmap_ensure_cap_locked(proc, proc->mmap_count + 1u)) {
        spin_unlock_irqrestore(&s_mmap_lock, mflags);
        return (ipo_vaddr_t)-1;
    }

    uint32_t slot_idx = proc->mmap_count++;
    proc->mmap_regions[slot_idx].base = chosen;
    proc->mmap_regions[slot_idx].length = aligned_len;
    proc->mmap_regions[slot_idx].prot = prot;
    spin_unlock_irqrestore(&s_mmap_lock, mflags);

    if (prot != IPO_PROT_NONE) {
        uint32_t pte_flags = process_mmap_pte_flags(prot);
        for (ipo_size_t off = 0u; off < aligned_len; off += 4096u) {
            ipo_paddr_t frame_pa = (ipo_paddr_t)memory_highmem_alloc_page();
            if (!frame_pa) {
                void *frame = memory_page_alloc();
                frame_pa = frame ? (ipo_paddr_t)(uintptr_t)frame : 0u;
            }
            if (!frame_pa ||
                !address_space_map_ex(proc->address_space, chosen + (ipo_vaddr_t)off,
                                      frame_pa, pte_flags, false)) {
                if (frame_pa) process_free_user_frame(frame_pa);
                for (ipo_size_t r = 0u; r < off; r += 4096u) {
                    ipo_paddr_t p = address_space_get_physical(proc->address_space, chosen + (ipo_vaddr_t)r);
                    address_space_unmap_ex(proc->address_space, chosen + (ipo_vaddr_t)r, false);
                    if (p) process_free_user_frame(p);
                }
                if (off > 0u) {
                    smp_tlb_shootdown(address_space_get_root_paddr(proc->address_space) & ~(ipo_paddr_t)0xFFFu, 0u, true);
                }
                mflags = spin_lock_irqsave(&s_mmap_lock);
                for (uint32_t i = 0u; i < proc->mmap_count; i++) {
                    if (proc->mmap_regions[i].base == chosen) {
                        proc->mmap_regions[i] = proc->mmap_regions[--proc->mmap_count];
                        break;
                    }
                }
                spin_unlock_irqrestore(&s_mmap_lock, mflags);
                return (ipo_vaddr_t)-1;
            }
        }
        smp_tlb_shootdown(address_space_get_root_paddr(proc->address_space) & ~(ipo_paddr_t)0xFFFu, 0u, true);
    }
    return chosen;
}

int process_munmap(process_t *proc, ipo_vaddr_t addr, ipo_size_t len) {
    if (!proc || !proc->address_space || (addr & 4095u) != 0u || len == 0u) return -1;
    if (len > SIZE_MAX - 4095u) return -1;
    ipo_size_t aligned_len = (len + 4095u) & ~(ipo_size_t)4095u;
    ipo_vaddr_t un_end = 0u;
    if (!ipo_vaddr_add_ok(addr, aligned_len, &un_end)) return -1;

    ipo_reg_t mflags = spin_lock_irqsave(&s_mmap_lock);
    bool changed = false;
    for (uint32_t i = 0u; i < proc->mmap_count; ) {
        ipo_vaddr_t r0 = proc->mmap_regions[i].base;
        ipo_vaddr_t r1 = r0 + (ipo_vaddr_t)proc->mmap_regions[i].length;
        uint32_t rprot = proc->mmap_regions[i].prot;
        if (un_end <= r0 || addr >= r1) {
            i++;
            continue;
        }
        changed = true;
        if (addr <= r0 && un_end >= r1) {
            proc->mmap_regions[i] = proc->mmap_regions[--proc->mmap_count];
            continue;
        } else if (addr > r0 && un_end < r1) {
            if (!process_mmap_ensure_cap_locked(proc, proc->mmap_count + 1u)) {
                spin_unlock_irqrestore(&s_mmap_lock, mflags);
                return -1;
            }
            proc->mmap_regions[i].length = (ipo_size_t)(addr - r0);
            uint32_t ns = proc->mmap_count++;
            proc->mmap_regions[ns].base = un_end;
            proc->mmap_regions[ns].length = (ipo_size_t)(r1 - un_end);
            proc->mmap_regions[ns].prot = rprot;
            i++;
        } else if (addr <= r0) {
            proc->mmap_regions[i].base = un_end;
            proc->mmap_regions[i].length = (ipo_size_t)(r1 - un_end);
            i++;
        } else {
            proc->mmap_regions[i].length = (ipo_size_t)(addr - r0);
            i++;
        }
    }
    spin_unlock_irqrestore(&s_mmap_lock, mflags);

    if (changed) {
        bool unmapped_any = false;
        (void)process_unmap_page_range(proc->address_space, addr, un_end, &unmapped_any);
        if (unmapped_any) {
            smp_tlb_shootdown(address_space_get_root_paddr(proc->address_space) & ~(ipo_paddr_t)0xFFFu, 0u, true);
        }
    }
    return 0;
}

static bool process_page_owned_by_proc_locked(const process_t *proc, ipo_vaddr_t page) {
    if (proc->binary_base && proc->binary_size) {
        ipo_vaddr_t b0 = (ipo_vaddr_t)PROCESS_HEAP_START;
        ipo_vaddr_t b1 = (b0 + (ipo_vaddr_t)proc->binary_size + 4095u) & ~(ipo_vaddr_t)4095u;
        if (page >= b0 && page < b1) return true;
    }
    if (proc->heap_chunks && proc->heap_chunk_count > 0u) {
        for (uint32_t i = 0u; i < proc->heap_chunk_count; i++) {
            ipo_vaddr_t h0 = proc->heap_chunks[i].base & ~(ipo_vaddr_t)4095u;
            ipo_vaddr_t h1 = (proc->heap_chunks[i].limit + 4095u) & ~(ipo_vaddr_t)4095u;
            if (page >= h0 && page < h1) return true;
        }
    } else if (proc->user_heap_base && proc->user_heap_limit > proc->user_heap_base) {
        ipo_vaddr_t h0 = proc->user_heap_base & ~(ipo_vaddr_t)4095u;
        ipo_vaddr_t h1 = (proc->user_heap_limit + 4095u) & ~(ipo_vaddr_t)4095u;
        if (page >= h0 && page < h1) return true;
    }
    if (proc->mmap_regions) {
        for (uint32_t i = 0u; i < proc->mmap_count; i++) {
            ipo_vaddr_t m0 = proc->mmap_regions[i].base;
            ipo_vaddr_t m1 = m0 + (ipo_vaddr_t)proc->mmap_regions[i].length;
            if (page >= m0 && page < m1) return true;
        }
    }
    return false;
}

int process_mprotect(process_t *proc, ipo_vaddr_t addr, ipo_size_t len, uint32_t prot) {
    if (!proc || !proc->address_space || (addr & 4095u) != 0u || len == 0u) return -1;
    if (len > SIZE_MAX - 4095u) return -1;
    ipo_size_t aligned_len = (len + 4095u) & ~(ipo_size_t)4095u;
    ipo_vaddr_t end = 0u;
    if (!ipo_vaddr_add_ok(addr, aligned_len, &end)) return -1;
    if (addr < 0x100000u || end > (ipo_vaddr_t)0xC0000000u) return -1;

    ipo_reg_t mflags = spin_lock_irqsave(&s_mmap_lock);
    for (ipo_vaddr_t p = addr; p < end; p += 4096u) {
        if (!process_page_owned_by_proc_locked(proc, p)) {
            spin_unlock_irqrestore(&s_mmap_lock, mflags);
            return -1;
        }
    }

    uint32_t extra = 0u;
    for (uint32_t i = 0u; i < proc->mmap_count; i++) {
        ipo_vaddr_t r0 = proc->mmap_regions[i].base;
        ipo_vaddr_t r1 = r0 + (ipo_vaddr_t)proc->mmap_regions[i].length;
        if (end <= r0 || addr >= r1) continue;
        if (addr > r0 && end < r1) extra += 2u;
        else if (addr > r0 || end < r1) extra += 1u;
    }
    if (extra > 0u && !process_mmap_ensure_cap_locked(proc, proc->mmap_count + extra)) {
        spin_unlock_irqrestore(&s_mmap_lock, mflags);
        return -1;
    }

    uint32_t orig_count = proc->mmap_count;
    for (uint32_t i = 0u; i < orig_count; i++) {
        ipo_vaddr_t r0 = proc->mmap_regions[i].base;
        ipo_vaddr_t r1 = r0 + (ipo_vaddr_t)proc->mmap_regions[i].length;
        uint32_t rprot = proc->mmap_regions[i].prot;
        if (end <= r0 || addr >= r1) continue;
        if (addr <= r0 && end >= r1) {
            proc->mmap_regions[i].prot = prot;
        } else if (addr > r0 && end < r1) {
            proc->mmap_regions[i].length = (ipo_size_t)(addr - r0);
            uint32_t mid = proc->mmap_count++;
            proc->mmap_regions[mid].base = addr;
            proc->mmap_regions[mid].length = (ipo_size_t)(end - addr);
            proc->mmap_regions[mid].prot = prot;
            uint32_t right = proc->mmap_count++;
            proc->mmap_regions[right].base = end;
            proc->mmap_regions[right].length = (ipo_size_t)(r1 - end);
            proc->mmap_regions[right].prot = rprot;
        } else if (addr <= r0) {
            proc->mmap_regions[i].base = end;
            proc->mmap_regions[i].length = (ipo_size_t)(r1 - end);
            uint32_t left = proc->mmap_count++;
            proc->mmap_regions[left].base = r0;
            proc->mmap_regions[left].length = (ipo_size_t)(end - r0);
            proc->mmap_regions[left].prot = prot;
        } else {
            proc->mmap_regions[i].length = (ipo_size_t)(addr - r0);
            uint32_t right = proc->mmap_count++;
            proc->mmap_regions[right].base = addr;
            proc->mmap_regions[right].length = (ipo_size_t)(r1 - addr);
            proc->mmap_regions[right].prot = prot;
        }
    }
    spin_unlock_irqrestore(&s_mmap_lock, mflags);

    bool updated_any = false;
    for (ipo_vaddr_t p = addr; p < end; p += 4096u) {
        ipo_paddr_t phys = address_space_get_physical(proc->address_space, p);
        if (prot == IPO_PROT_NONE) {
            /* Keep physical frame intact while stripping PTE_USER so Ring-3 faults. */
            if (phys) {
                if (!address_space_map_ex(proc->address_space, p, phys, ADDRESS_SPACE_PAGE_PRESENT, false)) {
                    if (updated_any) {
                        smp_tlb_shootdown(address_space_get_root_paddr(proc->address_space) & ~(ipo_paddr_t)0xFFFu, 0u, true);
                    }
                    return -1;
                }
                updated_any = true;
            }
        } else {
            uint32_t pte_flags = process_mmap_pte_flags(prot);
            void *frame = phys ? (void *)(uintptr_t)phys : memory_page_alloc();
            if (!frame) {
                if (updated_any) {
                    smp_tlb_shootdown(address_space_get_root_paddr(proc->address_space) & ~(ipo_paddr_t)0xFFFu, 0u, true);
                }
                return -1;
            }
            if (!address_space_map_ex(proc->address_space, p, (ipo_paddr_t)(uintptr_t)frame, pte_flags, false)) {
                if (!phys) memory_page_free(frame);
                if (updated_any) {
                    smp_tlb_shootdown(address_space_get_root_paddr(proc->address_space) & ~(ipo_paddr_t)0xFFFu, 0u, true);
                }
                return -1;
            }
            updated_any = true;
        }
    }
    if (updated_any) {
        smp_tlb_shootdown(address_space_get_root_paddr(proc->address_space) & ~(ipo_paddr_t)0xFFFu, 0u, true);
    }
    return 0;
}

void process_heap_cleanup(process_t *proc) {
    if (!proc) return;
    if (proc->heap_chunk_count > 0) {
        serial_printf("[process] Freed isolated heap for pid=%u: %u chunks\n",
                      proc->pid, proc->heap_chunk_count);
        proc->heap_chunk_count = 0;
    }
    if (proc->heap_chunks) {
        kfree(proc->heap_chunks);
        proc->heap_chunks = NULL;
    }
    proc->heap_chunk_cap = 0;
    if (proc->user_heap_base != 0) {
        serial_printf("[process] Freed isolated heap for pid=%u: slot=%d [0x%x - 0x%x]\n",
                      proc->pid, proc->user_heap_slot, proc->user_heap_base, proc->user_heap_limit);
        proc->user_heap_base = 0;
        proc->user_heap_break = 0;
        proc->user_heap_limit = 0;
        proc->user_heap_slot = -1;
    }
}

bool process_heap_chunk_can_expand(process_t *proc, uint32_t chunk_idx, ipo_vaddr_t new_limit) {
    if (!proc || !proc->heap_chunks || chunk_idx >= proc->heap_chunk_count) return false;
    ipo_vaddr_t cur_limit = proc->heap_chunks[chunk_idx].limit;
    if (new_limit <= cur_limit) return true;

    if ((uint64_t)new_limit > 0xB0000000ULL) return false;
    if (new_limit > cur_limit && !memory_map_is_valid_ram(cur_limit, (ipo_size_t)(new_limit - cur_limit))) {
        return false;
    }

    uint32_t rc = memory_map_get_region_count();
    for (uint32_t i = 0u; i < rc; i++) {
        const memory_region_t *reg = memory_map_get_region(i);
        if (reg && reg->is_usable && reg->used > 0u) {
            if (cur_limit < reg->base + reg->used && new_limit > reg->base) {
                return false;
            }
        }
    }

    for (process_thread_t *th = proc->threads; th; th = th->next) {
        if (th->stack_virtual_top > th->stack_virtual_bottom) {
            ipo_vaddr_t sb = (th->stack_virtual_bottom >= 4096u) ? (th->stack_virtual_bottom - 4096u) : 0u;
            if (cur_limit < th->stack_virtual_top && new_limit > sb) {
                return false;
            }
        }
    }
    if (proc->mmap_regions && proc->mmap_count > 0u) {
        for (uint32_t m = 0u; m < proc->mmap_count; m++) {
            ipo_vaddr_t mb = proc->mmap_regions[m].base;
            ipo_vaddr_t me = mb + (ipo_vaddr_t)proc->mmap_regions[m].length;
            if (cur_limit < me && new_limit > mb) {
                return false;
            }
        }
    }

    for (uint32_t i = 0; i < proc->heap_chunk_count; i++) {
        if (i == chunk_idx) continue;
        ipo_vaddr_t o_base = proc->heap_chunks[i].base;
        ipo_vaddr_t o_end = proc->heap_chunks[i].limit > o_base ?
                            proc->heap_chunks[i].limit : (o_base + 4096u);
        if (cur_limit < o_end && new_limit > o_base) {
            return false;
        }
    }

    ipo_reg_t pflags = spin_lock_irqsave(&s_proc_lock);
    for (process_t *curr = process_list; curr; curr = curr->next) {
        if (curr == proc) continue;
        if (curr->binary_base && curr->binary_size) {
            ipo_vaddr_t b_start = (ipo_vaddr_t)(uintptr_t)curr->binary_base;
            ipo_vaddr_t b_end = 0u;
            if (!ipo_vaddr_add_ok(b_start, curr->binary_size, &b_end) ||
                !ipo_vaddr_align_up_ok(b_end, 4096u, &b_end)) {
                spin_unlock_irqrestore(&s_proc_lock, pflags);
                return false;
            }
            if (cur_limit < b_end && new_limit > b_start) {
                spin_unlock_irqrestore(&s_proc_lock, pflags);
                return false;
            }
        }
        if (curr->heap_chunks && curr->heap_chunk_count > 0) {
            for (uint32_t i = 0; i < curr->heap_chunk_count; i++) {
                ipo_vaddr_t o_base = curr->heap_chunks[i].base;
                ipo_vaddr_t o_end = curr->heap_chunks[i].limit > o_base ?
                                    curr->heap_chunks[i].limit : (o_base + 4096u);
                if (cur_limit < o_end && new_limit > o_base) {
                    spin_unlock_irqrestore(&s_proc_lock, pflags);
                    return false;
                }
            }
        } else if (curr->user_heap_base > 0) {
            ipo_vaddr_t o_base = curr->user_heap_base;
            ipo_vaddr_t o_end = curr->user_heap_limit > curr->user_heap_base ?
                                curr->user_heap_limit : (o_base + 4096u);
            if (cur_limit < o_end && new_limit > o_base) {
                spin_unlock_irqrestore(&s_proc_lock, pflags);
                return false;
            }
        }
        if (curr->mmap_regions && curr->mmap_count > 0u) {
            for (uint32_t m = 0u; m < curr->mmap_count; m++) {
                ipo_vaddr_t mb = curr->mmap_regions[m].base;
                ipo_vaddr_t me = mb + (ipo_vaddr_t)curr->mmap_regions[m].length;
                if (cur_limit < me && new_limit > mb) {
                    spin_unlock_irqrestore(&s_proc_lock, pflags);
                    return false;
                }
            }
        }
        for (process_thread_t *th = curr->threads; th; th = th->next) {
            if (th->stack_virtual_top > th->stack_virtual_bottom) {
                ipo_vaddr_t sb = (th->stack_virtual_bottom >= 4096u) ? (th->stack_virtual_bottom - 4096u) : 0u;
                if (cur_limit < th->stack_virtual_top && new_limit > sb) {
                    spin_unlock_irqrestore(&s_proc_lock, pflags);
                    return false;
                }
            }
        }
    }
    spin_unlock_irqrestore(&s_proc_lock, pflags);
    return true;
}

bool process_heap_can_expand(process_t *proc, ipo_vaddr_t new_limit) {
    if (!proc) return false;
    uint32_t idx = proc->heap_chunk_count > 0 ? proc->heap_chunk_count - 1 : 0;
    return process_heap_chunk_can_expand(proc, idx, new_limit);
}

ipo_vaddr_t process_heap_allocate_new_chunk(process_t *proc, ipo_size_t needed_size) {
    if (!proc || needed_size == 0) {
        return 0;
    }

    bool reuse_empty_active = false;
    uint32_t active_idx = 0;
    if (proc->heap_chunks && proc->heap_chunk_count > 0) {
        active_idx = proc->heap_chunk_count - 1;
        if (proc->heap_chunks[active_idx].brk == proc->heap_chunks[active_idx].base &&
            proc->heap_chunks[active_idx].limit == proc->heap_chunks[active_idx].base) {
            reuse_empty_active = true;
        }
    }
    uint32_t needed_slots = reuse_empty_active ? (active_idx + 1u) : (proc->heap_chunk_count + 1u);
    if (!process_heap_ensure_capacity(proc, needed_slots)) {
        return 0;
    }

    uint64_t total_ram = get_process_heap_capacity();
    ipo_vaddr_t heap_start = get_user_heap_start(total_ram);
    ipo_vaddr_t heap_end = ipo_vaddr_align_down(
        (total_ram > 0 && total_ram < 0xB0000000ULL)
        ? (ipo_vaddr_t)total_ram : (ipo_vaddr_t)0x7FFE0000u, 4096u);

    mem_interval_t *occupied = NULL;
    int occ_count = 0;
    process_collect_occupied_intervals(NULL, proc, reuse_empty_active, active_idx,
                                       heap_start, heap_end, &occupied, &occ_count);

    mem_interval_t *merged = NULL;
    int merged_count = 0;
    int merged_cap = 0;
    for (int i = 0; i < occ_count; i++) {
        if (merged_count == 0) {
            mem_interval_push(&merged, &merged_count, &merged_cap,
                              occupied[i].start, occupied[i].end);
        } else {
            if (occupied[i].start <= merged[merged_count - 1].end) {
                if (occupied[i].end > merged[merged_count - 1].end) {
                    merged[merged_count - 1].end = occupied[i].end;
                }
            } else {
                mem_interval_push(&merged, &merged_count, &merged_cap,
                                  occupied[i].start, occupied[i].end);
            }
        }
    }

    ipo_size_t aligned_needed = (needed_size + 0xFFFu) & ~(ipo_size_t)0xFFFu;
    ipo_vaddr_t current_chunk_end = 0;
    if (proc->heap_chunks && proc->heap_chunk_count > 0) {
        current_chunk_end = proc->heap_chunks[proc->heap_chunk_count - 1].limit;
    }

    ipo_vaddr_t chosen_gap_start = 0;

    ipo_vaddr_t cur_pos = heap_start;
    for (int i = 0; i < merged_count; i++) {
        if (merged[i].start > cur_pos) {
            ipo_vaddr_t gap_start = 0u;
            ipo_vaddr_t gap_end = ipo_vaddr_align_down(merged[i].start, 4096u);
            if (ipo_vaddr_align_up_ok(cur_pos, 4096u, &gap_start) &&
                gap_end > gap_start && (ipo_size_t)(gap_end - gap_start) >= aligned_needed &&
                memory_map_is_valid_ram(gap_start, aligned_needed)) {
                if (gap_start >= current_chunk_end && chosen_gap_start == 0) {
                    chosen_gap_start = gap_start;
                    break;
                }
            }
        }
        if (merged[i].end > cur_pos) {
            cur_pos = merged[i].end;
        }
    }

    if (chosen_gap_start == 0 && heap_end > cur_pos) {
        ipo_vaddr_t gap_start = 0u;
        if (ipo_vaddr_align_up_ok(cur_pos, 4096u, &gap_start) &&
            heap_end > gap_start && (ipo_size_t)(heap_end - gap_start) >= aligned_needed &&
            gap_start >= current_chunk_end &&
            memory_map_is_valid_ram(gap_start, aligned_needed)) {
            chosen_gap_start = gap_start;
        }
    }

    /* Fall back to scanning from heap_start if no gap follows the current chunk */
    if (chosen_gap_start == 0) {
        cur_pos = heap_start;
        for (int i = 0; i < merged_count; i++) {
            if (merged[i].start > cur_pos) {
                ipo_vaddr_t gap_start = 0u;
                ipo_vaddr_t gap_end = ipo_vaddr_align_down(merged[i].start, 4096u);
                if (ipo_vaddr_align_up_ok(cur_pos, 4096u, &gap_start) &&
                    gap_end > gap_start && (ipo_size_t)(gap_end - gap_start) >= aligned_needed &&
                    memory_map_is_valid_ram(gap_start, aligned_needed)) {
                    chosen_gap_start = gap_start;
                    break;
                }
            }
            if (merged[i].end > cur_pos) {
                cur_pos = merged[i].end;
            }
        }
        if (chosen_gap_start == 0 && heap_end > cur_pos) {
            ipo_vaddr_t gap_start = 0u;
            if (ipo_vaddr_align_up_ok(cur_pos, 4096u, &gap_start) &&
                heap_end > gap_start && (ipo_size_t)(heap_end - gap_start) >= aligned_needed &&
                memory_map_is_valid_ram(gap_start, aligned_needed)) {
                chosen_gap_start = gap_start;
            }
        }
    }

    if (merged) kfree(merged);
    if (occupied) kfree(occupied);

    if (chosen_gap_start == 0) {
        serial_printf("[process] Cannot allocate new heap chunk of size %llu KiB for pid=%u (no free gap)\n",
                      (unsigned long long)(needed_size / 1024u), proc->pid);
        return 0;
    }

    uint32_t chunk_idx = reuse_empty_active ? active_idx : proc->heap_chunk_count;
    ipo_vaddr_t chunk_base = chosen_gap_start;
    ipo_vaddr_t chunk_limit = chunk_base + (ipo_vaddr_t)aligned_needed;

    if (!process_update_memory_mappings(proc, chunk_base, aligned_needed, true)) {
        serial_printf("[process] Failed to map new heap chunk at 0x%llx for pid=%u\n",
                      (unsigned long long)chunk_base, proc->pid);
        return 0;
    }

    proc->heap_chunks[chunk_idx].base = chunk_base;
    proc->heap_chunks[chunk_idx].limit = chunk_limit;
    proc->heap_chunks[chunk_idx].brk = chunk_base + needed_size;
    if (!reuse_empty_active) {
        proc->heap_chunk_count++;
    } else if (chunk_idx == 0) {
        proc->user_heap_base = chunk_base;
    }

    proc->user_heap_break = proc->heap_chunks[chunk_idx].brk;
    proc->user_heap_limit = proc->heap_chunks[chunk_idx].limit;

    serial_printf("[process] Discontinuous heap chunk %u allocated for pid=%u: [0x%x - 0x%x] (+%u KiB, total_chunks=%u)\n",
                  chunk_idx, proc->pid, chunk_base, chunk_limit, needed_size / 1024, proc->heap_chunk_count);

    return chunk_base;
}

/* Stream remaining binary chunks across process yields */

void process_demand_load_step(process_t *proc) {
    if (!proc || !proc->demand_loading) return;
    ipo_reg_t dflags = spin_lock_irqsave(&s_demand_lock);
    if (!proc->demand_loading) {
        spin_unlock_irqrestore(&s_demand_lock, dflags);
        return;
    }
    if (proc->demand_loaded_bytes >= proc->demand_total_bytes) {
        proc->demand_loading = false;
        spin_unlock_irqrestore(&s_demand_lock, dflags);
        return;
    }

    uint32_t chunk = 64 * 1024;
    if (proc->demand_loaded_bytes + chunk > proc->demand_total_bytes) {
        chunk = proc->demand_total_bytes - proc->demand_loaded_bytes;
    }
    if (proc->demand_mem_offset + chunk > proc->binary_size) {
        chunk = proc->binary_size > proc->demand_mem_offset ? proc->binary_size - proc->demand_mem_offset : 0;
    }
    ipo_size_t file_off = proc->demand_file_offset;
    ipo_size_t mem_off = proc->demand_mem_offset;
    struct ipo_inode inode_copy = proc->exec_inode;
    void *storage = proc->binary_storage;
    spin_unlock_irqrestore(&s_demand_lock, dflags);

    if (chunk > 0 && storage != NULL) {
        uint8_t *scratch = (uint8_t *)kmalloc(chunk);
        int bytes = -1;
        if (scratch) {
            ipo_fs_lock();
            bytes = inode_read_bytes(&inode_copy, scratch, chunk, file_off);
            ipo_fs_unlock();
        }
        dflags = spin_lock_irqsave(&s_demand_lock);
        if (!proc->demand_loading || proc->binary_storage != storage ||
            proc->demand_file_offset != file_off || proc->demand_mem_offset != mem_off) {
            spin_unlock_irqrestore(&s_demand_lock, dflags);
            if (scratch) kfree(scratch);
            return;
        }
        if (bytes > 0 && scratch) {
            memcpy((uint8_t *)storage + mem_off, scratch, (size_t)bytes);
            bool cur_space = (proc->address_space && get_cpu_sched()->cur_proc == proc);
            if (cur_space || currently_mapped_app == proc) {
                memcpy((uint8_t *)PROCESS_HEAP_START + mem_off, scratch, (size_t)bytes);
            }
            proc->demand_loaded_bytes += (uint32_t)bytes;
            proc->demand_file_offset += (uint32_t)bytes;
            proc->demand_mem_offset += (uint32_t)bytes;
        } else {
            proc->demand_loading = false;
        }
        if (proc->demand_loaded_bytes >= proc->demand_total_bytes) {
            proc->demand_loading = false;
            serial_printf("[demand_loader] pid=%u: complete (%u bytes loaded)\n",
                          proc->pid, proc->demand_total_bytes);
        }
        spin_unlock_irqrestore(&s_demand_lock, dflags);
        if (scratch) kfree(scratch);
    } else {
        dflags = spin_lock_irqsave(&s_demand_lock);
        proc->demand_loading = false;
        spin_unlock_irqrestore(&s_demand_lock, dflags);
    }
}

void process_demand_load_finish(process_t *proc) {
    if (!proc) return;
    while (proc->demand_loading) {
        process_demand_load_step(proc);
    }
}

static int add_memory_block(void *base, ipo_size_t size, uint32_t pid) {
    if (block_count >= max_blocks) {
        int new_max = max_blocks + 16;
        memory_block_t *new_blocks = kmalloc((size_t)new_max * sizeof(memory_block_t));
        if (!new_blocks) return -1;
        
        if (allocated_blocks) {
            memcpy(new_blocks, allocated_blocks, (size_t)block_count * sizeof(memory_block_t));
            kfree(allocated_blocks);
        }
        allocated_blocks = new_blocks;
        max_blocks = new_max;
    }
    
    allocated_blocks[block_count].base = base;
    allocated_blocks[block_count].size = size;
    allocated_blocks[block_count].pid = pid;
    block_count++;
    
    return 0;
}

void process_set_keep_alive(process_t *proc, int enabled) {
    if (proc == NULL) {
        return;
    }

    if (enabled) {
        proc->async_task_count++;
        serial_printf("[process] pid=%u keep_alive++ -> %u\n",
                      proc->pid, proc->async_task_count);
        return;
    }

    bool dropped_to_zero = false;
    if (proc->async_task_count > 0) {
        proc->async_task_count--;
        serial_printf("[process] pid=%u keep_alive-- -> %u\n",
                      proc->pid, proc->async_task_count);
        dropped_to_zero = (proc->async_task_count == 0);
    }

    if (dropped_to_zero && !(proc->is_running && proc == process_get_current())) {
        serial_printf("[process] pid=%u final async cleanup\n", proc->pid);
        proc->is_running = 0;
        if (!process_is_batch_active()) {
            process_t *caller = process_get_current();
            address_space_t *caller_as = (caller && caller != proc) ? caller->address_space : NULL;
            process_cleanup(proc);
            if (caller_as) {
                (void)address_space_activate(caller_as);
            }
            log_process_heap_state("after cleanup");
        }
    }
}

void process_init(void) {
    global_process_heap_used = 0;
    block_count = 0;
    max_blocks = 0;
    allocated_blocks = NULL;
    process_sync_shared_context();
    
    char *cap_mib_str = format_size_mib_exact_dynamic(get_process_heap_capacity());
    printf("[process] Process manager initialized (capacity: %s).\n",
           cap_mib_str ? cap_mib_str : "0 MiB");
    if (cap_mib_str) kfree(cap_mib_str);
}

static void *allocate_process_memory(process_t *proc, ipo_size_t size, uint32_t prot_flags) {
    (void)prot_flags;

    if (proc == NULL || size == 0) {
        return NULL;
    }

    for (int i = 0; i < block_count; i++) {
        if (allocated_blocks[i].pid == 0 && allocated_blocks[i].size >= size) {
            void *addr = allocated_blocks[i].base;
            ipo_size_t old_size = allocated_blocks[i].size;
            
            allocated_blocks[i].pid = proc->pid;
            
            if (old_size > size) {
                if (add_memory_block((uint8_t*)addr + size, old_size - size, 0) < 0) {
                    allocated_blocks[i].size = old_size;
                } else {
                    allocated_blocks[i].size = size;
                }
            }
            
            serial_printf("Reused free block at 0x%llx, size=%llu (was %llu)\n", 
                         (unsigned long long)(uintptr_t)addr,
                         (unsigned long long)size,
                         (unsigned long long)old_size);
            return addr;
        }
    }
    
    ipo_vaddr_t base = (ipo_vaddr_t)PROCESS_HEAP_START + (ipo_vaddr_t)global_process_heap_used;
    uint64_t total_ram = get_process_heap_capacity();
    uint64_t proc_ceil = total_ram;
    ipo_vaddr_t km_base = KMALLOC_HEAP_START;
    if (km_base > (ipo_vaddr_t)PROCESS_HEAP_START && (uint64_t)km_base < proc_ceil) {
        proc_ceil = (uint64_t)km_base;
    }

    if (proc_ceil > 0 && (size > proc_ceil || (uint64_t)base > proc_ceil - size)) {
        serial_printf("[process] Process image arena exhausted: requested base 0x%llx + size %llu exceeds ceiling 0x%llx\n",
                     (unsigned long long)base, (unsigned long long)size, (unsigned long long)proc_ceil);
        return NULL;
    }

    void *addr = (void *)base;

    if (add_memory_block(addr, size, proc->pid) < 0) {
        return NULL;
    }

    global_process_heap_used += size;

    serial_printf("Allocated process memory at end: base=0x%llx, size=%llu, used=%llu\n",
                 (unsigned long long)base, (unsigned long long)size, global_process_heap_used);

    return addr;
}

static void coalesce_free_blocks(void) {
    bool merged = true;
    while (merged) {
        merged = false;
        for (int i = 0; i < block_count; i++) {
            if (allocated_blocks[i].pid != 0) continue;
            uint8_t *end_i = (uint8_t *)allocated_blocks[i].base + allocated_blocks[i].size;

            for (int j = 0; j < block_count; j++) {
                if (i == j || allocated_blocks[j].pid != 0) continue;
                if (end_i == (uint8_t *)allocated_blocks[j].base) {
                    allocated_blocks[i].size += allocated_blocks[j].size;
                    for (int k = j; k < block_count - 1; k++) {
                        allocated_blocks[k] = allocated_blocks[k + 1];
                    }
                    block_count--;
                    merged = true;
                    break;
                }
            }
            if (merged) break;
        }
    }

    /* Trim trailing free blocks from top of heap */
    bool shrunk = true;
    while (shrunk) {
        shrunk = false;
        for (int i = 0; i < block_count; i++) {
            if (allocated_blocks[i].pid == 0) {
                ipo_vaddr_t block_top = (ipo_vaddr_t)(uintptr_t)allocated_blocks[i].base + allocated_blocks[i].size;
                if (block_top == (ipo_vaddr_t)PROCESS_HEAP_START + (ipo_vaddr_t)global_process_heap_used) {
                    global_process_heap_used -= allocated_blocks[i].size;
                    for (int k = i; k < block_count - 1; k++) {
                        allocated_blocks[k] = allocated_blocks[k + 1];
                    }
                    block_count--;
                    shrunk = true;
                    break;
                }
            }
        }
    }
}

static void free_process_memory(process_t *proc, void *addr, ipo_size_t size) {
    (void)proc;
    (void)size;

    for (int i = 0; i < block_count; i++) {
        if (allocated_blocks[i].base == addr) {
            allocated_blocks[i].pid = 0;
            serial_printf("Marked memory as free: base=0x%llx, size=%llu\n", 
                         (unsigned long long)(uintptr_t)addr,
                         (unsigned long long)allocated_blocks[i].size);
            coalesce_free_blocks();
            return;
        }
    }
    
    serial_printf("Warning: tried to free unknown block at 0x%llx\n",
                  (unsigned long long)(uintptr_t)addr);
}

static bool process_any_thread_on_other_cpu(process_t *proc, uint32_t self_cpu) {
    if (!proc) return false;
    for (process_thread_t *th = proc->threads; th; th = th->next) {
        uint32_t cpu = __atomic_load_n(&th->on_cpu, __ATOMIC_ACQUIRE);
        if (cpu != 0xFFFFFFFFu && cpu != self_cpu) {
            return true;
        }
    }
    uint32_t ncpus = smp_get_cpu_count();
    for (uint32_t cpu = 0u; cpu < ncpus; cpu++) {
        if (cpu == self_cpu) continue;
        cpu_sched_t *cs = get_cpu_sched_for(cpu);
        if (__atomic_load_n(&cs->cur_proc, __ATOMIC_ACQUIRE) == proc) {
            return true;
        }
    }
    return false;
}

void process_thread_wake_sleepers(void) {
    uint64_t now_ns = timer_nanos();
    ipo_reg_t sflags = spin_lock_irqsave(&s_sched_lock);
    if (batch_active && batch_procs && batch_proc_count > 0) {
        for (int i = 0; i < batch_proc_count; i++) {
            if (batch_procs[i]) {
                process_thread_wake_sleepers_for_proc(batch_procs[i], now_ns);
            }
        }
        spin_unlock_irqrestore(&s_sched_lock, sflags);
    } else {
        spin_unlock_irqrestore(&s_sched_lock, sflags);
        ipo_reg_t pflags = spin_lock_irqsave(&s_proc_lock);
        for (process_t *curr = process_list; curr; curr = curr->next) {
            process_thread_wake_sleepers_for_proc(curr, now_ns);
        }
        spin_unlock_irqrestore(&s_proc_lock, pflags);
    }
}

static void process_wait_other_cpus_off_proc(process_t *proc) {
    if (!proc) return;
    uint32_t self = smp_get_current_cpu_id();
    while (process_any_thread_on_other_cpu(proc, self)) {
        smp_send_ap_preempt_ipi();
        io_wait();
    }
}

static void process_free_initial_stack(process_t *proc) {
    if (!proc || proc->threads || !proc->address_space || !proc->stack_start) return;
    ipo_size_t sz = proc->stack_size ? proc->stack_size : 4096u;
    bool unmapped_any = false;
    bool freed_any = process_unmap_page_range(proc->address_space, proc->stack_start,
                                              proc->stack_start + sz, &unmapped_any);
    if (unmapped_any) {
        smp_tlb_shootdown(address_space_get_root_paddr(proc->address_space) & ~(ipo_paddr_t)0xFFFu, 0u, true);
    }
    if (!freed_any && proc->stack_base) {
        memory_page_free(proc->stack_base);
    }
    proc->stack_base = NULL;
    proc->stack_start = 0;
    proc->stack_size = 0;
}

static void process_release_execution_memory(process_t *proc) {
    if (!proc || proc->is_running) return;
    if (proc->async_task_count > 0) return;
    if (proc->pid != 0 && wm_has_windows_for_pid(proc->pid)) return;
    __atomic_store_n(&proc->ap_eligible, false, __ATOMIC_RELEASE);
    process_wait_other_cpus_off_proc(proc);
    ipo_fs_cleanup_pid(proc->pid);
    audio_cleanup_streams_for_owner(proc);
    driver_unregister_by_owner(proc);
    input_ext_cleanup_pid(proc->pid);
    irq_cleanup_pid(proc->pid);
    virtio_gpu_destroy_owner_resources(proc->pid);
    dynmod_revoke(proc->pid);

    if (currently_mapped_app == proc) {
        currently_mapped_app = NULL;
    }
    if (proc->binary_base && proc->binary_size &&
        !process_update_memory_mappings(
            proc, (uint32_t)(uintptr_t)proc->binary_base,
            proc->binary_size, false)) {
        serial_printf("[process] failed to restore freed binary mapping for pid=%u\n",
                      proc->pid);
    }
    if (proc->heap_chunks && proc->heap_chunk_count > 0) {
        for (uint32_t i = 0; i < proc->heap_chunk_count; i++) {
            if (proc->heap_chunks[i].limit > proc->heap_chunks[i].base) {
                uint32_t start = proc->heap_chunks[i].base & ~0xFFFu;
                uint32_t end = (proc->heap_chunks[i].limit + 0xFFFu) & ~0xFFFu;
                if (end > start) {
                    process_update_memory_mappings(proc, start, end - start, false);
                }
            }
        }
    } else if (proc->user_heap_limit > proc->user_heap_base) {
        uint32_t start = proc->user_heap_base & ~0xFFFu;
        uint32_t end = (proc->user_heap_limit + 0xFFFu) & ~0xFFFu;
        if (end > start &&
            !process_update_memory_mappings(proc, start, end - start, false)) {
            serial_printf("[process] failed to restore freed heap mapping for pid=%u\n",
                          proc->pid);
        }
    }
    process_mmap_cleanup(proc);
    process_thread_cleanup(proc);

    process_free_initial_stack(proc);
    if (proc->address_space) {
        if (!address_space_activate_kernel() ||
            !address_space_destroy(proc->address_space)) {
            serial_printf("[process] failed to release address space for pid=%u (deferring backing free)\n",
                          proc->pid);
            return;
        } else {
            proc->address_space = NULL;
        }
    }
    if (proc->binary_storage) {
        kfree(proc->binary_storage);
        proc->binary_storage = NULL;
    }
    if (proc->binary_base) {
        free_process_memory(proc, proc->binary_base, proc->binary_size);
        proc->binary_base = NULL;
    }
    proc->stack_base = NULL;
    proc->stack_start = 0;
    proc->stack_ptr = 0;
    process_heap_cleanup(proc);
}

static int setup_arguments(process_t *proc, int argc, char **argv, ipo_vaddr_t *argv_addr_out) {
    if (argc <= 0 || argv == NULL) {
        proc->argc = 0;
        *argv_addr_out = 0;
        return 0;
    }

    char **argv_array = kmalloc((size_t)(argc + 1) * sizeof(char *));
    if (!argv_array) {
        return -1;
    }

    for (int i = 0; i < argc; i++) {
        if (argv[i] == NULL) {
            argc = i;
            break;
        }
        size_t arg_len = strlen(argv[i]) + 1;
        char *arg_copy = kmalloc(arg_len);
        if (!arg_copy) {
            for (int k = 0; k < i; k++) {
                kfree(argv_array[k]);
            }
            kfree(argv_array);
            return -1;
        }
        strcpy(arg_copy, argv[i]);
        argv_array[i] = arg_copy;
    }
    argv_array[argc] = 0;

    proc->argc = argc;
    *argv_addr_out = (ipo_vaddr_t)(uintptr_t)argv_array;
    proc->argv_kernel = argv_array;

    return 0;
}

/* Map an initial 16 KiB stack with an unmapped guard page below; grows on fault. */
static ipo_vaddr_t setup_stack(process_t *proc) {
    if (!proc) return 0;
    if (!proc->address_space) {
        proc->address_space = address_space_create();
        if (!proc->address_space) return 0;
        if (!process_address_space_initialize(proc)) {
            address_space_destroy(proc->address_space);
            proc->address_space = NULL;
            return 0;
        }
    }

    const ipo_size_t initial_pages = 4u;
    const ipo_size_t initial_size = initial_pages * 4096u;
    ipo_vaddr_t stack_top = (ipo_vaddr_t)0xC0000000u;
    ipo_vaddr_t initial_base = stack_top - initial_size;
    ipo_vaddr_t guard_page = initial_base - 4096u;
    void *top_frame = NULL;

    for (ipo_size_t i = 0u; i < initial_pages; i++) {
        ipo_vaddr_t page_vaddr = initial_base + i * 4096u;
        void *frame = memory_page_alloc();
        if (!frame ||
            !address_space_map(proc->address_space, page_vaddr,
                               (ipo_paddr_t)(uintptr_t)frame,
                               ADDRESS_SPACE_PAGE_PRESENT |
                               ADDRESS_SPACE_PAGE_WRITABLE |
                               ADDRESS_SPACE_PAGE_USER)) {
            if (frame) memory_page_free(frame);
            for (ipo_size_t k = 0u; k < i; k++) {
                ipo_vaddr_t p = initial_base + k * 4096u;
                uint32_t phys = address_space_get_physical(proc->address_space, p);
                address_space_unmap(proc->address_space, p);
                if (phys) memory_page_free((void *)(uintptr_t)phys);
            }
            return 0;
        }
        if (i + 1u == initial_pages) {
            top_frame = frame;
        }
    }

    address_space_unmap(proc->address_space, guard_page);

    proc->stack_base = top_frame;
    proc->stack_start = initial_base;
    proc->stack_size = initial_size;
    proc->stack_ptr = stack_top;

    return proc->stack_ptr;
}

int process_adjust_stack_size(process_t *proc, int32_t delta) {
    if (proc == NULL) return -1;
    process_thread_t *th = process_get_current_thread();
    if (!th || th->stack_virtual_top == 0u || !proc->address_space) {
        return (int32_t)proc->stack_size;
    }
    if (delta == 0) {
        return (int32_t)th->stack_size;
    }
    if (delta > 0) {
        ipo_size_t add_bytes = ((ipo_size_t)delta + 4095u) & ~(ipo_size_t)4095u;
        if (add_bytes == 0u || add_bytes > th->stack_virtual_bottom) return -1;
        ipo_vaddr_t target_bottom = th->stack_virtual_bottom - (ipo_vaddr_t)add_bytes;
        if (target_bottom < 0x00100000u) {
            return -1;
        }
        return process_thread_handle_stack_fault(proc, th, target_bottom, 0u, target_bottom)
            ? (int32_t)th->stack_size : -1;
    } else {
        if (delta == INT32_MIN) return -1;
        ipo_size_t sub_bytes = ((ipo_size_t)(-delta)) & ~(ipo_size_t)4095u;
        ipo_size_t cur_size = (ipo_size_t)(th->stack_virtual_top - th->stack_virtual_bottom);
        if (sub_bytes >= cur_size) return (int32_t)th->stack_size;
        ipo_vaddr_t new_bottom = th->stack_virtual_bottom + (ipo_vaddr_t)sub_bytes;
        ipo_vaddr_t cur_sp = (ipo_vaddr_t)(uintptr_t)&delta;
        if (cur_sp >= th->stack_virtual_bottom && cur_sp < th->stack_virtual_top &&
            new_bottom >= (cur_sp & ~(ipo_vaddr_t)4095u)) {
            new_bottom = cur_sp & ~(ipo_vaddr_t)4095u;
            if (new_bottom >= 4096u) new_bottom -= 4096u;
        }
        if (new_bottom <= th->stack_virtual_bottom) {
            return (int32_t)th->stack_size;
        }
        for (ipo_vaddr_t p = th->stack_virtual_bottom; p < new_bottom; p += 4096u) {
            ipo_paddr_t phys = address_space_get_physical(proc->address_space, p);
            if (phys) {
                address_space_unmap(proc->address_space, p);
                memory_page_free((void *)(uintptr_t)phys);
                if (th->stack_allocated_pages > 0u) th->stack_allocated_pages--;
            }
        }
        th->stack_virtual_bottom = new_bottom;
        th->guard_page_addr = (new_bottom >= 4096u) ? (new_bottom - 4096u) : 0u;
        th->stack_size = (ipo_size_t)(th->stack_virtual_top - th->stack_virtual_bottom);
        if (th->is_main) {
            proc->stack_start = th->stack_virtual_bottom;
            proc->stack_size = th->stack_size;
        }
        return (int32_t)th->stack_size;
    }
}

void process_cleanup(process_t *proc) {
    if (!proc) return;
    
    serial_printf("Cleaning up process %d\n", proc->pid);
    if (process_is_batch_active()) {
        audio_cleanup_streams_for_owner(proc);
    } else {
        audio_cleanup_streams_for_owner(proc);
        audio_stop_all();
    }

    if (proc->async_task_count > 0) {
        proc->is_running = 0;
        return;
    }
    ipc_process_terminated(proc->pid);
    __atomic_store_n(&proc->ap_eligible, false, __ATOMIC_RELEASE);
    process_wait_other_cpus_off_proc(proc);
    ipo_fs_cleanup_pid(proc->pid);
    wm_destroy_windows_for_pid(proc->pid);
    utf_stream_free(&proc->utf_stream);
    driver_unregister_by_owner(proc);
    input_ext_cleanup_pid(proc->pid);
    irq_cleanup_pid(proc->pid);
    virtio_gpu_destroy_owner_resources(proc->pid);
    dynmod_revoke(proc->pid);
    process_mmap_cleanup(proc);
    process_thread_cleanup(proc);
    arch_context_destroy(&proc->arch_ctx);

    process_free_initial_stack(proc);

    if (proc->binary_base && proc->binary_size &&
        !process_update_memory_mappings(
            proc, (uint32_t)(uintptr_t)proc->binary_base,
            proc->binary_size, false)) {
        serial_printf("[process] failed to restore cleaned binary mapping for pid=%u\n",
                      proc->pid);
    }
    if (proc->heap_chunks && proc->heap_chunk_count > 0) {
        for (uint32_t i = 0; i < proc->heap_chunk_count; i++) {
            if (proc->heap_chunks[i].limit > proc->heap_chunks[i].base) {
                uint32_t start = proc->heap_chunks[i].base & ~0xFFFu;
                uint32_t end = (proc->heap_chunks[i].limit + 0xFFFu) & ~0xFFFu;
                if (end > start) {
                    process_update_memory_mappings(proc, start, end - start, false);
                }
            }
        }
    } else if (proc->user_heap_limit > proc->user_heap_base) {
        uint32_t start = proc->user_heap_base & ~0xFFFu;
        uint32_t end = (proc->user_heap_limit + 0xFFFu) & ~0xFFFu;
        if (end > start &&
            !process_update_memory_mappings(proc, start, end - start, false)) {
            serial_printf("[process] failed to restore cleaned heap mapping for pid=%u\n",
                          proc->pid);
        }
    }
    if (proc->address_space) {
        if (!address_space_activate_kernel() ||
            !address_space_destroy(proc->address_space)) {
            serial_printf("[process] failed to release address space for pid=%u (deferring backing free)\n",
                          proc->pid);
            return;
        } else {
            proc->address_space = NULL;
        }
    }
    
    if (currently_mapped_app == proc) {
        currently_mapped_app = NULL;
    }

    if (batch_displayed_fg == proc) {
        batch_displayed_fg = NULL;
    }

    if (proc->binary_storage) {
        kfree(proc->binary_storage);
        proc->binary_storage = NULL;
    }

    if (proc->binary_base) {
        free_process_memory(proc, proc->binary_base, proc->binary_size);
        proc->binary_base = NULL;
    }

    proc->stack_base = NULL;

    if (proc->name) {
        kfree(proc->name);
        proc->name = NULL;
    }

    if (proc->return_format) {
        kfree(proc->return_format);
        proc->return_format = NULL;
    }

    ipo_reg_t pflags = spin_lock_irqsave(&s_proc_lock);
    if (!proc->text_screen_shared) {
        bool ownership_transferred = false;
        if (proc->text_vram_backup) {
            for (process_t *other = process_list; other; other = other->next) {
                if (other != proc && other->text_screen_shared &&
                    other->text_vram_backup == proc->text_vram_backup) {
                    other->text_screen_shared = false;
                    ownership_transferred = true;
                    break;
                }
            }
        }
        if (!ownership_transferred) {
            if (proc->text_vram_backup) {
                kfree(proc->text_vram_backup);
            }
            if (proc->scroll_top_buffer) {
                kfree(proc->scroll_top_buffer);
            }
            if (proc->scroll_bottom_buffer) {
                kfree(proc->scroll_bottom_buffer);
            }
        }
    }
    spin_unlock_irqrestore(&s_proc_lock, pflags);
    if (proc->gfx_vram_backup) {
        kfree(proc->gfx_vram_backup);
    }
    if (proc->gfx_palette_backup) {
        kfree(proc->gfx_palette_backup);
    }
    proc->text_vram_backup = NULL;
    proc->scroll_top_buffer = NULL;
    proc->scroll_bottom_buffer = NULL;
    proc->scroll_top_count = 0;
    proc->scroll_bottom_count = 0;
    proc->gfx_vram_backup = NULL;
    proc->gfx_palette_backup = NULL;

    if (proc->text_output_buf) {
        kfree(proc->text_output_buf);
        proc->text_output_buf = NULL;
        proc->text_output_len = 0;
        proc->text_output_cap = 0;
    }
    
    if (proc->argv_kernel) {
        char **argv_array = (char **)proc->argv_kernel;
        
        for (int i = 0; i < proc->argc; i++) {
            if (argv_array[i]) {
                kfree((void*)argv_array[i]);
            }
        }
        
        kfree(argv_array);
        proc->argv_kernel = NULL;
    }
    
    ipo_reg_t uflags = spin_lock_irqsave(&s_proc_lock);
    if (process_list == proc) {
        process_list = proc->next;
    } else {
        process_t *prev = process_list;
        while (prev && prev->next != proc) {
            prev = prev->next;
        }
        if (prev) {
            prev->next = proc->next;
        }
    }
    bool list_empty = (process_list == NULL);
    spin_unlock_irqrestore(&s_proc_lock, uflags);

    if (get_cpu_sched()->cur_proc == proc) {
        get_cpu_sched()->cur_proc = NULL;
    }

    process_heap_cleanup(proc);

    process_return_val_free_fields(&proc->return_val);
    kfree(proc);

    if (list_empty) {
        global_process_heap_used = 0;
        block_count = 0;
        syscall_reset_user_heap();
        keyboard_set_app_input_mode(false);
        terminal_unlock_input();
        serial_printf("[process] All processes terminated, heap reset to 0\n");
    }
}

void process_crash_exit(void) {
    process_emergency_crash_exit();
}

void process_emergency_crash_exit(void) {
    arch_irq_disable();
    arch_stack_set_sp(trap_get_current_cpu_exception_stack_top());
    address_space_force_unlock();
    ipc_force_unlock();
    ipo_fs_force_unlock_self();
    audio_force_unlock();
    vga_gfx_force_unlock_self();
    ws_switch_force_unlock_self();
    wm_force_unlock_self();
    virtio_gpu_force_unlock_self();
    process_t *proc = process_cur_slot();
    if (proc != NULL) {

        audio_cleanup_streams_for_owner(proc);
        wm_destroy_windows_for_pid(proc->pid);
        async_stop_tasks_by_owner(proc);
        proc->async_task_count = 0;
        driver_unregister_by_owner(proc);
        input_ext_cleanup_pid(proc->pid);
        irq_cleanup_pid(proc->pid);
        (void)virtio_gpu_try_destroy_owner_resources(proc->pid);
        dynmod_revoke(proc->pid);

        process_thread_main_exit(proc);
        __atomic_store_n(&proc->is_running, 0, __ATOMIC_RELEASE);
        ipc_process_terminated(proc->pid);
        proc->completed_and_acknowledged = true;
        proc->exit_code = 139;
        last_exit_code = 139;

        process_return_val_reset(&proc->return_val);
        proc->return_val.type = PROC_RET_INT;
        process_return_val_set_type_name(&proc->return_val, "int");
        proc->return_val.int_val = 139;
        proc->return_val.raw_eax = 139;
        process_return_val_set_str(&proc->return_val, "139");
        process_return_val_add_arg(&proc->return_val, "139");
        process_return_val_copy(&last_return_val, &proc->return_val);

        if (!vga_is_graphics_mode()) {
            vga_sanitize_text_vram();
        }

        serial_printf("[process] pid=%u emergency terminated by CPU exception\n", proc->pid);

        cpu_sched_t *cs = get_cpu_sched();
        if (cs->in_process_context && cs->scheduler_esp != 0u) {
            cs->in_process_context = false;
            process_thread_t *th = cs->current_thread ? cs->current_thread : proc->current_thread;
            if (th) {
                process_switch_context(&th->context_sp, cs->scheduler_esp);
            } else {
                process_switch_context(&proc->stack_ptr, cs->scheduler_esp);
            }
        }
    }

    while (1) {
        process_yield();
    }
}


typedef struct custom_binfmt {
    char *name;
    uint8_t *magic;
    uint32_t magic_len;
    uint32_t offset;
    char *runner_path;
    struct custom_binfmt *next;
} custom_binfmt_t;

static custom_binfmt_t *g_binfmt_list = NULL;

int binfmt_register(const char *name, const uint8_t *magic, uint32_t magic_len,
                    uint32_t offset, const char *runner_path) {
    if (!magic || magic_len == 0 || !runner_path) {
        return -1;
    }

    custom_binfmt_t *entry = (custom_binfmt_t *)kmalloc(sizeof(custom_binfmt_t));
    if (!entry) {
        return -1;
    }

    entry->name = name ? kstrdup(name) : kstrdup("unnamed");
    entry->runner_path = kstrdup(runner_path);
    entry->magic = (uint8_t *)kmalloc(magic_len);

    if (!entry->name || !entry->runner_path || !entry->magic) {
        if (entry->name) kfree(entry->name);
        if (entry->runner_path) kfree(entry->runner_path);
        if (entry->magic) kfree(entry->magic);
        kfree(entry);
        return -1;
    }

    memcpy(entry->magic, magic, magic_len);
    entry->magic_len = magic_len;
    entry->offset = offset;

    ipo_reg_t bflags = spin_lock_irqsave(&s_binfmt_lock);
    entry->next = g_binfmt_list;
    g_binfmt_list = entry;
    spin_unlock_irqrestore(&s_binfmt_lock, bflags);

    serial_printf("[binfmt] Registered format '%s': magic_len=%u offset=%u runner='%s'\n",
                  entry->name, magic_len, offset, entry->runner_path);
    return 0;
}

int binfmt_unregister(const char *name) {
    if (!name) return -1;
    ipo_reg_t bflags = spin_lock_irqsave(&s_binfmt_lock);
    custom_binfmt_t **curr = &g_binfmt_list;
    while (*curr) {
        custom_binfmt_t *entry = *curr;
        if (strcmp(entry->name, name) == 0) {
            *curr = entry->next;
            spin_unlock_irqrestore(&s_binfmt_lock, bflags);
            if (entry->name) kfree(entry->name);
            if (entry->runner_path) kfree(entry->runner_path);
            if (entry->magic) kfree(entry->magic);
            kfree(entry);
            serial_printf("[binfmt] Unregistered format '%s'\n", name);
            return 0;
        }
        curr = &entry->next;
    }
    spin_unlock_irqrestore(&s_binfmt_lock, bflags);
    return -1;
}

void binfmt_list(void) {
    ipo_reg_t bflags = spin_lock_irqsave(&s_binfmt_lock);
    size_t cnt = 0u;
    for (custom_binfmt_t *f = g_binfmt_list; f != NULL; f = f->next) cnt++;
    if (cnt == 0u) {
        spin_unlock_irqrestore(&s_binfmt_lock, bflags);
        printf("No custom executable formats registered (bare-metal default only).\n");
        return;
    }
    char **names = (char **)kmalloc(cnt * sizeof(char *));
    char **runners = (char **)kmalloc(cnt * sizeof(char *));
    uint32_t *offsets = (uint32_t *)kmalloc(cnt * sizeof(uint32_t));
    uint32_t *mlens = (uint32_t *)kmalloc(cnt * sizeof(uint32_t));
    size_t i = 0u;
    for (custom_binfmt_t *f = g_binfmt_list; f != NULL && i < cnt; f = f->next) {
        if (names) names[i] = f->name ? kstrdup(f->name) : NULL;
        if (runners) runners[i] = f->runner_path ? kstrdup(f->runner_path) : NULL;
        if (offsets) offsets[i] = f->offset;
        if (mlens) mlens[i] = f->magic_len;
        i++;
    }
    spin_unlock_irqrestore(&s_binfmt_lock, bflags);

    printf("Registered executable formats:\n");
    for (size_t j = 0u; j < i; j++) {
        printf(" - [%s] offset=%u magic_len=%u -> runner='%s'\n",
               (names && names[j]) ? names[j] : "?",
               offsets ? offsets[j] : 0u,
               mlens ? mlens[j] : 0u,
               (runners && runners[j]) ? runners[j] : "?");
        if (names && names[j]) kfree(names[j]);
        if (runners && runners[j]) kfree(runners[j]);
    }
    if (names) kfree(names);
    if (runners) kfree(runners);
    if (offsets) kfree(offsets);
    if (mlens) kfree(mlens);
}

static bool binfmt_find_match_copy(const uint8_t *hdr, uint32_t hdr_len,
                                   const char *actual_path,
                                   char **out_name, char **out_runner) {
    if (out_name) *out_name = NULL;
    if (out_runner) *out_runner = NULL;
    if (!hdr || hdr_len == 0) return false;
    ipo_reg_t bflags = spin_lock_irqsave(&s_binfmt_lock);
    bool matched = false;
    for (custom_binfmt_t *f = g_binfmt_list; f != NULL; f = f->next) {
        if (hdr_len >= f->offset + f->magic_len &&
            memcmp(hdr + f->offset, f->magic, f->magic_len) == 0) {
            if (actual_path && (strcmp(actual_path, f->runner_path) == 0 ||
                                strstr(f->runner_path, actual_path) != NULL)) {
                continue;
            }
            if (out_name) *out_name = f->name ? kstrdup(f->name) : NULL;
            if (out_runner) *out_runner = f->runner_path ? kstrdup(f->runner_path) : NULL;
            matched = true;
            break;
        }
    }
    spin_unlock_irqrestore(&s_binfmt_lock, bflags);
    return matched;
}

static char **binfmt_split_cmd(const char *cmd, int *out_count) {
    if (!cmd || !out_count) return NULL;
    *out_count = 0;

    int cap = 4;
    int count = 0;
    char **argv = (char **)kmalloc((size_t)cap * sizeof(char *));
    if (!argv) return NULL;

    const char *p = cmd;
    while (*p) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;

        const char *start = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        size_t len = (size_t)(p - start);

        char *token = (char *)kmalloc(len + 1);
        if (!token) {
            for (int i = 0; i < count; i++) kfree(argv[i]);
            kfree(argv);
            return NULL;
        }
        memcpy(token, start, len);
        token[len] = '\0';

        if (count >= cap) {
            int new_cap = cap * 2;
            char **new_argv = (char **)kmalloc((size_t)new_cap * sizeof(char *));
            if (!new_argv) {
                kfree(token);
                for (int i = 0; i < count; i++) kfree(argv[i]);
                kfree(argv);
                return NULL;
            }
            for (int i = 0; i < count; i++) new_argv[i] = argv[i];
            kfree(argv);
            argv = new_argv;
            cap = new_cap;
        }
        argv[count++] = token;
    }

    *out_count = count;
    return argv;
}

static uint32_t binfmt_max_header_needed(void) {
    uint32_t max_needed = 0;
    ipo_reg_t bflags = spin_lock_irqsave(&s_binfmt_lock);
    for (custom_binfmt_t *f = g_binfmt_list; f != NULL; f = f->next) {
        uint32_t needed = f->offset + f->magic_len;
        if (needed > max_needed) {
            max_needed = needed;
        }
    }
    spin_unlock_irqrestore(&s_binfmt_lock, bflags);
    return max_needed;
}

/* Load raw flat binary directly at PROCESS_HEAP_START */
static int exec_load(process_t *proc, struct ipo_inode *stat) {
    if (!proc || !stat || stat->size == 0 || stat->size > 0xFFFFF000ULL) {
        return -1;
    }

    uint32_t total_memsz = ((uint32_t)stat->size + 4095u) & ~4095u;
    void *mem = allocate_process_memory(proc, total_memsz, PROT_READ | PROT_WRITE | PROT_EXEC);
    if (!mem) {
        serial_printf("[exec_load] Failed to allocate %u bytes of process memory for '%s'\n",
                      total_memsz, proc->name ? proc->name : "unknown");
        return -1;
    }
    memset(mem, 0, total_memsz);

    int read_bytes = inode_read_bytes(stat, mem, (uint32_t)stat->size, 0);
    if (read_bytes < 0 || (uint32_t)read_bytes < (uint32_t)stat->size) {
        free_process_memory(proc, mem, total_memsz);
        serial_printf("[exec_load] Failed to read '%s' from inode (%d < %u)\n",
                      proc->name ? proc->name : "unknown", read_bytes, (uint32_t)stat->size);
        return -1;
    }

    proc->demand_loading = false;
    proc->demand_loaded_bytes = stat->size;
    proc->demand_total_bytes = stat->size;
    proc->exec_inode = *stat;

    proc->binary_base = mem;
    proc->binary_size = total_memsz;
    proc->entry_point = PROCESS_HEAP_START;
    proc->data_offset = 0;
    proc->data_size = total_memsz;
    proc->code_mapped = true;
    proc->binary_storage = NULL;

    serial_printf("[exec_load] Bare-metal loaded '%s': size=%u, mem_size=%u, entry=0x%x\n",
                  proc->name ? proc->name : "unknown", (uint32_t)stat->size, total_memsz, proc->entry_point);

    return 0;
}


process_t *process_spawn(const char *path, int argc, char **argv) {
    if (path == NULL) {
        return NULL;
    }
 
    char *resolved = NULL;
    const char *actual_path = path;
    if (path[0] != '/') {
        resolved = resolve_command_path(path);
        if (resolved != NULL) {
            actual_path = resolved;
        }
    }
 
    serial_printf("process_spawn: %s (actual=%s), argc=%d\n", path, actual_path, argc);
 
    struct ipo_inode stat;
    ipo_fs_lock();
    bool stat_ok = ipo_fs_stat(actual_path, &stat);
    ipo_fs_unlock();
    if (!stat_ok) {
        printf("File not found: %s\n", actual_path);
        process_set_last_exit_code(127);
        if (resolved != NULL) kfree(resolved);
        return NULL;
    }
 
    if ((stat.mode & IPO_INODE_TYPE_DIR) != 0) {
        printf("Cannot execute '%s': is a directory\n", actual_path);
        process_set_last_exit_code(126);
        if (resolved != NULL) kfree(resolved);
        return NULL;
    }
 
    if (stat.size == 0) {
        printf("Cannot execute '%s': file is empty\n", actual_path);
        process_set_last_exit_code(126);
        if (resolved != NULL) kfree(resolved);
        return NULL;
    }

    /* Match registered binary format magic headers */
    uint32_t max_hdr = binfmt_max_header_needed();
    if (max_hdr > 0 && stat.size > 0) {
        uint32_t to_read = (uint32_t)stat.size < max_hdr ? (uint32_t)stat.size : max_hdr;
        uint8_t *hdr_buf = (uint8_t *)kmalloc(to_read);
        if (hdr_buf != NULL) {
            int n = inode_read_bytes(&stat, hdr_buf, to_read, 0);
            if (n > 0) {
                static volatile int spawn_depth = 0;
                char *fmt_name = NULL;
                char *fmt_runner = NULL;
                bool matched_fmt = binfmt_find_match_copy(hdr_buf, (uint32_t)n, actual_path,
                                                          &fmt_name, &fmt_runner);
                if (matched_fmt && fmt_runner) {
                    serial_printf("[process_spawn] Matching format '%s', launching runner '%s' for '%s'\n",
                                  fmt_name ? fmt_name : "?", fmt_runner, actual_path);

                    int runner_argc = 0;
                    char **runner_argv = binfmt_split_cmd(fmt_runner, &runner_argc);
                    if (runner_argv && runner_argc > 0) {
                        int extra_args = (argc > 1) ? (argc - 1) : 0;
                        int total_argc = runner_argc + 1 + extra_args;
                        char **new_argv = (char **)kmalloc((size_t)(total_argc + 1) * sizeof(char *));
                        if (new_argv) {
                            int out_idx = 0;
                            for (int i = 0; i < runner_argc; i++) {
                                new_argv[out_idx++] = runner_argv[i];
                            }
                            new_argv[out_idx++] = (char *)actual_path;
                            for (int i = 1; i < argc; i++) {
                                new_argv[out_idx++] = argv[i];
                            }
                            new_argv[out_idx] = NULL;

                            __atomic_fetch_add(&spawn_depth, 1, __ATOMIC_SEQ_CST);
                            process_t *child = process_spawn(runner_argv[0], total_argc, new_argv);
                            __atomic_fetch_sub(&spawn_depth, 1, __ATOMIC_SEQ_CST);

                            kfree(new_argv);
                            for (int i = 0; i < runner_argc; i++) {
                                kfree(runner_argv[i]);
                            }
                            kfree(runner_argv);
                            if (fmt_name) kfree(fmt_name);
                            if (fmt_runner) kfree(fmt_runner);
                            kfree(hdr_buf);
                            if (resolved != NULL) kfree(resolved);
                            return child;
                        }
                        for (int i = 0; i < runner_argc; i++) {
                            kfree(runner_argv[i]);
                        }
                        kfree(runner_argv);
                    }
                    if (fmt_name) kfree(fmt_name);
                    if (fmt_runner) kfree(fmt_runner);
                } else {
                    if (fmt_name) kfree(fmt_name);
                    if (fmt_runner) kfree(fmt_runner);
                }
            }
            kfree(hdr_buf);
        }
    }

    if (process_list == NULL) {
        global_process_heap_used = 0;
        block_count = 0;
    }

    log_process_heap_state("before spawn");

    process_t *proc = kmalloc(sizeof(process_t));
    if (!proc) {
        printf("Failed to allocate process structure\n");
        if (resolved != NULL) kfree(resolved);
        return NULL;
    }

    memset(proc, 0, sizeof(process_t));
    proc->pid = allocate_pid();
    proc->is_running = 1;
    proc->name = kstrdup(actual_path);
    proc->wants_graphics = false;
    if (!process_heap_init(proc)) {
        printf("Cannot allocate isolated heap for '%s' (out of memory)\n", actual_path);
        process_set_last_exit_code(126);
        if (proc->name) kfree(proc->name);
        kfree(proc);
        if (resolved != NULL) kfree(resolved);
        return NULL;
    }

    ipo_reg_t pflags = spin_lock_irqsave(&s_proc_lock);
    proc->next = process_list;
    process_list = proc;
    spin_unlock_irqrestore(&s_proc_lock, pflags);

    int load_res = exec_load(proc, &stat);
    if (resolved != NULL) kfree(resolved);
 
    if (load_res < 0) {
        printf("Cannot execute '%s': not an executable format\n", actual_path);
        process_set_last_exit_code(126);
        process_cleanup(proc);
        return NULL;
    }
 
    ipo_vaddr_t argv_addr = 0;
    if (setup_arguments(proc, argc, argv, &argv_addr) < 0) {
        printf("Failed to setup arguments\n");
        process_set_last_exit_code(126);
        process_cleanup(proc);
        return NULL;
    }
 
    if (setup_stack(proc) == 0) {
        printf("Failed to allocate process stack\n");
        process_set_last_exit_code(126);
        process_cleanup(proc);
        return NULL;
    }
 
    if (proc->binary_base == NULL || proc->binary_size == 0 ||
        proc->entry_point < PROCESS_HEAP_START) {
        printf("[process] pid=%u: invalid app image, closing process safely\n", proc->pid);
        process_set_last_exit_code(126);
        process_cleanup(proc);
        return NULL;
    }
 
    arch_stack_state_t init_st = {
        .stack_base = (ipo_vaddr_t)(uintptr_t)proc->stack_base,
        .stack_size = proc->stack_size ? proc->stack_size : 4096u,
        .virtual_top = (ipo_vaddr_t)0xC0000000u,
        .virtual_bottom = proc->stack_start ? proc->stack_start : (ipo_vaddr_t)(0xC0000000u - 4096u),
        .guard_page = 0u,
        .sp = 0u
    };
    if (arch_context_prepare_phys_page(&proc->arch_ctx, &init_st,
                                       (ipo_vaddr_t)(uintptr_t)process_trampoline,
                                       (ipo_uarg_t)proc->pid,
                                       (ipo_paddr_t)(uintptr_t)proc->stack_base,
                                       &proc->stack_ptr) < 0) {
        printf("Failed to initialize process context\n");
        process_set_last_exit_code(126);
        process_cleanup(proc);
        return NULL;
    }

    if (!process_thread_init(proc)) {
        printf("Failed to initialize main thread\n");
        process_set_last_exit_code(126);
        process_cleanup(proc);
        return NULL;
    }
    if (!proc->address_space) {
        proc->address_space = address_space_create();
        if (!proc->address_space) {
            printf("Failed to create address space for process\n");
            process_set_last_exit_code(126);
            process_cleanup(proc);
            return NULL;
        }
        if (!process_address_space_initialize(proc)) {
            printf("Failed to isolate process memory mappings\n");
            process_set_last_exit_code(126);
            process_cleanup(proc);
            return NULL;
        }
    }
    serial_printf("[paging] pid=%u address_space=%p\n", proc->pid,
                  (void *)proc->address_space);
    __atomic_store_n(&proc->ap_eligible, true, __ATOMIC_RELEASE);
    process_signal_ap_work_available();
 
    serial_printf("Process %d ready: entry=0x%x, argc=%d\n",
           proc->pid, proc->entry_point, proc->argc);
 
    return proc;
}

static int *last_batch_exit_codes = NULL;
static int last_batch_exit_codes_cap = 0;
static int last_batch_count = 0;

int process_get_batch_exit_code(int idx) {
    if (idx >= 0 && idx < last_batch_count && last_batch_exit_codes) {
        return last_batch_exit_codes[idx];
    }
    return 0;
}

static process_t *process_terminate_workspace(int closing_wid, bool interrupt, bool *out_interrupted) {
    if (!batch_active || !batch_procs || batch_proc_count <= 0) {
        return NULL;
    }

    bool closing_had_gfx = false;
    for (int i = 0; i < batch_proc_count; i++) {
        process_t *p = batch_procs[i];
        if (!p || p->window_id != closing_wid) continue;

        if (p->is_wm_app || p->wants_graphics) {
            closing_had_gfx = true;
        }

        if (p->is_running) {
            p->is_running = 0;
            if (interrupt) {
                if (out_interrupted) *out_interrupted = true;
                p->exit_code = 130;
                process_return_val_reset(&p->return_val);
                p->return_val.type = PROC_RET_INT;
                process_return_val_set_type_name(&p->return_val, "int");
                p->return_val.int_val = 130;
                p->return_val.raw_eax = 130;
                process_return_val_set_str(&p->return_val, "130");
                process_return_val_add_arg(&p->return_val, "130");
                last_exit_code = 130;
            }
        }
        async_stop_tasks_by_owner(p);
        p->async_task_count = 0;
        /* Mark acknowledged before destroying WM windows so wm_handle_window_list_changed
         * / process_on_wm_windows_empty cannot refocus this closing workspace. */
        p->completed_and_acknowledged = true;
        wm_destroy_windows_for_pid(p->pid);
        process_release_execution_memory(p);
        if (!p->text_screen_shared) {
            if (p->text_vram_backup) kfree(p->text_vram_backup);
            if (p->scroll_top_buffer) kfree(p->scroll_top_buffer);
            if (p->scroll_bottom_buffer) kfree(p->scroll_bottom_buffer);
        }
        if (p->gfx_vram_backup) kfree(p->gfx_vram_backup);
        if (p->gfx_palette_backup) kfree(p->gfx_palette_backup);
        p->text_vram_backup = NULL;
        p->scroll_top_buffer = NULL;
        p->scroll_bottom_buffer = NULL;
        p->scroll_top_count = 0;
        p->scroll_bottom_count = 0;
        p->gfx_vram_backup = NULL;
        p->gfx_palette_backup = NULL;
    }

    if (closing_had_gfx && !process_batch_has_live_work() && wm_get_window_count() == 0) {
        for (int i = 0; i < batch_proc_count; i++) {
            process_t *p = batch_procs[i];
            if (p && !p->is_running && p->async_task_count == 0) {
                p->completed_and_acknowledged = true;
            }
        }
        return NULL;
    }

    for (int i = 0; i < batch_proc_count; i++) {
        if (batch_procs[i] && process_is_active_or_has_windows(batch_procs[i])) {
            return batch_procs[i];
        }
    }
    return NULL;
}

bool process_close_current_workspace(void) {
    if (!batch_active || !batch_separate_windows || !batch_procs || batch_proc_count <= 0) {
        return false;
    }

    process_t *fg = process_get_displayed_foreground();
    if (!fg) fg = process_get_foreground();
    if (!fg) return false;

    int closing_wid = fg->window_id;
    process_t *next_fg = process_terminate_workspace(closing_wid, false, NULL);
    if (next_fg) {
        serial_printf("[proc] window %d closed by WM Close, auto-switching to %s\n",
                      closing_wid, next_fg->name);
        if (wm_session_active() && wm_get_window_count() == 0 &&
            !batch_wm_was_active && !next_fg->is_wm_app &&
            !workspace_has_wm_app(next_fg->window_id)) {
            wm_session_stop();
        }
        process_set_foreground(next_fg);
    } else {
        batch_foreground_proc = NULL;
        batch_displayed_fg = NULL;
        process_shared_ctx_t *ctx = process_get_shared_context();
        if (ctx && ctx->magic == PROCESS_SHARED_MAGIC) {
            ctx->batch_displayed_fg = NULL;
        }
        process_sync_shared_context();
        if (!batch_wm_was_active && wm_session_active() && wm_get_window_count() == 0) {
            wm_session_stop();
        }
    }
    return true;
}

/* Run processes concurrently; matching window_ids share a virtual text screen. */
int process_run_batch_windows(process_t **procs, int count, const int *window_ids) {
    if (!procs || count <= 0 || !window_ids) return -1;

    int unique_wids = 0;
    for (int i = 0; i < count; i++) {
        if (!procs[i]) continue;
        bool seen = false;
        for (int k = 0; k < i; k++) {
            if (procs[k] && window_ids[k] == window_ids[i]) {
                seen = true;
                break;
            }
        }
        if (!seen) unique_wids++;
    }

    bool separate_windows = (unique_wids > 1);

    for (int i = 0; i < count; i++) {
        if (procs[i]) {
            procs[i]->window_id = window_ids[i];
            procs[i]->text_screen_shared = false;
        }
    }

    if (separate_windows) {
        /* First process per window_id owns the text/scroll buffers; siblings share them. */
        for (int i = 0; i < count; i++) {
            if (!procs[i]) continue;
            int wid = procs[i]->window_id;

            process_t *owner = NULL;
            for (int k = 0; k < i; k++) {
                if (procs[k] && procs[k]->window_id == wid) {
                    owner = procs[k];
                    break;
                }
            }

            if (owner == NULL) {
                process_init_text_screen(procs[i]);
            } else {
                /* Graphics buffers stay private per process */
                procs[i]->text_vram_backup = owner->text_vram_backup;
                procs[i]->text_cursor_pos = owner->text_cursor_pos;
                procs[i]->text_cursor_visible = owner->text_cursor_visible;
                procs[i]->scroll_top_buffer = owner->scroll_top_buffer;
                procs[i]->scroll_bottom_buffer = owner->scroll_bottom_buffer;
                procs[i]->scroll_top_count = owner->scroll_top_count;
                procs[i]->scroll_bottom_count = owner->scroll_bottom_count;
                procs[i]->scroll_top_capacity = owner->scroll_top_capacity;
                procs[i]->scroll_bottom_capacity = owner->scroll_bottom_capacity;
                procs[i]->text_screen_shared = true;
            }
        }
    }

    return process_run_batch_ex(procs, count, separate_windows);
}

uint32_t process_get_batch_owner_cpu(void) {
    return __atomic_load_n(&s_batch_owner_cpu, __ATOMIC_ACQUIRE);
}

static int process_run_batch_ex_impl(process_t **procs, int count, bool separate_windows);

typedef struct {
    process_t **procs;
    int count;
    bool separate_windows;
    int result;
} process_batch_kstack_args_t;

__attribute__((noinline))
static void process_run_batch_kstack_trampoline(process_batch_kstack_args_t *args) {
    args->result = process_run_batch_ex_impl(args->procs, args->count, args->separate_windows);
}

int process_run_batch_ex(process_t **procs, int count, bool separate_windows) {
    if (!procs || count <= 0) {
        return -1;
    }

    process_ensure_cpu_sched();
    uint32_t my_cpu = smp_get_current_cpu_id();
    cpu_sched_t *cs = get_cpu_sched_for(my_cpu);
    if (cs && cs->cur_proc != NULL) {
        process_t **kprocs = (process_t **)kmalloc((size_t)count * sizeof(process_t *));
        if (!kprocs) {
            return -1;
        }
        for (int i = 0; i < count; i++) {
            kprocs[i] = procs[i];
        }
        ipo_vaddr_t saved_kstack_top = 0u;
        void *kstack_top = address_space_alloc_batch_tramp_stack_top(&saved_kstack_top);
        if (!kstack_top) {
            kfree(kprocs);
            return -1;
        }
        process_batch_kstack_args_t args = {
            .procs = kprocs,
            .count = count,
            .separate_windows = separate_windows,
            .result = -1,
        };
        process_batch_kstack_args_t *arg_ptr = &args;
        uintptr_t new_sp = (uintptr_t)kstack_top & ~(uintptr_t)15u;
        __asm__ volatile(
            "movl %%esp, %%esi\n\t"
            "movl %1, %%esp\n\t"
            "subl $12, %%esp\n\t"
            "pushl %0\n\t"
            "call %P2\n\t"
            "movl %%esi, %%esp\n\t"
            : "+a"(arg_ptr), "+d"(new_sp)
            : "i"(process_run_batch_kstack_trampoline)
            : "esi", "ecx", "memory", "cc"
        );
        address_space_free_batch_tramp_stack_top(saved_kstack_top);
        kfree(kprocs);
        return args.result;
    }

    return process_run_batch_ex_impl(procs, count, separate_windows);
}

static int process_run_batch_ex_impl(process_t **procs, int count, bool separate_windows) {
    if (!procs || count <= 0) {
        return -1;
    }

    /* Skip text_screen_shared processes whose buffers come from process_run_batch_windows(). */
    if (separate_windows) {
        for (int i = 0; i < count; i++) {
            if (procs[i] && !procs[i]->text_screen_shared) {
                process_init_text_screen(procs[i]);
            }
        }
    }

    process_ensure_cpu_sched();
    uint32_t my_cpu = smp_get_current_cpu_id();
    cpu_sched_t *bsp_cs = get_cpu_sched_for(my_cpu);
    process_t *old_process = bsp_cs->cur_proc;
    process_thread_t *old_current_thread = bsp_cs->current_thread;
    address_space_t *old_address_space =
        old_process ? old_process->address_space : NULL;
    ipo_vaddr_t old_scheduler_esp = bsp_cs->scheduler_esp;
    bool old_in_process_context = bsp_cs->in_process_context;
    ipo_reg_t entry_flags = irq_save();
    bsp_cs->in_process_context = false;

    process_t **old_batch_procs = NULL;
    int old_batch_proc_count = 0;
    int old_batch_current_idx = 0;
    bool old_batch_active = false;
    bool old_batch_separate_windows = false;
    bool old_batch_shared_console_view = false;
    bool old_batch_wm_was_active = false;
    process_t *old_batch_foreground_proc = NULL;
    uint32_t old_batch_owner_cpu = 0u;
    uint32_t base_ap_workers = 0u;

    {
        ipo_reg_t sflags = spin_lock_irqsave(&s_sched_lock);
        old_batch_procs = batch_procs;
        old_batch_proc_count = batch_proc_count;
        old_batch_current_idx = batch_current_idx;
        old_batch_active = batch_active;
        old_batch_separate_windows = batch_separate_windows;
        old_batch_shared_console_view = batch_shared_console_view;
        old_batch_wm_was_active = batch_wm_was_active;
        old_batch_foreground_proc = batch_foreground_proc;
        old_batch_owner_cpu = s_batch_owner_cpu;
        base_ap_workers = __atomic_load_n(&s_ap_active_workers, __ATOMIC_ACQUIRE);

        __atomic_fetch_add(&s_batch_generation, 1u, __ATOMIC_ACQ_REL);
        __atomic_store_n(&s_batch_owner_cpu, my_cpu, __ATOMIC_RELEASE);
        batch_procs = procs;
        batch_proc_count = count;
        batch_current_idx = 0;
        __atomic_store_n(&batch_active, true, __ATOMIC_RELEASE);
        batch_separate_windows = separate_windows;
        batch_shared_console_view = false;
        batch_wm_was_active = wm_session_active();
        batch_foreground_proc = NULL;
        batch_displayed_fg = NULL;
        if (!old_batch_active) {
            __atomic_store_n(&s_pending_ws_switch_step, 0, __ATOMIC_RELEASE);
        }
        spin_unlock_irqrestore(&s_sched_lock, sflags);
    }
    process_ensure_cpu_sched();
    process_sync_shared_context_ex(true);
    bool had_graphics = false;
    for (int i = 0; i < count; i++) {
        if (procs[i] && procs[i]->wants_graphics) {
            had_graphics = true;
            break;
        }
    }
    if (vga_is_graphics_mode() || wm_session_active()) {
        had_graphics = true;
    }
    (void)had_graphics;

    bool batch_saved_was_text = !vga_is_graphics_mode() && !wm_session_active();

    /* Snapshot pre-batch text screen and cursor */
    size_t vga_cells = (size_t)VGA_WIDTH * (size_t)VGA_HEIGHT;
    uint16_t *batch_saved_screen = (uint16_t *)kmalloc(vga_cells * sizeof(uint16_t));
    uint16_t batch_saved_cursor = vga_get_cursor_position();
    bool batch_saved_cursor_visible = vga_is_cursor_visible();
    if (batch_saved_screen) {
        if (!batch_saved_was_text) {
            for (size_t i = 0; i < vga_cells; i++) batch_saved_screen[i] = 0x0720;
        } else {
            memcpy(batch_saved_screen, (const void *)VGA_MEMORY, vga_cells * sizeof(uint16_t));
            for (size_t i = 0; i < vga_cells; i++) {
                uint16_t ent = batch_saved_screen[i];
                uint8_t attr = (uint8_t)(ent >> 8);
                if (ent == 0xFFFF || attr == 0xFF) {
                    batch_saved_screen[i] = 0x0720;
                }
            }
        }
    }

    terminal_lock_input();
    system_set_state(SYSTEM_STATE_PROCESS_RUNNING);
    keyboard_set_app_input_mode(true);

    batch_displayed_fg = NULL;
    process_t *fg_init = process_get_foreground();
    if (batch_wm_was_active && fg_init && !fg_init->is_wm_app && !fg_init->wants_graphics) {
        for (int i = 0; i < count; i++) {
            if (procs[i] && procs[i]->is_running &&
                (procs[i]->is_wm_app || procs[i]->wants_graphics)) {
                fg_init = procs[i];
                break;
            }
        }
    }
    bool fg_in_batch = false;
    if (fg_init != NULL) {
        for (int i = 0; i < count; i++) {
            if (procs[i] == fg_init) {
                batch_current_idx = i;
                fg_in_batch = true;
                break;
            }
        }
    }
    if (!fg_in_batch) {
        batch_current_idx = 0;
        fg_init = procs[0];
    }
    if (fg_init != NULL) {
        process_set_foreground(fg_init);
    }

    process_t *last_fg = process_get_foreground();
    __atomic_store_n(&s_batch_user_selected_ws, false, __ATOMIC_RELEASE);
    system_clear_interrupt();
    bool was_interrupted = false;

    process_sync_shared_context_ex(true);
    process_signal_ap_work_available();

    while (1) {
        if (__atomic_load_n(&s_batch_owner_cpu, __ATOMIC_ACQUIRE) != my_cpu) {
            if (my_cpu == 0u) {
                __asm__ volatile("sti; hlt");
            } else {
                __asm__ volatile("sti");
                io_wait();
            }
            continue;
        }
        keyboard_poll();
        process_service_pending_ws_switch();
        if (wm_session_active() && process_wm_has_focus() && vga_is_graphics_mode()) {
            wm_close_button_service_loop();
        }
        process_t *fg = process_get_foreground();
        bool fg_ws_has_wm = fg ? (workspace_has_wm_or_bridge(fg->window_id) ||
                                  (fg->is_wm_app && process_proc_wants_active_gfx(fg))) : false;
        bool fg_ws_wants_gfx = fg ? (process_proc_wants_active_gfx(fg) ||
                                     workspace_wants_graphics(fg->window_id)) : false;
        bool fg_is_gfx = separate_windows
            ? (vga_is_graphics_mode() || fg_ws_wants_gfx)
            : (process_wm_has_focus() || vga_is_graphics_mode() || (!batch_shared_console_view && fg_ws_wants_gfx));

        int sch = serial_getc();
        if (sch == 0x03 && !fg_is_gfx) {
            system_request_interrupt();
        } else if (!fg_is_gfx && separate_windows && fg && !fg->is_running &&
                   !fg->is_wm_app && !fg->wants_graphics) {
            if (sch == '\r' || sch == '\n' || sch == 0x1B) {
                system_request_interrupt();
            } else {
                uint8_t sc = keyboard_get_scancode_raw();
                if (sc == 0x1Cu || sc == 0x01u || sc == 0x39u) {
                    system_request_interrupt();
                }
            }
        }
        terminal_poll_serial_commands();
        if (vga_is_graphics_mode() || wm_session_active()) {
            had_graphics = true;
        }

        if (fg_ws_wants_gfx) {
            had_graphics = true;
        }

        if (system_is_interrupted_raw()) {
            system_clear_interrupt();
            if (fg_is_gfx) {
                /* Ctrl+C is ignored for graphical applications */
            } else if (separate_windows && fg) {
                int closing_wid = fg->window_id;
                bool ws_interrupted = false;
                process_t *next_fg = process_terminate_workspace(closing_wid, true, &ws_interrupted);
                keyboard_consume_ctrl_c_preempt();
                system_clear_interrupt();
                keyboard_flush_hardware();
                keyboard_flush_queue();
                keyboard_flush_app_queue();
                if (next_fg) {
                    serial_printf("[proc] window %d closed by Ctrl+C, auto-switching to %s\n", closing_wid, next_fg->name);
                    process_set_foreground(next_fg);
                    continue;
                } else {
                    if (ws_interrupted) {
                        was_interrupted = true;
                    }
                    break;
                }
            } else {
                was_interrupted = true;
                for (int i = 0; i < count; i++) {
                    if (procs[i]) {
                        if (procs[i]->is_running) {
                            procs[i]->is_running = 0;
                            procs[i]->exit_code = 130;
                            process_return_val_reset(&procs[i]->return_val);
                            procs[i]->return_val.type = PROC_RET_INT;
                            process_return_val_set_type_name(&procs[i]->return_val, "int");
                            procs[i]->return_val.int_val = 130;
                            procs[i]->return_val.raw_eax = 130;
                            process_return_val_set_str(&procs[i]->return_val, "130");
                            process_return_val_add_arg(&procs[i]->return_val, "130");
                            last_exit_code = 130;
                        }
                        async_stop_tasks_by_owner(procs[i]);
                        procs[i]->async_task_count = 0;
                        procs[i]->completed_and_acknowledged = true;
                        process_release_execution_memory(procs[i]);
                    }
                }
                break;
            }
        }

        if (fg != last_fg) {
            ws_switch_lock();
            fg = process_get_foreground();
            if (fg != last_fg) {
                fg_ws_has_wm = fg ? (workspace_has_wm_or_bridge(fg->window_id) ||
                                      (fg->is_wm_app && process_proc_wants_active_gfx(fg))) : false;
                fg_ws_wants_gfx = fg ? (process_proc_wants_active_gfx(fg) ||
                                        workspace_wants_graphics(fg->window_id)) : false;
                serial_printf("[proc] batch fg changed: %s -> %s (wants_gfx=%d)\n",
                              last_fg ? last_fg->name : "none",
                              fg ? fg->name : "none",
                              fg ? (int)fg->wants_graphics : -1);
                bool switched_disp = false;
                if (fg && fg != batch_displayed_fg) {
                    process_set_foreground(fg);
                    switched_disp = true;
                }

                if (fg == NULL) {
                    keyboard_set_app_input_mode(false);
                    if (!old_batch_active && !batch_wm_was_active &&
                        wm_session_active() && wm_get_window_count() == 0) {
                        wm_session_stop();
                    } else if (process_wm_has_focus()) {
                        vga_set_mode_13h_hardware();
                        vga_gfx_init_default_palette();
                        mouse_set_bounds_from_display();
                        wm_invalidate_all();
                    } else if (vga_is_graphics_mode()) {
                        vga_set_mode_text_hardware();
                        mouse_set_bounds_from_display();
                    }
                } else {
                    fg->waiting_for_input = false;
                    keyboard_set_app_input_mode(true);
                    if (!separate_windows) {
                        if (process_wm_has_focus() && (fg_ws_has_wm || !process_get_separate_windows())) {
                            vga_set_mode_13h_hardware();
                            vga_gfx_init_default_palette();
                            mouse_set_bounds_from_display();
                            wm_focus_window_for_pid(fg->pid);
                            wm_invalidate_all();
                            wm_compositor_tick();
                        } else if (!fg_ws_wants_gfx && !process_wm_has_focus() && vga_is_graphics_mode()) {
                            vga_set_mode_text_hardware();
                            dynamic_keymap_reapply_fonts();
                            mouse_set_bounds_from_display();
                        }
                    } else if (!switched_disp) {
                        if (process_wm_has_focus() && fg_ws_has_wm && !vga_is_graphics_mode()) {
                            vga_set_mode_13h_hardware();
                            vga_gfx_init_default_palette();
                            mouse_set_bounds_from_display();
                            wm_focus_window_for_pid(fg->pid);
                            wm_invalidate_all();
                            wm_compositor_tick();
                        } else if (!fg_ws_wants_gfx && !process_wm_has_focus() && vga_is_graphics_mode()) {
                            vga_set_mode_text_hardware();
                            dynamic_keymap_reapply_fonts();
                            mouse_set_bounds_from_display();
                            if (fg->text_vram_backup) {
                                ipo_reg_t out_flags = putchar_acquire_lock();
                                memcpy((void *)VGA_MEMORY, fg->text_vram_backup, (size_t)VGA_WIDTH * (size_t)VGA_HEIGHT * sizeof(uint16_t));
                                vga_set_cursor(fg->text_cursor_pos);
                                if (fg->text_cursor_visible) vga_show_cursor(); else vga_hide_cursor();
                                putchar_release_lock(out_flags);
                            }
                        }
                    }
                    for (int i = 0; i < count; i++) {
                        if (procs[i] == fg) {
                            batch_current_idx = i;
                            break;
                        }
                    }
                }
                last_fg = fg;
            }
            ws_switch_unlock();
        } else if (fg && fg_ws_wants_gfx && !vga_is_graphics_mode() &&
                   (!batch_shared_console_view || separate_windows)) {
            ws_switch_lock();
            fg = process_get_foreground();
            fg_ws_has_wm = fg ? (workspace_has_wm_or_bridge(fg->window_id) ||
                                  (fg->is_wm_app && process_proc_wants_active_gfx(fg))) : false;
            fg_ws_wants_gfx = fg ? (process_proc_wants_active_gfx(fg) ||
                                    workspace_wants_graphics(fg->window_id)) : false;
            if (fg && fg == last_fg && fg_ws_wants_gfx && !vga_is_graphics_mode() &&
                (!batch_shared_console_view || separate_windows)) {
                /* Switch to graphics mode if the foreground switched to WM/graphics after launch. */
                vga_set_mode_13h_hardware();
                if (fg_ws_has_wm || (!process_get_separate_windows() && process_wm_has_focus())) {
                    vga_gfx_init_default_palette();
                    mouse_set_bounds_from_display();
                    wm_focus_window_for_pid(fg->pid);
                    wm_invalidate_all();
                    wm_compositor_tick();
                } else if (!fg->is_wm_app) {
                    vga_gfx_restore_palette(fg->gfx_palette_backup);
                    mouse_set_bounds_from_display();
                    if (fg->gfx_vram_backup &&
                        fg->gfx_vram_backup_w > 0 &&
                        fg->gfx_vram_backup_h > 0) {
                        vga_gfx_blit_hardware(fg->gfx_vram_backup, true,
                                              fg->gfx_vram_backup_w,
                                              fg->gfx_vram_backup_h);
                    }
                }
            }
            ws_switch_unlock();
        }

        int active_count = 0;
        for (int i = 0; i < count; i++) {
            process_t *p = procs[i];
            if (!p) continue;
            if (!p->is_running) {
                process_release_execution_memory(p);
            }
        }

        if (separate_windows && had_graphics && !process_batch_has_live_work() &&
            wm_get_window_count() == 0 &&
            (!fg || fg->is_wm_app || fg->wants_graphics ||
             !__atomic_load_n(&s_batch_user_selected_ws, __ATOMIC_ACQUIRE))) {
            for (int i = 0; i < count; i++) {
                if (procs[i] && !procs[i]->is_running && procs[i]->async_task_count == 0) {
                    procs[i]->completed_and_acknowledged = true;
                }
            }
        }

        for (int i = 0; i < count; i++) {
            if (procs[i] && process_is_active_or_has_windows(procs[i])) {
                active_count++;
            }
        }

        if (active_count == 0 &&
            __atomic_load_n(&s_ap_active_workers, __ATOMIC_ACQUIRE) <= base_ap_workers) {
            break;
        }

        if (separate_windows && fg && !fg->is_running) {
            keyboard_flush_app_queue();
        }

        if (separate_windows) {
            for (int i = 0; i < count; i++) {
                if (procs[i] && !process_is_active_or_has_windows(procs[i])) {
                    if (procs[i]->gfx_vram_backup) {
                        kfree(procs[i]->gfx_vram_backup);
                        procs[i]->gfx_vram_backup = NULL;
                    }
                    if (procs[i]->gfx_palette_backup) {
                        kfree(procs[i]->gfx_palette_backup);
                        procs[i]->gfx_palette_backup = NULL;
                    }
                    int wid = procs[i]->window_id;
                    bool wid_still_active = false;
                    for (int k = 0; k < count; k++) {
                        if (procs[k] && procs[k]->window_id == wid &&
                            process_is_active_or_has_windows(procs[k])) {
                            wid_still_active = true;
                            break;
                        }
                    }
                    if (wid_still_active) {
                        continue;
                    }
                    if (!procs[i]->text_screen_shared) {
                        if (procs[i]->text_vram_backup) {
                            kfree(procs[i]->text_vram_backup);
                        }
                        if (procs[i]->scroll_top_buffer) {
                            kfree(procs[i]->scroll_top_buffer);
                        }
                        if (procs[i]->scroll_bottom_buffer) {
                            kfree(procs[i]->scroll_bottom_buffer);
                        }
                    }
                    for (int k = 0; k < count; k++) {
                        if (procs[k] && procs[k]->window_id == wid) {
                            procs[k]->text_vram_backup = NULL;
                            procs[k]->scroll_top_buffer = NULL;
                            procs[k]->scroll_bottom_buffer = NULL;
                            procs[k]->scroll_top_count = 0;
                            procs[k]->scroll_bottom_count = 0;
                        }
                    }
                }
            }
        }

        async_scheduler_tick();
        audio_service_pending();
        process_thread_wake_sleepers();
        if (process_wm_has_focus() && vga_is_graphics_mode()) {
            wm_compositor_tick();
        }

        if (process_ap_has_pending_work()) {
            process_signal_ap_work_available();
        }

        int found = -1;
        process_t *selected_proc = NULL;
        process_thread_t *selected_thread = NULL;

        ipo_reg_t sflags = spin_lock_irqsave(&s_sched_lock);
        if (keyboard_consume_wakeup() && fg && fg->is_running && !fg->signal_stopped &&
            !fg->ipc_waiting && process_thread_has_runnable(fg)) {
            for (int i = 0; i < count; i++) {
                if (procs[i] == fg) {
                    process_thread_t *th = process_thread_pick_next(procs[i]);
                    if (th) {
                        found = i;
                        selected_proc = procs[i];
                        selected_thread = th;
                    }
                    break;
                }
            }
        }
        if (found == -1) {
            for (int step = 0; step < count; step++) {
                int idx = (batch_current_idx + step) % count;
                process_t *p = procs[idx];
                if (p && p->is_running && !p->signal_stopped && !p->ipc_waiting &&
                    process_thread_has_runnable(p)) {
                    if (p->waiting_for_input && p != fg && (separate_windows || process_wm_has_focus()) && fg && fg->is_running) {
                        continue;
                    }
                    process_thread_t *th = process_thread_pick_next(p);
                    if (th) {
                        found = idx;
                        selected_proc = p;
                        selected_thread = th;
                        break;
                    }
                }
            }
        }

        if (found == -1 && fg && fg->is_running) {
            for (int i = 0; i < count; i++) {
                if (procs[i] == fg && !fg->signal_stopped &&
                    !fg->ipc_waiting && process_thread_has_runnable(fg)) {
                    process_thread_t *th = process_thread_pick_next(fg);
                    if (th) {
                        found = i;
                        selected_proc = fg;
                        selected_thread = th;
                    }
                    break;
                }
            }
        }
        if (found == -1) {
            for (int i = 0; i < count; i++) {
                if (procs[i] && procs[i]->is_running &&
                    !procs[i]->signal_stopped &&
                    !procs[i]->ipc_waiting &&
                    process_thread_has_runnable(procs[i])) {
                    process_thread_t *th = process_thread_pick_next(procs[i]);
                    if (th) {
                        found = i;
                        selected_proc = procs[i];
                        selected_thread = th;
                    }
                    break;
                }
            }
        }
        if (selected_proc && selected_thread) {
            batch_current_idx = (found + 1) % count;
        }
        spin_unlock_irqrestore(&s_sched_lock, sflags);

        if (!selected_proc || !selected_thread) {
            smp_poll_local_tasks();
            uint32_t self_ap_worker = (my_cpu != 0u) ? 1u : 0u;
            bool any_on_cpu = (__atomic_load_n(&s_ap_active_workers, __ATOMIC_ACQUIRE) > self_ap_worker);
            if (!any_on_cpu) {
                for (int i = 0; i < count; i++) {
                    if (procs[i] && process_any_thread_on_other_cpu(procs[i], 0u)) {
                        any_on_cpu = true;
                        break;
                    }
                }
            }
            bool any_sleeping = false;
            for (int i = 0; i < count; i++) {
                if (procs[i] && process_thread_has_sleeper(procs[i])) {
                    any_sleeping = true;
                    break;
                }
            }
            if (fg) {
                bsp_cs->cur_proc = fg;
                process_sync_shared_context();
            }
            if (!any_on_cpu && !any_sleeping) {
                process_ipc_cancel_batch_waiters();
            }
            if (my_cpu == 0u && !audio_has_pending_work()) {
                __asm__ volatile("sti; hlt");
            } else {
                __asm__ volatile("sti");
                io_wait();
            }
            if (fg) {
                __atomic_store_n(&bsp_cs->cur_proc, NULL, __ATOMIC_RELEASE);
            }
            smp_poll_local_tasks();
            continue;
        }

        bsp_cs->cur_proc = selected_proc;
        bsp_cs->current_thread = selected_thread;
        if (!selected_proc->address_space ||
            !address_space_activate(selected_proc->address_space)) {
            serial_printf("[process] cannot activate address space for pid=%u\n",
                          selected_proc->pid);
            __atomic_store_n(&selected_thread->on_cpu, 0xFFFFFFFFu, __ATOMIC_RELEASE);
            bsp_cs->current_thread = NULL;
            bsp_cs->cur_proc = NULL;
            selected_proc->is_running = 0u;
            continue;
        }
        process_sync_shared_context();

        process_map_app(selected_proc);

        if (process_ap_has_pending_work()) {
            process_signal_ap_work_available();
        }

        {
            ipo_reg_t sw_flags = irq_save();
            trap_set_user_tls_base(selected_thread->tls_base);
            bsp_cs->in_process_context = true;
            process_switch_context(&bsp_cs->scheduler_esp, selected_thread->context_sp);
            bsp_cs->in_process_context = false;
            bsp_cs->scheduler_esp = 0u;
            irq_restore(sw_flags);
        }
        bsp_cs->current_thread = NULL;
        __atomic_store_n(&selected_thread->on_cpu, 0xFFFFFFFFu, __ATOMIC_RELEASE);
        process_thread_reap_detached(selected_proc);
        audio_service_pending();
        process_t *ran_proc = bsp_cs->cur_proc;
        __atomic_store_n(&bsp_cs->cur_proc, NULL, __ATOMIC_RELEASE);
        process_sync_shared_context();
        smp_poll_local_tasks();
        if (ran_proc && !ran_proc->is_running) {
            if (old_address_space) {
                (void)address_space_activate(old_address_space);
            } else {
                (void)address_space_activate_kernel();
            }
            if (ran_proc->async_task_count == 0) {
                ipc_process_terminated(ran_proc->pid);
            }
            process_release_execution_memory(ran_proc);
        } else if (old_address_space) {
            (void)address_space_activate(old_address_space);
        }
    }

    if (old_process) {
        process_map_app(old_process);
    } else {
        process_map_app(NULL);
    }
    if (old_address_space) {
        (void)address_space_activate(old_address_space);
    } else {
        (void)address_space_activate_kernel();
    }
    bool cur_wm_was_active = batch_wm_was_active;
    bool batch_had_terminal = false;
    int batch_term_count = 0;
    process_t *last_term_proc = NULL;
    for (int i = 0; i < count; i++) {
        if (procs[i] && !procs[i]->is_wm_app && !procs[i]->wants_graphics) {
            batch_had_terminal = true;
            batch_term_count++;
            last_term_proc = procs[i];
        }
    }
    bool last_displayed_was_term = (last_fg && !last_fg->is_wm_app && !last_fg->wants_graphics);

    if (!old_batch_active && !cur_wm_was_active &&
        wm_session_active() && wm_get_window_count() == 0) {
        wm_session_stop();
    }

    {
        ipo_reg_t sflags = spin_lock_irqsave(&s_sched_lock);
        __atomic_store_n(&batch_active, old_batch_active, __ATOMIC_RELEASE);
        batch_separate_windows = old_batch_separate_windows;
        batch_shared_console_view = old_batch_shared_console_view;
        batch_wm_was_active = old_batch_wm_was_active;
        batch_foreground_proc = old_batch_foreground_proc;
        batch_displayed_fg = NULL;
        batch_procs = old_batch_procs;
        batch_proc_count = old_batch_proc_count;
        batch_current_idx = old_batch_current_idx;
        process_sync_shared_context_ex(true);
        __atomic_store_n(&s_batch_owner_cpu, old_batch_owner_cpu, __ATOMIC_RELEASE);
        spin_unlock_irqrestore(&s_sched_lock, sflags);
    }
    if (!old_batch_active) {
        __atomic_store_n(&s_pending_ws_switch_step, 0, __ATOMIC_RELEASE);
        while (__atomic_load_n(&s_ap_batch_workers, __ATOMIC_ACQUIRE) > 0u) {
            smp_send_ap_preempt_ipi();
            io_wait();
        }
    }
    bsp_cs->scheduler_esp = old_scheduler_esp;
    bsp_cs->in_process_context = old_in_process_context;
    bsp_cs->cur_proc = old_process;
    bsp_cs->current_thread = old_current_thread;
    batch_displayed_fg = NULL;
    process_sync_shared_context();

    /* Flush residual keystrokes before returning to console input */
    keyboard_flush_hardware();
    keyboard_flush_queue();
    keyboard_flush_app_queue();
    keyboard_clear_key_state();

    if (!old_batch_active) {
        keyboard_set_app_input_mode(false);
        keyboard_clear_key_state();
        terminal_unlock_input();
        system_set_state(SYSTEM_STATE_TERMINAL_IDLE);
    }

    bool interrupted = (was_interrupted || system_is_interrupted_raw());
    /* Restore text mode and saved screen if returning outside WM */
    if (!wm_session_active()) {
        if (vga_is_graphics_mode()) {
            vga_set_mode_text_hardware();
        }
        bool restore_saved = false;
        if (!separate_windows) {
            /* Shared-workspace batches already updated VGA / saved_text_vram live. */
            restore_saved = (!batch_had_terminal && !vga_gfx_has_saved_text());
        } else if (batch_had_terminal) {
            bool batch_had_wm_end = false;
            for (int i = 0; i < count; i++) {
                if (procs[i] && procs[i]->is_wm_app) {
                    batch_had_wm_end = true;
                    break;
                }
            }
            bool can_replay_buf = (last_term_proc && last_term_proc->text_output_buf &&
                                   last_term_proc->text_output_len > 0u);
            if (!batch_had_wm_end && batch_term_count == 1 &&
                last_term_proc && last_term_proc->text_vram_backup) {
                if (!last_displayed_was_term) {
                    memcpy((void *)VGA_MEMORY, last_term_proc->text_vram_backup, vga_cells * sizeof(uint16_t));
                    vga_set_cursor(last_term_proc->text_cursor_pos);
                }
            } else if (batch_had_wm_end && !can_replay_buf && batch_term_count == 1 &&
                       last_term_proc && last_term_proc->text_vram_backup) {
                if (!last_displayed_was_term) {
                    memcpy((void *)VGA_MEMORY, last_term_proc->text_vram_backup, vga_cells * sizeof(uint16_t));
                    vga_set_cursor(last_term_proc->text_cursor_pos);
                }
            } else {
                restore_saved = true;
            }
        } else {
            restore_saved = true;
        }

        if (restore_saved && batch_saved_screen && batch_saved_was_text) {
            memcpy((void *)VGA_MEMORY, batch_saved_screen, vga_cells * sizeof(uint16_t));
            vga_set_cursor(batch_saved_cursor);
            if (batch_saved_cursor_visible) {
                vga_show_cursor();
            } else {
                vga_hide_cursor();
            }
        }
        vga_font_set_app_mode(false);
        dynamic_keymap_reapply_fonts();
        vga_cursor_reset();
        vga_sanitize_text_vram();
        vga_show_cursor();
        if (interrupted) {
            printf("Application stopped.\n");
        }
    } else if (!old_batch_active) {
        /* Returning to an active WM session: ensure hardware graphics mode + desktop are restored. */
        if (!vga_is_graphics_mode()) {
            vga_set_mode_13h_hardware();
            vga_gfx_init_default_palette();
            int sw = 320, sh = 200;
            wm_get_screen_bounds(&sw, &sh);
            mouse_set_bounds(sw, sh);
        }
        wm_invalidate_all();
        wm_compositor_tick();
    }
    if (interrupted) {
        system_clear_interrupt();
    }

    if (batch_saved_screen) {
        kfree(batch_saved_screen);
        batch_saved_screen = NULL;
    }

    if (count > last_batch_exit_codes_cap) {
        if (last_batch_exit_codes) kfree(last_batch_exit_codes);
        last_batch_exit_codes = kmalloc((size_t)count * sizeof(int));
        last_batch_exit_codes_cap = last_batch_exit_codes ? count : 0;
    }
    last_batch_count = (count <= last_batch_exit_codes_cap) ? count : last_batch_exit_codes_cap;
    for (int i = 0; i < last_batch_count; i++) {
        if (procs[i] && process_is_valid(procs[i])) {
            last_batch_exit_codes[i] = procs[i]->exit_code;
        } else {
            last_batch_exit_codes[i] = 0;
        }
    }

    if (count > last_batch_return_vals_cap) {
        if (last_batch_return_vals) {
            for (int i = 0; i < last_batch_return_vals_cap; i++) {
                process_return_val_free_fields(&last_batch_return_vals[i]);
            }
            kfree(last_batch_return_vals);
        }
        last_batch_return_vals = kmalloc((size_t)count * sizeof(process_return_value_t));
        last_batch_return_vals_cap = last_batch_return_vals ? count : 0;
        if (last_batch_return_vals) {
            for (int i = 0; i < last_batch_return_vals_cap; i++) {
                process_return_val_init(&last_batch_return_vals[i]);
            }
        }
    }
    for (int i = 0; i < count; i++) {
        if (procs[i] && process_is_valid(procs[i])) {
            if (last_batch_return_vals && i < last_batch_return_vals_cap) {
                process_return_val_copy(&last_batch_return_vals[i], &procs[i]->return_val);
            }
            process_return_val_copy(&last_return_val, &procs[i]->return_val);
        }
    }

    for (int i = 0; i < count; i++) {
        process_t *proc = procs[i];
        if (!proc) continue;
        if (!process_is_valid(proc)) continue;
        if (proc->async_task_count > 0) {
            proc->is_running = 0;
            serial_printf("[process] keeping process %u alive in background (owns %u async task(s))\n",
                   proc->pid, proc->async_task_count);
        } else {
            process_cleanup(proc);
        }
    }
    if (!old_batch_active) {
        process_t *reap = process_list;
        while (reap != NULL) {
            process_t *next = reap->next;
            if (process_is_valid(reap) &&
                !reap->is_running &&
                reap->async_task_count == 0u &&
                reap != process_get_current() &&
                !(reap->pid != 0u && wm_has_windows_for_pid(reap->pid))) {
                process_cleanup(reap);
            }
            reap = next;
        }
    }
    log_process_heap_state("after cleanup");
    irq_restore(entry_flags);

    return 0;
}

int process_run_batch(process_t **procs, int count) {
    return process_run_batch_ex(procs, count, false);
}

int universal_process_execute(const char *path, int argc, char **argv) {
    process_t *proc = process_spawn(path, argc, argv);
    if (!proc) {
        return -1;
    }
    uint32_t pid = proc->pid;
    process_t *single_proc = proc;
    process_run_batch(&single_proc, 1);
    return (int)pid;
}

int process_exec(const char *path, int argc, char **argv) {
    return universal_process_execute(path, argc, argv);
}

int process_get_exit_code(void) {
    return last_exit_code;
}

void process_set_last_exit_code(int code) {
    last_exit_code = code;
}

void process_print_last_return_value(void) {
    if (last_return_val.str_val && last_return_val.str_val[0] != '\0') {
        printf("Return: %s\n", last_return_val.str_val);
    } else {
        printf("Return: %d\n", last_return_val.int_val);
    }
}

void process_print_batch_return_value(int idx) {
    if (idx >= 0 && idx < last_batch_count && last_batch_return_vals) {
        const process_return_value_t *val = &last_batch_return_vals[idx];
        if (val->str_val && val->str_val[0] != '\0') {
            printf("Return: %s\n", val->str_val);
            return;
        }
        printf("Return: %d\n", val->int_val);
    } else {
        printf("Return: 0\n");
    }
}

const char* process_get_last_return_string(void) {
    return last_return_val.str_val;
}

const process_return_value_t* process_get_last_return_value(void) {
    return &last_return_val;
}

void process_set_return_format(process_t *proc, const char *fmt) {
    if (!proc) return;
    if (proc->return_format) {
        kfree(proc->return_format);
        proc->return_format = NULL;
    }
    if (fmt && fmt[0] != '\0') {
        size_t len = strlen(fmt);
        proc->return_format = (char *)kmalloc(len + 1);
        if (proc->return_format) {
            memcpy(proc->return_format, fmt, len + 1);
        }
    }
}

const char *process_get_return_format(const process_t *proc) {
    return proc ? proc->return_format : NULL;
}

bool process_has_explicit_return(const process_t *proc) {
    return proc ? proc->return_val_explicit : false;
}

void process_set_proc_exit_code(process_t *proc, int code) {
    if (proc) proc->exit_code = code;
}

void process_set_current_return_value(process_return_type_t type, const char *type_name, const char *str_val, int32_t int_val, const void *data, uint32_t size) {
    process_t *proc = process_cur_slot();
    if (!proc) return;

    process_return_val_reset(&proc->return_val);
    proc->return_val.type = type;
    if (type_name) {
        process_return_val_set_type_name(&proc->return_val, type_name);
        process_set_return_format(proc, type_name);
    }

    if (type == PROC_RET_INT) {
        proc->return_val.int_val = int_val;
        proc->return_val.raw_eax = (uint32_t)int_val;
        char *num_str = format_int_dynamic(int_val);
        if (num_str) {
            process_return_val_set_str(&proc->return_val, num_str);
            process_return_val_add_arg(&proc->return_val, num_str);
            kfree(num_str);
        }
        proc->exit_code = int_val;
    } else if (type == PROC_RET_CHAR) {
        proc->return_val.int_val = int_val;
        proc->return_val.raw_eax = (uint32_t)int_val;
        char *ch_str = format_char_dynamic((uint8_t)int_val);
        char *ch_arg = format_char_arg_dynamic((uint8_t)int_val);
        if (ch_str) {
            process_return_val_set_str(&proc->return_val, ch_str);
            kfree(ch_str);
        }
        if (ch_arg) {
            process_return_val_add_arg(&proc->return_val, ch_arg);
            kfree(ch_arg);
        }
        proc->exit_code = int_val;
    } else if (type == PROC_RET_STRING) {
        proc->return_val.int_val = 0;
        proc->return_val.raw_eax = (uint32_t)(uintptr_t)str_val;
        if (str_val) {
            if (type_name && (strcmp(type_name, "char*") == 0 || strcmp(type_name, "string") == 0 || strcmp(type_name, "s") == 0)) {
                process_return_val_set_str(&proc->return_val, "\"");
                process_return_val_append_str(&proc->return_val, str_val);
                process_return_val_append_str(&proc->return_val, "\"");
            } else {
                process_return_val_set_str(&proc->return_val, str_val);
            }
            process_return_val_add_arg(&proc->return_val, str_val);
        } else {
            process_return_val_set_str(&proc->return_val, "\"\"");
            process_return_val_add_arg(&proc->return_val, "");
        }
        proc->exit_code = 0;
    } else if (type == PROC_RET_STRUCT) {
        process_return_val_set_struct_data(&proc->return_val, (const uint8_t *)data, size);
        if (data && size >= 4) {
            proc->return_val.int_val = struct_read_i32((const uint8_t *)data);
        } else if (data && size > 0) {
            proc->return_val.int_val = (int32_t)((const uint8_t *)data)[0];
        }
        proc->return_val.raw_eax = (uint32_t)(uintptr_t)data;
        if (str_val && str_val[0] != '\0') {
            process_return_val_set_str(&proc->return_val, str_val);
        } else if (data && size > 0) {
            if (type_name && type_name[0] != '\0' && strcmp(type_name, "struct") != 0) {
                format_struct_fields(&proc->return_val, (const uint8_t *)data, size, type_name);
            } else {
                format_struct_fields_universal(&proc->return_val, (const uint8_t *)data, size);
            }
        } else {
            process_return_val_set_str(&proc->return_val, "{ }");
        }
        proc->exit_code = 0;
    } else if (type == PROC_RET_POINTER) {
        proc->return_val.raw_eax = (uint32_t)(uintptr_t)data;
        char *ptr_str = format_hex_dynamic((uint32_t)(uintptr_t)data);
        if (ptr_str) {
            process_return_val_set_str(&proc->return_val, ptr_str);
            process_return_val_add_arg(&proc->return_val, ptr_str);
            kfree(ptr_str);
        }
        proc->exit_code = 0;
    }

    proc->return_val_explicit = true;
    last_exit_code = proc->exit_code;
    process_return_val_copy(&last_return_val, &proc->return_val);
}

process_t *process_get_current(void) {
    ipo_reg_t flags = irq_save();
    uint32_t cpu = smp_get_current_cpu_id();
    cpu_sched_t *cs = get_cpu_sched_for(cpu);
    process_t *cur = cs->cur_proc;
    if (cur != NULL) {
        irq_restore(flags);
        return cur;
    }
    if (cpu == 0u) {
        process_shared_ctx_t *ctx = process_get_shared_context();
        if (ctx && ctx->magic == PROCESS_SHARED_MAGIC && ctx->current_process != NULL) {
            cur = ctx->current_process;
        }
    }
    irq_restore(flags);
    return cur;
}

void process_set_current(process_t *proc) {
    get_cpu_sched()->cur_proc = proc;
    if (smp_get_current_cpu_id() == 0u) {
        process_sync_shared_context();
    }
}

uint32_t process_get_active_hotkey_mode(void) {
    if (wm_session_active() && process_wm_has_focus()) {
        wm_window_t *fw = wm_get_focused();
        if (fw) {
            if (fw->owner_pid == 0u) {
                return 0u;
            }
            process_t *owner = process_find_by_pid(fw->owner_pid);
            return owner ? owner->hotkey_mode : 0u;
        }
    }
    process_t *cur = process_get_current();
    if (cur) {
        return cur->hotkey_mode;
    }
    process_t *fg = process_get_foreground();
    return fg ? fg->hotkey_mode : 0u;
}

bool process_hotkey_os_suppressed(uint32_t check_flags) {
    return (process_get_active_hotkey_mode() & check_flags) != 0u;
}

bool process_ap_has_pending_work(void) {
    bool pending = false;
    ipo_reg_t sflags = spin_lock_irqsave(&s_sched_lock);
    if (batch_active && batch_procs && batch_proc_count > 0) {
        process_t *fg = process_get_foreground();
        for (int i = 0; i < batch_proc_count; i++) {
            process_t *p = batch_procs[i];
            if (!p || !p->is_running || p->signal_stopped ||
                p->ipc_waiting || !p->address_space) {
                continue;
            }
            if (p->waiting_for_input && p != fg &&
                (batch_separate_windows || process_wm_has_focus()) &&
                fg && fg->is_running) {
                continue;
            }
            if (process_thread_has_runnable(p)) {
                pending = true;
                break;
            }
        }
    } else if (spin_trylock(&s_proc_lock)) {
        for (process_t *p = process_list; p; p = p->next) {
            if (!__atomic_load_n(&p->ap_eligible, __ATOMIC_ACQUIRE) ||
                !p->is_running || p->signal_stopped ||
                p->ipc_waiting || !p->address_space) {
                continue;
            }
            if (process_thread_has_runnable(p)) {
                pending = true;
                break;
            }
        }
        spin_unlock(&s_proc_lock);
    }
    spin_unlock_irqrestore(&s_sched_lock, sflags);
    return pending;
}

void process_signal_ap_work_available(void) {
    uint32_t active = smp_get_active_cpu_count();
    if (active > 1u &&
        __atomic_load_n(&s_ap_active_workers, __ATOMIC_ACQUIRE) + 1u < active) {
        (void)smp_wake_one_idle_ap();
    }
}

void process_ap_schedule_loop(uint32_t cpu_id) {
    if (cpu_id == 0u) return;

    process_ensure_cpu_sched();
    cpu_sched_t *cs = get_cpu_sched_for(cpu_id);

    for (;;) {
        process_thread_wake_sleepers();

        process_t *picked_proc = NULL;
        process_thread_t *picked_thread = NULL;
        bool picked_from_batch = false;

        ipo_reg_t sflags = spin_lock_irqsave(&s_sched_lock);
        if (batch_active && batch_procs && batch_proc_count > 0) {
            process_t *fg = process_get_foreground();
            int start = s_global_rr_cursor;
            if (start < 0 || start >= batch_proc_count) start = 0;
            for (int step = 0; step < batch_proc_count; step++) {
                int idx = (start + step) % batch_proc_count;
                process_t *p = batch_procs[idx];
                if (!p || !p->is_running || p->signal_stopped ||
                    p->ipc_waiting || !p->address_space) {
                    continue;
                }
                if (p->waiting_for_input && p != fg &&
                    (batch_separate_windows || process_wm_has_focus()) &&
                    fg && fg->is_running) {
                    continue;
                }
                process_thread_t *th = process_thread_pick_next(p);
                if (th) {
                    s_global_rr_cursor = (idx + 1) % batch_proc_count;
                    picked_proc = p;
                    picked_thread = th;
                    picked_from_batch = true;
                    __atomic_fetch_add(&s_ap_active_workers, 1u, __ATOMIC_ACQ_REL);
                    __atomic_fetch_add(&s_ap_batch_workers, 1u, __ATOMIC_ACQ_REL);
                    break;
                }
            }
        } else if (spin_trylock(&s_proc_lock)) {
            uint32_t total = 0u;
            for (process_t *c = process_list; c; c = c->next) total++;
            if (total > 0u) {
                uint32_t start = s_global_proc_rr_cursor % total;
                process_t *p = process_list;
                for (uint32_t s = 0u; s < start && p; s++) p = p->next;
                for (uint32_t step = 0u; step < total; step++) {
                    if (!p) p = process_list;
                    if (!p) break;
                    if (__atomic_load_n(&p->ap_eligible, __ATOMIC_ACQUIRE) &&
                        p->is_running && !p->signal_stopped &&
                        !p->ipc_waiting && p->address_space) {
                        process_thread_t *th = process_thread_pick_next(p);
                        if (th) {
                            s_global_proc_rr_cursor = (start + step + 1u) % total;
                            picked_proc = p;
                            picked_thread = th;
                            __atomic_fetch_add(&s_ap_active_workers, 1u, __ATOMIC_ACQ_REL);
                            break;
                        }
                    }
                    p = p->next;
                }
            }
            spin_unlock(&s_proc_lock);
        }
        spin_unlock_irqrestore(&s_sched_lock, sflags);

        if (!picked_proc || !picked_thread) {
            break;
        }

        smp_note_cpu_sched_thread(cpu_id);
        cs->cur_proc = picked_proc;
        cs->current_thread = picked_thread;
        if (!address_space_activate(picked_proc->address_space)) {
            __atomic_store_n(&picked_thread->on_cpu, 0xFFFFFFFFu, __ATOMIC_RELEASE);
            cs->current_thread = NULL;
            cs->cur_proc = NULL;
            if (picked_from_batch) __atomic_fetch_sub(&s_ap_batch_workers, 1u, __ATOMIC_ACQ_REL);
            __atomic_fetch_sub(&s_ap_active_workers, 1u, __ATOMIC_ACQ_REL);
            break;
        }

        {
            ipo_reg_t sw_flags = irq_save();
            trap_set_user_tls_base(picked_thread->tls_base);
            cs->in_process_context = true;
            process_switch_context(&cs->scheduler_esp, picked_thread->context_sp);
            cs->in_process_context = false;
            cs->scheduler_esp = 0u;
            irq_restore(sw_flags);
        }
        (void)address_space_activate_kernel();
        cs->current_thread = NULL;
        __atomic_store_n(&picked_thread->on_cpu, 0xFFFFFFFFu, __ATOMIC_RELEASE);
        process_thread_reap_detached(picked_proc);
        cs->cur_proc = NULL;
        if (picked_from_batch) __atomic_fetch_sub(&s_ap_batch_workers, 1u, __ATOMIC_ACQ_REL);
        __atomic_fetch_sub(&s_ap_active_workers, 1u, __ATOMIC_ACQ_REL);

        wm_independent_service_tick_from_ap();
    }
}

bool process_is_valid(process_t *proc) {
    if (!proc) return false;
    ipo_reg_t pflags = spin_lock_irqsave(&s_proc_lock);
    process_t *curr = process_list;
    bool found = false;
    while (curr != NULL) {
        if (curr == proc) {
            found = true;
            break;
        }
        curr = curr->next;
    }
    spin_unlock_irqrestore(&s_proc_lock, pflags);
    return found;
}

void process_list_print(void) {
    ipo_reg_t pflags = spin_lock_irqsave(&s_proc_lock);
    if (process_list == NULL) {
        spin_unlock_irqrestore(&s_proc_lock, pflags);
        printf("No active or background processes running.\n");
        return;
    }

    size_t n = 0u;
    for (process_t *c = process_list; c != NULL; c = c->next) n++;
    typedef struct { uint32_t pid, async_cnt, mem_kb; bool running; char *name; } ps_snap_t;
    ps_snap_t *snap = (ps_snap_t *)kmalloc(n * sizeof(ps_snap_t));
    size_t idx = 0u;
    for (process_t *c = process_list; c != NULL && snap && idx < n; c = c->next) {
        snap[idx].pid = c->pid;
        snap[idx].running = (c->is_running != 0u);
        snap[idx].async_cnt = c->async_task_count;
        snap[idx].mem_kb = (c->binary_size + c->stack_size + 1023u) / 1024u;
        snap[idx].name = c->name ? kstrdup(c->name) : NULL;
        idx++;
    }
    spin_unlock_irqrestore(&s_proc_lock, pflags);

    printf("  PID  STATE         ASYNC    MEMORY      NAME\n");
    printf("  ------------------------------------------------------------\n");
    for (size_t i = 0u; i < idx; i++) {
        const char *state = snap[i].running ? "RUNNING" : "BACKGROUND";
        uint32_t mem_kb = snap[i].mem_kb;

        printf("  %u", snap[i].pid);
        if (snap[i].pid < 10) printf("   ");
        else if (snap[i].pid < 100) printf("  ");
        else printf(" ");

        printf("%s", state);
        size_t slen = strlen(state);
        for (size_t s = slen; s < 14; s++) putchar(' ');

        printf("%u", snap[i].async_cnt);
        if (snap[i].async_cnt < 10) printf("        ");
        else if (snap[i].async_cnt < 100) printf("       ");
        else printf("      ");

        printf("%u KiB", mem_kb);
        if (mem_kb < 10) printf("      ");
        else if (mem_kb < 100) printf("     ");
        else if (mem_kb < 1000) printf("    ");
        else if (mem_kb < 10000) printf("   ");
        else printf("  ");

        printf("%s\n", (snap[i].name && snap[i].name[0]) ? snap[i].name : "unnamed");
        if (snap[i].name) kfree(snap[i].name);
    }
    if (snap) kfree(snap);
    printf("  ------------------------------------------------------------\n");
    printf("  Total processes: %u\n", (uint32_t)idx);
}

void process_mark_dead_nonblocking(process_t *proc) {
    if (!proc) return;
    proc->async_task_count = 0;
    __atomic_store_n(&proc->is_running, 0, __ATOMIC_RELEASE);
    proc->completed_and_acknowledged = true;
    process_abort_threads_nonblocking(proc);
    if (proc->pid != 0u) {
        ipc_process_terminated(proc->pid);
    }
    async_stop_tasks_by_owner(proc);
}

void process_terminate_from_wm(process_t *proc) {
    if (!proc) return;
    proc->async_task_count = 0;
    __atomic_store_n(&proc->is_running, 0, __ATOMIC_RELEASE);
    proc->completed_and_acknowledged = true;
    process_thread_main_exit(proc);
    if (proc->pid != 0u) {
        ipc_process_terminated(proc->pid);
    }
    async_stop_tasks_by_owner(proc);
}

int process_kill_by_pid(uint32_t pid) {
    ipo_reg_t pflags = spin_lock_irqsave(&s_proc_lock);
    process_t *curr = process_list;
    while (curr != NULL && curr->pid != pid) {
        curr = curr->next;
    }
    if (!curr) {
        spin_unlock_irqrestore(&s_proc_lock, pflags);
        printf("kill: no process found with PID %u\n", pid);
        return -1;
    }
    bool in_live_batch = false;
    if (batch_active && batch_procs) {
        for (int i = 0; i < batch_proc_count; i++) {
            if (batch_procs[i] == curr) {
                in_live_batch = true;
                break;
            }
        }
    }
    char *name_copy = curr->name ? kstrdup(curr->name) : NULL;
    if (in_live_batch) {
        curr->async_task_count = 0;
        __atomic_store_n(&curr->is_running, 0, __ATOMIC_RELEASE);
        curr->exit_code = 137;
        curr->completed_and_acknowledged = true;
        spin_unlock_irqrestore(&s_proc_lock, pflags);
        process_thread_main_exit(curr);
        ipc_process_terminated(pid);
        async_stop_tasks_by_owner(curr);
        wm_destroy_windows_for_pid(pid);
        printf("[process] pid=%u (%s) signaled for termination.\n",
               pid, name_copy ? name_copy : "unnamed");
        if (name_copy) kfree(name_copy);
        return 0;
    }
    spin_unlock_irqrestore(&s_proc_lock, pflags);

    async_stop_tasks_by_owner(curr);
    curr->async_task_count = 0;

    process_cleanup(curr);
    printf("[process] pid=%u (%s) killed and memory freed.\n",
           pid, name_copy ? name_copy : "unnamed");
    if (name_copy) kfree(name_copy);
    return 0;
}

process_t *process_find_by_pid(uint32_t pid) {
    ipo_reg_t pflags = spin_lock_irqsave(&s_proc_lock);
    process_t *curr = process_list;
    process_t *found = NULL;
    while (curr != NULL) {
        if (curr->pid == pid) {
            found = curr;
            break;
        }
        curr = curr->next;
    }
    spin_unlock_irqrestore(&s_proc_lock, pflags);
    return found;
}

/* True while process stays in process_list (including keep-alive). */
bool process_is_alive(uint32_t pid) {
    return process_find_by_pid(pid) != NULL;
}

bool process_is_running(const process_t *proc) {
    return proc != NULL && __atomic_load_n(&proc->is_running, __ATOMIC_ACQUIRE) != 0;
}

static bool process_is_in_live_batch_locked(const process_t *proc) {
    if (!proc || !batch_active || !batch_procs) return false;
    for (int i = 0; i < batch_proc_count; i++) {
        if (batch_procs[i] == proc) return true;
    }
    return false;
}

int process_kill_all(void) {
    ipo_reg_t pflags = spin_lock_irqsave(&s_proc_lock);
    bool empty = (process_list == NULL);
    spin_unlock_irqrestore(&s_proc_lock, pflags);
    if (empty) {
        printf("No active processes to kill.\n");
        return 0;
    }

    async_stop_all_tasks();

    uint32_t killed = 0;
    for (;;) {
        pflags = spin_lock_irqsave(&s_proc_lock);
        process_t *proc = NULL;
        for (process_t *c = process_list; c != NULL; c = c->next) {
            if (!process_is_in_live_batch_locked(c)) {
                proc = c;
                break;
            }
        }
        spin_unlock_irqrestore(&s_proc_lock, pflags);
        if (!proc) break;
        proc->async_task_count = 0;
        char *name_copy = proc->name ? kstrdup(proc->name) : NULL;
        uint32_t pid = proc->pid;

        process_cleanup(proc);
        printf("[process] killed pid=%u (%s)\n", pid, name_copy ? name_copy : "unnamed");
        if (name_copy) kfree(name_copy);
        killed++;
    }

    if (batch_active && batch_procs && batch_proc_count > 0) {
        int bcnt = batch_proc_count;
        for (int i = 0; i < bcnt; i++) {
            pflags = spin_lock_irqsave(&s_proc_lock);
            process_t *bp = (batch_active && batch_procs && i < batch_proc_count) ? batch_procs[i] : NULL;
            if (!bp) {
                spin_unlock_irqrestore(&s_proc_lock, pflags);
                continue;
            }
            uint32_t pid = bp->pid;
            char *name_copy = bp->name ? kstrdup(bp->name) : NULL;
            bp->async_task_count = 0;
            __atomic_store_n(&bp->is_running, 0, __ATOMIC_RELEASE);
            bp->exit_code = 137;
            bp->completed_and_acknowledged = true;
            spin_unlock_irqrestore(&s_proc_lock, pflags);

            process_thread_main_exit(bp);
            ipc_process_terminated(pid);
            wm_destroy_windows_for_pid(pid);
            printf("[process] killed pid=%u (%s)\n", pid, name_copy ? name_copy : "unnamed");
            if (name_copy) kfree(name_copy);
            killed++;
        }
    }

    printf("[process] Terminated %u process(es).\n", killed);
    return (int)killed;
}
