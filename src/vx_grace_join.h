#pragma once
#include "vx_hash_join.h"
#include "vx_sort.h"

#define VX_GHJ_FANOUT         64u
#define VX_GHJ_MAX_DEPTH      3u
#define VX_GHJ_MIN_WORK_MEM   (512u * 1024u)

/* Describes one input side (Probe/Left or Build/Right) of the Grace Hash Join */
typedef struct vx_ghj_side_cfg {
    vx_source_t      source;          /* upstream Scan / HashAggScan / SortScan */
    vx_op_t         *pre_ops;         /* optional pushed-down Filter/Project ops before spill */
    uint32_t         n_pre_ops;

    uint32_t         ncols;           /* columns retained into spill partition (dense 0..ncols-1) */
    const vx_type_t *col_types;       /* [ncols] */
    const uint32_t  *in_batch_cols;   /* [ncols]: col index in pre-spill batch */
    const uint32_t  *in_table_cols;   /* [ncols]: table col index for late materialization */

    const uint32_t  *key_col_pos;     /* [nkeys]: dense index into [0..ncols-1] */
    uint32_t         nkeys;
} vx_ghj_side_cfg_t;

typedef struct vx_ghj_cfg {
    vx_join_type_t         join_type;
    bool                   allow_build_swap; /* true for VX_JOIN_INNER */
    vx_ghj_side_cfg_t      probe_side;       /* Left side (preserved in LEFT/SEMI/ANTI) */
    vx_ghj_side_cfg_t      build_side;       /* Default Right/Build side */

    /* Output projection referencing dense [0..ncols-1] of probe_side (!from_build)
     * or build_side (from_build). */
    const vx_hj_out_col_t *out_cols;
    const vx_type_t       *out_types;
    uint32_t               n_out_cols;

    /* Optional post-join streaming operators (Filter, Project, Slice) and terminal sink */
    vx_op_t               *post_ops;
    uint32_t               n_post_ops;
    vx_sink_t              final_sink;
    const char            *spill_dir;        /* NULL => "/tmp" */
} vx_ghj_cfg_t;

/* Executes full work_mem-bounded Grace Hash Join across vx_pool_t, delivering finalized
 * `final_sink` global state to `*out_sink_gstate` (same ownership contract as vx_pipeline_execute). */
vx_status_t vx_grace_hash_join_execute(const vx_ghj_cfg_t *cfg, vx_pool_t *pool,
                                       vx_exec_ctx_t *root_ctx, void **out_sink_gstate);

