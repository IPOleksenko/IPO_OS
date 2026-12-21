#include <kernel/kmod.h>
#include <kernel/device.h>
#include <kernel/smp.h>
#include <driver/storage/block_dev.h>
#include <file_system/ipo_fs.h>
#include <memory/kmalloc.h>
#include <system/timer.h>
#include <ioport.h>
#include <string.h>
#include <stdio.h>

typedef struct kmod_format_entry {
    char *name;
    uint8_t *magic;
    uint32_t magic_len;
    uint32_t offset;
    kmod_format_loader_fn_t loader;
    struct kmod_format_entry *next;
} kmod_format_entry_t;

typedef struct kmod_fmt_frame {
    uint32_t cpu_id;
    const void *buf;
    size_t size;
    kmod_format_loader_fn_t loader;
    struct kmod_fmt_frame *prev;
} kmod_fmt_frame_t;

typedef struct kmod_load_frame {
    uint32_t cpu_id;
    uint32_t mod_id;
    struct kmod_load_frame *prev;
} kmod_load_frame_t;

static kmod_t              *s_kmod_head = NULL;
static kmod_hooks_t        *s_kmod_hooks_head = NULL;
static kmod_format_entry_t *s_kmod_formats = NULL;
static kmod_fmt_frame_t    *s_kmod_fmt_frames = NULL;
static kmod_load_frame_t   *s_kmod_load_frames = NULL;
static spinlock_t           s_kmod_lock = {0};
static uint32_t             s_next_kmod_id = 1;
static bool                 s_kmod_initialized = false;
static uint32_t             s_kmod_continuous_tick_count = 0;
static uint32_t             s_kmod_char_out_count = 0;
static bool                *s_kmod_active_keys = NULL;
static uint32_t             s_kmod_active_keys_cap = 0;
static uint32_t             s_kmod_keys_down_count = 0;
static bool                 s_kmod_e0_prefix = false;
static uint32_t             s_kmod_last_tick_ms = 0;

static char *kmod_strdup_local(const char *s) {
    if (!s) s = "";
    size_t len = strlen(s);
    char *p = (char *)kmalloc(len + 1u);
    if (p) {
        if (len > 0u) memcpy(p, s, len);
        p[len] = '\0';
    }
    return p;
}

const kernel_sym_entry_t *kmod_get_symbols(size_t *count) {
    if (&s_kernel_syms_count && count) *count = s_kernel_syms_count;
    else if (count) *count = 0;
    return s_kernel_syms;
}

void *kmod_resolve_symbol(const char *name) {
    if (!name || !*name) return NULL;
    if (!s_kernel_syms || !&s_kernel_syms_count || s_kernel_syms_count == 0) return NULL;

    /* Kernel symbol table is sorted alphabetically */
    int left = 0;
    int right = (int)s_kernel_syms_count - 1;
    while (left <= right) {
        int mid = left + (right - left) / 2;
        int cmp = strcmp(s_kernel_syms[mid].name, name);
        if (cmp == 0) {
            return s_kernel_syms[mid].addr;
        } else if (cmp < 0) {
            left = mid + 1;
        } else {
            right = mid - 1;
        }
    }
    return NULL;
}

int kmod_init(void) {
    if (s_kmod_initialized) return 0;
    spinlock_init(&s_kmod_lock);
    s_kmod_head = NULL;
    s_kmod_formats = NULL;
    s_next_kmod_id = 1;
    s_kmod_initialized = true;
    printf("[kmod] Kernel Module Subsystem initialized (%u kernel symbols exported).\n",
           &s_kernel_syms_count ? (uint32_t)s_kernel_syms_count : 0);
    return 0;
}

int kmod_register_format(const char *name, const uint8_t *magic,
                         uint32_t magic_len, uint32_t offset,
                         kmod_format_loader_fn_t loader) {
    if (!name || !*name || !magic || magic_len == 0u || !loader) return -1;
    if (!s_kmod_initialized) kmod_init();

    kmod_format_entry_t *e = (kmod_format_entry_t *)kmalloc(sizeof(kmod_format_entry_t));
    if (!e) return -2;
    e->name = kmod_strdup_local(name);
    e->magic = (uint8_t *)kmalloc(magic_len);
    if (!e->name || !e->magic) {
        if (e->name) kfree(e->name);
        if (e->magic) kfree(e->magic);
        kfree(e);
        return -2;
    }
    memcpy(e->magic, magic, magic_len);
    e->magic_len = magic_len;
    e->offset = offset;
    e->loader = loader;

    spin_lock_nopreempt(&s_kmod_lock);
    e->next = s_kmod_formats;
    s_kmod_formats = e;
    spin_unlock_nopreempt(&s_kmod_lock);
    return 0;
}

int kmod_unregister_format(const char *name) {
    if (!name || !*name) return -1;
    spin_lock_nopreempt(&s_kmod_lock);
    kmod_format_entry_t **curr = &s_kmod_formats;
    while (*curr) {
        kmod_format_entry_t *e = *curr;
        if (strcmp(e->name, name) == 0) {
            *curr = e->next;
            spin_unlock_nopreempt(&s_kmod_lock);
            kfree(e->name);
            kfree(e->magic);
            kfree(e);
            return 0;
        }
        curr = &e->next;
    }
    spin_unlock_nopreempt(&s_kmod_lock);
    return -2;
}

static void kmod_free_strings(kmod_t *m) {
    if (m->name) kfree(m->name);
    if (m->author) kfree(m->author);
    if (m->description) kfree(m->description);
    m->name = m->author = m->description = NULL;
}

static char *kmod_basename_alloc(const char *path) {
    if (!path || !*path) return NULL;
    const char *base = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/') base = p + 1;
    }
    if (!*base) return NULL;

    size_t len = strlen(base);
    size_t cut = len;
    for (size_t i = len; i > 0; i--) {
        if (base[i - 1] == '.') {
            if (i - 1 > 0) cut = i - 1;
            break;
        }
    }
    char *out = (char *)kmalloc(cut + 1u);
    if (!out) return NULL;
    memcpy(out, base, cut);
    out[cut] = '\0';
    return out;
}

static kmod_format_loader_fn_t kmod_find_format_loader(const uint8_t *buf, size_t size) {
    spin_lock_nopreempt(&s_kmod_lock);
    for (kmod_format_entry_t *f = s_kmod_formats; f != NULL; f = f->next) {
        if (size >= (size_t)f->offset + f->magic_len &&
            memcmp(buf + f->offset, f->magic, f->magic_len) == 0) {
            kmod_format_loader_fn_t fn = f->loader;
            spin_unlock_nopreempt(&s_kmod_lock);
            return fn;
        }
    }
    spin_unlock_nopreempt(&s_kmod_lock);
    return NULL;
}

static uint32_t kmod_current_loading_id(void) {
    uint32_t cpu_id = smp_get_current_cpu_id();
    uint32_t id = 0u;
    spin_lock_nopreempt(&s_kmod_lock);
    for (kmod_load_frame_t *f = s_kmod_load_frames; f != NULL; f = f->prev) {
        if (f->cpu_id == cpu_id) {
            id = f->mod_id;
            break;
        }
    }
    spin_unlock_nopreempt(&s_kmod_lock);
    return id;
}

static void kmod_unregister_hooks_by_mod_id(uint32_t mod_id) {
    if (mod_id == 0u) return;
    spin_lock_nopreempt(&s_kmod_lock);
    kmod_hooks_t **pp = &s_kmod_hooks_head;
    while (*pp) {
        kmod_hooks_t *h = *pp;
        if (h->mod_id == mod_id) {
            *pp = h->next;
            if ((h->flags & KMOD_HOOK_CONTINUOUS_TICK) && s_kmod_continuous_tick_count > 0u) {
                s_kmod_continuous_tick_count--;
            }
            if (h->on_char_output && s_kmod_char_out_count > 0u) {
                s_kmod_char_out_count--;
            }
            if (h->name) kfree(h->name);
            kfree(h);
        } else {
            pp = &h->next;
        }
    }
    spin_unlock_nopreempt(&s_kmod_lock);
}

int kmod_register_hooks(const kmod_hooks_t *hooks) {
    if (!hooks || !hooks->name || !hooks->name[0]) return -1;
    if (!s_kmod_initialized) kmod_init();

    kmod_hooks_t *node = (kmod_hooks_t *)kmalloc(sizeof(kmod_hooks_t));
    if (!node) return -2;
    memset(node, 0, sizeof(*node));
    node->name = kmod_strdup_local(hooks->name);
    if (!node->name) {
        kfree(node);
        return -2;
    }
    node->mod_id         = hooks->mod_id ? hooks->mod_id : kmod_current_loading_id();
    node->flags          = hooks->flags;
    node->on_tick        = hooks->on_tick;
    node->on_key         = hooks->on_key;
    node->on_command     = hooks->on_command;
    node->on_char_output = hooks->on_char_output;

    spin_lock_nopreempt(&s_kmod_lock);
    kmod_hooks_t **pp = &s_kmod_hooks_head;
    while (*pp) {
        kmod_hooks_t *old = *pp;
        if (old->name && strcmp(old->name, node->name) == 0) {
            *pp = old->next;
            if ((old->flags & KMOD_HOOK_CONTINUOUS_TICK) && s_kmod_continuous_tick_count > 0u) {
                s_kmod_continuous_tick_count--;
            }
            if (old->on_char_output && s_kmod_char_out_count > 0u) {
                s_kmod_char_out_count--;
            }
            kfree(old->name);
            kfree(old);
            break;
        }
        pp = &old->next;
    }
    node->next = s_kmod_hooks_head;
    s_kmod_hooks_head = node;
    if (node->flags & KMOD_HOOK_CONTINUOUS_TICK) s_kmod_continuous_tick_count++;
    if (node->on_char_output) s_kmod_char_out_count++;
    spin_unlock_nopreempt(&s_kmod_lock);
    return 0;
}

int kmod_unregister_hooks(const char *name) {
    if (!name || !*name) return -1;
    spin_lock_nopreempt(&s_kmod_lock);
    kmod_hooks_t **pp = &s_kmod_hooks_head;
    while (*pp) {
        kmod_hooks_t *h = *pp;
        if (h->name && strcmp(h->name, name) == 0) {
            *pp = h->next;
            if ((h->flags & KMOD_HOOK_CONTINUOUS_TICK) && s_kmod_continuous_tick_count > 0u) {
                s_kmod_continuous_tick_count--;
            }
            if (h->on_char_output && s_kmod_char_out_count > 0u) {
                s_kmod_char_out_count--;
            }
            spin_unlock_nopreempt(&s_kmod_lock);
            kfree(h->name);
            kfree(h);
            return 0;
        }
        pp = &h->next;
    }
    spin_unlock_nopreempt(&s_kmod_lock);
    return -2;
}

uint32_t kmod_get_hook_mask_for_mod(uint32_t mod_id) {
    if (mod_id == 0u) return 0u;
    uint32_t mask = 0u;
    spin_lock_nopreempt(&s_kmod_lock);
    for (kmod_hooks_t *h = s_kmod_hooks_head; h != NULL; h = h->next) {
        if (h->mod_id == mod_id) {
            if (h->on_tick) mask |= (1u << 0);
            if (h->on_key) mask |= (1u << 1);
            if (h->on_command) mask |= (1u << 2);
            if (h->on_char_output) mask |= (1u << 3);
        }
    }
    spin_unlock_nopreempt(&s_kmod_lock);
    return mask;
}

void kmod_clear_key_state(void) {
    if (s_kmod_active_keys && s_kmod_active_keys_cap > 0u) {
        memset(s_kmod_active_keys, 0, (size_t)s_kmod_active_keys_cap * sizeof(bool));
    }
    s_kmod_keys_down_count = 0u;
    s_kmod_e0_prefix = false;
}

void kmod_dispatch_tick(void) {
    if (!s_kmod_hooks_head) return;
    if (s_kmod_keys_down_count == 0u && s_kmod_continuous_tick_count == 0u) return;

    uint32_t now = timer_millis();
    if (now - s_kmod_last_tick_ms < 50u) return;
    s_kmod_last_tick_ms = now;

    uint32_t n = 0u;
    spin_lock_nopreempt(&s_kmod_lock);
    for (kmod_hooks_t *h = s_kmod_hooks_head; h != NULL; h = h->next) {
        if (h->on_tick && (s_kmod_keys_down_count > 0u || (h->flags & KMOD_HOOK_CONTINUOUS_TICK))) n++;
    }
    if (n == 0u) {
        spin_unlock_nopreempt(&s_kmod_lock);
        return;
    }
    void (**fns)(void) = (void (**)(void))kmalloc((size_t)n * sizeof(*fns));
    if (!fns) {
        spin_unlock_nopreempt(&s_kmod_lock);
        return;
    }
    uint32_t idx = 0u;
    for (kmod_hooks_t *h = s_kmod_hooks_head; h != NULL && idx < n; h = h->next) {
        if (h->on_tick && (s_kmod_keys_down_count > 0u || (h->flags & KMOD_HOOK_CONTINUOUS_TICK))) {
            fns[idx++] = h->on_tick;
        }
    }
    spin_unlock_nopreempt(&s_kmod_lock);

    for (uint32_t i = 0u; i < idx; i++) {
        fns[i]();
    }
    kfree(fns);
}

bool kmod_dispatch_key(uint8_t scancode, bool is_break) {
    if (!s_kmod_hooks_head) return false;
    if (scancode == 0xE0u) {
        s_kmod_e0_prefix = true;
        return false;
    }
    bool is_ext = s_kmod_e0_prefix;
    s_kmod_e0_prefix = false;

    uint16_t key_idx = (uint16_t)(scancode & 0x7Fu) | (is_ext ? 0x80u : 0x00u);
    if (key_idx >= s_kmod_active_keys_cap) {
        uint32_t ncap = s_kmod_active_keys_cap ? s_kmod_active_keys_cap : 128u;
        while (ncap <= key_idx) ncap *= 2u;
        bool *nbuf = (bool *)krealloc(s_kmod_active_keys, (size_t)ncap * sizeof(bool));
        if (nbuf) {
            if (ncap > s_kmod_active_keys_cap) {
                memset(&nbuf[s_kmod_active_keys_cap], 0, (size_t)(ncap - s_kmod_active_keys_cap) * sizeof(bool));
            }
            s_kmod_active_keys = nbuf;
            s_kmod_active_keys_cap = ncap;
        }
    }
    if (s_kmod_active_keys && key_idx < s_kmod_active_keys_cap) {
        if (!is_break) {
            if (!s_kmod_active_keys[key_idx]) {
                s_kmod_active_keys[key_idx] = true;
                s_kmod_keys_down_count++;
            }
        } else if (s_kmod_active_keys[key_idx]) {
            s_kmod_active_keys[key_idx] = false;
            if (s_kmod_keys_down_count > 0u) s_kmod_keys_down_count--;
        }
    }

    uint32_t n = 0u;
    spin_lock_nopreempt(&s_kmod_lock);
    for (kmod_hooks_t *h = s_kmod_hooks_head; h != NULL; h = h->next) {
        if (h->on_key) n++;
    }
    if (n == 0u) {
        spin_unlock_nopreempt(&s_kmod_lock);
        return false;
    }
    bool (**fns)(uint8_t, bool) = (bool (**)(uint8_t, bool))kmalloc((size_t)n * sizeof(*fns));
    if (!fns) {
        spin_unlock_nopreempt(&s_kmod_lock);
        return false;
    }
    uint32_t idx = 0u;
    for (kmod_hooks_t *h = s_kmod_hooks_head; h != NULL && idx < n; h = h->next) {
        if (h->on_key) fns[idx++] = h->on_key;
    }
    spin_unlock_nopreempt(&s_kmod_lock);

    bool consumed = false;
    for (uint32_t i = 0u; i < idx; i++) {
        if (fns[i](scancode, is_break)) {
            consumed = true;
            break;
        }
    }
    kfree(fns);
    return consumed;
}

int kmod_dispatch_command(const char *cmd, int argc, char **argv) {
    if (!s_kmod_hooks_head) return -1;
    uint32_t n = 0u;
    spin_lock_nopreempt(&s_kmod_lock);
    for (kmod_hooks_t *h = s_kmod_hooks_head; h != NULL; h = h->next) {
        if (h->on_command) n++;
    }
    if (n == 0u) {
        spin_unlock_nopreempt(&s_kmod_lock);
        return -1;
    }
    int (**fns)(const char *, int, char **) = (int (**)(const char *, int, char **))kmalloc((size_t)n * sizeof(*fns));
    if (!fns) {
        spin_unlock_nopreempt(&s_kmod_lock);
        return -1;
    }
    uint32_t idx = 0u;
    for (kmod_hooks_t *h = s_kmod_hooks_head; h != NULL && idx < n; h = h->next) {
        if (h->on_command) fns[idx++] = h->on_command;
    }
    spin_unlock_nopreempt(&s_kmod_lock);

    int rc = -1;
    for (uint32_t i = 0u; i < idx; i++) {
        if (fns[i](cmd, argc, argv) == 0) {
            rc = 0;
            break;
        }
    }
    kfree(fns);
    return rc;
}

bool kmod_has_char_output(void) {
    return __atomic_load_n(&s_kmod_char_out_count, __ATOMIC_RELAXED) > 0u;
}

char kmod_dispatch_char_output(char c) {
    if (__atomic_load_n(&s_kmod_char_out_count, __ATOMIC_RELAXED) == 0u) return c;
    char (*stack_fns[8])(char);
    char (**fns)(char) = stack_fns;
    uint32_t n = 0u;
    spin_lock_nopreempt(&s_kmod_lock);
    for (kmod_hooks_t *h = s_kmod_hooks_head; h != NULL; h = h->next) {
        if (h->on_char_output) n++;
    }
    if (n == 0u) {
        spin_unlock_nopreempt(&s_kmod_lock);
        return c;
    }
    if (n > 8u) {
        fns = (char (**)(char))kmalloc((size_t)n * sizeof(*fns));
        if (!fns) {
            spin_unlock_nopreempt(&s_kmod_lock);
            return c;
        }
    }
    uint32_t idx = 0u;
    for (kmod_hooks_t *h = s_kmod_hooks_head; h != NULL && idx < n; h = h->next) {
        if (h->on_char_output) fns[idx++] = h->on_char_output;
    }
    spin_unlock_nopreempt(&s_kmod_lock);

    char res = c;
    for (uint32_t i = 0u; i < idx; i++) {
        res = fns[i](res);
    }
    if (fns != stack_fns) kfree(fns);
    return res;
}

int kmod_load_buffer_named(const char *default_name, const void *buf,
                           size_t size, kmod_t **out_mod) {
    if (!buf || size == 0u) return -1;
    if (!s_kmod_initialized) kmod_init();

    /* Try registered format loaders before falling back to flat binary (cycle-safe, uncapped) */
    kmod_format_loader_fn_t fmt_loader = kmod_find_format_loader((const uint8_t *)buf, size);
    if (fmt_loader) {
        uint32_t cpu_id = smp_get_current_cpu_id();
        bool cycle = false;
        spin_lock_nopreempt(&s_kmod_lock);
        for (kmod_fmt_frame_t *f = s_kmod_fmt_frames; f != NULL; f = f->prev) {
            if (f->cpu_id == cpu_id && f->loader == fmt_loader &&
                f->buf == buf && f->size == size) {
                cycle = true;
                break;
            }
        }
        kmod_fmt_frame_t frame = {
            .cpu_id = cpu_id,
            .buf = buf,
            .size = size,
            .loader = fmt_loader,
            .prev = s_kmod_fmt_frames
        };
        if (!cycle) {
            s_kmod_fmt_frames = &frame;
        }
        spin_unlock_nopreempt(&s_kmod_lock);
        if (cycle) {
            serial_printf("[kmod] Recursive format loader cycle aborted.\n");
            return -5;
        }
        int fmt_rc = fmt_loader(default_name, buf, size, out_mod);
        spin_lock_nopreempt(&s_kmod_lock);
        for (kmod_fmt_frame_t **pp = &s_kmod_fmt_frames; *pp != NULL; pp = &(*pp)->prev) {
            if (*pp == &frame) {
                *pp = frame.prev;
                break;
            }
        }
        spin_unlock_nopreempt(&s_kmod_lock);
        return fmt_rc;
    }

    if (default_name && default_name[0] && kmod_find_by_name(default_name) != NULL) {
        serial_printf("[kmod] Module '%s' is already loaded.\n", default_name);
        return -5;
    }

    uint8_t *image = (uint8_t *)kmalloc(size);
    if (!image) {
        serial_printf("[kmod] Failed to allocate %u bytes for bare-metal module image.\n", (uint32_t)size);
        return -6;
    }
    memcpy(image, buf, size);

    kmod_init_meta_t meta;
    memset(&meta, 0, sizeof(meta));

    uint32_t mod_id = __atomic_fetch_add(&s_next_kmod_id, 1u, __ATOMIC_SEQ_CST);
    kmod_load_frame_t lframe = {
        .cpu_id = smp_get_current_cpu_id(),
        .mod_id = mod_id,
        .prev = NULL
    };
    spin_lock_nopreempt(&s_kmod_lock);
    lframe.prev = s_kmod_load_frames;
    s_kmod_load_frames = &lframe;
    spin_unlock_nopreempt(&s_kmod_lock);

    kmod_entry_fn_t entry = (kmod_entry_fn_t)(uintptr_t)image;
    int init_ret = entry(kmod_resolve_symbol, &meta);

    spin_lock_nopreempt(&s_kmod_lock);
    for (kmod_load_frame_t **pp = &s_kmod_load_frames; *pp != NULL; pp = &(*pp)->prev) {
        if (*pp == &lframe) {
            *pp = lframe.prev;
            break;
        }
    }
    spin_unlock_nopreempt(&s_kmod_lock);

    if (init_ret < 0) {
        kmod_unregister_hooks_by_mod_id(mod_id);
        serial_printf("[kmod] Bare-metal module '%s' entry() failed with code %d\n",
                      (default_name && default_name[0]) ? default_name : "unknown", init_ret);
        kfree(image);
        return init_ret;
    }

    char *fallback_buf = NULL;
    const char *mod_name = (meta.name && meta.name[0]) ? meta.name : default_name;
    if (!mod_name || !mod_name[0]) {
        int need = snprintf(NULL, 0, "kmod_%u", mod_id);
        if (need >= 0) {
            fallback_buf = (char *)kmalloc((size_t)need + 1u);
            if (fallback_buf) {
                snprintf(fallback_buf, (size_t)need + 1u, "kmod_%u", mod_id);
                mod_name = fallback_buf;
            }
        }
        if (!mod_name || !mod_name[0]) mod_name = "kmod";
    }

    if (kmod_find_by_name(mod_name) != NULL) {
        serial_printf("[kmod] Module '%s' is already loaded.\n", mod_name);
        if (fallback_buf) kfree(fallback_buf);
        if (meta.cleanup) meta.cleanup();
        kmod_unregister_hooks_by_mod_id(mod_id);
        kfree(image);
        return -5;
    }

    kmod_t *mod = (kmod_t *)kmalloc(sizeof(kmod_t));
    if (!mod) {
        if (fallback_buf) kfree(fallback_buf);
        if (meta.cleanup) meta.cleanup();
        kmod_unregister_hooks_by_mod_id(mod_id);
        kfree(image);
        return -8;
    }
    memset(mod, 0, sizeof(kmod_t));

    mod->name        = kmod_strdup_local(mod_name);
    if (fallback_buf) kfree(fallback_buf);
    mod->author      = kmod_strdup_local((meta.author && meta.author[0]) ? meta.author : "");
    mod->description = kmod_strdup_local((meta.description && meta.description[0])
                                         ? meta.description
                                         : "Kernel Module Binary");
    if (!mod->name || !mod->author || !mod->description) {
        if (meta.cleanup) meta.cleanup();
        kmod_unregister_hooks_by_mod_id(mod_id);
        kmod_free_strings(mod);
        kfree(mod);
        kfree(image);
        return -6;
    }

    mod->id         = mod_id;
    mod->flags      = KMOD_FLAG_LOADED | KMOD_FLAG_ACTIVE;
    mod->image_base = image;
    mod->image_size = size;
    mod->init       = (int (*)(void))(uintptr_t)image;
    mod->cleanup    = meta.cleanup;

    spin_lock_nopreempt(&s_kmod_lock);
    mod->next = s_kmod_head;
    s_kmod_head = mod;
    spin_unlock_nopreempt(&s_kmod_lock);

    serial_printf("[kmod] Loaded bare-metal module '%s' (by %s, id=%u, %u bytes @ %p)\n",
                  mod->name, mod->author, mod->id, (uint32_t)mod->image_size, mod->image_base);

    if (out_mod) *out_mod = mod;
    return 0;
}

int kmod_load_buffer(const void *buf, size_t size, kmod_t **out_mod) {
    return kmod_load_buffer_named(NULL, buf, size, out_mod);
}

int kmod_load_file(const char *path, kmod_t **out_mod) {
    if (!path || !*path) return -1;

    ipo_fs_lock();
    struct ipo_inode st;
    if (!ipo_fs_stat(path, &st)) {
        ipo_fs_unlock();
        serial_printf("[kmod] File not found: '%s'\n", path);
        return -2;
    }

    if ((st.mode & IPO_INODE_TYPE_DIR) != 0) {
        ipo_fs_unlock();
        serial_printf("[kmod] Cannot load '%s': is a directory\n", path);
        return -3;
    }

    uint32_t file_sz = (uint32_t)st.size;
    if (file_sz == 0u) {
        ipo_fs_unlock();
        serial_printf("[kmod] Invalid module file size: %u bytes\n", file_sz);
        return -3;
    }

    int fd = ipo_fs_open(path);
    if (fd < 0) {
        ipo_fs_unlock();
        serial_printf("[kmod] Failed to open module file: '%s'\n", path);
        return -2;
    }

    uint8_t *buf = (uint8_t *)kmalloc(file_sz);
    if (!buf) {
        ipo_fs_close(fd);
        ipo_fs_unlock();
        return -4;
    }

    int read_bytes = ipo_fs_read(fd, buf, file_sz, 0);
    ipo_fs_close(fd);
    ipo_fs_unlock();

    if (read_bytes != (int)file_sz) {
        kfree(buf);
        return -5;
    }

    char *base_name = kmod_basename_alloc(path);
    int ret = kmod_load_buffer_named(base_name, buf, (size_t)file_sz, out_mod);
    if (base_name) kfree(base_name);
    kfree(buf);
    return ret;
}

int kmod_unload(uint32_t id) {
    if (id == 0) return -1;

    spin_lock_nopreempt(&s_kmod_lock);
    kmod_t *curr = s_kmod_head;
    kmod_t *prev = NULL;

    while (curr) {
        if (curr->id == id) {
            if (curr->ref_count > 0) {
                spin_unlock_nopreempt(&s_kmod_lock);
                serial_printf("[kmod] Cannot unload '%s': active references (%u)\n", curr->name, curr->ref_count);
                return -2;
            }

            if (prev) {
                prev->next = curr->next;
            } else {
                s_kmod_head = curr->next;
            }
            spin_unlock_nopreempt(&s_kmod_lock);

            /* Run module cleanup and remove any remaining hooks registered by this module */
            if (curr->cleanup != NULL) {
                curr->cleanup();
            }
            kmod_unregister_hooks_by_mod_id(curr->id);
            kmod_unregister_hooks(curr->name);

            serial_printf("[kmod] Unloaded module '%s' (id=%u)\n", curr->name, curr->id);

            if (curr->image_base) {
                kfree(curr->image_base);
            }
            kmod_free_strings(curr);
            kfree(curr);
            return 0;
        }
        prev = curr;
        curr = curr->next;
    }

    spin_unlock_nopreempt(&s_kmod_lock);
    return -3;
}

int kmod_unload_by_name(const char *name) {
    if (!name || !*name) return -1;
    kmod_t *mod = kmod_find_by_name(name);
    if (!mod) return -2;
    return kmod_unload(mod->id);
}

kmod_t *kmod_find_by_id(uint32_t id) {
    if (id == 0) return NULL;
    spin_lock_nopreempt(&s_kmod_lock);
    kmod_t *curr = s_kmod_head;
    while (curr) {
        if (curr->id == id) {
            spin_unlock_nopreempt(&s_kmod_lock);
            return curr;
        }
        curr = curr->next;
    }
    spin_unlock_nopreempt(&s_kmod_lock);
    return NULL;
}

kmod_t *kmod_find_by_name(const char *name) {
    if (!name || !*name) return NULL;
    spin_lock_nopreempt(&s_kmod_lock);
    kmod_t *curr = s_kmod_head;
    while (curr) {
        if (strcmp(curr->name, name) == 0) {
            spin_unlock_nopreempt(&s_kmod_lock);
            return curr;
        }
        curr = curr->next;
    }
    spin_unlock_nopreempt(&s_kmod_lock);
    return NULL;
}

uint32_t kmod_count(void) {
    spin_lock_nopreempt(&s_kmod_lock);
    uint32_t cnt = 0;
    kmod_t *curr = s_kmod_head;
    while (curr) {
        cnt++;
        curr = curr->next;
    }
    spin_unlock_nopreempt(&s_kmod_lock);
    return cnt;
}

void kmod_print_list(void) {
    if (!s_kmod_initialized) kmod_init();

    typedef struct {
        uint32_t id;
        char *name;
        char *author;
        void *image_base;
        uint32_t image_size;
        uint32_t flags;
    } kmod_row_t;

    /* Snapshot under s_kmod_lock so printf() -> kmod_dispatch_char_output() cannot self-deadlock. */
    spin_lock_nopreempt(&s_kmod_lock);
    uint32_t count = 0u;
    for (kmod_t *curr = s_kmod_head; curr != NULL; curr = curr->next) {
        count++;
    }
    kmod_row_t *rows = NULL;
    uint32_t filled = 0u;
    if (count > 0u) {
        rows = (kmod_row_t *)kmalloc((size_t)count * sizeof(kmod_row_t));
        if (rows) {
            for (kmod_t *curr = s_kmod_head; curr != NULL && filled < count; curr = curr->next) {
                rows[filled].id         = curr->id;
                rows[filled].name       = kmod_strdup_local(curr->name ? curr->name : "");
                rows[filled].author     = kmod_strdup_local(curr->author ? curr->author : "");
                rows[filled].image_base = curr->image_base;
                rows[filled].image_size = (uint32_t)curr->image_size;
                rows[filled].flags      = curr->flags;
                filled++;
            }
        }
    }
    spin_unlock_nopreempt(&s_kmod_lock);

    printf("=== Loaded Kernel Modules ===\n");
    printf("  Loaded Modules: %u\n", count);
    if (count == 0u) {
        printf("  No kernel modules loaded.\n");
        return;
    }
    if (!rows) {
        printf("  (out of memory listing modules)\n");
        return;
    }

    printf("  ID   Name             Author          Base Addr   Size    Status\n");
    printf("  -----------------------------------------------------------------\n");

    for (uint32_t i = 0u; i < filled; i++) {
        printf("  %-4u %-16s %-15s %p  %-7u %s\n",
               rows[i].id,
               rows[i].name ? rows[i].name : "",
               rows[i].author ? rows[i].author : "",
               rows[i].image_base,
               rows[i].image_size,
               (rows[i].flags & KMOD_FLAG_ACTIVE) ? "ACTIVE" : "LOADED");
        if (rows[i].name) kfree(rows[i].name);
        if (rows[i].author) kfree(rows[i].author);
    }
    kfree(rows);
}
