#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vx_alloc.h"
#include "vx_chunk.h"
#include "vx_idx.h"
#include "vx_manifest.h"
#include "vx_owner.h"
#include "vx_plan.h"

#define CHECK(cond) do {                                                 \
    if (!(cond)) {                                                       \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
        abort();                                                         \
    }                                                                    \
} while (0)

#if defined(VEX_ENABLE_OOM_INJECT) && VEX_ENABLE_OOM_INJECT
_Thread_local vx_oom_tls_t g_vx_oom_tls = { 0 };
#endif

static void dummy_owner_destroy(vx_owner_t *o) {
    (void)o;
}

static vx_lpred_t make_cmp_i64(uint32_t col, vx_cmp_op_t op, int64_t val) {
    vx_lpred_t p;
    memset(&p, 0, sizeof(p));
    p.kind      = VX_PRED_CMP_LIT;
    p.op        = op;
    p.col_idx   = col;
    p.lit.type  = VX_TYPE_I64;
    p.lit.v.i64 = val;
    vx_cm_set(&p.cols_used, col);
    return p;
}

static vx_lpred_t make_cmp_u64(uint32_t col, vx_cmp_op_t op, uint64_t val) {
    vx_lpred_t p;
    memset(&p, 0, sizeof(p));
    p.kind      = VX_PRED_CMP_LIT;
    p.op        = op;
    p.col_idx   = col;
    p.lit.type  = VX_TYPE_U64;
    p.lit.v.u64 = val;
    vx_cm_set(&p.cols_used, col);
    return p;
}

static vx_lpred_t make_cmp_f64(uint32_t col, vx_cmp_op_t op, double val) {
    vx_lpred_t p;
    memset(&p, 0, sizeof(p));
    p.kind      = VX_PRED_CMP_LIT;
    p.op        = op;
    p.col_idx   = col;
    p.lit.type  = VX_TYPE_F64;
    p.lit.v.f64 = val;
    vx_cm_set(&p.cols_used, col);
    return p;
}

static vx_lpred_t make_cmp_bool(uint32_t col, vx_cmp_op_t op, uint8_t b) {
    vx_lpred_t p;
    memset(&p, 0, sizeof(p));
    p.kind     = VX_PRED_CMP_LIT;
    p.op       = op;
    p.col_idx  = col;
    p.lit.type = VX_TYPE_BOOL;
    p.lit.v.b  = b;
    vx_cm_set(&p.cols_used, col);
    return p;
}

static vx_lpred_t make_cmp_str(uint32_t col, vx_cmp_op_t op, const char *s) {
    vx_lpred_t p;
    memset(&p, 0, sizeof(p));
    p.kind            = VX_PRED_CMP_LIT;
    p.op              = op;
    p.col_idx         = col;
    p.lit.type        = VX_TYPE_STR;
    p.lit.v.str.bytes = (const uint8_t *)s;
    p.lit.v.str.len   = (int32_t)strlen(s);
    vx_cm_set(&p.cols_used, col);
    return p;
}

/* ============================================================================
 * 1. Zone-Map Pruning Soundness (Hot + Cold, BOOL/I64/U64/F64-NaN/str4/NULL)
 * ============================================================================ */
static void test_zmap_pruning_soundness(void) {
    printf("[1/6] Testing Hot+Cold Zone-Map pruning soundness (BOOL/I64/U64/F64-NaN/str4/NULL)...\n");

    vx_type_t types[6] = {
        VX_TYPE_U64, VX_TYPE_BOOL, VX_TYPE_I64, VX_TYPE_F64, VX_TYPE_STR, VX_TYPE_I64
    };

    /* 2 Hot chunks + 1 Cold segment (2 chunks) = 4 chunks total */
    vx_chunk_t hch[2];
    vx_col_chunk_t hcols[2][6];
    vx_delmap_t *hdm[2] = { NULL, NULL };
    vx_hot_chunk_entry_t hot[2];
    memset(hch, 0, sizeof(hch));
    memset(hcols, 0, sizeof(hcols));
    memset(hot, 0, sizeof(hot));

    for (uint32_t i = 0; i < 2u; ++i) {
        vx_owner_init(&hch[i].hdr, VX_OWN_CHUNK, dummy_owner_destroy);
        hch[i].nrows = 1000u; hch[i].ncols = 6u; hch[i].cols = hcols[i];
        for (uint32_t c = 0; c < 6u; ++c) hcols[i][c].type = types[c];
        hot[i].chunk = &hch[i];
    }

    /* Hot chunk 0: bool[0..0], i64[10..20], f64[-Inf..+Inf] (NaN-bearing), str["aa".."ac"], null_col(all NULL) */
    hcols[0][0].zone = (vx_zone_t){ .min_val.u64 = 1ULL, .max_val.u64 = 1000ULL, .has_bounds = 1u };
    hcols[0][1].zone = (vx_zone_t){ .min_val.u64 = 0ULL, .max_val.u64 = 0ULL, .has_bounds = 1u };
    hcols[0][2].zone = (vx_zone_t){ .min_val.i64 = 10LL, .max_val.i64 = 20LL, .has_bounds = 1u };
    hcols[0][3].zone = (vx_zone_t){ .min_val.f64 = -(double)INFINITY, .max_val.f64 = (double)INFINITY, .has_bounds = 1u };
    hcols[0][4].zone = (vx_zone_t){ .has_bounds = 1u };
    memcpy(hcols[0][4].zone.min_val.str4, "aa\0\0", 4u);
    memcpy(hcols[0][4].zone.max_val.str4, "ac\0\0", 4u);
    hcols[0][5].zone = (vx_zone_t){ .null_count = 1000u, .has_bounds = 0u }; /* all NULL */

    /* Hot chunk 1: bool[1..1], i64[100..200], f64[-5.0..5.0], str["user".."user"], valid non-null */
    hcols[1][0].zone = (vx_zone_t){ .min_val.u64 = 1001ULL, .max_val.u64 = 2000ULL, .has_bounds = 1u };
    hcols[1][1].zone = (vx_zone_t){ .min_val.u64 = 1ULL, .max_val.u64 = 1ULL, .has_bounds = 1u };
    hcols[1][2].zone = (vx_zone_t){ .min_val.i64 = 100LL, .max_val.i64 = 200LL, .has_bounds = 1u };
    hcols[1][3].zone = (vx_zone_t){ .min_val.f64 = -5.0, .max_val.f64 = 5.0, .has_bounds = 1u };
    hcols[1][4].zone = (vx_zone_t){ .has_bounds = 1u };
    memcpy(hcols[1][4].zone.min_val.str4, "user", 4u);
    memcpy(hcols[1][4].zone.max_val.str4, "user", 4u);
    hcols[1][5].zone = (vx_zone_t){ .min_val.i64 = 1LL, .max_val.i64 = 10LL, .null_count = 0u, .has_bounds = 1u };

    /* Cold segment with 2 chunks */
    vx_chunk_t cviews[2];
    vx_chunk_t *cv_ptrs[2] = { &cviews[0], &cviews[1] };
    vx_col_chunk_t ccols[2][6];
    memset(cviews, 0, sizeof(cviews));
    memset(ccols, 0, sizeof(ccols));
    for (uint32_t k = 0; k < 2u; ++k) {
        vx_owner_init(&cviews[k].hdr, VX_OWN_CHUNK, dummy_owner_destroy);
        cviews[k].nrows = 2000u; cviews[k].ncols = 6u; cviews[k].cols = ccols[k];
        for (uint32_t c = 0; c < 6u; ++c) ccols[k][c].type = types[c];
    }
    /* Cold chunk 0: i64[500..600], str["zeta".."zeta"] */
    ccols[0][0].zone = (vx_zone_t){ .min_val.u64 = 2001ULL, .max_val.u64 = 4000ULL, .has_bounds = 1u };
    ccols[0][1].zone = (vx_zone_t){ .min_val.u64 = 0ULL, .max_val.u64 = 1ULL, .has_bounds = 1u };
    ccols[0][2].zone = (vx_zone_t){ .min_val.i64 = 500LL, .max_val.i64 = 600LL, .has_bounds = 1u };
    ccols[0][3].zone = (vx_zone_t){ .min_val.f64 = 10.0, .max_val.f64 = 20.0, .has_bounds = 1u };
    ccols[0][4].zone = (vx_zone_t){ .has_bounds = 1u };
    memcpy(ccols[0][4].zone.min_val.str4, "zeta", 4u);
    memcpy(ccols[0][4].zone.max_val.str4, "zeta", 4u);
    ccols[0][5].zone = (vx_zone_t){ .min_val.i64 = 20LL, .max_val.i64 = 30LL, .null_count = 3u, .has_bounds = 1u };

    /* Cold chunk 1: i64[700..800], str["user".."zulu"] */
    ccols[1][0].zone = (vx_zone_t){ .min_val.u64 = 4001ULL, .max_val.u64 = 6000ULL, .has_bounds = 1u };
    ccols[1][1].zone = (vx_zone_t){ .min_val.u64 = 1ULL, .max_val.u64 = 1ULL, .has_bounds = 1u };
    ccols[1][2].zone = (vx_zone_t){ .min_val.i64 = 700LL, .max_val.i64 = 800LL, .has_bounds = 1u };
    ccols[1][3].zone = (vx_zone_t){ .min_val.f64 = 10.0, .max_val.f64 = 20.0, .has_bounds = 1u };
    ccols[1][4].zone = (vx_zone_t){ .has_bounds = 1u };
    memcpy(ccols[1][4].zone.min_val.str4, "user", 4u);
    memcpy(ccols[1][4].zone.max_val.str4, "zulu", 4u);
    ccols[1][5].zone = (vx_zone_t){ .min_val.i64 = 20LL, .max_val.i64 = 30LL, .has_bounds = 1u };

    vx_seg_hdr_t seg_hdr = { .table_id = 1u, .ncols = 6u, .segment_id = 10ULL, .nrows = 4000ULL };
    vx_seg_col_desc_t cdir[6];
    memset(cdir, 0, sizeof(cdir));
    cdir[0].type = VX_TYPE_U64;  cdir[0].seg_zone = (vx_zone_t){ .min_val.u64 = 2001ULL, .max_val.u64 = 6000ULL, .has_bounds = 1u };
    cdir[1].type = VX_TYPE_BOOL; cdir[1].seg_zone = (vx_zone_t){ .min_val.u64 = 0ULL, .max_val.u64 = 1ULL, .has_bounds = 1u };
    cdir[2].type = VX_TYPE_I64;  cdir[2].seg_zone = (vx_zone_t){ .min_val.i64 = 500LL, .max_val.i64 = 800LL, .has_bounds = 1u };
    cdir[3].type = VX_TYPE_F64;  cdir[3].seg_zone = (vx_zone_t){ .min_val.f64 = 10.0, .max_val.f64 = 20.0, .has_bounds = 1u };
    cdir[4].type = VX_TYPE_STR;  cdir[4].seg_zone = (vx_zone_t){ .has_bounds = 1u };
    memcpy(cdir[4].seg_zone.min_val.str4, "user", 4u);
    memcpy(cdir[4].seg_zone.max_val.str4, "zulu", 4u);
    cdir[5].type = VX_TYPE_I64;  cdir[5].seg_zone = (vx_zone_t){ .min_val.i64 = 20LL, .max_val.i64 = 30LL, .null_count = 3u, .has_bounds = 1u };

    vx_seg_t seg;
    memset(&seg, 0, sizeof(seg));
    vx_owner_init(&seg.hdr, VX_OWN_SEGMENT, dummy_owner_destroy);
    seg.file_hdr    = &seg_hdr;
    seg.col_dir     = cdir;
    seg.chunk_views = cv_ptrs;
    seg.nchunks     = 2u;

    vx_cold_seg_entry_t cold = { .meta = { .segment_id = 10ULL, .live_rows = 4000ULL }, .seg = &seg, .nchunks = 2u };
    vx_table_state_t ts;
    memset(&ts, 0, sizeof(ts));
    ts.table_id   = 1u; ts.name = (char *)"events"; ts.ncols = 6u; ts.pk_col_idx = 0u;
    ts.col_types  = types;
    ts.hot        = hot; ts.n_hot = 2u;
    ts.cold       = &cold; ts.n_cold = 1u;

    vx_plan_table_meta_t tmeta = { .state = &ts };
    vx_plan_opts_t opts = { .disable_indexes = true };

    /* Case A: str4 prefix longer than 4 bytes (`user_alice` matches `user` min/max in Hot 1 & Cold 1 only) */
    {
        vx_lpred_t pr = make_cmp_str(4u, VX_CMP_EQ, "user_alice");
        vx_lscan_cfg_t sc = { .table_id = 1u, .table_name = "events", .table_ncols = 6u };
        vx_lfilter_cfg_t fc = { .preds = &pr, .n_preds = 1u };
        vx_lplan_t lscan = { .kind = VX_LOP_SCAN, .node_cfg = &sc };
        vx_lplan_t lfilt = { .kind = VX_LOP_FILTER, .left = &lscan, .node_cfg = &fc };
        vx_plan_result_t res;
        CHECK(vx_plan_optimize(&lfilt, &tmeta, 1u, &opts, &res) == VX_OK);
        CHECK(res.root->access.path == VX_ACCESS_TABLE_SCAN);
        CHECK(res.root->access.chunks_total == 4u);
        CHECK(res.root->access.chunks_after_zmap == 2u); /* Hot 1 + Cold 1 */
        vx_plan_destroy(&res);
    }

    /* Case B: NaN-bearing Hot chunk 0 ([-Inf,+Inf]) never pruned by f64 == 99.0 */
    {
        vx_lpred_t pr = make_cmp_f64(3u, VX_CMP_EQ, 99.0);
        vx_lscan_cfg_t sc = { .table_id = 1u, .table_name = "events", .table_ncols = 6u };
        vx_lfilter_cfg_t fc = { .preds = &pr, .n_preds = 1u };
        vx_lplan_t lscan = { .kind = VX_LOP_SCAN, .node_cfg = &sc };
        vx_lplan_t lfilt = { .kind = VX_LOP_FILTER, .left = &lscan, .node_cfg = &fc };
        vx_plan_result_t res;
        CHECK(vx_plan_optimize(&lfilt, &tmeta, 1u, &opts, &res) == VX_OK);
        CHECK(res.root->access.chunks_after_zmap == 1u); /* Hot 0 survives cleanly */
        vx_plan_destroy(&res);
    }

    /* Case C: bool == true & all-NULL chunk exclusion + IS NULL */
    {
        vx_lpred_t pr = make_cmp_bool(1u, VX_CMP_EQ, 1u);
        vx_lscan_cfg_t sc = { .table_id = 1u, .table_name = "events", .table_ncols = 6u };
        vx_lfilter_cfg_t fc = { .preds = &pr, .n_preds = 1u };
        vx_lplan_t lscan = { .kind = VX_LOP_SCAN, .node_cfg = &sc };
        vx_lplan_t lfilt = { .kind = VX_LOP_FILTER, .left = &lscan, .node_cfg = &fc };
        vx_plan_result_t res;
        CHECK(vx_plan_optimize(&lfilt, &tmeta, 1u, &opts, &res) == VX_OK);
        CHECK(res.root->access.chunks_after_zmap == 3u); /* Hot 1, Cold 0, Cold 1 (Hot 0 has [0..0]) */
        vx_plan_destroy(&res);

        vx_lpred_t is_null = { .kind = VX_PRED_IS_NULL, .col_idx = 5u };
        vx_cm_set(&is_null.cols_used, 5u);
        fc.preds = &is_null;
        CHECK(vx_plan_optimize(&lfilt, &tmeta, 1u, &opts, &res) == VX_OK);
        CHECK(res.root->access.chunks_after_zmap == 2u); /* Hot 0 (1000 nulls) + Cold 0 (3 nulls) */
        vx_plan_destroy(&res);

        vx_lpred_t cmp_on_all_null = make_cmp_i64(5u, VX_CMP_NE, 5LL);
        fc.preds = &cmp_on_all_null;
        CHECK(vx_plan_optimize(&lfilt, &tmeta, 1u, &opts, &res) == VX_OK);
        CHECK(res.root->access.chunks_after_zmap == 3u); /* Hot 0 skipped (has_bounds==0) */
        vx_plan_destroy(&res);
    }

    /* Case D: Fully deleted hot chunk via delmap is skipped */
    {
        hdm[0] = vx_delmap_create(1000u);
        CHECK(hdm[0] != NULL);
        hdm[0]->live_count = 0u;
        hot[0].delmap      = hdm[0];

        vx_lpred_t pr = make_cmp_f64(3u, VX_CMP_EQ, 99.0);
        vx_lscan_cfg_t sc = { .table_id = 1u, .table_name = "events", .table_ncols = 6u };
        vx_lfilter_cfg_t fc = { .preds = &pr, .n_preds = 1u };
        vx_lplan_t lscan = { .kind = VX_LOP_SCAN, .node_cfg = &sc };
        vx_lplan_t lfilt = { .kind = VX_LOP_FILTER, .left = &lscan, .node_cfg = &fc };
        vx_plan_result_t res;
        CHECK(vx_plan_optimize(&lfilt, &tmeta, 1u, &opts, &res) == VX_OK);
        CHECK(res.root->access.path == VX_ACCESS_EMPTY); /* 0 surviving chunks -> EmptyScan */
        vx_plan_destroy(&res);
        vx_owner_release(&hdm[0]->hdr);
    }
}

/* ============================================================================
 * 2. Contradiction Detection, Constant Folding & NaN Predicate Rules
 * ============================================================================ */
static void test_contradictions_and_const_fold(void) {
    printf("[2/6] Testing contradictions, constant folding, and IEEE NaN predicates...\n");

    vx_type_t types[2] = { VX_TYPE_I64, VX_TYPE_F64 };
    vx_col_chunk_t cols[2];
    memset(cols, 0, sizeof(cols));
    cols[0].type = VX_TYPE_I64; cols[0].zone = (vx_zone_t){ .min_val.i64 = 0, .max_val.i64 = 100, .has_bounds = 1 };
    cols[1].type = VX_TYPE_F64; cols[1].zone = (vx_zone_t){ .min_val.f64 = 0.0, .max_val.f64 = 10.0, .has_bounds = 1 };
    vx_chunk_t ch;
    memset(&ch, 0, sizeof(ch));
    vx_owner_init(&ch.hdr, VX_OWN_CHUNK, dummy_owner_destroy);
    ch.nrows = 100u; ch.ncols = 2u; ch.cols = cols;
    vx_hot_chunk_entry_t hot = { .chunk = &ch };
    vx_table_state_t ts = { .table_id = 1u, .name = (char *)"t", .ncols = 2u, .pk_col_idx = UINT32_MAX, .col_types = types, .hot = &hot, .n_hot = 1u };
    vx_plan_table_meta_t tm = { .state = &ts };

    vx_lscan_cfg_t sc = { .table_id = 1u, .table_name = "t", .table_ncols = 2u };
    vx_lplan_t lscan = { .kind = VX_LOP_SCAN, .node_cfg = &sc };

    /* 2.1 Conflicting integer bounds: x > 10 && x <= 10 */
    {
        vx_lpred_t ps[2] = { make_cmp_i64(0u, VX_CMP_GT, 10LL), make_cmp_i64(0u, VX_CMP_LE, 10LL) };
        vx_lfilter_cfg_t fc = { .preds = ps, .n_preds = 2u };
        vx_lplan_t lf = { .kind = VX_LOP_FILTER, .left = &lscan, .node_cfg = &fc };
        vx_plan_result_t r;
        CHECK(vx_plan_optimize(&lf, &tm, 1u, NULL, &r) == VX_OK);
        CHECK(r.root->access.path == VX_ACCESS_EMPTY);
        CHECK(strcmp(r.root->op_name, "EmptyScan") == 0);
        vx_plan_destroy(&r);
    }

    /* 2.2 col == NULL && col == 5 */
    {
        vx_lpred_t ps[2] = { { .kind = VX_PRED_IS_NULL, .col_idx = 0u }, make_cmp_i64(0u, VX_CMP_EQ, 5LL) };
        vx_cm_set(&ps[0].cols_used, 0u);
        vx_lfilter_cfg_t fc = { .preds = ps, .n_preds = 2u };
        vx_lplan_t lf = { .kind = VX_LOP_FILTER, .left = &lscan, .node_cfg = &fc };
        vx_plan_result_t r;
        CHECK(vx_plan_optimize(&lf, &tm, 1u, NULL, &r) == VX_OK);
        CHECK(r.root->access.path == VX_ACCESS_EMPTY);
        vx_plan_destroy(&r);
    }

    /* 2.3 Ordered NaN literal (col < NaN) -> EmptyScan; col != NaN && col == 5.0 -> VALID TableScan */
    {
        vx_lpred_t lt_nan = make_cmp_f64(1u, VX_CMP_LT, (double)NAN);
        vx_lfilter_cfg_t fc = { .preds = &lt_nan, .n_preds = 1u };
        vx_lplan_t lf = { .kind = VX_LOP_FILTER, .left = &lscan, .node_cfg = &fc };
        vx_plan_result_t r;
        CHECK(vx_plan_optimize(&lf, &tm, 1u, NULL, &r) == VX_OK);
        CHECK(r.root->access.path == VX_ACCESS_EMPTY);
        vx_plan_destroy(&r);

        vx_lpred_t ok_nan[2] = { make_cmp_f64(1u, VX_CMP_NE, (double)NAN), make_cmp_f64(1u, VX_CMP_EQ, 5.0) };
        fc.preds = ok_nan; fc.n_preds = 2u;
        CHECK(vx_plan_optimize(&lf, &tm, 1u, NULL, &r) == VX_OK);
        CHECK(r.root->access.path == VX_ACCESS_TABLE_SCAN);
        vx_plan_destroy(&r);
    }

    /* 2.4 Constant boolean folding: true is dropped; false short-circuits */
    {
        vx_lpred_t t_true = { .kind = VX_PRED_CONST_BOOL, .const_val = true };
        vx_lfilter_cfg_t fc = { .preds = &t_true, .n_preds = 1u };
        vx_lplan_t lf = { .kind = VX_LOP_FILTER, .left = &lscan, .node_cfg = &fc };
        vx_plan_result_t r;
        CHECK(vx_plan_optimize(&lf, &tm, 1u, NULL, &r) == VX_OK);
        CHECK(r.opt_logical->kind == VX_LOP_SCAN);
        const vx_lscan_cfg_t *osc = (const vx_lscan_cfg_t *)r.opt_logical->node_cfg;
        CHECK(osc->n_pushed_preds == 0u);
        CHECK(r.root->access.path == VX_ACCESS_TABLE_SCAN);
        vx_plan_destroy(&r);
    }
}

/* ============================================================================
 * 3. Predicate Pushdown, Barriers, Projection Pushdown & Late Materialization
 * ============================================================================ */
static void test_pushdown_and_late_materialization(void) {
    printf("[3/6] Testing predicate pushdown, barriers, and eager_cols projection split...\n");

    vx_type_t lt[6] = { VX_TYPE_U64, VX_TYPE_I64, VX_TYPE_STR, VX_TYPE_I64, VX_TYPE_F64, VX_TYPE_BOOL };
    vx_type_t rt[4] = { VX_TYPE_U64, VX_TYPE_I64, VX_TYPE_STR, VX_TYPE_F64 };
    vx_col_chunk_t lcols[6], rcols[4];
    memset(lcols, 0, sizeof(lcols)); memset(rcols, 0, sizeof(rcols));
    for (uint32_t i = 0; i < 6u; ++i) { lcols[i].type = lt[i]; lcols[i].zone = (vx_zone_t){ .min_val.i64 = 0, .max_val.i64 = 1000, .has_bounds = 1 }; }
    for (uint32_t i = 0; i < 4u; ++i) { rcols[i].type = rt[i]; rcols[i].zone = (vx_zone_t){ .min_val.i64 = 0, .max_val.i64 = 1000, .has_bounds = 1 }; }

    vx_chunk_t lc, rc;
    memset(&lc, 0, sizeof(lc)); memset(&rc, 0, sizeof(rc));
    vx_owner_init(&lc.hdr, VX_OWN_CHUNK, dummy_owner_destroy);
    vx_owner_init(&rc.hdr, VX_OWN_CHUNK, dummy_owner_destroy);
    lc.nrows = 500u; lc.ncols = 6u; lc.cols = lcols;
    rc.nrows = 400u; rc.ncols = 4u; rc.cols = rcols;
    vx_hot_chunk_entry_t lhot = { .chunk = &lc }, rhot = { .chunk = &rc };
    vx_table_state_t lts = { .table_id = 1u, .name = (char *)"L", .ncols = 6u, .pk_col_idx = UINT32_MAX, .col_types = lt, .hot = &lhot, .n_hot = 1u };
    vx_table_state_t rts = { .table_id = 2u, .name = (char *)"R", .ncols = 4u, .pk_col_idx = UINT32_MAX, .col_types = rt, .hot = &rhot, .n_hot = 1u };
    vx_plan_table_meta_t metas[2] = { { .state = &lts }, { .state = &rts } };

    /* 3.1 Filter(out0 > 10 && out1_computed == 7) -> Project([L.col3, expr(L.col4)]) -> Sort -> Filter...
     * Ensure pass-through remaps col 0 -> col 3 and computed stays above Project. */
    {
        vx_lscan_cfg_t sc = { .table_id = 1u, .table_name = "L", .table_ncols = 6u };
        vx_lplan_t lscan = { .kind = VX_LOP_SCAN, .node_cfg = &sc };

        uint32_t in_map[2] = { 3u, UINT32_MAX };
        vx_lproject_cfg_t pc = { .n_out_cols = 2u, .in_col_map = in_map };
        vx_cm_set(&pc.expr_cols, 4u);
        vx_lplan_t lproj = { .kind = VX_LOP_PROJECT, .left = &lscan, .node_cfg = &pc };

        vx_lpred_t fp[2];
        fp[0] = make_cmp_i64(0u, VX_CMP_GT, 10LL);       /* maps to L.col3 */
        fp[1] = make_cmp_i64(1u, VX_CMP_EQ, 7LL);        /* computed -> cannot push */
        vx_lfilter_cfg_t fc = { .preds = fp, .n_preds = 2u };
        vx_lplan_t lfilt = { .kind = VX_LOP_FILTER, .left = &lproj, .node_cfg = &fc };

        vx_plan_result_t r;
        CHECK(vx_plan_optimize(&lfilt, metas, 2u, NULL, &r) == VX_OK);
        CHECK(r.opt_logical->kind == VX_LOP_FILTER); /* residual computed pred stayed */
        const vx_lfilter_cfg_t *rfc = (const vx_lfilter_cfg_t *)r.opt_logical->node_cfg;
        CHECK(rfc->n_preds == 1u && rfc->preds[0].col_idx == 1u);

        vx_lplan_t *pnode = r.opt_logical->left;
        CHECK(pnode->kind == VX_LOP_PROJECT);
        vx_lplan_t *snode = pnode->left;
        CHECK(snode->kind == VX_LOP_SCAN);
        const vx_lscan_cfg_t *osc = (const vx_lscan_cfg_t *)snode->node_cfg;
        CHECK(osc->n_pushed_preds == 1u && osc->pushed_preds[0].col_idx == 3u);
        CHECK(vx_cm_test(&osc->eager_cols, 3u) && vx_cm_count(&osc->eager_cols) == 1u);
        CHECK(vx_cm_test(&snode->required_cols, 3u) && vx_cm_test(&snode->required_cols, 4u));
        CHECK(!vx_cm_test(&snode->required_cols, 0u));
        vx_plan_destroy(&r);
    }

    /* 3.2 INNER JOIN pushes right pred cleanly (shifted by left_ncols); LEFT JOIN blocks right pred */
    for (int jt_i = 0; jt_i < 2; ++jt_i) {
        vx_join_type_t jt = (jt_i == 0) ? VX_JOIN_INNER : VX_JOIN_LEFT;
        vx_lscan_cfg_t lsc = { .table_id = 1u, .table_name = "L", .table_ncols = 6u };
        vx_lscan_cfg_t rsc = { .table_id = 2u, .table_name = "R", .table_ncols = 4u };
        vx_lplan_t ls = { .kind = VX_LOP_SCAN, .node_cfg = &lsc };
        vx_lplan_t rs = { .kind = VX_LOP_SCAN, .node_cfg = &rsc };

        uint32_t lk[1] = { 0u }, rk[1] = { 0u };
        vx_ljoin_cfg_t jc = { .join_type = jt, .left_ncols = 6u, .right_ncols = 4u,
                              .n_keys = 1u, .left_keys = lk, .right_keys = rk };
        vx_lplan_t lj = { .kind = VX_LOP_JOIN, .left = &ls, .right = &rs, .node_cfg = &jc };

        vx_lpred_t jp[3];
        jp[0] = make_cmp_i64(1u, VX_CMP_EQ, 5LL);           /* Left col 1 */
        jp[1] = make_cmp_i64(6u + 1u, VX_CMP_GT, 9LL);      /* Right col 1 (joined col 7) */
        memset(&jp[2], 0, sizeof(jp[2]));
        jp[2].kind = VX_PRED_GENERAL;                       /* Cross-side */
        vx_cm_set(&jp[2].cols_used, 1u);
        vx_cm_set(&jp[2].cols_used, 6u + 2u);
        vx_lfilter_cfg_t fc = { .preds = jp, .n_preds = 3u };
        vx_lplan_t lf = { .kind = VX_LOP_FILTER, .left = &lj, .node_cfg = &fc };

        vx_plan_result_t r;
        CHECK(vx_plan_optimize(&lf, metas, 2u, NULL, &r) == VX_OK);
        CHECK(r.opt_logical->kind == VX_LOP_FILTER);
        const vx_lfilter_cfg_t *rfc = (const vx_lfilter_cfg_t *)r.opt_logical->node_cfg;
        if (jt == VX_JOIN_INNER) {
            CHECK(rfc->n_preds == 1u && rfc->preds[0].kind == VX_PRED_GENERAL);
            vx_lplan_t *jn = r.opt_logical->left;
            const vx_lscan_cfg_t *oscl = (const vx_lscan_cfg_t *)jn->left->node_cfg;
            const vx_lscan_cfg_t *oscr = (const vx_lscan_cfg_t *)jn->right->node_cfg;
            CHECK(oscl->n_pushed_preds == 1u && oscl->pushed_preds[0].col_idx == 1u);
            CHECK(oscr->n_pushed_preds == 1u && oscr->pushed_preds[0].col_idx == 1u);
        } else {
            CHECK(rfc->n_preds == 2u); /* right pred + cross-side stayed above LEFT JOIN */
            vx_lplan_t *jn = r.opt_logical->left;
            const vx_lscan_cfg_t *oscl = (const vx_lscan_cfg_t *)jn->left->node_cfg;
            const vx_lscan_cfg_t *oscr = (const vx_lscan_cfg_t *)jn->right->node_cfg;
            CHECK(oscl->n_pushed_preds == 1u);
            CHECK(oscr->n_pushed_preds == 0u);
        }
        vx_plan_destroy(&r);
    }

    /* 3.3 AGG is a pushdown barrier (HAVING stays above) */
    {
        vx_lscan_cfg_t sc = { .table_id = 1u, .table_name = "L", .table_ncols = 6u };
        vx_lplan_t lscan = { .kind = VX_LOP_SCAN, .node_cfg = &sc };
        uint32_t kcols[1] = { 2u };
        vx_agg_spec_t aspec = { .kind = VX_AGG_SUM, .in_type = VX_TYPE_I64, .out_type = VX_TYPE_I64, .table_col_idx = 3u };
        vx_lagg_cfg_t acfg = { .n_keys = 1u, .key_cols = kcols, .n_aggs = 1u, .aggs = &aspec };
        vx_lplan_t lagg = { .kind = VX_LOP_AGG, .left = &lscan, .node_cfg = &acfg };

        vx_lpred_t having = make_cmp_i64(1u, VX_CMP_GT, 50LL);
        vx_lfilter_cfg_t fc = { .preds = &having, .n_preds = 1u };
        vx_lplan_t lf = { .kind = VX_LOP_FILTER, .left = &lagg, .node_cfg = &fc };
        vx_plan_result_t r;
        CHECK(vx_plan_optimize(&lf, metas, 2u, NULL, &r) == VX_OK);
        CHECK(r.opt_logical->kind == VX_LOP_FILTER);
        const vx_lscan_cfg_t *osc = (const vx_lscan_cfg_t *)r.opt_logical->left->left->node_cfg;
        CHECK(osc->n_pushed_preds == 0u);
        vx_plan_destroy(&r);
    }
}

/* ============================================================================
 * 4. Cost-Based Access Path Selection (PK, Hash, ART, Composite, Oracle Toggle)
 * ============================================================================ */
static void test_cost_model_access_paths(void) {
    printf("[4/6] Testing PKLookup, HashIdxScan, ARTScan, composite keys & disable_indexes...\n");

    const uint32_t NCHUNKS = 100u; /* 100 * 4096 = 409,600 live rows */
    vx_type_t types[6] = {
        VX_TYPE_U64, VX_TYPE_I64, VX_TYPE_I64, VX_TYPE_I64, VX_TYPE_I64, VX_TYPE_I64
    };
    vx_chunk_t           *chunks = calloc(NCHUNKS, sizeof(vx_chunk_t));
    vx_col_chunk_t       *ccols  = calloc(NCHUNKS * 6u, sizeof(vx_col_chunk_t));
    vx_hot_chunk_entry_t *hot    = calloc(NCHUNKS, sizeof(vx_hot_chunk_entry_t));
    CHECK(chunks && ccols && hot);

    for (uint32_t c = 0; c < NCHUNKS; ++c) {
        vx_owner_init(&chunks[c].hdr, VX_OWN_CHUNK, dummy_owner_destroy);
        chunks[c].nrows = VX_BATCH_CAP;
        chunks[c].ncols = 6u;
        chunks[c].cols  = &ccols[c * 6u];
        for (uint32_t j = 0; j < 6u; ++j) {
            chunks[c].cols[j].type = types[j];
            chunks[c].cols[j].zone = (vx_zone_t){
                .min_val.i64 = 0LL, .max_val.i64 = 1000000LL, .has_bounds = 1u
            };
        }
        hot[c].chunk = &chunks[c];
    }

    uint32_t c_uh[1]   = { 1u };
    uint32_t c_comp[2] = { 2u, 3u };
    uint32_t c_art[1]  = { 4u };
    vx_man_index_def_t idxs[3] = {
        { .index_id = 1u, .name = (char *)"idx_u",    .col_ids = c_uh,   .ncols = 1u, .flags = VX_IDX_FLAG_UNIQUE | VX_IDX_FLAG_HASH },
        { .index_id = 2u, .name = (char *)"idx_comp", .col_ids = c_comp, .ncols = 2u, .flags = VX_IDX_FLAG_HASH },
        { .index_id = 3u, .name = (char *)"idx_art",  .col_ids = c_art,  .ncols = 1u, .flags = VX_IDX_FLAG_ART }
    };

    vx_table_state_t ts = {
        .table_id = 1u, .name = (char *)"orders", .ncols = 6u, .pk_col_idx = 0u,
        .col_types = types, .hot = hot, .n_hot = NCHUNKS
    };
    vx_plan_table_meta_t tm = { .state = &ts, .indexes = idxs, .n_indexes = 3u };

    vx_lscan_cfg_t sc = { .table_id = 1u, .table_name = "orders", .table_ncols = 6u };
    vx_lplan_t lscan = { .kind = VX_LOP_SCAN, .node_cfg = &sc };

    /* 4.1 Unique Hash equality (col1 == 55) */
    {
        vx_lpred_t pr = make_cmp_i64(1u, VX_CMP_EQ, 55LL);
        vx_lfilter_cfg_t fc = { .preds = &pr, .n_preds = 1u };
        vx_lplan_t lf = { .kind = VX_LOP_FILTER, .left = &lscan, .node_cfg = &fc };
        vx_plan_result_t r;
        CHECK(vx_plan_optimize(&lf, &tm, 1u, NULL, &r) == VX_OK);
        CHECK(r.root->access.path == VX_ACCESS_SEC_HASH);
        CHECK(r.root->access.index_id == 1u);
        CHECK(r.root->est_rows == 1u);
        vx_plan_destroy(&r);
    }

    /* 4.2 Partial composite Hash prefix (col2 == 5 only) MUST fall back to TableScan; full (col2==5 && col3==7) uses Hash */
    {
        vx_lpred_t pr1 = make_cmp_i64(2u, VX_CMP_EQ, 5LL);
        vx_lfilter_cfg_t fc1 = { .preds = &pr1, .n_preds = 1u };
        vx_lplan_t lf1 = { .kind = VX_LOP_FILTER, .left = &lscan, .node_cfg = &fc1 };
        vx_plan_result_t r;
        CHECK(vx_plan_optimize(&lf1, &tm, 1u, NULL, &r) == VX_OK);
        CHECK(r.root->access.path == VX_ACCESS_TABLE_SCAN);
        vx_plan_destroy(&r);

        vx_lpred_t pr2[2] = { make_cmp_i64(2u, VX_CMP_EQ, 5LL), make_cmp_i64(3u, VX_CMP_EQ, 7LL) };
        vx_lfilter_cfg_t fc2 = { .preds = pr2, .n_preds = 2u };
        vx_lplan_t lf2 = { .kind = VX_LOP_FILTER, .left = &lscan, .node_cfg = &fc2 };
        CHECK(vx_plan_optimize(&lf2, &tm, 1u, NULL, &r) == VX_OK);
        CHECK(r.root->access.path == VX_ACCESS_SEC_HASH);
        CHECK(r.root->access.index_id == 2u);
        vx_plan_destroy(&r);
    }

    /* 4.3 ART Closed Range (col4 >= 100 && col4 <= 200) -> ARTScan when total cost < seq scan
     * Set total_cols=6, eager includes all 6 via project/general or check cost:
     * With nchunks=100, col_factor with eager=1/6 is 0.375 -> seq_cost=37.5 vs art=94.6.
     * With 6 eager cols (e.g. a cross-col filter referencing all 6 cols), seq_cost=100.0 > art=94.66! */
    {
        vx_lpred_t rp[3] = {
            make_cmp_i64(4u, VX_CMP_GE, 100LL),
            make_cmp_i64(4u, VX_CMP_LE, 200LL),
            { .kind = VX_PRED_GENERAL }
        };
        for (uint32_t c = 0; c < 6u; ++c) vx_cm_set(&rp[2].cols_used, c);
        vx_lfilter_cfg_t fc = { .preds = rp, .n_preds = 3u };
        vx_lplan_t lf = { .kind = VX_LOP_FILTER, .left = &lscan, .node_cfg = &fc };
        vx_plan_result_t r;
        CHECK(vx_plan_optimize(&lf, &tm, 1u, NULL, &r) == VX_OK);
        CHECK(r.root->access.path == VX_ACCESS_SEC_ART_RANGE);
        CHECK(strcmp(r.root->op_name, "ARTScan") == 0);
        vx_plan_destroy(&r);
    }

    /* 4.4 disable_indexes = true forces PKLookup onto TableScan for differential oracle parity */
    {
        vx_lpred_t pk = make_cmp_u64(0u, VX_CMP_EQ, 42ULL);
        vx_lfilter_cfg_t fc = { .preds = &pk, .n_preds = 1u };
        vx_lplan_t lf = { .kind = VX_LOP_FILTER, .left = &lscan, .node_cfg = &fc };
        vx_plan_opts_t dopt = { .disable_indexes = true };
        vx_plan_result_t r;
        CHECK(vx_plan_optimize(&lf, &tm, 1u, &dopt, &r) == VX_OK);
        CHECK(r.root->access.path == VX_ACCESS_TABLE_SCAN);
        vx_plan_destroy(&r);
    }

    free(chunks);
    free(ccols);
    free(hot);
}

/* ============================================================================
 * 5. Top-K Fusion Thresholds, Join Build Swapping, Grace Spill & Explain
 * ============================================================================ */
static void test_topk_joins_and_explain(void) {
    printf("[5/6] Testing Top-K fusion/fallback, Join build swap, GraceHashJoin & explain...\n");

    vx_type_t lt[4] = { VX_TYPE_U64, VX_TYPE_I64, VX_TYPE_STR, VX_TYPE_F64 };
    vx_type_t rt[4] = { VX_TYPE_U64, VX_TYPE_I64, VX_TYPE_STR, VX_TYPE_F64 };

    /* Small Left (1 chunk, 20 rows), Large Right (100 chunks, 409600 rows) */
    vx_col_chunk_t lcols[4];
    memset(lcols, 0, sizeof(lcols));
    for (uint32_t j = 0; j < 4u; ++j) {
        lcols[j].type = lt[j];
        lcols[j].zone = (vx_zone_t){ .min_val.i64 = 0, .max_val.i64 = 100, .has_bounds = 1u };
    }
    vx_chunk_t lch;
    memset(&lch, 0, sizeof(lch));
    vx_owner_init(&lch.hdr, VX_OWN_CHUNK, dummy_owner_destroy);
    lch.nrows = 20u; lch.ncols = 4u; lch.cols = lcols;
    vx_hot_chunk_entry_t lhot = { .chunk = &lch };

    vx_chunk_t           *rchunks = calloc(100u, sizeof(vx_chunk_t));
    vx_col_chunk_t       *rcols   = calloc(100u * 4u, sizeof(vx_col_chunk_t));
    vx_hot_chunk_entry_t *rhot    = calloc(100u, sizeof(vx_hot_chunk_entry_t));
    CHECK(rchunks && rcols && rhot);
    for (uint32_t c = 0; c < 100u; ++c) {
        vx_owner_init(&rchunks[c].hdr, VX_OWN_CHUNK, dummy_owner_destroy);
        rchunks[c].nrows = VX_BATCH_CAP; rchunks[c].ncols = 4u; rchunks[c].cols = &rcols[c * 4u];
        for (uint32_t j = 0; j < 4u; ++j) {
            rchunks[c].cols[j].type = rt[j];
            rchunks[c].cols[j].zone = (vx_zone_t){ .min_val.i64 = 0, .max_val.i64 = 1000000, .has_bounds = 1u };
        }
        rhot[c].chunk = &rchunks[c];
    }

    vx_table_state_t lts = { .table_id = 1u, .name = (char *)"small_dim", .ncols = 4u, .pk_col_idx = UINT32_MAX, .col_types = lt, .hot = &lhot, .n_hot = 1u };
    vx_table_state_t rts = { .table_id = 2u, .name = (char *)"big_fact",  .ncols = 4u, .pk_col_idx = UINT32_MAX, .col_types = rt, .hot = rhot, .n_hot = 100u };
    vx_plan_table_meta_t metas[2] = { { .state = &lts }, { .state = &rts } };

    vx_lscan_cfg_t lsc = { .table_id = 1u, .table_name = "small_dim", .table_ncols = 4u };
    vx_lscan_cfg_t rsc = { .table_id = 2u, .table_name = "big_fact",  .table_ncols = 4u };
    vx_lplan_t lscan = { .kind = VX_LOP_SCAN, .node_cfg = &lsc };
    vx_lplan_t rscan = { .kind = VX_LOP_SCAN, .node_cfg = &rsc };

    uint32_t lk[1] = { 0u }, rk[1] = { 0u };
    vx_ljoin_cfg_t jcfg = { .join_type = VX_JOIN_INNER, .left_ncols = 4u, .right_ncols = 4u,
                            .n_keys = 1u, .left_keys = lk, .right_keys = rk };
    vx_lplan_t ljoin = { .kind = VX_LOP_JOIN, .left = &lscan, .right = &rscan, .node_cfg = &jcfg };

    uint32_t sk[1] = { 3u }; bool desc[1] = { true };
    vx_lsort_cfg_t scfg = { .n_keys = 1u, .key_cols = sk, .desc = desc, .primary_key_name = "fval DESC" };
    vx_lplan_t lsort = { .kind = VX_LOP_SORT, .left = &ljoin, .node_cfg = &scfg };

    vx_lslice_cfg_t slcfg = { .offset = 5u, .limit = 50u, .has_limit = true };
    vx_lplan_t lslice = { .kind = VX_LOP_SLICE, .left = &lsort, .node_cfg = &slcfg };

    /* 5.1 Default 64 MiB work_mem: INNER swaps smaller left build side, HashJoin doesn't spill, TopK fuses */
    {
        vx_plan_result_t r;
        CHECK(vx_plan_optimize(&lslice, metas, 2u, NULL, &r) == VX_OK);
        CHECK(!r.uses_grace_join);
        CHECK(strcmp(r.root->op_name, "TopK") == 0);
        CHECK(strcmp(r.root->left->op_name, "HashJoin") == 0);
        CHECK(strstr(r.root->left->detail, "build=left") != NULL);

        /* Verify caller's jcfg was NOT mutated (still swapped_build == false) */
        CHECK(jcfg.swapped_build == false);
        CHECK(lslice.kind == VX_LOP_SLICE);

        char buf[1024];
        CHECK(vx_plan_format_explain(r.root, buf, sizeof(buf)) == VX_OK);
        CHECK(strstr(buf, "├─ TableScan (small_dim") != NULL);
        CHECK(strstr(buf, "└─ TableScan (big_fact") != NULL);

        /* Small buffer reports truncation via VX_ERR_OOM cleanly */
        char tiny[16];
        CHECK(vx_plan_format_explain(r.root, tiny, sizeof(tiny)) == VX_ERR_OOM);
        CHECK(vx_plan_format_explain(NULL, tiny, sizeof(tiny)) == VX_ERR_INVALID);
        vx_plan_destroy(&r);
    }

    /* 5.2 Small 256-byte work_mem & limit=20 -> forces GraceHashJoin AND prevents TopK fusion (20*32 > 128) */
    {
        vx_plan_opts_t tiny_mem = { .work_mem_bytes = 256u };
        vx_plan_result_t r;
        CHECK(vx_plan_optimize(&lslice, metas, 2u, &tiny_mem, &r) == VX_OK);
        CHECK(r.uses_grace_join);
        CHECK(strcmp(r.root->op_name, "Slice") == 0);
        CHECK(r.root->preserve_order == true);
        CHECK(strstr(r.root->detail, ", serial") != NULL);
        CHECK(((const vx_lslice_cfg_t *)r.opt_logical->node_cfg)->preserve_order == true);
        CHECK(strcmp(r.root->left->op_name, "ExternalSort") == 0);
        CHECK(strcmp(r.root->left->left->op_name, "GraceHashJoin") == 0);
        CHECK(strstr(r.root->left->left->detail, "spill=64p") != NULL);
        vx_plan_destroy(&r);
    }

    /* 5.3 Order propagation through Project/Filter, unlimited Slice, vs unordered TableScan */
    {
        vx_lplan_t usort = { .kind = VX_LOP_SORT, .left = &rscan, .node_cfg = &scfg };
        vx_lpred_t uf = make_cmp_f64(3u, VX_CMP_GT, 0.0);
        vx_lfilter_cfg_t ufc = { .preds = &uf, .n_preds = 1u };
        vx_lplan_t ufilt = { .kind = VX_LOP_FILTER, .left = &usort, .node_cfg = &ufc };
        uint32_t pmap[2] = { 0u, 3u };
        vx_lproject_cfg_t upc = { .n_out_cols = 2u, .in_col_map = pmap };
        vx_lplan_t uproj = { .kind = VX_LOP_PROJECT, .left = &ufilt, .node_cfg = &upc };
        vx_lslice_cfg_t uslc = { .offset = 10u, .limit = 0u, .has_limit = false };
        vx_lplan_t uslice = { .kind = VX_LOP_SLICE, .left = &uproj, .node_cfg = &uslc };

        vx_plan_result_t r;
        CHECK(vx_plan_optimize(&uslice, metas, 2u, NULL, &r) == VX_OK);
        CHECK(strcmp(r.root->op_name, "Slice") == 0);
        CHECK(r.root->preserve_order == true);
        CHECK(strcmp(r.root->detail, "offset=10, serial") == 0);
        CHECK(((const vx_lslice_cfg_t *)r.opt_logical->node_cfg)->preserve_order == true);
        vx_plan_destroy(&r);

        /* Unordered Slice directly above TableScan must NOT force serial mode */
        vx_lslice_cfg_t raw_sl = { .offset = 5u, .limit = 20u, .has_limit = true };
        vx_lplan_t raw_root = { .kind = VX_LOP_SLICE, .left = &rscan, .node_cfg = &raw_sl };
        CHECK(vx_plan_optimize(&raw_root, metas, 2u, NULL, &r) == VX_OK);
        CHECK(strcmp(r.root->op_name, "Slice") == 0);
        CHECK(r.root->preserve_order == false);
        CHECK(strcmp(r.root->detail, "offset=5, limit=20") == 0);
        CHECK(((const vx_lslice_cfg_t *)r.opt_logical->node_cfg)->preserve_order == false);
        vx_plan_destroy(&r);
    }

    free(rchunks);
    free(rcols);
    free(rhot);
}

/* ============================================================================
 * 6. Exhaustive k = 1..N OOM Injection Sweep
 * ============================================================================ */
#if defined(VEX_ENABLE_OOM_INJECT) && VEX_ENABLE_OOM_INJECT
static void test_plan_oom_sweep(void) {
    printf("[6/6] Running exhaustive k=1..N OOM sweep on vx_plan_optimize...\n");

    vx_type_t types[4] = { VX_TYPE_U64, VX_TYPE_I64, VX_TYPE_STR, VX_TYPE_F64 };
    vx_col_chunk_t cols[4];
    memset(cols, 0, sizeof(cols));
    for (uint32_t j = 0; j < 4u; ++j) {
        cols[j].type = types[j];
        cols[j].zone = (vx_zone_t){ .min_val.i64 = 0, .max_val.i64 = 1000, .has_bounds = 1u };
    }
    vx_chunk_t ch = { .nrows = 1000u, .ncols = 4u, .cols = cols };
    vx_owner_init(&ch.hdr, VX_OWN_CHUNK, dummy_owner_destroy);
    vx_hot_chunk_entry_t hot = { .chunk = &ch };
    vx_table_state_t ts = { .table_id = 1u, .name = (char *)"oom_t", .ncols = 4u, .pk_col_idx = 0u, .col_types = types, .hot = &hot, .n_hot = 1u };
    vx_plan_table_meta_t tm = { .state = &ts };

    vx_lscan_cfg_t lsc = { .table_id = 1u, .table_name = "oom_t", .table_ncols = 4u };
    vx_lscan_cfg_t rsc = { .table_id = 1u, .table_name = "oom_t", .table_ncols = 4u };
    vx_lplan_t ls = { .kind = VX_LOP_SCAN, .node_cfg = &lsc };
    vx_lplan_t rs = { .kind = VX_LOP_SCAN, .node_cfg = &rsc };

    uint32_t lk[1] = { 0u }, rk[1] = { 0u };
    vx_ljoin_cfg_t jc = { .join_type = VX_JOIN_INNER, .left_ncols = 4u, .right_ncols = 4u, .n_keys = 1u, .left_keys = lk, .right_keys = rk };
    vx_lplan_t lj = { .kind = VX_LOP_JOIN, .left = &ls, .right = &rs, .node_cfg = &jc };

    uint32_t in_map[2] = { 0u, 5u };
    vx_lproject_cfg_t pc = { .n_out_cols = 2u, .in_col_map = in_map };
    vx_lplan_t lp = { .kind = VX_LOP_PROJECT, .left = &lj, .node_cfg = &pc };

    vx_lpred_t pr = make_cmp_i64(1u, VX_CMP_GT, 5LL);
    vx_lfilter_cfg_t fc = { .preds = &pr, .n_preds = 1u };
    vx_lplan_t lf = { .kind = VX_LOP_FILTER, .left = &lp, .node_cfg = &fc };

    uint32_t sk[1] = { 0u }; bool sd[1] = { true };
    vx_lsort_cfg_t so = { .n_keys = 1u, .key_cols = sk, .desc = sd, .primary_key_name = "id DESC" };
    vx_lplan_t lsort = { .kind = VX_LOP_SORT, .left = &lf, .node_cfg = &so };

    vx_lslice_cfg_t sl = { .offset = 0u, .limit = 10u, .has_limit = true };
    vx_lplan_t root = { .kind = VX_LOP_SLICE, .left = &lsort, .node_cfg = &sl };

    vx_oom_arm(0);
    vx_plan_result_t base_r;
    CHECK(vx_plan_optimize(&root, &tm, 1u, NULL, &base_r) == VX_OK);
    uint64_t total = g_vx_oom_tls.count;
    vx_oom_disarm();
    vx_plan_destroy(&base_r);

    for (uint64_t k = 1ULL; k <= total + 1ULL; ++k) {
        vx_plan_result_t r;
        vx_oom_arm(k);
        vx_status_t st = vx_plan_optimize(&root, &tm, 1u, NULL, &r);
        uint64_t tr = g_vx_oom_tls.triggered;
        vx_oom_disarm();
        if (tr == 0ULL) {
            CHECK(st == VX_OK);
            vx_plan_destroy(&r);
            break;
        }
        CHECK(st == VX_ERR_OOM);
    }
    CHECK(lsc.n_pushed_preds == 0u && lsc.pushed_preds == NULL);
    CHECK(root.kind == VX_LOP_SLICE && lsort.left == &lf);
    printf("[PASS] OOM sweep vx_plan_optimize          (%llu allocation sites verified)\n",
           (unsigned long long)total);

    /* Multi-slab OOM sweep (> 16 KiB initial slab) to cover mid-compile slab growth OOM */
    {
        enum { N_WIDE = 400 };
        vx_lpred_t *wide_preds = calloc(N_WIDE, sizeof(vx_lpred_t));
        CHECK(wide_preds != NULL);
        for (uint32_t i = 0; i < N_WIDE; ++i) {
            wide_preds[i] = make_cmp_i64(1u, VX_CMP_GE, (int64_t)i);
        }
        vx_lfilter_cfg_t wfc = { .preds = wide_preds, .n_preds = N_WIDE };
        vx_lscan_cfg_t wsc = { .table_id = 1u, .table_name = "oom_t", .table_ncols = 4u };
        vx_lplan_t wscan = { .kind = VX_LOP_SCAN, .node_cfg = &wsc };
        vx_lplan_t wroot = { .kind = VX_LOP_FILTER, .left = &wscan, .node_cfg = &wfc };

        vx_oom_arm(0);
        vx_plan_result_t wb;
        CHECK(vx_plan_optimize(&wroot, &tm, 1u, NULL, &wb) == VX_OK);
        uint64_t wtot = g_vx_oom_tls.count;
        vx_oom_disarm();
        vx_plan_destroy(&wb);
        CHECK(wtot >= 3ULL);

        for (uint64_t k = 1ULL; k <= wtot + 1ULL; ++k) {
            vx_plan_result_t wr;
            vx_oom_arm(k);
            vx_status_t wst = vx_plan_optimize(&wroot, &tm, 1u, NULL, &wr);
            uint64_t wtr = g_vx_oom_tls.triggered;
            vx_oom_disarm();
            if (wtr == 0ULL) {
                CHECK(wst == VX_OK);
                vx_plan_destroy(&wr);
                break;
            }
            CHECK(wst == VX_ERR_OOM);
        }
        CHECK(wsc.n_pushed_preds == 0u && wsc.pushed_preds == NULL);
        free(wide_preds);
        printf("[PASS] OOM sweep vx_plan_optimize_wide     (%llu allocation sites verified)\n",
               (unsigned long long)wtot);
    }
}
#else
static void test_plan_oom_sweep(void) {
    printf("[6/6] (Skipped OOM sweep; compiled without VEX_ENABLE_OOM_INJECT=1)\n");
}
#endif

int main(void) {
    printf("=== Vex v2.0 Query Optimizer & Physical Planner Test Suite (docs/v2/32) ===\n");
    test_zmap_pruning_soundness();
    test_contradictions_and_const_fold();
    test_pushdown_and_late_materialization();
    test_cost_model_access_paths();
    test_topk_joins_and_explain();
    test_plan_oom_sweep();
    printf("=== ALL docs/v2/32 PLANNER TESTS PASSED SUCCESSFULLY ===\n");
    return 0;
}

