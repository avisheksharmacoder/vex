#pragma once
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "vx_op.h"

#define VX_HAGG_NPARTS       64u
#define VX_HAGG_MIN_WORK_MEM (1024u * 1024u) /* 1 MiB minimum */

#if defined(__GNUC__) && !defined(__clang__) && (!defined(__STDC_VERSION__) || __STDC_VERSION__ < 202000L)
__extension__
#endif
typedef enum vx_agg_kind : uint8_t {
    VX_AGG_COUNT_STAR = 0, /* count() -> i64/u64 (never NULL) */
    VX_AGG_COUNT      = 1, /* count(col) -> i64/u64 (never NULL) */
    VX_AGG_SUM        = 2, /* exact i64 / u64 / Neumaier f64 (NULL if count == 0) */
    VX_AGG_AVG        = 3, /* avg(col) -> f64 (NULL if count == 0) */
    VX_AGG_MIN        = 4, /* min(col) -> col type (NULL if count == 0) */
    VX_AGG_MAX        = 5  /* max(col) -> col type (NULL if count == 0) */
} vx_agg_kind_t;

typedef struct vx_agg_spec {
    vx_agg_kind_t kind;
    vx_type_t     in_type;       /* input column type (ignored for COUNT_STAR) */
    vx_type_t     out_type;      /* output type (i64/u64 for COUNT*, f64 for AVG, else in_type) */
    uint32_t      batch_col_idx; /* column in input vx_batch_t */
    uint32_t      table_col_idx; /* table column for late materialization */
} vx_agg_spec_t;

typedef struct vx_agg_val {
    uint64_t count; /* valid rows accumulated into this aggregate slot */
    union {
        uint8_t      b;
        int64_t      i64;
        uint64_t     u64;
        double       f64;
        struct {
            double sum;
            double comp; /* Neumaier compensation term */
        } f64_sum;
        vx_strview_t sv;
    } v;
} vx_agg_val_t;

typedef struct vx_key_val {
    bool is_null;
    union {
        uint8_t      b;
        int64_t      i64;
        uint64_t     u64;
        double       f64;
        vx_strview_t sv;
    } v;
} vx_key_val_t;

typedef struct vx_hagg_cfg {
    const uint32_t      *key_batch_cols; /* [n_keys] */
    const uint32_t      *key_table_cols; /* [n_keys] */
    const vx_type_t     *key_types;      /* [n_keys] */
    uint32_t             n_keys;

    const vx_agg_spec_t *aggs;           /* [n_aggs] */
    uint32_t             n_aggs;

    const char          *spill_dir;      /* NULL => "/tmp" */
} vx_hagg_cfg_t;

typedef struct vx_hagg_part {
    uint32_t      n_groups;
    size_t        mem_bytes;
    vx_key_val_t *keys;    /* [n_groups * n_keys] */
    vx_agg_val_t *aggs;    /* [n_groups * n_aggs] */
    vx_strpool_t  strpool; /* owns out-of-line UTF-8 bytes for this partition */
} vx_hagg_part_t;

typedef struct vx_hagg_table {
    vx_owner_t     hdr;        /* VX_OWN_AGG_HT */
    uint32_t       n_parts;    /* 64 */
    uint32_t       n_keys;
    uint32_t       n_aggs;
    uint64_t       total_groups;
    vx_type_t     *key_types;  /* owned copy [n_keys] */
    vx_agg_kind_t *agg_kinds;  /* owned copy [n_aggs] */
    vx_type_t     *agg_types;  /* owned copy [n_aggs] */

    /* In-memory path (!is_spilled): all 64 parts populated at finalize(). */
    vx_hagg_part_t parts[VX_HAGG_NPARTS];

    /* Spilled path (is_spilled == true): partitions replay lazily under work_mem gate. */
    bool            is_spilled;
    size_t          work_mem_bytes;
    FILE           *spill_fps[VX_HAGG_NPARTS];
    uint64_t        spill_bytes[VX_HAGG_NPARTS];

    pthread_mutex_t replay_mu;
    pthread_cond_t  replay_cv;
    size_t          replay_active_bytes;
} vx_hagg_table_t;

/* Layout-compatible with both explicit struct config and vx_hagg_table_t**. */
typedef struct vx_hagg_scan_cfg {
    const vx_hagg_table_t *table;
} vx_hagg_scan_cfg_t;

extern const vx_sink_vtbl_t   VX_SINK_HASH_AGG;
extern const vx_source_vtbl_t VX_SOURCE_HASH_AGG_SCAN;

/* Transfers ownership of finalized vx_hagg_table_t out of HashAggSink global state. */
vx_hagg_table_t *vx_hagg_sink_take(void *sink_gstate);

/* Lazily merges spilled partition `part_id` into `out_part` under table->work_mem_bytes
 * and closes spill_fps[part_id]. Caller MUST release via vx_hagg_release_spilled_part(). */
vx_status_t vx_hagg_materialize_spilled_part(vx_hagg_table_t *t, uint32_t part_id,
                                             vx_hagg_part_t *out_part);
void        vx_hagg_release_spilled_part(vx_hagg_table_t *t, vx_hagg_part_t *part);

