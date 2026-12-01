#ifndef UDT_RUNTIME_H
#define UDT_RUNTIME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    UDT_KIND_BOOL = 1,
    UDT_KIND_CHAR,
    UDT_KIND_SCHAR,
    UDT_KIND_UCHAR,
    UDT_KIND_SHORT,
    UDT_KIND_USHORT,
    UDT_KIND_INT,
    UDT_KIND_UINT,
    UDT_KIND_LONG,
    UDT_KIND_ULONG,
    UDT_KIND_LLONG,
    UDT_KIND_ULLONG,
    UDT_KIND_SIZE,
    UDT_KIND_PTRDIFF,
    UDT_KIND_SSIZE,
    UDT_KIND_INT8,
    UDT_KIND_UINT8,
    UDT_KIND_INT16,
    UDT_KIND_UINT16,
    UDT_KIND_INT32,
    UDT_KIND_UINT32,
    UDT_KIND_INT64,
    UDT_KIND_UINT64,
    UDT_KIND_INT128,
    UDT_KIND_UINT128,
    UDT_KIND_WCHAR,
    UDT_KIND_CHAR8,
    UDT_KIND_CHAR16,
    UDT_KIND_CHAR32,
    UDT_KIND_FLOAT16,
    UDT_KIND_FLOAT,
    UDT_KIND_DOUBLE,
    UDT_KIND_LDOUBLE,
    UDT_KIND_FLOAT128,
    UDT_KIND_POINTER
} udt_kind_t;

/*
 * Dynamic UDT value descriptor (zero fixed arrays).
 * - Initial representation: cell_count == 1 (TYPE x 1), dynamically allocated in cells.
 * - On overflow: cell_count grows linearly (1 -> 2 -> 3 -> 4 -> ... -> N),
 *   re-allocating (cell_count * cell_bytes) bytes in cells.
 * - Address of udt_val_t itself never moves on expansion, keeping pointers (&v) valid.
 */
typedef struct udt_val {
    udt_kind_t kind;
    uint8_t    cell_bytes;
    bool       is_signed;
    bool       is_float;
    bool       oom_error;
    bool       div_zero_error;
    bool       parse_error;
    size_t     cell_count;
    uint8_t   *cells;
} udt_val_t;

typedef struct udt_temp_node {
    udt_val_t             val;
    struct udt_temp_node *next;
} udt_temp_node_t;

typedef struct udt_temp_pool {
    udt_temp_node_t *head;
} udt_temp_pool_t;

/* Lifecycle & memory */
void udt_val_init(udt_val_t *v, udt_kind_t kind);
void udt_val_destroy(udt_val_t *v);
void udt_pool_init(udt_temp_pool_t *pool);
void udt_pool_destroy(udt_temp_pool_t *pool);

/* Constructors */
udt_val_t udt_make_bool(bool val);
udt_val_t udt_make_i64(udt_kind_t kind, int64_t val);
udt_val_t udt_make_u64(udt_kind_t kind, uint64_t val);
udt_val_t udt_make_f64(udt_kind_t kind, double val);
udt_val_t udt_make_fld(udt_kind_t kind, long double val);
udt_val_t udt_clone(udt_val_t src);
udt_val_t udt_cast(udt_kind_t target_kind, udt_val_t src);

/* Temp pool helpers (free automatically at end of scope) */
udt_val_t *udt_pool_push(udt_temp_pool_t *pool, udt_val_t val);
udt_val_t  udt_tmp_i64(udt_temp_pool_t *pool, udt_kind_t kind, int64_t val);
udt_val_t  udt_tmp_u64(udt_temp_pool_t *pool, udt_kind_t kind, uint64_t val);
udt_val_t  udt_tmp_f64(udt_temp_pool_t *pool, udt_kind_t kind, double val);
udt_val_t  udt_tmp_fld(udt_temp_pool_t *pool, udt_kind_t kind, long double val);

/* Array initializer/cleanup */
typedef struct udt_arr_guard {
    udt_val_t *ptr;
    size_t     count;
} udt_arr_guard_t;

static inline void udt_arr_guard_destroy(udt_arr_guard_t *g) {
    if (g && g->ptr) {
        for (size_t i = 0; i < g->count; i++) udt_val_destroy(&g->ptr[i]);
        g->ptr = NULL;
    }
}

static inline void udt_val_ptr_destroy(udt_val_t **p) {
    if (p && *p) udt_val_destroy(*p);
}

void udt_init_array(udt_val_t *arr, size_t count, udt_kind_t kind);
void udt_destroy_array(udt_val_t *arr, size_t count);

/* Assignment & mutation (deep-copy / in-place) */
udt_val_t  udt_assign(udt_val_t *dst, udt_val_t src);
udt_val_t  udt_pre_inc(udt_val_t *v);
udt_val_t  udt_post_inc(udt_temp_pool_t *pool, udt_val_t *v);
udt_val_t  udt_pre_dec(udt_val_t *v);
udt_val_t  udt_post_dec(udt_temp_pool_t *pool, udt_val_t *v);

/* Binary arithmetic */
udt_val_t udt_add(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b);
udt_val_t udt_sub(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b);
udt_val_t udt_mul(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b);
udt_val_t udt_div(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b);
udt_val_t udt_mod(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b);

/* Bitwise & shifts */
udt_val_t udt_bit_and(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b);
udt_val_t udt_bit_or(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b);
udt_val_t udt_bit_xor(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b);
udt_val_t udt_shl(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b);
udt_val_t udt_shr(udt_temp_pool_t *pool, udt_val_t a, udt_val_t b);

/* Unary */
udt_val_t udt_neg(udt_temp_pool_t *pool, udt_val_t a);
udt_val_t udt_pos(udt_temp_pool_t *pool, udt_val_t a);
udt_val_t udt_bit_not(udt_temp_pool_t *pool, udt_val_t a);
bool      udt_not(udt_val_t a);
bool      udt_to_bool(udt_val_t a);

/* Compound assignment */
udt_val_t udt_add_assign(udt_val_t *dst, udt_val_t rhs);
udt_val_t udt_sub_assign(udt_val_t *dst, udt_val_t rhs);
udt_val_t udt_mul_assign(udt_val_t *dst, udt_val_t rhs);
udt_val_t udt_div_assign(udt_val_t *dst, udt_val_t rhs);
udt_val_t udt_mod_assign(udt_val_t *dst, udt_val_t rhs);
udt_val_t udt_and_assign(udt_val_t *dst, udt_val_t rhs);
udt_val_t udt_or_assign(udt_val_t *dst, udt_val_t rhs);
udt_val_t udt_xor_assign(udt_val_t *dst, udt_val_t rhs);
udt_val_t udt_shl_assign(udt_val_t *dst, udt_val_t rhs);
udt_val_t udt_shr_assign(udt_val_t *dst, udt_val_t rhs);

/* Comparisons */
bool udt_eq(udt_val_t a, udt_val_t b);
bool udt_ne(udt_val_t a, udt_val_t b);
bool udt_lt(udt_val_t a, udt_val_t b);
bool udt_le(udt_val_t a, udt_val_t b);
bool udt_gt(udt_val_t a, udt_val_t b);
bool udt_ge(udt_val_t a, udt_val_t b);

/* ABI / formatting / inspection */
bool        udt_to_i64_checked(udt_val_t v, int64_t *out);
bool        udt_to_u64_checked(udt_val_t v, uint64_t *out);
bool        udt_to_size_checked(udt_val_t v, size_t *out);
int64_t     udt_to_i64_abi(udt_val_t v);
uint64_t    udt_to_u64_abi(udt_val_t v);
double      udt_to_f64_abi(udt_val_t v);
long double udt_to_fld_abi(udt_val_t v);
size_t      udt_to_dec_str(udt_val_t v, char *buf, size_t cap);
udt_val_t   udt_from_dec_str(udt_kind_t kind, const char *str);
const char *udt_kind_name(udt_kind_t kind);

/* Lossless UDT wire serialization & Hardware Transmission Protocol */
typedef enum {
    UDT_HW_OK = 0,
    UDT_HW_ERR_UNREPRESENTABLE = -1,
    UDT_HW_ERR_DEVICE_REJECTED = -2,
    UDT_HW_ERR_OOM = -3,
    UDT_HW_ERR_INVALID = -4
} udt_hw_status_t;

typedef struct udt_hw_result {
    udt_hw_status_t status;
    const char     *device_name;
    uint32_t        protocol_bits;
    udt_val_t       preserved_value;
} udt_hw_result_t;

bool udt_serialize(udt_val_t v, uint8_t **out_buf, size_t *out_len);
bool udt_deserialize(const uint8_t *buf, size_t len, udt_val_t *out_val);
void udt_hw_result_init(udt_hw_result_t *res);
void udt_hw_result_destroy(udt_hw_result_t *res);
udt_hw_status_t udt_hw_encode_u16(const udt_val_t *v, uint16_t *out_u16);
udt_hw_status_t udt_hw_encode_u32(const udt_val_t *v, uint32_t *out_u32);
udt_hw_status_t udt_hw_encode_u64(const udt_val_t *v, uint64_t *out_u64);

/* Memory diagnostics */
void udt_get_mem_stats(size_t *out_allocs, size_t *out_frees, size_t *out_live_allocs);

#endif /* UDT_RUNTIME_H */
