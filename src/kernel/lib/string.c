#include <string.h>
#include <stdio.h>
#include <memory/kmalloc.h>

char* strcpy(char *dest, const char *src) {
    char *d = dest;
    while (*src) {
        *d++ = *src++;
    }
    *d = '\0';
    return dest;
}

char* strncpy(char *dest, const char *src, size_t n) {
    size_t i = 0;
    while (i < n && src[i]) {
        dest[i] = src[i];
        i++;
    }
    while (i < n) dest[i++] = '\0';
    return dest;
}

int strcmp(const char *a, const char *b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return (int)((unsigned char)*a) - (int)((unsigned char)*b);
}

int strncmp(const char *a, const char *b, size_t n) {
    size_t i = 0;
    while (i < n && *a && *b && *a == *b) { a++; b++; i++; }
    if (i == n) return 0;
    return (int)((unsigned char)*a) - (int)((unsigned char)*b);
}

char *strchr(const char *s, int c) {
    char cc = (char)c;
    while (*s) {
        if (*s == cc) return (char *)s;
        s++;
    }
    if (cc == '\0') return (char *)s;
    return NULL;
}

char *strrchr(const char *s, int c) {
    char cc = (char)c;
    const char *last = NULL;
    while (*s) {
        if (*s == cc) last = s;
        s++;
    }
    if (cc == '\0') return (char *)s;
    return (char *)last;
}

char *strstr(const char *haystack, const char *needle) {
    if (!haystack || !needle) {
        return NULL;
    }

    size_t needle_len = strlen(needle);
    if (needle_len == 0) {
        return (char *)haystack;
    }

    for (const char *p = haystack; *p; p++) {
        if (strncmp(p, needle, needle_len) == 0) {
            return (char *)p;
        }
    }

    return NULL;
}

void* memset(void *s, int c, size_t n) {
    uint8_t *p = (uint8_t *)s;
    uint8_t v = (uint8_t)c;
    if (n >= 64u) {
        while (n > 0u && ((uintptr_t)p & 3u) != 0u) {
            *p++ = v;
            n--;
        }
        uint32_t v32 = (uint32_t)v * 0x01010101u;
        size_t dwords = n >> 2;
        __asm__ volatile("cld\n\trep stosl"
                         : "+D"(p), "+c"(dwords)
                         : "a"(v32)
                         : "memory");
        n &= 3u;
        while (n-- > 0u) *p++ = v;
        return s;
    }
    while (n > 0u && ((uintptr_t)p & 3u) != 0u) {
        *p++ = v;
        n--;
    }
    if (n >= 4u) {
        uint32_t v32 = (uint32_t)v * 0x01010101u;
        uint32_t *p32 = (uint32_t *)p;
        size_t words = n >> 2;
        while (words-- > 0u) *p32++ = v32;
        p = (uint8_t *)p32;
        n &= 3u;
    }
    while (n-- > 0u) *p++ = v;
    return s;
}

void* memcpy(void *dest, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dest;
    const uint8_t *s = (const uint8_t *)src;
    if (n >= 64u) {
        while (n > 0u && ((uintptr_t)d & 3u) != 0u) {
            *d++ = *s++;
            n--;
        }
        size_t dwords = n >> 2;
        __asm__ volatile("cld\n\trep movsl"
                         : "+D"(d), "+S"(s), "+c"(dwords)
                         :
                         : "memory");
        n &= 3u;
        while (n-- > 0u) *d++ = *s++;
        return dest;
    }
    while (n > 0u && ((uintptr_t)d & 3u) != 0u) {
        *d++ = *s++;
        n--;
    }
    if (n >= 4u) {
        uint32_t *d32 = (uint32_t *)d;
        const uint32_t *s32 = (const uint32_t *)s;
        size_t words = n >> 2;
        while (words-- > 0u) *d32++ = *s32++;
        d = (uint8_t *)d32;
        s = (const uint8_t *)s32;
        n &= 3u;
    }
    while (n-- > 0u) *d++ = *s++;
    return dest;
}

void* memmove(void *dest, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dest;
    const unsigned char *s = (const unsigned char *)src;
    if (d == s || n == 0u) return dest;

    if (d < s || (uintptr_t)(d - s) >= n) {
        return memcpy(dest, src, n);
    }

    /* Overlapping backward copy using 32-bit chunks for aligned regions */
    d += n;
    s += n;
    while (n > 0u && ((uintptr_t)d & 3u) != 0u) {
        *--d = *--s;
        n--;
    }
    if (n >= 4u) {
        size_t words = n >> 2;
        uint32_t *d32 = (uint32_t *)d;
        const uint32_t *s32 = (const uint32_t *)s;
        while (words-- > 0u) {
            *--d32 = *--s32;
        }
        d = (unsigned char *)d32;
        s = (const unsigned char *)s32;
        n &= 3u;
    }
    while (n-- > 0u) {
        *--d = *--s;
    }
    return dest;
}

size_t strlen(const char *s) {
    size_t len = 0;
    while (s[len]) {
        len++;
    }
    return len;
}

int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *pa = (const unsigned char *)a;
    const unsigned char *pb = (const unsigned char *)b;
    for (size_t i = 0; i < n; i++) {
        if (pa[i] != pb[i]) return (int)pa[i] - (int)pb[i];
    }
    return 0;
}

__attribute__((weak)) int atoi(const char *str) {
    if (!str) return 0;
    while (*str == ' ' || *str == '\t') str++;
    int sign = 1;
    if (*str == '-') {
        sign = -1;
        str++;
    } else if (*str == '+') {
        str++;
    }
    int res = 0;
    while (*str >= '0' && *str <= '9') {
        res = res * 10 + (*str - '0');
        str++;
    }
    return res * sign;
}

void print_padded(const char *s, int width) {
    int len = 0;
    if (s) {
        while (s[len]) {
            putchar(s[len]);
            len++;
        }
    }
    if (len >= width) {
        putchar(' ');
        return;
    }
    while (len < width) {
        putchar(' ');
        len++;
    }
}

static void fmt_emit_char(char *buf, size_t buf_size, size_t *pos, char ch) {
    if (buf && buf_size > 0u && *pos + 1u < buf_size) {
        buf[*pos] = ch;
    }
    (*pos)++;
}

static void fmt_emit_str(char *buf, size_t buf_size, size_t *pos, const char *s) {
    if (!s) return;
    while (*s) {
        fmt_emit_char(buf, buf_size, pos, *s++);
    }
}

static void fmt_emit_u64(char *buf, size_t buf_size, size_t *pos, uint64_t val) {
    uint64_t div = 1ULL;
    while (val / div >= 10ULL) {
        div *= 10ULL;
    }
    while (div > 0ULL) {
        uint64_t digit = (val / div) % 10ULL;
        fmt_emit_char(buf, buf_size, pos, (char)('0' + digit));
        div /= 10ULL;
    }
}

static void fmt_finish(char *buf, size_t buf_size, size_t pos) {
    if (buf && buf_size > 0u) {
        size_t term = (pos < buf_size - 1u) ? pos : (buf_size - 1u);
        buf[term] = '\0';
    }
}

/* Streams exact power-of-two fractional representation (bytes / 2^shift) with no fixed
 * digit array. Because 10^shift is divisible by 2^shift, the loop always terminates
 * naturally with zero rounding or truncation. */
static int format_size_pow2_exact(uint64_t bytes, unsigned shift, const char *unit,
                                  char *buf, size_t buf_size) {
    size_t pos = 0u;
    uint64_t whole = (shift >= 64u) ? 0ULL : (bytes >> shift);
    uint64_t mask = (shift >= 64u) ? ~0ULL : ((1ULL << shift) - 1ULL);
    uint64_t rem = bytes & mask;

    fmt_emit_u64(buf, buf_size, &pos, whole);
    if (rem != 0ULL && shift > 0u && shift < 60u) {
        fmt_emit_char(buf, buf_size, &pos, '.');
        while (rem != 0ULL) {
            rem *= 10ULL;
            fmt_emit_char(buf, buf_size, &pos, (char)('0' + (rem >> shift)));
            rem &= mask;
        }
    }
    if (unit && unit[0]) {
        fmt_emit_char(buf, buf_size, &pos, ' ');
        fmt_emit_str(buf, buf_size, &pos, unit);
    }
    fmt_finish(buf, buf_size, pos);
    return (int)pos;
}

int format_size(uint64_t bytes, char *buf, size_t buf_size) {
    if (bytes >= (1024ull * 1024ull * 1024ull)) {
        if ((bytes & ((1024ull * 1024ull * 1024ull) - 1ull)) == 0ull) {
            return format_size_pow2_exact(bytes, 30u, "GiB", buf, buf_size);
        }
        return format_size_pow2_exact(bytes, 20u, "MiB", buf, buf_size);
    } else if (bytes >= (1024ull * 1024ull)) {
        return format_size_pow2_exact(bytes, 20u, "MiB", buf, buf_size);
    } else if (bytes >= 1024ull) {
        return format_size_pow2_exact(bytes, 10u, "KiB", buf, buf_size);
    } else {
        size_t pos = 0u;
        fmt_emit_u64(buf, buf_size, &pos, bytes);
        fmt_emit_str(buf, buf_size, &pos, " B");
        fmt_finish(buf, buf_size, pos);
        return (int)pos;
    }
}

char *format_size_dynamic(uint64_t bytes) {
    int need = format_size(bytes, NULL, 0u);
    if (need < 0) return NULL;
    size_t cap = (size_t)need + 1u;
    char *buf = (char *)kmalloc(cap);
    if (!buf) return NULL;
    format_size(bytes, buf, cap);
    return buf;
}

int format_size_mib_exact(uint64_t bytes, char *buf, size_t buf_size) {
    return format_size_pow2_exact(bytes, 20u, "MiB", buf, buf_size);
}

char *format_size_mib_exact_dynamic(uint64_t bytes) {
    int need = format_size_mib_exact(bytes, NULL, 0u);
    if (need < 0) return NULL;
    size_t cap = (size_t)need + 1u;
    char *buf = (char *)kmalloc(cap);
    if (!buf) return NULL;
    format_size_mib_exact(bytes, buf, cap);
    return buf;
}

int format_size_kib_exact(uint64_t bytes, char *buf, size_t buf_size) {
    return format_size_pow2_exact(bytes, 10u, "KiB", buf, buf_size);
}

char *format_size_kib_exact_dynamic(uint64_t bytes) {
    int need = format_size_kib_exact(bytes, NULL, 0u);
    if (need < 0) return NULL;
    size_t cap = (size_t)need + 1u;
    char *buf = (char *)kmalloc(cap);
    if (!buf) return NULL;
    format_size_kib_exact(bytes, buf, cap);
    return buf;
}

/* Safe 64-bit remainder multiply by 10 mod total without 128-bit division */
static uint64_t mul10_div_rem(uint64_t rem, uint64_t total, uint64_t *out_digit) {
    uint64_t d = 0ULL;
    uint64_t acc = 0ULL;
    for (int i = 0; i < 10; i++) {
        if (total - acc <= rem) {
            acc = rem - (total - acc);
            d++;
        } else {
            acc += rem;
        }
    }
    if (out_digit) *out_digit = d;
    return acc;
}

int format_pct_exact(uint64_t used, uint64_t total, char *buf, size_t buf_size) {
    size_t pos = 0u;
    if (total == 0ULL) {
        fmt_emit_str(buf, buf_size, &pos, "0%");
        fmt_finish(buf, buf_size, pos);
        return (int)pos;
    }
    if (used >= total) {
        fmt_emit_str(buf, buf_size, &pos, "100%");
        fmt_finish(buf, buf_size, pos);
        return (int)pos;
    }
    uint64_t d1 = 0ULL, d2 = 0ULL;
    uint64_t rem = used;
    rem = mul10_div_rem(rem, total, &d1);
    rem = mul10_div_rem(rem, total, &d2);
    uint64_t whole = d1 * 10ULL + d2;
    fmt_emit_u64(buf, buf_size, &pos, whole);
    if (rem != 0ULL) {
        /* Compute up to 4 fractional decimal digits, trimming trailing zeros */
        uint64_t frac_digits[4];
        unsigned count = 0u;
        unsigned last_nonzero = 0u;
        while (rem != 0ULL && count < 4u) {
            uint64_t fd = 0ULL;
            rem = mul10_div_rem(rem, total, &fd);
            frac_digits[count++] = fd;
            if (fd != 0ULL) last_nonzero = count;
        }
        if (last_nonzero > 0u) {
            fmt_emit_char(buf, buf_size, &pos, '.');
            for (unsigned i = 0u; i < last_nonzero; i++) {
                fmt_emit_char(buf, buf_size, &pos, (char)('0' + frac_digits[i]));
            }
        } else if (used > 0ULL && whole == 0ULL) {
            /* Non-zero tiny fraction (< 0.0001%): continue until first significant digit */
            fmt_emit_char(buf, buf_size, &pos, '.');
            for (unsigned i = 0u; i < count; i++) {
                fmt_emit_char(buf, buf_size, &pos, '0');
            }
            while (rem != 0ULL) {
                uint64_t fd = 0ULL;
                rem = mul10_div_rem(rem, total, &fd);
                fmt_emit_char(buf, buf_size, &pos, (char)('0' + fd));
                if (fd != 0ULL) break;
            }
        }
    }
    fmt_emit_char(buf, buf_size, &pos, '%');
    fmt_finish(buf, buf_size, pos);
    return (int)pos;
}

char *format_pct_dynamic(uint64_t used, uint64_t total) {
    int need = format_pct_exact(used, total, NULL, 0u);
    if (need < 0) return NULL;
    size_t cap = (size_t)need + 1u;
    char *buf = (char *)kmalloc(cap);
    if (!buf) return NULL;
    format_pct_exact(used, total, buf, cap);
    return buf;
}

static bool cmdline_push_char(char **buf, size_t *cap, size_t *pos, char ch) {
    if (*pos + 1 >= *cap) {
        if (*cap > SIZE_MAX / 2u) return false;
        size_t new_cap = *cap * 2u;
        char *ext = (char *)krealloc(*buf, new_cap);
        if (!ext) {
            return false;
        }
        *buf = ext;
        *cap = new_cap;
    }
    (*buf)[(*pos)++] = ch;
    return true;
}

static bool cmdline_push_arg(char ***argv, int *cap, int *argc, const char *buf, size_t len) {
    char *copy = (char *)kmalloc(len + 1);
    if (!copy) {
        return false;
    }
    memcpy(copy, buf, len);
    copy[len] = '\0';

    if (*argc + 1 >= *cap) {
        if (*cap <= 0 || *cap > 0x3FFFFFFF) {
            kfree(copy);
            return false;
        }
        int new_cap = *cap * 2;
        size_t alloc_bytes = 0u;
        if (!ipo_size_mul_ok((size_t)new_cap, sizeof(char *), &alloc_bytes)) {
            kfree(copy);
            return false;
        }
        char **new_argv = (char **)krealloc(*argv, alloc_bytes);
        if (!new_argv) {
            kfree(copy);
            return false;
        }
        *argv = new_argv;
        *cap = new_cap;
    }
    (*argv)[(*argc)++] = copy;
    return true;
}

int cmdline_split(const char *cmdline, int *out_argc, char ***out_argv) {
    if (out_argc) *out_argc = 0;
    if (out_argv) *out_argv = NULL;
    if (!cmdline) return -1;

    const char *p = cmdline;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0') return 0;

    int argc = 0;
    int argv_cap = 8;
    char **argv = (char **)kmalloc((size_t)argv_cap * sizeof(char *));
    if (!argv) return -1;

    size_t arg_cap = 128;
    char *arg_buf = (char *)kmalloc(arg_cap);
    if (!arg_buf) {
        kfree(argv);
        return -1;
    }
    size_t arg_pos = 0;
    bool in_arg = false;
    char in_quote = '\0';

    while (*p) {
        char c = *p;

        if (in_quote) {
            if (c == in_quote) {
                in_quote = '\0';
            } else {
                if (c == '\\' && (*(p + 1) == in_quote || *(p + 1) == '\\')) {
                    p++;
                    c = *p;
                }
                if (!cmdline_push_char(&arg_buf, &arg_cap, &arg_pos, c)) goto fail;
            }
            p++;
            in_arg = true;
            continue;
        }

        if (c == '"' || c == '\'') {
            in_quote = c;
            in_arg = true;
            p++;
            continue;
        }

        if (c == '\\' && *(p + 1) != '\0') {
            char next = *(p + 1);
            if (next == ' ' || next == '\t' || next == '"' || next == '\'' || next == '\\' ||
                next == '&' || next == ';' || next == '|' || next == '>' || next == '<') {
                p++;
                c = *p;
            }
            if (!cmdline_push_char(&arg_buf, &arg_cap, &arg_pos, c)) goto fail;
            p++;
            in_arg = true;
            continue;
        }

        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            if (in_arg) {
                if (!cmdline_push_arg(&argv, &argv_cap, &argc, arg_buf, arg_pos)) goto fail;
                arg_pos = 0;
                in_arg = false;
            }
            p++;
            continue;
        }

        if (!cmdline_push_char(&arg_buf, &arg_cap, &arg_pos, c)) goto fail;
        p++;
        in_arg = true;
    }

    if (in_arg) {
        if (!cmdline_push_arg(&argv, &argv_cap, &argc, arg_buf, arg_pos)) goto fail;
    }

    kfree(arg_buf);
    argv[argc] = NULL;

    if (out_argc) *out_argc = argc;
    if (out_argv) *out_argv = argv;
    return argc;

fail:
    kfree(arg_buf);
    cmdline_free_args(argc, argv);
    return -1;
}

void cmdline_free_args(int argc, char **argv) {
    if (!argv) return;
    for (int i = 0; i < argc; i++) {
        if (argv[i]) kfree(argv[i]);
    }
    kfree(argv);
}

char* strcat(char *dest, const char *src) {
    if (!dest || !src) return dest;
    char *rdest = dest;
    while (*dest) dest++;
    while ((*dest++ = *src++));
    return rdest;
}
