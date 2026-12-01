#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "vx_arena.h"
#include "vx_db.h"
#include "vx_hash_agg.h"
#include "vx_hash_join.h"
#include "vx_op.h"
#include "vx_simd.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VX_PLAN_MAX_COLS 256u

/* 256-column bitset (zero heap allocation) */
typedef struct vx_colmask {
    uint64_t w[4];
} vx_colmask_t;

static inline void vx_cm_clear(vx_colmask_t *m) {
    m->w[0] = m->w[1] = m->w[2] = m->w[3] = 0ULL;
}
static inline void vx_cm_set(vx_colmask_t *m, uint32_t col) {
    if (col < VX_PLAN_MAX_COLS) m->w[col >> 6] |= (1ULL << (col & 63u));
}
static inline bool vx_cm_test(const vx_colmask_t *m, uint32_t col) {
    return col < VX_PLAN_MAX_COLS && ((m->w[col >> 6] >> (col & 63u)) & 1ULL) != 0ULL;
}
static inline void vx_cm_or(vx_colmask_t *dst, const vx_colmask_t *src) {
    for (uint32_t i = 0; i < 4u; ++i) dst->w[i] |= src->w[i];
}
static inline bool vx_cm_subset(const vx_colmask_t *sub, const vx_colmask_t *sup) {
    for (uint32_t i = 0; i < 4u; ++i) {
        if ((sub->w[i] & ~sup->w[i]) != 0ULL) return false;
    }
    return true;
}
static inline uint32_t vx_cm_count(const vx_colmask_t *m) {
    uint32_t c = 0u;
    for (uint32_t i = 0; i < 4u; ++i) c += (uint32_t)__builtin_popcountll(m->w[i]);
    return c;
}

/* --- 1. Logical Predicate & Expression Representation --- */
#if defined(__GNUC__) && !defined(__clang__) && (!defined(__STDC_VERSION__) || __STDC_VERSION__ < 202000L)
__extension__
#endif
typedef enum vx_pred_kind : uint8_t {
    VX_PRED_CMP_LIT    = 0, /* col <op> lit */
    VX_PRED_IS_NULL    = 1, /* col == null */
    VX_PRED_IS_NOTNULL = 2, /* col != null */
    VX_PRED_CONST_BOOL = 3, /* constant-folded true / false */
    VX_PRED_GENERAL    = 4  /* multi-col or builtin expr (uses cols_used) */
} vx_pred_kind_t;

typedef struct vx_lit_val {
    vx_type_t type;
    union {
        uint8_t  b;
        int64_t  i64;
        uint64_t u64;
        double   f64;
        struct {
            const uint8_t *bytes;
            int32_t        len;
        } str;
    } v;
} vx_lit_val_t;

typedef struct vx_lpred {
    vx_pred_kind_t kind;
    vx_cmp_op_t    op;          /* valid for VX_PRED_CMP_LIT */
    uint32_t       col_idx;     /* valid for CMP_LIT / IS_NULL / IS_NOTNULL */
    vx_lit_val_t   lit;         /* valid for VX_PRED_CMP_LIT */
    bool           const_val;   /* valid for VX_PRED_CONST_BOOL */
    vx_colmask_t   cols_used;   /* exact columns referenced by this conjunct */
    void          *expr_ast;    /* original AST node for VX_PRED_GENERAL / Filter */
} vx_lpred_t;

/* --- 2. Logical Plan Tree --- */
#if defined(__GNUC__) && !defined(__clang__) && (!defined(__STDC_VERSION__) || __STDC_VERSION__ < 202000L)
__extension__
#endif
typedef enum vx_lop_kind : uint8_t {
    VX_LOP_SCAN    = 0,
    VX_LOP_FILTER  = 1,
    VX_LOP_PROJECT = 2,
    VX_LOP_JOIN    = 3,
    VX_LOP_AGG     = 4,
    VX_LOP_SORT    = 5,
    VX_LOP_SLICE   = 6,
    VX_LOP_TOPK    = 7 /* fused by optimizer from SLICE(SORT(...)) */
} vx_lop_kind_t;

typedef struct vx_lscan_cfg {
    uint32_t     table_id;
    const char  *table_name;
    uint32_t     table_ncols;
    vx_lpred_t  *pushed_preds;
    uint32_t     n_pushed_preds;
    vx_colmask_t eager_cols;    /* columns touched by WHERE (loaded upfront) */
    bool         short_circuit_empty;
} vx_lscan_cfg_t;

typedef struct vx_lfilter_cfg {
    vx_lpred_t *preds;          /* conjunctive (AND) predicates */
    uint32_t    n_preds;
} vx_lfilter_cfg_t;

typedef struct vx_lproject_cfg {
    uint32_t     n_out_cols;
    uint32_t    *in_col_map;    /* out_col -> input col_idx (UINT32_MAX if computed expr) */
    vx_colmask_t expr_cols;     /* union of input columns read by computed projections */
    const char **out_names;
    vx_type_t   *out_types;
    void        *exprs_ast;
} vx_lproject_cfg_t;

typedef struct vx_ljoin_cfg {
    vx_join_type_t join_type;
    uint32_t       left_ncols;
    uint32_t       right_ncols;
    uint32_t       n_keys;
    uint32_t      *left_keys;   /* [n_keys] col indices in left schema */
    uint32_t      *right_keys;  /* [n_keys] col indices in right schema */
    bool           swapped_build;   /* true if optimizer swapped INNER build/probe */
    bool           use_grace_spill; /* true if min(left,right)*1.5 > work_mem */
} vx_ljoin_cfg_t;

typedef struct vx_lagg_cfg {
    uint32_t       n_keys;
    uint32_t      *key_cols;
    uint32_t       n_aggs;
    vx_agg_spec_t *aggs;
} vx_lagg_cfg_t;

typedef struct vx_lsort_cfg {
    uint32_t    n_keys;
    uint32_t   *key_cols;
    bool       *desc;
    const char *primary_key_name; /* for ? explain display */
} vx_lsort_cfg_t;

typedef struct vx_lslice_cfg {
    uint64_t offset;
    uint64_t limit;
    bool     has_limit;
    bool     preserve_order; /* set by planner when downstream subtree emits deterministic order */
} vx_lslice_cfg_t;

typedef struct vx_ltopk_cfg {
    vx_lsort_cfg_t  sort;
    vx_lslice_cfg_t slice;
} vx_ltopk_cfg_t;

typedef struct vx_lplan {
    vx_lop_kind_t    kind;
    struct vx_lplan *left;
    struct vx_lplan *right;       /* non-NULL only for VX_LOP_JOIN */
    uint64_t         est_rows;
    uint32_t         avg_row_bytes;
    vx_colmask_t     required_cols;
    void            *node_cfg;
} vx_lplan_t;

/* --- 3. Physical Access Path, Cost Model & Explain Tree --- */
#if defined(__GNUC__) && !defined(__clang__) && (!defined(__STDC_VERSION__) || __STDC_VERSION__ < 202000L)
__extension__
#endif
typedef enum vx_access_path : uint8_t {
    VX_ACCESS_EMPTY         = 0, /* short-circuited contradictory / false predicate */
    VX_ACCESS_PK_POINT      = 1, /* O(1) Tiered PK lookup (Hot RH + Cold Bloom/RH) */
    VX_ACCESS_SEC_HASH      = 2, /* O(1) Secondary Hash .idx equality lookup */
    VX_ACCESS_SEC_ART_RANGE = 3, /* O(log N + K) Secondary ART range / prefix scan */
    VX_ACCESS_TABLE_SCAN    = 4  /* Morsel AVX2/NEON SIMD scan + Zone-Map pruning */
} vx_access_path_t;

typedef struct vx_access_choice {
    vx_access_path_t path;
    uint32_t         index_id;
    const char      *index_name;
    double           est_selectivity;
    double           est_cost;
    uint64_t         est_rows;
    uint32_t         chunks_total;
    uint32_t         chunks_after_zmap;
    uint32_t         eager_col_count;
    uint32_t         total_col_count;
} vx_access_choice_t;

typedef struct vx_pnode {
    const char         *op_name;  /* "PKLookup", "HashIdxScan", "ARTScan", "TableScan", ... */
    vx_lop_kind_t       lop_kind;
    vx_access_choice_t  access;   /* populated on scan leaves */
    uint64_t            est_rows;
    double              est_cost;
    char                detail[160];
    bool                preserve_order;
    struct vx_pnode    *left;
    struct vx_pnode    *right;
} vx_pnode_t;

/* Table-level secondary index metadata visible to optimizer */
typedef struct vx_plan_table_meta {
    const vx_table_state_t   *state;
    const vx_man_index_def_t *indexes;   /* from MANIFEST / catalog schema */
    uint32_t                  n_indexes;
} vx_plan_table_meta_t;

typedef struct vx_plan_opts {
    size_t work_mem_bytes;
    bool   disable_indexes; /* true for differential oracle verification */
    bool   explain_only;    /* skip pipeline allocation when answering `?` */
} vx_plan_opts_t;

typedef struct vx_plan_result {
    vx_pnode_t    *root;        /* physical tree for `?` explain and execution dispatch */
    vx_lplan_t    *opt_logical; /* rewritten logical tree (arena-owned) */
    vx_pipeline_t *pipelines;   /* topological M12 pipelines (arena-owned) */
    uint32_t       n_pipelines;
    bool           uses_grace_join;
    vx_arena_t    *plan_arena;  /* single owner for entire compiled plan */
} vx_plan_result_t;

/* Optimizer entry points */
vx_status_t vx_plan_optimize(vx_lplan_t *logical_root,
                             const vx_plan_table_meta_t *tables, uint32_t n_tables,
                             const vx_plan_opts_t *opts, vx_plan_result_t *out_plan);

vx_status_t vx_plan_format_explain(const vx_pnode_t *root, char *buf, size_t buf_cap);
void        vx_plan_destroy(vx_plan_result_t *plan);

#ifdef __cplusplus
}
#endif
