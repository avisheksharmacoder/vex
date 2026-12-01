#pragma once
#include "vx_platform_win32.h"
#if !defined(_WIN32)
#include <pthread.h>
#endif
#include <stdatomic.h>
#include "vx_manifest.h"
#include "vx_idx.h"

#define VX_FLUSH_HIGH_WATER_PCT   70u
#define VX_FLUSH_WAIT_TIMEOUT_MS 200u
#define VX_COMPACT_TOMBSTONE_PCT  25u
#define VX_COMPACT_L0_TRIGGER      4u
#define VX_COMPACT_TARGET_BYTES  (128ULL * 1024ULL * 1024ULL) /* 128 MiB */

/* Owned deep copy of a table's secondary index descriptor (safe after EBR frees vx_table_state_t) */
typedef struct vx_idx_spec_copy {
    uint32_t  index_id;
    uint32_t  flags;   /* VX_IDX_FLAG_* */
    uint32_t  ncols;
    uint32_t *col_ids; /* owned [ncols] */
} vx_idx_spec_copy_t;

/* Newly written cold segment bundled with its companion M16 .idx files */
typedef struct vx_seg_bundle {
    vx_seg_t       *seg;    /* retained VX_OWN_SEGMENT */
    vx_idx_file_t **idxs;   /* owned array of retained [n_idxs] */
    uint32_t        n_idxs;
} vx_seg_bundle_t;

static inline void vx_idx_specs_free(vx_idx_spec_copy_t *specs, uint32_t n) {
    if (!specs) return;
    for (uint32_t i = 0; i < n; ++i) free(specs[i].col_ids);
    free(specs);
}

static inline vx_status_t vx_idx_specs_clone_from_man(const vx_man_index_def_t *src, uint32_t n,
                                                      vx_idx_spec_copy_t **out_dst) {
    if (!out_dst) return VX_ERR_INVALID;
    *out_dst = NULL;
    if (n == 0u || !src) return VX_OK;
    vx_idx_spec_copy_t *dst = (vx_idx_spec_copy_t *)calloc(n, sizeof(*dst));
    if (!dst) return VX_ERR_OOM;
    for (uint32_t i = 0; i < n; ++i) {
        dst[i].index_id = src[i].index_id;
        dst[i].flags    = src[i].flags;
        dst[i].ncols    = src[i].ncols;
        if (src[i].ncols > 0u && src[i].col_ids) {
            dst[i].col_ids = (uint32_t *)malloc((size_t)src[i].ncols * sizeof(uint32_t));
            if (!dst[i].col_ids) { vx_idx_specs_free(dst, i + 1u); return VX_ERR_OOM; }
            memcpy(dst[i].col_ids, src[i].col_ids, (size_t)src[i].ncols * sizeof(uint32_t));
        }
    }
    *out_dst = dst;
    return VX_OK;
}

static inline vx_status_t vx_idx_specs_clone(const vx_idx_spec_copy_t *src, uint32_t n,
                                             vx_idx_spec_copy_t **out_dst) {
    if (!out_dst) return VX_ERR_INVALID;
    *out_dst = NULL;
    if (n == 0u || !src) return VX_OK;
    vx_idx_spec_copy_t *dst = (vx_idx_spec_copy_t *)calloc(n, sizeof(*dst));
    if (!dst) return VX_ERR_OOM;
    for (uint32_t i = 0; i < n; ++i) {
        dst[i].index_id = src[i].index_id;
        dst[i].flags    = src[i].flags;
        dst[i].ncols    = src[i].ncols;
        if (src[i].ncols > 0u && src[i].col_ids) {
            dst[i].col_ids = (uint32_t *)malloc((size_t)src[i].ncols * sizeof(uint32_t));
            if (!dst[i].col_ids) { vx_idx_specs_free(dst, i + 1u); return VX_ERR_OOM; }
            memcpy(dst[i].col_ids, src[i].col_ids, (size_t)src[i].ncols * sizeof(uint32_t));
        }
    }
    *out_dst = dst;
    return VX_OK;
}

static inline vx_status_t vx_build_seg_bundle_idxs(const char *dir_path, vx_seg_t *seg,
                                                   const vx_idx_spec_copy_t *specs,
                                                   uint32_t n_specs,
                                                   vx_seg_bundle_t *out_bundle) {
    memset(out_bundle, 0, sizeof(*out_bundle));
    out_bundle->seg = seg;
    if (n_specs == 0u || !specs) return VX_OK;

    out_bundle->idxs = (vx_idx_file_t **)calloc(n_specs, sizeof(vx_idx_file_t *));
    if (!out_bundle->idxs) return VX_ERR_OOM;

    for (uint32_t i = 0; i < n_specs; ++i) {
        vx_man_index_def_t def = {
            .index_id = specs[i].index_id,
            .name     = NULL,
            .col_ids  = specs[i].col_ids,
            .ncols    = specs[i].ncols,
            .flags    = specs[i].flags
        };
        vx_status_t st = vx_idx_build_from_seg(dir_path, seg, &def, &out_bundle->idxs[i]);
        if (st != VX_OK) {
            for (uint32_t j = 0; j < i; ++j) {
                atomic_store_explicit(&out_bundle->idxs[j]->unlink_on_destroy, true,
                                      memory_order_release);
                vx_owner_release(&out_bundle->idxs[j]->hdr);
            }
            free(out_bundle->idxs);
            out_bundle->idxs   = NULL;
            out_bundle->n_idxs = 0u;
            return st;
        }
        out_bundle->n_idxs = i + 1u;
    }
    return VX_OK;
}

static inline void vx_seg_bundle_release(vx_seg_bundle_t *b, bool mark_unlink) {
    if (!b) return;
    if (b->idxs) {
        for (uint32_t i = 0; i < b->n_idxs; ++i) {
            if (b->idxs[i]) {
                if (mark_unlink) {
                    atomic_store_explicit(&b->idxs[i]->unlink_on_destroy, true,
                                          memory_order_release);
                }
                vx_owner_release(&b->idxs[i]->hdr);
            }
        }
        free(b->idxs);
    }
    if (b->seg) {
        if (mark_unlink) vx_seg_mark_unlink(b->seg);
        vx_owner_release(&b->seg->hdr);
    }
    memset(b, 0, sizeof(*b));
}

/* Snapshot of one table's sealed Hot chunks ready for eviction */
typedef struct vx_flush_table_snap {
    uint32_t            table_id;
    uint32_t            ncols;
    uint32_t            pk_col_idx;
    const vx_type_t    *col_types;
    vx_type_t          *owned_col_types;
    vx_idx_spec_copy_t *idx_specs;
    uint32_t            n_idx_specs;
    vx_chunk_t        **chunks;     /* retained [nchunks] */
    vx_delmap_t       **delmaps;    /* retained [nchunks], entries may be NULL */
    uint32_t            nchunks;
    size_t              hot_bytes;
} vx_flush_table_snap_t;

/* Snapshot of one cold segment with dirty in-memory deletes <= flush_lsn */
typedef struct vx_dirty_del_snap {
    uint32_t      table_id;
    uint64_t      segment_id;
    uint64_t      new_del_gen;
    uint32_t      nrows;
    uint32_t      nchunks;
    vx_delmap_t **chunk_delmaps;  /* retained [nchunks] */
    uint32_t      live_rows;      /* populated by vx_del_write() */
} vx_dirty_del_snap_t;

typedef struct vx_flush_batch {
    uint64_t               flush_lsn;
    vx_flush_table_snap_t *tables;
    uint32_t               n_tables;
    vx_dirty_del_snap_t   *dirty_dels;
    uint32_t               n_dirty_dels;
} vx_flush_batch_t;

/* Snapshot of victim cold segments chosen for leveled compaction */
typedef struct vx_compact_victim {
    vx_man_seg_t  meta;
    vx_seg_t     *seg;            /* retained */
    vx_delmap_t **snap_delmaps;   /* retained [seg->nchunks] */
    uint32_t     *row_map;        /* [meta.nrows]: old_row -> new_row, or UINT32_MAX */
} vx_compact_victim_t;

typedef struct vx_compact_plan {
    uint32_t             table_id;
    uint32_t             ncols;
    uint32_t             pk_col_idx;
    const vx_type_t     *col_types;
    vx_type_t           *owned_col_types;
    vx_idx_spec_copy_t  *idx_specs;
    uint32_t             n_idx_specs;
    uint16_t             target_level;
    vx_compact_victim_t *victims;
    uint32_t             nvictims;
} vx_compact_plan_t;

/* Narrow DB hooks implemented in vx_db.c */
typedef struct vx_bg_ops {
    /* Allocates monotonic segment_id from db->manifest.next_seg_id (called under manifest_mu) */
    uint64_t    (*alloc_seg_id)(void *db_ctx);

    /* Flusher hooks */
    vx_status_t (*snapshot_flush)(void *db_ctx, bool force_all, vx_flush_batch_t *out_batch);
    vx_status_t (*commit_flush_manifest)(void *db_ctx, const vx_flush_batch_t *batch,
                                         const vx_man_seg_t *new_segs, uint32_t n_new_segs);
    vx_status_t (*swap_flush_catalog)(void *db_ctx, const vx_flush_batch_t *batch,
                                      const vx_seg_bundle_t *new_bundles, uint32_t n_new_segs,
                                      size_t *out_freed_hot_bytes);
    vx_status_t (*truncate_wal)(void *db_ctx, uint64_t checkpoint_lsn);

    /* Compaction hooks */
    vx_status_t (*plan_compaction)(void *db_ctx, vx_compact_plan_t *out_plan, bool *out_found);
    vx_status_t (*commit_compact_manifest)(void *db_ctx, const vx_compact_plan_t *plan,
                                           const vx_man_seg_t *new_meta);
    /* Acquires write_mu, returns current live chunk_delmaps for victim[v] so compactor can XOR */
    vx_status_t (*swap_compact_catalog)(void *db_ctx, const vx_compact_plan_t *plan,
                                        const vx_seg_bundle_t *new_bundle,
                                        const vx_man_seg_t *new_meta,
                                        vx_delmap_t **new_delmaps, uint64_t *out_caught_up_lsn);
} vx_bg_ops_t;

/* --- Flusher & Compactor Handles --- */
typedef struct vx_flusher {
    const char        *dir_path;
    const char        *spill_dir;
    void              *db_ctx;
    const vx_bg_ops_t *ops;
    pthread_mutex_t   *manifest_mu; /* shared with compactor & DDL */

    size_t             max_memory_bytes;
    _Atomic size_t     hot_bytes;

    pthread_mutex_t    mu;
    pthread_mutex_t    run_mu;      /* serializes bg flusher vs vx_db_checkpoint() */
    bool               has_run_mu;
    pthread_cond_t     wake_cv;     /* writers -> flusher */
    pthread_cond_t     freed_cv;    /* flusher -> blocked writers */
    pthread_t          thread;
    bool               started;
    bool               stop;
    bool               flush_requested;
    vx_status_t        last_err;
} vx_flusher_t;

typedef struct vx_compactor {
    const char        *dir_path;
    const char        *spill_dir;
    void              *db_ctx;
    const vx_bg_ops_t *ops;
    pthread_mutex_t   *manifest_mu;

    pthread_mutex_t    mu;
    pthread_mutex_t    run_mu;
    bool               has_run_mu;
    pthread_cond_t     wake_cv;
    pthread_t          thread;
    bool               started;
    bool               stop;
    bool               kick_requested;
    vx_status_t        last_err;
} vx_compactor_t;

/* Flusher API */
vx_status_t vx_flusher_start(vx_flusher_t *f, const char *dir_path, const char *spill_dir,
                             size_t max_memory_bytes, pthread_mutex_t *manifest_mu,
                             const vx_bg_ops_t *ops, void *db_ctx);
void        vx_flusher_stop(vx_flusher_t *f);
vx_status_t vx_flusher_reserve_hot(vx_flusher_t *f, size_t add_bytes);
void        vx_flusher_release_hot(vx_flusher_t *f, size_t sub_bytes);
vx_status_t vx_flusher_run_once(vx_flusher_t *f, bool *out_did_work);
vx_status_t vx_flusher_run_once_ex(vx_flusher_t *f, bool force_all, bool *out_did_work);

/* Compactor API */
vx_status_t vx_compactor_start(vx_compactor_t *c, const char *dir_path, const char *spill_dir,
                               pthread_mutex_t *manifest_mu, const vx_bg_ops_t *ops, void *db_ctx);
void        vx_compactor_stop(vx_compactor_t *c);
void        vx_compactor_kick(vx_compactor_t *c);
vx_status_t vx_compactor_run_once(vx_compactor_t *c, bool *out_did_work);
vx_status_t vx_compact_catchup_deletes(const vx_compact_victim_t *victim,
                                       const vx_delmap_t *const *curr_delmaps,
                                       uint32_t new_nrows, uint32_t new_nchunks,
                                       vx_delmap_t **new_delmaps, uint32_t *io_new_live);
