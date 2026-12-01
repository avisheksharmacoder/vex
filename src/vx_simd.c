#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "vx_simd.h"
#include "vx_simd_num_common.h"
#include "vx_simd_str_common.h"

#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_MSC_VER)
#include <cpuid.h>
#elif defined(_MSC_VER) && (defined(__x86_64__) || defined(_M_X64))
#include <intrin.h>
#endif

#if defined(__x86_64__) || defined(_M_X64)
extern uint32_t vx_simd_avx2_filter_str_eq(const vx_strview_t *col, const vx_strpool_t *pool,
                                            const uint64_t *validity, const vx_sel_t *in_sel,
                                            vx_sel_t *out_sel, const uint8_t *rhs, int32_t rhs_len,
                                            bool negate);
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
extern uint32_t vx_simd_neon_filter_str_eq(const vx_strview_t *col, const vx_strpool_t *pool,
                                            const uint64_t *validity, const vx_sel_t *in_sel,
                                            vx_sel_t *out_sel, const uint8_t *rhs, int32_t rhs_len,
                                            bool negate);
#endif

/* ============================================================================
 * Portable Scalar Reference Kernels (zero SIMD instructions)
 * ============================================================================ */

static uint32_t vx_scalar_filter_i64(const int64_t *col, const uint64_t *validity,
                                     const vx_sel_t *in_sel, vx_sel_t *out_sel,
                                     vx_cmp_op_t op, int64_t rhs) {
    if (in_sel->count == 0u) {
        out_sel->count       = 0u;
        out_sel->is_identity = true;
        return 0u;
    }
    return vx_simd_scalar_filter_i64_ref(col, validity, in_sel, out_sel, op, rhs);
}

static uint32_t vx_scalar_filter_u64(const uint64_t *col, const uint64_t *validity,
                                     const vx_sel_t *in_sel, vx_sel_t *out_sel,
                                     vx_cmp_op_t op, uint64_t rhs) {
    if (in_sel->count == 0u) {
        out_sel->count       = 0u;
        out_sel->is_identity = true;
        return 0u;
    }
    return vx_simd_scalar_filter_u64_ref(col, validity, in_sel, out_sel, op, rhs);
}

static uint32_t vx_scalar_filter_f64(const double *col, const uint64_t *validity,
                                     const vx_sel_t *in_sel, vx_sel_t *out_sel,
                                     vx_cmp_op_t op, double rhs) {
    if (in_sel->count == 0u) {
        out_sel->count       = 0u;
        out_sel->is_identity = true;
        return 0u;
    }
    return vx_simd_scalar_filter_f64_ref(col, validity, in_sel, out_sel, op, rhs);
}

static uint32_t vx_scalar_filter_bool(const uint8_t *col, const uint64_t *validity,
                                      const vx_sel_t *in_sel, vx_sel_t *out_sel,
                                      vx_cmp_op_t op, uint8_t rhs) {
    const uint32_t n = in_sel->count;
    if (n == 0u) {
        out_sel->count       = 0u;
        out_sel->is_identity = true;
        return 0u;
    }

    const bool    in_id = in_sel->is_identity;
    const uint8_t b     = (uint8_t)(rhs != 0u);
    uint32_t      out_n = 0u;

    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t r = in_id ? i : in_sel->idx[i];
        if (!vx_num_valid_bit(validity, r)) continue;

        uint8_t a     = (uint8_t)(col[r] != 0u);
        bool    match = false;
        switch (op) {
        case VX_CMP_EQ: match = (a == b); break;
        case VX_CMP_NE: match = (a != b); break;
        case VX_CMP_LT: match = (a <  b); break;
        case VX_CMP_LE: match = (a <= b); break;
        case VX_CMP_GT: match = (a >  b); break;
        case VX_CMP_GE: match = (a >= b); break;
        }
        if (match) out_sel->idx[out_n++] = r;
    }

    out_sel->count       = out_n;
    out_sel->is_identity = (in_id && out_n == n);
    return out_n;
}

static uint32_t vx_scalar_filter_str_eq(const vx_strview_t *col, const vx_strpool_t *pool,
                                        const uint64_t *validity, const vx_sel_t *in_sel,
                                        vx_sel_t *out_sel, const uint8_t *rhs, int32_t rhs_len,
                                        bool negate) {
    const uint32_t n = in_sel->count;
    if (n == 0u) {
        out_sel->count       = 0u;
        out_sel->is_identity = true;
        return 0u;
    }
    if (rhs_len < 0) {
        out_sel->count       = 0u;
        out_sel->is_identity = false;
        return 0u;
    }

    const bool   in_id  = in_sel->is_identity;
    vx_strview_t target = vx_make_str_target(rhs, rhs_len);
    uint32_t     out_n  = vx_str_eq_tail(col, pool, validity, in_sel, out_sel,
                                         target, rhs, rhs_len, negate, 0u, n, 0u);
    out_sel->count       = out_n;
    out_sel->is_identity = (in_id && out_n == n);
    return out_n;
}

static uint32_t vx_scalar_filter_null(const uint64_t *validity, const vx_sel_t *in_sel,
                                      vx_sel_t *out_sel, bool want_null) {
    const uint32_t n = in_sel->count;
    if (n == 0u) {
        out_sel->count       = 0u;
        out_sel->is_identity = true;
        return 0u;
    }

    const bool in_id = in_sel->is_identity;
    if (!validity) {
        if (want_null) {
            out_sel->count       = 0u;
            out_sel->is_identity = false;
            return 0u;
        }
        if (out_sel != in_sel) {
            if (in_id) {
                for (uint32_t i = 0u; i < n; ++i) out_sel->idx[i] = i;
            } else {
                memcpy(out_sel->idx, in_sel->idx, (size_t)n * sizeof(uint32_t));
            }
        }
        out_sel->count       = n;
        out_sel->is_identity = in_id;
        return n;
    }

    uint32_t out_n = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t r        = in_id ? i : in_sel->idx[i];
        bool     is_valid = ((validity[r >> 6] >> (r & 63u)) & 1ULL) != 0ULL;
        if (want_null ? !is_valid : is_valid) {
            out_sel->idx[out_n++] = r;
        }
    }

    out_sel->count       = out_n;
    out_sel->is_identity = (in_id && out_n == n);
    return out_n;
}

static int64_t vx_scalar_sum_i64(const int64_t *col, const uint64_t *validity,
                                 const vx_sel_t *sel, uint64_t *out_valid_n) {
    const uint32_t n       = sel->count;
    const bool     in_id   = sel->is_identity;
    uint64_t       acc     = 0ULL; /* unsigned accumulation avoids signed overflow UB */
    uint64_t       valid_n = 0ULL;

    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t r = in_id ? i : sel->idx[i];
        if (!vx_num_valid_bit(validity, r)) continue;
        acc += (uint64_t)col[r];
        valid_n++;
    }

    if (out_valid_n) *out_valid_n = valid_n;
    return vx_u64_to_i64_bits(acc);
}

static uint64_t vx_scalar_sum_u64(const uint64_t *col, const uint64_t *validity,
                                  const vx_sel_t *sel, uint64_t *out_valid_n) {
    const uint32_t n       = sel->count;
    const bool     in_id   = sel->is_identity;
    uint64_t       acc     = 0ULL;
    uint64_t       valid_n = 0ULL;

    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t r = in_id ? i : sel->idx[i];
        if (!vx_num_valid_bit(validity, r)) continue;
        acc += col[r];
        valid_n++;
    }

    if (out_valid_n) *out_valid_n = valid_n;
    return acc;
}

static double vx_scalar_sum_f64(const double *col, const uint64_t *validity,
                                const vx_sel_t *sel, uint64_t *out_valid_n) {
    return vx_simd_scalar_sum_f64_ref(col, validity, sel, out_valid_n);
}

static vx_agg_minmax_i64_t vx_scalar_minmax_i64(const int64_t *col, const uint64_t *validity,
                                                const vx_sel_t *sel) {
    vx_agg_minmax_i64_t acc = { .min_v = INT64_MAX, .max_v = INT64_MIN, .valid_n = 0ULL };
    const uint32_t      n   = sel->count;
    const bool          id  = sel->is_identity;

    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t r = id ? i : sel->idx[i];
        if (!vx_num_valid_bit(validity, r)) continue;
        int64_t v = col[r];
        if (acc.valid_n == 0ULL) {
            acc.min_v = v;
            acc.max_v = v;
        } else {
            if (v < acc.min_v) acc.min_v = v;
            if (v > acc.max_v) acc.max_v = v;
        }
        acc.valid_n++;
    }

    if (acc.valid_n == 0ULL) {
        acc.min_v = 0;
        acc.max_v = 0;
    }
    return acc;
}

static vx_agg_minmax_u64_t vx_scalar_minmax_u64(const uint64_t *col, const uint64_t *validity,
                                                const vx_sel_t *sel) {
    vx_agg_minmax_u64_t acc = { .min_v = UINT64_MAX, .max_v = 0ULL, .valid_n = 0ULL };
    const uint32_t      n   = sel->count;
    const bool          id  = sel->is_identity;

    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t r = id ? i : sel->idx[i];
        if (!vx_num_valid_bit(validity, r)) continue;
        uint64_t v = col[r];
        if (acc.valid_n == 0ULL) {
            acc.min_v = v;
            acc.max_v = v;
        } else {
            if (v < acc.min_v) acc.min_v = v;
            if (v > acc.max_v) acc.max_v = v;
        }
        acc.valid_n++;
    }

    if (acc.valid_n == 0ULL) {
        acc.min_v = 0ULL;
        acc.max_v = 0ULL;
    }
    return acc;
}

static vx_agg_minmax_f64_t vx_scalar_minmax_f64(const double *col, const uint64_t *validity,
                                                const vx_sel_t *sel) {
    return vx_simd_scalar_minmax_f64_ref(col, validity, sel);
}

/* ============================================================================
 * Exported ISA Vtables & Runtime CPUID / XGETBV Dispatch
 * ============================================================================ */

const vx_simd_ops_t VX_SIMD_SCALAR = {
    .isa_name      = "scalar",
    .filter_i64    = vx_scalar_filter_i64,
    .filter_u64    = vx_scalar_filter_u64,
    .filter_f64    = vx_scalar_filter_f64,
    .filter_bool   = vx_scalar_filter_bool,
    .filter_str_eq = vx_scalar_filter_str_eq,
    .filter_null   = vx_scalar_filter_null,
    .sum_i64       = vx_scalar_sum_i64,
    .sum_u64       = vx_scalar_sum_u64,
    .sum_f64       = vx_scalar_sum_f64,
    .minmax_i64    = vx_scalar_minmax_i64,
    .minmax_u64    = vx_scalar_minmax_u64,
    .minmax_f64    = vx_scalar_minmax_f64
};

#if defined(__x86_64__) || defined(_M_X64)
const vx_simd_ops_t VX_SIMD_AVX2 = {
    .isa_name      = "avx2",
    .filter_i64    = vx_simd_avx2_filter_i64,
    .filter_u64    = vx_simd_avx2_filter_u64,
    .filter_f64    = vx_simd_avx2_filter_f64,
    .filter_bool   = vx_scalar_filter_bool,
    .filter_str_eq = vx_simd_avx2_filter_str_eq,
    .filter_null   = vx_scalar_filter_null,
    .sum_i64       = vx_scalar_sum_i64,
    .sum_u64       = vx_scalar_sum_u64,
    .sum_f64       = vx_simd_avx2_sum_f64,
    .minmax_i64    = vx_scalar_minmax_i64,
    .minmax_u64    = vx_scalar_minmax_u64,
    .minmax_f64    = vx_simd_avx2_minmax_f64
};

static bool vx_cpu_has_avx2(void) {
#if defined(_MSC_VER)
    int info[4] = { 0, 0, 0, 0 };
    __cpuid(info, 0);
    if (info[0] < 7) return false;

    __cpuid(info, 1);
    const int osxsave_avx = (1 << 27) | (1 << 28);
    if ((info[2] & osxsave_avx) != osxsave_avx) return false;

    /* OS must save XMM (bit 1) + YMM (bit 2) registers across context switches */
    if ((_xgetbv(0) & 0x6ULL) != 0x6ULL) return false;

    __cpuidex(info, 7, 0);
    return (info[1] & (1 << 5)) != 0;
#else
    uint32_t eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    if (__get_cpuid_max(0u, NULL) < 7u) return false;
    if (!__get_cpuid(1u, &eax, &ebx, &ecx, &edx)) return false;

    const uint32_t osxsave_avx = (1u << 27) | (1u << 28);
    if ((ecx & osxsave_avx) != osxsave_avx) return false;

    uint32_t xcr0_lo = 0u, xcr0_hi = 0u;
    __asm__ __volatile__("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0u));
    (void)xcr0_hi;
    if ((xcr0_lo & 0x6u) != 0x6u) return false;

    if (!__get_cpuid_count(7u, 0u, &eax, &ebx, &ecx, &edx)) return false;
    return (ebx & (1u << 5)) != 0u;
#endif
}
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
const vx_simd_ops_t VX_SIMD_NEON = {
    .isa_name      = "neon",
    .filter_i64    = vx_simd_neon_filter_i64,
    .filter_u64    = vx_simd_neon_filter_u64,
    .filter_f64    = vx_simd_neon_filter_f64,
    .filter_bool   = vx_scalar_filter_bool,
    .filter_str_eq = vx_simd_neon_filter_str_eq,
    .filter_null   = vx_scalar_filter_null,
    .sum_i64       = vx_scalar_sum_i64,
    .sum_u64       = vx_scalar_sum_u64,
    .sum_f64       = vx_simd_neon_sum_f64,
    .minmax_i64    = vx_scalar_minmax_i64,
    .minmax_u64    = vx_scalar_minmax_u64,
    .minmax_f64    = vx_simd_neon_minmax_f64
};
#endif

static pthread_once_t      g_simd_once = PTHREAD_ONCE_INIT;
static const vx_simd_ops_t *g_simd_ops = &VX_SIMD_SCALAR;

static void vx_simd_detect_once(void) {
    const vx_simd_ops_t *detected = &VX_SIMD_SCALAR;

#if defined(__x86_64__) || defined(_M_X64)
    if (vx_cpu_has_avx2()) {
        detected = &VX_SIMD_AVX2;
    }
#elif defined(__aarch64__) || defined(_M_ARM64)
    detected = &VX_SIMD_NEON;
#endif

    const char *force = getenv("VEX_SIMD_FORCE");
    if (force && *force != '\0') {
        if (strcmp(force, "scalar") == 0) {
            g_simd_ops = &VX_SIMD_SCALAR;
            return;
        }
#if defined(__x86_64__) || defined(_M_X64)
        if (strcmp(force, "avx2") == 0) {
            g_simd_ops = vx_cpu_has_avx2() ? &VX_SIMD_AVX2 : &VX_SIMD_SCALAR;
            return;
        }
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
        if (strcmp(force, "neon") == 0) {
            g_simd_ops = &VX_SIMD_NEON;
            return;
        }
#endif
    }

    g_simd_ops = detected;
}

const vx_simd_ops_t *vx_simd_detect(void) {
    pthread_once(&g_simd_once, vx_simd_detect_once);
    return g_simd_ops;
}

const vx_simd_ops_t *vx_simd_scalar_ops(void) {
    return &VX_SIMD_SCALAR;
}
