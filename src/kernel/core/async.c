#include <kernel/async.h>

#include <kernel/process.h>
#include <kernel/smp.h>
#include <memory/address_space.h>
#include <file_system/ipo_fs.h>
#include <memory/kmalloc.h>
#include <system/timer.h>

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>


typedef struct async_task {
    char *name;
    async_task_fn_t fn;

    uint32_t interval_ms;
    uint32_t last_run_ms;

    bool active;

    process_t *owner;

    struct async_task *next;
} async_task_t;


static async_task_t *async_task_list = NULL;
static bool async_initialized = false;
static spinlock_t s_async_lock = {0};

static void remove_inactive_tasks_locked(void) {
    async_task_t **it = &async_task_list;

    while (*it != NULL) {
        async_task_t *task = *it;
        if (!task->active) {
            *it = task->next;
            if (task->name != NULL) {
                kfree(task->name);
                task->name = NULL;
            }
            kfree(task);
            continue;
        }
        it = &task->next;
    }
}

static void run_async_task(async_task_t *task) {
    if (task == NULL || task->fn == NULL) {
        return;
    }

    process_t *owner = task->owner;
    if (owner != NULL && !process_is_valid(owner)) {
        task->active = false;
        return;
    }

    process_t *prev_mapped = process_get_mapped_app();
    process_t *prev_current = process_get_current();

    if (owner != NULL) {
        if (owner->address_space && !address_space_activate(owner->address_space)) {
            task->active = false;
            return;
        }
        process_map_app(owner);
        process_set_current(owner);
    }

    task->fn();

    if (owner != NULL) {
        if (!process_is_valid(prev_mapped)) {
            prev_mapped = NULL;
        }
        if (!process_is_valid(prev_current)) {
            prev_current = NULL;
        }
        if (prev_mapped && prev_mapped->address_space) {
            (void)address_space_activate(prev_mapped->address_space);
        } else {
            (void)address_space_activate_kernel();
        }
        process_map_app(prev_mapped);
        process_set_current(prev_current);
    }
}

void async_scheduler_init(void)
{
    async_task_list = NULL;
    async_initialized = true;
    printf("[async] Asynchronous task scheduler initialized.\n");
}


int async_start_task(
    const char *name,
    uint32_t interval_ms,
    async_task_fn_t fn
)
{
    if (!async_initialized) {
        async_scheduler_init();
    }

    if (!name || name[0] == '\0' || fn == NULL) {
        return -1;
    }

    process_t *owner = process_get_current();

    if (interval_ms == 0) {
        interval_ms = 10000u;
    }

    uint32_t now_ms = timer_millis();
    ipo_reg_t aflags = spin_lock_irqsave(&s_async_lock);

    async_task_t *node = async_task_list;

    while (node != NULL) {
        if (node->active && strcmp(node->name, name) == 0 && node->owner == owner) {
            node->interval_ms = interval_ms;
            node->last_run_ms = now_ms;
            node->fn = fn;
            spin_unlock_irqrestore(&s_async_lock, aflags);
            return 0;
        }

        node = node->next;
    }
    spin_unlock_irqrestore(&s_async_lock, aflags);

    async_task_t *new_task = kmalloc(sizeof(async_task_t));
    if (new_task == NULL) {
        return -1;
    }

    memset(new_task, 0, sizeof(async_task_t));

    size_t name_len = strlen(name);
    new_task->name = (char *)kmalloc(name_len + 1);
    if (new_task->name == NULL) {
        kfree(new_task);
        return -1;
    }
    memcpy(new_task->name, name, name_len + 1);

    new_task->fn = fn;
    new_task->interval_ms = interval_ms;
    new_task->last_run_ms = now_ms;
    new_task->active = true;
    new_task->owner = owner;

    aflags = spin_lock_irqsave(&s_async_lock);
    new_task->next = async_task_list;
    async_task_list = new_task;
    spin_unlock_irqrestore(&s_async_lock, aflags);

    if (owner != NULL) {
        process_set_keep_alive(owner, 1);
    }

    printf(
        "[async] registered task '%s' interval=%u ms owner_pid=%u\n",
        new_task->name,
        new_task->interval_ms,
        new_task->owner ? new_task->owner->pid : 0u
    );

    return 0;
}


int async_stop_task(const char *name)
{
    if (!name) {
        return -1;
    }

    process_t *cur = process_get_current();
    ipo_reg_t aflags = spin_lock_irqsave(&s_async_lock);
    async_task_t **it = &async_task_list;

    while (*it != NULL) {
        async_task_t *node = *it;

        if (node->active && strcmp(node->name, name) == 0 &&
            (node->owner == NULL || cur == NULL || node->owner == cur)) {
            process_t *owner = node->owner;

            node->active = false;
            remove_inactive_tasks_locked();
            spin_unlock_irqrestore(&s_async_lock, aflags);

            if (owner != NULL) {
                process_set_keep_alive(owner, 0);
            }

            return 0;
        }

        it = &node->next;
    }

    spin_unlock_irqrestore(&s_async_lock, aflags);
    return -1;
}

void async_stop_tasks_by_owner(process_t *owner)
{
    if (owner == NULL) return;

    ipo_reg_t aflags = spin_lock_irqsave(&s_async_lock);
    async_task_t *node = async_task_list;
    while (node != NULL) {
        if (node->active && node->owner == owner) {
            node->active = false;
            printf("[async] stopped task '%s' for pid=%u\n", node->name, owner->pid);
        }
        node = node->next;
    }
    owner->async_task_count = 0;
    remove_inactive_tasks_locked();
    spin_unlock_irqrestore(&s_async_lock, aflags);
}

void async_stop_all_tasks(void)
{
    ipo_reg_t aflags = spin_lock_irqsave(&s_async_lock);
    async_task_t *node = async_task_list;
    while (node != NULL) {
        if (node->active) {
            node->active = false;
            printf("[async] stopped task '%s'\n", node->name);
        }
        node = node->next;
    }
    remove_inactive_tasks_locked();
    spin_unlock_irqrestore(&s_async_lock, aflags);
}


void async_scheduler_tick(void)
{
    ipo_fs_poll_external_changes();

    if (!async_initialized) {
        return;
    }

    uint32_t now_ms = timer_millis();
    if (now_ms == 0) {
        return;
    }

    /* Run at most one due task per snapshot step while holding lock only for list access */
    ipo_reg_t aflags = spin_lock_irqsave(&s_async_lock);
    remove_inactive_tasks_locked();
    async_task_t *node = async_task_list;
    while (node != NULL) {
        async_task_t *next = node->next;
        if (node->active && node->fn != NULL) {
            uint32_t elapsed = now_ms - node->last_run_ms;
            if (elapsed >= node->interval_ms) {
                node->last_run_ms = now_ms;
                async_task_t snapshot = *node;
                spin_unlock_irqrestore(&s_async_lock, aflags);
                run_async_task(&snapshot);
                aflags = spin_lock_irqsave(&s_async_lock);
                if (!snapshot.active) {
                    /* Re-check node safely in case list mutated while unlocked */
                    for (async_task_t *chk = async_task_list; chk; chk = chk->next) {
                        if (chk == node) { chk->active = false; break; }
                    }
                }
                break;
            }
        }
        node = next;
    }
    remove_inactive_tasks_locked();
    spin_unlock_irqrestore(&s_async_lock, aflags);
}