#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "vx_db.h"
#include "vx_ebr.h"
#include "vx_alloc.h"
#include "vx_platform_win32.h"

/* ============================================================================
 * 1. Immutable COW Catalog & Table-State Lifecycle
 * ============================================================================ */
static char *vx_db_strdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char  *d = (char *)malloc(n + 1u);
    if (d) memcpy(d, s, n + 1u);
    return d;
}

void vx_wmesh_drain(vx_db_t *db) {
    /* V2 writes execute directly under write_mu; hook kept for tx/flusher contract */
    (void)db;
}

static void vx_cold_entry_release(vx_cold_seg_entry_t *ce) {
    if (!ce) return;
    if (ce->chunk_delmaps) {
        for (uint32_t k = 0; k < ce->nchunks; ++k) {
            if (ce->chunk_delmaps[k]) vx_owner_release(&ce->chunk_delmaps[k]->hdr);
        }
        free(ce->chunk_delmaps);
    }
    if (ce->sec_idxs) {
        for (uint32_t i = 0; i < ce->n_sec_idxs; ++i) {
            if (ce->sec_idxs[i]) vx_owner_release(&ce->sec_idxs[i]->hdr);
        }
        free(ce->sec_idxs);
    }
    if (ce->seg) vx_owner_release(&ce->seg->hdr);
    memset(ce, 0, sizeof(*ce));
}

static vx_status_t vx_cold_entry_clone(const vx_cold_seg_entry_t *src, vx_cold_seg_entry_t *dst) {
    memset(dst, 0, sizeof(*dst));
    dst->meta       = src->meta;
    dst->seg        = (vx_seg_t *)vx_owner_retain(&src->seg->hdr);
    dst->nchunks    = src->nchunks;
    dst->n_sec_idxs = src->n_sec_idxs;
    dst->dirty_lsn  = src->dirty_lsn;

    if (src->nchunks > 0u) {
        dst->chunk_delmaps = (vx_delmap_t **)calloc(src->nchunks, sizeof(vx_delmap_t *));
        if (!dst->chunk_delmaps) { vx_cold_entry_release(dst); return VX_ERR_OOM; }
        for (uint32_t k = 0; k < src->nchunks; ++k) {
            if (src->chunk_delmaps && src->chunk_delmaps[k]) {
                dst->chunk_delmaps[k] =
                    (vx_delmap_t *)vx_owner_retain(&src->chunk_delmaps[k]->hdr);
            }
        }
    }
    if (src->n_sec_idxs > 0u) {
        dst->sec_idxs = (vx_idx_file_t **)calloc(src->n_sec_idxs, sizeof(vx_idx_file_t *));
        if (!dst->sec_idxs) { vx_cold_entry_release(dst); return VX_ERR_OOM; }
        for (uint32_t i = 0; i < src->n_sec_idxs; ++i) {
            if (src->sec_idxs && src->sec_idxs[i]) {
                dst->sec_idxs[i] = (vx_idx_file_t *)vx_owner_retain(&src->sec_idxs[i]->hdr);
            }
        }
    }
    return VX_OK;
}

void vx_man_index_defs_free(vx_man_index_def_t *defs, uint32_t n) {
    if (!defs) return;
    for (uint32_t i = 0; i < n; ++i) {
        free(defs[i].name);
        free(defs[i].col_ids);
    }
    free(defs);
}

vx_status_t vx_man_index_defs_clone(const vx_man_index_def_t *src, uint32_t n,
                                    vx_man_index_def_t **out_dst) {
    *out_dst = NULL;
    if (n == 0u || !src) return VX_OK;
    vx_man_index_def_t *dst = (vx_man_index_def_t *)calloc(n, sizeof(*dst));
    if (!dst) return VX_ERR_OOM;
    for (uint32_t i = 0; i < n; ++i) {
        dst[i].index_id = src[i].index_id;
        dst[i].ncols    = src[i].ncols;
        dst[i].flags    = src[i].flags;
        dst[i].name     = vx_db_strdup(src[i].name);
        if (src[i].name && !dst[i].name) {
            vx_man_index_defs_free(dst, i + 1u);
            return VX_ERR_OOM;
        }
        if (src[i].ncols > 0u && src[i].col_ids) {
            dst[i].col_ids = (uint32_t *)malloc((size_t)src[i].ncols * sizeof(uint32_t));
            if (!dst[i].col_ids) {
                vx_man_index_defs_free(dst, i + 1u);
                return VX_ERR_OOM;
            }
            memcpy(dst[i].col_ids, src[i].col_ids, (size_t)src[i].ncols * sizeof(uint32_t));
        }
    }
    *out_dst = dst;
    return VX_OK;
}

static vx_status_t vx_attach_bundle_idxs(const vx_seg_bundle_t *bundle,
                                         vx_cold_seg_entry_t *ce) {
    if (!bundle || bundle->n_idxs == 0u) return VX_OK;
    ce->sec_idxs = (vx_idx_file_t **)calloc(bundle->n_idxs, sizeof(vx_idx_file_t *));
    if (!ce->sec_idxs) return VX_ERR_OOM;
    for (uint32_t i = 0; i < bundle->n_idxs; ++i) {
        ce->sec_idxs[i] = (vx_idx_file_t *)vx_owner_retain(&bundle->idxs[i]->hdr);
    }
    ce->n_sec_idxs = bundle->n_idxs;
    return VX_OK;
}

static void vx_table_state_destroy(vx_owner_t *owner) {
    vx_table_state_t *t = (vx_table_state_t *)owner;
    if (!t) return;

    free(t->name);
    free(t->col_types);
    if (t->col_names) {
        for (uint32_t c = 0; c < t->ncols; ++c) free(t->col_names[c]);
        free(t->col_names);
    }
    if (t->col_fks) {
        for (uint32_t c = 0; c < t->ncols; ++c) {
            free(t->col_fks[c].fk_table);
            free(t->col_fks[c].fk_col);
        }
        free(t->col_fks);
    }
    vx_man_index_defs_free(t->indexes, t->n_indexes);
    if (t->hot) {
        for (uint32_t i = 0; i < t->n_hot; ++i) {
            if (t->hot[i].chunk)  vx_owner_release(&t->hot[i].chunk->hdr);
            if (t->hot[i].delmap) vx_owner_release(&t->hot[i].delmap->hdr);
        }
        free(t->hot);
    }
    if (t->hot_pk_idx) vx_owner_release(t->hot_pk_idx);
    if (t->cold) {
        for (uint32_t i = 0; i < t->n_cold; ++i) vx_cold_entry_release(&t->cold[i]);
        free(t->cold);
    }
    free(t);
}

vx_status_t vx_table_state_create(const char *name, uint32_t table_id,
                                  uint32_t ncols, uint32_t pk_col_idx,
                                  const char *const *col_names,
                                  const vx_type_t *col_types,
                                  const vx_fk_def_t *col_fks,
                                  vx_table_state_t **out_ts) {
    if (!name || ncols == 0u || !col_names || !col_types || !out_ts) return VX_ERR_INVALID;
    *out_ts = NULL;

    vx_table_state_t *t = (vx_table_state_t *)calloc(1u, sizeof(*t));
    if (!t) return VX_ERR_OOM;
    vx_owner_init(&t->hdr, VX_OWN_TABLE, vx_table_state_destroy);

    t->table_id   = table_id;
    t->ncols      = ncols;
    t->pk_col_idx = pk_col_idx;
    t->name       = vx_db_strdup(name);
    t->col_types  = (vx_type_t *)calloc(ncols, sizeof(vx_type_t));
    t->col_names  = (char **)calloc(ncols, sizeof(char *));
    if (!t->name || !t->col_types || !t->col_names) {
        vx_owner_release(&t->hdr);
        return VX_ERR_OOM;
    }

    memcpy(t->col_types, col_types, (size_t)ncols * sizeof(vx_type_t));
    for (uint32_t c = 0; c < ncols; ++c) {
        if (!col_names[c]) {
            vx_owner_release(&t->hdr);
            return VX_ERR_INVALID;
        }
        t->col_names[c] = vx_db_strdup(col_names[c]);
        if (!t->col_names[c]) {
            vx_owner_release(&t->hdr);
            return VX_ERR_OOM;
        }
    }

    bool any_fk = false;
    if (col_fks) {
        for (uint32_t c = 0; c < ncols; ++c) {
            if (col_fks[c].has_fk) { any_fk = true; break; }
        }
    }
    if (any_fk) {
        t->col_fks = (vx_fk_def_t *)calloc(ncols, sizeof(vx_fk_def_t));
        if (!t->col_fks) {
            vx_owner_release(&t->hdr);
            return VX_ERR_OOM;
        }
        for (uint32_t c = 0; c < ncols; ++c) {
            if (!col_fks[c].has_fk) continue;
            t->col_fks[c].has_fk   = true;
            t->col_fks[c].fk_table = vx_db_strdup(col_fks[c].fk_table);
            t->col_fks[c].fk_col   = vx_db_strdup(col_fks[c].fk_col);
            if (!t->col_fks[c].fk_table || !t->col_fks[c].fk_col) {
                vx_owner_release(&t->hdr);
                return VX_ERR_OOM;
            }
        }
    }

    *out_ts = t;
    return VX_OK;
}

vx_table_state_t *vx_table_state_clone(const vx_table_state_t *src,
                                       uint32_t extra_cold_cap) {
    vx_table_state_t *t = (vx_table_state_t *)calloc(1u, sizeof(*t));
    if (!t) return NULL;
    vx_owner_init(&t->hdr, VX_OWN_TABLE, vx_table_state_destroy);

    t->table_id   = src->table_id;
    t->ncols      = src->ncols;
    t->pk_col_idx = src->pk_col_idx;
    t->name       = vx_db_strdup(src->name);
    if (src->name && !t->name) goto fail;

    if (src->ncols > 0u) {
        t->col_types = (vx_type_t *)malloc((size_t)src->ncols * sizeof(vx_type_t));
        t->col_names = (char **)calloc(src->ncols, sizeof(char *));
        if (!t->col_types || !t->col_names) goto fail;
        memcpy(t->col_types, src->col_types, (size_t)src->ncols * sizeof(vx_type_t));
        for (uint32_t c = 0; c < src->ncols; ++c) {
            t->col_names[c] = vx_db_strdup(src->col_names[c]);
            if (src->col_names[c] && !t->col_names[c]) goto fail;
        }
        if (src->col_fks) {
            t->col_fks = (vx_fk_def_t *)calloc(src->ncols, sizeof(vx_fk_def_t));
            if (!t->col_fks) goto fail;
            for (uint32_t c = 0; c < src->ncols; ++c) {
                if (!src->col_fks[c].has_fk) continue;
                t->col_fks[c].has_fk   = true;
                t->col_fks[c].fk_table = vx_db_strdup(src->col_fks[c].fk_table);
                t->col_fks[c].fk_col   = vx_db_strdup(src->col_fks[c].fk_col);
                if (!t->col_fks[c].fk_table || !t->col_fks[c].fk_col) goto fail;
            }
        }
    }

    if (src->n_indexes > 0u) {
        if (vx_man_index_defs_clone(src->indexes, src->n_indexes, &t->indexes) != VX_OK) goto fail;
        t->n_indexes = src->n_indexes;
    }

    if (src->n_hot > 0u) {
        t->hot = (vx_hot_chunk_entry_t *)calloc(src->n_hot, sizeof(*t->hot));
        if (!t->hot) goto fail;
        t->n_hot = src->n_hot;
        for (uint32_t i = 0; i < src->n_hot; ++i) {
            t->hot[i].chunk     = (vx_chunk_t *)vx_owner_retain(&src->hot[i].chunk->hdr);
            t->hot[i].delmap    = src->hot[i].delmap
                                      ? (vx_delmap_t *)vx_owner_retain(&src->hot[i].delmap->hdr)
                                      : NULL;
            t->hot[i].hot_bytes = src->hot[i].hot_bytes;
        }
    }
    if (src->hot_pk_idx) t->hot_pk_idx = vx_owner_retain(src->hot_pk_idx);

    if (extra_cold_cap > UINT32_MAX - src->n_cold) goto fail;
    uint32_t cold_cap = src->n_cold + extra_cold_cap;
    if (cold_cap > 0u) {
        t->cold = (vx_cold_seg_entry_t *)calloc(cold_cap, sizeof(*t->cold));
        if (!t->cold) goto fail;
        for (uint32_t i = 0; i < src->n_cold; ++i) {
            if (vx_cold_entry_clone(&src->cold[i], &t->cold[i]) != VX_OK) goto fail;
            t->n_cold = i + 1u;
        }
    }
    return t;

fail:
    vx_owner_release(&t->hdr);
    return NULL;
}

static void vx_catalog_destroy(vx_owner_t *owner) {
    vx_catalog_t *cat = (vx_catalog_t *)owner;
    if (!cat) return;
    if (cat->tables) {
        for (uint32_t i = 0; i < cat->n_tables; ++i) {
            if (cat->tables[i]) vx_owner_release(&cat->tables[i]->hdr);
        }
        free(cat->tables);
    }
    free(cat);
}

static void vx_catalog_ebr_reclaim(void *ptr) {
    vx_owner_release(&((vx_catalog_t *)ptr)->hdr);
}

vx_catalog_t *vx_catalog_clone_shallow(const vx_catalog_t *src, uint64_t new_commit_seq) {
    vx_catalog_t *cat = (vx_catalog_t *)calloc(1u, sizeof(*cat));
    if (!cat) return NULL;
    vx_owner_init(&cat->hdr, VX_OWN_CATALOG, vx_catalog_destroy);
    cat->commit_seq    = new_commit_seq;
    cat->next_table_id = src ? src->next_table_id : 0u;
    if (src && src->n_tables > 0u) {
        cat->tables = (vx_table_state_t **)calloc(src->n_tables, sizeof(*cat->tables));
        if (!cat->tables) { vx_owner_release(&cat->hdr); return NULL; }
        cat->n_tables = src->n_tables;
        for (uint32_t i = 0; i < src->n_tables; ++i) {
            cat->tables[i] = (vx_table_state_t *)vx_owner_retain(&src->tables[i]->hdr);
            if (src->tables[i]->table_id >= cat->next_table_id) {
                cat->next_table_id = src->tables[i]->table_id + 1u;
            }
        }
        return cat;
    }
    return cat;
}

vx_table_state_t *vx_catalog_find_table_by_name(const vx_catalog_t *cat, const char *name,
                                                uint32_t *out_idx) {
    if (!cat || !name) return NULL;
    for (uint32_t i = 0; i < cat->n_tables; ++i) {
        if (cat->tables[i]->name && strcmp(cat->tables[i]->name, name) == 0) {
            if (out_idx) *out_idx = i;
            return cat->tables[i];
        }
    }
    return NULL;
}

static vx_table_state_t *vx_catalog_find_table(const vx_catalog_t *cat, uint32_t table_id,
                                               uint32_t *out_idx) {
    if (!cat) return NULL;
    for (uint32_t i = 0; i < cat->n_tables; ++i) {
        if (cat->tables[i]->table_id == table_id) {
            if (out_idx) *out_idx = i;
            return cat->tables[i];
        }
    }
    return NULL;
}

/* Swaps db->published_cat (takes ownership of 1 ref on `new_cat`) and EBR-retires old root.
 * Caller MUST hold db->write_mu. */
static void vx_db_swap_root_locked(vx_db_t *db, vx_catalog_t *new_cat) {
    vx_catalog_t *old_cat = atomic_exchange_explicit(&db->published_cat, new_cat,
                                                     memory_order_acq_rel);
    if (old_cat) {
        vx_ebr_retire(old_cat, vx_catalog_ebr_reclaim);
    }
}

/* Lock-free EBR snapshot acquisition safe against concurrent flushes/compactions/TX commits. */
vx_catalog_t *vx_db_acquire_catalog(vx_db_t *db) {
    if (!db) return NULL;
    vx_ebr_enter();
    vx_catalog_t *cat = atomic_load_explicit(&db->published_cat, memory_order_acquire);
    if (cat) (void)vx_owner_retain(&cat->hdr);
    vx_ebr_leave();
    return cat;
}

/* ============================================================================
 * 2. SIGBUS-Guarded Tiered PK Lookup (Hot RH -> Cold Segments Newest-to-Oldest)
 * ============================================================================ */
typedef struct vx_cold_pk_ctx {
    const vx_seg_t *seg;
    uint64_t        pk;
    bool            hit;
    uint32_t        row_idx;
} vx_cold_pk_ctx_t;

static vx_status_t vx_cold_pk_guarded_fn(void *raw) {
    vx_cold_pk_ctx_t *c = (vx_cold_pk_ctx_t *)raw;
    /* Probe immutable .vx Bloom + Robin Hood inside SIGBUS guard (delmap checked on heap after) */
    c->hit = vx_seg_pk_lookup(c->seg, NULL, c->pk, &c->row_idx);
    return VX_OK;
}

vx_status_t vx_db_pk_lookup(const vx_table_state_t *tbl, uint64_t pk, vx_pk_loc_t *out_loc) {
    if (!tbl || !out_loc) return VX_ERR_INVALID;
    memset(out_loc, 0, sizeof(*out_loc));

    /* Tier 1: Hot RAM 128-way COW Robin Hood PK index */
    if (tbl->hot_pk_idx) {
        uint32_t ci   = 0u;
        uint32_t ri   = 0u;
        bool     tomb = false;
        if (vx_rhmap_lookup_pk(tbl->hot_pk_idx, pk, &ci, &ri, &tomb)) {
            if (tomb) return VX_OK; /* hot tombstone shadows any older cold version */
            if (ci < tbl->n_hot) {
                const vx_delmap_t *dm = tbl->hot[ci].delmap;
                if (!dm || (((dm->bits[ri >> 6] >> (ri & 63u)) & 1ULL) == 0ULL)) {
                    out_loc->found    = true;
                    out_loc->is_cold  = false;
                    out_loc->tier_idx = ci;
                    out_loc->row_idx  = ri;
                    return VX_OK;
                }
            }
        }
    }

    /* Tier 2: Cold mmap .vx segments newest-to-oldest (L0 desc -> L1 -> L2) */
    for (uint32_t s = 0; s < tbl->n_cold; ++s) {
        const vx_cold_seg_entry_t *ce = &tbl->cold[s];
        if (ce->meta.live_rows == 0u ||
            pk < ce->meta.min_pk || pk > ce->meta.max_pk) {
            continue;
        }

        vx_cold_pk_ctx_t     pctx = { .seg = ce->seg, .pk = pk, .hit = false, .row_idx = 0u };
        vx_mmap_fault_info_t fault;
        vx_status_t st = vx_mmap_guarded_call(vx_cold_pk_guarded_fn, &pctx,
                                              ce->seg->mmap_base, ce->seg->mmap_len, &fault);
        if (st != VX_OK) return st; /* SIGBUS / EXCEPTION_IN_PAGE_ERROR -> VX_ERR_IO */

        if (pctx.hit) {
            uint32_t           r  = pctx.row_idx;
            uint32_t           ck = r >> 12;
            uint32_t           lr = r & (VX_BATCH_CAP - 1u);
            const vx_delmap_t *dm = (ce->chunk_delmaps && ck < ce->nchunks)
                                        ? ce->chunk_delmaps[ck] : NULL;
            if (dm && (((dm->bits[lr >> 6] >> (lr & 63u)) & 1ULL) != 0ULL)) {
                continue; /* tombstoned in active .del overlay */
            }
            out_loc->found    = true;
            out_loc->is_cold  = true;
            out_loc->tier_idx = s;
            out_loc->row_idx  = r;
            return VX_OK;
        }
    }
    return VX_OK;
}

/* ============================================================================
 * 3. M14 Background Flusher & Leveled Compaction Hooks (vx_bg_ops_t)
 * ============================================================================ */
static uint64_t vx_db_alloc_seg_id(void *db_ctx) {
    /* Caller holds db->manifest_mu */
    vx_db_t *db = (vx_db_t *)db_ctx;
    return db->manifest.next_seg_id++;
}

/* Hook 1: Snapshot sealed Hot chunks & dirty cold delmaps + rotate active WAL at flush_lsn */
static vx_status_t vx_db_snapshot_flush(void *db_ctx, bool force_all, vx_flush_batch_t *out) {
    vx_db_t *db = (vx_db_t *)db_ctx;
    memset(out, 0, sizeof(*out));
    vx_wmesh_drain(db);

    const bool flush_all = force_all;

    pthread_mutex_lock(&db->write_mu);
    vx_catalog_t *cat = atomic_load_explicit(&db->published_cat, memory_order_relaxed);
    if (!cat) { pthread_mutex_unlock(&db->write_mu); return VX_OK; }

    const uint64_t flush_lsn = db->lsn;
    out->flush_lsn           = flush_lsn;

    uint32_t n_tbl_flush = 0u;
    uint32_t n_del_flush = 0u;

    for (uint32_t ti = 0; ti < cat->n_tables; ++ti) {
        const vx_table_state_t *ts = cat->tables[ti];
        uint32_t seal_cnt = 0u;
        for (uint32_t h = 0; h < ts->n_hot; ++h) {
            if (flush_all || ts->hot[h].chunk->nrows == VX_BATCH_CAP) seal_cnt++;
        }
        if (seal_cnt > 0u) n_tbl_flush++;

        for (uint32_t s = 0; s < ts->n_cold; ++s) {
            if (ts->cold[s].dirty_lsn > 0ULL && ts->cold[s].dirty_lsn <= flush_lsn) {
                n_del_flush++;
            }
        }
    }

    if (n_tbl_flush == 0u && n_del_flush == 0u) {
        pthread_mutex_unlock(&db->write_mu);
        return VX_OK;
    }

    /* Rotate active WAL right at flush_lsn so concurrent post-flush writes land in wal_{seq+1} */
    vx_status_t st = vx_wal_mgr_rotate_for_checkpoint(db->wal, flush_lsn);
    if (st != VX_OK) {
        pthread_mutex_unlock(&db->write_mu);
        return st;
    }

    if (n_tbl_flush > 0u) {
        out->tables = (vx_flush_table_snap_t *)calloc(n_tbl_flush, sizeof(*out->tables));
        if (!out->tables) { st = VX_ERR_OOM; goto unlock_fail; }
    }
    if (n_del_flush > 0u) {
        out->dirty_dels = (vx_dirty_del_snap_t *)calloc(n_del_flush, sizeof(*out->dirty_dels));
        if (!out->dirty_dels) { st = VX_ERR_OOM; goto unlock_fail; }
    }

    for (uint32_t ti = 0; ti < cat->n_tables; ++ti) {
        const vx_table_state_t *ts = cat->tables[ti];
        uint32_t seal_cnt = 0u;
        for (uint32_t h = 0; h < ts->n_hot; ++h) {
            if (flush_all || ts->hot[h].chunk->nrows == VX_BATCH_CAP) seal_cnt++;
        }
        if (seal_cnt > 0u) {
            vx_type_t *ctypes = ts->ncols
                ? (vx_type_t *)malloc((size_t)ts->ncols * sizeof(vx_type_t)) : NULL;
            vx_chunk_t  **chunks  = (vx_chunk_t **)calloc(seal_cnt, sizeof(vx_chunk_t *));
            vx_delmap_t **delmaps = (vx_delmap_t **)calloc(seal_cnt, sizeof(vx_delmap_t *));
            if ((ts->ncols > 0u && !ctypes) || !chunks || !delmaps) {
                free(ctypes);
                free(chunks);
                free(delmaps);
                st = VX_ERR_OOM;
                goto unlock_fail;
            }
            if (ts->ncols > 0u) {
                memcpy(ctypes, ts->col_types, (size_t)ts->ncols * sizeof(vx_type_t));
            }

            vx_idx_spec_copy_t *ispecs = NULL;
            if (ts->n_indexes > 0u) {
                st = vx_idx_specs_clone_from_man(ts->indexes, ts->n_indexes, &ispecs);
                if (st != VX_OK) {
                    free(ctypes);
                    free(chunks);
                    free(delmaps);
                    goto unlock_fail;
                }
            }

            vx_flush_table_snap_t *dst = &out->tables[out->n_tables];
            dst->table_id        = ts->table_id;
            dst->ncols           = ts->ncols;
            dst->pk_col_idx      = ts->pk_col_idx;
            dst->owned_col_types = ctypes;
            dst->col_types       = ctypes;
            dst->idx_specs       = ispecs;
            dst->n_idx_specs     = ispecs ? ts->n_indexes : 0u;
            dst->chunks          = chunks;
            dst->delmaps         = delmaps;

            uint32_t k = 0u;
            for (uint32_t h = 0; h < ts->n_hot; ++h) {
                if (!flush_all && ts->hot[h].chunk->nrows < VX_BATCH_CAP) continue;
                dst->chunks[k]  = (vx_chunk_t *)vx_owner_retain(&ts->hot[h].chunk->hdr);
                dst->delmaps[k] = ts->hot[h].delmap
                                      ? (vx_delmap_t *)vx_owner_retain(&ts->hot[h].delmap->hdr)
                                      : NULL;
                dst->hot_bytes += ts->hot[h].hot_bytes;
                k++;
            }
            dst->nchunks = k;
            out->n_tables++;
        }

        for (uint32_t s = 0; s < ts->n_cold; ++s) {
            const vx_cold_seg_entry_t *ce = &ts->cold[s];
            if (ce->dirty_lsn == 0ULL || ce->dirty_lsn > flush_lsn) continue;

            vx_delmap_t **cdms = NULL;
            if (ce->nchunks > 0u) {
                cdms = (vx_delmap_t **)calloc(ce->nchunks, sizeof(vx_delmap_t *));
                if (!cdms) { st = VX_ERR_OOM; goto unlock_fail; }
                for (uint32_t c = 0; c < ce->nchunks; ++c) {
                    if (ce->chunk_delmaps && ce->chunk_delmaps[c]) {
                        cdms[c] = (vx_delmap_t *)vx_owner_retain(&ce->chunk_delmaps[c]->hdr);
                    }
                }
            }

            vx_dirty_del_snap_t *ds = &out->dirty_dels[out->n_dirty_dels];
            ds->table_id      = ts->table_id;
            ds->segment_id    = ce->meta.segment_id;
            ds->new_del_gen   = ce->meta.del_gen + 1ULL;
            ds->nrows         = ce->meta.nrows;
            ds->nchunks       = ce->nchunks;
            ds->chunk_delmaps = cdms;
            out->n_dirty_dels++;
        }
    }

    pthread_mutex_unlock(&db->write_mu);
    return VX_OK;

unlock_fail:
    pthread_mutex_unlock(&db->write_mu);
    return st; /* caller vx_flusher_run_once() frees partial batch */
}

static void vx_man_table_defs_free(vx_man_table_def_t *defs, uint32_t n) {
    if (!defs) return;
    for (uint32_t i = 0; i < n; ++i) {
        free(defs[i].name);
        if (defs[i].cols) {
            for (uint32_t c = 0; c < defs[i].ncols; ++c) free(defs[i].cols[c].name);
            free(defs[i].cols);
        }
        vx_man_index_defs_free(defs[i].indexes, defs[i].n_indexes);
    }
    free(defs);
}

static bool vx_cat_has_table_id(const vx_catalog_t *cat, uint32_t table_id) {
    if (!cat) return false;
    for (uint32_t i = 0; i < cat->n_tables; ++i) {
        if (cat->tables[i]->table_id == table_id) return true;
    }
    return false;
}

static vx_status_t vx_db_build_manifest_tables_locked(vx_db_t *db,
                                                     vx_man_table_def_t **out_tables,
                                                     uint32_t *out_ntables,
                                                     bool *out_changed) {
    *out_tables  = NULL;
    *out_ntables = 0u;
    if (out_changed) *out_changed = false;

    const vx_manifest_t *man = &db->manifest;
    pthread_mutex_lock(&db->write_mu);
    vx_catalog_t *cat = atomic_load_explicit(&db->published_cat, memory_order_relaxed);
    if (!cat) {
        pthread_mutex_unlock(&db->write_mu);
        return VX_OK;
    }

    uint32_t            nt   = cat->n_tables;
    vx_man_table_def_t *tabs = NULL;
    if (nt > 0u) {
        tabs = (vx_man_table_def_t *)calloc(nt, sizeof(*tabs));
        if (!tabs) {
            pthread_mutex_unlock(&db->write_mu);
            return VX_ERR_OOM;
        }
    }

    bool changed = (nt != man->ntables);
    for (uint32_t i = 0; i < nt; ++i) {
        const vx_table_state_t   *ts       = cat->tables[i];
        vx_man_table_def_t       *dt       = &tabs[i];
        const vx_man_table_def_t *existing = NULL;

        for (uint32_t k = 0; k < man->ntables; ++k) {
            if (man->tables[k].table_id == ts->table_id) {
                existing = &man->tables[k];
                break;
            }
        }
        if (!existing || existing->n_indexes != ts->n_indexes || existing->ncols != ts->ncols) {
            changed = true;
        }

        const char *tname = (ts->name && ts->name[0])
                                ? ts->name
                                : (existing && existing->name ? existing->name : "table");
        dt->table_id   = ts->table_id;
        dt->pk_col_idx = ts->pk_col_idx;
        dt->ncols      = ts->ncols;
        dt->name       = vx_db_strdup(tname);
        if (!dt->name) goto fail;

        if (ts->ncols > 0u) {
            dt->cols = (vx_man_col_def_t *)calloc(ts->ncols, sizeof(vx_man_col_def_t));
            if (!dt->cols) goto fail;
            for (uint32_t c = 0; c < ts->ncols; ++c) {
                const char *cname = (ts->col_names && ts->col_names[c])
                                        ? ts->col_names[c]
                                        : ((existing && c < existing->ncols && existing->cols[c].name)
                                               ? existing->cols[c].name
                                               : "col");
                dt->cols[c].col_id   = c;
                dt->cols[c].type     = ts->col_types ? ts->col_types[c] : VX_TYPE_I64;
                dt->cols[c].nullable = (existing && c < existing->ncols)
                                           ? existing->cols[c].nullable : 1u;
                dt->cols[c].name     = vx_db_strdup(cname);
                if (!dt->cols[c].name) goto fail;
            }
        }
        if (ts->n_indexes > 0u) {
            if (vx_man_index_defs_clone(ts->indexes, ts->n_indexes, &dt->indexes) != VX_OK) {
                goto fail;
            }
            dt->n_indexes = ts->n_indexes;
        }
    }

    pthread_mutex_unlock(&db->write_mu);
    *out_tables  = tabs;
    *out_ntables = nt;
    if (out_changed) *out_changed = changed;
    return VX_OK;

fail:
    pthread_mutex_unlock(&db->write_mu);
    vx_man_table_defs_free(tabs, nt);
    return VX_ERR_OOM;
}

/* Hook 2: Update in-memory vx_manifest_t & publish atomically (called under manifest_mu) */
static vx_status_t vx_db_commit_flush_manifest(void *db_ctx, const vx_flush_batch_t *batch,
                                               const vx_man_seg_t *new_segs, uint32_t n_new) {
    vx_db_t       *db  = (vx_db_t *)db_ctx;
    vx_manifest_t *man = &db->manifest;

    vx_man_table_def_t *new_tables  = NULL;
    uint32_t            new_ntables = 0u;
    vx_status_t st = vx_db_build_manifest_tables_locked(db, &new_tables, &new_ntables, NULL);
    if (st != VX_OK) return st;

    const uint32_t old_n   = man->nsegments;
    const uint32_t next_n  = old_n + n_new;
    vx_man_seg_t  *updated = NULL;

    if (next_n > 0u) {
        updated = (vx_man_seg_t *)malloc((size_t)next_n * sizeof(*updated));
        if (!updated) {
            vx_man_table_defs_free(new_tables, new_ntables);
            return VX_ERR_OOM;
        }
        if (old_n > 0u) memcpy(updated, man->segments, (size_t)old_n * sizeof(*updated));
        if (n_new > 0u) memcpy(updated + old_n, new_segs, (size_t)n_new * sizeof(*updated));
    }

    /* Apply persisted .del generation updates */
    for (uint32_t d = 0; d < batch->n_dirty_dels; ++d) {
        const vx_dirty_del_snap_t *ds = &batch->dirty_dels[d];
        for (uint32_t i = 0; i < next_n; ++i) {
            if (updated[i].segment_id == ds->segment_id) {
                updated[i].del_gen   = ds->new_del_gen;
                updated[i].live_rows = ds->live_rows;
                break;
            }
        }
    }

    /* Drop segment refs for any tables dropped before flush */
    uint32_t live_segs = 0u;
    pthread_mutex_lock(&db->write_mu);
    const vx_catalog_t *cur_cat = atomic_load_explicit(&db->published_cat, memory_order_relaxed);
    for (uint32_t i = 0; i < next_n; ++i) {
        if (!cur_cat || vx_cat_has_table_id(cur_cat, updated[i].table_id)) {
            updated[live_segs++] = updated[i];
        }
    }
    pthread_mutex_unlock(&db->write_mu);

    vx_man_seg_t       *saved_segs    = man->segments;
    uint32_t            saved_n       = man->nsegments;
    uint64_t            saved_cp_lsn  = man->checkpoint_lsn;
    vx_man_table_def_t *saved_tables  = man->tables;
    uint32_t            saved_ntables = man->ntables;

    man->segments  = updated;
    man->nsegments = live_segs;
    man->tables    = new_tables;
    man->ntables   = new_ntables;
    if (batch->flush_lsn > man->checkpoint_lsn) man->checkpoint_lsn = batch->flush_lsn;

    st = vx_manifest_publish(db->dir_path, man);
    if (st != VX_OK) {
        man->segments       = saved_segs;
        man->nsegments      = saved_n;
        man->checkpoint_lsn = saved_cp_lsn;
        man->tables         = saved_tables;
        man->ntables        = saved_ntables;
        free(updated);
        vx_man_table_defs_free(new_tables, new_ntables);
        return st;
    }

    free(saved_segs);
    vx_man_table_defs_free(saved_tables, saved_ntables);
    return VX_OK;
}

/* Helper: checks if chunk_id was part of table's flushed snapshot */
static bool vx_chunk_was_flushed(const vx_flush_table_snap_t *ts, uint64_t chunk_id,
                                 const vx_delmap_t **out_snap_dm) {
    for (uint32_t i = 0; i < ts->nchunks; ++i) {
        if (ts->chunks[i]->chunk_id == chunk_id) {
            if (out_snap_dm) *out_snap_dm = ts->delmaps[i];
            return true;
        }
    }
    return false;
}

/* Transfers any concurrent deletes on flushed hot chunks onto the new L0 cold segment. */
static vx_status_t vx_flush_catchup_hot_deletes(const vx_flush_table_snap_t *ts,
                                                const vx_table_state_t *cur_tbl,
                                                vx_cold_seg_entry_t *new_ce, uint64_t cur_lsn) {
    uint32_t new_row_cursor = 0u;
    for (uint32_t i = 0; i < ts->nchunks; ++i) {
        const vx_chunk_t  *snap_ch = ts->chunks[i];
        const vx_delmap_t *snap_dm = ts->delmaps[i];

        /* Locate current live delmap for this exact chunk_id in cur_tbl */
        const vx_delmap_t *cur_dm = NULL;
        for (uint32_t h = 0; h < cur_tbl->n_hot; ++h) {
            if (cur_tbl->hot[h].chunk->chunk_id == snap_ch->chunk_id) {
                cur_dm = cur_tbl->hot[h].delmap;
                break;
            }
        }

        const bool changed = (cur_dm && (!snap_dm || cur_dm->generation != snap_dm->generation));
        for (uint32_t r = 0; r < snap_ch->nrows; ++r) {
            bool was_del = snap_dm && (((snap_dm->bits[r >> 6] >> (r & 63u)) & 1ULL) != 0ULL);
            if (was_del) continue; /* not emitted into new_seg */

            if (changed && (((cur_dm->bits[r >> 6] >> (r & 63u)) & 1ULL) != 0ULL)) {
                uint32_t nk = new_row_cursor >> 12;
                uint32_t nr = new_row_cursor & (VX_BATCH_CAP - 1u);
                if (nk < new_ce->nchunks) {
                    if (!new_ce->chunk_delmaps[nk]) {
                        uint32_t cr = ((uint64_t)(nk + 1u) * VX_BATCH_CAP <= new_ce->meta.nrows)
                                          ? VX_BATCH_CAP : (new_ce->meta.nrows - nk * VX_BATCH_CAP);
                        new_ce->chunk_delmaps[nk] = vx_delmap_create(cr);
                        if (!new_ce->chunk_delmaps[nk]) return VX_ERR_OOM;
                    }
                    uint64_t mask = 1ULL << (nr & 63u);
                    if ((new_ce->chunk_delmaps[nk]->bits[nr >> 6] & mask) == 0ULL) {
                        new_ce->chunk_delmaps[nk]->bits[nr >> 6] |= mask;
                        new_ce->chunk_delmaps[nk]->live_count--;
                        if (new_ce->meta.live_rows > 0u) new_ce->meta.live_rows--;
                        new_ce->dirty_lsn = cur_lsn;
                    }
                }
            }
            new_row_cursor++;
        }
    }
    return VX_OK;
}

/* Hook 3: Swap flushed Hot chunks for Cold L0 vx_seg_t + .idx via EBR (keeps commit_seq unchanged!) */
static vx_status_t vx_db_swap_flush_catalog(void *db_ctx, const vx_flush_batch_t *batch,
                                            const vx_seg_bundle_t *new_bundles, uint32_t n_new,
                                            size_t *out_freed_hot_bytes) {
    vx_db_t *db = (vx_db_t *)db_ctx;
    if (out_freed_hot_bytes) *out_freed_hot_bytes = 0u;

    pthread_mutex_lock(&db->write_mu);
    vx_catalog_t *cur = atomic_load_explicit(&db->published_cat, memory_order_relaxed);
    vx_catalog_t *nxt = vx_catalog_clone_shallow(cur, cur->commit_seq);
    if (!nxt) { pthread_mutex_unlock(&db->write_mu); return VX_ERR_OOM; }

    size_t      freed_hot = 0u;
    vx_status_t st        = VX_OK;

    /* 1. Replace flushed Hot chunks with new Cold L0 segments */
    for (uint32_t t = 0; st == VX_OK && t < batch->n_tables; ++t) {
        const vx_flush_table_snap_t *ts    = &batch->tables[t];
        uint32_t                     tidx  = 0u;
        vx_table_state_t            *old_t = vx_catalog_find_table(nxt, ts->table_id, &tidx);
        if (!old_t) continue; /* table was concurrently dropped */

        /* Locate matching newly opened L0 bundle for this table (if live rows > 0) */
        const vx_seg_bundle_t *add_bundle = NULL;
        vx_seg_t              *add_seg    = NULL;
        for (uint32_t i = 0; i < n_new; ++i) {
            if (new_bundles[i].seg && new_bundles[i].seg->file_hdr->table_id == ts->table_id) {
                add_bundle = &new_bundles[i];
                add_seg    = add_bundle->seg;
                break;
            }
        }

        vx_table_state_t *nt = vx_table_state_clone(old_t, add_seg ? 1u : 0u);
        if (!nt) { st = VX_ERR_OOM; break; }

        /* Drop only exact flushed chunk_ids; retain any chunks appended concurrently */
        uint32_t keep = 0u;
        for (uint32_t h = 0; h < nt->n_hot; ++h) {
            if (vx_chunk_was_flushed(ts, nt->hot[h].chunk->chunk_id, NULL)) {
                freed_hot += nt->hot[h].hot_bytes;
                vx_owner_release(&nt->hot[h].chunk->hdr);
                if (nt->hot[h].delmap) vx_owner_release(&nt->hot[h].delmap->hdr);
            } else {
                nt->hot[keep++] = nt->hot[h];
            }
        }
        nt->n_hot = keep;

        /* Rebuild hot_pk_idx strictly over remaining live hot chunks */
        if (nt->pk_col_idx != UINT32_MAX) {
            vx_owner_t *rebuilt_pk = NULL;
            st = vx_rhmap_rebuild_from_hot(nt->hot, nt->n_hot, nt->pk_col_idx, &rebuilt_pk);
            if (st != VX_OK) { vx_owner_release(&nt->hdr); break; }
            if (nt->hot_pk_idx) vx_owner_release(nt->hot_pk_idx);
            nt->hot_pk_idx = rebuilt_pk;
        }

        /* Prepend new L0 segment at index 0 (newest-to-oldest lookup invariant) */
        if (add_seg) {
            if (nt->n_cold > 0u) {
                memmove(&nt->cold[1], &nt->cold[0],
                        (size_t)nt->n_cold * sizeof(vx_cold_seg_entry_t));
            }
            vx_cold_seg_entry_t *ce = &nt->cold[0];
            memset(ce, 0, sizeof(*ce));
            ce->meta = (vx_man_seg_t){
                .segment_id = add_seg->file_hdr->segment_id,
                .del_gen    = 0ULL,
                .lsn_max    = add_seg->file_hdr->lsn_max,
                .file_bytes = add_seg->footer->file_bytes,
                .min_pk     = add_seg->file_hdr->min_pk,
                .max_pk     = add_seg->file_hdr->max_pk,
                .table_id   = ts->table_id,
                .nrows      = (uint32_t)add_seg->file_hdr->nrows,
                .live_rows  = (uint32_t)add_seg->file_hdr->nrows,
                .level      = 0u,
                .flags      = (uint16_t)add_seg->file_hdr->flags
            };
            ce->seg     = (vx_seg_t *)vx_owner_retain(&add_seg->hdr);
            ce->nchunks = add_seg->nchunks;
            nt->n_cold++;
            if (ce->nchunks > 0u) {
                ce->chunk_delmaps = (vx_delmap_t **)calloc(ce->nchunks, sizeof(vx_delmap_t *));
                if (!ce->chunk_delmaps) {
                    vx_owner_release(&nt->hdr);
                    st = VX_ERR_OOM;
                    break;
                }
            }
            st = vx_attach_bundle_idxs(add_bundle, ce);
            if (st != VX_OK) { vx_owner_release(&nt->hdr); break; }

            st = vx_flush_catchup_hot_deletes(ts, old_t, ce, db->lsn);
            if (st != VX_OK) { vx_owner_release(&nt->hdr); break; }
        }

        vx_owner_release(&nxt->tables[tidx]->hdr);
        nxt->tables[tidx] = nt;
    }

    /* 2. Advance del_gen and clear dirty_lsn on cold segments whose deletes were persisted */
    for (uint32_t d = 0; st == VX_OK && d < batch->n_dirty_dels; ++d) {
        const vx_dirty_del_snap_t *ds    = &batch->dirty_dels[d];
        uint32_t                   tidx  = 0u;
        vx_table_state_t          *old_t = vx_catalog_find_table(nxt, ds->table_id, &tidx);
        if (!old_t) continue;

        /* Clone table only if not already privately owned by nxt */
        vx_table_state_t *nt = (old_t == cur->tables[tidx])
                                   ? vx_table_state_clone(old_t, 0u) : old_t;
        if (!nt) { st = VX_ERR_OOM; break; }

        for (uint32_t s = 0; s < nt->n_cold; ++s) {
            if (nt->cold[s].meta.segment_id == ds->segment_id) {
                uint64_t old_gen = nt->cold[s].meta.del_gen;
                nt->cold[s].meta.del_gen = ds->new_del_gen;
                /* Clear dirty_lsn only if no newer deletes landed after flush_lsn */
                if (nt->cold[s].dirty_lsn <= batch->flush_lsn) {
                    nt->cold[s].dirty_lsn      = 0ULL;
                    nt->cold[s].meta.live_rows = ds->live_rows;
                }
                /* Best-effort unlink of superseded .del sidecar (in-memory delmaps are heap) */
                if (old_gen > 0ULL) {
                    char old_del[PATH_MAX];
                    if (vx_del_format_path(db->dir_path, ds->segment_id, old_gen,
                                           old_del, sizeof(old_del)) == VX_OK) {
                        (void)vx_unlink(old_del);
                    }
                }
                break;
            }
        }
        if (nt != old_t) {
            vx_owner_release(&nxt->tables[tidx]->hdr);
            nxt->tables[tidx] = nt;
        }
    }

    if (st == VX_OK) {
        vx_db_swap_root_locked(db, nxt);
        if (out_freed_hot_bytes) *out_freed_hot_bytes = freed_hot;
    } else {
        vx_owner_release(&nxt->hdr);
    }

    pthread_mutex_unlock(&db->write_mu);
    if (st == VX_OK) vx_compactor_kick(&db->compactor);
    return st;
}

/* Hook 4: Unlink obsolete sealed WAL files <= checkpoint_lsn */
static vx_status_t vx_db_truncate_wal(void *db_ctx, uint64_t checkpoint_lsn) {
    vx_db_t *db = (vx_db_t *)db_ctx;
    return vx_wal_mgr_prune(db->wal, checkpoint_lsn, NULL);
}

/* Hook 5: Select leveled compaction victims (tombstone >= 25% OR >= 4 L0 segments) */
static vx_status_t vx_db_plan_compaction(void *db_ctx, vx_compact_plan_t *out_plan,
                                         bool *out_found) {
    vx_db_t *db = (vx_db_t *)db_ctx;
    *out_found  = false;
    memset(out_plan, 0, sizeof(*out_plan));

    vx_catalog_t *cat = vx_db_acquire_catalog(db);
    if (!cat) return VX_OK;

    vx_status_t st = VX_OK;
    for (uint32_t ti = 0; ti < cat->n_tables && !(*out_found); ++ti) {
        const vx_table_state_t *ts = cat->tables[ti];
        if (ts->n_cold == 0u) continue;

        /* Priority 1: >= VX_COMPACT_L0_TRIGGER L0 segments -> merge into L1 */
        uint32_t l0_cnt = 0u;
        for (uint32_t s = 0; s < ts->n_cold; ++s) {
            if (ts->cold[s].meta.level == 0u) l0_cnt++;
        }
        bool     pick_l0     = (l0_cnt >= VX_COMPACT_L0_TRIGGER);
        uint32_t single_tomb = UINT32_MAX;

        /* Priority 2: any cold segment with tombstone ratio >= 25% */
        if (!pick_l0) {
            for (uint32_t s = 0; s < ts->n_cold; ++s) {
                uint32_t nr = ts->cold[s].meta.nrows;
                uint32_t lv = ts->cold[s].meta.live_rows;
                if (nr > 0u &&
                    ((uint64_t)(nr - lv) * 100ULL >= (uint64_t)nr * VX_COMPACT_TOMBSTONE_PCT)) {
                    single_tomb = s;
                    break;
                }
            }
            if (single_tomb == UINT32_MAX) continue;
        }

        uint32_t nv = pick_l0 ? l0_cnt : 1u;
        out_plan->victims = (vx_compact_victim_t *)calloc(nv, sizeof(*out_plan->victims));
        if (!out_plan->victims) { st = VX_ERR_OOM; break; }

        if (ts->ncols > 0u) {
            out_plan->owned_col_types = (vx_type_t *)malloc((size_t)ts->ncols * sizeof(vx_type_t));
            if (!out_plan->owned_col_types) { st = VX_ERR_OOM; break; }
            memcpy(out_plan->owned_col_types, ts->col_types, (size_t)ts->ncols * sizeof(vx_type_t));
            out_plan->col_types = out_plan->owned_col_types;
        }
        if (ts->n_indexes > 0u) {
            st = vx_idx_specs_clone_from_man(ts->indexes, ts->n_indexes, &out_plan->idx_specs);
            if (st != VX_OK) break;
            out_plan->n_idx_specs = ts->n_indexes;
        }

        out_plan->table_id     = ts->table_id;
        out_plan->ncols        = ts->ncols;
        out_plan->pk_col_idx   = ts->pk_col_idx;
        out_plan->target_level = pick_l0 ? 1u : ts->cold[single_tomb].meta.level;

        uint32_t v = 0u;
        for (uint32_t s = 0; s < ts->n_cold; ++s) {
            if (pick_l0 ? (ts->cold[s].meta.level != 0u) : (s != single_tomb)) continue;
            const vx_cold_seg_entry_t *ce = &ts->cold[s];
            vx_compact_victim_t       *cv = &out_plan->victims[v];
            cv->meta = ce->meta;
            cv->seg  = (vx_seg_t *)vx_owner_retain(&ce->seg->hdr);
            v++;
            out_plan->nvictims = v;

            if (ce->nchunks > 0u) {
                cv->snap_delmaps = (vx_delmap_t **)calloc(ce->nchunks, sizeof(vx_delmap_t *));
                if (!cv->snap_delmaps) { st = VX_ERR_OOM; break; }
                for (uint32_t k = 0; k < ce->nchunks; ++k) {
                    if (ce->chunk_delmaps && ce->chunk_delmaps[k]) {
                        cv->snap_delmaps[k] =
                            (vx_delmap_t *)vx_owner_retain(&ce->chunk_delmaps[k]->hdr);
                    }
                }
            }
        }

        if (st == VX_OK && out_plan->nvictims > 0u) *out_found = true;
    }

    vx_owner_release(&cat->hdr);
    return st;
}

static bool vx_seg_is_victim(const vx_compact_plan_t *plan, uint64_t seg_id) {
    for (uint32_t v = 0; v < plan->nvictims; ++v) {
        if (plan->victims[v].meta.segment_id == seg_id) return true;
    }
    return false;
}

/* Hook 6: Swap victim segments for compacted segment in MANIFEST (called under manifest_mu) */
static vx_status_t vx_db_commit_compact_manifest(void *db_ctx, const vx_compact_plan_t *plan,
                                                 const vx_man_seg_t *new_meta) {
    vx_db_t       *db  = (vx_db_t *)db_ctx;
    vx_manifest_t *man = &db->manifest;

    uint32_t      max_n   = man->nsegments + (new_meta ? 1u : 0u);
    vx_man_seg_t *updated = max_n ? (vx_man_seg_t *)malloc((size_t)max_n * sizeof(*updated)) : NULL;
    if (max_n && !updated) return VX_ERR_OOM;

    uint32_t out_n = 0u;
    for (uint32_t i = 0; i < man->nsegments; ++i) {
        if (!vx_seg_is_victim(plan, man->segments[i].segment_id)) {
            updated[out_n++] = man->segments[i];
        }
    }
    if (new_meta) updated[out_n++] = *new_meta;

    vx_man_seg_t *saved_segs = man->segments;
    uint32_t      saved_n    = man->nsegments;
    man->segments  = updated;
    man->nsegments = out_n;

    vx_status_t st = vx_manifest_publish(db->dir_path, man);
    if (st != VX_OK) {
        man->segments  = saved_segs;
        man->nsegments = saved_n;
        free(updated);
        return st;
    }
    free(saved_segs);
    return VX_OK;
}

/* Hook 7: XOR catch-up concurrent deletes onto new_delmaps & EBR swap (under manifest_mu) */
static vx_status_t vx_db_swap_compact_catalog(void *db_ctx, const vx_compact_plan_t *plan,
                                              const vx_seg_bundle_t *new_bundle,
                                              const vx_man_seg_t *new_meta,
                                              vx_delmap_t **new_delmaps,
                                              uint64_t *out_caught_up_lsn) {
    vx_db_t  *db      = (vx_db_t *)db_ctx;
    vx_seg_t *new_seg = new_bundle ? new_bundle->seg : NULL;
    if (out_caught_up_lsn) *out_caught_up_lsn = 0ULL;

    pthread_mutex_lock(&db->write_mu);
    vx_catalog_t     *cur   = atomic_load_explicit(&db->published_cat, memory_order_relaxed);
    uint32_t          tidx  = 0u;
    vx_table_state_t *old_t = vx_catalog_find_table(cur, plan->table_id, &tidx);
    if (!old_t) {
        pthread_mutex_unlock(&db->write_mu);
        return VX_OK; /* table dropped concurrently */
    }

    vx_catalog_t     *nxt = vx_catalog_clone_shallow(cur, cur->commit_seq);
    vx_table_state_t *nt  = nxt ? vx_table_state_clone(old_t, new_seg ? 1u : 0u) : NULL;
    if (!nxt || !nt) {
        if (nt)  vx_owner_release(&nt->hdr);
        if (nxt) vx_owner_release(&nxt->hdr);
        pthread_mutex_unlock(&db->write_mu);
        return VX_ERR_OOM;
    }

    uint32_t    new_live  = new_meta ? new_meta->live_rows : 0u;
    uint64_t    dirty_lsn = 0ULL;
    vx_status_t st        = VX_OK;

    /* Transfer concurrent deletes that landed on victim segments during compaction merge */
    if (new_seg && new_meta) {
        for (uint32_t v = 0; st == VX_OK && v < plan->nvictims; ++v) {
            const vx_compact_victim_t *cv = &plan->victims[v];
            for (uint32_t s = 0; s < old_t->n_cold; ++s) {
                if (old_t->cold[s].meta.segment_id == cv->meta.segment_id) {
                    uint32_t before = new_live;
                    st = vx_compact_catchup_deletes(
                        cv, (const vx_delmap_t *const *)old_t->cold[s].chunk_delmaps,
                        new_meta->nrows, new_seg->nchunks, new_delmaps, &new_live);
                    if (st == VX_OK && new_live < before) dirty_lsn = db->lsn;
                    break;
                }
            }
        }
    }

    if (st != VX_OK) {
        vx_owner_release(&nt->hdr);
        vx_owner_release(&nxt->hdr);
        pthread_mutex_unlock(&db->write_mu);
        return st;
    }

    /* Strip retired victims (unlinking their old .del sidecars and marking .idx for unlink) */
    uint32_t keep = 0u;
    for (uint32_t s = 0; s < nt->n_cold; ++s) {
        if (vx_seg_is_victim(plan, nt->cold[s].meta.segment_id)) {
            if (nt->cold[s].meta.del_gen > 0ULL) {
                char dp[PATH_MAX];
                if (vx_del_format_path(db->dir_path, nt->cold[s].meta.segment_id,
                                       nt->cold[s].meta.del_gen, dp, sizeof(dp)) == VX_OK) {
                    (void)vx_unlink(dp);
                }
            }
            for (uint32_t i = 0; i < nt->cold[s].n_sec_idxs; ++i) {
                if (nt->cold[s].sec_idxs && nt->cold[s].sec_idxs[i]) {
                    atomic_store_explicit(&nt->cold[s].sec_idxs[i]->unlink_on_destroy, true,
                                          memory_order_release);
                }
            }
            vx_cold_entry_release(&nt->cold[s]);
        } else {
            nt->cold[keep++] = nt->cold[s];
        }
    }
    nt->n_cold = keep;

    /* Insert compacted segment preserving ascending level and newest-first within each level */
    if (new_seg && new_meta) {
        uint32_t insert_pos = nt->n_cold;
        for (uint32_t s = 0; s < nt->n_cold; ++s) {
            if (nt->cold[s].meta.level >= new_meta->level) {
                insert_pos = s;
                break;
            }
        }
        if (insert_pos < nt->n_cold) {
            memmove(&nt->cold[insert_pos + 1u], &nt->cold[insert_pos],
                    (size_t)(nt->n_cold - insert_pos) * sizeof(vx_cold_seg_entry_t));
        }
        nt->n_cold++;
        vx_cold_seg_entry_t *ce = &nt->cold[insert_pos];
        memset(ce, 0, sizeof(*ce));
        ce->meta           = *new_meta;
        ce->meta.live_rows = new_live;
        ce->seg            = (vx_seg_t *)vx_owner_retain(&new_seg->hdr);
        st = vx_attach_bundle_idxs(new_bundle, ce);
        if (st != VX_OK) {
            vx_owner_release(&nt->hdr);
            vx_owner_release(&nxt->hdr);
            pthread_mutex_unlock(&db->write_mu);
            return st;
        }
        ce->chunk_delmaps  = new_delmaps;
        ce->nchunks        = new_seg->nchunks;
        ce->dirty_lsn      = dirty_lsn;
    }

    vx_owner_release(&nxt->tables[tidx]->hdr);
    nxt->tables[tidx] = nt;
    vx_db_swap_root_locked(db, nxt);

    if (out_caught_up_lsn) *out_caught_up_lsn = dirty_lsn;
    pthread_mutex_unlock(&db->write_mu);
    return VX_OK;
}

/* ============================================================================
 * 4. M17 ACID Transaction Hooks (vx_tx_db_ops_t)
 * ============================================================================ */
static void vx_db_tx_drain_wmesh(void *db_ctx) {
    vx_wmesh_drain((vx_db_t *)db_ctx);
}

static vx_owner_t *vx_db_tx_acquire_snapshot(void *db_ctx, uint64_t *out_commit_seq) {
    vx_catalog_t *cat = vx_db_acquire_catalog((vx_db_t *)db_ctx);
    if (!cat) return NULL;
    if (out_commit_seq) *out_commit_seq = cat->commit_seq;
    return &cat->hdr;
}

static vx_status_t vx_db_tx_apply_cow_op(void *db_ctx, vx_owner_t *in_cat,
                                         uint32_t op_type, const uint8_t *payload,
                                         uint32_t payload_len, vx_owner_t **out_next_cat,
                                         uint64_t *out_table_bit, size_t *out_hot_added) {
    vx_catalog_t *next = NULL;
    vx_status_t   st   = vx_exec_apply_cow_mutation((vx_db_t *)db_ctx, (vx_catalog_t *)in_cat,
                                                    op_type, payload, payload_len,
                                                    &next, out_table_bit, out_hot_added);
    if (st == VX_OK) *out_next_cat = &next->hdr;
    return st;
}

static vx_status_t vx_db_tx_reserve_hot(void *db_ctx, size_t add_bytes) {
    return vx_flusher_reserve_hot(&((vx_db_t *)db_ctx)->flusher, add_bytes);
}

static void vx_db_tx_release_hot(void *db_ctx, size_t sub_bytes) {
    vx_flusher_release_hot(&((vx_db_t *)db_ctx)->flusher, sub_bytes);
}

static vx_owner_t *vx_db_tx_current_published(void *db_ctx, uint64_t *out_commit_seq) {
    /* Caller holds db->write_mu */
    vx_db_t      *db  = (vx_db_t *)db_ctx;
    vx_catalog_t *cat = atomic_load_explicit(&db->published_cat, memory_order_relaxed);
    if (out_commit_seq) *out_commit_seq = db->commit_seq;
    return cat ? &cat->hdr : NULL;
}

static bool vx_db_tx_has_write_conflict(void *db_ctx, uint64_t base_commit_seq,
                                        uint64_t read_mask, uint64_t write_mask) {
    /* Caller holds db->write_mu */
    vx_db_t *db = (vx_db_t *)db_ctx;
    if (db->commit_seq <= base_commit_seq) return false;
    if (db->commit_seq - base_commit_seq > VX_COMMIT_HIST_CAP) return true; /* ring wrapped */

    const uint64_t interest = read_mask | write_mask;
    for (uint64_t seq = base_commit_seq + 1ULL; seq <= db->commit_seq; ++seq) {
        const vx_commit_hist_entry_t *e = &db->commit_hist[seq & (VX_COMMIT_HIST_CAP - 1u)];
        if (e->commit_seq == seq && (e->write_mask & interest) != 0ULL) {
            return true;
        }
    }
    return false;
}

static uint64_t vx_db_tx_next_lsn(void *db_ctx) {
    /* Caller holds db->write_mu; returns prospective next LSN (committed inside publish_ebr) */
    return ((vx_db_t *)db_ctx)->lsn + 1ULL;
}

static void vx_db_tx_publish_ebr(void *db_ctx, vx_owner_t *new_cat_own,
                                 uint64_t new_lsn, uint64_t write_mask) {
    /* Caller holds db->write_mu; takes ownership of 1 ref on new_cat_own */
    vx_db_t      *db      = (vx_db_t *)db_ctx;
    vx_catalog_t *new_cat = (vx_catalog_t *)new_cat_own;

    db->lsn = new_lsn;
    db->commit_seq++;
    new_cat->commit_seq = db->commit_seq;

    vx_commit_hist_entry_t *e = &db->commit_hist[db->commit_seq & (VX_COMMIT_HIST_CAP - 1u)];
    e->commit_seq             = db->commit_seq;
    e->write_mask             = write_mask;

    vx_db_swap_root_locked(db, new_cat);
}

/* ============================================================================
 * 5. Database Open (Recovery), Checkpoint, Transactions, Stats & Close
 * ============================================================================ */
static vx_status_t vx_db_build_initial_catalog(vx_db_t *db) {
    const vx_manifest_t *man = &db->manifest;
    vx_catalog_t        *cat = (vx_catalog_t *)calloc(1u, sizeof(*cat));
    if (!cat) return VX_ERR_OOM;
    vx_owner_init(&cat->hdr, VX_OWN_CATALOG, vx_catalog_destroy);

    if (man->ntables > 0u) {
        cat->tables = (vx_table_state_t **)calloc(man->ntables, sizeof(*cat->tables));
        if (!cat->tables) { vx_owner_release(&cat->hdr); return VX_ERR_OOM; }
        cat->n_tables = man->ntables;
    }

    for (uint32_t t = 0; t < man->ntables; ++t) {
        const vx_man_table_def_t *td = &man->tables[t];
        vx_table_state_t         *ts = (vx_table_state_t *)calloc(1u, sizeof(*ts));
        if (!ts) { vx_owner_release(&cat->hdr); return VX_ERR_OOM; }
        vx_owner_init(&ts->hdr, VX_OWN_TABLE, vx_table_state_destroy);
        cat->tables[t] = ts;

        ts->table_id   = td->table_id;
        ts->ncols      = td->ncols;
        ts->pk_col_idx = td->pk_col_idx;
        ts->name       = vx_db_strdup(td->name);
        if (td->name && !ts->name) {
            vx_owner_release(&cat->hdr);
            return VX_ERR_OOM;
        }
        if (td->ncols > 0u) {
            ts->col_types = (vx_type_t *)malloc((size_t)td->ncols * sizeof(vx_type_t));
            ts->col_names = (char **)calloc(td->ncols, sizeof(char *));
            if (!ts->col_types || !ts->col_names) {
                vx_owner_release(&cat->hdr);
                return VX_ERR_OOM;
            }
            for (uint32_t c = 0; c < td->ncols; ++c) {
                ts->col_types[c] = td->cols[c].type;
                ts->col_names[c] = vx_db_strdup(td->cols[c].name);
                if (td->cols[c].name && !ts->col_names[c]) {
                    vx_owner_release(&cat->hdr);
                    return VX_ERR_OOM;
                }
            }
        }
        if (td->n_indexes > 0u) {
            if (vx_man_index_defs_clone(td->indexes, td->n_indexes, &ts->indexes) != VX_OK) {
                vx_owner_release(&cat->hdr);
                return VX_ERR_OOM;
            }
            ts->n_indexes = td->n_indexes;
        }

        /* Count cold segments belonging to this table */
        uint32_t nseg = 0u;
        for (uint32_t s = 0; s < man->nsegments; ++s) {
            if (man->segments[s].table_id == td->table_id) nseg++;
        }
        if (nseg > 0u) {
            ts->cold = (vx_cold_seg_entry_t *)calloc(nseg, sizeof(*ts->cold));
            if (!ts->cold) { vx_owner_release(&cat->hdr); return VX_ERR_OOM; }
        }
    }

    /* Mount active .vx segments and versioned .del sidecars BEFORE orphan sweep */
    for (uint32_t s = 0; s < man->nsegments; ++s) {
        const vx_man_seg_t *ms = &man->segments[s];
        vx_table_state_t   *ts = vx_catalog_find_table(cat, ms->table_id, NULL);
        if (!ts) { vx_owner_release(&cat->hdr); return VX_ERR_CORRUPT; }

        char        spath[PATH_MAX];
        vx_status_t st = vx_seg_format_path(db->dir_path, ms->segment_id, spath, sizeof(spath));
        if (st != VX_OK) { vx_owner_release(&cat->hdr); return st; }

        vx_seg_t *seg = NULL;
        st = vx_seg_open(spath, &seg);
        if (st != VX_OK) { vx_owner_release(&cat->hdr); return st; }

        if (seg->file_hdr->table_id != ms->table_id ||
            seg->file_hdr->segment_id != ms->segment_id ||
            seg->file_hdr->nrows != ms->nrows ||
            seg->footer->file_bytes != ms->file_bytes) {
            vx_owner_release(&seg->hdr);
            vx_owner_release(&cat->hdr);
            return VX_ERR_CORRUPT;
        }

        vx_delmap_t **dms = NULL;
        if (ms->del_gen > 0ULL) {
            uint32_t live = 0u;
            st = vx_del_load(db->dir_path, ms->table_id, ms->segment_id, ms->del_gen,
                             ms->nrows, seg->nchunks, &dms, &live);
            if (st != VX_OK || live != ms->live_rows) {
                if (dms) {
                    for (uint32_t k = 0; k < seg->nchunks; ++k) {
                        if (dms[k]) vx_owner_release(&dms[k]->hdr);
                    }
                    free(dms);
                }
                vx_owner_release(&seg->hdr);
                vx_owner_release(&cat->hdr);
                return (st != VX_OK) ? st : VX_ERR_CORRUPT;
            }
        } else if (seg->nchunks > 0u) {
            dms = (vx_delmap_t **)calloc(seg->nchunks, sizeof(vx_delmap_t *));
            if (!dms) {
                vx_owner_release(&seg->hdr);
                vx_owner_release(&cat->hdr);
                return VX_ERR_OOM;
            }
        }

        vx_cold_seg_entry_t *ce = &ts->cold[ts->n_cold++];
        ce->meta          = *ms;
        ce->seg           = seg;
        ce->chunk_delmaps = dms;
        ce->nchunks       = seg->nchunks;

        if (ts->n_indexes > 0u) {
            ce->sec_idxs = (vx_idx_file_t **)calloc(ts->n_indexes, sizeof(vx_idx_file_t *));
            if (!ce->sec_idxs) {
                vx_owner_release(&cat->hdr);
                return VX_ERR_OOM;
            }
            for (uint32_t i = 0; i < ts->n_indexes; ++i) {
                char ipath[PATH_MAX];
                st = vx_idx_format_path(db->dir_path, ms->segment_id,
                                        ts->indexes[i].index_id, ipath, sizeof(ipath));
                if (st == VX_OK) st = vx_idx_open(ipath, &ce->sec_idxs[i]);
                if (st != VX_OK) {
                    vx_owner_release(&cat->hdr);
                    return st;
                }
                ce->n_sec_idxs = i + 1u;
            }
        }
    }

    atomic_init(&db->published_cat, cat);
    return VX_OK;
}

static vx_status_t vx_db_replay_wal_frame(void *apply_ctx, const vx_wal_frame_t *frame) {
    vx_db_t *db = (vx_db_t *)apply_ctx;
    if (frame->op_type == VX_WAL_OP_TX_BATCH) {
        return vx_tx_replay_batch(db, &db->tx_ops, frame);
    }

    vx_catalog_t *cur     = atomic_load_explicit(&db->published_cat, memory_order_relaxed);
    vx_catalog_t *next    = NULL;
    uint64_t      tbit    = 0ULL;
    size_t        hot_add = 0u;
    vx_status_t   st      = vx_exec_apply_cow_mutation(db, cur, frame->op_type,
                                                       frame->payload, frame->payload_len,
                                                       &next, &tbit, &hot_add);
    if (st != VX_OK) return st;

    vx_db_tx_publish_ebr(db, &next->hdr, frame->lsn, tbit);
    return VX_OK;
}

static size_t vx_db_sum_hot_bytes(const vx_catalog_t *cat) {
    if (!cat) return 0u;
    size_t total = 0u;
    for (uint32_t t = 0; t < cat->n_tables; ++t) {
        const vx_table_state_t *ts = cat->tables[t];
        for (uint32_t h = 0; h < ts->n_hot; ++h) {
            total += ts->hot[h].hot_bytes;
        }
    }
    return total;
}

vx_status_t vx_db_open_ex(const char *dir_path, size_t max_memory_bytes,
                          size_t work_mem_bytes, bool wal_sync, vx_db_t **out_db) {
    if (!dir_path || !out_db) return VX_ERR_INVALID;
    *out_db = NULL;

    vx_status_t st = vx_mmap_guard_init();
    if (st != VX_OK) return st;

    vx_db_t *db = (vx_db_t *)calloc(1u, sizeof(*db));
    if (!db) return VX_ERR_OOM;

    db->dir_path         = vx_db_strdup(dir_path);
    db->max_memory_bytes = max_memory_bytes;
    db->work_mem_bytes   = work_mem_bytes ? work_mem_bytes : (64u * 1024u * 1024u);
    db->wal_sync         = wal_sync;
    atomic_init(&db->next_tx_id, 1ULL);
    atomic_init(&db->published_cat, NULL);

    if (!db->dir_path) {
        free(db);
        return VX_ERR_OOM;
    }
    if (pthread_mutex_init(&db->manifest_mu, NULL) != 0) {
        free(db->dir_path);
        free(db);
        return VX_ERR_OOM;
    }
    db->has_manifest_mu = true;
    if (pthread_mutex_init(&db->write_mu, NULL) != 0) {
        pthread_mutex_destroy(&db->manifest_mu);
        free(db->dir_path);
        free(db);
        return VX_ERR_OOM;
    }
    db->has_write_mu = true;

    /* Wire the 7 (+ alloc_seg_id) background flusher/compactor hooks */
    db->bg_ops = (vx_bg_ops_t){
        .alloc_seg_id            = vx_db_alloc_seg_id,
        .snapshot_flush          = vx_db_snapshot_flush,
        .commit_flush_manifest   = vx_db_commit_flush_manifest,
        .swap_flush_catalog      = vx_db_swap_flush_catalog,
        .truncate_wal            = vx_db_truncate_wal,
        .plan_compaction         = vx_db_plan_compaction,
        .commit_compact_manifest = vx_db_commit_compact_manifest,
        .swap_compact_catalog    = vx_db_swap_compact_catalog
    };

    /* Wire the 8 (+ next_lsn) ACID transaction hooks */
    db->tx_ops = (vx_tx_db_ops_t){
        .drain_wmesh        = vx_db_tx_drain_wmesh,
        .acquire_snapshot   = vx_db_tx_acquire_snapshot,
        .apply_cow_op       = vx_db_tx_apply_cow_op,
        .reserve_hot        = vx_db_tx_reserve_hot,
        .release_hot        = vx_db_tx_release_hot,
        .current_published  = vx_db_tx_current_published,
        .has_write_conflict = vx_db_tx_has_write_conflict,
        .next_lsn           = vx_db_tx_next_lsn,
        .publish_ebr        = vx_db_tx_publish_ebr
    };

    int lock_fd = -1;

    /* Step 0: Acquire exclusive <dir>/LOCK BEFORE touching MANIFEST.tmp or orphans */
    st = vx_wal_mgr_acquire_lock(dir_path, &lock_fd);
    if (st != VX_OK) goto fail;

    /* Step 1: Load MANIFEST & mount active .vx/.del segments BEFORE orphan sweep */
    bool existed = false;
    st = vx_manifest_load(dir_path, &db->manifest, &existed);
    if (st != VX_OK) goto fail;

    st = vx_db_build_initial_catalog(db);
    if (st != VX_OK) goto fail;

    /* Step 2: Sweep unreferenced .tmp / retired .vx / superseded .del files under LOCK */
    st = vx_manifest_sweep_orphans(dir_path, &db->manifest, NULL);
    if (st != VX_OK) goto fail;

    /* Step 3: Transfer LOCK ownership into vx_wal_mgr_t and replay wal_*.log > checkpoint_lsn */
    vx_wal_recover_stats_t wstats;
    st = vx_wal_mgr_open_and_recover_locked(dir_path, lock_fd, db->manifest.checkpoint_lsn,
                                            VX_WAL_DEFAULT_MAX_BYTES, db->wal_sync,
                                            vx_db_replay_wal_frame, db, &db->wal, &wstats);
    if (st != VX_OK) goto fail;
    lock_fd = -1; /* owned by db->wal now */
    if (wstats.max_lsn > db->lsn) db->lsn = wstats.max_lsn;

    size_t replayed_hot = vx_db_sum_hot_bytes(
        atomic_load_explicit(&db->published_cat, memory_order_relaxed));

    /* Step 4: Start background flusher & leveled compactor threads */
    st = vx_flusher_start(&db->flusher, db->dir_path, db->spill_dir, db->max_memory_bytes,
                          &db->manifest_mu, &db->bg_ops, db);
    if (st != VX_OK) goto fail;

    if (replayed_hot > 0u) {
        atomic_fetch_add_explicit(&db->flusher.hot_bytes, replayed_hot, memory_order_acq_rel);
        if (db->max_memory_bytes > 0u &&
            replayed_hot >= (db->max_memory_bytes / 100u) * VX_FLUSH_HIGH_WATER_PCT) {
            pthread_mutex_lock(&db->flusher.mu);
            db->flusher.flush_requested = true;
            pthread_cond_signal(&db->flusher.wake_cv);
            pthread_mutex_unlock(&db->flusher.mu);
        }
    }

    st = vx_compactor_start(&db->compactor, db->dir_path, db->spill_dir,
                            &db->manifest_mu, &db->bg_ops, db);
    if (st != VX_OK) goto fail;

    *out_db = db;
    return VX_OK;

fail:
    (void)vx_db_close(db);
    vx_wal_mgr_release_lock(lock_fd);
    return st;
}

vx_status_t vx_db_open(const char *dir_path, size_t max_memory_bytes, vx_db_t **out_db) {
    return vx_db_open_ex(dir_path, max_memory_bytes, 64u * 1024u * 1024u, true, out_db);
}

static vx_status_t vx_db_sync_manifest_ddl_only(vx_db_t *db) {
    pthread_mutex_lock(&db->manifest_mu);
    vx_man_table_def_t *new_tables  = NULL;
    uint32_t            new_ntables = 0u;
    bool                changed     = false;
    vx_status_t st = vx_db_build_manifest_tables_locked(db, &new_tables, &new_ntables, &changed);
    if (st != VX_OK) {
        pthread_mutex_unlock(&db->manifest_mu);
        return st;
    }

    vx_manifest_t *man = &db->manifest;
    if (!changed) {
        vx_man_table_defs_free(new_tables, new_ntables);
        pthread_mutex_unlock(&db->manifest_mu);
        return VX_OK;
    }

    uint32_t      saved_n      = man->nsegments;
    vx_man_seg_t *saved_segs   = man->segments;
    vx_man_seg_t *filtered     = NULL;
    uint32_t      live_segs    = 0u;
    if (saved_n > 0u) {
        filtered = (vx_man_seg_t *)malloc((size_t)saved_n * sizeof(*filtered));
        if (!filtered) {
            vx_man_table_defs_free(new_tables, new_ntables);
            pthread_mutex_unlock(&db->manifest_mu);
            return VX_ERR_OOM;
        }
        pthread_mutex_lock(&db->write_mu);
        const vx_catalog_t *cur_cat = atomic_load_explicit(&db->published_cat, memory_order_relaxed);
        for (uint32_t i = 0; i < saved_n; ++i) {
            if (!cur_cat || vx_cat_has_table_id(cur_cat, saved_segs[i].table_id)) {
                filtered[live_segs++] = saved_segs[i];
            }
        }
        pthread_mutex_unlock(&db->write_mu);
    }

    vx_man_table_def_t *saved_tables  = man->tables;
    uint32_t            saved_ntables = man->ntables;
    uint64_t            saved_cp_lsn  = man->checkpoint_lsn;

    pthread_mutex_lock(&db->write_mu);
    uint64_t cur_lsn = db->lsn;
    pthread_mutex_unlock(&db->write_mu);

    man->tables    = new_tables;
    man->ntables   = new_ntables;
    if (filtered) {
        man->segments  = filtered;
        man->nsegments = live_segs;
    }
    if (cur_lsn > man->checkpoint_lsn) man->checkpoint_lsn = cur_lsn;

    st = vx_manifest_publish(db->dir_path, man);
    if (st != VX_OK) {
        man->tables         = saved_tables;
        man->ntables        = saved_ntables;
        man->segments       = saved_segs;
        man->nsegments      = saved_n;
        man->checkpoint_lsn = saved_cp_lsn;
        free(filtered);
        vx_man_table_defs_free(new_tables, new_ntables);
        pthread_mutex_unlock(&db->manifest_mu);
        return st;
    }

    free(saved_segs);
    vx_man_table_defs_free(saved_tables, saved_ntables);
    pthread_mutex_unlock(&db->manifest_mu);
    return VX_OK;
}

vx_status_t vx_db_checkpoint(vx_db_t *db) {
    if (!db) return VX_ERR_INVALID;
    bool did_work = false;
    vx_status_t st = vx_flusher_run_once_ex(&db->flusher, true, &did_work);
    if (st != VX_OK) return st;
    if (!did_work) {
        st = vx_db_sync_manifest_ddl_only(db);
        if (st != VX_OK) return st;
    }
    return VX_OK;
}

vx_status_t vx_db_tx_begin(vx_db_t *db, vx_tx_t **out_tx) {
    if (!db || !out_tx) return VX_ERR_INVALID;
    uint64_t tx_id = atomic_fetch_add_explicit(&db->next_tx_id, 1ULL, memory_order_relaxed);
    return vx_tx_begin(db, &db->tx_ops, &db->write_mu, db->wal, tx_id, out_tx);
}

void vx_db_stats(vx_db_t *db, vx_db_stats_t *out) {
    if (!db || !out) return;
    memset(out, 0, sizeof(*out));

    out->hot_bytes        = atomic_load_explicit(&db->flusher.hot_bytes, memory_order_acquire);
    out->max_memory_bytes = db->max_memory_bytes;

    pthread_mutex_lock(&db->manifest_mu);
    out->checkpoint_lsn = db->manifest.checkpoint_lsn;
    out->manifest_gen   = db->manifest.manifest_gen;
    pthread_mutex_unlock(&db->manifest_mu);

    pthread_mutex_lock(&db->write_mu);
    out->lsn = db->lsn;
    pthread_mutex_unlock(&db->write_mu);

    if (db->wal) {
        pthread_mutex_lock(&db->wal->sealed_mu);
        out->n_sealed_wals = db->wal->n_sealed;
        pthread_mutex_unlock(&db->wal->sealed_mu);
    }

    vx_catalog_t *cat = vx_db_acquire_catalog(db);
    if (cat) {
        uint64_t sum_nrows = 0ULL;
        uint64_t sum_live  = 0ULL;
        out->n_tables = cat->n_tables;
        for (uint32_t t = 0; t < cat->n_tables; ++t) {
            const vx_table_state_t *ts = cat->tables[t];
            out->n_hot_chunks    += ts->n_hot;
            out->n_cold_segments += ts->n_cold;
            for (uint32_t s = 0; s < ts->n_cold; ++s) {
                if (ts->cold[s].meta.level == 0u) out->n_l0_segments++;
                sum_nrows += ts->cold[s].meta.nrows;
                sum_live  += ts->cold[s].meta.live_rows;
            }
        }
        if (sum_nrows > 0ULL) {
            out->avg_tombstone_ratio = (double)(sum_nrows - sum_live) / (double)sum_nrows;
        }
        vx_owner_release(&cat->hdr);
    }

    if (db->flusher.started) {
        pthread_mutex_lock(&db->flusher.mu);
        out->flusher_last_err = db->flusher.last_err;
        pthread_mutex_unlock(&db->flusher.mu);
    }

    if (db->compactor.started) {
        pthread_mutex_lock(&db->compactor.mu);
        out->compactor_last_err = db->compactor.last_err;
        pthread_mutex_unlock(&db->compactor.mu);
    }
}

static vx_status_t vx_seg_crc_guarded_cb(void *raw) {
    return vx_seg_verify_full_crc((const vx_seg_t *)raw);
}

vx_status_t vx_db_verify_all_segments_crc(vx_db_t *db, char *err_buf, size_t err_sz) {
    if (!db) return VX_ERR_INVALID;
    vx_catalog_t *cat = vx_db_acquire_catalog(db);
    if (!cat) return VX_OK;

    vx_status_t st = VX_OK;
    for (uint32_t t = 0u; st == VX_OK && t < cat->n_tables; ++t) {
        const vx_table_state_t *ts = cat->tables[t];
        for (uint32_t s = 0u; st == VX_OK && s < ts->n_cold; ++s) {
            const vx_seg_t      *seg = ts->cold[s].seg;
            vx_mmap_fault_info_t fault;
            st = vx_mmap_guarded_call(vx_seg_crc_guarded_cb, (void *)seg,
                                      seg->mmap_base, seg->mmap_len, &fault);
            if (st != VX_OK && err_buf && err_sz > 0u) {
                snprintf(err_buf, err_sz, "segment %llu %s",
                         (unsigned long long)ts->cold[s].meta.segment_id,
                         fault.faulted ? "mmap I/O fault (SIGBUS/SEH)" : "CRC32 mismatch");
            }
        }
    }

    vx_owner_release(&cat->hdr);
    return st;
}

vx_status_t vx_db_close(vx_db_t *db) {
    if (!db) return VX_OK;

    /* Stop compactor BEFORE flusher so no new compaction starts while draining final flush */
    vx_compactor_stop(&db->compactor);
    vx_flusher_stop(&db->flusher);

    vx_status_t st = VX_OK;
    if (db->wal) {
        st      = vx_wal_mgr_close(db->wal);
        db->wal = NULL;
    }

    vx_catalog_t *cat = atomic_exchange_explicit(&db->published_cat, NULL, memory_order_acq_rel);
    if (cat) vx_owner_release(&cat->hdr);

    vx_manifest_free(&db->manifest);
    if (db->has_write_mu) {
        pthread_mutex_destroy(&db->write_mu);
        db->has_write_mu = false;
    }
    if (db->has_manifest_mu) {
        pthread_mutex_destroy(&db->manifest_mu);
        db->has_manifest_mu = false;
    }
    free(db->dir_path);
    free(db->spill_dir);
    free(db);

    vx_ebr_quiesce();
    return st;
}
