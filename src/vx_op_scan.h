#pragma once

#include <stdint.h>
#include "vx_op.h"
#include "vx_simd.h"

typedef enum vx_zpred_kind : uint8_t {
    VX_ZPRED_CMP = 0,
    VX_ZPRED_IS_NULL,
    VX_ZPRED_IS_NOT_NULL
} vx_zpred_kind_t;

typedef struct vx_zone_pred {
    uint32_t        table_col_idx;
    vx_type_t       type;
    vx_zpred_kind_t kind;
    vx_cmp_op_t     cmp;
    union {
        int64_t  i64;
        uint64_t u64;
        double   f64;
        uint8_t  str4[4]; /* zero-padded first 4 bytes of RHS literal */
    } rhs;
} vx_zone_pred_t;

/* --- Immutable Plan Config & Shared Morsel State --- */
typedef struct vx_scan_cfg {
    vx_owner_t               *catalog_owner; /* pins immutable catalog snapshot */
    const vx_chunk_t  *const *chunks;        /* array[nchunks] */
    const vx_delmap_t *const *delmaps;       /* array[nchunks], entries may be NULL */
    uint32_t                  nchunks;

    uint32_t                  out_ncols;     /* columns projected out of scan */
    const uint32_t           *col_ids;       /* out col b -> table col col_ids[b] */
    const uint8_t            *eager_cols;    /* 1 = bind in Scan (WHERE); 0 = DEFERRED */

    const vx_zone_pred_t     *zone_preds;    /* conjunctive (AND) chunk-skip predicates */
    uint32_t                  n_zone_preds;
} vx_scan_cfg_t;

vx_status_t vx_bind_col_chunk(const vx_chunk_t *chunk, uint32_t table_col_idx,
                              const vx_sel_t *sel, vx_arena_t *scratch,
                              vx_vec_t *out_vec);

vx_status_t vx_scan_fetch_col(void *src_ctx, uint32_t table_col_idx,
                              const vx_sel_t *sel, vx_arena_t *scratch,
                              vx_vec_t *out_vec);

