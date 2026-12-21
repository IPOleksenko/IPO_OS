#include <kernel/driver.h>
#include <kernel/process.h>
#include <kernel/smp.h>
#include <system/timer.h>
#include <memory/kmalloc.h>
#include <memory/address_space.h>
#include <string.h>
#include <stdio.h>

static char *driver_strdup_local(const char *s) {
    size_t len = strlen(s) + 1u;
    char *p = (char *)kmalloc(len);
    if (p) memcpy(p, s, len);
    return p;
}

static driver_t *driver_head = NULL;
static uint32_t s_continuous_tick_count = 0;

static bool driver_matches_name(const driver_t *curr, const char *name) {
    return (curr != NULL && curr->name != NULL && name != NULL && strcmp(curr->name, name) == 0);
}

static int driver_unregister_internal(const char *name, bool force);

typedef struct {
    const driver_t *drv;
    process_t *owner;
    enum {
        DRV_CB_CLEANUP = 0,
        DRV_CB_TICK,
        DRV_CB_KEY,
        DRV_CB_COMMAND,
        DRV_CB_CHAR_OUT,
    } kind;
    uint8_t scancode;
    bool is_break;
    bool key_consumed;
    const char *cmd;
    int argc;
    char **argv;
    int cmd_res;
    char ch_in;
    char ch_out;
} driver_call_ctx_t;

typedef struct driver_cb_frame {
    uint32_t cpu_id;
    struct driver_cb_frame *next;
} driver_cb_frame_t;

static spinlock_t s_drv_cb_lock = { 0 };
static driver_cb_frame_t *s_drv_cb_head = NULL;

bool driver_in_callback(void) {
    uint32_t cpu = smp_get_current_cpu_id();
    ipo_reg_t flags = spin_lock_irqsave(&s_drv_cb_lock);
    for (driver_cb_frame_t *f = s_drv_cb_head; f != NULL; f = f->next) {
        if (f->cpu_id == cpu) {
            spin_unlock_irqrestore(&s_drv_cb_lock, flags);
            return true;
        }
    }
    spin_unlock_irqrestore(&s_drv_cb_lock, flags);
    return false;
}

static void driver_owner_trampoline(void *raw) {
    driver_call_ctx_t *c = (driver_call_ctx_t *)raw;
    driver_cb_frame_t frame;
    frame.cpu_id = smp_get_current_cpu_id();
    ipo_reg_t cb_flags = spin_lock_irqsave(&s_drv_cb_lock);
    frame.next = s_drv_cb_head;
    s_drv_cb_head = &frame;
    spin_unlock_irqrestore(&s_drv_cb_lock, cb_flags);

    process_t *prev_mapped = NULL;
    process_t *prev_current = NULL;
    if (c->owner != NULL) {
        prev_mapped = process_get_mapped_app();
        prev_current = process_get_current();
        process_map_app(c->owner);
        process_set_current(c->owner);
    }

    switch (c->kind) {
        case DRV_CB_CLEANUP:
            if (c->drv->cleanup) (void)c->drv->cleanup();
            break;
        case DRV_CB_TICK:
            if (c->drv->on_tick) c->drv->on_tick();
            break;
        case DRV_CB_KEY:
            if (c->drv->on_key) c->key_consumed = c->drv->on_key(c->scancode, c->is_break);
            break;
        case DRV_CB_COMMAND:
            if (c->drv->on_command) c->cmd_res = c->drv->on_command(c->cmd, c->argc, c->argv);
            break;
        case DRV_CB_CHAR_OUT:
            if (c->drv->on_char_output) c->ch_out = c->drv->on_char_output(c->ch_in);
            break;
    }

    if (c->owner != NULL) {
        if (prev_mapped != NULL && !process_is_valid(prev_mapped)) prev_mapped = NULL;
        if (prev_current != NULL && !process_is_valid(prev_current)) prev_current = NULL;
        process_map_app(prev_mapped);
        process_set_current(prev_current);
    }

    cb_flags = spin_lock_irqsave(&s_drv_cb_lock);
    driver_cb_frame_t **pp = &s_drv_cb_head;
    while (*pp != NULL) {
        if (*pp == &frame) {
            *pp = frame.next;
            break;
        }
        pp = &(*pp)->next;
    }
    spin_unlock_irqrestore(&s_drv_cb_lock, cb_flags);
}

static bool driver_invoke_in_owner(const driver_t *drv, driver_call_ctx_t *ctx) {
    if (!drv || !ctx) return false;
    ctx->drv = drv;
    if (drv->owner != NULL) {
        process_t *owner = (process_t *)drv->owner;
        if (!process_is_valid(owner) || !owner->address_space) {
            return false;
        }
        ctx->owner = owner;
        address_space_call_with_copy(owner->address_space,
                                     driver_owner_trampoline, ctx, sizeof(*ctx));
        return true;
    }
    if ((drv->flags & DRIVER_FLAG_KERNEL) != 0u) {
        ctx->owner = NULL;
        driver_owner_trampoline(ctx);
        return true;
    }
    return false;
}

driver_t* driver_find(const char *name) {
    if (name == NULL) return NULL;
    driver_t *curr = driver_head;
    while (curr != NULL) {
        if (driver_matches_name(curr, name)) {
            return curr;
        }
        curr = curr->next;
    }
    return NULL;
}

int driver_register(driver_t *drv) {
    if (drv == NULL || drv->name == NULL || drv->name[0] == '\0') {
        return -1;
    }

    driver_t *existing = driver_find(drv->name);
    if (existing != NULL) {
        process_t *cur_owner = (drv->flags & DRIVER_FLAG_USER) ? process_get_current() : NULL;
        if (existing->owner != cur_owner ||
            ((existing->flags & DRIVER_FLAG_KERNEL) != 0u && (drv->flags & DRIVER_FLAG_USER) != 0u)) {
            return -5;
        }
        driver_unregister_internal(drv->name, (existing->flags & DRIVER_FLAG_KERNEL) != 0u);
    }

    driver_t *node = (driver_t *)kmalloc(sizeof(driver_t));
    if (node == NULL) {
        return -2;
    }
    memcpy(node, drv, sizeof(driver_t));

    node->name = driver_strdup_local(drv->name);
    if (node->name == NULL) {
        kfree(node);
        return -2;
    }

    if (drv->description != NULL) {
        node->description = driver_strdup_local(drv->description);
        if (node->description == NULL) {
            kfree(node->name);
            kfree(node);
            return -2;
        }
    } else {
        node->description = NULL;
    }

    process_t *owner = process_get_current();
    if ((node->flags & DRIVER_FLAG_USER) && owner != NULL) {
        process_set_keep_alive(owner, 1);
        node->owner = owner;
    } else {
        node->owner = NULL;
    }

    if (node->init != NULL) {
        int init_res = node->init();
        if (init_res < 0) {
            if (node->name) kfree(node->name);
            if (node->description) kfree(node->description);
            if (node->owner) process_set_keep_alive((process_t *)node->owner, 0);
            kfree(node);
            return init_res;
        }
    }

    node->next = driver_head;
    driver_head = node;
    if (node->flags & DRIVER_FLAG_CONTINUOUS_TICK) {
        s_continuous_tick_count++;
    }

    serial_printf("[driver] registered '%s': %s\n", node->name, node->description ? node->description : "");
    return 0;
}

static void driver_destroy_node(driver_t *curr) {
    if (!curr) return;
    if ((curr->flags & DRIVER_FLAG_CONTINUOUS_TICK) && s_continuous_tick_count > 0) {
        s_continuous_tick_count--;
    }

    if (curr->cleanup != NULL) {
        driver_call_ctx_t ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.kind = DRV_CB_CLEANUP;
        (void)driver_invoke_in_owner(curr, &ctx);
    }

    serial_printf("[driver] unregistered '%s'\n", curr->name);
    if (curr->owner != NULL) {
        process_set_keep_alive((process_t *)curr->owner, 0);
        curr->owner = NULL;
    }
    if (curr->name != NULL) {
        kfree(curr->name);
    }
    if (curr->description != NULL) {
        kfree(curr->description);
    }
    kfree(curr);
}

static int driver_unregister_internal(const char *name, bool force) {
    if (name == NULL) return -1;

    driver_t *curr = driver_head;
    driver_t *prev = NULL;

    while (curr != NULL) {
        if (driver_matches_name(curr, name)) {
            if (!force && (curr->flags & DRIVER_FLAG_KERNEL)) {
                return -3;
            }
            if (prev != NULL) {
                prev->next = curr->next;
            } else {
                driver_head = curr->next;
            }
            driver_destroy_node(curr);
            return 0;
        }
        prev = curr;
        curr = curr->next;
    }

    return -2;
}

int driver_unregister(const char *name) {
    return driver_unregister_internal(name, false);
}

int driver_unregister_force(const char *name) {
    return driver_unregister_internal(name, true);
}

int driver_unregister_by_pid(uint32_t pid) {
    if (pid == 0u) return -1;
    int removed = 0;
    driver_t *curr = driver_head;
    driver_t *prev = NULL;
    while (curr != NULL) {
        driver_t *next = curr->next;
        bool match = false;
        if (!(curr->flags & DRIVER_FLAG_KERNEL) &&
            curr->owner != NULL &&
            process_is_valid((process_t *)curr->owner) &&
            ((process_t *)curr->owner)->pid == pid) {
            match = true;
        }
        if (match) {
            if (prev != NULL) {
                prev->next = next;
            } else {
                driver_head = next;
            }
            driver_destroy_node(curr);
            removed++;
        } else {
            prev = curr;
        }
        curr = next;
    }
    return (removed > 0) ? removed : -2;
}

void driver_unregister_by_owner(void *owner_proc) {
    if (!owner_proc) return;
    driver_t *curr = driver_head;
    driver_t *prev = NULL;
    while (curr != NULL) {
        driver_t *next = curr->next;
        if (curr->owner == owner_proc && !(curr->flags & DRIVER_FLAG_KERNEL)) {
            if (prev != NULL) {
                prev->next = next;
            } else {
                driver_head = next;
            }
            driver_destroy_node(curr);
        } else {
            prev = curr;
        }
        curr = next;
    }
}

driver_t* driver_get_list(void) {
    return driver_head;
}

uint32_t driver_count_kernel(void) {
    uint32_t count = 0;
    driver_t *curr = driver_head;
    while (curr != NULL) {
        if (curr->flags & DRIVER_FLAG_KERNEL) count++;
        curr = curr->next;
    }
    return count;
}

uint32_t driver_count_user(void) {
    uint32_t count = 0;
    driver_t *curr = driver_head;
    while (curr != NULL) {
        if (curr->flags & DRIVER_FLAG_USER) count++;
        curr = curr->next;
    }
    return count;
}

uint32_t driver_count_owner_pids(void) {
    uint32_t count = 0;
    uint32_t cap = 0;
    uint32_t *pids = NULL;
    driver_t *curr = driver_head;
    while (curr != NULL) {
        if ((curr->flags & DRIVER_FLAG_USER) &&
            curr->owner != NULL &&
            process_is_valid((process_t *)curr->owner)) {
            uint32_t pid = ((process_t *)curr->owner)->pid;
            bool seen = false;
            for (uint32_t i = 0; i < count; i++) {
                if (pids[i] == pid) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                if (count >= cap) {
                    uint32_t ncap = cap ? cap * 2u : 8u;
                    uint32_t *np = (uint32_t *)krealloc(pids, (size_t)ncap * sizeof(uint32_t));
                    if (np) {
                        pids = np;
                        cap = ncap;
                    }
                }
                if (count < cap) {
                    pids[count++] = pid;
                }
            }
        }
        curr = curr->next;
    }
    if (pids) kfree(pids);
    return count;
}

void driver_print_list(void) {
    if (driver_head == NULL) {
        printf("  No drivers currently running.\n");
        return;
    }

    printf("  PID    NAME           PROCESS              HOOKS   DESCRIPTION\n");
    printf("  -----------------------------------------------------------------------------------\n");

    driver_t *curr = driver_head;
    while (curr != NULL) {
        char *hooks = (char *)kmalloc(16u);
        if (hooks) {
            int hpos = 0;
            if (curr->on_tick) hooks[hpos++] = 'T';
            if (curr->on_key)  hooks[hpos++] = 'K';
            if (curr->on_command) hooks[hpos++] = 'C';
            if (curr->on_char_output) hooks[hpos++] = 'O';
            if (curr->read || curr->write) hooks[hpos++] = 'I';
            if (hpos == 0) hooks[hpos++] = '-';
            hooks[hpos] = '\0';
        }

        char pid_buf[16];
        char *origin_buf = NULL;
        if (curr->flags & DRIVER_FLAG_KERNEL) {
            snprintf(pid_buf, sizeof(pid_buf), "CORE");
            origin_buf = driver_strdup_local("Kernel");
        } else if (curr->owner != NULL && process_is_valid((process_t *)curr->owner)) {
            process_t *p = (process_t *)curr->owner;
            snprintf(pid_buf, sizeof(pid_buf), "%u", p->pid);
            const char *base = p->name ? strrchr(p->name, '/') : NULL;
            base = base ? base + 1 : (p->name ? p->name : "app");
            origin_buf = driver_strdup_local(base);
        } else {
            snprintf(pid_buf, sizeof(pid_buf), "-");
            origin_buf = driver_strdup_local("Resident Process");
        }

        printf("  ");
        print_padded(pid_buf, 7);
        print_padded(curr->name, 15);
        print_padded(origin_buf ? origin_buf : "", 21);
        print_padded(hooks ? hooks : "-", 8);
        printf("%s\n", curr->description ? curr->description : "");
        if (origin_buf) kfree(origin_buf);
        if (hooks) kfree(hooks);
        curr = curr->next;
    }
    printf("\n  Hooks: T=Timer, K=Key, C=Command, O=CharOut, I=IO\n");
}

static bool *s_active_keys = NULL;
static uint32_t s_active_keys_cap = 0;
static uint32_t s_keys_down_count = 0;
static bool s_driver_e0_prefix = false;
static uint32_t s_last_driver_tick_ms = 0;

void driver_clear_key_state(void) {
    if (s_active_keys && s_active_keys_cap > 0u) {
        memset(s_active_keys, 0, (size_t)s_active_keys_cap * sizeof(bool));
    }
    s_keys_down_count = 0u;
    s_driver_e0_prefix = false;
}

void driver_dispatch_tick(void) {
    if (s_keys_down_count == 0 && s_continuous_tick_count == 0) {
        return;
    }

    uint32_t now = timer_millis();
    if (now - s_last_driver_tick_ms < 50u) {
        return;
    }
    s_last_driver_tick_ms = now;

    driver_t *curr = driver_head;
    while (curr != NULL) {
        if (curr->on_tick != NULL &&
            (s_keys_down_count > 0 || (curr->flags & DRIVER_FLAG_CONTINUOUS_TICK))) {
            driver_call_ctx_t ctx;
            memset(&ctx, 0, sizeof(ctx));
            ctx.kind = DRV_CB_TICK;
            (void)driver_invoke_in_owner(curr, &ctx);
        }
        curr = curr->next;
    }
}

bool driver_dispatch_key(uint8_t scancode, bool is_break) {
    if (scancode == 0xE0u) {
        s_driver_e0_prefix = true;
        return false;
    }
    bool is_ext = s_driver_e0_prefix;
    s_driver_e0_prefix = false;

    uint16_t key_idx = (uint16_t)(scancode & 0x7Fu) | (is_ext ? 0x80u : 0x00u);
    if (key_idx >= s_active_keys_cap) {
        uint32_t ncap = s_active_keys_cap ? s_active_keys_cap : 128u;
        while (ncap <= key_idx) ncap *= 2u;
        bool *nbuf = (bool *)krealloc(s_active_keys, (size_t)ncap * sizeof(bool));
        if (nbuf) {
            if (ncap > s_active_keys_cap) {
                memset(&nbuf[s_active_keys_cap], 0, (size_t)(ncap - s_active_keys_cap) * sizeof(bool));
            }
            s_active_keys = nbuf;
            s_active_keys_cap = ncap;
        }
    }
    if (s_active_keys && key_idx < s_active_keys_cap) {
        if (!is_break) {
            if (!s_active_keys[key_idx]) {
                s_active_keys[key_idx] = true;
                s_keys_down_count++;
            }
        } else {
            if (s_active_keys[key_idx]) {
                s_active_keys[key_idx] = false;
                if (s_keys_down_count > 0) s_keys_down_count--;
            }
        }
    }

    driver_t *curr = driver_head;
    while (curr != NULL) {
        if (curr->on_key != NULL) {
            driver_call_ctx_t ctx;
            memset(&ctx, 0, sizeof(ctx));
            ctx.kind = DRV_CB_KEY;
            ctx.scancode = scancode;
            ctx.is_break = is_break;
            if (driver_invoke_in_owner(curr, &ctx) && ctx.key_consumed) {
                return true;
            }
        }
        curr = curr->next;
    }
    return false;
}

int driver_dispatch_command(const char *cmd, int argc, char **argv) {
    driver_t *curr = driver_head;
    while (curr != NULL) {
        if (curr->on_command != NULL) {
            driver_call_ctx_t ctx;
            memset(&ctx, 0, sizeof(ctx));
            ctx.kind = DRV_CB_COMMAND;
            ctx.cmd = cmd;
            ctx.argc = argc;
            ctx.argv = argv;
            ctx.cmd_res = -1;
            if (driver_invoke_in_owner(curr, &ctx) && ctx.cmd_res == 0) {
                return 0;
            }
        }
        curr = curr->next;
    }
    return -1;
}

bool driver_has_char_output(void) {
    driver_t *curr = driver_head;
    while (curr != NULL) {
        if (curr->on_char_output != NULL) {
            return true;
        }
        curr = curr->next;
    }
    return false;
}

char driver_dispatch_char_output(char c) {
    driver_t *curr = driver_head;
    char res = c;
    while (curr != NULL) {
        if (curr->on_char_output != NULL) {
            driver_call_ctx_t ctx;
            memset(&ctx, 0, sizeof(ctx));
            ctx.kind = DRV_CB_CHAR_OUT;
            ctx.ch_in = res;
            ctx.ch_out = res;
            if (driver_invoke_in_owner(curr, &ctx)) {
                res = ctx.ch_out;
            }
        }
        curr = curr->next;
    }
    return res;
}

int driver_set_description(const char *name, const char *new_desc) {
    if (name == NULL || new_desc == NULL) return -1;
    driver_t *drv = driver_find(name);
    if (drv == NULL) return -2;

    char *copy = driver_strdup_local(new_desc);
    if (copy == NULL) return -3;

    if (drv->description != NULL) {
        kfree(drv->description);
    }
    drv->description = copy;
    return 0;
}
