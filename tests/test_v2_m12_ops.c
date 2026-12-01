#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <assert.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/vx_alloc.h"
#include "src/vx_arena.h"
#include "src/vx_batch.h"
#include "src/vx_hash_agg.h"
#include "src/vx_op.h"
#include "src/vx_op_filter.h"
#include "src/vx_result.h"
#include "src/vx_simd.h"
#include "src/vx_str.h"

/* Matching plan config for src/vx_op_slice.c */
typedef struct test_slice_cfg {
    uint64_t offset;
    uint64_t limit;
    bool     has_limit;
} test_slice_cfg_t;

#if defined(VEX_ENABLE_OOM_INJECT) && VEX_ENABLE_OOM_INJECT
_Thread_local vx_oom_tls_t g_vx_oom_tls = { 0 };
#endif

static uint64_t g_rng = 0x9e3779b97f4a7c15ULL;

static uint64_t next_u64(void) {
    uint64_t z = (g_rng += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static uint64_t f64_bits(double d) {
    uint64_t u = 0ULL;
    memcpy(&u, &d, sizeof(u));
    return u;
}

static void init_sel(vx_sel_t *sel, uint32_t n, bool sparse) {
    if (!sparse) {
        sel->count       = n;
        sel->is_identity = true;
        for (uint32_t i = 0u; i < n; ++i) sel->idx[i] = i;
        return;
    }
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        if ((next_u64() & 3ULL) != 0ULL) sel->idx[cnt++] = i;
    }
    sel->count       = cnt;
    sel->is_identity = false;
}

static void init_validity(uint64_t *val, uint32_t n, int mode) {
    memset(val, 0, VX_BITMAP_WORDS * sizeof(uint64_t));
    if (mode == 2) return; /* all NULL */
    for (uint32_t i = 0u; i < n; ++i) {
        if (mode == 0 || (next_u64() % 5ULL) != 0ULL) {
            val[i >> 6] |= (1ULL << (i & 63u));
        }
    }
}

static void assert_sel_eq(const vx_sel_t *a, const vx_sel_t *b) {
    assert(a->count == b->count);
    assert(a->is_identity == b->is_identity);
    if (a->count > 0u && !a->is_identity) {
        assert(memcmp(a->idx, b->idx, (size_t)a->count * sizeof(uint32_t)) == 0);
    }
}

/* ============================================================================
 * 1. SIMD Dispatch & Cross-ISA Parity Verification
 * ============================================================================ */

static void check_simd_shape(const vx_simd_ops_t *ref, const vx_simd_ops_t *hw,
                             uint32_t n, bool sparse, int null_mode) {
    static int64_t  d_i64[VX_BATCH_CAP];
    static uint64_t d_u64[VX_BATCH_CAP];
    static double   d_f64[VX_BATCH_CAP];
    static uint8_t  d_bool[VX_BATCH_CAP];
    static uint64_t val_bits[VX_BITMAP_WORDS];

    const uint64_t *val = (null_mode == -1) ? NULL : val_bits;
    if (val) init_validity(val_bits, n, null_mode);

    vx_sel_t in_sel;
    init_sel(&in_sel, n, sparse);

    static const int64_t  edge_i64[] = { INT64_MIN, INT64_MIN + 1, -1, 0, 1, 42, INT64_MAX - 1, INT64_MAX };
    static const uint64_t edge_u64[] = { 0ULL, 1ULL, (1ULL << 63) - 1ULL, 1ULL << 63, UINT64_MAX - 1ULL, UINT64_MAX };
    static const double   edge_f64[] = { -INFINITY, -1e100, -1.5, -0.0, 0.0, 1.5, 1e100, INFINITY, NAN };

    for (uint32_t i = 0u; i < n; ++i) {
        d_i64[i]  = (i < 8u) ? edge_i64[i] : (int64_t)next_u64();
        d_u64[i]  = (i < 6u) ? edge_u64[i] : next_u64();
        d_f64[i]  = (i < 9u) ? edge_f64[i]
                             : ((double)((int64_t)(next_u64() % 20001ULL) - 10000LL) * 0.25);
        d_bool[i] = (uint8_t)(next_u64() & 1ULL);
    }

    static const int64_t  i64_lits[]  = { INT64_MIN, -1, 0, 42, INT64_MAX };
    static const uint64_t u64_lits[]  = { 0ULL, 1ULL << 63, UINT64_MAX };
    static const double   f64_lits[]  = { -INFINITY, -0.0, 0.0, 1.5, INFINITY, NAN };
    static const uint8_t  bool_lits[] = { 0u, 1u };

    vx_sel_t out_ref, out_hw, inp_ref, inp_hw;

    for (uint8_t op_i = 0u; op_i <= (uint8_t)VX_CMP_GE; ++op_i) {
        vx_cmp_op_t op = (vx_cmp_op_t)op_i;

        for (size_t li = 0u; li < sizeof(i64_lits) / sizeof(i64_lits[0]); ++li) {
            uint32_t nr = ref->filter_i64(d_i64, val, &in_sel, &out_ref, op, i64_lits[li]);
            uint32_t nh = hw->filter_i64(d_i64, val, &in_sel, &out_hw, op, i64_lits[li]);
            assert(nr == nh);
            assert_sel_eq(&out_ref, &out_hw);

            /* Also verify in-place aliasing (in_sel == out_sel) used by VX_OP_FILTER */
            inp_ref = in_sel;
            inp_hw  = in_sel;
            nr = ref->filter_i64(d_i64, val, &inp_ref, &inp_ref, op, i64_lits[li]);
            nh = hw->filter_i64(d_i64, val, &inp_hw, &inp_hw, op, i64_lits[li]);
            assert(nr == nh);
            assert_sel_eq(&inp_ref, &inp_hw);
        }

        for (size_t li = 0u; li < sizeof(u64_lits) / sizeof(u64_lits[0]); ++li) {
            uint32_t nr = ref->filter_u64(d_u64, val, &in_sel, &out_ref, op, u64_lits[li]);
            uint32_t nh = hw->filter_u64(d_u64, val, &in_sel, &out_hw, op, u64_lits[li]);
            assert(nr == nh);
            assert_sel_eq(&out_ref, &out_hw);
        }

        for (size_t li = 0u; li < sizeof(f64_lits) / sizeof(f64_lits[0]); ++li) {
            uint32_t nr = ref->filter_f64(d_f64, val, &in_sel, &out_ref, op, f64_lits[li]);
            uint32_t nh = hw->filter_f64(d_f64, val, &in_sel, &out_hw, op, f64_lits[li]);
            assert(nr == nh);
            assert_sel_eq(&out_ref, &out_hw);
        }

        for (size_t li = 0u; li < sizeof(bool_lits) / sizeof(bool_lits[0]); ++li) {
            uint32_t nr = ref->filter_bool(d_bool, val, &in_sel, &out_ref, op, bool_lits[li]);
            uint32_t nh = hw->filter_bool(d_bool, val, &in_sel, &out_hw, op, bool_lits[li]);
            assert(nr == nh);
            assert_sel_eq(&out_ref, &out_hw);
        }
    }

    for (int want_null = 0; want_null <= 1; ++want_null) {
        uint32_t nr = ref->filter_null(val, &in_sel, &out_ref, want_null != 0);
        uint32_t nh = hw->filter_null(val, &in_sel, &out_hw, want_null != 0);
        assert(nr == nh);
        assert_sel_eq(&out_ref, &out_hw);
    }

    uint64_t ci_r = 0u, ci_h = 0u;
    int64_t  si_r = ref->sum_i64(d_i64, val, &in_sel, &ci_r);
    int64_t  si_h = hw->sum_i64(d_i64, val, &in_sel, &ci_h);
    assert(ci_r == ci_h && si_r == si_h);

    uint64_t cu_r = 0u, cu_h = 0u;
    uint64_t su_r = ref->sum_u64(d_u64, val, &in_sel, &cu_r);
    uint64_t su_h = hw->sum_u64(d_u64, val, &in_sel, &cu_h);
    assert(cu_r == cu_h && su_r == su_h);

    /* Finite + (-0.0) parity check for sum_f64 (4-lane deterministic tree) */
    static double d_f64_fin[VX_BATCH_CAP];
    for (uint32_t i = 0u; i < n; ++i) {
        d_f64_fin[i] = isfinite(d_f64[i]) ? d_f64[i] : -0.0;
    }
    uint64_t cf_r = 0u, cf_h = 0u;
    double   sf_r = ref->sum_f64(d_f64_fin, val, &in_sel, &cf_r);
    double   sf_h = hw->sum_f64(d_f64_fin, val, &in_sel, &cf_h);
    assert(cf_r == cf_h);
    assert(f64_bits(sf_r) == f64_bits(sf_h));

    vx_agg_minmax_i64_t mmi_r = ref->minmax_i64(d_i64, val, &in_sel);
    vx_agg_minmax_i64_t mmi_h = hw->minmax_i64(d_i64, val, &in_sel);
    assert(mmi_r.valid_n == mmi_h.valid_n && mmi_r.min_v == mmi_h.min_v &&
           mmi_r.max_v == mmi_h.max_v);

    vx_agg_minmax_u64_t mmu_r = ref->minmax_u64(d_u64, val, &in_sel);
    vx_agg_minmax_u64_t mmu_h = hw->minmax_u64(d_u64, val, &in_sel);
    assert(mmu_r.valid_n == mmu_h.valid_n && mmu_r.min_v == mmu_h.min_v &&
           mmu_r.max_v == mmu_h.max_v);

    vx_agg_minmax_f64_t mmf_r = ref->minmax_f64(d_f64, val, &in_sel);
    vx_agg_minmax_f64_t mmf_h = hw->minmax_f64(d_f64, val, &in_sel);
    assert(mmf_r.valid_n == mmf_h.valid_n);
    if (isnan(mmf_r.min_v)) {
        assert(isnan(mmf_h.min_v) && isnan(mmf_h.max_v));
    } else {
        assert(f64_bits(mmf_r.min_v) == f64_bits(mmf_h.min_v));
        assert(f64_bits(mmf_r.max_v) == f64_bits(mmf_h.max_v));
    }
}

static void test_simd_str_parity(const vx_simd_ops_t *ref, const vx_simd_ops_t *hw) {
    vx_strpool_t pool;
    assert(vx_strpool_init(&pool, 2u) == VX_OK);

    const char *long_match = "vex_simd_long_string_match_tail_001";
    const char *long_diff  = "vex_simd_long_string_different_999";

    static vx_strview_t col[129];
    uint64_t            val[3] = { 0ULL, 0ULL, 0ULL };

    for (uint32_t i = 0u; i < 129u; ++i) {
        if (i % 5u != 0u) val[i >> 6] |= (1ULL << (i & 63u));
        switch (i % 6u) {
        case 0u: col[i] = vx_strview_inline((const uint8_t *)"alpha", 5); break;
        case 1u: col[i] = vx_strview_inline((const uint8_t *)"", 0); break;
        case 2u: col[i] = vx_strview_inline((const uint8_t *)"twelve_chars", 12); break;
        case 3u: assert(vx_strpool_append(&pool, (const uint8_t *)long_match,
                                          (int32_t)strlen(long_match), &col[i]) == VX_OK);
                 break;
        case 4u: assert(vx_strpool_append(&pool, (const uint8_t *)long_diff,
                                          (int32_t)strlen(long_diff), &col[i]) == VX_OK);
                 break;
        default: col[i] = vx_strview_inline((const uint8_t *)"alphb", 5); break;
        }
    }

    const char *needles[] = { "", "alpha", "twelve_chars", long_match, "missing" };
    vx_sel_t    dense_sel = { .count = 129u, .is_identity = true };
    vx_sel_t    sparse_sel;
    init_sel(&sparse_sel, 129u, true);

    for (size_t ni = 0u; ni < sizeof(needles) / sizeof(needles[0]); ++ni) {
        int32_t nlen = (int32_t)strlen(needles[ni]);
        for (int neg = 0; neg <= 1; ++neg) {
            vx_sel_t r_d, h_d, r_s, h_s;
            uint32_t nr = ref->filter_str_eq(col, &pool, val, &dense_sel, &r_d,
                                             (const uint8_t *)needles[ni], nlen, neg != 0);
            uint32_t nh = hw->filter_str_eq(col, &pool, val, &dense_sel, &h_d,
                                            (const uint8_t *)needles[ni], nlen, neg != 0);
            assert(nr == nh);
            assert_sel_eq(&r_d, &h_d);

            nr = ref->filter_str_eq(col, &pool, val, &sparse_sel, &r_s,
                                    (const uint8_t *)needles[ni], nlen, neg != 0);
            nh = hw->filter_str_eq(col, &pool, val, &sparse_sel, &h_s,
                                   (const uint8_t *)needles[ni], nlen, neg != 0);
            assert(nr == nh);
            assert_sel_eq(&r_s, &h_s);
        }
    }

    vx_strpool_destroy(&pool);
}

static void test_simd_dispatch_and_parity(void) {
    printf("[1/4] Testing vx_simd_detect() & cross-ISA bit-exact parity...\n");
    const vx_simd_ops_t *ref = vx_simd_scalar_ops();
    const vx_simd_ops_t *hw  = vx_simd_detect();
    assert(ref == &VX_SIMD_SCALAR);
    assert(strcmp(ref->isa_name, "scalar") == 0);
    assert(hw != NULL && hw->isa_name != NULL);

    const char *force = getenv("VEX_SIMD_FORCE");
    if (force && strcmp(force, "scalar") == 0) {
        assert(hw == &VX_SIMD_SCALAR);
    }

    static const uint32_t lengths[] = {
        0u, 1u, 2u, 3u, 4u, 5u, 7u, 8u, 9u, 15u, 16u, 17u,
        31u, 32u, 33u, 63u, 64u, 65u, 129u, 513u, 4095u, 4096u
    };
    for (size_t li = 0u; li < sizeof(lengths) / sizeof(lengths[0]); ++li) {
        for (int sparse = 0; sparse <= 1; ++sparse) {
            for (int nm = -1; nm <= 2; ++nm) {
                check_simd_shape(ref, hw, lengths[li], sparse != 0, nm);
            }
        }
    }
    test_simd_str_parity(ref, hw);
    printf("      -> SIMD parity PASSED (hw=%s).\n", hw->isa_name);
}

/* ============================================================================
 * 2. VX_OP_SLICE Early-Stop & Edge Cases
 * ============================================================================ */

typedef struct mock_seq_cfg {
    uint32_t total_rows;
    uint32_t batch_size;
    bool     sparse;
} mock_seq_cfg_t;

typedef struct mock_seq_g {
    _Atomic uint32_t next_row;
    _Atomic uint32_t batches_emitted;
} mock_seq_g_t;

static vx_status_t mock_seq_init_g(const vx_source_t *s, vx_exec_ctx_t *ctx, void **gs) {
    (void)s; (void)ctx;
    mock_seq_g_t *g = (mock_seq_g_t *)calloc(1u, sizeof(*g));
    if (!g) return VX_ERR_OOM;
    atomic_init(&g->next_row, 0u);
    atomic_init(&g->batches_emitted, 0u);
    *gs = g;
    return VX_OK;
}

static vx_status_t mock_seq_init_l(const vx_source_t *s, vx_exec_ctx_t *ctx,
                                   void *gs, void **ls) {
    (void)s; (void)ctx; (void)gs; *ls = NULL; return VX_OK;
}

static vx_op_res_t mock_seq_next(const vx_source_t *s, vx_exec_ctx_t *ctx,
                                 void *gs, void *ls, vx_batch_t *out) {
    (void)ls;
    const mock_seq_cfg_t *cfg = (const mock_seq_cfg_t *)s->plan_cfg;
    mock_seq_g_t         *g   = (mock_seq_g_t *)gs;

    uint32_t start = atomic_fetch_add_explicit(&g->next_row, cfg->batch_size, memory_order_relaxed);
    if (start >= cfg->total_rows) return VX_OP_FINISHED;

    uint32_t n = cfg->total_rows - start;
    if (n > cfg->batch_size) n = cfg->batch_size;

    uint32_t phys = cfg->sparse ? (n * 2u) : n;
    int64_t *col0 = (int64_t *)vx_arena_alloc(ctx->scratch, (size_t)phys * sizeof(int64_t));
    if (!col0) return VX_OP_OOM;

    vx_batch_reset(out);
    if (cfg->sparse) {
        for (uint32_t i = 0u; i < n; ++i) {
            col0[i * 2u]      = (int64_t)(start + i);
            col0[i * 2u + 1u] = -999999;
            out->sel.idx[i]   = i * 2u;
        }
        out->sel.is_identity = false;
    } else {
        for (uint32_t i = 0u; i < n; ++i) {
            col0[i] = (int64_t)(start + i);
        }
        out->sel.is_identity = true;
    }

    out->ncols         = 1u;
    out->cols[0].type  = VX_TYPE_I64;
    out->cols[0].kind  = VX_VEC_FLAT;
    out->cols[0].phys_len = phys;
    out->cols[0].data  = col0;
    out->cols[0].owner = vx_owner_retain(&ctx->scratch->hdr);
    out->sel.count     = n;
    atomic_fetch_add_explicit(&g->batches_emitted, 1u, memory_order_relaxed);
    return VX_OP_HAVE_MORE_OUTPUT;
}

static void mock_seq_destroy_l(void *ls) { (void)ls; }
static void mock_seq_destroy_g(void *gs) { free(gs); }

static const vx_source_vtbl_t MOCK_SEQ_SRC = {
    .name           = "MockSeq",
    .init_global    = mock_seq_init_g,
    .init_local     = mock_seq_init_l,
    .next_batch     = mock_seq_next,
    .destroy_local  = mock_seq_destroy_l,
    .destroy_global = mock_seq_destroy_g
};

static vx_result_t *run_slice_pipeline(uint32_t total_rows, uint32_t batch_size, bool sparse,
                                       uint64_t offset, uint64_t limit, bool has_limit) {
    vx_type_t       types[1] = { VX_TYPE_I64 };
    const char     *names[1] = { "id" };
    mock_seq_cfg_t  scfg     = { .total_rows = total_rows, .batch_size = batch_size, .sparse = sparse };
    test_slice_cfg_t slcfg   = { .offset = offset, .limit = limit, .has_limit = has_limit };
    vx_result_cfg_t rcfg     = { .ncols = 1u, .col_names = names, .col_types = types };

    vx_op_t ops[1] = {{
        .vtbl      = &VX_OP_SLICE,
        .out_types = types,
        .out_ncols = 1u,
        .plan_cfg  = &slcfg
    }};
    vx_pipeline_t pipe = {
        .source = { .vtbl = &MOCK_SEQ_SRC, .out_types = types, .out_ncols = 1u, .plan_cfg = &scfg },
        .ops    = ops,
        .n_ops  = 1u,
        .sink   = { .vtbl = &VX_SINK_RESULT, .plan_cfg = &rcfg }
    };

    vx_exec_ctx_t ctx = { .simd = vx_simd_detect(), .nworkers = 1u };
    void         *gs  = NULL;
    vx_status_t   st  = vx_pipeline_execute(&pipe, NULL, &ctx, &gs);
    assert(st == VX_OK);
    vx_result_t *res = vx_result_sink_take(gs);
    return res;
}

static void verify_slice_result_range(vx_result_t *res, uint64_t expected_start, uint64_t expected_n) {
    assert(res->total_rows == expected_n);
    uint64_t idx = 0u;
    for (uint32_t b = 0u; b < res->nbatches; ++b) {
        const int64_t *vals = (const int64_t *)res->batches[b].cols[0].data;
        for (uint32_t r = 0u; r < res->batches[b].nrows; ++r) {
            assert(vals[r] == (int64_t)(expected_start + idx));
            idx++;
        }
    }
    assert(idx == expected_n);
    vx_owner_release(&res->hdr);
}

static void test_slice_operator(void) {
    printf("[2/4] Testing VX_OP_SLICE streaming & early stop...\n");

    /* Limit = 0 stops immediately without pulling all rows */
    verify_slice_result_range(run_slice_pipeline(500u, 10u, false, 0u, 0u, true), 0u, 0u);

    /* Dense exact span across multiple batches (rows 17..41) */
    verify_slice_result_range(run_slice_pipeline(200u, 10u, false, 17u, 25u, true), 17u, 25u);

    /* Sparse selection span across multiple batches */
    verify_slice_result_range(run_slice_pipeline(200u, 13u, true, 19u, 31u, true), 19u, 31u);

    /* Unbounded offset only */
    verify_slice_result_range(run_slice_pipeline(50u, 8u, false, 37u, 0u, false), 37u, 13u);

    /* Verify direct early-stop cancellation flag & partial batch return */
    vx_type_t        types[1] = { VX_TYPE_I64 };
    test_slice_cfg_t slcfg    = { .offset = 2u, .limit = 3u, .has_limit = true };
    vx_op_t          op       = { .vtbl = &VX_OP_SLICE, .out_types = types, .out_ncols = 1u, .plan_cfg = &slcfg };

    void        *gs        = NULL;
    void        *ls        = NULL;
    _Atomic bool cancelled = false;
    vx_arena_t  *scratch   = vx_arena_create(65536u, 1048576u, 0u);
    vx_exec_ctx_t ctx      = { .scratch = scratch, .cancelled = &cancelled };
    assert(VX_OP_SLICE.init_global(&op, &ctx, &gs) == VX_OK);
    assert(VX_OP_SLICE.init_local(&op, &ctx, gs, &ls) == VX_OK);

    int64_t    vals[10] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 };
    vx_batch_t in, out;
    assert(vx_batch_init(&in, 1u, types) == VX_OK);
    assert(vx_batch_init(&out, 1u, types) == VX_OK);
    in.cols[0].type      = VX_TYPE_I64;
    in.cols[0].kind      = VX_VEC_FLAT;
    in.cols[0].phys_len  = 10u;
    in.cols[0].data      = vals;
    in.sel.count         = 10u;
    in.sel.is_identity   = true;

    vx_op_res_t res = VX_OP_SLICE.execute(&op, &ctx, gs, ls, &in, &out);
    assert(res == VX_OP_FINISHED);
    assert(atomic_load(&cancelled) == true);
    assert(out.sel.count == 3u);
    assert(out.sel.idx[0] == 2u && out.sel.idx[1] == 3u && out.sel.idx[2] == 4u);

    /* Next execute after limit already reached must yield 0 rows and VX_OP_FINISHED */
    vx_batch_reset(&out);
    res = VX_OP_SLICE.execute(&op, &ctx, gs, ls, &in, &out);
    assert(res == VX_OP_FINISHED);
    assert(out.sel.count == 0u);

    vx_batch_destroy(&in);
    vx_batch_destroy(&out);
    VX_OP_SLICE.destroy_local(ls);
    VX_OP_SLICE.destroy_global(gs);
    vx_owner_release(&scratch->hdr);
    printf("      -> VX_OP_SLICE PASSED.\n");
}

/* ============================================================================
 * 3. VX_SOURCE_HASH_AGG_SCAN Ungrouped, Multi-Partition & Parallel Stress
 * ============================================================================ */

static void test_hagg_table_destroy(vx_owner_t *owner) {
    vx_hagg_table_t *t = (vx_hagg_table_t *)owner;
    for (uint32_t p = 0u; p < VX_HAGG_NPARTS; ++p) {
        free(t->parts[p].keys);
        free(t->parts[p].aggs);
        vx_strpool_destroy(&t->parts[p].strpool);
    }
    free(t->key_types);
    free(t->agg_kinds);
    free(t->agg_types);
    pthread_cond_destroy(&t->replay_cv);
    pthread_mutex_destroy(&t->replay_mu);
    free(t);
}

static vx_hagg_table_t *alloc_hagg_table(uint32_t n_keys, const vx_type_t *ktypes,
                                         uint32_t n_aggs, const vx_agg_spec_t *aggs) {
    vx_hagg_table_t *t = (vx_hagg_table_t *)calloc(1u, sizeof(*t));
    assert(t != NULL);
    assert(pthread_mutex_init(&t->replay_mu, NULL) == 0);
    assert(pthread_cond_init(&t->replay_cv, NULL) == 0);
    vx_owner_init(&t->hdr, VX_OWN_AGG_HT, test_hagg_table_destroy);
    t->n_parts = VX_HAGG_NPARTS;
    t->n_keys  = n_keys;
    t->n_aggs  = n_aggs;
    if (n_keys > 0u) {
        t->key_types = (vx_type_t *)malloc((size_t)n_keys * sizeof(vx_type_t));
        assert(t->key_types != NULL);
        memcpy(t->key_types, ktypes, (size_t)n_keys * sizeof(vx_type_t));
    }
    if (n_aggs > 0u) {
        t->agg_kinds = (vx_agg_kind_t *)malloc((size_t)n_aggs * sizeof(vx_agg_kind_t));
        t->agg_types = (vx_type_t *)malloc((size_t)n_aggs * sizeof(vx_type_t));
        assert(t->agg_kinds && t->agg_types);
        for (uint32_t a = 0u; a < n_aggs; ++a) {
            t->agg_kinds[a] = aggs[a].kind;
            t->agg_types[a] = aggs[a].out_type;
        }
    }
    for (uint32_t p = 0u; p < VX_HAGG_NPARTS; ++p) {
        assert(vx_strpool_init(&t->parts[p].strpool, 2u) == VX_OK);
    }
    return t;
}

typedef struct scan_worker_arg {
    const vx_source_t *src;
    void              *gstate;
    uint32_t           worker_id;
    uint32_t           nworkers;
    _Atomic uint64_t  *rows_seen;
    _Atomic int64_t   *sum_check;
} scan_worker_arg_t;

static void *scan_worker_fn(void *p) {
    scan_worker_arg_t *arg     = (scan_worker_arg_t *)p;
    vx_arena_t        *scratch = vx_arena_create(65536u, 4u * 1024u * 1024u, 0u);
    assert(scratch != NULL);

    _Atomic bool  cancelled = false;
    vx_exec_ctx_t ctx       = {
        .worker_id = arg->worker_id,
        .nworkers  = arg->nworkers,
        .scratch   = scratch,
        .cancelled = &cancelled
    };

    void *ls = NULL;
    assert(arg->src->vtbl->init_local(arg->src, &ctx, arg->gstate, &ls) == VX_OK);

    vx_batch_t out;
    assert(vx_batch_init(&out, arg->src->out_ncols, arg->src->out_types) == VX_OK);

    vx_arena_mark_t mark = vx_arena_mark(scratch);
    for (;;) {
        vx_batch_reset(&out);
        vx_arena_rewind(scratch, mark);
        vx_op_res_t r = arg->src->vtbl->next_batch(arg->src, &ctx, arg->gstate, ls, &out);
        if (r == VX_OP_FINISHED) break;
        assert(r == VX_OP_HAVE_MORE_OUTPUT);

        const int64_t *k0 = (const int64_t *)out.cols[0].data;
        const int64_t *a0 = (const int64_t *)out.cols[2].data;
        for (uint32_t row = 0u; row < out.sel.count; ++row) {
            assert(a0[row] == k0[row] * 10);
            atomic_fetch_add_explicit(arg->sum_check, k0[row], memory_order_relaxed);
        }
        atomic_fetch_add_explicit(arg->rows_seen, out.sel.count, memory_order_relaxed);
    }

    vx_batch_destroy(&out);
    arg->src->vtbl->destroy_local(ls);
    vx_owner_release(&scratch->hdr);
    return NULL;
}

static void test_hash_agg_scan_empty_and_multi(void) {
    printf("[3/4] Testing VX_SOURCE_HASH_AGG_SCAN empty ungrouped & multi-type...\n");

    /* A. Ungrouped empty table -> exactly 1 row */
    vx_agg_spec_t empty_aggs[4] = {
        { .kind = VX_AGG_COUNT_STAR, .in_type = VX_TYPE_I64, .out_type = VX_TYPE_I64, .batch_col_idx = 0u },
        { .kind = VX_AGG_COUNT,      .in_type = VX_TYPE_I64, .out_type = VX_TYPE_I64, .batch_col_idx = 0u },
        { .kind = VX_AGG_SUM,        .in_type = VX_TYPE_F64, .out_type = VX_TYPE_F64, .batch_col_idx = 0u },
        { .kind = VX_AGG_MAX,        .in_type = VX_TYPE_STR, .out_type = VX_TYPE_STR, .batch_col_idx = 0u }
    };
    vx_hagg_table_t    *te    = alloc_hagg_table(0u, NULL, 4u, empty_aggs);
    vx_hagg_scan_cfg_t  ecfg  = { .table = te };
    vx_type_t           et[4] = { VX_TYPE_I64, VX_TYPE_I64, VX_TYPE_F64, VX_TYPE_STR };
    const char         *en[4] = { "cnt_star", "cnt", "sm", "mx" };
    vx_result_cfg_t     erc   = { .ncols = 4u, .col_names = en, .col_types = et };

    vx_pipeline_t ep = {
        .source = { .vtbl = &VX_SOURCE_HASH_AGG_SCAN, .out_types = et, .out_ncols = 4u, .plan_cfg = &ecfg },
        .ops    = NULL,
        .n_ops  = 0u,
        .sink   = { .vtbl = &VX_SINK_RESULT, .plan_cfg = &erc }
    };
    vx_exec_ctx_t ctx = { .simd = vx_simd_detect(), .nworkers = 1u };
    void         *egs = NULL;
    assert(vx_pipeline_execute(&ep, NULL, &ctx, &egs) == VX_OK);
    vx_result_t *er = vx_result_sink_take(egs);
    assert(er->total_rows == 1u && er->nbatches == 1u);
    assert(er->batches[0].cols[0].has_nulls == 0u);
    assert(((const int64_t *)er->batches[0].cols[0].data)[0] == 0);
    assert(er->batches[0].cols[1].has_nulls == 0u);
    assert(((const int64_t *)er->batches[0].cols[1].data)[0] == 0);
    assert(er->batches[0].cols[2].has_nulls == 1u && (er->batches[0].cols[2].validity[0] & 1ULL) == 0ULL);
    assert(er->batches[0].cols[3].has_nulls == 1u && (er->batches[0].cols[3].validity[0] & 1ULL) == 0ULL);
    vx_owner_release(&er->hdr);
    vx_owner_release(&te->hdr);

    /* B. Grouped multi-partition with out-of-line strings + Neumaier sum + AVG + MIN(STR) */
    vx_type_t     kt[2]   = { VX_TYPE_I64, VX_TYPE_STR };
    vx_agg_spec_t aggs[4] = {
        { .kind = VX_AGG_SUM,   .in_type = VX_TYPE_F64, .out_type = VX_TYPE_F64, .batch_col_idx = 2u },
        { .kind = VX_AGG_AVG,   .in_type = VX_TYPE_I64, .out_type = VX_TYPE_F64, .batch_col_idx = 3u },
        { .kind = VX_AGG_MIN,   .in_type = VX_TYPE_STR, .out_type = VX_TYPE_STR, .batch_col_idx = 4u },
        { .kind = VX_AGG_COUNT, .in_type = VX_TYPE_I64, .out_type = VX_TYPE_I64, .batch_col_idx = 3u }
    };
    vx_hagg_table_t *tg = alloc_hagg_table(2u, kt, 4u, aggs);

    /* Part 3 has 1 valid group with out-of-line string key & out-of-line MIN(str) */
    tg->parts[3].n_groups = 1u;
    tg->parts[3].keys     = (vx_key_val_t *)calloc(2u, sizeof(vx_key_val_t));
    tg->parts[3].aggs     = (vx_agg_val_t *)calloc(4u, sizeof(vx_agg_val_t));
    assert(tg->parts[3].keys && tg->parts[3].aggs);
    tg->parts[3].keys[0].v.i64 = 101;
    const char *kstr = "partition_three_out_of_line_key_value";
    assert(vx_strpool_append(&tg->parts[3].strpool, (const uint8_t *)kstr,
                             (int32_t)strlen(kstr), &tg->parts[3].keys[1].v.sv) == VX_OK);
    tg->parts[3].aggs[0].count          = 3ULL;
    tg->parts[3].aggs[0].v.f64_sum.sum  = 0.0;
    tg->parts[3].aggs[0].v.f64_sum.comp = 2.5; /* Neumaier compensation after 1e16 + 2.5 - 1e16 */
    tg->parts[3].aggs[1].count          = 4ULL;
    tg->parts[3].aggs[1].v.f64_sum.sum  = 10.0; /* AVG = 2.5 */
    const char *mstr = "aaa_out_of_line_min_string_payload";
    tg->parts[3].aggs[2].count          = 2ULL;
    assert(vx_strpool_append(&tg->parts[3].strpool, (const uint8_t *)mstr,
                             (int32_t)strlen(mstr), &tg->parts[3].aggs[2].v.sv) == VX_OK);
    tg->parts[3].aggs[3].count          = 4ULL;

    /* Part 42 has NULL key & count=0 (NULL agg outputs) */
    tg->parts[42].n_groups = 1u;
    tg->parts[42].keys     = (vx_key_val_t *)calloc(2u, sizeof(vx_key_val_t));
    tg->parts[42].aggs     = (vx_agg_val_t *)calloc(4u, sizeof(vx_agg_val_t));
    assert(tg->parts[42].keys && tg->parts[42].aggs);
    tg->parts[42].keys[0].is_null = true;
    tg->parts[42].keys[1].is_null = true;

    vx_type_t          ot[6]  = { VX_TYPE_I64, VX_TYPE_STR, VX_TYPE_F64, VX_TYPE_F64, VX_TYPE_STR, VX_TYPE_I64 };
    const char        *on[6]  = { "k0", "k1", "sum_f", "avg_i", "min_s", "cnt" };
    vx_hagg_scan_cfg_t gcfg   = { .table = tg };
    vx_result_cfg_t    grc    = { .ncols = 6u, .col_names = on, .col_types = ot };
    vx_pipeline_t gp = {
        .source = { .vtbl = &VX_SOURCE_HASH_AGG_SCAN, .out_types = ot, .out_ncols = 6u, .plan_cfg = &gcfg },
        .ops    = NULL,
        .n_ops  = 0u,
        .sink   = { .vtbl = &VX_SINK_RESULT, .plan_cfg = &grc }
    };
    void *ggs = NULL;
    assert(vx_pipeline_execute(&gp, NULL, &ctx, &ggs) == VX_OK);
    vx_result_t *gr = vx_result_sink_take(ggs);

    /* Release the source table BEFORE reading gr to prove ResultCollector deep-copied strpool bytes */
    vx_owner_release(&tg->hdr);

    assert(gr->total_rows == 2u && gr->nbatches == 2u);
    /* Batch 0 = part 3 */
    assert(((const int64_t *)gr->batches[0].cols[0].data)[0] == 101);
    const vx_strview_t *sv_k = (const vx_strview_t *)gr->batches[0].cols[1].data;
    assert(sv_k[0].out.len == (int32_t)strlen(kstr));
    assert(memcmp(vx_strview_ptr(&sv_k[0], gr->batches[0].cols[1].strpool), kstr, (size_t)sv_k[0].out.len) == 0);
    assert(((const double *)gr->batches[0].cols[2].data)[0] == 2.5);
    assert(((const double *)gr->batches[0].cols[3].data)[0] == 2.5);
    const vx_strview_t *sv_m = (const vx_strview_t *)gr->batches[0].cols[4].data;
    assert(sv_m[0].out.len == (int32_t)strlen(mstr));
    assert(memcmp(vx_strview_ptr(&sv_m[0], gr->batches[0].cols[4].strpool), mstr, (size_t)sv_m[0].out.len) == 0);
    assert(((const int64_t *)gr->batches[0].cols[5].data)[0] == 4);

    /* Batch 1 = part 42 */
    assert(gr->batches[1].cols[0].has_nulls == 1u && (gr->batches[1].cols[0].validity[0] & 1ULL) == 0ULL);
    assert(gr->batches[1].cols[1].has_nulls == 1u && (gr->batches[1].cols[1].validity[0] & 1ULL) == 0ULL);
    assert(gr->batches[1].cols[2].has_nulls == 1u && (gr->batches[1].cols[2].validity[0] & 1ULL) == 0ULL);
    assert(((const int64_t *)gr->batches[1].cols[5].data)[0] == 0);

    vx_owner_release(&gr->hdr);
    printf("      -> Empty & multi-type HashAggScan PASSED.\n");
}

static void test_hash_agg_scan_parallel_batching(void) {
    printf("[4/4] Testing parallel 64-partition HashAggScan (>4096 groups per partition)...\n");
    vx_type_t     kt[2]   = { VX_TYPE_I64, VX_TYPE_U64 };
    vx_agg_spec_t aggs[1] = {
        { .kind = VX_AGG_SUM, .in_type = VX_TYPE_I64, .out_type = VX_TYPE_I64, .batch_col_idx = 2u }
    };
    vx_hagg_table_t *t = alloc_hagg_table(2u, kt, 1u, aggs);

    int64_t  expected_sum  = 0;
    uint64_t expected_rows = 0ULL;
    int64_t  seq_id        = 1;

    /* Populate odd partitions, including > VX_BATCH_CAP (5000 groups) in partition 5 */
    for (uint32_t p = 0u; p < 64u; ++p) {
        if ((p & 1u) == 0u) continue;
        uint32_t ng = (p == 5u) ? 5000u : 250u;
        t->parts[p].n_groups = ng;
        t->parts[p].keys     = (vx_key_val_t *)calloc((size_t)ng * 2u, sizeof(vx_key_val_t));
        t->parts[p].aggs     = (vx_agg_val_t *)calloc(ng, sizeof(vx_agg_val_t));
        assert(t->parts[p].keys && t->parts[p].aggs);
        for (uint32_t r = 0u; r < ng; ++r) {
            int64_t id = seq_id++;
            t->parts[p].keys[(size_t)r * 2u + 0u].v.i64 = id;
            t->parts[p].keys[(size_t)r * 2u + 1u].v.u64 = (uint64_t)id * 2ULL;
            t->parts[p].aggs[r].count = 1ULL;
            t->parts[p].aggs[r].v.i64 = id * 10;
            expected_sum  += id;
            expected_rows += 1ULL;
        }
    }

    vx_type_t          ot[3]  = { VX_TYPE_I64, VX_TYPE_U64, VX_TYPE_I64 };
    vx_hagg_scan_cfg_t cfg    = { .table = t };
    vx_source_t        src    = {
        .vtbl      = &VX_SOURCE_HASH_AGG_SCAN,
        .out_types = ot,
        .out_ncols = 3u,
        .plan_cfg  = &cfg
    };

    vx_exec_ctx_t rctx = { .nworkers = 4u };
    void         *gs   = NULL;
    assert(VX_SOURCE_HASH_AGG_SCAN.init_global(&src, &rctx, &gs) == VX_OK);

    _Atomic uint64_t rows_seen = 0ULL;
    _Atomic int64_t  sum_check = 0;
    pthread_t        th[4];
    scan_worker_arg_t args[4];

    for (uint32_t w = 0u; w < 4u; ++w) {
        args[w] = (scan_worker_arg_t){
            .src       = &src,
            .gstate    = gs,
            .worker_id = w,
            .nworkers  = 4u,
            .rows_seen = &rows_seen,
            .sum_check = &sum_check
        };
        assert(pthread_create(&th[w], NULL, scan_worker_fn, &args[w]) == 0);
    }
    for (uint32_t w = 0u; w < 4u; ++w) {
        assert(pthread_join(th[w], NULL) == 0);
    }

    assert(atomic_load(&rows_seen) == expected_rows);
    assert(atomic_load(&sum_check) == expected_sum);

    VX_SOURCE_HASH_AGG_SCAN.destroy_global(gs);
    vx_owner_release(&t->hdr);
    printf("      -> Parallel HashAggScan PASSED (%llu rows).\n",
           (unsigned long long)expected_rows);
}

int main(void) {
    printf("=== V2 M12 SIMD Dispatch, Slice & HashAggScan Verification ===\n");
    test_simd_dispatch_and_parity();
    test_slice_operator();
    test_hash_agg_scan_empty_and_multi();
    test_hash_agg_scan_parallel_batching();
    printf("All V2 M12 operator tests passed cleanly!\n");
    return 0;
}
