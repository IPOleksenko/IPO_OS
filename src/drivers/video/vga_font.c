#include <vga.h>
#include <arch/cpu_regs.h>
#include <kernel/smp.h>
#include <ioport.h>
#include <stddef.h>
#include <string.h>
#include <memory/kmalloc.h>
#include <file_system/ipo_fs.h>
#include <syscall.h>

static spinlock_t s_font_lock = {0};

typedef struct {
    uint8_t *bitmap;
    size_t   bitmap_len;
    size_t   bitmap_cap;
    size_t   width;
    size_t   height;
} vga_cached_glyph_slot_t;

static vga_cached_glyph_slot_t *vga_font_slots = NULL;
static size_t vga_font_slots_cap = 0;
static bool vga_font_cache_initialized = false;
static size_t s_active_glyph_w = 0;
static size_t s_active_glyph_h = 0;

size_t vga_font_get_glyph_width(void) {
    if (s_active_glyph_w > 0u) return s_active_glyph_w;
    return 8u;
}

size_t vga_font_get_glyph_height(void) {
    if (s_active_glyph_h > 0u) return s_active_glyph_h;
    uint8_t hw_h = vga_get_char_height();
    return (hw_h > 0u) ? (size_t)hw_h : 16u;
}

size_t vga_font_get_glyph_row_bytes(void) {
    size_t w = vga_font_get_glyph_width();
    size_t rb = (w + 7u) / 8u;
    return (rb > 0u) ? rb : 1u;
}

size_t vga_font_get_glyph_bytes(void) {
    size_t rb = vga_font_get_glyph_row_bytes();
    size_t h = vga_font_get_glyph_height();
    size_t total = 0u;
    if (!ipo_size_mul_ok(rb, h, &total) || total == 0u) return 16u;
    return total;
}

static bool vga_ensure_font_slots(size_t min_slots) {
    if (min_slots <= vga_font_slots_cap && vga_font_slots != NULL) return true;
    size_t new_cap = (vga_font_slots_cap == 0u) ? 256u : vga_font_slots_cap;
    while (new_cap < min_slots) {
        if (new_cap > SIZE_MAX / 2u) {
            new_cap = min_slots;
            break;
        }
        new_cap *= 2u;
    }
    size_t alloc_bytes = 0u;
    if (!ipo_size_mul_ok(new_cap, sizeof(vga_cached_glyph_slot_t), &alloc_bytes)) return false;
    vga_cached_glyph_slot_t *ns = (vga_cached_glyph_slot_t *)krealloc(vga_font_slots, alloc_bytes);
    if (!ns) return false;
    memset(ns + vga_font_slots_cap, 0, (new_cap - vga_font_slots_cap) * sizeof(vga_cached_glyph_slot_t));
    vga_font_slots = ns;
    vga_font_slots_cap = new_cap;
    return true;
}

static bool vga_slot_set_bitmap(uint32_t code, size_t gw, size_t gh, const uint8_t *data, size_t data_len) {
    if (!vga_ensure_font_slots((size_t)code + 1u)) return false;
    if (gw == 0u) gw = vga_font_get_glyph_width();
    if (gh == 0u) gh = vga_font_get_glyph_height();
    size_t row_bytes = (gw + 7u) / 8u;
    if (row_bytes == 0u) row_bytes = 1u;
    size_t need_len = 0u;
    if (!ipo_size_mul_ok(row_bytes, gh, &need_len) || need_len == 0u) return false;

    vga_cached_glyph_slot_t *slot = &vga_font_slots[code];
    if (!slot->bitmap || need_len > slot->bitmap_cap) {
        size_t new_cap = (slot->bitmap_cap == 0u) ? need_len : slot->bitmap_cap;
        while (new_cap < need_len) {
            if (new_cap > SIZE_MAX / 2u) {
                new_cap = need_len;
                break;
            }
            new_cap *= 2u;
        }
        uint8_t *nb = (uint8_t *)krealloc(slot->bitmap, new_cap);
        if (!nb) return false;
        slot->bitmap = nb;
        slot->bitmap_cap = new_cap;
    }
    if (data && data_len > 0u) {
        size_t copy_len = (data_len < need_len) ? data_len : need_len;
        memcpy(slot->bitmap, data, copy_len);
        if (copy_len < need_len) {
            memset(slot->bitmap + copy_len, 0, need_len - copy_len);
        }
    } else {
        memset(slot->bitmap, 0, need_len);
    }
    slot->bitmap_len = need_len;
    slot->width = gw;
    slot->height = gh;
    return true;
}

bool vga_font_set_glyph_dimensions(size_t width, size_t height) {
    if (width == 0u || height == 0u) return false;
    size_t rb = (width + 7u) / 8u;
    size_t total = 0u;
    if (!ipo_size_mul_ok(rb, height, &total) || total == 0u) return false;
    s_active_glyph_w = width;
    s_active_glyph_h = height;
    return true;
}

static uint8_t s_plane2_saved_gc6 = 0x0Eu;

ipo_reg_t vga_plane2_font_enter(void) {
    ipo_reg_t flags = arch_irq_save_regs();
    outb(0x3CE, 0x06);
    s_plane2_saved_gc6 = inb(0x3CF);

    outb(0x3C4, 0x00); outb(0x3C5, 0x01); /* Synchronous reset */
    outb(0x3C4, 0x02); outb(0x3C5, 0x04); /* Plane 2 */
    outb(0x3C4, 0x04); outb(0x3C5, 0x07); /* Sequential addressing (disable odd/even) */
    outb(0x3C4, 0x00); outb(0x3C5, 0x03); /* Clear reset */

    outb(0x3CE, 0x00); outb(0x3CF, 0x00);
    outb(0x3CE, 0x01); outb(0x3CF, 0x00);
    outb(0x3CE, 0x03); outb(0x3CF, 0x00);
    outb(0x3CE, 0x04); outb(0x3CF, 0x02); /* Read map = Plane 2 */
    outb(0x3CE, 0x05); outb(0x3CF, 0x00); /* Write mode 0 */
    outb(0x3CE, 0x06); outb(0x3CF, 0x04); /* Map 64 KiB at 0xA0000 only */
    outb(0x3CE, 0x08); outb(0x3CF, 0xFF);

    return flags;
}

void vga_plane2_font_exit(ipo_reg_t saved_flags) {
    outb(0x3C4, 0x00); outb(0x3C5, 0x01);
    outb(0x3C4, 0x02); outb(0x3C5, 0x03); /* Enable planes 0 & 1 */
    outb(0x3C4, 0x04); outb(0x3C5, 0x03); /* Odd/even addressing */
    outb(0x3C4, 0x00); outb(0x3C5, 0x03);

    outb(0x3CE, 0x00); outb(0x3CF, 0x00);
    outb(0x3CE, 0x01); outb(0x3CF, 0x00);
    outb(0x3CE, 0x03); outb(0x3CF, 0x00);
    outb(0x3CE, 0x04); outb(0x3CF, 0x00);
    outb(0x3CE, 0x05); outb(0x3CF, 0x10); /* Normal host mode */
    outb(0x3CE, 0x06); outb(0x3CF, s_plane2_saved_gc6); /* Restore prior memory map (0xB8000 or 0xB0000) */
    outb(0x3CE, 0x08); outb(0x3CF, 0xFF);

    arch_irq_restore_regs(saved_flags);
}

void vga_init_font_cache(void) {
    if (!vga_ensure_font_slots(256u)) {
        return;
    }

    size_t gw = vga_font_get_glyph_width();
    size_t gh = vga_font_get_glyph_height();
    size_t def_bytes = vga_font_get_glyph_bytes();
    for (uint32_t c = 0; c < 256u; c++) {
        const uint8_t *def = vga_default_font_get_glyph((uint8_t)c);
        (void)vga_slot_set_bitmap(c, gw, gh, def, def ? 16u : def_bytes);
    }

    if (!vga_is_graphics_mode()) {
        ipo_reg_t flags = vga_plane2_font_enter();

        /* Verify Plane 2 font memory is populated by checking 'A' (0x41). */
        volatile uint8_t *test_ptr = (volatile uint8_t *)(ipo_vaddr_t)(0xA0000u + ((uint32_t)'A' * 32u));
        bool readable = false;
        size_t hw_h = (gh <= 32u) ? gh : 32u;
        for (size_t r = 0; r < hw_h; r++) {
            if (test_ptr[r] != 0) {
                readable = true;
                break;
            }
        }

        if (readable) {
            uint8_t *tmp = (uint8_t *)kmalloc(hw_h);
            if (tmp) {
                for (uint32_t c = 0; c < 256u; c++) {
                    volatile uint8_t *src = (volatile uint8_t *)(ipo_vaddr_t)(0xA0000u + (c * 32u));
                    for (size_t r = 0; r < hw_h; r++) {
                        tmp[r] = src[r];
                    }
                    (void)vga_slot_set_bitmap(c, gw, gh, tmp, hw_h);
                }
                kfree(tmp);
            }
        }

        vga_plane2_font_exit(flags);
    }

    vga_font_cache_initialized = true;
}

const uint8_t* vga_font_get_cached_glyph_ex(uint32_t char_code, size_t *out_w, size_t *out_h, size_t *out_len) {
    bool ok = false;
    ipo_reg_t fl = spin_lock_irqsave(&s_font_lock);
    if (!vga_font_cache_initialized) {
        spin_unlock_irqrestore(&s_font_lock, fl);
        vga_init_font_cache();
        fl = spin_lock_irqsave(&s_font_lock);
    }
    if (vga_font_slots && (size_t)char_code < vga_font_slots_cap && vga_font_slots[char_code].bitmap) {
        if (out_w) *out_w = vga_font_slots[char_code].width;
        if (out_h) *out_h = vga_font_slots[char_code].height;
        if (out_len) *out_len = vga_font_slots[char_code].bitmap_len;
        const uint8_t *ret = vga_font_slots[char_code].bitmap;
        spin_unlock_irqrestore(&s_font_lock, fl);
        return ret;
    }
    spin_unlock_irqrestore(&s_font_lock, fl);
    (void)ok;
    if (out_w) *out_w = vga_font_get_glyph_width();
    if (out_h) *out_h = vga_font_get_glyph_height();
    if (out_len) *out_len = 16u;
    return (char_code < 256u) ? vga_default_font_get_glyph((uint8_t)char_code) : NULL;
}

const uint8_t* vga_font_get_cached_glyph(uint8_t char_code) {
    return vga_font_get_cached_glyph_ex((uint32_t)char_code, NULL, NULL, NULL);
}

void vga_load_font_sized(uint32_t start_code, uint32_t count, size_t glyph_w, size_t glyph_h, const uint8_t *glyphs) {
    if (glyphs == NULL || count == 0u) return;
    if (glyph_w == 0u) glyph_w = vga_font_get_glyph_width();
    if (glyph_h == 0u) glyph_h = vga_font_get_glyph_height();
    size_t row_bytes = (glyph_w + 7u) / 8u;
    if (row_bytes == 0u) row_bytes = 1u;
    size_t glyph_bytes = 0u;
    if (!ipo_size_mul_ok(row_bytes, glyph_h, &glyph_bytes) || glyph_bytes == 0u) return;

    if (!vga_font_cache_initialized) {
        vga_init_font_cache();
    }

    if (count > (size_t)SIZE_MAX - (size_t)start_code) return;
    size_t end_slot = (size_t)start_code + (size_t)count;
    if (vga_ensure_font_slots(end_slot)) {
        for (uint32_t c = 0; c < count; c++) {
            uint32_t code = start_code + c;
            if (code != VGA_CURSOR_GLYPH_SLOT) {
                (void)vga_slot_set_bitmap(code, glyph_w, glyph_h,
                                          glyphs + ((size_t)c * glyph_bytes),
                                          glyph_bytes);
                vga_invalidate_cursor_glyph_cache();
            }
        }
    }

    if (vga_is_graphics_mode() || start_code >= 256u) return;

    uint32_t hw_count = count;
    if (hw_count > 256u - start_code) {
        hw_count = 256u - start_code;
    }
    size_t hw_rows = (glyph_h <= 32u) ? glyph_h : 32u;

    ipo_reg_t flags = vga_plane2_font_enter();

    for (uint32_t c = 0; c < hw_count; c++) {
        uint8_t char_code = (uint8_t)(start_code + c);
        volatile uint8_t *dest = (volatile uint8_t *)(ipo_vaddr_t)(0xA0000u + ((uint32_t)char_code * 32u));
        const uint8_t *src = glyphs + ((size_t)c * glyph_bytes);
        for (size_t row = 0; row < hw_rows; row++) {
            dest[row] = src[row * row_bytes];
        }
    }

    vga_plane2_font_exit(flags);
}

void vga_load_font(uint8_t start_code, uint32_t count, const uint8_t *glyphs) {
    vga_load_font_sized((uint32_t)start_code, count,
                        vga_font_get_glyph_width(), vga_font_get_glyph_height(),
                        glyphs);
}

typedef struct {
    uint32_t codepoint;
    uint8_t  *bitmap;
    size_t   bitmap_len;
    size_t   bitmap_cap;
} font_record_t;

static void font_record_init(font_record_t *rec) {
    if (rec) memset(rec, 0, sizeof(*rec));
}

static bool font_record_set_bitmap(font_record_t *rec, const uint8_t *data, size_t len) {
    if (!rec) return false;
    if (len > rec->bitmap_cap || !rec->bitmap) {
        size_t new_cap = (rec->bitmap_cap == 0) ? 16 : rec->bitmap_cap;
        while (new_cap < len) {
            if (new_cap > SIZE_MAX / 2) return false;
            new_cap *= 2;
        }
        uint8_t *new_buf = (uint8_t *)krealloc(rec->bitmap, new_cap);
        if (!new_buf) return false;
        rec->bitmap = new_buf;
        rec->bitmap_cap = new_cap;
    }
    if (data && len > 0) memcpy(rec->bitmap, data, len);
    rec->bitmap_len = len;
    return true;
}

static void font_record_free(font_record_t *rec) {
    if (rec) {
        if (rec->bitmap) {
            kfree(rec->bitmap);
            rec->bitmap = NULL;
        }
        rec->bitmap_len = 0;
        rec->bitmap_cap = 0;
    }
}

static font_record_t *font_db = NULL;
static size_t font_db_count = 0;
static size_t font_db_capacity = 0;

static void vga_font_db_clear(void) {
    if (font_db) {
        for (size_t i = 0; i < font_db_count; i++) {
            font_record_free(&font_db[i]);
        }
        kfree(font_db);
        font_db = NULL;
    }
    font_db_count = 0;
    font_db_capacity = 0;
}

static bool vga_font_db_add(uint32_t codepoint, const uint8_t *bitmap, size_t len) {
    if (font_db_count >= font_db_capacity) {
        size_t new_cap = (font_db_capacity == 0u) ? 32u : font_db_capacity;
        if (new_cap > SIZE_MAX / 2u) {
            if (font_db_count >= SIZE_MAX) return false;
            new_cap = font_db_count + 1u;
        } else {
            new_cap *= 2u;
        }
        size_t alloc_bytes = 0u;
        if (!ipo_size_mul_ok(new_cap, sizeof(font_record_t), &alloc_bytes)) return false;
        font_record_t *new_db = (font_record_t *)krealloc(font_db, alloc_bytes);
        if (!new_db) return false;
        font_db = new_db;
        font_db_capacity = new_cap;
    }
    font_record_t *rec = &font_db[font_db_count];
    font_record_init(rec);
    rec->codepoint = codepoint;
    if (!font_record_set_bitmap(rec, bitmap, len)) {
        return false;
    }
    font_db_count++;
    return true;
}

static char *current_font_name = NULL;
static size_t current_font_name_cap = 0;

static char *current_font_path = NULL;
static size_t current_font_path_cap = 0;

static bool vga_font_set_str(char **dst, size_t *cap, const char *val) {
    if (!val) val = "";
    size_t len = strlen(val);
    if (len == SIZE_MAX) return false;
    if (len + 1 > *cap || !*dst) {
        size_t new_cap = (*cap == 0) ? 16 : *cap;
        while (new_cap < len + 1) {
            if (new_cap > SIZE_MAX / 2) return false;
            new_cap *= 2;
        }
        char *new_buf = (char *)krealloc(*dst, new_cap);
        if (!new_buf) return false;
        *dst = new_buf;
        *cap = new_cap;
    }
    memcpy(*dst, val, len + 1);
    return true;
}

static bool font_app_mode = false;

void vga_font_set_app_mode(bool is_app) {
    font_app_mode = is_app;
}

static int vga_font_file_open(const char *path) {
    if (font_app_mode) return ipo_open(path);
    ipo_fs_lock();
    int r = fs_mounted ? ipo_fs_open(path) : -1;
    ipo_fs_unlock();
    return r;
}

static bool vga_font_file_stat(const char *path, struct ipo_inode *st) {
    if (font_app_mode) return ipo_stat(path, st) >= 0;
    ipo_fs_lock();
    bool r = ipo_fs_stat(path, st);
    ipo_fs_unlock();
    return r;
}

static bool vga_font_file_read_exact64(int fd, void *buf, size_t size, uint64_t offset) {
    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0u;
    while (done < size) {
        size_t rem = size - done;
        uint32_t chunk = (rem > 0x40000000u) ? 0x40000000u : (uint32_t)rem;
        uint64_t cur_off = offset + (uint64_t)done;
        int r = -1;
        if (font_app_mode) {
            if (cur_off > 0xFFFFFFFFULL) return false;
            r = ipo_read(fd, dst + done, chunk, (uint32_t)cur_off);
        } else {
            ipo_fs_lock();
            r = ipo_fs_read64(fd, dst + done, chunk, cur_off);
            ipo_fs_unlock();
        }
        if (r <= 0) return false;
        done += (size_t)r;
    }
    return true;
}

static void vga_font_file_close(int fd) {
    if (font_app_mode) {
        ipo_close(fd);
    } else {
        ipo_fs_lock();
        ipo_fs_close(fd);
        ipo_fs_unlock();
    }
}

int vga_font_load_database(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return -1;
    }

    int fd = vga_font_file_open(path);
    if (fd < 0) return -1;

    struct ipo_inode st;
    if (!vga_font_file_stat(path, &st) || st.size < 8u) {
        vga_font_file_close(fd);
        return -2;
    }

    uint32_t magic = 0;
    if (!vga_font_file_read_exact64(fd, &magic, 4u, 0ULL)) {
        vga_font_file_close(fd);
        return -3;
    }

    uint64_t count64 = 0ULL;
    uint64_t header_len = 8ULL;
    size_t rec_bmp_len = 16u;

    if (memcmp(&magic, "IFNT", 4) == 0) {
        uint32_t count32 = 0u;
        if (!vga_font_file_read_exact64(fd, &count32, 4u, 4ULL) || count32 == 0u) {
            vga_font_file_close(fd);
            return -4;
        }
        count64 = (uint64_t)count32;
        uint64_t payload64 = st.size - 8ULL;
        /* Support arbitrary-sized glyph bitmaps in IFNT when evenly divisible */
        if (count32 > 0u && payload64 >= (uint64_t)count32 * 5ULL) {
            uint64_t per_rec = 0ULL;
            if ((payload64 % (uint64_t)count32) == 0ULL) {
                uint64_t q = payload64 / (uint64_t)count32;
                if (q > 4ULL) per_rec = q;
            }
            if (per_rec > 4ULL && (per_rec - 4ULL) <= (uint64_t)SIZE_MAX) {
                rec_bmp_len = (size_t)(per_rec - 4ULL);
            }
        }
    } else if (memcmp(&magic, "IFNS", 4) == 0) {
        /* Extended 64-bit sized font container: ["IFNS"][w64][h64][count64][records...] */
        if (st.size < 28ULL) {
            vga_font_file_close(fd);
            return -4;
        }
        uint64_t gw64 = 0ULL, gh64 = 0ULL;
        if (!vga_font_file_read_exact64(fd, &gw64, 8u, 4ULL) ||
            !vga_font_file_read_exact64(fd, &gh64, 8u, 12ULL) ||
            !vga_font_file_read_exact64(fd, &count64, 8u, 20ULL) ||
            gw64 == 0ULL || gh64 == 0ULL || count64 == 0ULL ||
            gw64 > (uint64_t)SIZE_MAX || gh64 > (uint64_t)SIZE_MAX) {
            vga_font_file_close(fd);
            return -4;
        }
        size_t rb = ((size_t)gw64 + 7u) / 8u;
        if ((size_t)gw64 > SIZE_MAX - 7u || !ipo_size_mul_ok(rb, (size_t)gh64, &rec_bmp_len) || rec_bmp_len == 0u) {
            vga_font_file_close(fd);
            return -4;
        }
        header_len = 28ULL;
    } else {
        vga_font_file_close(fd);
        return -4;
    }

    size_t rec_stride = 0u;
    if (rec_bmp_len > SIZE_MAX - 4u) {
        vga_font_file_close(fd);
        return -4;
    }
    rec_stride = 4u + rec_bmp_len;

    uint64_t payload_len64 = (st.size > header_len) ? (st.size - header_len) : 0ULL;
    uint8_t *raw_buf = NULL;
    if (payload_len64 > 0ULL && payload_len64 <= (uint64_t)SIZE_MAX) {
        raw_buf = (uint8_t *)kmalloc((size_t)payload_len64);
    }

    if (raw_buf != NULL) {
        bool ok = vga_font_file_read_exact64(fd, raw_buf, (size_t)payload_len64, header_len);
        vga_font_file_close(fd);
        if (!ok) {
            kfree(raw_buf);
            return -6;
        }
        vga_font_db_clear();
        size_t num_rec = ((size_t)payload_len64) / rec_stride;
        if ((uint64_t)num_rec > count64) num_rec = (size_t)count64;
        for (size_t i = 0u; i < num_rec; i++) {
            uint32_t cp = 0u;
            const uint8_t *entry = raw_buf + i * rec_stride;
            memcpy(&cp, entry, sizeof(cp));
            if (!vga_font_db_add(cp, entry + 4u, rec_bmp_len)) {
                break;
            }
        }
        kfree(raw_buf);
    } else {
        /* Stream record-by-record using 64-bit file offsets so font files of ANY size load */
        vga_font_db_clear();
        uint8_t *rec = (uint8_t *)kmalloc(rec_stride);
        if (rec) {
            uint64_t cur_off = header_len;
            for (uint64_t i = 0ULL; i < count64; i++) {
                if (cur_off + (uint64_t)rec_stride > st.size) break;
                if (!vga_font_file_read_exact64(fd, rec, rec_stride, cur_off)) break;
                uint32_t cp = 0u;
                memcpy(&cp, rec, sizeof(cp));
                if (!vga_font_db_add(cp, rec + 4u, rec_bmp_len)) {
                    break;
                }
                cur_off += (uint64_t)rec_stride;
            }
            kfree(rec);
        }
        vga_font_file_close(fd);
    }

    if (font_db_count == 0u) {
        return -6;
    }

    if (font_app_mode) {
        /* Ring-3 callers cannot write VGA Plane 2 directly; skip hardware upload. */
        vga_font_set_str(&current_font_path, &current_font_path_cap, path);
        return 0;
    }

    vga_font_set_str(&current_font_path, &current_font_path_cap, path);

    const char *base = strrchr(path, '/');
    const char *name_start = base ? base + 1 : path;
    char *temp_name = (char *)kmalloc(strlen(name_start) + 1u);
    if (temp_name) {
        strcpy(temp_name, name_start);
        char *dot = strrchr(temp_name, '.');
        if (dot) *dot = '\0';
        vga_font_set_str(&current_font_name, &current_font_name_cap, temp_name);
        kfree(temp_name);
    } else {
        vga_font_set_str(&current_font_name, &current_font_name_cap, name_start);
    }

    size_t slot_bytes = vga_font_get_glyph_bytes();
    size_t table_bytes = 0u;
    uint8_t *all_glyphs = ipo_size_mul_ok(256u, slot_bytes, &table_bytes)
        ? (uint8_t *)kmalloc(table_bytes) : NULL;
    bool *has_glyph = (bool *)kmalloc(256u * sizeof(bool));
    if (all_glyphs && has_glyph) {
        memset(all_glyphs, 0, table_bytes);
        memset(has_glyph, 0, 256u * sizeof(bool));
        for (size_t i = 0u; i < font_db_count; i++) {
            if (font_db[i].codepoint < 256u && font_db[i].bitmap) {
                uint8_t cp = (uint8_t)font_db[i].codepoint;
                size_t cpy_len = (font_db[i].bitmap_len < slot_bytes) ? font_db[i].bitmap_len : slot_bytes;
                memcpy(&all_glyphs[(size_t)cp * slot_bytes], font_db[i].bitmap, cpy_len);
                has_glyph[cp] = true;
            }
        }
        for (int i = 0; i < 256; i++) {
            if (!has_glyph[i]) {
                const uint8_t *def_glyph = vga_default_font_get_glyph((uint8_t)i);
                if (def_glyph) {
                    size_t cpy_len = (16u < slot_bytes) ? 16u : slot_bytes;
                    memcpy(&all_glyphs[(size_t)i * slot_bytes], def_glyph, cpy_len);
                }
            }
        }
        vga_load_font(0, 256u, all_glyphs);
    }
    if (all_glyphs) kfree(all_glyphs);
    if (has_glyph) kfree(has_glyph);

    vga_font_reset_registry();
    return 0;
}

const char* vga_font_get_current_name(void) {
    return (current_font_name && current_font_name[0] != '\0') ? current_font_name : "";
}

const char* vga_font_get_current_path(void) {
    return (current_font_path && current_font_path[0] != '\0') ? current_font_path : "";
}

uint32_t vga_font_get_glyph_count(void) {
    if (font_app_mode) {
        uint32_t count = 0;
        ipo_font_get_info(NULL, 0, &count);
        return count;
    }
    return (font_db_count > UINT32_MAX) ? UINT32_MAX : (uint32_t)font_db_count;
}

int vga_font_get_info(char *name_buf, size_t name_size, uint32_t *out_count) {
    if (name_buf && name_size > 0) {
        const char *name = vga_font_get_current_name();
        strncpy(name_buf, name, name_size - 1);
        name_buf[name_size - 1] = '\0';
    }
    if (out_count) {
        *out_count = (font_db_count > UINT32_MAX) ? UINT32_MAX : (uint32_t)font_db_count;
    }
    return 0;
}

static const uint8_t* vga_font_lookup_in_db(uint32_t codepoint) {
    if (font_db == NULL || font_db_count == 0u) return NULL;
    size_t left = 0u;
    size_t right = font_db_count;
    while (left < right) {
        size_t mid = left + (right - left) / 2u;
        if (font_db[mid].codepoint == codepoint) {
            return font_db[mid].bitmap;
        }
        if (font_db[mid].codepoint < codepoint) {
            left = mid + 1u;
        } else {
            right = mid;
        }
    }
    /* Fallback linear scan if font file records were unsorted */
    for (size_t i = 0u; i < font_db_count; i++) {
        if (font_db[i].codepoint == codepoint) return font_db[i].bitmap;
    }
    return NULL;
}

typedef struct custom_glyph_node {
    uint32_t codepoint;
    uint8_t  *bitmap;
    size_t   bitmap_len;
    size_t   bitmap_cap;
    size_t   width;
    size_t   height;
    struct custom_glyph_node *next;
} custom_glyph_node_t;

static custom_glyph_node_t *custom_glyph_head = NULL;

typedef struct {
    uint8_t  slot_id;
    uint32_t codepoint;
    uint64_t last_used;
    bool     in_use;
} vga_dynamic_slot_t;

static vga_dynamic_slot_t *slot_pool = NULL;
static size_t slot_pool_count = 0;
static size_t slot_pool_capacity = 0;
static uint64_t slot_access_tick = 0ULL;

static int vga_dynamic_slot_register(uint8_t slot_id) {
    for (size_t i = 0; i < slot_pool_count; i++) {
        if (slot_pool[i].slot_id == slot_id) {
            return 0;
        }
    }

    if (slot_pool_count >= slot_pool_capacity) {
        if (slot_pool_capacity > SIZE_MAX / 2u) return -1;
        size_t new_cap = (slot_pool_capacity == 0) ? 32u : (slot_pool_capacity * 2u);
        if (new_cap > SIZE_MAX / sizeof(vga_dynamic_slot_t)) return -1;
        vga_dynamic_slot_t *new_pool = (vga_dynamic_slot_t *)krealloc(
            slot_pool, new_cap * sizeof(vga_dynamic_slot_t));
        if (new_pool == NULL) {
            return -1;
        }
        slot_pool = new_pool;
        slot_pool_capacity = new_cap;
    }

    slot_pool[slot_pool_count].slot_id = slot_id;
    slot_pool[slot_pool_count].codepoint = 0;
    slot_pool[slot_pool_count].last_used = 0;
    slot_pool[slot_pool_count].in_use = false;
    slot_pool_count++;
    return 0;
}

static void vga_dynamic_slot_register_range(uint8_t start, uint8_t end) {
    for (uint32_t s = start; s <= end; s++) {
        if (vga_dynamic_slot_register((uint8_t)s) < 0) break;
    }
}

static void init_dynamic_slots_if_needed(void) {
    if (slot_pool_count > 0) return;
    vga_dynamic_slot_register_range(0x80, 0xFF);
    vga_dynamic_slot_register_range(0x01, 0x1E);
}

static const uint8_t* vga_font_lookup_builtin(uint32_t codepoint) {
    /* Built-in fallback 8x16 glyphs used before disk mount or when DB lacks punctuation. */
    static const uint8_t * const em_dash =
        (const uint8_t *)"\x00\x00\x00\x00\x00\x00\x00\x00\x00\xFF\x00\x00\x00\x00\x00\x00";
    static const uint8_t * const en_dash =
        (const uint8_t *)"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x7E\x00\x00\x00\x00\x00\x00";
    static const uint8_t * const horiz_bar =
        (const uint8_t *)"\x00\x00\x00\x00\x00\x00\x00\xFF\x00\x00\x00\x00\x00\x00\x00\x00";
    static const uint8_t * const ellipsis =
        (const uint8_t *)"\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x49\x49\x00\x00";
    static const uint8_t * const quote_left =
        (const uint8_t *)"\x00\x00\x22\x44\x44\x66\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00";
    static const uint8_t * const quote_right =
        (const uint8_t *)"\x00\x00\x66\x22\x22\x44\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00";
    static const uint8_t * const guillemet_l =
        (const uint8_t *)"\x00\x00\x00\x00\x00\x12\x12\x24\x24\x48\x24\x24\x12\x12\x00\x00";
    static const uint8_t * const guillemet_r =
        (const uint8_t *)"\x00\x00\x00\x00\x00\x48\x48\x24\x24\x12\x24\x24\x48\x48\x00\x00";
    static const uint8_t * const bullet =
        (const uint8_t *)"\x00\x00\x00\x00\x00\x00\x38\x7C\x7C\x7C\x38\x00\x00\x00\x00\x00";

    switch (codepoint) {
        case 0x2014:
            return em_dash;
        case 0x2013:
        case 0x2010:
        case 0x2011:
        case 0x2012:
        case 0x2212:
            return en_dash;
        case 0x2015:
            return horiz_bar;
        case 0x2026:
            return ellipsis;
        case 0x201C:
            return quote_left;
        case 0x201D:
        case 0x201E:
            return quote_right;
        case 0x00AB:
            return guillemet_l;
        case 0x00BB:
            return guillemet_r;
        case 0x2022:
            return bullet;
        default:
            return NULL;
    }
}

static const uint8_t* lookup_custom_glyph(uint32_t codepoint, size_t *out_w, size_t *out_h) {
    custom_glyph_node_t *cur = custom_glyph_head;
    while (cur != NULL) {
        if (cur->codepoint == codepoint) {
            if (out_w) *out_w = cur->width;
            if (out_h) *out_h = cur->height;
            return cur->bitmap;
        }
        cur = cur->next;
    }
    return NULL;
}

static void save_custom_glyph_sized(uint32_t codepoint, size_t gw, size_t gh, const uint8_t *bitmap) {
    if (bitmap == NULL) return;
    if (gw == 0u) gw = vga_font_get_glyph_width();
    if (gh == 0u) gh = vga_font_get_glyph_height();
    size_t row_bytes = (gw + 7u) / 8u;
    if (row_bytes == 0u) row_bytes = 1u;
    size_t bmp_len = 0u;
    if (!ipo_size_mul_ok(row_bytes, gh, &bmp_len) || bmp_len == 0u) return;

    custom_glyph_node_t *cur = custom_glyph_head;
    while (cur != NULL) {
        if (cur->codepoint == codepoint) {
            if (bmp_len > cur->bitmap_cap || !cur->bitmap) {
                size_t new_cap = (cur->bitmap_cap == 0u) ? bmp_len : cur->bitmap_cap;
                while (new_cap < bmp_len) {
                    if (new_cap > SIZE_MAX / 2u) {
                        new_cap = bmp_len;
                        break;
                    }
                    new_cap *= 2u;
                }
                uint8_t *new_b = (uint8_t *)krealloc(cur->bitmap, new_cap);
                if (!new_b) return;
                cur->bitmap = new_b;
                cur->bitmap_cap = new_cap;
            }
            memcpy(cur->bitmap, bitmap, bmp_len);
            cur->bitmap_len = bmp_len;
            cur->width = gw;
            cur->height = gh;
            return;
        }
        cur = cur->next;
    }
    custom_glyph_node_t *node = (custom_glyph_node_t *)kmalloc(sizeof(custom_glyph_node_t));
    if (!node) return;
    uint8_t *bmp_copy = (uint8_t *)kmalloc(bmp_len);
    if (!bmp_copy) {
        kfree(node);
        return;
    }
    memcpy(bmp_copy, bitmap, bmp_len);
    node->codepoint = codepoint;
    node->bitmap = bmp_copy;
    node->bitmap_len = bmp_len;
    node->bitmap_cap = bmp_len;
    node->width = gw;
    node->height = gh;
    node->next = custom_glyph_head;
    custom_glyph_head = node;
}

static const uint8_t *vga_font_resolve_bitmap(uint32_t codepoint, const uint8_t *explicit_bmp,
                                              size_t *inout_w, size_t *inout_h) {
    if (explicit_bmp != NULL) return explicit_bmp;
    size_t cw = 0u, ch = 0u;
    const uint8_t *bmp = lookup_custom_glyph(codepoint, &cw, &ch);
    if (bmp != NULL) {
        if (inout_w && *inout_w == 0u) *inout_w = cw;
        if (inout_h && *inout_h == 0u) *inout_h = ch;
        return bmp;
    }
    bmp = vga_font_lookup_in_db(codepoint);
    if (bmp != NULL) return bmp;
    bmp = vga_font_lookup_builtin(codepoint);
    if (bmp != NULL) {
        if (inout_w) *inout_w = 8u;
        if (inout_h) *inout_h = 16u;
    }
    return bmp;
}

void vga_font_clear_registry(void) {
    for (size_t i = 0; i < slot_pool_count; i++) {
        slot_pool[i].in_use = false;
        slot_pool[i].codepoint = 0;
        slot_pool[i].last_used = 0;
    }
}

void vga_font_reset_registry(void) {
    vga_font_clear_registry();
    custom_glyph_node_t *cur = custom_glyph_head;
    while (cur != NULL) {
        custom_glyph_node_t *next = cur->next;
        if (cur->bitmap) {
            kfree(cur->bitmap);
            cur->bitmap = NULL;
        }
        kfree(cur);
        cur = next;
    }
    custom_glyph_head = NULL;
}

int vga_font_register_glyph_sized(uint32_t codepoint, size_t glyph_w, size_t glyph_h, const uint8_t *bitmap) {
    init_dynamic_slots_if_needed();

    if (bitmap != NULL) {
        save_custom_glyph_sized(codepoint, glyph_w, glyph_h, bitmap);
    }

    if (slot_pool == NULL || slot_pool_count == 0) {
        return -1;
    }

    for (size_t i = 0; i < slot_pool_count; i++) {
        if (slot_pool[i].in_use && slot_pool[i].codepoint == codepoint) {
            slot_pool[i].last_used = ++slot_access_tick;
            if (bitmap != NULL) {
                vga_load_font_sized(slot_pool[i].slot_id, 1u, glyph_w, glyph_h, bitmap);
            }
            return (int)slot_pool[i].slot_id;
        }
    }

    size_t rw = glyph_w;
    size_t rh = glyph_h;
    const uint8_t *glyph_bmp = vga_font_resolve_bitmap(codepoint, bitmap, &rw, &rh);
    if (glyph_bmp == NULL) {
        return -1;
    }

    size_t best_slot = 0;
    uint64_t min_tick = UINT64_MAX;

    for (size_t i = 0; i < slot_pool_count; i++) {
        if (!slot_pool[i].in_use) {
            best_slot = i;
            break;
        }
        if (slot_pool[i].last_used < min_tick) {
            min_tick = slot_pool[i].last_used;
            best_slot = i;
        }
    }

    uint8_t slot_id = slot_pool[best_slot].slot_id;
    vga_load_font_sized(slot_id, 1u, rw, rh, glyph_bmp);

    slot_pool[best_slot].codepoint = codepoint;
    slot_pool[best_slot].in_use = true;
    slot_pool[best_slot].last_used = ++slot_access_tick;

    return (int)slot_id;
}

int vga_font_register_glyph(uint32_t codepoint, const uint8_t *bitmap) {
    return vga_font_register_glyph_sized(codepoint,
                                         vga_font_get_glyph_width(),
                                         vga_font_get_glyph_height(),
                                         bitmap);
}

void vga_font_apply_glyphs(const dynamic_glyph_def_t *glyphs, uint32_t count) {
    if (glyphs == NULL || count == 0) return;
    for (uint32_t i = 0; i < count; i++) {
        vga_font_register_glyph_sized(glyphs[i].codepoint,
                                      (size_t)glyphs[i].width,
                                      (size_t)glyphs[i].height,
                                      glyphs[i].bitmap);
    }
}

void vga_font_reapply_active(void) {
    init_dynamic_slots_if_needed();
    if (slot_pool == NULL || slot_pool_count == 0) return;

    for (size_t i = 0; i < slot_pool_count; i++) {
        if (!slot_pool[i].in_use) continue;
        size_t rw = 0u, rh = 0u;
        const uint8_t *glyph_bmp = vga_font_resolve_bitmap(slot_pool[i].codepoint, NULL, &rw, &rh);
        if (glyph_bmp != NULL) {
            vga_load_font_sized(slot_pool[i].slot_id, 1u, rw, rh, glyph_bmp);
        }
    }
}

int vga_font_load(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return -1;
    }
    return vga_font_load_database(path);
}

int vga_load_cyrillic_font(const char *path) {
    return vga_font_load(path);
}

static uint8_t vga_font_ascii_fallback(uint32_t cp32) {
    switch (cp32) {
        case 0x2014:
        case 0x2013:
        case 0x2015:
        case 0x2212:
        case 0x2010:
        case 0x2011:
        case 0x2012:
            return '-';
        case 0x2026:
            return '.';
        case 0x00AB:
        case 0x00BB:
        case 0x201C:
        case 0x201D:
        case 0x201E:
            return '"';
        case 0x2022:
            return '*';
        default:
            return '?';
    }
}

uint8_t utf_codepoint_to_vga_glyph(uint64_t codepoint) {
    if (codepoint < 0x80ULL) {
        return (uint8_t)codepoint;
    }
    if (codepoint > 0xFFFFFFFFULL) {
        return '?';
    }

    uint32_t cp32 = (uint32_t)codepoint;
    int slot = font_app_mode ? ipo_vga_glyph(cp32) : vga_font_register_glyph(cp32, NULL);
    if (slot >= 0) {
        return (uint8_t)slot;
    }
    return vga_font_ascii_fallback(cp32);
}

uint8_t utf8_to_vga_glyph(const char *str, size_t str_len, size_t *out_bytes) {
    if (str == NULL || str_len == 0) {
        if (out_bytes) *out_bytes = 0;
        return ' ';
    }
    unsigned char b1 = (unsigned char)str[0];
    uint32_t def_enc = utf_get_default_encoding();
    bool fast_ascii = false;
    if (b1 < 0x80u && b1 != 0x00u &&
        (b1 >= 0x20u || b1 == '\n' || b1 == '\r' || b1 == '\t' || b1 == '\b' || b1 == 0x1Bu)) {
        if (def_enc == UTF_ENC_UTF8 || def_enc == UTF_ENC_UTF_VAR) {
            fast_ascii = true;
        } else if (def_enc == UTF_ENC_AUTO) {
            if (str_len == 1u) {
                fast_ascii = true;
            } else {
                unsigned char b2 = (unsigned char)str[1];
                bool wide32_le = (str_len >= 4u &&
                                  (unsigned char)str[2] == 0x00u &&
                                  (unsigned char)str[3] == 0x00u);
                if (!wide32_le && (b2 >= 0x20u || b2 == '\n' || b2 == '\r' || b2 == '\t' || b2 == '\b' || b2 == 0x1Bu)) {
                    fast_ascii = true;
                }
            }
        }
    }
    if (fast_ascii) {
        if (out_bytes) *out_bytes = 1;
        return b1;
    }

    uint64_t codepoint = 0;
    size_t consumed = 0;
    utf_decode_status_t st = utf_decode_next(def_enc, (const uint8_t *)str, str_len,
                                             &codepoint, &consumed);
    if (st != UTF_DECODE_OK) {
        if (consumed == 0) consumed = 1;
        codepoint = (uint64_t)b1;
    }
    if (out_bytes) *out_bytes = consumed;
    if (codepoint == UTF_BOM_CHAR) {
        return ' ';
    }
    return utf_codepoint_to_vga_glyph(codepoint);
}
