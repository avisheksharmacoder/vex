#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vx_types.h"
#include "vx_owner.h"
#include "vx_arena.h"
#include "vx_str.h"
#include "vx_chunk.h"
#include "vx_batch.h"
#include "vx_op.h"
#include "vx_op_filter.h"
#include "vx_hash_join.h"
#include "vx_hash_agg.h"
#include "vx_result.h"
#include "vx_grace_join.h"

/* ============================================================================
 * In-Memory Multi-Batch Table Source Fixture
 * ============================================================================ */
typedef struct test_row {
    bool        key_null;
    bool        val_null;
    int64_t     k_i64;
    double      k_f64;
    int64_t     v_i64;
    const char *s_ptr;
    int32_t     s_len;
} test_row_t;

typedef enum test_src_schema : uint8_t {
    SCH_I64_I64 = 0, /* (key: i64, val: i64) */
    SCH_I64_STR = 1, /* (key: i64, pay: str) */
    SCH_F64_I64 = 2, /* (key: f64, val: i64) */
    SCH_STR_I64 = 3  /* (key: str, val: i64) */
} test_src_schema_t;

typedef struct mem_src_cfg {
    test_src_schema_t schema;
    const test_row_t *rows;
    uint32_t          nrows;
    uint32_t          batch_sz;
} mem_src_cfg_t;

typedef struct mem_src_g {
    const mem_src_cfg_t *cfg;
    _Atomic uint32_t     cursor;
} mem_src_g_t;

static vx_status_t mem_init_g(const vx_source_t *s, vx_exec_ctx_t *ctx, void **gs) {
    (void)ctx;
    mem_src_g_t *g = (mem_src_g_t *)calloc(1u, sizeof(*g));
    if (!g) return VX_ERR_OOM;
    g->cfg = (const mem_src_cfg_t *)s->plan_cfg;
    atomic_init(&g->cursor, 0u);
    *gs = g;
    return VX_OK;
}
static vx_status_t mem_init_l(const vx_source_t *s, vx_exec_ctx_t *ctx, void *gs, void **ls) {
    (void)s; (void)ctx; (void)gs; *ls = NULL; return VX_OK;
}
static void mem_destroy_l(void *ls) { (void)ls; }
static void mem_destroy_g(void *gs) { free(gs); }

static vx_status_t make_str_vec(vx_arena_t *arena, const test_row_t *rows, uint32_t n,
                                bool is_key, vx_vec_t *out) {
    memset(out, 0, sizeof(*out));
    out->type     = VX_TYPE_STR;
    out->kind     = VX_VEC_FLAT;
    out->phys_len = n;
    out->owner    = vx_owner_retain(&arena->hdr);

    vx_strview_t *svs = (vx_strview_t *)vx_arena_alloc(arena, (size_t)n * sizeof(*svs));
    uint64_t     *val = (uint64_t *)vx_arena_calloc(arena, (n + 63u) >> 6, sizeof(uint64_t));
    if (!svs || !val) return VX_ERR_OOM;

    size_t ool_total = 0;
    for (uint32_t i = 0; i < n; ++i) {
        bool nullf = is_key ? rows[i].key_null : rows[i].val_null;
        if (!nullf && rows[i].s_len > VX_STR_INLINE_MAX) {
            ool_total += (size_t)rows[i].s_len;
        }
    }

    vx_strpool_t *pool = NULL;
    uint8_t      *sbuf = NULL;
    if (ool_total > 0) {
        pool                 = (vx_strpool_t *)vx_arena_calloc(arena, 1u, sizeof(*pool));
        const uint8_t **ptrs = (const uint8_t **)vx_arena_calloc(arena, 1u, sizeof(*ptrs));
        int64_t        *lens = (int64_t *)vx_arena_calloc(arena, 1u, sizeof(*lens));
        sbuf                 = (uint8_t *)vx_arena_alloc(arena, ool_total);
        if (!pool || !ptrs || !lens || !sbuf) return VX_ERR_OOM;
        ptrs[0] = sbuf; lens[0] = (int64_t)ool_total;
        pool->ptrs = ptrs; pool->lens = lens;
        pool->nbufs = 1u; pool->cap = 1u;
    }

    int32_t  off       = 0;
    uint32_t valid_cnt = 0;
    for (uint32_t i = 0; i < n; ++i) {
        bool nullf = is_key ? rows[i].key_null : rows[i].val_null;
        memset(&svs[i], 0, sizeof(svs[i]));
        if (nullf) continue;

        int32_t len = rows[i].s_len;
        if (len <= VX_STR_INLINE_MAX) {
            svs[i].inl.len = len;
            if (len > 0) memcpy(svs[i].inl.data, rows[i].s_ptr, (size_t)len);
        } else {
            memcpy(sbuf + off, rows[i].s_ptr, (size_t)len);
            svs[i].out.len     = len;
            memcpy(svs[i].out.prefix, rows[i].s_ptr, 4u);
            svs[i].out.buf_idx = 0;
            svs[i].out.offset  = off;
            off               += len;
        }
        val[i >> 6] |= (1ULL << (i & 63u));
        valid_cnt++;
    }

    out->data    = svs;
    out->strpool = pool;
    if (valid_cnt < n) {
        out->has_nulls = 1u;
        out->validity  = val;
    }
    return VX_OK;
}

static vx_op_res_t mem_next_batch(const vx_source_t *s, vx_exec_ctx_t *ctx,
                                  void *gs, void *ls, vx_batch_t *out) {
    (void)s; (void)ls;
    mem_src_g_t         *g   = (mem_src_g_t *)gs;
    const mem_src_cfg_t *cfg = g->cfg;
    uint32_t             bs  = cfg->batch_sz ? cfg->batch_sz : 512u;
    if (bs > VX_BATCH_CAP) bs = VX_BATCH_CAP;

    uint32_t start = atomic_fetch_add_explicit(&g->cursor, bs, memory_order_relaxed);
    if (start >= cfg->nrows) return VX_OP_FINISHED;
    uint32_t n = cfg->nrows - start;
    if (n > bs) n = bs;

    const test_row_t *rows = cfg->rows + start;
    uint32_t          nw   = (n + 63u) >> 6;
    vx_batch_reset(out);

    out->ncols           = 2u;
    out->sel.count       = n;
    out->sel.is_identity = true;

    if (cfg->schema == SCH_I64_I64 || cfg->schema == SCH_I64_STR) {
        int64_t  *k0  = (int64_t *)vx_arena_alloc(ctx->scratch, (size_t)n * sizeof(*k0));
        uint64_t *kv0 = (uint64_t *)vx_arena_calloc(ctx->scratch, nw, sizeof(uint64_t));
        uint32_t  vn  = 0;
        for (uint32_t i = 0; i < n; ++i) {
            if (!rows[i].key_null) {
                k0[i] = rows[i].k_i64;
                kv0[i >> 6] |= (1ULL << (i & 63u));
                vn++;
            } else {
                k0[i] = 0;
            }
        }
        out->cols[0] = (vx_vec_t){
            .type = VX_TYPE_I64, .kind = VX_VEC_FLAT, .has_nulls = (vn < n) ? 1u : 0u,
            .phys_len = n, .data = k0, .validity = (vn < n) ? kv0 : NULL,
            .owner = vx_owner_retain(&ctx->scratch->hdr)
        };
        if (cfg->schema == SCH_I64_I64) {
            int64_t  *v1  = (int64_t *)vx_arena_alloc(ctx->scratch, (size_t)n * sizeof(*v1));
            uint64_t *vv1 = (uint64_t *)vx_arena_calloc(ctx->scratch, nw, sizeof(uint64_t));
            uint32_t  vvn = 0;
            for (uint32_t i = 0; i < n; ++i) {
                if (!rows[i].val_null) {
                    v1[i] = rows[i].v_i64;
                    vv1[i >> 6] |= (1ULL << (i & 63u));
                    vvn++;
                } else {
                    v1[i] = 0;
                }
            }
            out->cols[1] = (vx_vec_t){
                .type = VX_TYPE_I64, .kind = VX_VEC_FLAT, .has_nulls = (vvn < n) ? 1u : 0u,
                .phys_len = n, .data = v1, .validity = (vvn < n) ? vv1 : NULL,
                .owner = vx_owner_retain(&ctx->scratch->hdr)
            };
        } else {
            if (make_str_vec(ctx->scratch, rows, n, false, &out->cols[1]) != VX_OK) {
                return VX_OP_OOM;
            }
        }
    } else if (cfg->schema == SCH_F64_I64) {
        double   *k0  = (double *)vx_arena_alloc(ctx->scratch, (size_t)n * sizeof(*k0));
        uint64_t *kv0 = (uint64_t *)vx_arena_calloc(ctx->scratch, nw, sizeof(uint64_t));
        uint32_t  vn  = 0;
        int64_t  *v1  = (int64_t *)vx_arena_alloc(ctx->scratch, (size_t)n * sizeof(*v1));
        for (uint32_t i = 0; i < n; ++i) {
            if (!rows[i].key_null) {
                k0[i] = rows[i].k_f64;
                kv0[i >> 6] |= (1ULL << (i & 63u));
                vn++;
            } else {
                k0[i] = 0.0;
            }
            v1[i] = rows[i].v_i64;
        }
        out->cols[0] = (vx_vec_t){
            .type = VX_TYPE_F64, .kind = VX_VEC_FLAT, .has_nulls = (vn < n) ? 1u : 0u,
            .phys_len = n, .data = k0, .validity = (vn < n) ? kv0 : NULL,
            .owner = vx_owner_retain(&ctx->scratch->hdr)
        };
        out->cols[1] = (vx_vec_t){
            .type = VX_TYPE_I64, .kind = VX_VEC_FLAT, .phys_len = n,
            .data = v1, .owner = vx_owner_retain(&ctx->scratch->hdr)
        };
    } else { /* SCH_STR_I64 */
        if (make_str_vec(ctx->scratch, rows, n, true, &out->cols[0]) != VX_OK) return VX_OP_OOM;
        int64_t *v1 = (int64_t *)vx_arena_alloc(ctx->scratch, (size_t)n * sizeof(*v1));
        for (uint32_t i = 0; i < n; ++i) v1[i] = rows[i].v_i64;
        out->cols[1] = (vx_vec_t){
            .type = VX_TYPE_I64, .kind = VX_VEC_FLAT, .phys_len = n,
            .data = v1, .owner = vx_owner_retain(&ctx->scratch->hdr)
        };
    }

    return VX_OP_HAVE_MORE_OUTPUT;
}

static const vx_source_vtbl_t MEM_SRC_VTBL = {
    .name           = "MemTestSource",
    .init_global    = mem_init_g,
    .init_local     = mem_init_l,
    .next_batch     = mem_next_batch,
    .destroy_local  = mem_destroy_l,
    .destroy_global = mem_destroy_g
};

static uint32_t test_filter_i64(const int64_t *col, const uint64_t *validity,
                                const vx_sel_t *in_sel, vx_sel_t *out_sel,
                                vx_cmp_op_t op, int64_t rhs) {
    uint32_t out_n = 0;
    for (uint32_t i = 0; i < in_sel->count; ++i) {
        uint32_t r = in_sel->is_identity ? i : in_sel->idx[i];
        if (validity && !((validity[r >> 6] >> (r & 63u)) & 1ULL)) continue;
        int64_t v = col[r];
        bool ok = false;
        switch (op) {
        case VX_CMP_EQ: ok = (v == rhs); break;
        case VX_CMP_NE: ok = (v != rhs); break;
        case VX_CMP_LT: ok = (v <  rhs); break;
        case VX_CMP_LE: ok = (v <= rhs); break;
        case VX_CMP_GT: ok = (v >  rhs); break;
        case VX_CMP_GE: ok = (v >= rhs); break;
        }
        if (ok) out_sel->idx[out_n++] = r;
    }
    out_sel->count       = out_n;
    out_sel->is_identity = false;
    return out_n;
}

static const vx_simd_ops_t TEST_SIMD_OPS = {
    .isa_name   = "test_scalar",
    .filter_i64 = test_filter_i64
};

static vx_result_t *run_ghj_to_result(const vx_ghj_cfg_t *base_cfg, size_t work_mem,
                                      const char *const *col_names, vx_status_t *out_st) {
    vx_arena_t *out_arena = vx_arena_create(64u * 1024u, 8u * 1024u * 1024u, 0);
    assert(out_arena != NULL);

    vx_result_cfg_t rcfg = {
        .ncols     = base_cfg->n_out_cols,
        .col_names = col_names,
        .col_types = base_cfg->out_types
    };
    vx_ghj_cfg_t cfg = *base_cfg;
    cfg.final_sink   = (vx_sink_t){ .vtbl = &VX_SINK_RESULT, .plan_cfg = &rcfg };

    vx_err_t      err  = { 0 };
    vx_exec_ctx_t rctx = {
        .worker_id      = 0,
        .nworkers       = 1,
        .scratch        = NULL,
        .out_arena      = out_arena,
        .simd           = &TEST_SIMD_OPS,
        .work_mem_bytes = work_mem,
        .cancelled      = NULL,
        .err            = &err
    };

    void       *gs = NULL;
    vx_status_t st = vx_grace_hash_join_execute(&cfg, NULL, &rctx, &gs);
    if (out_st) *out_st = st;

    vx_result_t *res = (st == VX_OK) ? vx_result_sink_take(gs) : NULL;
    vx_owner_release(&out_arena->hdr);
    return res;
}

static uint64_t sum_col_i64(const vx_result_t *res, uint32_t col_idx, uint64_t *out_nulls) {
    uint64_t sum   = 0;
    uint64_t nulls = 0;
    for (uint32_t b = 0; b < res->nbatches; ++b) {
        const vx_res_batch_t *rb  = &res->batches[b];
        const vx_vec_t       *vec = &rb->cols[col_idx];
        const int64_t        *d   = (const int64_t *)vec->data;
        for (uint32_t r = 0; r < rb->nrows; ++r) {
            if (vec->has_nulls && vec->validity && !((vec->validity[r >> 6] >> (r & 63u)) & 1ULL)) {
                nulls++;
            } else {
                sum += (uint64_t)d[r];
            }
        }
    }
    if (out_nulls) *out_nulls = nulls;
    return sum;
}

/* ============================================================================
 * 1. INNER (with Smaller-Side Swap), LEFT (null_part + -0.0/NaN), SEMI, ANTI
 * ============================================================================ */
static void test_ghj_join_types_and_null_nan(void) {
    printf("[1/5] Testing INNER (smaller-side swap), LEFT (null_part/-0.0/NaN), SEMI, ANTI...\n");

    /* Left: 6 rows across matches, unmatched, -0.0, NaN, NULL */
    const test_row_t lrows[6] = {
        { .k_f64 = -0.0,      .v_i64 = 10 }, /* matches +0.0 on Right (x2) */
        { .k_f64 = 2.0,       .v_i64 = 20 }, /* matches 2.0 (x1) */
        { .k_f64 = 3.0,       .v_i64 = 30 }, /* unmatched non-null */
        { .k_f64 = NAN,       .v_i64 = 40 }, /* NaN -> null_part */
        { .key_null = true,   .v_i64 = 50 }, /* NULL -> null_part */
        { .k_f64 = 9.0,       .v_i64 = 60 }  /* unmatched non-null */
    };
    /* Right: 10 rows so Left < Right on bucket sizes -> exercises allow_build_swap = true */
    const test_row_t rrows[10] = {
        { .k_f64 = +0.0,      .v_i64 = 100 },
        { .k_f64 = +0.0,      .v_i64 = 200 },
        { .k_f64 = 2.0,       .v_i64 = 300 },
        { .k_f64 = NAN,       .v_i64 = 999 }, /* dropped on build side */
        { .key_null = true,   .v_i64 = 888 }, /* dropped on build side */
        { .k_f64 = 100.0,     .v_i64 = 1 },
        { .k_f64 = 101.0,     .v_i64 = 1 },
        { .k_f64 = 102.0,     .v_i64 = 1 },
        { .k_f64 = 103.0,     .v_i64 = 1 },
        { .k_f64 = 104.0,     .v_i64 = 1 }
    };

    mem_src_cfg_t lcfg = { .schema = SCH_F64_I64, .rows = lrows, .nrows = 6u, .batch_sz = 3u };
    mem_src_cfg_t rcfg = { .schema = SCH_F64_I64, .rows = rrows, .nrows = 10u, .batch_sz = 4u };

    const vx_type_t side_types[2] = { VX_TYPE_F64, VX_TYPE_I64 };
    const uint32_t  id_cols[2]    = { 0u, 1u };
    const uint32_t  kpos[1]       = { 0u };

    const vx_hj_out_col_t out_cols[2] = {
        { .from_build = false, .src_col_idx = 1u, .table_col_idx = 1u }, /* l_val */
        { .from_build = true,  .src_col_idx = 1u, .table_col_idx = 1u }  /* r_val */
    };
    const vx_type_t   out_types[2] = { VX_TYPE_I64, VX_TYPE_I64 };
    const char *const out_names[2] = { "lv", "rv" };

    vx_ghj_cfg_t cfg = {
        .join_type        = VX_JOIN_INNER,
        .allow_build_swap = true,
        .probe_side = {
            .source        = { .vtbl = &MEM_SRC_VTBL, .out_types = side_types, .out_ncols = 2u, .plan_cfg = &lcfg },
            .ncols         = 2u, .col_types = side_types,
            .in_batch_cols = id_cols, .in_table_cols = id_cols,
            .key_col_pos   = kpos, .nkeys = 1u
        },
        .build_side = {
            .source        = { .vtbl = &MEM_SRC_VTBL, .out_types = side_types, .out_ncols = 2u, .plan_cfg = &rcfg },
            .ncols         = 2u, .col_types = side_types,
            .in_batch_cols = id_cols, .in_table_cols = id_cols,
            .key_col_pos   = kpos, .nkeys = 1u
        },
        .out_cols   = out_cols,
        .out_types  = out_types,
        .n_out_cols = 2u,
        .spill_dir  = "/tmp"
    };

    vx_status_t st = VX_OK;
    /* INNER: (-0.0 matches +0.0 twice -> lv=10+10, rv=100+200) + (2.0 matches -> lv=20, rv=300) */
    vx_result_t *res = run_ghj_to_result(&cfg, VX_GHJ_MIN_WORK_MEM, out_names, &st);
    assert(st == VX_OK && res != NULL);
    assert(res->total_rows == 3u);
    assert(sum_col_i64(res, 0u, NULL) == 40u);
    assert(sum_col_i64(res, 1u, NULL) == 600u);
    vx_owner_release(&res->hdr);

    /* LEFT: 3 matched + 4 unmatched (3.0, NaN, NULL, 9.0) = 7 rows; lv sum = 10+10+20+30+40+50+60 = 220; 4 NULL rvs */
    cfg.join_type        = VX_JOIN_LEFT;
    cfg.allow_build_swap = false;
    res = run_ghj_to_result(&cfg, VX_GHJ_MIN_WORK_MEM, out_names, &st);
    assert(st == VX_OK && res != NULL);
    assert(res->total_rows == 7u);
    uint64_t rnulls = 0;
    assert(sum_col_i64(res, 0u, NULL) == 220u);
    assert(sum_col_i64(res, 1u, &rnulls) == 600u);
    assert(rnulls == 4u);
    vx_owner_release(&res->hdr);

    /* SEMI: probe-only columns, (-0.0 -> lv=10, 2.0 -> lv=20) = 2 rows, sum=30 */
    const vx_hj_out_col_t semi_cols[1] = {
        { .from_build = false, .src_col_idx = 1u, .table_col_idx = 1u }
    };
    const vx_type_t   semi_types[1] = { VX_TYPE_I64 };
    const char *const semi_names[1] = { "lv" };
    cfg.join_type  = VX_JOIN_SEMI;
    cfg.out_cols   = semi_cols;
    cfg.out_types  = semi_types;
    cfg.n_out_cols = 1u;
    res = run_ghj_to_result(&cfg, VX_GHJ_MIN_WORK_MEM, semi_names, &st);
    assert(st == VX_OK && res != NULL);
    assert(res->total_rows == 2u);
    assert(sum_col_i64(res, 0u, NULL) == 30u);
    vx_owner_release(&res->hdr);

    /* ANTI: 3.0(30), NaN(40), NULL(50), 9.0(60) = 4 rows, sum=180 */
    cfg.join_type = VX_JOIN_ANTI;
    res = run_ghj_to_result(&cfg, VX_GHJ_MIN_WORK_MEM, semi_names, &st);
    assert(st == VX_OK && res != NULL);
    assert(res->total_rows == 4u);
    assert(sum_col_i64(res, 0u, NULL) == 180u);
    vx_owner_release(&res->hdr);
}

/* ============================================================================
 * 2. Empty Build & Empty Probe Edge Cases + String Keys
 * ============================================================================ */
static void test_ghj_empty_and_str_keys(void) {
    printf("[2/5] Testing empty build/probe sides & out-of-line string keys...\n");

    const test_row_t lrows[3] = {
        { .s_ptr = "alpha_long_join_key_0001", .s_len = 24, .v_i64 = 10 },
        { .s_ptr = "beta",                     .s_len = 4,  .v_i64 = 20 },
        { .key_null = true,                    .v_i64 = 30 }
    };
    mem_src_cfg_t lcfg   = { .schema = SCH_STR_I64, .rows = lrows, .nrows = 3u, .batch_sz = 2u };
    mem_src_cfg_t e_rcfg = { .schema = SCH_STR_I64, .rows = NULL,  .nrows = 0u, .batch_sz = 2u };

    const vx_type_t side_types[2] = { VX_TYPE_STR, VX_TYPE_I64 };
    const uint32_t  id_cols[2]    = { 0u, 1u };
    const uint32_t  kpos[1]       = { 0u };
    const vx_hj_out_col_t out_cols[2] = {
        { .from_build = false, .src_col_idx = 1u, .table_col_idx = 1u },
        { .from_build = true,  .src_col_idx = 1u, .table_col_idx = 1u }
    };
    const vx_type_t   out_types[2] = { VX_TYPE_I64, VX_TYPE_I64 };
    const char *const out_names[2] = { "lv", "rv" };

    vx_ghj_cfg_t cfg = {
        .join_type = VX_JOIN_INNER,
        .probe_side = {
            .source = { .vtbl = &MEM_SRC_VTBL, .out_types = side_types, .out_ncols = 2u, .plan_cfg = &lcfg },
            .ncols = 2u, .col_types = side_types, .in_batch_cols = id_cols, .in_table_cols = id_cols,
            .key_col_pos = kpos, .nkeys = 1u
        },
        .build_side = {
            .source = { .vtbl = &MEM_SRC_VTBL, .out_types = side_types, .out_ncols = 2u, .plan_cfg = &e_rcfg },
            .ncols = 2u, .col_types = side_types, .in_batch_cols = id_cols, .in_table_cols = id_cols,
            .key_col_pos = kpos, .nkeys = 1u
        },
        .out_cols = out_cols, .out_types = out_types, .n_out_cols = 2u, .spill_dir = "/tmp"
    };

    vx_status_t  st  = VX_OK;
    vx_result_t *res = run_ghj_to_result(&cfg, VX_GHJ_MIN_WORK_MEM, out_names, &st);
    assert(st == VX_OK && res->total_rows == 0u);
    vx_owner_release(&res->hdr);

    /* LEFT with completely empty build side -> all 3 probe rows emitted with NULL build col */
    cfg.join_type = VX_JOIN_LEFT;
    res = run_ghj_to_result(&cfg, VX_GHJ_MIN_WORK_MEM, out_names, &st);
    assert(st == VX_OK && res->total_rows == 3u);
    uint64_t rnulls = 0;
    assert(sum_col_i64(res, 0u, NULL) == 60u);
    assert(sum_col_i64(res, 1u, &rnulls) == 0u && rnulls == 3u);
    vx_owner_release(&res->hdr);

    /* Now non-empty matching build with long string key */
    const test_row_t rrows[2] = {
        { .s_ptr = "alpha_long_join_key_0001", .s_len = 24, .v_i64 = 7 },
        { .s_ptr = "gamma_long_join_key_9999", .s_len = 24, .v_i64 = 9 }
    };
    mem_src_cfg_t rcfg = { .schema = SCH_STR_I64, .rows = rrows, .nrows = 2u, .batch_sz = 2u };
    cfg.build_side.source.plan_cfg = &rcfg;
    cfg.join_type                  = VX_JOIN_INNER;
    cfg.allow_build_swap           = true;
    res = run_ghj_to_result(&cfg, VX_GHJ_MIN_WORK_MEM, out_names, &st);
    assert(st == VX_OK && res->total_rows == 1u);
    assert(sum_col_i64(res, 0u, NULL) == 10u);
    assert(sum_col_i64(res, 1u, NULL) == 7u);
    vx_owner_release(&res->hdr);
}

/* ============================================================================
 * 3. Recursive Salted Radix Repartitioning (Depth 0 Overflow -> Depth 1+ Split)
 * ============================================================================ */
static uint64_t test_mix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}
static uint64_t test_hash_i64(int64_t v, uint64_t salt) {
    uint64_t k = test_mix64((uint64_t)v);
    return test_mix64(salt ^ (k + 0x9e3779b97f4a7c15ULL + (salt << 6) + (salt >> 2)));
}

static void test_ghj_recursive_repartition(void) {
    printf("[3/5] Testing salted recursive radix repartitioning under work_mem cap...\n");

    /* Find 2 i64 keys that deterministically collide at depth 0 but diverge at depth 1. */
    const uint64_t s0 = 0x517cc1b727220a95ULL;
    const uint64_t s1 = 0x9e3779b97f4a7c15ULL;
    uint32_t       b0_target = (uint32_t)((test_hash_i64(0, s0) >> 58) & 63u);
    uint32_t       b1_k0     = (uint32_t)((test_hash_i64(0, s1) >> 58) & 63u);
    int64_t        k1        = 0;
    for (int64_t x = 1; x < 100000; ++x) {
        if (((uint32_t)((test_hash_i64(x, s0) >> 58) & 63u)) == b0_target &&
            ((uint32_t)((test_hash_i64(x, s1) >> 58) & 63u)) != b1_k0) {
            k1 = x;
            break;
        }
    }
    assert(k1 > 0);

    /* Each key gets 256 rows * ~1450B (~370 KB < 512 KB), combined ~740 KB > 512 KB at depth 0,
     * forcing depth 0 -> depth 1 salted split and exact resolution without chunked fallback. */
    const uint32_t ROWS_PER_KEY = 256u;
    const uint32_t N_BUILD      = 2u * ROWS_PER_KEY;
    const uint32_t N_PROBE      = 64u;
    char          *big_str      = (char *)malloc(1400u);
    memset(big_str, 'Z', 1400u);

    test_row_t *brows = (test_row_t *)calloc(N_BUILD, sizeof(*brows));
    test_row_t *prows = (test_row_t *)calloc(N_PROBE, sizeof(*prows));
    for (uint32_t i = 0; i < N_BUILD; ++i) {
        brows[i] = (test_row_t){ .k_i64 = (i & 1u) ? k1 : 0, .s_ptr = big_str, .s_len = 1400 };
    }
    for (uint32_t i = 0; i < N_PROBE; ++i) {
        prows[i] = (test_row_t){ .k_i64 = (i & 1u) ? k1 : 0, .v_i64 = 1 };
    }

    mem_src_cfg_t pcfg = { .schema = SCH_I64_I64, .rows = prows, .nrows = N_PROBE, .batch_sz = 32u };
    mem_src_cfg_t bcfg = { .schema = SCH_I64_STR, .rows = brows, .nrows = N_BUILD, .batch_sz = 128u };

    const vx_type_t ptypes[2] = { VX_TYPE_I64, VX_TYPE_I64 };
    const vx_type_t btypes[2] = { VX_TYPE_I64, VX_TYPE_STR };
    const uint32_t  id_cols[2] = { 0u, 1u };
    const uint32_t  kpos[1]    = { 0u };

    const vx_hj_out_col_t out_cols[2] = {
        { .from_build = false, .src_col_idx = 0u, .table_col_idx = 0u }, /* key */
        { .from_build = false, .src_col_idx = 1u, .table_col_idx = 1u }  /* val=1 */
    };
    const vx_type_t   out_types[2] = { VX_TYPE_I64, VX_TYPE_I64 };
    const char *const out_names[2] = { "k", "v" };

    vx_ghj_cfg_t cfg = {
        .join_type        = VX_JOIN_INNER,
        .allow_build_swap = false, /* keep b_side (~2.9 MB) on build to force repartition */
        .probe_side = {
            .source = { .vtbl = &MEM_SRC_VTBL, .out_types = ptypes, .out_ncols = 2u, .plan_cfg = &pcfg },
            .ncols = 2u, .col_types = ptypes, .in_batch_cols = id_cols, .in_table_cols = id_cols,
            .key_col_pos = kpos, .nkeys = 1u
        },
        .build_side = {
            .source = { .vtbl = &MEM_SRC_VTBL, .out_types = btypes, .out_ncols = 2u, .plan_cfg = &bcfg },
            .ncols = 2u, .col_types = btypes, .in_batch_cols = id_cols, .in_table_cols = id_cols,
            .key_col_pos = kpos, .nkeys = 1u
        },
        .out_cols = out_cols, .out_types = out_types, .n_out_cols = 2u, .spill_dir = "/tmp"
    };

    vx_status_t  st  = VX_OK;
    vx_result_t *res = run_ghj_to_result(&cfg, VX_GHJ_MIN_WORK_MEM, out_names, &st);
    assert(st == VX_OK && res != NULL);
    /* Each of 64 probe rows (32 for key 0, 32 for k1) matches 256 build rows -> 64 * 256 = 16384 rows */
    assert(res->total_rows == 16384u);
    assert(sum_col_i64(res, 1u, NULL) == 16384u);
    vx_owner_release(&res->hdr);

    free(brows);
    free(prows);
    free(big_str);
}

/* ============================================================================
 * 4. Depth-3 Pathological Single-Key Skew Fallback & LEFT MEMLIM Guard
 * ============================================================================ */
static void test_ghj_depth3_skew_fallback(void) {
    printf("[4/5] Testing depth-3 single-key skew chunked fallback (INNER) and MEMLIM (LEFT)...\n");

    /* 1200 build rows ALL with key = 777 and 700B payload (~880 KB > 512 KiB single-key bucket) */
    const uint32_t N_BUILD = 1200u;
    const uint32_t N_PROBE = 4u;
    char          *big_str = (char *)malloc(700u);
    memset(big_str, 'S', 700u);

    test_row_t *brows = (test_row_t *)calloc(N_BUILD, sizeof(*brows));
    test_row_t *prows = (test_row_t *)calloc(N_PROBE, sizeof(*prows));
    for (uint32_t i = 0; i < N_BUILD; ++i) {
        brows[i] = (test_row_t){ .k_i64 = 777, .s_ptr = big_str, .s_len = 700 };
    }
    for (uint32_t i = 0; i < N_PROBE; ++i) {
        prows[i] = (test_row_t){ .k_i64 = 777, .v_i64 = (int64_t)(i + 1u) };
    }

    mem_src_cfg_t pcfg = { .schema = SCH_I64_I64, .rows = prows, .nrows = N_PROBE, .batch_sz = 4u };
    mem_src_cfg_t bcfg = { .schema = SCH_I64_STR, .rows = brows, .nrows = N_BUILD, .batch_sz = 200u };

    const vx_type_t ptypes[2]  = { VX_TYPE_I64, VX_TYPE_I64 };
    const vx_type_t btypes[2]  = { VX_TYPE_I64, VX_TYPE_STR };
    const uint32_t  id_cols[2] = { 0u, 1u };
    const uint32_t  kpos[1]    = { 0u };
    const vx_hj_out_col_t out_cols[2] = {
        { .from_build = false, .src_col_idx = 0u, .table_col_idx = 0u },
        { .from_build = false, .src_col_idx = 1u, .table_col_idx = 1u }
    };
    const vx_type_t   out_types[2] = { VX_TYPE_I64, VX_TYPE_I64 };
    const char *const out_names[2] = { "k", "v" };

    vx_ghj_cfg_t cfg = {
        .join_type        = VX_JOIN_INNER,
        .allow_build_swap = false,
        .probe_side = {
            .source = { .vtbl = &MEM_SRC_VTBL, .out_types = ptypes, .out_ncols = 2u, .plan_cfg = &pcfg },
            .ncols = 2u, .col_types = ptypes, .in_batch_cols = id_cols, .in_table_cols = id_cols,
            .key_col_pos = kpos, .nkeys = 1u
        },
        .build_side = {
            .source = { .vtbl = &MEM_SRC_VTBL, .out_types = btypes, .out_ncols = 2u, .plan_cfg = &bcfg },
            .ncols = 2u, .col_types = btypes, .in_batch_cols = id_cols, .in_table_cols = id_cols,
            .key_col_pos = kpos, .nkeys = 1u
        },
        .out_cols = out_cols, .out_types = out_types, .n_out_cols = 2u, .spill_dir = "/tmp"
    };

    /* INNER: chunked build-probe across work_mem chunks yields exact 1200 * (1+2+3+4) = 12000 sum */
    vx_status_t  st  = VX_OK;
    vx_result_t *res = run_ghj_to_result(&cfg, VX_GHJ_MIN_WORK_MEM, out_names, &st);
    assert(st == VX_OK && res != NULL);
    assert(res->total_rows == N_BUILD * N_PROBE);
    assert(sum_col_i64(res, 1u, NULL) == (uint64_t)N_BUILD * 10ULL);
    vx_owner_release(&res->hdr);

    /* LEFT on depth-3 single-key skew exceeding work_mem must return VX_ERR_MEMLIM cleanly */
    cfg.join_type = VX_JOIN_LEFT;
    res = run_ghj_to_result(&cfg, VX_GHJ_MIN_WORK_MEM, out_names, &st);
    assert(st == VX_ERR_MEMLIM && res == NULL);

    free(brows);
    free(prows);
    free(big_str);
}

/* ============================================================================
 * 5. Post-Join Filter + BorrowSink into VX_SINK_HASH_AGG
 * ============================================================================ */
static void test_ghj_post_filter_and_agg_borrow(void) {
    printf("[5/5] Testing post-join Filter + VX_SINK_BORROW into VX_SINK_HASH_AGG...\n");

    const test_row_t lrows[5] = {
        { .k_i64 = 1, .v_i64 = 10 },
        { .k_i64 = 1, .v_i64 = 60 },
        { .k_i64 = 2, .v_i64 = 80 },
        { .k_i64 = 3, .v_i64 = 90 }, /* unmatched */
        { .key_null = true, .v_i64 = 100 } /* null key -> null_part */
    };
    const test_row_t rrows[2] = {
        { .k_i64 = 1, .v_i64 = 5 },
        { .k_i64 = 2, .v_i64 = 7 }
    };

    mem_src_cfg_t lcfg = { .schema = SCH_I64_I64, .rows = lrows, .nrows = 5u, .batch_sz = 3u };
    mem_src_cfg_t rcfg = { .schema = SCH_I64_I64, .rows = rrows, .nrows = 2u, .batch_sz = 2u };

    const vx_type_t stypes[2] = { VX_TYPE_I64, VX_TYPE_I64 };
    const uint32_t  id_cols[2] = { 0u, 1u };
    const uint32_t  kpos[1]    = { 0u };
    const vx_hj_out_col_t out_cols[2] = {
        { .from_build = false, .src_col_idx = 0u, .table_col_idx = 0u }, /* l_key (may be NULL) */
        { .from_build = false, .src_col_idx = 1u, .table_col_idx = 1u }  /* l_val */
    };

    /* Post-join Filter: l_val > 50 (surviving rows: (1,60), (2,80), (3,90), (NULL,100)) */
    vx_filter_pred_t pred = {
        .kind          = VX_PRED_COL_LIT,
        .cmp           = VX_CMP_GT,
        .type          = VX_TYPE_I64,
        .batch_col_idx = 1u,
        .table_col_idx = 1u,
        .lit.i64       = 50
    };
    vx_filter_cfg_t fcfg = { .preds = &pred, .npreds = 1u };
    vx_op_t post_ops[1] = {
        { .vtbl = &VX_OP_FILTER, .out_types = stypes, .out_ncols = 2u, .plan_cfg = &fcfg }
    };

    /* Global ungrouped HashAgg: COUNT(*), SUM(l_val) over all post-filter joined rows */
    const vx_agg_spec_t aggs[2] = {
        { .kind = VX_AGG_COUNT_STAR, .in_type = VX_TYPE_I64, .out_type = VX_TYPE_I64 },
        { .kind = VX_AGG_SUM, .in_type = VX_TYPE_I64, .out_type = VX_TYPE_I64, .batch_col_idx = 1u, .table_col_idx = 1u }
    };
    vx_hagg_cfg_t acfg = {
        .key_batch_cols = NULL,
        .key_table_cols = NULL,
        .key_types      = NULL,
        .n_keys         = 0u,
        .aggs           = aggs,
        .n_aggs         = 2u,
        .spill_dir      = "/tmp"
    };

    vx_ghj_cfg_t cfg = {
        .join_type        = VX_JOIN_LEFT,
        .allow_build_swap = false,
        .probe_side = {
            .source = { .vtbl = &MEM_SRC_VTBL, .out_types = stypes, .out_ncols = 2u, .plan_cfg = &lcfg },
            .ncols = 2u, .col_types = stypes, .in_batch_cols = id_cols, .in_table_cols = id_cols,
            .key_col_pos = kpos, .nkeys = 1u
        },
        .build_side = {
            .source = { .vtbl = &MEM_SRC_VTBL, .out_types = stypes, .out_ncols = 2u, .plan_cfg = &rcfg },
            .ncols = 2u, .col_types = stypes, .in_batch_cols = id_cols, .in_table_cols = id_cols,
            .key_col_pos = kpos, .nkeys = 1u
        },
        .out_cols   = out_cols,
        .out_types  = stypes,
        .n_out_cols = 2u,
        .post_ops   = post_ops,
        .n_post_ops = 1u,
        .final_sink = { .vtbl = &VX_SINK_HASH_AGG, .plan_cfg = &acfg },
        .spill_dir  = "/tmp"
    };

    vx_arena_t *out_arena = vx_arena_create(64u * 1024u, 1024u * 1024u, 0);
    vx_err_t    err       = { 0 };
    vx_exec_ctx_t rctx    = {
        .worker_id      = 0,
        .nworkers       = 1,
        .scratch        = NULL,
        .out_arena      = out_arena,
        .simd           = &TEST_SIMD_OPS,
        .work_mem_bytes = VX_GHJ_MIN_WORK_MEM,
        .cancelled      = NULL,
        .err            = &err
    };

    void *agg_g = NULL;
    assert(vx_grace_hash_join_execute(&cfg, NULL, &rctx, &agg_g) == VX_OK && agg_g != NULL);

    vx_hagg_table_t *ht      = vx_hagg_sink_take(agg_g);
    VX_SINK_HASH_AGG.destroy_global(agg_g);
    assert(ht != NULL && !ht->is_spilled);
    uint64_t         cnt     = 0;
    int64_t          val_sum = 0;
    uint32_t         groups  = 0;
    for (uint32_t p = 0; p < VX_HAGG_NPARTS; ++p) {
        const vx_hagg_part_t *pt = &ht->parts[p];
        if (pt->n_groups > 0) {
            groups  += pt->n_groups;
            cnt     += pt->aggs[0].count;
            val_sum += pt->aggs[1].v.i64;
        }
    }
    assert(groups == 1u);
    assert(cnt == 4u);
    assert(val_sum == 330); /* 60 + 80 + 90 + 100 */

    vx_owner_release(&ht->hdr);
    vx_owner_release(&out_arena->hdr);
}

int main(void) {
    printf("=== V2 Grace Hash Join Verification ===\n");
    test_ghj_join_types_and_null_nan();
    test_ghj_empty_and_str_keys();
    test_ghj_recursive_repartition();
    test_ghj_depth3_skew_fallback();
    test_ghj_post_filter_and_agg_borrow();
    printf("All 5 Grace Hash Join tests passed successfully!\n");
    return 0;
}
