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

#include "src/vx_alloc.h"
#include "src/vx_arena.h"
#include "src/vx_batch.h"
#include "src/vx_hash_agg.h"
#include "src/vx_op.h"
#include "src/vx_result.h"
#include "src/vx_simd.h"
#include "src/vx_str.h"
#include "src/vx_types.h"

#define ASSERT_EQ(a, b) do { \
    if ((a) != (b)) { \
        fprintf(stderr, "ASSERT_EQ failed at %s:%d: %lld != %lld\n", \
                __FILE__, __LINE__, (long long)(a), (long long)(b)); \
        exit(1); \
    } \
} while (0)

/* ============================================================================
 * 4-Worker Pool Hook (overrides weak stub in vx_pipeline.c for real TSan concurrency)
 * ============================================================================ */
typedef void (*vx_pool_fn)(void *arg, uint32_t worker_id, uint32_t nworkers);

typedef struct test_pool_task {
    vx_pool_fn fn;
    void      *arg;
    uint32_t   wid;
    uint32_t   nworkers;
} test_pool_task_t;

static void *test_pool_trampoline(void *p) {
    test_pool_task_t *t = (test_pool_task_t *)p;
    t->fn(t->arg, t->wid, t->nworkers);
    return NULL;
}

bool vx_pool_try_run(vx_pool_t *pool, vx_pool_fn fn, void *arg) {
    if (!pool || !fn) return false;
    const uint32_t nw = 4u;
    pthread_t        th[3];
    test_pool_task_t tasks[4];
    for (uint32_t w = 0u; w < nw; ++w) {
        tasks[w] = (test_pool_task_t){ .fn = fn, .arg = arg, .wid = w, .nworkers = nw };
    }
    for (uint32_t w = 1u; w < nw; ++w) {
        if (pthread_create(&th[w - 1u], NULL, test_pool_trampoline, &tasks[w]) != 0) {
            for (uint32_t j = 1u; j < w; ++j) pthread_join(th[j - 1u], NULL);
            return false;
        }
    }
    fn(arg, 0u, nw);
    for (uint32_t w = 1u; w < nw; ++w) pthread_join(th[w - 1u], NULL);
    return true;
}

/* ============================================================================
 * 1. Scalar Builtin Tests
 * ============================================================================ */
static void test_builtin_len(vx_arena_t *arena) {
    printf("Testing builtin len()...\n");
    vx_strpool_t pool;
    vx_strpool_init(&pool, 4);

    vx_strview_t sv[5];
    memset(&sv[0], 0, sizeof(sv[0]));
    sv[1] = vx_strview_inline((const uint8_t *)"hello", 5);
    sv[2] = vx_strview_inline((const uint8_t *)"h\xc3\xa9llo", 6);
    sv[3] = vx_strview_inline((const uint8_t *)"\xf0\x9f\x9a\x80", 4);
    const char *long_s = "long_string_with_many_chars_over_12_bytes";
    vx_strpool_append(&pool, (const uint8_t *)long_s, (int32_t)strlen(long_s), &sv[4]);

    uint64_t val = 0x1F;
    vx_vec_t in_vec = {
        .type = VX_TYPE_STR, .kind = VX_VEC_FLAT, .has_nulls = 0,
        .phys_len = 5, .data = sv, .validity = &val, .strpool = &pool
    };
    vx_sel_t sel = { .count = 5, .is_identity = true };
    vx_vec_t out_vec;
    vx_status_t st = vx_builtin_eval(VX_FN_LEN, &in_vec, 1, &sel, arena, &out_vec);
    ASSERT_EQ(st, VX_OK);
    ASSERT_EQ(out_vec.type, VX_TYPE_I64);

    const int64_t *lens = (const int64_t *)out_vec.data;
    ASSERT_EQ(lens[0], 0);
    ASSERT_EQ(lens[1], 5);
    ASSERT_EQ(lens[2], 5);
    ASSERT_EQ(lens[3], 1);
    ASSERT_EQ(lens[4], (int64_t)strlen(long_s));

    vx_owner_release(out_vec.owner);
    vx_strpool_destroy(&pool);
    printf("  [PASS] test_builtin_len\n");
}

static void test_builtin_lower_upper(vx_arena_t *arena) {
    printf("Testing builtin lower() and upper()...\n");
    vx_strpool_t pool;
    vx_strpool_init(&pool, 4);

    vx_strview_t sv[3];
    sv[0] = vx_strview_inline((const uint8_t *)"HeLLo World", 11);
    const char *s1 = "ThIs Is A MuCh LoNgEr StRiNg WiTh 12345 Numbers!";
    vx_strpool_append(&pool, (const uint8_t *)s1, (int32_t)strlen(s1), &sv[1]);
    sv[2] = vx_strview_inline((const uint8_t *)"CaF\xc3\xa9", 5);

    vx_vec_t in_vec = {
        .type = VX_TYPE_STR, .kind = VX_VEC_FLAT, .has_nulls = 0,
        .phys_len = 3, .data = sv, .validity = NULL, .strpool = &pool
    };
    vx_sel_t sel = { .count = 3, .is_identity = true };
    vx_vec_t out_lower, out_upper;

    vx_status_t st = vx_builtin_eval(VX_FN_LOWER, &in_vec, 1, &sel, arena, &out_lower);
    ASSERT_EQ(st, VX_OK);
    const vx_strview_t *lsv = (const vx_strview_t *)out_lower.data;
    const uint8_t *p0 = vx_strview_ptr(&lsv[0], out_lower.strpool);
    assert(memcmp(p0, "hello world", 11) == 0);
    const uint8_t *p1 = vx_strview_ptr(&lsv[1], out_lower.strpool);
    assert(memcmp(p1, "this is a much longer string with 12345 numbers!", strlen(s1)) == 0);

    st = vx_builtin_eval(VX_FN_UPPER, &in_vec, 1, &sel, arena, &out_upper);
    ASSERT_EQ(st, VX_OK);
    const vx_strview_t *usv = (const vx_strview_t *)out_upper.data;
    const uint8_t *up0 = vx_strview_ptr(&usv[0], out_upper.strpool);
    assert(memcmp(up0, "HELLO WORLD", 11) == 0);

    vx_owner_release(out_lower.owner);
    vx_owner_release(out_upper.owner);
    vx_strpool_destroy(&pool);
    printf("  [PASS] test_builtin_lower_upper\n");
}

static void test_builtin_startswith_contains(vx_arena_t *arena) {
    printf("Testing builtin startswith() and contains()...\n");
    vx_strpool_t pool;
    vx_strpool_init(&pool, 4);

    vx_strview_t hays[4], ndls[4];
    hays[0] = vx_strview_inline((const uint8_t *)"abcdefgh", 8);
    ndls[0] = vx_strview_inline((const uint8_t *)"abc", 3);
    hays[1] = vx_strview_inline((const uint8_t *)"abcdefgh", 8);
    ndls[1] = vx_strview_inline((const uint8_t *)"cde", 3);
    const char *long_hay = "prefix_long_haystack_string_test_middle_end";
    vx_strpool_append(&pool, (const uint8_t *)long_hay, (int32_t)strlen(long_hay), &hays[2]);
    ndls[2] = vx_strview_inline((const uint8_t *)"prefix_", 7);
    hays[3] = hays[2];
    ndls[3] = vx_strview_inline((const uint8_t *)"nomatch", 7);

    vx_vec_t args[2] = {
        { .type = VX_TYPE_STR, .kind = VX_VEC_FLAT, .phys_len = 4, .data = hays, .strpool = &pool },
        { .type = VX_TYPE_STR, .kind = VX_VEC_FLAT, .phys_len = 4, .data = ndls, .strpool = &pool }
    };
    vx_sel_t sel = { .count = 4, .is_identity = true };

    vx_vec_t out_sw;
    vx_status_t st = vx_builtin_eval(VX_FN_STARTSWITH, args, 2, &sel, arena, &out_sw);
    ASSERT_EQ(st, VX_OK);
    const uint8_t *sw_res = (const uint8_t *)out_sw.data;
    ASSERT_EQ(sw_res[0], 1);
    ASSERT_EQ(sw_res[1], 0);
    ASSERT_EQ(sw_res[2], 1);
    ASSERT_EQ(sw_res[3], 0);

    vx_vec_t out_ct;
    st = vx_builtin_eval(VX_FN_CONTAINS, args, 2, &sel, arena, &out_ct);
    ASSERT_EQ(st, VX_OK);
    const uint8_t *ct_res = (const uint8_t *)out_ct.data;
    ASSERT_EQ(ct_res[0], 1);
    ASSERT_EQ(ct_res[1], 1);
    ASSERT_EQ(ct_res[2], 1);
    ASSERT_EQ(ct_res[3], 0);

    vx_owner_release(out_sw.owner);
    vx_owner_release(out_ct.owner);
    vx_strpool_destroy(&pool);
    printf("  [PASS] test_builtin_startswith_contains\n");
}

static void test_builtin_coalesce_abs_round(vx_arena_t *arena) {
    printf("Testing builtin coalesce(), abs(), and round()...\n");
    int64_t a1[3] = { 0, 10, 0 };     uint64_t val1 = 0x2;
    int64_t a2[3] = { 100, 200, 0 };  uint64_t val2 = 0x3;
    int64_t a3[3] = { 1000, 2000, 3000 }; uint64_t val3 = 0x7;

    vx_vec_t args[3] = {
        { .type = VX_TYPE_I64, .kind = VX_VEC_FLAT, .has_nulls = 1, .phys_len = 3, .data = a1, .validity = &val1 },
        { .type = VX_TYPE_I64, .kind = VX_VEC_FLAT, .has_nulls = 1, .phys_len = 3, .data = a2, .validity = &val2 },
        { .type = VX_TYPE_I64, .kind = VX_VEC_FLAT, .has_nulls = 0, .phys_len = 3, .data = a3, .validity = &val3 }
    };
    vx_sel_t sel = { .count = 3, .is_identity = true };
    vx_vec_t out_coal;
    vx_status_t st = vx_builtin_eval(VX_FN_COALESCE, args, 3, &sel, arena, &out_coal);
    ASSERT_EQ(st, VX_OK);
    const int64_t *cres = (const int64_t *)out_coal.data;
    ASSERT_EQ(cres[0], 100);
    ASSERT_EQ(cres[1], 10);
    ASSERT_EQ(cres[2], 3000);
    vx_owner_release(out_coal.owner);

    int64_t i_vals[4] = { 5, -5, 0, INT64_MIN };
    vx_vec_t abs_in = { .type = VX_TYPE_I64, .kind = VX_VEC_FLAT, .phys_len = 4, .data = i_vals };
    vx_sel_t abs_sel = { .count = 4, .is_identity = true };
    vx_vec_t out_abs;
    st = vx_builtin_eval(VX_FN_ABS, &abs_in, 1, &abs_sel, arena, &out_abs);
    ASSERT_EQ(st, VX_OK);
    const int64_t *ares = (const int64_t *)out_abs.data;
    ASSERT_EQ(ares[0], 5);
    ASSERT_EQ(ares[1], 5);
    ASSERT_EQ(ares[2], 0);
    ASSERT_EQ(ares[3], (int64_t)(0ULL - (uint64_t)INT64_MIN));
    vx_owner_release(out_abs.owner);

    double  f_vals[4] = { 3.14159, 2.71828, -1.5, 1234.5678 };
    int64_t digits[4] = { 2, 0, 0, -2 };
    vx_vec_t r_args[2] = {
        { .type = VX_TYPE_F64, .kind = VX_VEC_FLAT, .phys_len = 4, .data = f_vals },
        { .type = VX_TYPE_I64, .kind = VX_VEC_FLAT, .phys_len = 4, .data = digits }
    };
    vx_vec_t out_round;
    st = vx_builtin_eval(VX_FN_ROUND, r_args, 2, &abs_sel, arena, &out_round);
    ASSERT_EQ(st, VX_OK);
    const double *rres = (const double *)out_round.data;
    ASSERT_EQ(rres[0], 3.14);
    ASSERT_EQ(rres[1], 3.0);
    ASSERT_EQ(rres[2], -2.0);
    ASSERT_EQ(rres[3], 1200.0);
    vx_owner_release(out_round.owner);

    printf("  [PASS] test_builtin_coalesce_abs_round\n");
}

/* ============================================================================
 * 2. HashAggSink + HashAggScan Tests (In-Memory, AVG, Const/Dict, Spill)
 * ============================================================================ */
static void test_hash_agg_ungrouped_empty(vx_arena_t *scratch) {
    printf("Testing HashAggSink ungrouped on empty table...\n");
    vx_agg_spec_t aggs[4] = {
        { .kind = VX_AGG_COUNT_STAR, .in_type = VX_TYPE_I64, .out_type = VX_TYPE_U64, .batch_col_idx = 0u },
        { .kind = VX_AGG_COUNT,      .in_type = VX_TYPE_I64, .out_type = VX_TYPE_I64, .batch_col_idx = 0u },
        { .kind = VX_AGG_SUM,        .in_type = VX_TYPE_I64, .out_type = VX_TYPE_I64, .batch_col_idx = 0u },
        { .kind = VX_AGG_AVG,        .in_type = VX_TYPE_I64, .out_type = VX_TYPE_F64, .batch_col_idx = 0u }
    };
    vx_hagg_cfg_t cfg = {
        .n_keys = 0u, .aggs = aggs, .n_aggs = 4u, .spill_dir = "/tmp"
    };
    vx_sink_t sink = { .vtbl = &VX_SINK_HASH_AGG, .plan_cfg = &cfg };
    vx_exec_ctx_t ctx = { .worker_id = 0u, .nworkers = 1u, .scratch = scratch };

    void *gstate = NULL, *lstate = NULL;
    ASSERT_EQ(sink.vtbl->init_global(&sink, &ctx, &gstate), VX_OK);
    ASSERT_EQ(sink.vtbl->init_local(&sink, &ctx, gstate, &lstate), VX_OK);
    ASSERT_EQ(sink.vtbl->combine(&sink, &ctx, gstate, lstate), VX_OK);
    ASSERT_EQ(sink.vtbl->finalize(&sink, &ctx, gstate), VX_OK);

    vx_hagg_table_t *ht = vx_hagg_sink_take(gstate);
    sink.vtbl->destroy_local(lstate);
    sink.vtbl->destroy_global(gstate);
    assert(ht != NULL && !ht->is_spilled);
    ASSERT_EQ(ht->parts[0].n_groups, 1u);
    ASSERT_EQ(ht->parts[0].aggs[0].count, 0u);
    ASSERT_EQ(ht->parts[0].aggs[1].count, 0u);
    ASSERT_EQ(ht->parts[0].aggs[2].count, 0u);
    ASSERT_EQ(ht->parts[0].aggs[3].count, 0u);

    vx_type_t          ot[4] = { VX_TYPE_U64, VX_TYPE_I64, VX_TYPE_I64, VX_TYPE_F64 };
    const char        *on[4] = { "cs", "c", "sm", "av" };
    vx_hagg_scan_cfg_t scfg  = { .table = ht };
    vx_result_cfg_t    rcfg  = { .ncols = 4u, .col_names = on, .col_types = ot };
    vx_pipeline_t pipe = {
        .source = { .vtbl = &VX_SOURCE_HASH_AGG_SCAN, .out_types = ot, .out_ncols = 4u, .plan_cfg = &scfg },
        .sink   = { .vtbl = &VX_SINK_RESULT, .plan_cfg = &rcfg }
    };
    void *rgs = NULL;
    ASSERT_EQ(vx_pipeline_execute(&pipe, NULL, &ctx, &rgs), VX_OK);
    vx_result_t *res = vx_result_sink_take(rgs);
    vx_owner_release(&ht->hdr);
    assert(res && res->total_rows == 1u);
    ASSERT_EQ(((const uint64_t *)res->batches[0].cols[0].data)[0], 0u);
    ASSERT_EQ(((const int64_t *)res->batches[0].cols[1].data)[0], 0);
    assert(res->batches[0].cols[2].has_nulls == 1u && (res->batches[0].cols[2].validity[0] & 1ULL) == 0ULL);
    assert(res->batches[0].cols[3].has_nulls == 1u && (res->batches[0].cols[3].validity[0] & 1ULL) == 0ULL);
    vx_owner_release(&res->hdr);
    printf("  [PASS] test_hash_agg_ungrouped_empty\n");
}

static void test_hash_agg_grouped(vx_arena_t *scratch) {
    printf("Testing HashAggSink grouped with multiple keys, AVG & Neumaier f64...\n");
    const uint32_t  kcols[2]  = { 0u, 1u };
    const vx_type_t ktypes[2] = { VX_TYPE_I64, VX_TYPE_F64 };
    vx_agg_spec_t aggs[4] = {
        { .kind = VX_AGG_COUNT_STAR, .in_type = VX_TYPE_I64, .out_type = VX_TYPE_I64, .batch_col_idx = 0u },
        { .kind = VX_AGG_SUM,        .in_type = VX_TYPE_F64, .out_type = VX_TYPE_F64, .batch_col_idx = 2u },
        { .kind = VX_AGG_MAX,        .in_type = VX_TYPE_I64, .out_type = VX_TYPE_I64, .batch_col_idx = 3u },
        { .kind = VX_AGG_AVG,        .in_type = VX_TYPE_I64, .out_type = VX_TYPE_F64, .batch_col_idx = 3u }
    };
    vx_hagg_cfg_t cfg = {
        .key_batch_cols = kcols, .key_table_cols = kcols, .key_types = ktypes,
        .n_keys = 2u, .aggs = aggs, .n_aggs = 4u, .spill_dir = "/tmp"
    };
    vx_sink_t sink = { .vtbl = &VX_SINK_HASH_AGG, .plan_cfg = &cfg };
    vx_exec_ctx_t ctx = { .worker_id = 0u, .nworkers = 1u, .scratch = scratch };

    void *gstate = NULL, *lstate = NULL;
    ASSERT_EQ(sink.vtbl->init_global(&sink, &ctx, &gstate), VX_OK);
    ASSERT_EQ(sink.vtbl->init_local(&sink, &ctx, gstate, &lstate), VX_OK);

    int64_t dept_vals[5]  = { 1, 1, 2, 2, 2 };
    double  score_vals[5] = { +0.0, -0.0, (double)NAN, (double)NAN, (double)NAN };
    double  sal_vals[5]   = { 100.0, 200.0, 1e16, 1.0, -1e16 };
    int64_t bonus_vals[5] = { 10, 20, 5, 15, 25 };

    vx_vec_t bcols[4] = {
        { .type = VX_TYPE_I64, .kind = VX_VEC_FLAT, .phys_len = 5u, .data = dept_vals },
        { .type = VX_TYPE_F64, .kind = VX_VEC_FLAT, .phys_len = 5u, .data = score_vals },
        { .type = VX_TYPE_F64, .kind = VX_VEC_FLAT, .phys_len = 5u, .data = sal_vals },
        { .type = VX_TYPE_I64, .kind = VX_VEC_FLAT, .phys_len = 5u, .data = bonus_vals }
    };
    vx_batch_t batch = { .cols = bcols, .ncols = 4u, .sel = { .count = 5u, .is_identity = true } };

    ASSERT_EQ(sink.vtbl->sink(&sink, &ctx, gstate, lstate, &batch), VX_OP_NEED_MORE_INPUT);
    ASSERT_EQ(sink.vtbl->combine(&sink, &ctx, gstate, lstate), VX_OK);
    ASSERT_EQ(sink.vtbl->finalize(&sink, &ctx, gstate), VX_OK);

    vx_hagg_table_t *ht = vx_hagg_sink_take(gstate);
    sink.vtbl->destroy_local(lstate);
    sink.vtbl->destroy_global(gstate);
    assert(ht != NULL && !ht->is_spilled);
    ASSERT_EQ(ht->total_groups, 2u);

    for (uint32_t p = 0u; p < VX_HAGG_NPARTS; ++p) {
        const vx_hagg_part_t *pt = &ht->parts[p];
        for (uint32_t gid = 0u; gid < pt->n_groups; ++gid) {
            const vx_key_val_t *k = &pt->keys[(size_t)gid * 2u];
            const vx_agg_val_t *a = &pt->aggs[(size_t)gid * 4u];
            if (k[0].v.i64 == 1) {
                ASSERT_EQ(a[0].count, 2u);
                assert(a[1].v.f64_sum.sum + a[1].v.f64_sum.comp == 300.0);
                ASSERT_EQ(a[2].v.i64, 20);
                assert((a[3].v.f64_sum.sum + a[3].v.f64_sum.comp) / (double)a[3].count == 15.0);
            } else if (k[0].v.i64 == 2) {
                ASSERT_EQ(a[0].count, 3u);
                assert(a[1].v.f64_sum.sum + a[1].v.f64_sum.comp == 1.0);
                ASSERT_EQ(a[2].v.i64, 25);
                assert((a[3].v.f64_sum.sum + a[3].v.f64_sum.comp) / (double)a[3].count == 15.0);
            } else {
                assert(0 && "unexpected group");
            }
        }
    }

    vx_owner_release(&ht->hdr);
    printf("  [PASS] test_hash_agg_grouped\n");
}

static void test_hash_agg_const_dict_and_nan(vx_arena_t *scratch) {
    printf("Testing HashAggSink with VX_VEC_CONST (incl NULL >64 rows), VX_VEC_DICT & NaN MIN/MAX...\n");
    const uint32_t N = 128u;
    vx_strpool_t pool;
    ASSERT_EQ(vx_strpool_init(&pool, 4u), VX_OK);

    vx_strview_t dict_sv[2];
    dict_sv[0] = vx_strview_inline((const uint8_t *)"east", 4);
    const char *long_west = "west_region_dictionary_encoded_out_of_line";
    ASSERT_EQ(vx_strpool_append(&pool, (const uint8_t *)long_west, (int32_t)strlen(long_west), &dict_sv[1]), VX_OK);

    uint32_t *codes      = (uint32_t *)calloc(N, sizeof(uint32_t));
    double   *fvals      = (double *)calloc(N, sizeof(double));
    uint64_t  const_zero = 0ULL; /* VX_VEC_CONST NULL bit 0 == 0 */
    int64_t   const_i64  = 0;
    uint8_t   const_bool = 1u;
    assert(codes && fvals);

    for (uint32_t i = 0u; i < N; ++i) {
        codes[i] = i & 1u;
        fvals[i] = (i == 70u) ? (double)NAN : ((i & 1u) ? (double)(i + 1u) : -0.0);
    }

    vx_vec_t cols[4] = {
        /* 0: DICT str key */
        { .type = VX_TYPE_STR, .kind = VX_VEC_DICT, .phys_len = N, .dict_size = 2u,
          .data = codes, .dict_vals = dict_sv, .strpool = &pool },
        /* 1: CONST NULL i64 (>64 rows tests VX_VEC_CONST validity index == 0!) */
        { .type = VX_TYPE_I64, .kind = VX_VEC_CONST, .has_nulls = 1u, .phys_len = 1u,
          .data = &const_i64, .validity = &const_zero },
        /* 2: FLAT f64 with -0.0 and NaN */
        { .type = VX_TYPE_F64, .kind = VX_VEC_FLAT, .phys_len = N, .data = fvals },
        /* 3: CONST valid bool */
        { .type = VX_TYPE_BOOL, .kind = VX_VEC_CONST, .has_nulls = 0u, .phys_len = 1u,
          .data = &const_bool }
    };
    vx_batch_t batch = { .cols = cols, .ncols = 4u, .sel = { .count = N, .is_identity = true } };

    const uint32_t  kcols[1]  = { 0u };
    const vx_type_t ktypes[1] = { VX_TYPE_STR };
    vx_agg_spec_t aggs[4] = {
        { .kind = VX_AGG_COUNT, .in_type = VX_TYPE_I64,  .out_type = VX_TYPE_I64, .batch_col_idx = 1u },
        { .kind = VX_AGG_AVG,   .in_type = VX_TYPE_I64,  .out_type = VX_TYPE_F64, .batch_col_idx = 1u },
        { .kind = VX_AGG_MIN,   .in_type = VX_TYPE_F64,  .out_type = VX_TYPE_F64, .batch_col_idx = 2u },
        { .kind = VX_AGG_SUM,   .in_type = VX_TYPE_BOOL, .out_type = VX_TYPE_U64, .batch_col_idx = 3u }
    };
    vx_hagg_cfg_t cfg = {
        .key_batch_cols = kcols, .key_table_cols = kcols, .key_types = ktypes,
        .n_keys = 1u, .aggs = aggs, .n_aggs = 4u, .spill_dir = "/tmp"
    };
    vx_exec_ctx_t ctx = { .worker_id = 0u, .nworkers = 1u, .scratch = scratch };
    vx_pipeline_t p1 = {
        .source = { .vtbl = NULL }, /* drive sink directly then scan */
        .sink   = { .vtbl = &VX_SINK_HASH_AGG, .plan_cfg = &cfg }
    };
    (void)p1;

    void *gs = NULL, *ls = NULL;
    ASSERT_EQ(VX_SINK_HASH_AGG.init_global(&p1.sink, &ctx, &gs), VX_OK);
    ASSERT_EQ(VX_SINK_HASH_AGG.init_local(&p1.sink, &ctx, gs, &ls), VX_OK);
    ASSERT_EQ(VX_SINK_HASH_AGG.sink(&p1.sink, &ctx, gs, ls, &batch), VX_OP_NEED_MORE_INPUT);
    ASSERT_EQ(VX_SINK_HASH_AGG.combine(&p1.sink, &ctx, gs, ls), VX_OK);
    ASSERT_EQ(VX_SINK_HASH_AGG.finalize(&p1.sink, &ctx, gs), VX_OK);

    vx_hagg_table_t *ht = vx_hagg_sink_take(gs);
    VX_SINK_HASH_AGG.destroy_local(ls);
    VX_SINK_HASH_AGG.destroy_global(gs);
    assert(ht && ht->total_groups == 2u);

    vx_type_t          ot[5] = { VX_TYPE_STR, VX_TYPE_I64, VX_TYPE_F64, VX_TYPE_F64, VX_TYPE_U64 };
    const char        *on[5] = { "reg", "cnt_null", "avg_null", "min_f", "sum_b" };
    vx_hagg_scan_cfg_t scfg  = { .table = ht };
    vx_result_cfg_t    rcfg  = { .ncols = 5u, .col_names = on, .col_types = ot };
    vx_pipeline_t p2 = {
        .source = { .vtbl = &VX_SOURCE_HASH_AGG_SCAN, .out_types = ot, .out_ncols = 5u, .plan_cfg = &scfg },
        .sink   = { .vtbl = &VX_SINK_RESULT, .plan_cfg = &rcfg }
    };
    void *rgs = NULL;
    ASSERT_EQ(vx_pipeline_execute(&p2, NULL, &ctx, &rgs), VX_OK);
    vx_result_t *res = vx_result_sink_take(rgs);
    vx_owner_release(&ht->hdr);
    assert(res && res->total_rows == 2u);

    for (uint32_t b = 0u; b < res->nbatches; ++b) {
        const vx_res_batch_t *rb = &res->batches[b];
        for (uint32_t r = 0u; r < rb->nrows; ++r) {
            const vx_strview_t *sv = &((const vx_strview_t *)rb->cols[0].data)[r];
            const uint8_t      *sp = vx_strview_ptr(sv, rb->cols[0].strpool);
            ASSERT_EQ(((const int64_t *)rb->cols[1].data)[r], 0); /* CONST NULL counted 0 */
            assert(rb->cols[2].has_nulls == 1u && ((rb->cols[2].validity[r >> 6] >> (r & 63u)) & 1ULL) == 0ULL);
            ASSERT_EQ(((const uint64_t *)rb->cols[4].data)[r], 64u);
            double mf = ((const double *)rb->cols[3].data)[r];
            if (sv->inl.len == 4 && memcmp(sp, "east", 4) == 0) {
                assert(isnan(mf)); /* row 70 had NaN -> propagated */
            } else {
                assert(!isnan(mf) && mf == 2.0); /* odd rows 1,3.. -> i+1 min = 2.0 */
            }
        }
    }

    vx_owner_release(&res->hdr);
    vx_strpool_destroy(&pool);
    free(codes);
    free(fvals);
    printf("  [PASS] test_hash_agg_const_dict_and_nan\n");
}

/* --- Multi-batch in-memory table source for Spill Equivalence & Parallel Tests --- */
typedef struct spill_src_cfg {
    uint32_t n_rows;
    uint32_t n_groups;
    uint32_t batch_rows;
} spill_src_cfg_t;

typedef struct spill_src_g {
    _Atomic uint32_t next_row;
} spill_src_g_t;

typedef struct spill_src_l {
    vx_strpool_t pool;
} spill_src_l_t;

static vx_status_t spill_src_init_g(const vx_source_t *s, vx_exec_ctx_t *ctx, void **gs) {
    (void)s; (void)ctx;
    spill_src_g_t *g = (spill_src_g_t *)calloc(1u, sizeof(*g));
    if (!g) return VX_ERR_OOM;
    atomic_init(&g->next_row, 0u);
    *gs = g;
    return VX_OK;
}

static vx_status_t spill_src_init_l(const vx_source_t *s, vx_exec_ctx_t *ctx, void *gs, void **ls) {
    (void)s; (void)ctx; (void)gs;
    spill_src_l_t *l = (spill_src_l_t *)calloc(1u, sizeof(*l));
    if (!l) return VX_ERR_OOM;
    if (vx_strpool_init(&l->pool, 4u) != VX_OK) { free(l); return VX_ERR_OOM; }
    *ls = l;
    return VX_OK;
}

static vx_op_res_t spill_src_next(const vx_source_t *s, vx_exec_ctx_t *ctx,
                                  void *gs, void *ls, vx_batch_t *out) {
    const spill_src_cfg_t *cfg = (const spill_src_cfg_t *)s->plan_cfg;
    spill_src_g_t         *g   = (spill_src_g_t *)gs;
    spill_src_l_t         *l   = (spill_src_l_t *)ls;

    uint32_t start = atomic_fetch_add_explicit(&g->next_row, cfg->batch_rows, memory_order_relaxed);
    if (start >= cfg->n_rows) return VX_OP_FINISHED;
    uint32_t n = (cfg->n_rows - start < cfg->batch_rows) ? (cfg->n_rows - start) : cfg->batch_rows;

    vx_batch_reset(out);
    uint32_t nwords = (n + 63u) >> 6;
    vx_strview_t *k_sv = (vx_strview_t *)vx_arena_alloc(ctx->scratch, (size_t)n * sizeof(*k_sv));
    int64_t      *k_id = (int64_t *)vx_arena_alloc(ctx->scratch, (size_t)n * sizeof(*k_id));
    int64_t      *v_i  = (int64_t *)vx_arena_alloc(ctx->scratch, (size_t)n * sizeof(*v_i));
    double       *v_f  = (double *)vx_arena_alloc(ctx->scratch, (size_t)n * sizeof(*v_f));
    vx_strview_t *v_s  = (vx_strview_t *)vx_arena_alloc(ctx->scratch, (size_t)n * sizeof(*v_s));
    uint64_t     *val  = (uint64_t *)vx_arena_calloc(ctx->scratch, nwords, sizeof(uint64_t));
    if (!k_sv || !k_id || !v_i || !v_f || !v_s || !val) {
        vx_batch_reset(out);
        return VX_OP_OOM;
    }

    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t row_id = start + i;
        uint32_t grp    = row_id % cfg->n_groups;

        char kbuf[64];
        int  klen = snprintf(kbuf, sizeof(kbuf), "spill_group_key_prefix_%06u", grp);
        if (vx_strpool_append(&l->pool, (const uint8_t *)kbuf, (int32_t)klen, &k_sv[i]) != VX_OK) {
            return VX_OP_OOM;
        }
        k_id[i] = (int64_t)(grp & 1023u);
        v_i[i]  = (int64_t)((row_id % 100u) + 1u);
        /* Neumaier cancellation test across spilled partial merges (3 hits/group: 1e16, 0.25, -1e16) */
        uint32_t hit = row_id / cfg->n_groups;
        uint32_t ph  = hit % 3u;
        v_f[i] = (ph == 0u) ? 1e16 : ((ph == 1u) ? 0.25 : -1e16);

        char sbuf[48];
        int  slen = snprintf(sbuf, sizeof(sbuf), "val_payload_%06u_%02u", grp, (unsigned)(hit & 15u));
        if (vx_strpool_append(&l->pool, (const uint8_t *)sbuf, (int32_t)slen, &v_s[i]) != VX_OK) {
            return VX_OP_OOM;
        }
        if ((hit % 3u) != 2u) val[i >> 6] |= (1ULL << (i & 63u));
    }

    vx_type_t tp[5] = { VX_TYPE_STR, VX_TYPE_I64, VX_TYPE_I64, VX_TYPE_F64, VX_TYPE_STR };
    const void *ptrs[5] = { k_sv, k_id, v_i, v_f, v_s };
    for (uint32_t c = 0u; c < 5u; ++c) {
        out->cols[c].type      = tp[c];
        out->cols[c].kind      = VX_VEC_FLAT;
        out->cols[c].phys_len  = n;
        out->cols[c].data      = ptrs[c];
        out->cols[c].has_nulls = (c == 2u) ? 1u : 0u;
        out->cols[c].validity  = (c == 2u) ? val : NULL;
        out->cols[c].strpool   = (tp[c] == VX_TYPE_STR) ? &l->pool : NULL;
        out->cols[c].owner     = vx_owner_retain(&ctx->scratch->hdr);
    }
    out->ncols           = 5u;
    out->sel.count       = n;
    out->sel.is_identity = true;
    return VX_OP_HAVE_MORE_OUTPUT;
}

static void spill_src_destroy_l(void *ls) {
    spill_src_l_t *l = (spill_src_l_t *)ls;
    if (!l) return;
    vx_strpool_destroy(&l->pool);
    free(l);
}

static void spill_src_destroy_g(void *gs) { free(gs); }

static const vx_source_vtbl_t SPILL_SRC_VTBL = {
    .name           = "SpillTestSrc",
    .init_global    = spill_src_init_g,
    .init_local     = spill_src_init_l,
    .next_batch     = spill_src_next,
    .destroy_local  = spill_src_destroy_l,
    .destroy_global = spill_src_destroy_g
};

typedef struct agg_row_digest {
    uint32_t grp;
    int64_t  k_id;
    uint64_t cnt_star;
    int64_t  cnt_vi;
    int64_t  sum_vi;
    double   sum_vf;
    double   avg_vi;
    char     min_s[48];
    char     max_s[48];
} agg_row_digest_t;

static int cmp_digest_by_grp(const void *a, const void *b) {
    const agg_row_digest_t *da = (const agg_row_digest_t *)a;
    const agg_row_digest_t *db = (const agg_row_digest_t *)b;
    return (da->grp < db->grp) ? -1 : (da->grp > db->grp ? 1 : 0);
}

static vx_result_t *run_agg_pipeline(uint32_t n_rows, uint32_t n_groups, size_t work_mem,
                                     bool use_pool, bool expect_spilled) {
    spill_src_cfg_t scfg = { .n_rows = n_rows, .n_groups = n_groups, .batch_rows = 1024u };
    vx_type_t       st[5] = { VX_TYPE_STR, VX_TYPE_I64, VX_TYPE_I64, VX_TYPE_F64, VX_TYPE_STR };

    const uint32_t  kcols[2]  = { 0u, 1u };
    const vx_type_t ktypes[2] = { VX_TYPE_STR, VX_TYPE_I64 };
    vx_agg_spec_t   aggs[7]   = {
        { .kind = VX_AGG_COUNT_STAR, .in_type = VX_TYPE_I64, .out_type = VX_TYPE_U64, .batch_col_idx = 0u },
        { .kind = VX_AGG_COUNT,      .in_type = VX_TYPE_I64, .out_type = VX_TYPE_I64, .batch_col_idx = 2u },
        { .kind = VX_AGG_SUM,        .in_type = VX_TYPE_I64, .out_type = VX_TYPE_I64, .batch_col_idx = 2u },
        { .kind = VX_AGG_SUM,        .in_type = VX_TYPE_F64, .out_type = VX_TYPE_F64, .batch_col_idx = 3u },
        { .kind = VX_AGG_AVG,        .in_type = VX_TYPE_I64, .out_type = VX_TYPE_F64, .batch_col_idx = 2u },
        { .kind = VX_AGG_MIN,        .in_type = VX_TYPE_STR, .out_type = VX_TYPE_STR, .batch_col_idx = 4u },
        { .kind = VX_AGG_MAX,        .in_type = VX_TYPE_STR, .out_type = VX_TYPE_STR, .batch_col_idx = 4u }
    };
    vx_hagg_cfg_t hcfg = {
        .key_batch_cols = kcols, .key_table_cols = kcols, .key_types = ktypes,
        .n_keys = 2u, .aggs = aggs, .n_aggs = 7u, .spill_dir = "/tmp"
    };
    vx_err_t      err  = { 0 };
    vx_exec_ctx_t rctx = { .simd = vx_simd_detect(), .work_mem_bytes = work_mem, .err = &err };
    vx_pool_t    *pool = use_pool ? (vx_pool_t *)(uintptr_t)1 : NULL;

    vx_pipeline_t p1 = {
        .source = { .vtbl = &SPILL_SRC_VTBL, .out_types = st, .out_ncols = 5u, .plan_cfg = &scfg },
        .sink   = { .vtbl = &VX_SINK_HASH_AGG, .plan_cfg = &hcfg }
    };
    void *agg_gs = NULL;
    ASSERT_EQ(vx_pipeline_execute(&p1, pool, &rctx, &agg_gs), VX_OK);
    vx_hagg_table_t *ht = vx_hagg_sink_take(agg_gs);
    VX_SINK_HASH_AGG.destroy_global(agg_gs);
    assert(ht != NULL);
    assert(ht->is_spilled == expect_spilled);

    vx_type_t ot[9] = {
        VX_TYPE_STR, VX_TYPE_I64,
        VX_TYPE_U64, VX_TYPE_I64, VX_TYPE_I64, VX_TYPE_F64, VX_TYPE_F64, VX_TYPE_STR, VX_TYPE_STR
    };
    const char *on[9] = { "k_str", "k_id", "cs", "ci", "si", "sf", "av", "mns", "mxs" };
    vx_hagg_scan_cfg_t scan_cfg = { .table = ht };
    vx_result_cfg_t    res_cfg  = { .ncols = 9u, .col_names = on, .col_types = ot };
    vx_pipeline_t p2 = {
        .source = { .vtbl = &VX_SOURCE_HASH_AGG_SCAN, .out_types = ot, .out_ncols = 9u, .plan_cfg = &scan_cfg },
        .sink   = { .vtbl = &VX_SINK_RESULT, .plan_cfg = &res_cfg }
    };
    void *rgs = NULL;
    ASSERT_EQ(vx_pipeline_execute(&p2, pool, &rctx, &rgs), VX_OK);
    vx_result_t *res = vx_result_sink_take(rgs);
    /* Release ht immediately to verify ResultCollector has zero dangling string refs */
    vx_owner_release(&ht->hdr);
    assert(res != NULL);
    return res;
}

static agg_row_digest_t *collect_digests(const vx_result_t *res, uint32_t expected_rows) {
    assert(res->total_rows == expected_rows);
    agg_row_digest_t *arr = (agg_row_digest_t *)calloc(expected_rows, sizeof(*arr));
    assert(arr != NULL);
    uint32_t idx = 0u;
    for (uint32_t b = 0u; b < res->nbatches; ++b) {
        const vx_res_batch_t *rb = &res->batches[b];
        for (uint32_t r = 0u; r < rb->nrows; ++r) {
            const vx_strview_t *ks = &((const vx_strview_t *)rb->cols[0].data)[r];
            const uint8_t      *kp = vx_strview_ptr(ks, rb->cols[0].strpool);
            char tmp[64];
            assert(ks->inl.len > 23 && (size_t)ks->inl.len < sizeof(tmp));
            memcpy(tmp, kp, (size_t)ks->inl.len);
            tmp[ks->inl.len] = '\0';
            arr[idx].grp      = (uint32_t)strtoul(tmp + strlen("spill_group_key_prefix_"), NULL, 10);
            arr[idx].k_id     = ((const int64_t *)rb->cols[1].data)[r];
            arr[idx].cnt_star = ((const uint64_t *)rb->cols[2].data)[r];
            arr[idx].cnt_vi   = ((const int64_t *)rb->cols[3].data)[r];
            arr[idx].sum_vi   = ((const int64_t *)rb->cols[4].data)[r];
            arr[idx].sum_vf   = ((const double *)rb->cols[5].data)[r];
            arr[idx].avg_vi   = ((const double *)rb->cols[6].data)[r];

            const vx_strview_t *mns = &((const vx_strview_t *)rb->cols[7].data)[r];
            const vx_strview_t *mxs = &((const vx_strview_t *)rb->cols[8].data)[r];
            memcpy(arr[idx].min_s, vx_strview_ptr(mns, rb->cols[7].strpool), (size_t)mns->inl.len);
            memcpy(arr[idx].max_s, vx_strview_ptr(mxs, rb->cols[8].strpool), (size_t)mxs->inl.len);
            idx++;
        }
    }
    assert(idx == expected_rows);
    qsort(arr, expected_rows, sizeof(*arr), cmp_digest_by_grp);
    return arr;
}

static void test_hash_agg_spill_equivalence(void) {
    printf("Testing HashAggSink + HashAggScan spill equivalence (in-mem vs 1 MiB spill)...\n");
    const uint32_t N_GROUPS = 24000u;
    const uint32_t N_ROWS   = 72000u; /* 3 rows/group -> tests Neumaier 1e16 + 0.25 + (-1e16) = 0.25 */

    vx_result_t *r_mem   = run_agg_pipeline(N_ROWS, N_GROUPS, 32u * 1024u * 1024u, false, false);
    vx_result_t *r_spill = run_agg_pipeline(N_ROWS, N_GROUPS, VX_HAGG_MIN_WORK_MEM, true, true);

    agg_row_digest_t *d_mem   = collect_digests(r_mem, N_GROUPS);
    agg_row_digest_t *d_spill = collect_digests(r_spill, N_GROUPS);

    for (uint32_t i = 0u; i < N_GROUPS; ++i) {
        assert(d_mem[i].grp == i && d_spill[i].grp == i);
        assert(d_mem[i].k_id     == d_spill[i].k_id);
        assert(d_mem[i].cnt_star == d_spill[i].cnt_star && d_spill[i].cnt_star == 3u);
        assert(d_mem[i].cnt_vi   == d_spill[i].cnt_vi);
        assert(d_mem[i].sum_vi   == d_spill[i].sum_vi);
        assert(d_mem[i].sum_vf   == d_spill[i].sum_vf && d_spill[i].sum_vf == 0.25);
        assert(d_mem[i].avg_vi   == d_spill[i].avg_vi);
        assert(strcmp(d_mem[i].min_s, d_spill[i].min_s) == 0);
        assert(strcmp(d_mem[i].max_s, d_spill[i].max_s) == 0);
    }

    free(d_mem);
    free(d_spill);
    vx_owner_release(&r_mem->hdr);
    vx_owner_release(&r_spill->hdr);
    printf("  [PASS] test_hash_agg_spill_equivalence (24000 groups exact match)\n");
}

static void test_hash_agg_parallel_spill_slice_cancel(void) {
    printf("Testing parallel spilled HashAggScan + Slice early cancellation...\n");
    spill_src_cfg_t scfg = { .n_rows = 24000u, .n_groups = 16000u, .batch_rows = 1024u };
    vx_type_t       st[5] = { VX_TYPE_STR, VX_TYPE_I64, VX_TYPE_I64, VX_TYPE_F64, VX_TYPE_STR };

    const uint32_t  kcols[1]  = { 0u };
    const vx_type_t ktypes[1] = { VX_TYPE_STR };
    vx_agg_spec_t   aggs[1]   = {
        { .kind = VX_AGG_COUNT_STAR, .in_type = VX_TYPE_I64, .out_type = VX_TYPE_I64, .batch_col_idx = 0u }
    };
    vx_hagg_cfg_t hcfg = {
        .key_batch_cols = kcols, .key_table_cols = kcols, .key_types = ktypes,
        .n_keys = 1u, .aggs = aggs, .n_aggs = 1u, .spill_dir = "/tmp"
    };
    vx_err_t      err  = { 0 };
    vx_exec_ctx_t rctx = { .simd = vx_simd_detect(), .work_mem_bytes = VX_HAGG_MIN_WORK_MEM, .err = &err };
    vx_pool_t    *pool = (vx_pool_t *)(uintptr_t)1;

    vx_pipeline_t p1 = {
        .source = { .vtbl = &SPILL_SRC_VTBL, .out_types = st, .out_ncols = 5u, .plan_cfg = &scfg },
        .sink   = { .vtbl = &VX_SINK_HASH_AGG, .plan_cfg = &hcfg }
    };
    void *agg_gs = NULL;
    ASSERT_EQ(vx_pipeline_execute(&p1, pool, &rctx, &agg_gs), VX_OK);
    vx_hagg_table_t *ht = vx_hagg_sink_take(agg_gs);
    VX_SINK_HASH_AGG.destroy_global(agg_gs);
    assert(ht && ht->is_spilled);

    struct { uint64_t offset; uint64_t limit; bool has_limit; } sl_cfg = { 50u, 120u, true };
    vx_type_t          ot[2]    = { VX_TYPE_STR, VX_TYPE_I64 };
    const char        *on[2]    = { "k_str", "cnt" };
    vx_hagg_scan_cfg_t scan_cfg = { .table = ht };
    vx_result_cfg_t    res_cfg  = { .ncols = 2u, .col_names = on, .col_types = ot };
    vx_op_t            sl_op    = { .vtbl = &VX_OP_SLICE, .out_types = ot, .out_ncols = 2u, .plan_cfg = &sl_cfg };

    vx_pipeline_t p2 = {
        .source = { .vtbl = &VX_SOURCE_HASH_AGG_SCAN, .out_types = ot, .out_ncols = 2u, .plan_cfg = &scan_cfg },
        .ops    = &sl_op,
        .n_ops  = 1u,
        .sink   = { .vtbl = &VX_SINK_RESULT, .plan_cfg = &res_cfg }
    };
    void *rgs = NULL;
    ASSERT_EQ(vx_pipeline_execute(&p2, pool, &rctx, &rgs), VX_OK);
    vx_result_t *res = vx_result_sink_take(rgs);
    assert(res && res->total_rows == 120u);
    vx_owner_release(&res->hdr);
    vx_owner_release(&ht->hdr);
    printf("  [PASS] test_hash_agg_parallel_spill_slice_cancel\n");
}

static void test_hash_agg_spill_memlim(void) {
    printf("Testing HashAggScan VX_ERR_MEMLIM on oversized spilled partition...\n");
    spill_src_cfg_t scfg = { .n_rows = 24000u, .n_groups = 24000u, .batch_rows = 1024u };
    vx_type_t       st[5] = { VX_TYPE_STR, VX_TYPE_I64, VX_TYPE_I64, VX_TYPE_F64, VX_TYPE_STR };
    const uint32_t  kcols[1]  = { 0u };
    const vx_type_t ktypes[1] = { VX_TYPE_STR };
    vx_agg_spec_t   aggs[1]   = {
        { .kind = VX_AGG_COUNT_STAR, .in_type = VX_TYPE_I64, .out_type = VX_TYPE_I64, .batch_col_idx = 0u }
    };
    vx_hagg_cfg_t hcfg = {
        .key_batch_cols = kcols, .key_table_cols = kcols, .key_types = ktypes,
        .n_keys = 1u, .aggs = aggs, .n_aggs = 1u, .spill_dir = "/tmp"
    };
    vx_err_t      err  = { 0 };
    vx_exec_ctx_t rctx = { .simd = vx_simd_detect(), .work_mem_bytes = VX_HAGG_MIN_WORK_MEM, .err = &err };

    vx_pipeline_t p1 = {
        .source = { .vtbl = &SPILL_SRC_VTBL, .out_types = st, .out_ncols = 5u, .plan_cfg = &scfg },
        .sink   = { .vtbl = &VX_SINK_HASH_AGG, .plan_cfg = &hcfg }
    };
    void *agg_gs = NULL;
    ASSERT_EQ(vx_pipeline_execute(&p1, NULL, &rctx, &agg_gs), VX_OK);
    vx_hagg_table_t *ht = vx_hagg_sink_take(agg_gs);
    VX_SINK_HASH_AGG.destroy_global(agg_gs);
    assert(ht && ht->is_spilled);

    /* Shrink replay budget below a single partition's HT size (4 KiB) to force VX_ERR_MEMLIM */
    ht->work_mem_bytes = 4096u;
    vx_type_t          ot[2]    = { VX_TYPE_STR, VX_TYPE_I64 };
    const char        *on[2]    = { "k_str", "cnt" };
    vx_hagg_scan_cfg_t scan_cfg = { .table = ht };
    vx_result_cfg_t    res_cfg  = { .ncols = 2u, .col_names = on, .col_types = ot };
    vx_pipeline_t p2 = {
        .source = { .vtbl = &VX_SOURCE_HASH_AGG_SCAN, .out_types = ot, .out_ncols = 2u, .plan_cfg = &scan_cfg },
        .sink   = { .vtbl = &VX_SINK_RESULT, .plan_cfg = &res_cfg }
    };
    void *rgs = NULL;
    vx_status_t rc = vx_pipeline_execute(&p2, NULL, &rctx, &rgs);
    ASSERT_EQ(rc, VX_ERR_MEMLIM);
    assert(rgs == NULL);

    vx_owner_release(&ht->hdr);
    printf("  [PASS] test_hash_agg_spill_memlim\n");
}

int main(void) {
    printf("=== Starting V2 HashAgg (Spilling + Replay) & Builtins Test Suite ===\n");
    vx_arena_t *scratch = vx_arena_create(64u * 1024u, 1024u * 1024u, 0u);
    assert(scratch != NULL);

    test_builtin_len(scratch);
    test_builtin_lower_upper(scratch);
    test_builtin_startswith_contains(scratch);
    test_builtin_coalesce_abs_round(scratch);
    test_hash_agg_ungrouped_empty(scratch);
    test_hash_agg_grouped(scratch);
    test_hash_agg_const_dict_and_nan(scratch);
    test_hash_agg_spill_equivalence();
    test_hash_agg_parallel_spill_slice_cancel();
    test_hash_agg_spill_memlim();

    vx_owner_release(&scratch->hdr);
    printf("=== All V2 HashAgg & Builtins Tests Passed Successfully! ===\n");
    return 0;
}
