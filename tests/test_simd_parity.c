#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vx_simd.h"

/* Deterministic SplitMix64 PRNG so failures reproduce identically across machines. */
static uint64_t g_rng = 0x9e3779b97f4a7c15ULL;

static uint64_t next_u64(void) {
    uint64_t z = (g_rng += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static void fill_sel(vx_sel_t *sel, uint32_t phys_n, bool sparse) {
    memset(sel, 0, sizeof(*sel));
    if (!sparse) {
        sel->is_identity = true;
        sel->count       = phys_n;
        for (uint32_t i = 0u; i < phys_n; ++i) sel->idx[i] = i;
        return;
    }
    sel->is_identity = false;
    uint32_t cnt     = 0u;
    for (uint32_t i = 0u; i < phys_n; ++i) {
        if ((next_u64() & 3ULL) != 0ULL) sel->idx[cnt++] = i; /* ~75% sparse selection */
    }
    sel->count = cnt;
}

static void fill_validity(uint64_t *val, uint32_t n, int mode) {
    /* mode 0: all valid | mode 1: mixed ~20% NULL | mode 2: all NULL */
    memset(val, 0, VX_BITMAP_WORDS * sizeof(uint64_t));
    if (mode == 2) return;
    for (uint32_t i = 0u; i < n; ++i) {
        if (mode == 0 || (next_u64() % 5ULL) != 0ULL) {
            val[i >> 6] |= (1ULL << (i & 63u));
        }
    }
}

static void assert_sel_eq(const char *tag, uint32_t nr, const vx_sel_t *ref_sel,
                          uint32_t nh, const vx_sel_t *hw_sel) {
    if (nr != nh || ref_sel->count != nr || hw_sel->count != nh ||
        ref_sel->is_identity != hw_sel->is_identity ||
        (nr > 0u && memcmp(ref_sel->idx, hw_sel->idx, (size_t)nr * sizeof(uint32_t)) != 0)) {
        fprintf(stderr,
                "[FAIL] %s mismatch: ref_n=%u (id=%d) hw_n=%u (id=%d)\n",
                tag, nr, (int)ref_sel->is_identity, nh, (int)hw_sel->is_identity);
        abort();
    }
}

static void assert_f64_bits_or_nan(const char *tag, double ref_v, double hw_v) {
    if (isnan(ref_v) && isnan(hw_v)) return;
    if (memcmp(&ref_v, &hw_v, sizeof(double)) != 0) {
        fprintf(stderr, "[FAIL] %s f64 mismatch: ref=%.17g hw=%.17g\n", tag, ref_v, hw_v);
        abort();
    }
}

static vx_strview_t make_strview_entry(const char *s, uint8_t *pool_buf, size_t *pool_used,
                                       int32_t buf_idx) {
    vx_strview_t sv;
    memset(&sv, 0, sizeof(sv));
    size_t slen = strlen(s);
    if (slen <= VX_STR_INLINE_MAX) {
        sv.inl.len = (int32_t)slen;
        if (slen > 0u) memcpy(sv.inl.data, s, slen);
    } else {
        size_t off = *pool_used;
        memcpy(pool_buf + off, s, slen);
        *pool_used += slen;
        sv.out.len = (int32_t)slen;
        memcpy(sv.out.prefix, s, 4u);
        sv.out.buf_idx = buf_idx;
        sv.out.offset  = (int32_t)off;
    }
    return sv;
}

static void test_numeric_and_null_for_shape(const vx_simd_ops_t *ref, const vx_simd_ops_t *hw,
                                            uint32_t n, bool sparse, int null_mode) {
    static int64_t  d_i64[VX_BATCH_CAP];
    static uint64_t d_u64[VX_BATCH_CAP];
    static double   d_f64[VX_BATCH_CAP];
    static double   d_f64_fin[VX_BATCH_CAP];
    static double   d_f64_null_nan[VX_BATCH_CAP];
    static uint8_t  d_bool[VX_BATCH_CAP];
    static uint64_t val_bits[VX_BITMAP_WORDS];
    static vx_sel_t in_sel;
    static vx_sel_t out_ref;
    static vx_sel_t out_hw;
    static vx_sel_t alias_sel;

    const uint64_t *val = (null_mode == -1) ? NULL : val_bits;
    if (val) fill_validity(val_bits, n, null_mode);

    fill_sel(&in_sel, n, sparse);

    static const int64_t k_edge_i64[] = {
        INT64_MIN, INT64_MIN + 1, -1, 0, 1, 42, INT64_MAX - 1, INT64_MAX
    };
    static const uint64_t k_edge_u64[] = {
        0ULL, 1ULL, (1ULL << 63) - 1ULL, 1ULL << 63, UINT64_MAX - 1ULL, UINT64_MAX
    };
    static const double k_edge_f64[] = {
        -INFINITY, -1e100, -1.5, -0.0, 0.0, 1.5, 1e100, INFINITY, (double)NAN
    };

    for (uint32_t i = 0u; i < n; ++i) {
        d_i64[i]  = (i < 8u) ? k_edge_i64[i] : (int64_t)next_u64();
        d_u64[i]  = (i < 6u) ? k_edge_u64[i] : next_u64();
        d_f64[i]  = (i < 9u) ? k_edge_f64[i]
                             : ((double)((int64_t)(next_u64() % 20001ULL) - 10000LL) * 0.25);
        d_f64_fin[i] = isfinite(d_f64[i]) ? d_f64[i] : ((i & 1u) ? -0.0 : 0.0);
        if (val && ((val[i >> 6] >> (i & 63u)) & 1ULL) == 0ULL) {
            /* Inject NaN/+Inf into NULL lanes to verify bitwise NULL masking */
            d_f64_null_nan[i] = (i & 1u) ? (double)NAN : (double)INFINITY;
        } else {
            d_f64_null_nan[i] = d_f64_fin[i];
        }
        d_bool[i] = (uint8_t)(next_u64() & 1ULL);
    }

    /* 1. Filter parity across all 6 comparison operators & adversarial literals */
    const int64_t  i64_lits[]  = { INT64_MIN, -1, 0, 42, INT64_MAX };
    const uint64_t u64_lits[]  = { 0ULL, (1ULL << 63) - 1ULL, 1ULL << 63, UINT64_MAX };
    const double   f64_lits[]  = { -INFINITY, -0.0, 0.0, 1.5, INFINITY, (double)NAN };
    const uint8_t  bool_lits[] = { 0u, 1u };

    for (uint8_t op_i = 0u; op_i <= VX_CMP_GE; ++op_i) {
        vx_cmp_op_t op = (vx_cmp_op_t)op_i;

        for (size_t li = 0u; li < sizeof(i64_lits) / sizeof(i64_lits[0]); ++li) {
            memset(&out_ref, 0, sizeof(out_ref));
            memset(&out_hw, 0, sizeof(out_hw));
            uint32_t nr = ref->filter_i64(d_i64, val, &in_sel, &out_ref, op, i64_lits[li]);
            uint32_t nh = hw->filter_i64(d_i64, val, &in_sel, &out_hw, op, i64_lits[li]);
            assert_sel_eq("filter_i64", nr, &out_ref, nh, &out_hw);

            /* Verify in_sel == out_sel in-place aliasing safety */
            alias_sel = in_sel;
            uint32_t na = hw->filter_i64(d_i64, val, &alias_sel, &alias_sel, op, i64_lits[li]);
            assert_sel_eq("filter_i64_inplace", nr, &out_ref, na, &alias_sel);
        }

        for (size_t li = 0u; li < sizeof(u64_lits) / sizeof(u64_lits[0]); ++li) {
            memset(&out_ref, 0, sizeof(out_ref));
            memset(&out_hw, 0, sizeof(out_hw));
            uint32_t nr = ref->filter_u64(d_u64, val, &in_sel, &out_ref, op, u64_lits[li]);
            uint32_t nh = hw->filter_u64(d_u64, val, &in_sel, &out_hw, op, u64_lits[li]);
            assert_sel_eq("filter_u64", nr, &out_ref, nh, &out_hw);
        }

        for (size_t li = 0u; li < sizeof(f64_lits) / sizeof(f64_lits[0]); ++li) {
            memset(&out_ref, 0, sizeof(out_ref));
            memset(&out_hw, 0, sizeof(out_hw));
            uint32_t nr = ref->filter_f64(d_f64, val, &in_sel, &out_ref, op, f64_lits[li]);
            uint32_t nh = hw->filter_f64(d_f64, val, &in_sel, &out_hw, op, f64_lits[li]);
            assert_sel_eq("filter_f64", nr, &out_ref, nh, &out_hw);

            alias_sel = in_sel;
            uint32_t na = hw->filter_f64(d_f64, val, &alias_sel, &alias_sel, op, f64_lits[li]);
            assert_sel_eq("filter_f64_inplace", nr, &out_ref, na, &alias_sel);
        }

        for (size_t li = 0u; li < sizeof(bool_lits) / sizeof(bool_lits[0]); ++li) {
            memset(&out_ref, 0, sizeof(out_ref));
            memset(&out_hw, 0, sizeof(out_hw));
            uint32_t nr = ref->filter_bool(d_bool, val, &in_sel, &out_ref, op, bool_lits[li]);
            uint32_t nh = hw->filter_bool(d_bool, val, &in_sel, &out_hw, op, bool_lits[li]);
            assert_sel_eq("filter_bool", nr, &out_ref, nh, &out_hw);
        }
    }

    /* 2. IS NULL / IS NOT NULL filter parity */
    for (int want_null = 0; want_null <= 1; ++want_null) {
        memset(&out_ref, 0, sizeof(out_ref));
        memset(&out_hw, 0, sizeof(out_hw));
        uint32_t nr = ref->filter_null(val, &in_sel, &out_ref, want_null != 0);
        uint32_t nh = hw->filter_null(val, &in_sel, &out_hw, want_null != 0);
        assert_sel_eq("filter_null", nr, &out_ref, nh, &out_hw);

        alias_sel = in_sel;
        uint32_t na = hw->filter_null(val, &alias_sel, &alias_sel, want_null != 0);
        assert_sel_eq("filter_null_inplace", nr, &out_ref, na, &alias_sel);
    }

    /* 3. Sum reductions (bit-exact i64/u64 + 4-lane IEEE-754 bit-exact f64 & NULL-masked NaN) */
    uint64_t ci_ref = 77u, ci_hw = 77u;
    int64_t  si_ref = ref->sum_i64(d_i64, val, &in_sel, &ci_ref);
    int64_t  si_hw  = hw->sum_i64(d_i64, val, &in_sel, &ci_hw);
    assert(ci_ref == ci_hw && si_ref == si_hw);

    uint64_t cu_ref = 88u, cu_hw = 88u;
    uint64_t su_ref = ref->sum_u64(d_u64, val, &in_sel, &cu_ref);
    uint64_t su_hw  = hw->sum_u64(d_u64, val, &in_sel, &cu_hw);
    assert(cu_ref == cu_hw && su_ref == su_hw);

    uint64_t cf_ref = 99u, cf_hw = 99u;
    double   sf_ref = ref->sum_f64(d_f64_null_nan, val, &in_sel, &cf_ref);
    double   sf_hw  = hw->sum_f64(d_f64_null_nan, val, &in_sel, &cf_hw);
    assert(cf_ref == cf_hw);
    assert(!isnan(sf_ref) && !isnan(sf_hw));
    assert(isfinite(sf_ref) && isfinite(sf_hw));
    assert_f64_bits_or_nan("sum_f64_null_nan", sf_ref, sf_hw);

    uint64_t cf_all_ref = 0u, cf_all_hw = 0u;
    double   sf_all_ref = ref->sum_f64(d_f64, val, &in_sel, &cf_all_ref);
    double   sf_all_hw  = hw->sum_f64(d_f64, val, &in_sel, &cf_all_hw);
    assert(cf_all_ref == cf_all_hw);
    assert_f64_bits_or_nan("sum_f64_all", sf_all_ref, sf_all_hw);

    /* 4. Min/Max reductions (strict bit-exact, NaN-propagating, NULL-safe, -0.0 < +0.0) */
    vx_agg_minmax_i64_t mmi_ref = ref->minmax_i64(d_i64, val, &in_sel);
    vx_agg_minmax_i64_t mmi_hw  = hw->minmax_i64(d_i64, val, &in_sel);
    assert(mmi_ref.valid_n == mmi_hw.valid_n &&
           mmi_ref.min_v == mmi_hw.min_v && mmi_ref.max_v == mmi_hw.max_v);

    vx_agg_minmax_u64_t mmu_ref = ref->minmax_u64(d_u64, val, &in_sel);
    vx_agg_minmax_u64_t mmu_hw  = hw->minmax_u64(d_u64, val, &in_sel);
    assert(mmu_ref.valid_n == mmu_hw.valid_n &&
           mmu_ref.min_v == mmu_hw.min_v && mmu_ref.max_v == mmu_hw.max_v);

    vx_agg_minmax_f64_t mmf_ref = ref->minmax_f64(d_f64, val, &in_sel);
    vx_agg_minmax_f64_t mmf_hw  = hw->minmax_f64(d_f64, val, &in_sel);
    assert(mmf_ref.valid_n == mmf_hw.valid_n);
    assert_f64_bits_or_nan("minmax_f64.min", mmf_ref.min_v, mmf_hw.min_v);
    assert_f64_bits_or_nan("minmax_f64.max", mmf_ref.max_v, mmf_hw.max_v);

    vx_agg_minmax_f64_t mmnn_ref = ref->minmax_f64(d_f64_null_nan, val, &in_sel);
    vx_agg_minmax_f64_t mmnn_hw  = hw->minmax_f64(d_f64_null_nan, val, &in_sel);
    assert(mmnn_ref.valid_n == mmnn_hw.valid_n);
    assert(!isnan(mmnn_ref.min_v) && !isnan(mmnn_hw.min_v));
    assert_f64_bits_or_nan("minmax_f64_null_nan.min", mmnn_ref.min_v, mmnn_hw.min_v);
    assert_f64_bits_or_nan("minmax_f64_null_nan.max", mmnn_ref.max_v, mmnn_hw.max_v);
}

static void test_str_filter_for_shape(const vx_simd_ops_t *ref, const vx_simd_ops_t *hw,
                                      uint32_t n, bool sparse, int null_mode) {
    static vx_strview_t d_str[VX_BATCH_CAP];
    static uint8_t      ool_buf[VX_BATCH_CAP * 40u];
    static uint64_t     val_bits[VX_BITMAP_WORDS];
    static vx_sel_t     in_sel;
    static vx_sel_t     out_ref;
    static vx_sel_t     out_hw;
    static vx_sel_t     alias_sel;

    static const char *const k_corpus[] = {
        "",
        "a",
        "alpha",
        "exact_12_byt",
        "shared_prefix_tail_match_12345",
        "shared_prefix_tail_other_12345",
        "shared_prefix_tail_match_123456",
        "completely_different_long_utf8_payload"
    };

    size_t pool_used = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        const char *s = k_corpus[(size_t)(next_u64() % (sizeof(k_corpus) / sizeof(k_corpus[0])))];
        d_str[i] = make_strview_entry(s, ool_buf, &pool_used, 0);
    }

    const uint8_t *ptrs[1] = { ool_buf };
    int64_t        lens[1] = { (int64_t)pool_used };
    vx_strpool_t   pool    = { .ptrs = ptrs, .lens = lens, .owners = NULL, .nbufs = 1u, .cap = 1u };

    const uint64_t *val = (null_mode == -1) ? NULL : val_bits;
    if (val) fill_validity(val_bits, n, null_mode);

    fill_sel(&in_sel, n, sparse);

    static const char *const k_targets[] = {
        "",
        "alpha",
        "exact_12_byt",
        "shared_prefix_tail_match_12345",
        "nonexistent_probe_key"
    };

    for (size_t ti = 0u; ti < sizeof(k_targets) / sizeof(k_targets[0]); ++ti) {
        const uint8_t *rhs     = (const uint8_t *)k_targets[ti];
        int32_t        rhs_len = (int32_t)strlen(k_targets[ti]);

        for (int neg = 0; neg <= 1; ++neg) {
            memset(&out_ref, 0, sizeof(out_ref));
            memset(&out_hw, 0, sizeof(out_hw));
            uint32_t nr = ref->filter_str_eq(d_str, &pool, val, &in_sel, &out_ref, rhs, rhs_len, neg != 0);
            uint32_t nh = hw->filter_str_eq(d_str, &pool, val, &in_sel, &out_hw, rhs, rhs_len, neg != 0);
            assert_sel_eq("filter_str_eq", nr, &out_ref, nh, &out_hw);

            alias_sel = in_sel;
            uint32_t na = hw->filter_str_eq(d_str, &pool, val, &alias_sel, &alias_sel, rhs, rhs_len, neg != 0);
            assert_sel_eq("filter_str_eq_inplace", nr, &out_ref, na, &alias_sel);
        }
    }
}

int main(void) {
    const vx_simd_ops_t *ref = vx_simd_scalar_ops();
    const vx_simd_ops_t *hw  = vx_simd_detect();
    assert(ref != NULL && hw != NULL && strcmp(ref->isa_name, "scalar") == 0);

    static const uint32_t k_lengths[] = {
        0u, 1u, 2u, 3u, 4u, 5u, 7u, 8u, 9u, 15u, 16u, 17u,
        31u, 32u, 33u, 63u, 64u, 65u, 129u, 513u, 4095u, 4096u
    };

    for (size_t li = 0u; li < sizeof(k_lengths) / sizeof(k_lengths[0]); ++li) {
        for (int sparse = 0; sparse <= 1; ++sparse) {
            for (int nm = -1; nm <= 2; ++nm) {
                test_numeric_and_null_for_shape(ref, hw, k_lengths[li], sparse != 0, nm);
                test_str_filter_for_shape(ref, hw, k_lengths[li], sparse != 0, nm);
            }
        }
    }

    printf("[PASS] SIMD parity (%s vs scalar) across %zu batch lengths x dense/sparse x NULL/NaN/str\n",
           hw->isa_name, sizeof(k_lengths) / sizeof(k_lengths[0]));
    return 0;
}
