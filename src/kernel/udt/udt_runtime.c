#include <udt/udt_runtime.h>
#include <stdio.h>
#include <string.h>

extern void *kmalloc(size_t size);
extern void *krealloc(void *ptr, size_t size);
extern void  kfree(void *ptr);
#define UDT_MALLOC(sz)       kmalloc(sz)
#define UDT_REALLOC(p, sz)   krealloc((p), (sz))
#define UDT_FREE(p)          kfree(p)

#ifndef NAN
#define NAN (__builtin_nan(""))
#endif
#ifndef INFINITY
#define INFINITY (__builtin_inf())
#endif

static inline void udt_ld_unpack80(long double x, uint64_t *mant, uint16_t *exp, bool *neg) {
    uint8_t raw[16];
    memset(raw, 0, sizeof(raw));
    size_t sz = sizeof(long double) <= 16u ? sizeof(long double) : 16u;
    memcpy(raw, &x, sz);
    uint64_t m = 0ULL;
    uint16_t es = 0u;
    memcpy(&m, raw, 8u);
    memcpy(&es, raw + 8u, 2u);
    if (mant) *mant = m;
    if (exp) *exp = (uint16_t)(es & 0x7FFFu);
    if (neg) *neg = ((es >> 15) & 1u) != 0u;
}

static inline long double udt_ld_pack80(uint64_t mant, uint16_t exp, bool neg) {
    uint8_t raw[16];
    memset(raw, 0, sizeof(raw));
    uint16_t es = (uint16_t)((exp & 0x7FFFu) | (neg ? 0x8000u : 0u));
    memcpy(raw, &mant, 8u);
    memcpy(raw + 8u, &es, 2u);
    long double x = 0.0L;
    size_t sz = sizeof(long double) <= 16u ? sizeof(long double) : 16u;
    memcpy(&x, raw, sz);
    return x;
}

static inline int udt_signbit(long double x) {
#if defined(__LDBL_MANT_DIG__) && (__LDBL_MANT_DIG__ == 64)
    bool neg = false;
    udt_ld_unpack80(x, NULL, NULL, &neg);
    return neg ? 1 : 0;
#else
    double d = (double)x;
    uint64_t u = 0; memcpy(&u, &d, sizeof(u));
    return (int)(u >> 63);
#endif
}
static inline int udt_isnan(long double x) {
#if defined(__LDBL_MANT_DIG__) && (__LDBL_MANT_DIG__ == 64)
    uint64_t m = 0ULL; uint16_t e = 0u;
    udt_ld_unpack80(x, &m, &e, NULL);
    return (e == 0x7FFFu) && ((m & 0x7FFFFFFFFFFFFFFFULL) != 0ULL);
#else
    double d = (double)x;
    uint64_t u = 0; memcpy(&u, &d, sizeof(u));
    return ((u & 0x7FF0000000000000ULL) == 0x7FF0000000000000ULL) &&
           ((u & 0x000FFFFFFFFFFFFFULL) != 0ULL);
#endif
}
static inline int udt_isinf(long double x) {
#if defined(__LDBL_MANT_DIG__) && (__LDBL_MANT_DIG__ == 64)
    uint64_t m = 0ULL; uint16_t e = 0u;
    udt_ld_unpack80(x, &m, &e, NULL);
    return (e == 0x7FFFu) && ((m & 0x7FFFFFFFFFFFFFFFULL) == 0ULL);
#else
    double d = (double)x;
    uint64_t u = 0; memcpy(&u, &d, sizeof(u));
    return (u & 0x7FFFFFFFFFFFFFFFULL) == 0x7FF0000000000000ULL;
#endif
}
static inline int udt_isfinite(long double x) {
    return !udt_isnan(x) && !udt_isinf(x);
}
static inline long double udt_fabsl(long double x) {
    return udt_signbit(x) ? -x : x;
}
static inline long double udt_frexpl(long double x, int *exp) {
#if defined(__LDBL_MANT_DIG__) && (__LDBL_MANT_DIG__ == 64)
    uint64_t m = 0ULL; uint16_t e = 0u; bool neg = false;
    udt_ld_unpack80(x, &m, &e, &neg);
    if (m == 0ULL && e == 0u) { if (exp) *exp = 0; return x; }
    if (e == 0x7FFFu) { if (exp) *exp = 0; return x; }
    int true_exp = (e == 0u) ? (1 - 16383) : ((int)e - 16383);
    while ((m & (1ULL << 63)) == 0ULL && m != 0ULL) {
        m <<= 1;
        true_exp--;
    }
    if (exp) *exp = true_exp + 1;
    return udt_ld_pack80(m, 16382u, neg);
#else
    double d = (double)x;
    uint64_t u = 0; memcpy(&u, &d, sizeof(u));
    if (d == 0.0) { if (exp) *exp = 0; return 0.0L; }
    int e = (int)((u >> 52) & 0x7FFu);
    if (e == 0) {
        d *= (double)(1ULL << 54);
        memcpy(&u, &d, sizeof(u));
        e = (int)((u >> 52) & 0x7FFu) - 54;
    }
    if (exp) *exp = e - 1022;
    u = (u & 0x800FFFFFFFFFFFFFULL) | (1022ULL << 52);
    memcpy(&d, &u, sizeof(d));
    return (long double)d;
#endif
}
static inline long double udt_ldexpl(long double x, int exp) {
#if defined(__LDBL_MANT_DIG__) && (__LDBL_MANT_DIG__ == 64)
    uint64_t m = 0ULL; uint16_t e = 0u; bool neg = false;
    udt_ld_unpack80(x, &m, &e, &neg);
    if ((m == 0ULL && e == 0u) || e == 0x7FFFu || exp == 0) return x;
    int cur_exp = (e == 0u) ? (1 - 16383) : ((int)e - 16383);
    while ((m & (1ULL << 63)) == 0ULL && m != 0ULL) {
        m <<= 1;
        cur_exp--;
    }
    int target = cur_exp + exp;
    if (target > 16383) return neg ? -INFINITY : INFINITY;
    if (target < -16382) {
        int shift = -16382 - target;
        if (shift >= 64) return udt_ld_pack80(0ULL, 0u, neg);
        m >>= shift;
        return udt_ld_pack80(m, 0u, neg);
    }
    return udt_ld_pack80(m, (uint16_t)(target + 16383), neg);
#else
    double d = (double)x;
    while (exp > 500) { d *= 3.2733906078961419e+150; exp -= 500; }
    while (exp < -500) { d *= 3.0549363634996047e-151; exp += 500; }
    if (exp != 0) {
        uint64_t scale = ((uint64_t)(1023 + exp)) << 52;
        double sd = 0.0; memcpy(&sd, &scale, sizeof(sd)); d *= sd;
    }
    return (long double)d;
#endif
}

static size_t g_udt_allocs = 0;
static size_t g_udt_frees = 0;

static void *udt_xmalloc(size_t sz) {
    void *p = UDT_MALLOC(sz ? sz : 1u);
    if (p) __atomic_fetch_add(&g_udt_allocs, 1u, __ATOMIC_RELAXED);
    return p;
}

static void udt_xfree(void *p) {
    if (p) {
        __atomic_fetch_add(&g_udt_frees, 1u, __ATOMIC_RELAXED);
        UDT_FREE(p);
    }
}

void udt_get_mem_stats(size_t *out_allocs, size_t *out_frees, size_t *out_live_allocs) {
    size_t a = __atomic_load_n(&g_udt_allocs, __ATOMIC_RELAXED);
    size_t f = __atomic_load_n(&g_udt_frees, __ATOMIC_RELAXED);
    if (out_allocs) *out_allocs = a;
    if (out_frees) *out_frees = f;
    if (out_live_allocs) *out_live_allocs = (a >= f) ? (a - f) : 0u;
}

static void udt_kind_meta(udt_kind_t kind, uint8_t *cb, bool *is_s, bool *is_f) {
    *is_f = false;
    switch (kind) {
        case UDT_KIND_BOOL:
        case UDT_KIND_CHAR8:
        case UDT_KIND_UCHAR:
        case UDT_KIND_UINT8:
            *cb = 1u; *is_s = false; break;
        case UDT_KIND_CHAR:
        case UDT_KIND_SCHAR:
        case UDT_KIND_INT8:
            *cb = 1u; *is_s = true; break;
        case UDT_KIND_SHORT:
        case UDT_KIND_INT16:
            *cb = 2u; *is_s = true; break;
        case UDT_KIND_USHORT:
        case UDT_KIND_UINT16:
        case UDT_KIND_CHAR16:
            *cb = 2u; *is_s = false; break;
        case UDT_KIND_INT:
        case UDT_KIND_INT32:
            *cb = 4u; *is_s = true; break;
        case UDT_KIND_UINT:
        case UDT_KIND_UINT32:
        case UDT_KIND_CHAR32:
            *cb = 4u; *is_s = false; break;
        case UDT_KIND_WCHAR:
            *cb = (uint8_t)sizeof(wchar_t); *is_s = true; break;
        case UDT_KIND_LONG:
            *cb = (uint8_t)sizeof(long); *is_s = true; break;
        case UDT_KIND_ULONG:
            *cb = (uint8_t)sizeof(unsigned long); *is_s = false; break;
        case UDT_KIND_LLONG:
        case UDT_KIND_INT64:
            *cb = 8u; *is_s = true; break;
        case UDT_KIND_ULLONG:
        case UDT_KIND_UINT64:
            *cb = 8u; *is_s = false; break;
        case UDT_KIND_SIZE:
        case UDT_KIND_POINTER:
            *cb = (uint8_t)sizeof(size_t); *is_s = false; break;
        case UDT_KIND_PTRDIFF:
            *cb = (uint8_t)sizeof(ptrdiff_t); *is_s = true; break;
        case UDT_KIND_SSIZE:
            *cb = (uint8_t)sizeof(size_t); *is_s = true; break;
        case UDT_KIND_INT128:
            *cb = 16u; *is_s = true; break;
        case UDT_KIND_UINT128:
            *cb = 16u; *is_s = false; break;
        case UDT_KIND_FLOAT16:
            *cb = 2u; *is_s = true; *is_f = true; break;
        case UDT_KIND_FLOAT:
            *cb = 4u; *is_s = true; *is_f = true; break;
        case UDT_KIND_DOUBLE:
            *cb = 8u; *is_s = true; *is_f = true; break;
        case UDT_KIND_LDOUBLE:
            *cb = (uint8_t)(sizeof(long double) <= 16u ? sizeof(long double) : 16u);
            *is_s = true; *is_f = true; break;
        case UDT_KIND_FLOAT128:
            *cb = 16u; *is_s = true; *is_f = true; break;
        default:
            *cb = 4u; *is_s = true; break;
    }
}

const char *udt_kind_name(udt_kind_t kind) {
    switch (kind) {
        case UDT_KIND_BOOL:     return "bool";
        case UDT_KIND_CHAR:     return "char";
        case UDT_KIND_SCHAR:    return "signed char";
        case UDT_KIND_UCHAR:    return "unsigned char";
        case UDT_KIND_SHORT:    return "short";
        case UDT_KIND_USHORT:   return "unsigned short";
        case UDT_KIND_INT:      return "int";
        case UDT_KIND_UINT:     return "unsigned int";
        case UDT_KIND_LONG:     return "long";
        case UDT_KIND_ULONG:    return "unsigned long";
        case UDT_KIND_LLONG:    return "long long";
        case UDT_KIND_ULLONG:   return "unsigned long long";
        case UDT_KIND_SIZE:     return "size_t";
        case UDT_KIND_PTRDIFF:  return "ptrdiff_t";
        case UDT_KIND_SSIZE:    return "ssize_t";
        case UDT_KIND_INT8:     return "int8_t";
        case UDT_KIND_UINT8:    return "uint8_t";
        case UDT_KIND_INT16:    return "int16_t";
        case UDT_KIND_UINT16:   return "uint16_t";
        case UDT_KIND_INT32:    return "int32_t";
        case UDT_KIND_UINT32:   return "uint32_t";
        case UDT_KIND_INT64:    return "int64_t";
        case UDT_KIND_UINT64:   return "uint64_t";
        case UDT_KIND_INT128:   return "__int128";
        case UDT_KIND_UINT128:  return "unsigned __int128";
        case UDT_KIND_WCHAR:    return "wchar_t";
        case UDT_KIND_CHAR8:    return "char8_t";
        case UDT_KIND_CHAR16:   return "char16_t";
        case UDT_KIND_CHAR32:   return "char32_t";
        case UDT_KIND_FLOAT16:  return "_Float16";
        case UDT_KIND_FLOAT:    return "float";
        case UDT_KIND_DOUBLE:   return "double";
        case UDT_KIND_LDOUBLE:  return "long double";
        case UDT_KIND_FLOAT128: return "__float128";
        case UDT_KIND_POINTER:  return "void*";
        default:                return "unknown";
    }
}

static inline uint8_t *udt_data_mut(udt_val_t *v) {
    return v->cells;
}

static inline const uint8_t *udt_data_const(const udt_val_t *v) {
    return v->cells;
}

static inline size_t udt_total_bytes(const udt_val_t *v) {
    return v->cell_count * (size_t)v->cell_bytes;
}

void udt_val_init(udt_val_t *v, udt_kind_t kind) {
    if (!v) return;
    memset(v, 0, sizeof(*v));
    v->kind = kind;
    udt_kind_meta(kind, &v->cell_bytes, &v->is_signed, &v->is_float);
    v->cell_count = 1u;
    v->cells = (uint8_t *)udt_xmalloc((size_t)v->cell_bytes);
    if (!v->cells) {
        v->oom_error = true;
    } else {
        memset(v->cells, 0, (size_t)v->cell_bytes);
    }
}

void udt_val_destroy(udt_val_t *v) {
    if (!v) return;
    if (v->cells) {
        udt_xfree(v->cells);
        v->cells = NULL;
    }
    v->cell_count = 0u;
}

void udt_pool_init(udt_temp_pool_t *pool) {
    if (pool) pool->head = NULL;
}

void udt_pool_destroy(udt_temp_pool_t *pool) {
    if (!pool) return;
    udt_temp_node_t *cur = pool->head;
    while (cur) {
        udt_temp_node_t *nxt = cur->next;
        udt_val_destroy(&cur->val);
        udt_xfree(cur);
        cur = nxt;
    }
    pool->head = NULL;
}

udt_val_t *udt_pool_push(udt_temp_pool_t *pool, udt_val_t val) {
    if (!pool) return NULL;
    udt_temp_node_t *node = (udt_temp_node_t *)udt_xmalloc(sizeof(udt_temp_node_t));
    if (!node) {
        udt_val_destroy(&val);
        return NULL;
    }
    node->val = val; /* takes ownership of val.ext_cells */
    node->next = pool->head;
    pool->head = node;
    return &node->val;
}

/* ---------------- Arbitrary-precision Integer Core (sign + little-endian bytes) ---------------- */

typedef struct {
    bool     neg;
    uint8_t *bytes;
    size_t   len;
    bool     oom;
} udt_bigint_t;

static void bi_init(udt_bigint_t *b) {
    b->neg = false;
    b->bytes = NULL;
    b->len = 0u;
    b->oom = false;
}

static void bi_free(udt_bigint_t *b) {
    if (b->bytes) udt_xfree(b->bytes);
    b->bytes = NULL;
    b->len = 0u;
    b->neg = false;
}

static void bi_trim(udt_bigint_t *b) {
    while (b->len > 0u && b->bytes[b->len - 1u] == 0u) {
        b->len--;
    }
    if (b->len == 0u) b->neg = false;
}

static bool bi_resize(udt_bigint_t *b, size_t n) {
    if (n == 0u) {
        bi_free(b);
        return true;
    }
    uint8_t *nb = (uint8_t *)udt_xmalloc(n);
    if (!nb) {
        b->oom = true;
        return false;
    }
    memset(nb, 0, n);
    if (b->bytes && b->len > 0u) {
        size_t cp = (b->len < n) ? b->len : n;
        memcpy(nb, b->bytes, cp);
    }
    if (b->bytes) udt_xfree(b->bytes);
    b->bytes = nb;
    b->len = n;
    return true;
}

static void bi_from_u64(udt_bigint_t *b, uint64_t v) {
    bi_init(b);
    if (v == 0ULL) return;
    if (!bi_resize(b, 8u)) return;
    for (size_t i = 0; i < 8u; i++) {
        b->bytes[i] = (uint8_t)((v >> (i * 8u)) & 0xFFu);
    }
    bi_trim(b);
}

static void bi_from_i64(udt_bigint_t *b, int64_t v) {
    if (v < 0) {
        uint64_t mag = (uint64_t)(-(v + 1)) + 1ULL;
        bi_from_u64(b, mag);
        b->neg = true;
    } else {
        bi_from_u64(b, (uint64_t)v);
    }
}

static void bi_from_udt(udt_bigint_t *b, const udt_val_t *v) {
    bi_init(b);
    if (!v || v->oom_error || !v->cells) {
        b->oom = v ? v->oom_error : true;
        return;
    }
    const uint8_t *raw = udt_data_const(v);
    size_t n = udt_total_bytes(v);
    if (!raw || n == 0u) return;

    if (!bi_resize(b, n)) return;
    bool is_neg = v->is_signed && ((raw[n - 1u] & 0x80u) != 0u);
    if (!is_neg) {
        memcpy(b->bytes, raw, n);
    } else {
        /* Two's complement negate */
        uint16_t carry = 1u;
        for (size_t i = 0; i < n; i++) {
            uint16_t inv = (uint16_t)(uint8_t)(~raw[i]) + carry;
            b->bytes[i] = (uint8_t)(inv & 0xFFu);
            carry = inv >> 8u;
        }
        b->neg = true;
    }
    bi_trim(b);
}

static size_t bi_min_twos_comp_bytes(const udt_bigint_t *b, bool is_signed) {
    if (b->len == 0u) return 1u;
    if (!is_signed) return b->len;
    if (!b->neg) {
        /* Positive: need top bit 0 */
        return (b->bytes[b->len - 1u] & 0x80u) ? (b->len + 1u) : b->len;
    }
    /* Negative: check if magnitude == 2^(8*len - 1) */
    bool is_pow2_boundary = (b->bytes[b->len - 1u] == 0x80u);
    for (size_t i = 0; i + 1u < b->len && is_pow2_boundary; i++) {
        if (b->bytes[i] != 0u) is_pow2_boundary = false;
    }
    if (is_pow2_boundary) return b->len;
    return (b->bytes[b->len - 1u] & 0x80u) ? (b->len + 1u) : b->len;
}

static bool bi_store_into_udt(udt_val_t *dst, const udt_bigint_t *b) {
    if (b->oom || dst->oom_error) {
        dst->oom_error = true;
        return false;
    }
    if (dst->kind == UDT_KIND_BOOL) {
        if (!dst->cells) { dst->oom_error = true; return false; }
        memset(dst->cells, 0, udt_total_bytes(dst));
        dst->cells[0] = (b->len > 0u) ? 1u : 0u;
        return true;
    }
    if (!dst->is_signed && b->neg) {
        /* Standard C unsigned conversion: wrap modulo 2^(8 * current_total_bytes) */
        size_t total = udt_total_bytes(dst);
        if (total == 0u || !dst->cells) { dst->oom_error = true; return false; }
        uint8_t *raw = udt_data_mut(dst);
        uint16_t carry = 1u;
        for (size_t i = 0; i < total; i++) {
            uint8_t mag = (i < b->len) ? b->bytes[i] : 0u;
            uint16_t inv = (uint16_t)(uint8_t)(~mag) + carry;
            raw[i] = (uint8_t)(inv & 0xFFu);
            carry = inv >> 8u;
        }
        return true;
    }
    size_t req_bytes = bi_min_twos_comp_bytes(b, dst->is_signed);
    size_t req_cells = (req_bytes + dst->cell_bytes - 1u) / dst->cell_bytes;
    if (req_cells < 1u) req_cells = 1u;

    /* Linear expansion: grow cell_count linearly when overflow occurs */
    size_t target_cells = dst->cell_count;
    if (req_cells > target_cells || !dst->cells) {
        if (req_cells > target_cells) {
            target_cells = (req_cells > target_cells + 1u) ? req_cells : (target_cells + 1u);
        }
        if (target_cells < 1u) target_cells = 1u;
        size_t alloc_bytes = target_cells * (size_t)dst->cell_bytes;
        uint8_t *new_cells = (uint8_t *)udt_xmalloc(alloc_bytes);
        if (!new_cells) {
            dst->oom_error = true;
            return false;
        }
        if (dst->cells) udt_xfree(dst->cells);
        dst->cells = new_cells;
        dst->cell_count = target_cells;
    }

    size_t total = udt_total_bytes(dst);
    uint8_t *raw = udt_data_mut(dst);
    memset(raw, 0, total);
    if (b->len == 0u) return true;

    if (!b->neg) {
        size_t cp = (b->len < total) ? b->len : total;
        memcpy(raw, b->bytes, cp);
    } else {
        uint16_t carry = 1u;
        for (size_t i = 0; i < total; i++) {
            uint8_t mag = (i < b->len) ? b->bytes[i] : 0u;
            uint16_t inv = (uint16_t)(uint8_t)(~mag) + carry;
            raw[i] = (uint8_t)(inv & 0xFFu);
            carry = inv >> 8u;
        }
    }
    return true;
}

static int bi_cmp_abs(const udt_bigint_t *a, const udt_bigint_t *b) {
    if (a->len != b->len) return (a->len < b->len) ? -1 : 1;
    for (size_t i = a->len; i > 0u; i--) {
        if (a->bytes[i - 1u] != b->bytes[i - 1u]) {
            return (a->bytes[i - 1u] < b->bytes[i - 1u]) ? -1 : 1;
        }
    }
    return 0;
}

static int bi_cmp(const udt_bigint_t *a, const udt_bigint_t *b) {
    if (a->len == 0u && b->len == 0u) return 0;
    if (a->neg != b->neg) return a->neg ? -1 : 1;
    int c = bi_cmp_abs(a, b);
    return a->neg ? -c : c;
}

static void bi_add_abs(udt_bigint_t *out, const udt_bigint_t *a, const udt_bigint_t *b) {
    size_t n = (a->len > b->len) ? a->len : b->len;
    if (!bi_resize(out, n + 1u)) return;
    uint16_t carry = 0u;
    for (size_t i = 0; i < n; i++) {
        uint16_t av = (i < a->len) ? a->bytes[i] : 0u;
        uint16_t bv = (i < b->len) ? b->bytes[i] : 0u;
        uint16_t sum = av + bv + carry;
        out->bytes[i] = (uint8_t)(sum & 0xFFu);
        carry = sum >> 8u;
    }
    out->bytes[n] = (uint8_t)carry;
    bi_trim(out);
}

static void bi_sub_abs(udt_bigint_t *out, const udt_bigint_t *a, const udt_bigint_t *b) {
    /* Assumes |a| >= |b| */
    if (!bi_resize(out, a->len)) return;
    int16_t borrow = 0;
    for (size_t i = 0; i < a->len; i++) {
        int16_t av = (int16_t)a->bytes[i];
        int16_t bv = (i < b->len) ? (int16_t)b->bytes[i] : 0;
        int16_t diff = av - bv - borrow;
        if (diff < 0) {
            diff += 256;
            borrow = 1;
        } else {
            borrow = 0;
        }
        out->bytes[i] = (uint8_t)diff;
    }
    bi_trim(out);
}

static void bi_add(udt_bigint_t *out, const udt_bigint_t *a, const udt_bigint_t *b) {
    bi_init(out);
    if (a->oom || b->oom) { out->oom = true; return; }
    if (a->neg == b->neg) {
        bi_add_abs(out, a, b);
        out->neg = a->neg && (out->len > 0u);
    } else {
        int c = bi_cmp_abs(a, b);
        if (c == 0) return;
        if (c > 0) {
            bi_sub_abs(out, a, b);
            out->neg = a->neg && (out->len > 0u);
        } else {
            bi_sub_abs(out, b, a);
            out->neg = b->neg && (out->len > 0u);
        }
    }
}

static void bi_sub(udt_bigint_t *out, const udt_bigint_t *a, const udt_bigint_t *b) {
    udt_bigint_t nb = *b;
    nb.neg = (b->len > 0u) ? !b->neg : false;
    bi_add(out, a, &nb);
}

static void bi_mul(udt_bigint_t *out, const udt_bigint_t *a, const udt_bigint_t *b) {
    bi_init(out);
    if (a->oom || b->oom) { out->oom = true; return; }
    if (a->len == 0u || b->len == 0u) return;
    if (a->len > SIZE_MAX - b->len || !bi_resize(out, a->len + b->len)) { out->oom = true; return; }
    for (size_t i = 0; i < a->len; i++) {
        uint32_t carry = 0u;
        for (size_t j = 0; j < b->len; j++) {
            uint32_t cur = (uint32_t)out->bytes[i + j] +
                           (uint32_t)a->bytes[i] * (uint32_t)b->bytes[j] + carry;
            out->bytes[i + j] = (uint8_t)(cur & 0xFFu);
            carry = cur >> 8u;
        }
        out->bytes[i + b->len] = (uint8_t)((uint32_t)out->bytes[i + b->len] + carry);
    }
    out->neg = (a->neg != b->neg);
    bi_trim(out);
}

static void bi_shl_bits(udt_bigint_t *out, const udt_bigint_t *a, size_t shift) {
    bi_init(out);
    if (a->oom) { out->oom = true; return; }
    if (a->len == 0u) return;
    size_t byte_sh = shift / 8u;
    size_t bit_sh = shift % 8u;
    if (a->len >= SIZE_MAX || byte_sh >= SIZE_MAX - a->len || !bi_resize(out, a->len + byte_sh + 1u)) {
        out->oom = true;
        return;
    }
    uint16_t carry = 0u;
    for (size_t i = 0; i < a->len; i++) {
        uint16_t v = ((uint16_t)a->bytes[i] << bit_sh) | carry;
        out->bytes[i + byte_sh] = (uint8_t)(v & 0xFFu);
        carry = v >> 8u;
    }
    out->bytes[a->len + byte_sh] = (uint8_t)carry;
    out->neg = a->neg;
    bi_trim(out);
}

static void bi_shr_bits(udt_bigint_t *out, const udt_bigint_t *a, size_t shift) {
    bi_init(out);
    if (a->oom) { out->oom = true; return; }
    size_t byte_sh = shift / 8u;
    size_t bit_sh = shift % 8u;
    if (byte_sh >= a->len) return;
    size_t n = a->len - byte_sh;
    if (!bi_resize(out, n)) return;
    uint8_t carry = 0u;
    for (size_t i = n; i > 0u; i--) {
        uint8_t cur = a->bytes[i - 1u + byte_sh];
        out->bytes[i - 1u] = (uint8_t)((cur >> bit_sh) | carry);
        carry = (bit_sh > 0u) ? (uint8_t)(cur << (8u - bit_sh)) : 0u;
    }
    out->neg = a->neg;
    bi_trim(out);
}

static void bi_divmod(udt_bigint_t *q, udt_bigint_t *r, const udt_bigint_t *a, const udt_bigint_t *b) {
    if (q) bi_init(q);
    if (r) bi_init(r);
    if (a->oom || b->oom || b->len == 0u) {
        if (q) q->oom = true;
        if (r) r->oom = true;
        return;
    }
    if (bi_cmp_abs(a, b) < 0) {
        if (r) {
            if (bi_resize(r, a->len) && a->len > 0u) {
                memcpy(r->bytes, a->bytes, a->len);
                r->neg = a->neg;
            }
        }
        return;
    }
    size_t total_bits = a->len * 8u;
    udt_bigint_t quo, rem;
    bi_init(&quo);
    bi_init(&rem);
    if (!bi_resize(&quo, a->len)) {
        if (q) q->oom = true;
        if (r) r->oom = true;
        return;
    }
    for (size_t bit = total_bits; bit > 0u; bit--) {
        size_t idx = bit - 1u;
        udt_bigint_t shifted;
        bi_shl_bits(&shifted, &rem, 1u);
        bi_free(&rem);
        rem = shifted;
        if (rem.oom) { if (q) q->oom = true; if (r) r->oom = true; bi_free(&quo); bi_free(&rem); return; }
        uint8_t abit = (a->bytes[idx / 8u] >> (idx % 8u)) & 1u;
        if (abit) {
            if (rem.len == 0u) {
                if (!bi_resize(&rem, 1u)) { bi_free(&quo); bi_free(&rem); return; }
            }
            rem.bytes[0] |= 1u;
        }
        if (bi_cmp_abs(&rem, b) >= 0) {
            udt_bigint_t sub;
            bi_init(&sub);
            bi_sub_abs(&sub, &rem, b);
            bi_free(&rem);
            rem = sub;
            quo.bytes[idx / 8u] |= (uint8_t)(1u << (idx % 8u));
        }
    }
    quo.neg = (a->neg != b->neg);
    bi_trim(&quo);
    rem.neg = a->neg && (rem.len > 0u);
    bi_trim(&rem);
    if (q) *q = quo; else bi_free(&quo);
    if (r) *r = rem; else bi_free(&rem);
}

static size_t bi_to_dec(const udt_bigint_t *a, char *buf, size_t cap) {
    if (!buf || cap == 0u) return 0u;
    if (a->oom) {
        snprintf(buf, cap, "<OOM>");
        return strlen(buf);
    }
    if (a->len == 0u) {
        snprintf(buf, cap, "0");
        return strlen(buf);
    }
    udt_bigint_t tmp;
    bi_init(&tmp);
    if (!bi_resize(&tmp, a->len)) {
        snprintf(buf, cap, "<OOM>");
        return strlen(buf);
    }
    memcpy(tmp.bytes, a->bytes, a->len);

    size_t digits_cap = a->len * 3u + 4u;
    char *rev = (char *)udt_xmalloc(digits_cap);
    if (!rev) {
        bi_free(&tmp);
        snprintf(buf, cap, "<OOM>");
        return strlen(buf);
    }
    size_t pos = 0u;
    while (tmp.len > 0u) {
        uint16_t rem = 0u;
        for (size_t i = tmp.len; i > 0u; i--) {
            uint16_t cur = (uint16_t)(rem << 8u) | tmp.bytes[i - 1u];
            tmp.bytes[i - 1u] = (uint8_t)(cur / 10u);
            rem = cur % 10u;
        }
        bi_trim(&tmp);
        rev[pos++] = (char)('0' + rem);
    }
    bi_free(&tmp);

    size_t out_i = 0u;
    if (a->neg && out_i + 1u < cap) buf[out_i++] = '-';
    while (pos > 0u && out_i + 1u < cap) {
        buf[out_i++] = rev[--pos];
    }
    buf[out_i] = '\0';
    udt_xfree(rev);
    return out_i;
}

/* ---------------- Bigfloat Support for Overflowed Float/Double/Long Double ---------------- */
/*
 * Stored inside ext_cells when float/double/long double expands beyond TYPE x 1.
 * Header at start of ext_cells: magic + flags + exp10/exp2 + mantissa digits/double-hi-lo.
 * Using arbitrary-precision decimal/binary exponent + sign + NaN/Inf.
 */
typedef struct {
    bool     neg;
    bool     is_nan;
    bool     is_inf;
    int64_t  exp2;       /* value = (-1)^neg * mant * 2^exp2, where mant is integer */
    udt_bigint_t mant;   /* non-negative integer mantissa */
} udt_bigfloat_t;

static void bf_init(udt_bigfloat_t *f) {
    f->neg = false;
    f->is_nan = false;
    f->is_inf = false;
    f->exp2 = 0;
    bi_init(&f->mant);
}

static void bf_free(udt_bigfloat_t *f) {
    bi_free(&f->mant);
}

static void bf_from_ld(udt_bigfloat_t *f, long double x) {
    bf_init(f);
    f->neg = udt_signbit(x) != 0;
    if (udt_isnan(x)) { f->is_nan = true; return; }
    if (udt_isinf(x)) { f->is_inf = true; return; }
    if (x == 0.0L) return;
    long double ax = udt_fabsl(x);
    int exp = 0;
    long double m = udt_frexpl(ax, &exp); /* m in [0.5, 1.0) */
    uint64_t im = (uint64_t)(m * (long double)(1ULL << 63));
    bi_from_u64(&f->mant, im);
    f->exp2 = (int64_t)exp - 63;
}

static void bf_to_bigint(udt_bigint_t *out, const udt_bigfloat_t *f) {
    bi_init(out);
    if (f->is_nan || f->is_inf || f->mant.oom) {
        out->oom = f->mant.oom;
        return;
    }
    if (f->mant.len == 0u) return;
    if (f->exp2 >= 0) {
        bi_shl_bits(out, &f->mant, (size_t)f->exp2);
    } else {
        bi_shr_bits(out, &f->mant, (size_t)(-f->exp2));
    }
    out->neg = f->neg && (out->len > 0u);
}

static float udt_f16_to_f32(uint16_t h) {
    uint32_t sign = ((uint32_t)(h & 0x8000u)) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t out = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            out = sign;
        } else {
            exp = 127u - 14u;
            while ((mant & 0x0400u) == 0u) { mant <<= 1; exp--; }
            mant &= 0x03FFu;
            out = sign | (exp << 23) | (mant << 13);
        }
    } else if (exp == 0x1Fu) {
        out = sign | 0x7F800000u | (mant << 13);
    } else {
        out = sign | ((exp + (127u - 15u)) << 23) | (mant << 13);
    }
    float f = 0.0f;
    memcpy(&f, &out, sizeof(f));
    return f;
}

static uint16_t udt_f32_to_f16(float f) {
    uint32_t u = 0u;
    memcpy(&u, &f, sizeof(u));
    uint16_t sign = (uint16_t)((u >> 16) & 0x8000u);
    int32_t exp = (int32_t)((u >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = u & 0x007FFFFFu;
    if ((u & 0x7FFFFFFFu) > 0x7F800000u) return (uint16_t)(sign | 0x7E00u); /* NaN */
    if (exp >= 31) return (uint16_t)(sign | 0x7C00u); /* Inf */
    if (exp <= 0) {
        if (exp < -10) return sign;
        mant |= 0x00800000u;
        uint32_t shift = (uint32_t)(14 - exp);
        return (uint16_t)(sign | (mant >> shift));
    }
    return (uint16_t)(sign | ((uint32_t)exp << 10) | (mant >> 13));
}

static void bf_from_udt(udt_bigfloat_t *f, const udt_val_t *v) {
    bf_init(f);
    if (!v || v->oom_error || !v->cells) {
        f->mant.oom = true;
        return;
    }
    if (!v->is_float) {
        udt_bigint_t bi;
        bi_from_udt(&bi, v);
        f->neg = bi.neg;
        bi.neg = false;
        f->mant = bi;
        f->exp2 = 0;
        return;
    }
    if (v->cell_count == 1u) {
        long double ld = 0.0L;
        if (v->kind == UDT_KIND_FLOAT16) {
            uint16_t h = 0u;
            memcpy(&h, v->cells, sizeof(h));
            ld = (long double)udt_f16_to_f32(h);
        } else if (v->kind == UDT_KIND_FLOAT) {
            float fv = 0.0f;
            memcpy(&fv, v->cells, sizeof(fv));
            ld = (long double)fv;
        } else if (v->kind == UDT_KIND_DOUBLE) {
            double dv = 0.0;
            memcpy(&dv, v->cells, sizeof(dv));
            ld = (long double)dv;
        } else {
            size_t cp = (v->cell_bytes < sizeof(ld)) ? v->cell_bytes : sizeof(ld);
            memcpy(&ld, v->cells, cp);
        }
        bf_from_ld(f, ld);
        return;
    }
    /* Deserialize from cells: [0]=flags, [1..8]=exp2, [9..12]=mant_len, [13..]=mant_bytes */
    size_t total_bytes = 0u;
    if (!ipo_size_mul_ok((size_t)v->cell_count, (size_t)v->cell_bytes, &total_bytes) || total_bytes < 13u) {
        f->is_nan = true;
        return;
    }
    const uint8_t *raw = v->cells;
    uint8_t flags = raw[0];
    f->neg = (flags & 1u) != 0u;
    f->is_nan = (flags & 2u) != 0u;
    f->is_inf = (flags & 4u) != 0u;
    memcpy(&f->exp2, raw + 1u, sizeof(int64_t));
    uint32_t mlen = 0u;
    memcpy(&mlen, raw + 9u, sizeof(uint32_t));
    if ((size_t)mlen > total_bytes - 13u) {
        f->is_nan = true;
        return;
    }
    if (mlen > 0u && bi_resize(&f->mant, mlen)) {
        memcpy(f->mant.bytes, raw + 13u, mlen);
    }
}

static bool udt_pack_native_ld(udt_val_t *dst, long double ld, bool check_finite) {
    if (!dst || !dst->cells) return false;
    if (dst->kind == UDT_KIND_FLOAT16) {
        float fv = (float)ld;
        if (!check_finite || (udt_isfinite(fv) && fv >= -65504.0f && fv <= 65504.0f)) {
            uint16_t h = udt_f32_to_f16(fv);
            memcpy(dst->cells, &h, sizeof(h));
            return true;
        }
        return false;
    }
    if (dst->kind == UDT_KIND_FLOAT) {
        float fv = (float)ld;
        if (!check_finite || udt_isfinite(fv)) {
            memcpy(dst->cells, &fv, sizeof(fv));
            return true;
        }
        return false;
    }
    if (dst->kind == UDT_KIND_DOUBLE) {
        double dv = (double)ld;
        if (!check_finite || udt_isfinite(dv)) {
            memcpy(dst->cells, &dv, sizeof(dv));
            return true;
        }
        return false;
    }
    if (dst->kind == UDT_KIND_LDOUBLE) {
        if (!check_finite || udt_isfinite(ld)) {
            size_t cp = (dst->cell_bytes < sizeof(ld)) ? dst->cell_bytes : sizeof(ld);
            memcpy(dst->cells, &ld, cp);
            return true;
        }
        return false;
    }
    return false;
}

static bool bf_store_into_udt(udt_val_t *dst, const udt_bigfloat_t *f) {
    if (f->mant.oom) { dst->oom_error = true; return false; }

    /* Pack into native cell_count==1 representation when representable without overflow */
    bool fits_native = false;
    if (dst->cell_count == 1u) {
        if (f->is_nan || f->is_inf) {
            long double ld = f->is_nan ? NAN : (f->neg ? -INFINITY : INFINITY);
            fits_native = udt_pack_native_ld(dst, ld, false);
        } else if (f->mant.len == 0u) {
            long double ld = f->neg ? -0.0L : 0.0L;
            fits_native = udt_pack_native_ld(dst, ld, true);
        } else if (f->mant.len <= 8u &&
                   ((dst->kind == UDT_KIND_LDOUBLE && f->exp2 > -16380 && f->exp2 < 16300) ||
                    (f->exp2 > -1000 && f->exp2 < 1000))) {
            uint64_t im = 0ULL;
            for (size_t i = 0; i < f->mant.len; i++) {
                im |= ((uint64_t)f->mant.bytes[i]) << (i * 8u);
            }
            long double ld = udt_ldexpl((long double)im, (int)f->exp2);
            if (f->neg) ld = -ld;
            fits_native = udt_pack_native_ld(dst, ld, true);
        }
    }

    if (fits_native) return true;

    size_t need_bytes = 13u + f->mant.len;
    size_t req_cells = (need_bytes + dst->cell_bytes - 1u) / dst->cell_bytes;
    if (req_cells < 2u) req_cells = 2u;
    size_t target_cells = dst->cell_count;
    if (req_cells > target_cells) {
        target_cells = (req_cells > target_cells + 1u) ? req_cells : (target_cells + 1u);
    }
    if (target_cells < 2u) target_cells = 2u;

    if (target_cells > dst->cell_count || !dst->cells) {
        uint8_t *ne = (uint8_t *)udt_xmalloc(target_cells * (size_t)dst->cell_bytes);
        if (!ne) { dst->oom_error = true; return false; }
        if (dst->cells) udt_xfree(dst->cells);
        dst->cells = ne;
        dst->cell_count = target_cells;
    }
    uint8_t *raw = dst->cells;
    memset(raw, 0, udt_total_bytes(dst));
    raw[0] = (uint8_t)((f->neg ? 1u : 0u) | (f->is_nan ? 2u : 0u) | (f->is_inf ? 4u : 0u));
    memcpy(raw + 1u, &f->exp2, sizeof(int64_t));
    uint32_t mlen = (uint32_t)f->mant.len;
    memcpy(raw + 9u, &mlen, sizeof(uint32_t));
    if (mlen > 0u) memcpy(raw + 13u, f->mant.bytes, mlen);
    return true;
}

static void bf_add_sub(udt_bigfloat_t *out, const udt_bigfloat_t *a, const udt_bigfloat_t *b, bool is_sub) {
    bf_init(out);
    udt_bigfloat_t rhs = *b;
    if (is_sub) rhs.neg = !rhs.neg;
    if (a->is_nan || rhs.is_nan) { out->is_nan = true; return; }
    if (a->is_inf && rhs.is_inf) {
        if (a->neg != rhs.neg) { out->is_nan = true; return; }
        out->is_inf = true; out->neg = a->neg; return;
    }
    if (a->is_inf) { out->is_inf = true; out->neg = a->neg; return; }
    if (rhs.is_inf) { out->is_inf = true; out->neg = rhs.neg; return; }
    if (a->mant.len == 0u) {
        if (rhs.mant.len == 0u) { out->neg = a->neg && rhs.neg; return; }
        out->neg = rhs.neg; out->exp2 = rhs.exp2;
        if (bi_resize(&out->mant, rhs.mant.len)) memcpy(out->mant.bytes, rhs.mant.bytes, rhs.mant.len);
        return;
    }
    if (rhs.mant.len == 0u) {
        out->neg = a->neg; out->exp2 = a->exp2;
        if (bi_resize(&out->mant, a->mant.len)) memcpy(out->mant.bytes, a->mant.bytes, a->mant.len);
        return;
    }

    int64_t min_exp = (a->exp2 < rhs.exp2) ? a->exp2 : rhs.exp2;
    int64_t max_bits = (int64_t)((a->mant.len > rhs.mant.len ? a->mant.len : rhs.mant.len) * 8u) + 256;
    if (max_bits < 1024) max_bits = 1024;
    if (max_bits > 16384) max_bits = 16384;
    if (a->exp2 - min_exp > max_bits) min_exp = a->exp2 - max_bits;
    if (rhs.exp2 - min_exp > max_bits) min_exp = rhs.exp2 - max_bits;

    udt_bigint_t ma, mb;
    bi_init(&ma); bi_init(&mb);
    if (a->exp2 >= min_exp) bi_shl_bits(&ma, &a->mant, (size_t)(a->exp2 - min_exp));
    if (rhs.exp2 >= min_exp) bi_shl_bits(&mb, &rhs.mant, (size_t)(rhs.exp2 - min_exp));
    ma.neg = a->neg && (ma.len > 0u);
    mb.neg = rhs.neg && (mb.len > 0u);

    udt_bigint_t sum;
    bi_add(&sum, &ma, &mb);
    out->neg = sum.neg;
    sum.neg = false;
    out->mant = sum;
    out->exp2 = min_exp;
    bi_free(&ma); bi_free(&mb);
}

static void bf_mul(udt_bigfloat_t *out, const udt_bigfloat_t *a, const udt_bigfloat_t *b) {
    bf_init(out);
    if (a->is_nan || b->is_nan) { out->is_nan = true; return; }
    if ((a->is_inf && b->mant.len == 0u) || (b->is_inf && a->mant.len == 0u)) {
        out->is_nan = true; return;
    }
    out->neg = (a->neg != b->neg);
    if (a->is_inf || b->is_inf) { out->is_inf = true; return; }
    if (a->mant.len == 0u || b->mant.len == 0u) return;
    bi_mul(&out->mant, &a->mant, &b->mant);
    out->exp2 = a->exp2 + b->exp2;
}

static void bf_div(udt_bigfloat_t *out, const udt_bigfloat_t *a, const udt_bigfloat_t *b) {
    bf_init(out);
    if (a->is_nan || b->is_nan) { out->is_nan = true; return; }
    out->neg = (a->neg != b->neg);
    if (b->mant.len == 0u && !b->is_inf) {
        if (a->mant.len == 0u && !a->is_inf) out->is_nan = true;
        else out->is_inf = true;
        return;
    }
    if (a->is_inf && b->is_inf) { out->is_nan = true; return; }
    if (a->is_inf) { out->is_inf = true; return; }
    if (b->is_inf || a->mant.len == 0u) return;

    udt_bigint_t num, q;
    bi_shl_bits(&num, &a->mant, 64u);
    bi_divmod(&q, NULL, &num, &b->mant);
    bi_free(&num);
    out->mant = q;
    out->exp2 = a->exp2 - b->exp2 - 64;
}

static int bf_cmp(const udt_bigfloat_t *a, const udt_bigfloat_t *b, bool *unordered) {
    if (a->is_nan || b->is_nan) { if (unordered) *unordered = true; return 0; }
    if (unordered) *unordered = false;
    if (a->mant.len == 0u && !a->is_inf && b->mant.len == 0u && !b->is_inf) return 0;
    if (a->is_inf && b->is_inf) {
        if (a->neg == b->neg) return 0;
        return a->neg ? -1 : 1;
    }
    if (a->is_inf) return a->neg ? -1 : 1;
    if (b->is_inf) return b->neg ? 1 : -1;
    if (a->neg != b->neg) return a->neg ? -1 : 1;

    udt_bigfloat_t diff;
    bf_add_sub(&diff, a, b, true);
    int res = 0;
    if (diff.mant.len > 0u) res = diff.neg ? -1 : 1;
    bf_free(&diff);
    return res;
}

/* ---------------- Public Constructors & Conversions ---------------- */

udt_val_t udt_make_bool(bool val) {
    return udt_make_u64(UDT_KIND_BOOL, val ? 1ULL : 0ULL);
}

udt_val_t udt_make_i64(udt_kind_t kind, int64_t val) {
    udt_val_t v;
    udt_val_init(&v, kind);
    if (v.is_float) {
        udt_bigfloat_t bf;
        bf_from_ld(&bf, (long double)val);
        bf_store_into_udt(&v, &bf);
        bf_free(&bf);
    } else {
        udt_bigint_t bi;
        bi_from_i64(&bi, val);
        bi_store_into_udt(&v, &bi);
        bi_free(&bi);
    }
    return v;
}

udt_val_t udt_make_u64(udt_kind_t kind, uint64_t val) {
    udt_val_t v;
    udt_val_init(&v, kind);
    if (v.is_float) {
        udt_bigfloat_t bf;
        bf_from_ld(&bf, (long double)val);
        bf_store_into_udt(&v, &bf);
        bf_free(&bf);
    } else {
        udt_bigint_t bi;
        bi_from_u64(&bi, val);
        bi_store_into_udt(&v, &bi);
        bi_free(&bi);
    }
    return v;
}

udt_val_t udt_make_f64(udt_kind_t kind, double val) {
    return udt_make_fld(kind, (long double)val);
}

udt_val_t udt_make_fld(udt_kind_t kind, long double val) {
    udt_val_t v;
    udt_val_init(&v, kind);
    if (v.is_float) {
        udt_bigfloat_t bf;
        bf_from_ld(&bf, val);
        bf_store_into_udt(&v, &bf);
        bf_free(&bf);
    } else {
        udt_bigint_t bi;
        bi_from_i64(&bi, (int64_t)val);
        bi_store_into_udt(&v, &bi);
        bi_free(&bi);
    }
    return v;
}

udt_val_t udt_clone(udt_val_t src) {
    udt_val_t dst = src;
    dst.cells = NULL;
    size_t bytes = udt_total_bytes(&src);
    if (bytes > 0u && src.cells) {
        dst.cells = (uint8_t *)udt_xmalloc(bytes);
        if (!dst.cells) {
            dst.oom_error = true;
            dst.cell_count = 0u;
        } else {
            memcpy(dst.cells, src.cells, bytes);
        }
    }
    return dst;
}

udt_val_t udt_cast(udt_kind_t target_kind, udt_val_t src) {
    udt_val_t dst;
    udt_val_init(&dst, target_kind);
    if (dst.is_float) {
        udt_bigfloat_t bf;
        bf_from_udt(&bf, &src);
        bf_store_into_udt(&dst, &bf);
        bf_free(&bf);
    } else if (src.is_float) {
        udt_bigfloat_t bf;
        bf_from_udt(&bf, &src);
        udt_bigint_t bi;
        bf_to_bigint(&bi, &bf);
        bi_store_into_udt(&dst, &bi);
        bi_free(&bi);
        bf_free(&bf);
    } else {
        udt_bigint_t bi;
        bi_from_udt(&bi, &src);
        bi_store_into_udt(&dst, &bi);
        bi_free(&bi);
    }
    return dst;
}

udt_val_t udt_tmp_i64(udt_temp_pool_t *pool, udt_kind_t kind, int64_t val) {
    udt_val_t *p = udt_pool_push(pool, udt_make_i64(kind, val));
    return p ? *p : udt_make_i64(kind, val);
}

udt_val_t udt_tmp_u64(udt_temp_pool_t *pool, udt_kind_t kind, uint64_t val) {
    udt_val_t *p = udt_pool_push(pool, udt_make_u64(kind, val));
    return p ? *p : udt_make_u64(kind, val);
}

udt_val_t udt_tmp_f64(udt_temp_pool_t *pool, udt_kind_t kind, double val) {
    udt_val_t *p = udt_pool_push(pool, udt_make_f64(kind, val));
    return p ? *p : udt_make_f64(kind, val);
}

udt_val_t udt_tmp_fld(udt_temp_pool_t *pool, udt_kind_t kind, long double val) {
    udt_val_t *p = udt_pool_push(pool, udt_make_fld(kind, val));
    return p ? *p : udt_make_fld(kind, val);
}

void udt_init_array(udt_val_t *arr, size_t count, udt_kind_t kind) {
    if (!arr) return;
    for (size_t i = 0; i < count; i++) {
        udt_val_init(&arr[i], kind);
    }
}

void udt_destroy_array(udt_val_t *arr, size_t count) {
    if (!arr) return;
    for (size_t i = 0; i < count; i++) {
        udt_val_destroy(&arr[i]);
    }
}

udt_val_t udt_assign(udt_val_t *dst, udt_val_t src) {
    if (!dst) return src;
    if (dst->cell_bytes == 0u) {
        udt_val_init(dst, src.kind);
    }
    if (dst->cells && dst->cells == src.cells) {
        return *dst;
    }
    if (dst->is_float) {
        udt_bigfloat_t bf;
        bf_from_udt(&bf, &src);
        bf_store_into_udt(dst, &bf);
        bf_free(&bf);
    } else if (src.is_float) {
        udt_bigfloat_t bf;
        bf_from_udt(&bf, &src);
        udt_bigint_t bi;
        bf_to_bigint(&bi, &bf);
        bi_store_into_udt(dst, &bi);
        bi_free(&bi);
        bf_free(&bf);
    } else {
        udt_bigint_t bi;
        bi_from_udt(&bi, &src);
        bi_store_into_udt(dst, &bi);
        bi_free(&bi);
    }
    return *dst;
}

static udt_kind_t udt_promote_kind(udt_val_t a, udt_val_t b) {
    if (a.kind == UDT_KIND_FLOAT128 || b.kind == UDT_KIND_FLOAT128) return UDT_KIND_FLOAT128;
    if (a.kind == UDT_KIND_LDOUBLE || b.kind == UDT_KIND_LDOUBLE) return UDT_KIND_LDOUBLE;
    if (a.kind == UDT_KIND_DOUBLE || b.kind == UDT_KIND_DOUBLE) return UDT_KIND_DOUBLE;
    if (a.kind == UDT_KIND_FLOAT || b.kind == UDT_KIND_FLOAT) return UDT_KIND_FLOAT;
    if (a.kind == UDT_KIND_FLOAT16 || b.kind == UDT_KIND_FLOAT16) return UDT_KIND_FLOAT16;
    if (a.cell_bytes > b.cell_bytes) return a.kind;
    if (b.cell_bytes > a.cell_bytes) return b.kind;
    if (!a.is_signed) return a.kind;
    if (!b.is_signed) return b.kind;
    return a.kind;
}

static udt_val_t udt_bin_op(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b, char op) {
    udt_kind_t res_kind = udt_promote_kind(a, b);
    udt_val_t res;
    udt_val_init(&res, res_kind);
    /* Preserve larger cell_count if either operand already expanded */
    if (a.cell_bytes == res.cell_bytes && a.cell_count > res.cell_count) {
        uint8_t *ne = (uint8_t *)udt_xmalloc(a.cell_count * res.cell_bytes);
        if (ne) { memset(ne, 0, a.cell_count * res.cell_bytes); if (res.cells) udt_xfree(res.cells); res.cells = ne; res.cell_count = a.cell_count; }
    } else if (b.cell_bytes == res.cell_bytes && b.cell_count > res.cell_count) {
        uint8_t *ne = (uint8_t *)udt_xmalloc(b.cell_count * res.cell_bytes);
        if (ne) { memset(ne, 0, b.cell_count * res.cell_bytes); if (res.cells) udt_xfree(res.cells); res.cells = ne; res.cell_count = b.cell_count; }
    }

    if (res.is_float) {
        udt_bigfloat_t fa, fb, fr;
        bf_from_udt(&fa, &a);
        bf_from_udt(&fb, &b);
        if (op == '+') bf_add_sub(&fr, &fa, &fb, false);
        else if (op == '-') bf_add_sub(&fr, &fa, &fb, true);
        else if (op == '*') bf_mul(&fr, &fa, &fb);
        else bf_div(&fr, &fa, &fb);
        bf_store_into_udt(&res, &fr);
        bf_free(&fa); bf_free(&fb); bf_free(&fr);
    } else {
        udt_bigint_t ba, bb, br;
        bi_from_udt(&ba, &a);
        bi_from_udt(&bb, &b);
        bi_init(&br);
        if (op == '+') bi_add(&br, &ba, &bb);
        else if (op == '-') bi_sub(&br, &ba, &bb);
        else if (op == '*') bi_mul(&br, &ba, &bb);
        else if (op == '/') {
            if (bb.len == 0u && !bb.oom) { res.div_zero_error = true; }
            else { bi_divmod(&br, NULL, &ba, &bb); }
        } else if (op == '%') {
            if (bb.len == 0u && !bb.oom) { res.div_zero_error = true; }
            else { bi_divmod(NULL, &br, &ba, &bb); }
        }
        if (!res.div_zero_error) bi_store_into_udt(&res, &br);
        bi_free(&ba); bi_free(&bb); bi_free(&br);
    }

    if (pool) {
        udt_val_t *p = udt_pool_push(pool, res);
        if (p) return *p;
    }
    return res;
}

udt_val_t udt_add(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b) { return udt_bin_op(pool, a, b, '+'); }
udt_val_t udt_sub(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b) { return udt_bin_op(pool, a, b, '-'); }
udt_val_t udt_mul(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b) { return udt_bin_op(pool, a, b, '*'); }
udt_val_t udt_div(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b) { return udt_bin_op(pool, a, b, '/'); }
udt_val_t udt_mod(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b) { return udt_bin_op(pool, a, b, '%'); }

static udt_val_t udt_bitwise_op(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b, char op) {
    udt_kind_t res_kind = udt_promote_kind(a, b);
    udt_val_t res;
    udt_val_init(&res, res_kind);
    if (a.oom_error || b.oom_error || !a.cells || !b.cells || !res.cells) {
        res.oom_error = true;
        return res;
    }
    size_t na = udt_total_bytes(&a), nb = udt_total_bytes(&b);
    size_t n = (na > nb) ? na : nb;
    size_t req_cells = (n + res.cell_bytes - 1u) / res.cell_bytes;
    if (req_cells > 1u) {
        uint8_t *ne = (uint8_t *)udt_xmalloc(req_cells * res.cell_bytes);
        if (!ne) { res.oom_error = true; return res; }
        if (res.cells) udt_xfree(res.cells);
        res.cells = ne;
        res.cell_count = req_cells;
    }
    size_t tot = udt_total_bytes(&res);
    uint8_t *dst = udt_data_mut(&res);
    const uint8_t *ra = udt_data_const(&a);
    const uint8_t *rb = udt_data_const(&b);
    uint8_t sa = (a.is_signed && na > 0u && (ra[na - 1u] & 0x80u)) ? 0xFFu : 0x00u;
    uint8_t sb = (b.is_signed && nb > 0u && (rb[nb - 1u] & 0x80u)) ? 0xFFu : 0x00u;
    for (size_t i = 0; i < tot; i++) {
        uint8_t av = (i < na) ? ra[i] : sa;
        uint8_t bv = (i < nb) ? rb[i] : sb;
        if (op == '&') dst[i] = av & bv;
        else if (op == '|') dst[i] = av | bv;
        else dst[i] = av ^ bv;
    }
    if (pool) {
        udt_val_t *p = udt_pool_push(pool, res);
        if (p) return *p;
    }
    return res;
}

udt_val_t udt_bit_and(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b) { return udt_bitwise_op(pool, a, b, '&'); }
udt_val_t udt_bit_or(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b) { return udt_bitwise_op(pool, a, b, '|'); }
udt_val_t udt_bit_xor(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b) { return udt_bitwise_op(pool, a, b, '^'); }

udt_val_t udt_shl(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b) {
    uint64_t sh = 0ULL;
    (void)udt_to_u64_checked(b, &sh);
    udt_val_t res;
    udt_val_init(&res, a.kind);
    udt_bigint_t ba, br;
    bi_from_udt(&ba, &a);
    bi_shl_bits(&br, &ba, (size_t)sh);
    bi_store_into_udt(&res, &br);
    bi_free(&ba); bi_free(&br);
    if (pool) {
        udt_val_t *p = udt_pool_push(pool, res);
        if (p) return *p;
    }
    return res;
}

udt_val_t udt_shr(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b) {
    uint64_t sh = 0ULL;
    udt_val_t res;
    udt_val_init(&res, a.kind);
    if (!udt_to_u64_checked(b, &sh) || a.oom_error || !a.cells) {
        res.oom_error = true;
        return res;
    }
    udt_bigint_t ba, br;
    bi_from_udt(&ba, &a);
    if (ba.neg) {
        /* Arithmetic right shift for negative two's-complement: floor(a / 2^sh) = -((|a| - 1) >> sh) - 1 */
        udt_bigint_t one, mag_m1, q, res_neg;
        bi_from_u64(&one, 1ULL);
        bi_init(&mag_m1);
        bi_init(&q);
        bi_init(&res_neg);
        ba.neg = false;
        bi_sub_abs(&mag_m1, &ba, &one);
        bi_shr_bits(&q, &mag_m1, (size_t)sh);
        bi_add_abs(&res_neg, &q, &one);
        res_neg.neg = true;
        bi_store_into_udt(&res, &res_neg);
        bi_free(&one); bi_free(&mag_m1); bi_free(&q); bi_free(&res_neg);
    } else {
        bi_shr_bits(&br, &ba, (size_t)sh);
        bi_store_into_udt(&res, &br);
        bi_free(&br);
    }
    bi_free(&ba);
    if (pool) {
        udt_val_t *p = udt_pool_push(pool, res);
        if (p) return *p;
    }
    return res;
}

udt_val_t udt_neg(udt_temp_pool_t *pool, udt_val_t a) {
    if (a.is_float) {
        udt_val_t res;
        udt_val_init(&res, a.kind);
        udt_bigfloat_t bf;
        bf_from_udt(&bf, &a);
        bf.neg = !bf.neg;
        bf_store_into_udt(&res, &bf);
        bf_free(&bf);
        if (pool) {
            udt_val_t *p = udt_pool_push(pool, res);
            if (p) return *p;
        }
        return res;
    }
    udt_kind_t k = (!a.is_float && a.cell_bytes < 4u) ? UDT_KIND_INT : a.kind;
    udt_val_t zero = udt_make_i64(k, 0);
    udt_val_t promoted = (k != a.kind) ? udt_cast(k, a) : a;
    udt_val_t res = udt_bin_op(pool, zero, promoted, '-');
    if (k != a.kind) udt_val_destroy(&promoted);
    udt_val_destroy(&zero);
    return res;
}

udt_val_t udt_pos(udt_temp_pool_t *pool, udt_val_t a) {
    udt_val_t res = udt_clone(a);
    if (pool) {
        udt_val_t *p = udt_pool_push(pool, res);
        if (p) return *p;
    }
    return res;
}

udt_val_t udt_bit_not(udt_temp_pool_t *pool, udt_val_t a) {
    udt_val_t res = udt_clone(a);
    uint8_t *raw = udt_data_mut(&res);
    size_t n = udt_total_bytes(&res);
    if (!raw || res.oom_error) { res.oom_error = true; return res; }
    for (size_t i = 0; i < n; i++) raw[i] = (uint8_t)(~raw[i]);
    if (pool) {
        udt_val_t *p = udt_pool_push(pool, res);
        if (p) return *p;
    }
    return res;
}

bool udt_to_bool(udt_val_t a) {
    if (a.oom_error || !a.cells) return false;
    if (a.is_float) {
        udt_bigfloat_t bf;
        bf_from_udt(&bf, &a);
        bool r = bf.is_nan || bf.is_inf || (bf.mant.len > 0u);
        bf_free(&bf);
        return r;
    }
    const uint8_t *raw = udt_data_const(&a);
    size_t n = udt_total_bytes(&a);
    for (size_t i = 0; i < n; i++) {
        if (raw[i] != 0u) return true;
    }
    return false;
}

bool udt_not(udt_val_t a) {
    return !udt_to_bool(a);
}

udt_val_t udt_pre_inc(udt_val_t *v) {
    udt_val_t one = udt_make_i64(v->kind, 1);
    udt_add_assign(v, one);
    udt_val_destroy(&one);
    return *v;
}

udt_val_t udt_post_inc(udt_temp_pool_t *pool, udt_val_t *v) {
    udt_val_t old = udt_clone(*v);
    udt_pre_inc(v);
    if (pool) {
        udt_val_t *p = udt_pool_push(pool, old);
        if (p) return *p;
    }
    return old;
}

udt_val_t udt_pre_dec(udt_val_t *v) {
    udt_val_t one = udt_make_i64(v->kind, 1);
    udt_sub_assign(v, one);
    udt_val_destroy(&one);
    return *v;
}

udt_val_t udt_post_dec(udt_temp_pool_t *pool, udt_val_t *v) {
    udt_val_t old = udt_clone(*v);
    udt_pre_dec(v);
    if (pool) {
        udt_val_t *p = udt_pool_push(pool, old);
        if (p) return *p;
    }
    return old;
}

static udt_val_t udt_compound_arith(udt_val_t *dst, udt_val_t rhs, char op) {
    if (!dst) return rhs;
    if (dst->is_float || rhs.is_float) {
        udt_bigfloat_t fa, fb, fr;
        bf_from_udt(&fa, dst);
        bf_from_udt(&fb, &rhs);
        if (op == '+') bf_add_sub(&fr, &fa, &fb, false);
        else if (op == '-') bf_add_sub(&fr, &fa, &fb, true);
        else if (op == '*') bf_mul(&fr, &fa, &fb);
        else bf_div(&fr, &fa, &fb);
        bf_store_into_udt(dst, &fr);
        bf_free(&fa); bf_free(&fb); bf_free(&fr);
    } else {
        udt_bigint_t ba, bb, br;
        bi_from_udt(&ba, dst);
        bi_from_udt(&bb, &rhs);
        bi_init(&br);
        if (op == '+') bi_add(&br, &ba, &bb);
        else if (op == '-') bi_sub(&br, &ba, &bb);
        else if (op == '*') bi_mul(&br, &ba, &bb);
        else if (op == '/') {
            if (bb.len == 0u) { bi_free(&ba); bi_free(&bb); bi_free(&br); return *dst; }
            bi_divmod(&br, NULL, &ba, &bb);
        } else if (op == '%') {
            if (bb.len == 0u) { bi_free(&ba); bi_free(&bb); bi_free(&br); return *dst; }
            bi_divmod(NULL, &br, &ba, &bb);
        }
        bi_store_into_udt(dst, &br);
        bi_free(&ba); bi_free(&bb); bi_free(&br);
    }
    return *dst;
}

udt_val_t udt_add_assign(udt_val_t *dst, udt_val_t rhs) { return udt_compound_arith(dst, rhs, '+'); }
udt_val_t udt_sub_assign(udt_val_t *dst, udt_val_t rhs) { return udt_compound_arith(dst, rhs, '-'); }
udt_val_t udt_mul_assign(udt_val_t *dst, udt_val_t rhs) { return udt_compound_arith(dst, rhs, '*'); }
udt_val_t udt_div_assign(udt_val_t *dst, udt_val_t rhs) { return udt_compound_arith(dst, rhs, '/'); }
udt_val_t udt_mod_assign(udt_val_t *dst, udt_val_t rhs) { return udt_compound_arith(dst, rhs, '%'); }

udt_val_t udt_and_assign(udt_val_t *dst, udt_val_t rhs) {
    udt_val_t r = udt_bitwise_op(NULL, *dst, rhs, '&');
    udt_assign(dst, r);
    udt_val_destroy(&r);
    return *dst;
}

udt_val_t udt_or_assign(udt_val_t *dst, udt_val_t rhs) {
    udt_val_t r = udt_bitwise_op(NULL, *dst, rhs, '|');
    udt_assign(dst, r);
    udt_val_destroy(&r);
    return *dst;
}

udt_val_t udt_xor_assign(udt_val_t *dst, udt_val_t rhs) {
    udt_val_t r = udt_bitwise_op(NULL, *dst, rhs, '^');
    udt_assign(dst, r);
    udt_val_destroy(&r);
    return *dst;
}

udt_val_t udt_shl_assign(udt_val_t *dst, udt_val_t rhs) {
    udt_val_t r = udt_shl(NULL, *dst, rhs);
    udt_assign(dst, r);
    udt_val_destroy(&r);
    return *dst;
}

udt_val_t udt_shr_assign(udt_val_t *dst, udt_val_t rhs) {
    udt_val_t r = udt_shr(NULL, *dst, rhs);
    udt_assign(dst, r);
    udt_val_destroy(&r);
    return *dst;
}

static int udt_cmp_impl(udt_val_t a, udt_val_t b, bool *unordered) {
    if (a.is_float || b.is_float) {
        udt_bigfloat_t fa, fb;
        bf_from_udt(&fa, &a);
        bf_from_udt(&fb, &b);
        int c = bf_cmp(&fa, &fb, unordered);
        bf_free(&fa); bf_free(&fb);
        return c;
    }
    if (unordered) *unordered = false;
    udt_bigint_t ba, bb;
    bi_from_udt(&ba, &a);
    bi_from_udt(&bb, &b);
    int c = bi_cmp(&ba, &bb);
    bi_free(&ba); bi_free(&bb);
    return c;
}

bool udt_eq(udt_val_t a, udt_val_t b) { bool u = false; int c = udt_cmp_impl(a, b, &u); return !u && c == 0; }
bool udt_ne(udt_val_t a, udt_val_t b) { bool u = false; int c = udt_cmp_impl(a, b, &u); return u || c != 0; }
bool udt_lt(udt_val_t a, udt_val_t b) { bool u = false; int c = udt_cmp_impl(a, b, &u); return !u && c < 0; }
bool udt_le(udt_val_t a, udt_val_t b) { bool u = false; int c = udt_cmp_impl(a, b, &u); return !u && c <= 0; }
bool udt_gt(udt_val_t a, udt_val_t b) { bool u = false; int c = udt_cmp_impl(a, b, &u); return !u && c > 0; }
bool udt_ge(udt_val_t a, udt_val_t b) { bool u = false; int c = udt_cmp_impl(a, b, &u); return !u && c >= 0; }

bool udt_to_u64_checked(udt_val_t v, uint64_t *out) {
    udt_bigint_t bi;
    bi_from_udt(&bi, &v);
    if (bi.oom || bi.neg || bi.len > 8u) { bi_free(&bi); return false; }
    uint64_t r = 0ULL;
    for (size_t i = 0; i < bi.len; i++) r |= ((uint64_t)bi.bytes[i]) << (i * 8u);
    bi_free(&bi);
    if (out) *out = r;
    return true;
}

bool udt_to_i64_checked(udt_val_t v, int64_t *out) {
    udt_bigint_t bi;
    bi_from_udt(&bi, &v);
    if (bi.oom || bi.len > 8u) { bi_free(&bi); return false; }
    uint64_t mag = 0ULL;
    for (size_t i = 0; i < bi.len; i++) mag |= ((uint64_t)bi.bytes[i]) << (i * 8u);
    if (!bi.neg && mag > (uint64_t)INT64_MAX) { bi_free(&bi); return false; }
    if (bi.neg && mag > (uint64_t)INT64_MAX + 1ULL) { bi_free(&bi); return false; }
    int64_t r = bi.neg ? (-(int64_t)(mag - 1ULL) - 1LL) : (int64_t)mag;
    bi_free(&bi);
    if (out) *out = r;
    return true;
}

bool udt_to_size_checked(udt_val_t v, size_t *out) {
    uint64_t r = 0ULL;
    if (!udt_to_u64_checked(v, &r) || r > (uint64_t)SIZE_MAX) return false;
    if (out) *out = (size_t)r;
    return true;
}

int64_t udt_to_i64_abi(udt_val_t v) {
    if (v.oom_error || !v.cells) return 0;
    int64_t r = 0;
    if (udt_to_i64_checked(v, &r)) return r;
    const uint8_t *raw = udt_data_const(&v);
    size_t n = udt_total_bytes(&v);
    uint64_t lo = 0ULL;
    for (size_t i = 0; i < (n < 8u ? n : 8u); i++) lo |= ((uint64_t)raw[i]) << (i * 8u);
    return (int64_t)lo;
}

uint64_t udt_to_u64_abi(udt_val_t v) {
    if (v.oom_error || !v.cells) return 0ULL;
    uint64_t r = 0;
    if (udt_to_u64_checked(v, &r)) return r;
    const uint8_t *raw = udt_data_const(&v);
    size_t n = udt_total_bytes(&v);
    uint64_t lo = 0ULL;
    for (size_t i = 0; i < (n < 8u ? n : 8u); i++) lo |= ((uint64_t)raw[i]) << (i * 8u);
    return lo;
}

long double udt_to_fld_abi(udt_val_t v) {
    if (!v.is_float) return (long double)udt_to_i64_abi(v);
    if (v.cell_count == 1u) {
        if (v.kind == UDT_KIND_FLOAT16) {
            uint16_t h = 0u; memcpy(&h, v.cells, sizeof(h)); return (long double)udt_f16_to_f32(h);
        } else if (v.kind == UDT_KIND_FLOAT) {
            float fv = 0.0f; memcpy(&fv, v.cells, sizeof(fv)); return (long double)fv;
        } else if (v.kind == UDT_KIND_DOUBLE) {
            double dv = 0.0; memcpy(&dv, v.cells, sizeof(dv)); return (long double)dv;
        } else if (v.kind == UDT_KIND_LDOUBLE) {
            long double lv = 0.0L;
            size_t cp = (v.cell_bytes < sizeof(lv)) ? v.cell_bytes : sizeof(lv);
            memcpy(&lv, v.cells, cp);
            return lv;
        }
    }
    udt_bigfloat_t bf;
    bf_from_udt(&bf, &v);
    if (bf.is_nan) { bf_free(&bf); return NAN; }
    if (bf.is_inf) { bool neg = bf.neg; bf_free(&bf); return neg ? -INFINITY : INFINITY; }
    if (bf.mant.len == 0u) { bool neg = bf.neg; bf_free(&bf); return neg ? -0.0L : 0.0L; }
    uint64_t top = 0ULL;
    size_t shift_bytes = (bf.mant.len > 8u) ? (bf.mant.len - 8u) : 0u;
    for (size_t i = shift_bytes; i < bf.mant.len; i++) {
        top |= ((uint64_t)bf.mant.bytes[i]) << ((i - shift_bytes) * 8u);
    }
    long double r = udt_ldexpl((long double)top, (int)(bf.exp2 + (int64_t)shift_bytes * 8LL));
    if (bf.neg) r = -r;
    bf_free(&bf);
    return r;
}

double udt_to_f64_abi(udt_val_t v) {
    return (double)udt_to_fld_abi(v);
}

static void bi_pow10(udt_bigint_t *out, uint32_t exp10) {
    bi_from_u64(out, 1ULL);
    if (exp10 == 0u) return;
    udt_bigint_t base, tmp;
    bi_from_u64(&base, 10ULL);
    while (exp10 > 0u && !out->oom && !base.oom) {
        if (exp10 & 1u) {
            bi_init(&tmp);
            bi_mul(&tmp, out, &base);
            bi_free(out);
            *out = tmp;
        }
        exp10 >>= 1u;
        if (exp10 > 0u) {
            bi_init(&tmp);
            bi_mul(&tmp, &base, &base);
            bi_free(&base);
            base = tmp;
        }
    }
    bi_free(&base);
}

static size_t bi_bit_length(const udt_bigint_t *a) {
    if (!a || a->len == 0u) return 0u;
    uint8_t top = a->bytes[a->len - 1u];
    size_t bits = (a->len - 1u) * 8u;
    while (top) { bits++; top >>= 1u; }
    return bits;
}

static size_t bf_to_dec_str(const udt_bigfloat_t *bf, char *buf, size_t cap) {
    if (bf->is_nan) { snprintf(buf, cap, "nan"); return strlen(buf); }
    if (bf->is_inf) { snprintf(buf, cap, "%sinf", bf->neg ? "-" : ""); return strlen(buf); }
    if (bf->mant.len == 0u) { snprintf(buf, cap, "%s0.0", bf->neg ? "-" : ""); return strlen(buf); }

    int64_t msb_exp2_top = bf->exp2 + (int64_t)bi_bit_length(&bf->mant) - 1;
    if (bf->exp2 >= 0 && msb_exp2_top <= 2048) {
        udt_bigint_t whole;
        bi_shl_bits(&whole, &bf->mant, (size_t)bf->exp2);
        whole.neg = bf->neg && (whole.len > 0u);
        size_t pos = bi_to_dec(&whole, buf, cap);
        bi_free(&whole);
        if (pos + 2u < cap) {
            buf[pos++] = '.';
            buf[pos++] = '0';
            buf[pos] = '\0';
        }
        return pos;
    }

    if (bf->exp2 < 0 && bf->exp2 >= -16384) {
        size_t shift = (size_t)(-bf->exp2);
        udt_bigint_t whole, shifted_whole, rem, ten, prod, dig;
        bi_shr_bits(&whole, &bf->mant, shift);
        bi_shl_bits(&shifted_whole, &whole, shift);
        bi_sub(&rem, &bf->mant, &shifted_whole);
        bi_free(&shifted_whole);

        bool whole_zero = (whole.len == 0u);
        size_t max_frac = whole_zero ? 256u : 64u;
        char *fdigits = (char *)udt_xmalloc(max_frac + 1u);
        if (!fdigits) {
            bi_free(&whole); bi_free(&rem);
            snprintf(buf, cap, "<OOM>");
            return strlen(buf);
        }
        size_t flen = 0u, sig_digits = 0u;
        bool seen_nonzero = !whole_zero;
        bi_from_u64(&ten, 10ULL);
        for (size_t i = 0u; i < max_frac && rem.len > 0u; i++) {
            bi_init(&prod);
            bi_mul(&prod, &rem, &ten);
            bi_free(&rem);
            bi_shr_bits(&dig, &prod, shift);
            uint8_t d = (dig.len > 0u) ? dig.bytes[0] : 0u;
            if (d > 9u) d = 9u;
            fdigits[flen++] = (char)('0' + d);
            if (d != 0u) seen_nonzero = true;
            if (seen_nonzero) {
                sig_digits++;
                if (whole_zero && sig_digits >= 24u) {
                    bi_shl_bits(&shifted_whole, &dig, shift);
                    bi_sub(&rem, &prod, &shifted_whole);
                    bi_free(&prod); bi_free(&dig); bi_free(&shifted_whole);
                    break;
                }
            }
            bi_shl_bits(&shifted_whole, &dig, shift);
            bi_sub(&rem, &prod, &shifted_whole);
            bi_free(&prod);
            bi_free(&dig);
            bi_free(&shifted_whole);
        }
        bi_free(&ten);
        bi_free(&rem);

        while (flen > 1u && fdigits[flen - 1u] == '0') flen--;
        if (flen == 0u) fdigits[flen++] = '0';

        /* If whole == 0 and leading zeros exceed 16, format as scientific notation (e.g. 1e-30) */
        if (whole_zero) {
            size_t lead_z = 0u;
            while (lead_z < flen && fdigits[lead_z] == '0') lead_z++;
            if (lead_z < flen && lead_z >= 12u) {
                size_t pos = 0u;
                if (bf->neg && pos + 1u < cap) buf[pos++] = '-';
                if (pos + 1u < cap) buf[pos++] = fdigits[lead_z];
                if (pos + 1u < cap) buf[pos++] = '.';
                if (lead_z + 1u < flen) {
                    for (size_t i = lead_z + 1u; i < flen && pos + 1u < cap; i++) buf[pos++] = fdigits[i];
                } else if (pos + 1u < cap) {
                    buf[pos++] = '0';
                }
                snprintf(buf + pos, (pos < cap) ? (cap - pos) : 0u, "e-%u", (unsigned)(lead_z + 1u));
                udt_xfree(fdigits);
                bi_free(&whole);
                return strlen(buf);
            }
        }

        size_t pos = 0u;
        if (bf->neg && pos + 1u < cap) buf[pos++] = '-';
        pos += bi_to_dec(&whole, buf + pos, (pos < cap) ? (cap - pos) : 0u);
        bi_free(&whole);
        if (pos + 1u < cap) buf[pos++] = '.';
        for (size_t i = 0u; i < flen && pos + 1u < cap; i++) {
            buf[pos++] = fdigits[i];
        }
        if (cap > 0u) buf[(pos < cap) ? pos : (cap - 1u)] = '\0';
        udt_xfree(fdigits);
        return pos;
    }

    /* Hyper-large / hyper-small float (|exp2| > 16384): base-10 scientific notation when |exp10| <= 30000 */
    int64_t msb_exp2 = bf->exp2 + (int64_t)bi_bit_length(&bf->mant) - 1;
    int64_t approx_exp10 = (msb_exp2 >= 0)
        ? ((msb_exp2 * 30103LL) / 100000LL)
        : (-(((-msb_exp2) * 30103LL + 99999LL) / 100000LL));
    if (approx_exp10 <= 30000 && approx_exp10 >= -30000) {
        int64_t target_exp10 = approx_exp10 - 23;
        udt_bigint_t p10, scaled, shifted;
        bi_init(&p10); bi_init(&scaled); bi_init(&shifted);
        if (target_exp10 < 0) {
            bi_pow10(&p10, (uint32_t)(-target_exp10));
            bi_mul(&scaled, &bf->mant, &p10);
            if (bf->exp2 >= 0) bi_shl_bits(&shifted, &scaled, (size_t)bf->exp2);
            else bi_shr_bits(&shifted, &scaled, (size_t)(-bf->exp2));
        } else {
            bi_pow10(&p10, (uint32_t)target_exp10);
            if (bf->exp2 >= 0) bi_shl_bits(&shifted, &bf->mant, (size_t)bf->exp2);
            else bi_shr_bits(&shifted, &bf->mant, (size_t)(-bf->exp2));
            bi_divmod(&scaled, NULL, &shifted, &p10);
            bi_free(&shifted);
            shifted = scaled;
            bi_init(&scaled);
        }
        bi_free(&p10); bi_free(&scaled);
        if (!shifted.oom && shifted.len > 0u) {
            size_t dcap = shifted.len * 3u + 16u;
            char *dstr = (char *)udt_xmalloc(dcap);
            if (dstr) {
                size_t dlen = bi_to_dec(&shifted, dstr, dcap);
                if (dlen > 0u) {
                    int64_t sci_exp = target_exp10 + (int64_t)dlen - 1;
                    size_t end = dlen;
                    while (end > 2u && dstr[end - 1u] == '0') end--;
                    size_t pos = 0u;
                    if (bf->neg && pos + 1u < cap) buf[pos++] = '-';
                    if (pos + 1u < cap) buf[pos++] = dstr[0];
                    if (pos + 1u < cap) buf[pos++] = '.';
                    if (end > 1u) {
                        for (size_t i = 1u; i < end && i < 25u && pos + 1u < cap; i++) buf[pos++] = dstr[i];
                    } else if (pos + 1u < cap) {
                        buf[pos++] = '0';
                    }
                    snprintf(buf + pos, (pos < cap) ? (cap - pos) : 0u, "e%+lld", (long long)sci_exp);
                    udt_xfree(dstr);
                    bi_free(&shifted);
                    return strlen(buf);
                }
                udt_xfree(dstr);
            }
        }
        bi_free(&shifted);
    }

    size_t mcap = bf->mant.len * 3u + 8u;
    char *mstr = (char *)udt_xmalloc(mcap);
    if (mstr) {
        bi_to_dec(&bf->mant, mstr, mcap);
        snprintf(buf, cap, "%s%s * 2^%lld", bf->neg ? "-" : "", mstr, (long long)bf->exp2);
        udt_xfree(mstr);
    } else {
        snprintf(buf, cap, "<OOM>");
    }
    return strlen(buf);
}

size_t udt_to_dec_str(udt_val_t v, char *buf, size_t cap) {
    if (!buf || cap == 0u) {
        size_t tmp_cap = (size_t)v.cell_count * (size_t)v.cell_bytes * 4u + 320u;
        if (v.is_float) {
            udt_bigfloat_t bf_est;
            bf_from_udt(&bf_est, &v);
            if (bf_est.exp2 > 0 && bf_est.exp2 <= 16384) {
                tmp_cap += (size_t)bf_est.exp2 / 3u + 64u;
            }
            bf_free(&bf_est);
        }
        char *tmp = (char *)udt_xmalloc(tmp_cap);
        if (!tmp) return 0u;
        size_t len = udt_to_dec_str(v, tmp, tmp_cap);
        udt_xfree(tmp);
        return len;
    }
    if (!v.is_float) {
        udt_bigint_t bi;
        bi_from_udt(&bi, &v);
        size_t n = bi_to_dec(&bi, buf, cap);
        bi_free(&bi);
        return n;
    }
    udt_bigfloat_t bf;
    bf_from_udt(&bf, &v);
    size_t n = bf_to_dec_str(&bf, buf, cap);
    bf_free(&bf);
    return n;
}

static bool udt_ci_eq(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a >= 'A' && *a <= 'Z' ? (char)(*a + ('a' - 'A')) : *a;
        char cb = *b >= 'A' && *b <= 'Z' ? (char)(*b + ('a' - 'A')) : *b;
        if (ca != cb) return false;
        a++; b++;
    }
    return *a == '\0' && *b == '\0';
}

static udt_val_t udt_parse_radix_int(udt_val_t *res, bool neg, const char *p, uint64_t base) {
    udt_bigint_t acc, rad, dig, prod, sum;
    bi_init(&acc);
    bi_from_u64(&rad, base);
    bi_init(&dig);
    size_t count = 0u;
    while (*p) {
        uint64_t dv = 99ULL;
        if (*p >= '0' && *p <= '9') dv = (uint64_t)(*p - '0');
        else if (*p >= 'a' && *p <= 'f') dv = (uint64_t)(*p - 'a' + 10);
        else if (*p >= 'A' && *p <= 'F') dv = (uint64_t)(*p - 'A' + 10);
        if (dv >= base) break;
        bi_init(&prod); bi_mul(&prod, &acc, &rad); bi_free(&acc); acc = prod;
        bi_free(&dig); bi_from_u64(&dig, dv);
        bi_init(&sum); bi_add(&sum, &acc, &dig); bi_free(&acc); acc = sum;
        if (acc.oom) break;
        count++;
        p++;
    }
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (count == 0u || *p != '\0') {
        bi_free(&acc); bi_free(&rad); bi_free(&dig);
        res->parse_error = true;
        res->oom_error = true;
        return *res;
    }
    if (neg && acc.len > 0u) acc.neg = true;
    if (res->is_float) {
        udt_bigfloat_t bf; bf_init(&bf); bf.neg = acc.neg; acc.neg = false; bf.mant = acc; bf.exp2 = 0;
        bf_store_into_udt(res, &bf); bf_free(&bf);
    } else {
        bi_store_into_udt(res, &acc);
        bi_free(&acc);
    }
    bi_free(&rad); bi_free(&dig);
    return *res;
}

udt_val_t udt_from_dec_str(udt_kind_t kind, const char *str) {
    udt_val_t res;
    udt_val_init(&res, kind);
    if (!str || !*str || res.oom_error) {
        res.parse_error = true;
        res.oom_error = true;
        return res;
    }
    const char *p = str;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (udt_ci_eq(p, "true")) return udt_make_u64(kind, 1ULL);
    if (udt_ci_eq(p, "false")) return udt_make_u64(kind, 0ULL);

    bool neg = false;
    if (*p == '-') { neg = true; p++; }
    else if (*p == '+') { p++; }

    if (udt_ci_eq(p, "nan")) {
        if (res.is_float) {
            udt_bigfloat_t bf; bf_init(&bf); bf.is_nan = true; bf.neg = neg;
            bf_store_into_udt(&res, &bf); bf_free(&bf);
        } else {
            res.parse_error = true; res.oom_error = true;
        }
        return res;
    }
    if (udt_ci_eq(p, "inf") || udt_ci_eq(p, "infinity")) {
        if (res.is_float) {
            udt_bigfloat_t bf; bf_init(&bf); bf.is_inf = true; bf.neg = neg;
            bf_store_into_udt(&res, &bf); bf_free(&bf);
        } else {
            res.parse_error = true; res.oom_error = true;
        }
        return res;
    }

    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        return udt_parse_radix_int(&res, neg, p + 2, 16ULL);
    }
    if (p[0] == '0' && (p[1] == 'b' || p[1] == 'B')) {
        return udt_parse_radix_int(&res, neg, p + 2, 2ULL);
    }
    if (p[0] == '0' && (p[1] == 'o' || p[1] == 'O')) {
        return udt_parse_radix_int(&res, neg, p + 2, 8ULL);
    }
    if (!res.is_float && p[0] == '0' && p[1] >= '0' && p[1] <= '7') {
        const char *q = p + 1;
        bool oct_only = true;
        while (*q && *q != ' ' && *q != '\t' && *q != '\n' && *q != '\r') {
            if (*q < '0' || *q > '7') { oct_only = false; break; }
            q++;
        }
        if (oct_only) {
            return udt_parse_radix_int(&res, neg, p, 8ULL);
        }
    }

    if (!((*p >= '0' && *p <= '9') || (*p == '.' && p[1] >= '0' && p[1] <= '9'))) {
        res.parse_error = true;
        res.oom_error = true;
        return res;
    }

    udt_bigint_t acc, ten, dig, prod, sum;
    bi_init(&acc);
    bi_from_u64(&ten, 10ULL);
    bi_init(&dig);
    int64_t frac_digits = 0;
    while (*p >= '0' && *p <= '9') {
        bi_init(&prod); bi_mul(&prod, &acc, &ten); bi_free(&acc); acc = prod;
        bi_free(&dig); bi_from_u64(&dig, (uint64_t)(*p - '0'));
        bi_init(&sum); bi_add(&sum, &acc, &dig); bi_free(&acc); acc = sum;
        if (acc.oom) break;
        p++;
    }
    if (*p == '.') {
        p++;
        while (*p >= '0' && *p <= '9') {
            bi_init(&prod); bi_mul(&prod, &acc, &ten); bi_free(&acc); acc = prod;
            bi_free(&dig); bi_from_u64(&dig, (uint64_t)(*p - '0'));
            bi_init(&sum); bi_add(&sum, &acc, &dig); bi_free(&acc); acc = sum;
            if (acc.oom) break;
            frac_digits++;
            p++;
        }
    }
    int64_t exp10 = -frac_digits;
    if (*p == 'e' || *p == 'E') {
        p++;
        bool eneg = false;
        if (*p == '-') { eneg = true; p++; }
        else if (*p == '+') { p++; }
        if (*p < '0' || *p > '9') {
            bi_free(&acc); bi_free(&ten); bi_free(&dig);
            res.parse_error = true;
            res.oom_error = true;
            return res;
        }
        int64_t ev = 0;
        while (*p >= '0' && *p <= '9') {
            if (ev < 1000000LL) ev = ev * 10LL + (*p - '0');
            p++;
        }
        exp10 += eneg ? -ev : ev;
    }

    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p != '\0') {
        bi_free(&acc); bi_free(&ten); bi_free(&dig);
        res.parse_error = true;
        res.oom_error = true;
        return res;
    }

    if (!res.is_float) {
        if (exp10 > 0) {
            udt_bigint_t p10, scaled;
            bi_pow10(&p10, (uint32_t)(exp10 > 100000 ? 100000 : exp10));
            bi_init(&scaled);
            bi_mul(&scaled, &acc, &p10);
            bi_free(&acc); bi_free(&p10);
            acc = scaled;
        } else if (exp10 < 0) {
            udt_bigint_t p10, q;
            bi_pow10(&p10, (uint32_t)((-exp10) > 100000 ? 100000 : (-exp10)));
            bi_init(&q);
            bi_divmod(&q, NULL, &acc, &p10);
            bi_free(&acc); bi_free(&p10);
            acc = q;
        }
        if (neg && acc.len > 0u) acc.neg = true;
        bi_store_into_udt(&res, &acc);
        bi_free(&acc);
    } else {
        udt_bigfloat_t bf;
        bf_init(&bf);
        bf.neg = neg;
        if (acc.len > 0u) {
            if (exp10 >= 0) {
                udt_bigint_t p10, scaled;
                bi_pow10(&p10, (uint32_t)(exp10 > 100000 ? 100000 : exp10));
                bi_init(&scaled);
                bi_mul(&scaled, &acc, &p10);
                bi_free(&acc); bi_free(&p10);
                bf.mant = scaled;
                bf.exp2 = 0;
            } else {
                uint32_t neg_e = (uint32_t)((-exp10) > 100000 ? 100000 : (-exp10));
                udt_bigint_t p10, num, q;
                bi_pow10(&p10, neg_e);
                size_t shift_bits = (p10.len * 8u) + 128u;
                bi_shl_bits(&num, &acc, shift_bits);
                bi_init(&q);
                bi_divmod(&q, NULL, &num, &p10);
                bi_free(&acc); bi_free(&p10); bi_free(&num);
                bf.mant = q;
                bf.exp2 = -(int64_t)shift_bits;
            }
        } else {
            bi_free(&acc);
        }
        bf_store_into_udt(&res, &bf);
        bf_free(&bf);
    }
    bi_free(&ten);
    bi_free(&dig);
    return res;
}

bool udt_serialize(udt_val_t v, uint8_t **out_buf, size_t *out_len) {
    if (!out_buf || !out_len || v.oom_error || !v.cells) return false;
    size_t payload = udt_total_bytes(&v);
    size_t hdr = 24u;
    if (payload > ((size_t)-1) - hdr) return false;
    uint8_t *buf = (uint8_t *)udt_xmalloc(hdr + payload);
    if (!buf) return false;
    uint32_t magic = 0x31544455u; /* 'UDT1' */
    uint32_t kind32 = (uint32_t)v.kind;
    uint32_t flags32 = ((uint32_t)v.cell_bytes) |
                       (v.is_signed ? 0x100u : 0u) |
                       (v.is_float ? 0x200u : 0u);
    uint64_t cc64 = (uint64_t)v.cell_count;
    uint32_t rsvd = 0u;
    memcpy(buf + 0u, &magic, 4u);
    memcpy(buf + 4u, &kind32, 4u);
    memcpy(buf + 8u, &flags32, 4u);
    memcpy(buf + 12u, &rsvd, 4u);
    memcpy(buf + 16u, &cc64, 8u);
    if (payload > 0u) memcpy(buf + hdr, v.cells, payload);
    *out_buf = buf;
    *out_len = hdr + payload;
    return true;
}

bool udt_deserialize(const uint8_t *buf, size_t len, udt_val_t *out_val) {
    if (!buf || len < 24u || !out_val) return false;
    uint32_t magic = 0u, kind32 = 0u, flags32 = 0u;
    uint64_t cc64 = 0ULL;
    memcpy(&magic, buf + 0u, 4u);
    memcpy(&kind32, buf + 4u, 4u);
    memcpy(&flags32, buf + 8u, 4u);
    memcpy(&cc64, buf + 16u, 8u);
    if (magic != 0x31544455u || cc64 == 0ULL || cc64 > (uint64_t)((size_t)-1)) return false;
    uint8_t cb = (uint8_t)(flags32 & 0xFFu);
    if (cb == 0u) return false;
    size_t cc = (size_t)cc64;
    if (cc > (((size_t)-1) - 24u) / (size_t)cb) return false;
    size_t payload = cc * (size_t)cb;
    if (len < 24u + payload) return false;

    memset(out_val, 0, sizeof(*out_val));
    out_val->kind = (udt_kind_t)kind32;
    out_val->cell_bytes = cb;
    out_val->is_signed = (flags32 & 0x100u) != 0u;
    out_val->is_float = (flags32 & 0x200u) != 0u;
    out_val->cell_count = cc;
    out_val->cells = (uint8_t *)udt_xmalloc(payload);
    if (!out_val->cells) {
        out_val->oom_error = true;
        out_val->cell_count = 0u;
        return false;
    }
    memcpy(out_val->cells, buf + 24u, payload);
    return true;
}

void udt_hw_result_init(udt_hw_result_t *res) {
    if (!res) return;
    memset(res, 0, sizeof(*res));
    res->status = UDT_HW_OK;
    udt_val_init(&res->preserved_value, UDT_KIND_UINT);
}

void udt_hw_result_destroy(udt_hw_result_t *res) {
    if (!res) return;
    udt_val_destroy(&res->preserved_value);
}

udt_hw_status_t udt_hw_encode_u64(const udt_val_t *v, uint64_t *out_u64) {
    if (!v || !out_u64) return UDT_HW_ERR_INVALID;
    if (v->oom_error || !v->cells) return UDT_HW_ERR_OOM;
    return udt_to_u64_checked(*v, out_u64) ? UDT_HW_OK : UDT_HW_ERR_UNREPRESENTABLE;
}

udt_hw_status_t udt_hw_encode_u32(const udt_val_t *v, uint32_t *out_u32) {
    uint64_t val = 0ULL;
    udt_hw_status_t st = udt_hw_encode_u64(v, &val);
    if (st != UDT_HW_OK) return st;
    if (val > 0xFFFFFFFFULL) return UDT_HW_ERR_UNREPRESENTABLE;
    if (out_u32) *out_u32 = (uint32_t)val;
    return UDT_HW_OK;
}

udt_hw_status_t udt_hw_encode_u16(const udt_val_t *v, uint16_t *out_u16) {
    uint64_t val = 0ULL;
    udt_hw_status_t st = udt_hw_encode_u64(v, &val);
    if (st != UDT_HW_OK) return st;
    if (val > 0xFFFFULL) return UDT_HW_ERR_UNREPRESENTABLE;
    if (out_u16) *out_u16 = (uint16_t)val;
    return UDT_HW_OK;
}
