#pragma once
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "vx_bg.h"
#include "vx_idx.h"
#include "vx_mmap_guard.h"
#include "vx_tx.h"
#include "vx_wal.h"

#define VX_COMMIT_HIST_CAP 4096u /* power of 2 */

/* --- Hot + Cold Table State (Immutable COW Snapshot inside vx_catalog_t) --- */
typedef struct vx_hot_chunk_entry {
    vx_chunk_t  *chunk;      /* retained VX_OWN_CHUNK */
    vx_delmap_t *delmap;     /* retained VX_OWN_DELMAP (NULL => 100% live) */
    size_t       hot_bytes;  /* accounted against vx_flusher.hot_bytes */
} vx_hot_chunk_entry_t;

typedef struct vx_cold_seg_entry {
    vx_man_seg_t    meta;
    vx_seg_t       *seg;            /* retained VX_OWN_SEGMENT */
    vx_delmap_t   **chunk_delmaps;  /* retained [seg->nchunks]; NULL entries => 100% live */
    uint32_t        nchunks;
    vx_idx_file_t **sec_idxs;       /* retained [n_indexes]; M16 companion .idx files */
    uint32_t        n_sec_idxs;
    uint64_t        dirty_lsn;      /* 0 = clean; >0 = WAL-durable deletes awaiting .del flush */
} vx_cold_seg_entry_t;

typedef struct vx_fk_def {
    bool  has_fk;
    char *fk_table;
    char *fk_col;
} vx_fk_def_t;

typedef struct vx_table_state {
    vx_owner_t             hdr;          /* VX_OWN_TABLE (COW-shared across unchanged tables) */
    uint32_t               table_id;
    char                  *name;
    uint32_t               ncols;
    uint32_t               pk_col_idx;   /* UINT32_MAX if none */
    vx_type_t             *col_types;    /* [ncols] */
    char                 **col_names;    /* [ncols] */
    vx_fk_def_t           *col_fks;      /* NULL or [ncols] */

    vx_hot_chunk_entry_t  *hot;          /* [n_hot] */
    uint32_t               n_hot;
    vx_owner_t            *hot_pk_idx;   /* retained 128-way COW Robin Hood PK index */

    vx_cold_seg_entry_t   *cold;         /* [n_cold], newest-to-oldest within each level */
    uint32_t               n_cold;

    vx_man_index_def_t    *indexes;      /* owned deep copy of table index defs [n_indexes] */
    uint32_t               n_indexes;
} vx_table_state_t;

typedef struct vx_catalog {
    vx_owner_t         hdr;              /* VX_OWN_CATALOG */
    uint64_t           commit_seq;       /* bumped ONLY on logical writes, NOT bg flush/compact */
    vx_table_state_t **tables;           /* retained [n_tables] */
    uint32_t           n_tables;
    uint32_t           next_table_id;    /* monotonic monotonic table ID counter */
} vx_catalog_t;

/* --- Tiered Point PK Lookup Result --- */
typedef struct vx_pk_loc {
    bool        found;
    bool        is_cold;
    uint32_t    tier_idx; /* hot chunk index OR cold segment index inside vx_table_state_t */
    uint32_t    row_idx;  /* chunk-local row (hot) OR segment-global row (cold) */
} vx_pk_loc_t;

/* --- Operational Telemetry (db.stats()) --- */
typedef struct vx_db_stats {
    size_t      hot_bytes;
    size_t      max_memory_bytes;
    uint64_t    lsn;
    uint64_t    checkpoint_lsn;
    uint64_t    manifest_gen;
    uint32_t    n_tables;
    uint32_t    n_hot_chunks;
    uint32_t    n_cold_segments;
    uint32_t    n_l0_segments;
    uint32_t    n_sealed_wals;
    double      avg_tombstone_ratio;
    vx_status_t flusher_last_err;
    vx_status_t compactor_last_err;
} vx_db_stats_t;

typedef struct vx_commit_hist_entry {
    uint64_t commit_seq;
    uint64_t write_mask;
} vx_commit_hist_entry_t;

/* --- Central Database Handle --- */
typedef struct vx_db {
    char                   *dir_path;
    char                   *spill_dir;
    size_t                  max_memory_bytes;
    size_t                  work_mem_bytes;
    bool                    wal_sync;

    /* Strict lock order: manifest_mu -> write_mu */
    pthread_mutex_t         manifest_mu;
    pthread_mutex_t         write_mu;
    bool                    has_manifest_mu;
    bool                    has_write_mu;

    vx_manifest_t           manifest;       /* guarded by manifest_mu */
    vx_wal_mgr_t           *wal;            /* guarded by write_mu (prune uses internal sealed_mu) */

    _Atomic(vx_catalog_t *) published_cat;  /* EBR-protected immutable root */
    uint64_t                lsn;            /* guarded by write_mu */
    uint64_t                commit_seq;     /* guarded by write_mu */
    _Atomic uint64_t        next_tx_id;

    vx_commit_hist_entry_t  commit_hist[VX_COMMIT_HIST_CAP]; /* guarded by write_mu */

    vx_flusher_t            flusher;
    vx_compactor_t          compactor;

    /* Callback tables passed to flusher/compactor/tx */
    vx_bg_ops_t             bg_ops;
    vx_tx_db_ops_t          tx_ops;

    struct vx_pool         *pool;           /* optional worker pool (NULL => serial fallback) */
} vx_db_t;

/* External engine primitives implemented in vx_ebr.c / vx_exec.c / vx_rhmap.c */
extern void        vx_ebr_enter(void);
extern void        vx_ebr_leave(void);
extern void        vx_ebr_retire(void *ptr, void (*reclaim_fn)(void *));
extern void        vx_wmesh_drain(vx_db_t *db);
extern bool        vx_rhmap_lookup_pk(vx_owner_t *hot_pk_idx, uint64_t pk,
                                      uint32_t *out_chunk_idx, uint32_t *out_row_idx,
                                      bool *out_is_tombstone);
extern vx_status_t vx_rhmap_rebuild_from_hot(const vx_hot_chunk_entry_t *hot, uint32_t n_hot,
                                             uint32_t pk_col_idx, vx_owner_t **out_pk_idx);
extern vx_status_t vx_exec_apply_cow_mutation(vx_db_t *db, vx_catalog_t *in_cat,
                                              uint32_t op_type, const uint8_t *payload,
                                              uint32_t payload_len, vx_catalog_t **out_next_cat,
                                              uint64_t *out_table_bit, size_t *out_hot_added);

/* --- Public Database Lifecycle & Helpers --- */
vx_status_t   vx_db_open(const char *dir_path, size_t max_memory_bytes, vx_db_t **out_db);
vx_status_t   vx_db_open_ex(const char *dir_path, size_t max_memory_bytes,
                            size_t work_mem_bytes, bool wal_sync, vx_db_t **out_db);
vx_status_t   vx_db_close(vx_db_t *db);
vx_status_t   vx_db_checkpoint(vx_db_t *db);
vx_status_t   vx_db_tx_begin(vx_db_t *db, vx_tx_t **out_tx);
void          vx_db_stats(vx_db_t *db, vx_db_stats_t *out_stats);
vx_status_t   vx_db_verify_all_segments_crc(vx_db_t *db, char *err_buf, size_t err_sz);

/* COW Catalog / Table helpers shared with vx_exec.c */
vx_status_t       vx_man_index_defs_clone(const vx_man_index_def_t *src, uint32_t n,
                                          vx_man_index_def_t **out_dst);
void              vx_man_index_defs_free(vx_man_index_def_t *defs, uint32_t n);
vx_status_t       vx_table_state_create(const char *name, uint32_t table_id,
                                        uint32_t ncols, uint32_t pk_col_idx,
                                        const char *const *col_names,
                                        const vx_type_t *col_types,
                                        const vx_fk_def_t *col_fks,
                                        vx_table_state_t **out_ts);
vx_table_state_t *vx_table_state_clone(const vx_table_state_t *src, uint32_t extra_cold_cap);
vx_catalog_t     *vx_catalog_clone_shallow(const vx_catalog_t *src, uint64_t new_commit_seq);
vx_table_state_t *vx_catalog_find_table_by_name(const vx_catalog_t *cat, const char *name,
                                                uint32_t *out_idx);

/* Lock-free EBR snapshot acquisition (caller releases via vx_owner_release(&cat->hdr)) */
vx_catalog_t *vx_db_acquire_catalog(vx_db_t *db);

/* SIGBUS-guarded tiered PK lookup (Hot RH -> Cold Bloom/RH newest-to-oldest) */
vx_status_t   vx_db_pk_lookup(const vx_table_state_t *tbl, uint64_t pk, vx_pk_loc_t *out_loc);

