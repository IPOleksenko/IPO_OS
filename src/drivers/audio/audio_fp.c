#include <driver/audio_fp.h>

typedef struct {
    uint64_t lo;
    uint64_t hi;
} audio_u128_t;

static inline uint64_t fp_mask_bits(uint8_t bits) {
    if (bits == 0u) return 0ULL;
    if (bits >= 64u) return UINT64_MAX;
    return (1ULL << bits) - 1ULL;
}

static inline uint64_t fp_sign_extend_bits(uint64_t val, uint8_t total_bits) {
    uint64_t m = fp_mask_bits(total_bits);
    uint64_t v = val & m;
    if (total_bits == 0u || total_bits >= 64u) {
        return v;
    }
    uint64_t sb = 1ULL << (total_bits - 1u);
    return (v & sb) ? (v | ~m) : v;
}

static inline audio_u128_t u128_from_u64(uint64_t v) {
    audio_u128_t r = { v, 0ULL };
    return r;
}

static inline bool u128_is_zero(audio_u128_t a) {
    return a.lo == 0ULL && a.hi == 0ULL;
}

static inline int u128_cmp(audio_u128_t a, audio_u128_t b) {
    if (a.hi < b.hi) return -1;
    if (a.hi > b.hi) return 1;
    if (a.lo < b.lo) return -1;
    if (a.lo > b.lo) return 1;
    return 0;
}

static inline audio_u128_t u128_add(audio_u128_t a, audio_u128_t b) {
    audio_u128_t r;
    r.lo = a.lo + b.lo;
    r.hi = a.hi + b.hi + ((r.lo < a.lo) ? 1ULL : 0ULL);
    return r;
}

static inline audio_u128_t u128_sub(audio_u128_t a, audio_u128_t b) {
    audio_u128_t r;
    r.lo = a.lo - b.lo;
    r.hi = a.hi - b.hi - ((a.lo < b.lo) ? 1ULL : 0ULL);
    return r;
}

static inline audio_u128_t u128_shl_checked(audio_u128_t a, uint32_t shift, bool *overflowed) {
    if (shift == 0u) {
        if (overflowed) *overflowed = false;
        return a;
    }
    if (shift >= 128u) {
        if (overflowed) *overflowed = !u128_is_zero(a);
        return u128_from_u64(0ULL);
    }
    audio_u128_t r;
    bool ov = false;
    if (shift >= 64u) {
        uint32_t s = shift - 64u;
        ov = (a.hi != 0ULL) || ((s > 0u) && ((a.lo >> (64u - s)) != 0ULL));
        r.lo = 0ULL;
        r.hi = a.lo << s;
    } else {
        ov = (a.hi >> (64u - shift)) != 0ULL;
        r.hi = (a.hi << shift) | (a.lo >> (64u - shift));
        r.lo = a.lo << shift;
    }
    if (overflowed) *overflowed = ov;
    return r;
}

static inline audio_u128_t u128_shr(audio_u128_t a, uint32_t shift) {
    if (shift == 0u) return a;
    if (shift >= 128u) return u128_from_u64(0ULL);
    audio_u128_t r;
    if (shift >= 64u) {
        r.lo = a.hi >> (shift - 64u);
        r.hi = 0ULL;
    } else {
        r.lo = (a.lo >> shift) | (a.hi << (64u - shift));
        r.hi = a.hi >> shift;
    }
    return r;
}

static inline audio_u128_t u128_mul_u64(uint64_t a, uint64_t b) {
    uint64_t a_lo = (uint32_t)a;
    uint64_t a_hi = a >> 32;
    uint64_t b_lo = (uint32_t)b;
    uint64_t b_hi = b >> 32;

    uint64_t p0 = a_lo * b_lo;
    uint64_t p1 = a_lo * b_hi;
    uint64_t p2 = a_hi * b_lo;
    uint64_t p3 = a_hi * b_hi;

    uint64_t mid = (p0 >> 32) + (uint32_t)p1 + (uint32_t)p2;
    audio_u128_t r;
    r.lo = (p0 & 0xFFFFFFFFULL) | (mid << 32);
    r.hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
    return r;
}

static void u128_div_u64(audio_u128_t num, uint64_t den, audio_u128_t *out_q, uint64_t *out_rem) {
    audio_u128_t q = { 0ULL, 0ULL };
    uint64_t r = 0ULL;
    if (den == 0ULL) {
        if (out_q) *out_q = q;
        if (out_rem) *out_rem = 0ULL;
        return;
    }
    if ((den & (den - 1ULL)) == 0ULL) {
        uint32_t shift = (den == 1ULL) ? 0u : (uint32_t)__builtin_ctzll(den);
        if (out_q) *out_q = u128_shr(num, shift);
        if (out_rem) *out_rem = num.lo & (den - 1ULL);
        return;
    }
    if (num.hi == 0ULL) {
        q.lo = num.lo / den;
        if (out_q) *out_q = q;
        if (out_rem) *out_rem = num.lo % den;
        return;
    }

    int top_bit = (num.hi != 0ULL) ? (64 + (63 - __builtin_clzll(num.hi)))
                                   : (num.lo != 0ULL ? (63 - __builtin_clzll(num.lo)) : 0);
    for (int i = top_bit; i >= 0; i--) {
        uint64_t bit = (i >= 64) ? ((num.hi >> (i - 64)) & 1ULL) : ((num.lo >> i) & 1ULL);
        bool r_carry = (r >> 63) != 0ULL;
        r = (r << 1) | bit;
        if (r_carry || r >= den) {
            r -= den;
            if (i >= 64) {
                q.hi |= (1ULL << (i - 64));
            } else {
                q.lo |= (1ULL << i);
            }
        }
    }

    if (out_q) *out_q = q;
    if (out_rem) *out_rem = r;
}

static audio_u128_t u128_round_inc(audio_u128_t q, bool neg, bool rem_nz,
                                   bool rem_gt_half, bool rem_eq_half,
                                   audio_fp_round_t mode) {
    bool inc = false;
    switch (mode) {
        case AUDIO_FP_ROUND_TRUNC:
            inc = false;
            break;
        case AUDIO_FP_ROUND_FLOOR:
            inc = neg && rem_nz;
            break;
        case AUDIO_FP_ROUND_HALF_UP:
            inc = rem_gt_half || rem_eq_half;
            break;
        case AUDIO_FP_ROUND_HALF_EVEN:
        default:
            inc = rem_gt_half || (rem_eq_half && ((q.lo & 1ULL) != 0ULL));
            break;
    }
    return inc ? u128_add(q, u128_from_u64(1ULL)) : q;
}

static audio_u128_t u128_shr_round(audio_u128_t mag, uint32_t shift, bool neg,
                                   audio_fp_round_t mode, bool *out_inexact) {
    if (shift == 0u) {
        if (out_inexact) *out_inexact = false;
        return mag;
    }

    bool rem_nz = false;
    bool half_bit = false;
    bool sticky = false;
    audio_u128_t q = u128_shr(mag, shift);

    if (shift > 128u) {
        rem_nz = !u128_is_zero(mag);
        half_bit = false;
        sticky = rem_nz;
    } else if (shift == 128u) {
        half_bit = (mag.hi >> 63) != 0ULL;
        sticky = ((mag.hi & ((1ULL << 63) - 1ULL)) != 0ULL) || (mag.lo != 0ULL);
        rem_nz = half_bit || sticky;
    } else if (shift > 64u) {
        uint32_t hi_s = shift - 64u; /* 1..63 */
        half_bit = ((mag.hi >> (hi_s - 1u)) & 1ULL) != 0ULL;
        uint64_t below_mask = (hi_s > 1u) ? ((1ULL << (hi_s - 1u)) - 1ULL) : 0ULL;
        sticky = ((mag.hi & below_mask) != 0ULL) || (mag.lo != 0ULL);
        rem_nz = half_bit || sticky;
    } else if (shift == 64u) {
        half_bit = (mag.lo >> 63) != 0ULL;
        sticky = (mag.lo & ((1ULL << 63) - 1ULL)) != 0ULL;
        rem_nz = half_bit || sticky;
    } else {
        /* 1..63 */
        half_bit = ((mag.lo >> (shift - 1u)) & 1ULL) != 0ULL;
        uint64_t below_mask = (shift > 1u) ? ((1ULL << (shift - 1u)) - 1ULL) : 0ULL;
        sticky = (mag.lo & below_mask) != 0ULL;
        rem_nz = half_bit || sticky;
    }

    if (out_inexact) *out_inexact = rem_nz;
    bool rem_gt_half = half_bit && sticky;
    bool rem_eq_half = half_bit && !sticky;
    return u128_round_inc(q, neg, rem_nz, rem_gt_half, rem_eq_half, mode);
}

static audio_u128_t u128_div_round(audio_u128_t num, uint64_t den, bool neg,
                                   audio_fp_round_t mode, bool *out_inexact) {
    audio_u128_t q;
    uint64_t rem = 0ULL;
    u128_div_u64(num, den, &q, &rem);
    bool rem_nz = (rem != 0ULL);
    if (out_inexact) *out_inexact = rem_nz;

    bool twice_carry = (rem >> 63) != 0ULL;
    uint64_t twice = rem << 1;
    bool rem_gt_half = twice_carry || (twice > den);
    bool rem_eq_half = !twice_carry && (twice == den);
    return u128_round_inc(q, neg, rem_nz, rem_gt_half, rem_eq_half, mode);
}

bool audio_fp_format_normalize(const audio_fp_format_t *in, audio_fp_format_t *out) {
    if (!in) return false;
    uint8_t sign = in->is_signed ? 1u : 0u;
    uint32_t sum = (uint32_t)in->int_bits + (uint32_t)in->frac_bits + (uint32_t)sign;
    if (sum < 1u || sum > 64u) return false;

    uint8_t total = (in->total_bits == 0u) ? (uint8_t)sum : in->total_bits;
    if (total < sum || total > 64u) return false;
    if (in->round_mode > AUDIO_FP_ROUND_HALF_EVEN) return false;
    if (in->overflow_mode > AUDIO_FP_OVERFLOW_WRAP) return false;

    if (out) {
        out->int_bits = in->int_bits;
        out->frac_bits = in->frac_bits;
        out->total_bits = total;
        out->is_signed = sign;
        out->round_mode = in->round_mode;
        out->overflow_mode = in->overflow_mode;
        out->reserved = 0u;
    }
    return true;
}

bool audio_fp_format_is_valid(const audio_fp_format_t *fmt) {
    return audio_fp_format_normalize(fmt, NULL);
}

audio_fp_format_t audio_fp_format_make(uint8_t int_bits, uint8_t frac_bits, bool is_signed,
                                       audio_fp_round_t round_mode,
                                       audio_fp_overflow_t overflow_mode) {
    audio_fp_format_t f;
    f.int_bits = int_bits;
    f.frac_bits = frac_bits;
    uint32_t total = (uint32_t)int_bits + (uint32_t)frac_bits + (is_signed ? 1u : 0u);
    f.total_bits = (total <= 64u) ? (uint8_t)total : 0u;
    f.is_signed = is_signed ? 1u : 0u;
    f.round_mode = (uint8_t)round_mode;
    f.overflow_mode = (uint8_t)overflow_mode;
    f.reserved = 0u;
    return f;
}

audio_fp_format_t audio_fp_format_make_ex(uint8_t total_bits, uint8_t int_bits, uint8_t frac_bits,
                                          bool is_signed, audio_fp_round_t round_mode,
                                          audio_fp_overflow_t overflow_mode) {
    audio_fp_format_t f;
    f.int_bits = int_bits;
    f.frac_bits = frac_bits;
    f.total_bits = total_bits;
    f.is_signed = is_signed ? 1u : 0u;
    f.round_mode = (uint8_t)round_mode;
    f.overflow_mode = (uint8_t)overflow_mode;
    f.reserved = 0u;
    return f;
}

void audio_fp_default_config(audio_fp_config_t *cfg) {
    if (!cfg) return;
    /* Runtime default configuration (freely reconfigurable via audio_set_fp_config). */
    cfg->pos_format = audio_fp_format_make_ex(
        64u, 39u, 24u, true, AUDIO_FP_ROUND_HALF_EVEN, AUDIO_FP_OVERFLOW_SATURATE);
    cfg->mix_format = audio_fp_format_make_ex(
        32u, 7u, 24u, true, AUDIO_FP_ROUND_HALF_EVEN, AUDIO_FP_OVERFLOW_SATURATE);
}

static void fp_bounds(const audio_fp_format_t *f, uint64_t *out_max_pos_mag, uint64_t *out_min_neg_mag) {
    uint8_t mag_bits = (uint8_t)(f->int_bits + f->frac_bits);
    if (!f->is_signed) {
        if (out_max_pos_mag) *out_max_pos_mag = fp_mask_bits(mag_bits);
        if (out_min_neg_mag) *out_min_neg_mag = 0ULL;
    } else {
        uint64_t min_mag = (mag_bits >= 63u) ? (1ULL << 63) : (1ULL << mag_bits);
        if (out_min_neg_mag) *out_min_neg_mag = min_mag;
        if (out_max_pos_mag) *out_max_pos_mag = min_mag - 1ULL;
    }
}

static uint64_t fp_unpack(const audio_fp_format_t *f, audio_fp_t val, bool *out_neg) {
    if (!f->is_signed) {
        if (out_neg) *out_neg = false;
        return val.raw & fp_mask_bits(f->total_bits);
    }
    uint64_t raw = fp_sign_extend_bits(val.raw, f->total_bits);
    int64_t s = (int64_t)raw;
    if (s < 0) {
        if (out_neg) *out_neg = true;
        return (~raw) + 1ULL;
    }
    if (out_neg) *out_neg = false;
    return raw;
}

static audio_fp_t fp_pack_u128(const audio_fp_format_t *f, audio_u128_t mag, bool neg,
                               bool forced_overflow, bool inexact, uint32_t *flags) {
    audio_fp_t out = { 0ULL };
    uint32_t st = 0u;
    if (inexact) st |= AUDIO_FP_FLAG_INEXACT;

    if (u128_is_zero(mag) && !forced_overflow) {
        neg = false;
    }

    uint64_t max_pos = 0ULL;
    uint64_t min_neg = 0ULL;
    fp_bounds(f, &max_pos, &min_neg);

    if (!f->is_signed) {
        if (neg && (!u128_is_zero(mag) || forced_overflow)) {
            st |= AUDIO_FP_FLAG_OVERFLOW | AUDIO_FP_FLAG_UNDERFLOW;
            if (f->overflow_mode == AUDIO_FP_OVERFLOW_WRAP) {
                out.raw = ((~mag.lo) + 1ULL) & fp_mask_bits(f->total_bits);
            } else {
                out.raw = 0ULL;
            }
        } else if (forced_overflow || mag.hi != 0ULL || mag.lo > max_pos) {
            st |= AUDIO_FP_FLAG_OVERFLOW;
            if (f->overflow_mode == AUDIO_FP_OVERFLOW_WRAP) {
                out.raw = mag.lo & fp_mask_bits(f->total_bits);
            } else {
                out.raw = max_pos;
            }
        } else {
            out.raw = mag.lo & fp_mask_bits(f->total_bits);
        }
    } else {
        if (!neg) {
            if (forced_overflow || mag.hi != 0ULL || mag.lo > max_pos) {
                st |= AUDIO_FP_FLAG_OVERFLOW;
                if (f->overflow_mode == AUDIO_FP_OVERFLOW_WRAP) {
                    out.raw = fp_sign_extend_bits(mag.lo, f->total_bits);
                } else {
                    out.raw = max_pos;
                }
            } else {
                out.raw = fp_sign_extend_bits(mag.lo, f->total_bits);
            }
        } else {
            if (forced_overflow || mag.hi != 0ULL || mag.lo > min_neg) {
                st |= AUDIO_FP_FLAG_OVERFLOW;
                if (f->overflow_mode == AUDIO_FP_OVERFLOW_WRAP) {
                    out.raw = fp_sign_extend_bits((~mag.lo) + 1ULL, f->total_bits);
                } else {
                    out.raw = (~min_neg) + 1ULL;
                }
            } else {
                out.raw = fp_sign_extend_bits((~mag.lo) + 1ULL, f->total_bits);
            }
        }
    }

    if (flags) *flags |= st;
    return out;
}

static audio_fp_t fp_pack_signed_128(const audio_fp_format_t *f, audio_u128_t mag, bool neg,
                                     int32_t shift_pow2, bool pre_inexact, uint32_t *flags) {
    if (u128_is_zero(mag)) {
        audio_fp_t z = { 0ULL };
        if (pre_inexact && flags) *flags |= AUDIO_FP_FLAG_INEXACT;
        return z;
    }
    bool inexact = pre_inexact;
    if (shift_pow2 == 0) {
        return fp_pack_u128(f, mag, neg, false, inexact, flags);
    } else if (shift_pow2 > 0) {
        bool ov = false;
        audio_u128_t shifted = u128_shl_checked(mag, (uint32_t)shift_pow2, &ov);
        return fp_pack_u128(f, shifted, neg, ov, inexact, flags);
    } else {
        bool sh_inexact = false;
        audio_u128_t shifted = u128_shr_round(mag, (uint32_t)(-shift_pow2), neg,
                                              (audio_fp_round_t)f->round_mode, &sh_inexact);
        inexact = inexact || sh_inexact;
        if (u128_is_zero(shifted) && inexact && flags) {
            *flags |= AUDIO_FP_FLAG_UNDERFLOW;
        }
        return fp_pack_u128(f, shifted, neg, false, inexact, flags);
    }
}

audio_fp_t audio_fp_zero(void) {
    audio_fp_t r = { 0ULL };
    return r;
}

audio_fp_t audio_fp_one(const audio_fp_format_t *fmt, uint32_t *flags) {
    return audio_fp_from_u64(fmt, 1ULL, flags);
}

audio_fp_t audio_fp_min_val(const audio_fp_format_t *fmt) {
    audio_fp_format_t f;
    audio_fp_t r = { 0ULL };
    if (!audio_fp_format_normalize(fmt, &f)) return r;
    if (!f.is_signed) return r;
    uint64_t min_neg = 0ULL;
    fp_bounds(&f, NULL, &min_neg);
    r.raw = fp_sign_extend_bits((~min_neg) + 1ULL, f.total_bits);
    return r;
}

audio_fp_t audio_fp_max_val(const audio_fp_format_t *fmt) {
    audio_fp_format_t f;
    audio_fp_t r = { 0ULL };
    if (!audio_fp_format_normalize(fmt, &f)) return r;
    uint64_t max_pos = 0ULL;
    fp_bounds(&f, &max_pos, NULL);
    r.raw = max_pos;
    return r;
}

audio_fp_t audio_fp_from_raw(const audio_fp_format_t *fmt, uint64_t raw, uint32_t *flags) {
    audio_fp_format_t f;
    audio_fp_t r = { 0ULL };
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return r;
    }
    uint64_t masked = raw & fp_mask_bits(f.total_bits);
    uint64_t extended = f.is_signed ? fp_sign_extend_bits(masked, f.total_bits) : masked;
    r.raw = extended;

    bool neg = false;
    uint64_t mag = fp_unpack(&f, r, &neg);
    return fp_pack_u128(&f, u128_from_u64(mag), neg, false, false, flags);
}

audio_fp_t audio_fp_from_i64(const audio_fp_format_t *fmt, int64_t val, uint32_t *flags) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return audio_fp_zero();
    }
    bool neg = (val < 0);
    uint64_t mag = neg ? ((~(uint64_t)val) + 1ULL) : (uint64_t)val;
    return fp_pack_signed_128(&f, u128_from_u64(mag), neg, (int32_t)f.frac_bits, false, flags);
}

audio_fp_t audio_fp_from_u64(const audio_fp_format_t *fmt, uint64_t val, uint32_t *flags) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return audio_fp_zero();
    }
    return fp_pack_signed_128(&f, u128_from_u64(val), false, (int32_t)f.frac_bits, false, flags);
}

audio_fp_t audio_fp_from_ratio(const audio_fp_format_t *fmt, int64_t num, int64_t den, uint32_t *flags) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return audio_fp_zero();
    }
    if (den == 0) {
        if (flags) *flags |= AUDIO_FP_FLAG_DIV_ZERO | AUDIO_FP_FLAG_OVERFLOW;
        return (num < 0) ? audio_fp_min_val(&f) : audio_fp_max_val(&f);
    }
    if (num == 0) return audio_fp_zero();

    bool neg = ((num < 0) != (den < 0));
    uint64_t anum = (num < 0) ? ((~(uint64_t)num) + 1ULL) : (uint64_t)num;
    uint64_t aden = (den < 0) ? ((~(uint64_t)den) + 1ULL) : (uint64_t)den;

    if (f.frac_bits == 64u) {
        /* num * 2^64 / den: hi = anum, lo = 0 -> handle anum >= aden safely */
        audio_u128_t dividend = { 0ULL, anum };
        audio_u128_t q;
        uint64_t rem = 0ULL;
        u128_div_u64(dividend, aden, &q, &rem);
        bool rem_nz = (rem != 0ULL);
        bool tc = (rem >> 63) != 0ULL;
        uint64_t tw = rem << 1;
        q = u128_round_inc(q, neg, rem_nz, tc || (tw > aden), !tc && (tw == aden),
                           (audio_fp_round_t)f.round_mode);
        return fp_pack_u128(&f, q, neg, false, rem_nz, flags);
    }

    bool ov = false;
    audio_u128_t dividend = u128_shl_checked(u128_from_u64(anum), f.frac_bits, &ov);
    (void)ov; /* anum is uint64_t and frac_bits < 64, so anum << frac_bits always fits in 128 bits! */
    bool inexact = false;
    audio_u128_t q = u128_div_round(dividend, aden, neg, (audio_fp_round_t)f.round_mode, &inexact);
    if (u128_is_zero(q) && inexact && flags) *flags |= AUDIO_FP_FLAG_UNDERFLOW;
    return fp_pack_u128(&f, q, neg, false, inexact, flags);
}

audio_fp_t audio_fp_from_u_ratio(const audio_fp_format_t *fmt, uint64_t num, uint64_t den, uint32_t *flags) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return audio_fp_zero();
    }
    if (den == 0ULL) {
        if (flags) *flags |= AUDIO_FP_FLAG_DIV_ZERO | AUDIO_FP_FLAG_OVERFLOW;
        return audio_fp_max_val(&f);
    }
    if (num == 0ULL) return audio_fp_zero();

    if (f.frac_bits == 64u) {
        audio_u128_t dividend = { 0ULL, num };
        bool inexact = false;
        audio_u128_t q = u128_div_round(dividend, den, false, (audio_fp_round_t)f.round_mode, &inexact);
        if (u128_is_zero(q) && inexact && flags) *flags |= AUDIO_FP_FLAG_UNDERFLOW;
        return fp_pack_u128(&f, q, false, false, inexact, flags);
    }

    audio_u128_t dividend = u128_shl_checked(u128_from_u64(num), f.frac_bits, NULL);
    bool inexact = false;
    audio_u128_t q = u128_div_round(dividend, den, false, (audio_fp_round_t)f.round_mode, &inexact);
    if (u128_is_zero(q) && inexact && flags) *flags |= AUDIO_FP_FLAG_UNDERFLOW;
    return fp_pack_u128(&f, q, false, false, inexact, flags);
}

static audio_fp_t fp_from_ieee(const audio_fp_format_t *fmt, bool neg, int32_t exp_pow2,
                               uint64_t sig, bool is_nan, bool is_inf, uint32_t *flags) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return audio_fp_zero();
    }
    if (is_nan) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return audio_fp_zero();
    }
    if (is_inf) {
        if (flags) *flags |= AUDIO_FP_FLAG_OVERFLOW;
        if (f.overflow_mode == AUDIO_FP_OVERFLOW_WRAP) return audio_fp_zero();
        return neg ? audio_fp_min_val(&f) : audio_fp_max_val(&f);
    }
    if (sig == 0ULL) return audio_fp_zero();

    int32_t shift = exp_pow2 + (int32_t)f.frac_bits;
    if (shift >= 74) {
        return fp_pack_u128(&f, u128_from_u64(0ULL), neg, true, false, flags);
    }
    if (shift <= -129) {
        if (flags) *flags |= AUDIO_FP_FLAG_INEXACT | AUDIO_FP_FLAG_UNDERFLOW;
        if ((audio_fp_round_t)f.round_mode == AUDIO_FP_ROUND_FLOOR && neg) {
            return fp_pack_u128(&f, u128_from_u64(1ULL), true, false, true, flags);
        }
        return audio_fp_zero();
    }
    return fp_pack_signed_128(&f, u128_from_u64(sig), neg, shift, false, flags);
}

audio_fp_t audio_fp_from_f32_bits(const audio_fp_format_t *fmt, uint32_t ieee_bits, uint32_t *flags) {
    bool neg = ((ieee_bits >> 31) & 1u) != 0u;
    uint32_t exp = (ieee_bits >> 23) & 0xFFu;
    uint32_t mant = ieee_bits & 0x7FFFFFu;
    if (exp == 0xFFu) {
        return fp_from_ieee(fmt, neg, 0, 0ULL, mant != 0u, mant == 0u, flags);
    }
    if (exp == 0u) {
        if (mant == 0u) return audio_fp_zero();
        return fp_from_ieee(fmt, neg, -126 - 23, (uint64_t)mant, false, false, flags);
    }
    return fp_from_ieee(fmt, neg, (int32_t)exp - 127 - 23, (1ULL << 23) | (uint64_t)mant,
                        false, false, flags);
}

audio_fp_t audio_fp_from_f64_bits(const audio_fp_format_t *fmt, uint64_t ieee_bits, uint32_t *flags) {
    bool neg = ((ieee_bits >> 63) & 1ULL) != 0ULL;
    uint32_t exp = (uint32_t)((ieee_bits >> 52) & 0x7FFULL);
    uint64_t mant = ieee_bits & ((1ULL << 52) - 1ULL);
    if (exp == 0x7FFu) {
        return fp_from_ieee(fmt, neg, 0, 0ULL, mant != 0ULL, mant == 0ULL, flags);
    }
    if (exp == 0u) {
        if (mant == 0ULL) return audio_fp_zero();
        return fp_from_ieee(fmt, neg, -1022 - 52, mant, false, false, flags);
    }
    return fp_from_ieee(fmt, neg, (int32_t)exp - 1023 - 52, (1ULL << 52) | mant,
                        false, false, flags);
}

int64_t audio_fp_to_i64(const audio_fp_format_t *fmt, audio_fp_t val,
                        audio_fp_round_t round_mode, uint32_t *flags) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return 0;
    }
    bool neg = false;
    uint64_t mag = fp_unpack(&f, val, &neg);
    bool inexact = false;
    audio_u128_t res = u128_shr_round(u128_from_u64(mag), f.frac_bits, neg, round_mode, &inexact);
    if (inexact && flags) *flags |= AUDIO_FP_FLAG_INEXACT;

    if (!neg) {
        if (res.hi != 0ULL || res.lo > (uint64_t)INT64_MAX) {
            if (flags) *flags |= AUDIO_FP_FLAG_OVERFLOW;
            return INT64_MAX;
        }
        return (int64_t)res.lo;
    } else {
        uint64_t max_neg = (uint64_t)INT64_MAX + 1ULL;
        if (res.hi != 0ULL || res.lo > max_neg) {
            if (flags) *flags |= AUDIO_FP_FLAG_OVERFLOW;
            return INT64_MIN;
        }
        return (res.lo == 0ULL) ? 0 : (int64_t)((~res.lo) + 1ULL);
    }
}

uint64_t audio_fp_to_u64(const audio_fp_format_t *fmt, audio_fp_t val,
                         audio_fp_round_t round_mode, uint32_t *flags) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return 0ULL;
    }
    bool neg = false;
    uint64_t mag = fp_unpack(&f, val, &neg);
    bool inexact = false;
    audio_u128_t res = u128_shr_round(u128_from_u64(mag), f.frac_bits, neg, round_mode, &inexact);
    if (inexact && flags) *flags |= AUDIO_FP_FLAG_INEXACT;

    if (neg && (!u128_is_zero(res) || inexact)) {
        if (flags) *flags |= AUDIO_FP_FLAG_OVERFLOW | AUDIO_FP_FLAG_UNDERFLOW;
        return 0ULL;
    }
    if (res.hi != 0ULL) {
        if (flags) *flags |= AUDIO_FP_FLAG_OVERFLOW;
        return UINT64_MAX;
    }
    return res.lo;
}

static uint32_t fp_highest_bit(uint64_t v) {
    for (int i = 63; i >= 0; i--) {
        if ((v >> i) & 1ULL) return (uint32_t)i;
    }
    return 0u;
}

uint64_t audio_fp_to_f64_bits(const audio_fp_format_t *fmt, audio_fp_t val) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) return 0ULL;
    bool neg = false;
    uint64_t mag = fp_unpack(&f, val, &neg);
    if (mag == 0ULL) return 0ULL;

    uint32_t msb = fp_highest_bit(mag);
    int32_t exp = (int32_t)msb - (int32_t)f.frac_bits + 1023;
    uint64_t sig;
    if (msb <= 52u) {
        sig = mag << (52u - msb);
    } else {
        uint32_t sh = msb - 52u;
        audio_u128_t r = u128_shr_round(u128_from_u64(mag), sh, false, AUDIO_FP_ROUND_HALF_EVEN, NULL);
        sig = r.lo;
        if (sig >= (1ULL << 53)) {
            sig >>= 1;
            exp++;
        }
    }
    if (exp <= 0) return neg ? (1ULL << 63) : 0ULL;
    if (exp >= 2047) return (neg ? (1ULL << 63) : 0ULL) | (0x7FFULL << 52);

    uint64_t frac = sig & ((1ULL << 52) - 1ULL);
    return (neg ? (1ULL << 63) : 0ULL) | ((uint64_t)exp << 52) | frac;
}

uint32_t audio_fp_to_f32_bits(const audio_fp_format_t *fmt, audio_fp_t val) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) return 0u;
    bool neg = false;
    uint64_t mag = fp_unpack(&f, val, &neg);
    if (mag == 0ULL) return 0u;

    uint32_t msb = fp_highest_bit(mag);
    int32_t exp = (int32_t)msb - (int32_t)f.frac_bits + 127;
    uint64_t sig;
    if (msb <= 23u) {
        sig = mag << (23u - msb);
    } else {
        uint32_t sh = msb - 23u;
        audio_u128_t r = u128_shr_round(u128_from_u64(mag), sh, false, AUDIO_FP_ROUND_HALF_EVEN, NULL);
        sig = r.lo;
        if (sig >= (1ULL << 24)) {
            sig >>= 1;
            exp++;
        }
    }
    if (exp <= 0) return neg ? (1u << 31) : 0u;
    if (exp >= 255) return (neg ? (1u << 31) : 0u) | (0xFFu << 23);

    uint32_t frac = (uint32_t)(sig & 0x7FFFFFu);
    return (neg ? (1u << 31) : 0u) | ((uint32_t)exp << 23) | frac;
}

audio_fp_t audio_fp_neg(const audio_fp_format_t *fmt, audio_fp_t a, uint32_t *flags) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return audio_fp_zero();
    }
    bool neg = false;
    uint64_t mag = fp_unpack(&f, a, &neg);
    return fp_pack_u128(&f, u128_from_u64(mag), !neg, false, false, flags);
}

audio_fp_t audio_fp_abs(const audio_fp_format_t *fmt, audio_fp_t a, uint32_t *flags) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return audio_fp_zero();
    }
    bool neg = false;
    uint64_t mag = fp_unpack(&f, a, &neg);
    (void)neg;
    return fp_pack_u128(&f, u128_from_u64(mag), false, false, false, flags);
}

audio_fp_t audio_fp_add(const audio_fp_format_t *fmt, audio_fp_t a, audio_fp_t b, uint32_t *flags) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return audio_fp_zero();
    }
    bool na = false, nb = false;
    uint64_t ma = fp_unpack(&f, a, &na);
    uint64_t mb = fp_unpack(&f, b, &nb);
    audio_u128_t ua = u128_from_u64(ma);
    audio_u128_t ub = u128_from_u64(mb);

    audio_u128_t mag;
    bool res_neg;
    if (na == nb) {
        mag = u128_add(ua, ub);
        res_neg = na;
    } else if (u128_cmp(ua, ub) >= 0) {
        mag = u128_sub(ua, ub);
        res_neg = na;
    } else {
        mag = u128_sub(ub, ua);
        res_neg = nb;
    }
    return fp_pack_u128(&f, mag, res_neg, false, false, flags);
}

audio_fp_t audio_fp_sub(const audio_fp_format_t *fmt, audio_fp_t a, audio_fp_t b, uint32_t *flags) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return audio_fp_zero();
    }
    bool na = false, nb = false;
    uint64_t ma = fp_unpack(&f, a, &na);
    uint64_t mb = fp_unpack(&f, b, &nb);
    audio_u128_t ua = u128_from_u64(ma);
    audio_u128_t ub = u128_from_u64(mb);
    nb = !nb;

    audio_u128_t mag;
    bool res_neg;
    if (na == nb) {
        mag = u128_add(ua, ub);
        res_neg = na;
    } else if (u128_cmp(ua, ub) >= 0) {
        mag = u128_sub(ua, ub);
        res_neg = na;
    } else {
        mag = u128_sub(ub, ua);
        res_neg = nb;
    }
    return fp_pack_u128(&f, mag, res_neg, false, false, flags);
}

audio_fp_t audio_fp_mul_mixed(audio_fp_t a, const audio_fp_format_t *a_fmt,
                              audio_fp_t b, const audio_fp_format_t *b_fmt,
                              const audio_fp_format_t *dst_fmt, uint32_t *flags) {
    audio_fp_format_t fa, fb, fd;
    if (!audio_fp_format_normalize(a_fmt, &fa) ||
        !audio_fp_format_normalize(b_fmt, &fb) ||
        !audio_fp_format_normalize(dst_fmt, &fd)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return audio_fp_zero();
    }

    bool na = false, nb = false;
    uint64_t ma = fp_unpack(&fa, a, &na);
    uint64_t mb = fp_unpack(&fb, b, &nb);
    if (ma == 0ULL || mb == 0ULL) return audio_fp_zero();

    audio_u128_t prod = u128_mul_u64(ma, mb);
    bool res_neg = (na != nb);
    int32_t net_shift = (int32_t)fd.frac_bits - (int32_t)fa.frac_bits - (int32_t)fb.frac_bits;
    return fp_pack_signed_128(&fd, prod, res_neg, net_shift, false, flags);
}

audio_fp_t audio_fp_mul(const audio_fp_format_t *fmt, audio_fp_t a, audio_fp_t b, uint32_t *flags) {
    return audio_fp_mul_mixed(a, fmt, b, fmt, fmt, flags);
}

audio_fp_t audio_fp_div(const audio_fp_format_t *fmt, audio_fp_t a, audio_fp_t b, uint32_t *flags) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return audio_fp_zero();
    }

    bool na = false, nb = false;
    uint64_t ma = fp_unpack(&f, a, &na);
    uint64_t mb = fp_unpack(&f, b, &nb);
    if (mb == 0ULL) {
        if (flags) *flags |= AUDIO_FP_FLAG_DIV_ZERO | AUDIO_FP_FLAG_OVERFLOW;
        return na ? audio_fp_min_val(&f) : audio_fp_max_val(&f);
    }
    if (ma == 0ULL) return audio_fp_zero();

    bool res_neg = (na != nb);
    if (f.frac_bits == 64u) {
        audio_u128_t dividend = { 0ULL, ma };
        bool inexact = false;
        audio_u128_t q = u128_div_round(dividend, mb, res_neg, (audio_fp_round_t)f.round_mode, &inexact);
        if (u128_is_zero(q) && inexact && flags) *flags |= AUDIO_FP_FLAG_UNDERFLOW;
        return fp_pack_u128(&f, q, res_neg, false, inexact, flags);
    }

    audio_u128_t dividend = u128_shl_checked(u128_from_u64(ma), f.frac_bits, NULL);
    bool inexact = false;
    audio_u128_t q = u128_div_round(dividend, mb, res_neg, (audio_fp_round_t)f.round_mode, &inexact);
    if (u128_is_zero(q) && inexact && flags) *flags |= AUDIO_FP_FLAG_UNDERFLOW;
    return fp_pack_u128(&f, q, res_neg, false, inexact, flags);
}

audio_fp_t audio_fp_scale_ratio(const audio_fp_format_t *fmt, audio_fp_t a,
                                int64_t num, int64_t den, uint32_t *flags) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return audio_fp_zero();
    }
    if (den == 0) {
        if (flags) *flags |= AUDIO_FP_FLAG_DIV_ZERO | AUDIO_FP_FLAG_OVERFLOW;
        bool na = false;
        fp_unpack(&f, a, &na);
        return ((num < 0) != na) ? audio_fp_min_val(&f) : audio_fp_max_val(&f);
    }
    if (num == 0) return audio_fp_zero();

    bool na = false;
    uint64_t ma = fp_unpack(&f, a, &na);
    if (ma == 0ULL) return audio_fp_zero();

    bool rneg = (num < 0) != (den < 0);
    bool res_neg = (na != rneg);
    uint64_t anum = (num < 0) ? ((~(uint64_t)num) + 1ULL) : (uint64_t)num;
    uint64_t aden = (den < 0) ? ((~(uint64_t)den) + 1ULL) : (uint64_t)den;

    audio_u128_t prod = u128_mul_u64(ma, anum);
    bool inexact = false;
    audio_u128_t q = u128_div_round(prod, aden, res_neg, (audio_fp_round_t)f.round_mode, &inexact);
    if (u128_is_zero(q) && inexact && flags) *flags |= AUDIO_FP_FLAG_UNDERFLOW;
    return fp_pack_u128(&f, q, res_neg, false, inexact, flags);
}

int audio_fp_cmp(const audio_fp_format_t *fmt, audio_fp_t a, audio_fp_t b) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) return 0;
    bool na = false, nb = false;
    uint64_t ma = fp_unpack(&f, a, &na);
    uint64_t mb = fp_unpack(&f, b, &nb);
    if (ma == 0ULL && mb == 0ULL) return 0;
    if (na != nb) return na ? -1 : 1;
    if (!na) {
        return (ma < mb) ? -1 : (ma > mb ? 1 : 0);
    } else {
        return (ma > mb) ? -1 : (ma < mb ? 1 : 0);
    }
}

audio_fp_t audio_fp_clamp(const audio_fp_format_t *fmt, audio_fp_t val, audio_fp_t lo, audio_fp_t hi) {
    if (audio_fp_cmp(fmt, val, lo) < 0) return lo;
    if (audio_fp_cmp(fmt, val, hi) > 0) return hi;
    return val;
}

audio_fp_t audio_fp_frac_part(const audio_fp_format_t *fmt, audio_fp_t val) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f) || f.frac_bits == 0u) {
        return audio_fp_zero();
    }
    if (f.frac_bits == 64u) {
        /* All bits are fractional in U0.64 */
        audio_fp_t r = { val.raw };
        return r;
    }
    uint64_t frac_mask = fp_mask_bits(f.frac_bits);
    if (!f.is_signed) {
        audio_fp_t r = { (val.raw & fp_mask_bits(f.total_bits)) & frac_mask };
        return r;
    }
    int64_t s = (int64_t)fp_sign_extend_bits(val.raw, f.total_bits);
    if (s >= 0) {
        audio_fp_t r = { ((uint64_t)s) & frac_mask };
        return r;
    }
    /* Negative value: fractional distance above floor (val - floor(val)) */
    uint64_t rem = ((uint64_t)s) & frac_mask;
    audio_fp_t r = { rem };
    return r;
}

audio_fp_t audio_fp_convert(audio_fp_t val, const audio_fp_format_t *src_fmt,
                            const audio_fp_format_t *dst_fmt, uint32_t *flags) {
    audio_fp_format_t fs, fd;
    if (!audio_fp_format_normalize(src_fmt, &fs) ||
        !audio_fp_format_normalize(dst_fmt, &fd)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return audio_fp_zero();
    }
    bool neg = false;
    uint64_t mag = fp_unpack(&fs, val, &neg);
    int32_t shift = (int32_t)fd.frac_bits - (int32_t)fs.frac_bits;
    return fp_pack_signed_128(&fd, u128_from_u64(mag), neg, shift, false, flags);
}

audio_fp_t audio_fp_pcm_midpoint(const audio_fp_format_t *fmt) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f) || f.is_signed) {
        return audio_fp_zero();
    }
    audio_fp_t r;
    if (f.frac_bits > 0u) {
        r.raw = (1ULL << (f.frac_bits - 1u)) & fp_mask_bits(f.total_bits);
    } else {
        r.raw = (1ULL << (f.total_bits - 1u)) & fp_mask_bits(f.total_bits);
    }
    return r;
}

audio_fp_t audio_fp_pcm_s16_to_fp(const audio_fp_format_t *fmt, int16_t sample, uint32_t *flags) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return audio_fp_zero();
    }

    if (f.frac_bits == 0u) {
        /* Pure integer representation: map [-32768, 32767] across integer scale. */
        uint8_t scale_bits = (f.total_bits > 1u) ? (f.total_bits - 1u) : 0u;
        if (scale_bits > 31u) scale_bits = 31u;
        int64_t scale = (int64_t)(1ULL << scale_bits);
        int64_t num = f.is_signed ? ((int64_t)sample * scale)
                                  : (((int64_t)sample + 32768LL) * scale);
        return audio_fp_from_ratio(&f, num, 32768LL, flags);
    }

    if (f.is_signed) {
        return audio_fp_from_ratio(&f, (int64_t)sample, 32768LL, flags);
    }
    /* Unsigned fractional: center at 0.5 ([0.0, 1.0) maps [-32768, 32767]). */
    return audio_fp_from_u_ratio(&f, (uint64_t)((int64_t)sample + 32768LL), 65536ULL, flags);
}

audio_fp_t audio_fp_pcm_u8_to_fp(const audio_fp_format_t *fmt, uint8_t sample, uint32_t *flags) {
    int32_t s16 = ((int32_t)sample - 128) << 8;
    return audio_fp_pcm_s16_to_fp(fmt, (int16_t)s16, flags);
}

audio_fp_t audio_fp_pcm_s24_to_fp(const audio_fp_format_t *fmt, int32_t sample24, uint32_t *flags) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return audio_fp_zero();
    }
    if (f.frac_bits == 0u) {
        uint8_t scale_bits = (f.total_bits > 1u) ? (f.total_bits - 1u) : 0u;
        if (scale_bits > 31u) scale_bits = 31u;
        int64_t scale = (int64_t)(1ULL << scale_bits);
        int64_t num = f.is_signed ? ((int64_t)sample24 * scale)
                                  : (((int64_t)sample24 + 8388608LL) * scale);
        return audio_fp_from_ratio(&f, num, 8388608LL, flags);
    }
    if (f.is_signed) {
        return audio_fp_from_ratio(&f, (int64_t)sample24, 8388608LL, flags);
    }
    return audio_fp_from_u_ratio(&f, (uint64_t)((int64_t)sample24 + 8388608LL), 16777216ULL, flags);
}

audio_fp_t audio_fp_pcm_s32_to_fp(const audio_fp_format_t *fmt, int32_t sample32, uint32_t *flags) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return audio_fp_zero();
    }
    if (f.frac_bits == 0u) {
        uint8_t scale_bits = (f.total_bits > 1u) ? (f.total_bits - 1u) : 0u;
        if (scale_bits > 31u) scale_bits = 31u;
        int64_t scale = (int64_t)(1ULL << scale_bits);
        int64_t s = (int64_t)sample32;
        if (!f.is_signed) s += 2147483648LL;
        /* Avoid i64 overflow when scale = 2^31 and s ~ 2^31 */
        audio_u128_t prod = u128_mul_u64((s < 0) ? ((~(uint64_t)s) + 1ULL) : (uint64_t)s, (uint64_t)scale);
        bool neg = (s < 0);
        bool inexact = false;
        audio_u128_t q = u128_div_round(prod, 2147483648ULL, neg, (audio_fp_round_t)f.round_mode, &inexact);
        return fp_pack_u128(&f, q, neg, false, inexact, flags);
    }
    if (f.is_signed) {
        return audio_fp_from_ratio(&f, (int64_t)sample32, 2147483648LL, flags);
    }
    return audio_fp_from_u_ratio(&f, (uint64_t)((int64_t)sample32 + 2147483648LL), 4294967296ULL, flags);
}

audio_fp_t audio_fp_pcm_scale_vol(const audio_fp_format_t *fmt, audio_fp_t sample,
                                  uint32_t vol_num, uint32_t vol_den, uint32_t *flags) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return audio_fp_zero();
    }
    if (f.is_signed) {
        return audio_fp_scale_ratio(&f, sample, (int64_t)vol_num, (int64_t)vol_den, flags);
    }
    /* Unsigned: scale deviation around midpoint so silence stays exact at midpoint. */
    audio_fp_t mid = audio_fp_pcm_midpoint(&f);
    int64_t delta = (int64_t)(sample.raw & fp_mask_bits(f.total_bits)) - (int64_t)mid.raw;
    bool dneg = (delta < 0);
    uint64_t dmag = dneg ? ((~(uint64_t)delta) + 1ULL) : (uint64_t)delta;
    audio_u128_t prod = u128_mul_u64(dmag, (uint64_t)vol_num);
    bool inexact = false;
    audio_u128_t scaled = u128_div_round(prod, (uint64_t)vol_den, dneg, (audio_fp_round_t)f.round_mode, &inexact);
    if (inexact && flags) *flags |= AUDIO_FP_FLAG_INEXACT;

    audio_u128_t mid128 = u128_from_u64(mid.raw);
    if (!dneg) {
        return fp_pack_u128(&f, u128_add(mid128, scaled), false, false, false, flags);
    } else if (u128_cmp(mid128, scaled) >= 0) {
        return fp_pack_u128(&f, u128_sub(mid128, scaled), false, false, false, flags);
    } else {
        return fp_pack_u128(&f, u128_sub(scaled, mid128), true, false, false, flags);
    }
}

audio_fp_t audio_fp_pcm_mix_add(const audio_fp_format_t *fmt, audio_fp_t acc,
                                audio_fp_t sample, uint32_t *flags) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return acc;
    }
    if (f.is_signed) {
        return audio_fp_add(&f, acc, sample, flags);
    }
    /* Unsigned: accumulate sample deviation relative to midpoint around acc in 128-bit before packing. */
    audio_fp_t mid = audio_fp_pcm_midpoint(&f);
    uint64_t ua = acc.raw & fp_mask_bits(f.total_bits);
    uint64_t ub = sample.raw & fp_mask_bits(f.total_bits);
    audio_u128_t sum = u128_add(u128_from_u64(ua), u128_from_u64(ub));
    audio_u128_t umid = u128_from_u64(mid.raw);
    if (u128_cmp(sum, umid) >= 0) {
        return fp_pack_u128(&f, u128_sub(sum, umid), false, false, false, flags);
    }
    return fp_pack_u128(&f, u128_sub(umid, sum), true, false, false, flags);
}

int16_t audio_fp_to_pcm_s16(const audio_fp_format_t *fmt, audio_fp_t val, uint32_t *flags) {
    audio_fp_format_t f;
    if (!audio_fp_format_normalize(fmt, &f)) {
        if (flags) *flags |= AUDIO_FP_FLAG_INVALID_FMT;
        return 0;
    }

    int64_t out = 0;
    if (f.frac_bits == 0u) {
        uint8_t scale_bits = (f.total_bits > 1u) ? (f.total_bits - 1u) : 0u;
        if (scale_bits > 31u) scale_bits = 31u;
        uint64_t scale = 1ULL << scale_bits;
        bool neg = false;
        uint64_t mag = fp_unpack(&f, val, &neg);
        if (!f.is_signed) {
            int64_t centered = (int64_t)mag - (int64_t)(1ULL << scale_bits);
            neg = (centered < 0);
            mag = neg ? ((~(uint64_t)centered) + 1ULL) : (uint64_t)centered;
        }
        audio_u128_t prod = u128_mul_u64(mag, 32768ULL);
        bool inexact = false;
        audio_u128_t q = u128_div_round(prod, scale, neg, (audio_fp_round_t)f.round_mode, &inexact);
        if (inexact && flags) *flags |= AUDIO_FP_FLAG_INEXACT;
        if (q.hi != 0ULL || q.lo > 32768ULL) {
            if (flags) *flags |= AUDIO_FP_FLAG_OVERFLOW;
            return neg ? (int16_t)-32768 : (int16_t)32767;
        }
        out = neg ? -(int64_t)q.lo : (int64_t)q.lo;
    } else {
        bool neg = false;
        uint64_t mag = fp_unpack(&f, val, &neg);
        if (!f.is_signed) {
            uint64_t mid = 1ULL << (f.frac_bits - 1u);
            if (mag >= mid) {
                mag -= mid;
                neg = false;
            } else {
                mag = mid - mag;
                neg = true;
            }
            /* Unsigned [0, 1) has +/-0.5 around midpoint, so multiply by 65536 (1 << 16). */
            audio_u128_t scaled = u128_mul_u64(mag, 65536ULL);
            bool inexact = false;
            audio_u128_t q = u128_shr_round(scaled, f.frac_bits, neg,
                                            (audio_fp_round_t)f.round_mode, &inexact);
            if (inexact && flags) *flags |= AUDIO_FP_FLAG_INEXACT;
            if (q.hi != 0ULL || q.lo > 32768ULL) {
                if (flags) *flags |= AUDIO_FP_FLAG_OVERFLOW;
                return neg ? (int16_t)-32768 : (int16_t)32767;
            }
            out = neg ? -(int64_t)q.lo : (int64_t)q.lo;
        } else {
            audio_u128_t scaled = u128_mul_u64(mag, 32768ULL);
            bool inexact = false;
            audio_u128_t q = u128_shr_round(scaled, f.frac_bits, neg,
                                            (audio_fp_round_t)f.round_mode, &inexact);
            if (inexact && flags) *flags |= AUDIO_FP_FLAG_INEXACT;
            if (q.hi != 0ULL || q.lo > 32768ULL) {
                if (flags) *flags |= AUDIO_FP_FLAG_OVERFLOW;
                return neg ? (int16_t)-32768 : (int16_t)32767;
            }
            out = neg ? -(int64_t)q.lo : (int64_t)q.lo;
        }
    }

    if (out > 32767) return 32767;
    if (out < -32768) return -32768;
    return (int16_t)out;
}
