#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "vx_alloc.h"
#include "vx_bg.h"
#include "vx_chunk.h"
#include "vx_db.h"
#include "vx_ebr.h"
#include "vx_manifest.h"
#include "vx_mmap_guard.h"
#include "vx_owner.h"
#include "vx_rhmap.h"
#include "vx_seg.h"
#include "vx_str.h"
#include "vx_tx.h"
#include "vx_types.h"
#include "vx_wal.h"

#if defined(__SANITIZE_THREAD__)
#define VX_TSAN_ENABLED 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define VX_TSAN_ENABLED 1
#endif
#endif
#ifndef VX_TSAN_ENABLED
#define VX_TSAN_ENABLED 0
#endif

#define CHECK(cond) do {                                                 \
    if (!(cond)) {                                                       \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
        abort();                                                         \
    }                                                                    \
} while (0)

#if defined(VEX_ENABLE_OOM_INJECT) && VEX_ENABLE_OOM_INJECT
_Thread_local vx_oom_tls_t g_vx_oom_tls = { 0 };
#endif

/* ============================================================================
 * Filesystem & Test Helpers
 * ============================================================================ */
static void reset_dir(const char *dir) {
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s' && mkdir -p '%s'", dir, dir);
    CHECK(system(cmd) == 0);
}

static bool file_exists(const char *path) {
    struct stat sb;
    return stat(path, &sb) == 0;
}

/* ============================================================================
 * Minimal V2 COW Storage Mutator (Test Harness Driver for vx_exec_apply_cow_mutation)
 * ============================================================================ */
typedef struct test_chunk_mem {
    vx_chunk_t    chunk;
    vx_col_chunk_t cols[3];
    uint64_t     *pk_buf;
    int64_t      *score_buf;
    vx_strview_t *str_buf;
    vx_strpool_t  strpool;
    bool          has_strpool;
} test_chunk_mem_t;

static void test_hot_chunk_destroy(vx_owner_t *o) {
    test_chunk_mem_t *m = (test_chunk_mem_t *)o;
    if (!m) return;
    free(m->pk_buf);
    free(m->score_buf);
    free(m->str_buf);
    if (m->has_strpool) vx_strpool_destroy(&m->strpool);
    free(m);
}

static vx_chunk_t *test_hot_chunk_alloc(uint64_t chunk_id, uint32_t ncols, const vx_type_t *types,
                                        uint32_t cap) {
    test_chunk_mem_t *m = (test_chunk_mem_t *)calloc(1u, sizeof(*m));
    if (!m) return NULL;
    vx_owner_init(&m->chunk.hdr, VX_OWN_CHUNK, test_hot_chunk_destroy);
    m->chunk.chunk_id = chunk_id;
    m->chunk.ncols    = ncols;
    m->chunk.nrows    = 0u;
    m->chunk.tier     = VX_TIER_HOT_RAM;
    m->chunk.cols     = m->cols;

    if (ncols > 0u && types[0] == VX_TYPE_U64) {
        m->pk_buf = (uint64_t *)calloc(cap, sizeof(uint64_t));
        if (!m->pk_buf) { vx_owner_release(&m->chunk.hdr); return NULL; }
        m->cols[0].type = VX_TYPE_U64;
        m->cols[0].data = m->pk_buf;
    }
    if (ncols > 1u && types[1] == VX_TYPE_I64) {
        m->score_buf = (int64_t *)calloc(cap, sizeof(int64_t));
        if (!m->score_buf) { vx_owner_release(&m->chunk.hdr); return NULL; }
        m->cols[1].type = VX_TYPE_I64;
        m->cols[1].data = m->score_buf;
    }
    if (ncols > 2u && types[2] == VX_TYPE_STR) {
        m->str_buf = (vx_strview_t *)calloc(cap, sizeof(vx_strview_t));
        if (!m->str_buf) { vx_owner_release(&m->chunk.hdr); return NULL; }
        if (vx_strpool_init(&m->strpool, 4u) != VX_OK) {
            vx_owner_release(&m->chunk.hdr);
            return NULL;
        }
        m->has_strpool     = true;
        m->cols[2].type    = VX_TYPE_STR;
        m->cols[2].data    = m->str_buf;
        m->cols[2].strpool = &m->strpool;
    }
    return &m->chunk;
}

static vx_chunk_t *test_hot_chunk_clone_append(const vx_chunk_t *src, uint32_t ncols,
                                               const vx_type_t *types, uint64_t next_chunk_id,
                                               uint64_t pk, int64_t score,
                                               const char *label, uint32_t label_len) {
    uint32_t new_n = src ? (src->nrows + 1u) : 1u;
    uint32_t cap   = new_n;
    vx_chunk_t *nc = test_hot_chunk_alloc(src ? src->chunk_id : next_chunk_id, ncols, types, cap);
    if (!nc) return NULL;
    test_chunk_mem_t *dst_m = (test_chunk_mem_t *)nc;

    if (src) {
        const test_chunk_mem_t *src_m = (const test_chunk_mem_t *)src;
        if (dst_m->pk_buf && src_m->pk_buf) {
            memcpy(dst_m->pk_buf, src_m->pk_buf, (size_t)src->nrows * sizeof(uint64_t));
        }
        if (dst_m->score_buf && src_m->score_buf) {
            memcpy(dst_m->score_buf, src_m->score_buf, (size_t)src->nrows * sizeof(int64_t));
        }
        if (dst_m->str_buf && src_m->str_buf) {
            for (uint32_t r = 0; r < src->nrows; ++r) {
                vx_strview_t sv  = src_m->str_buf[r];
                const uint8_t *p = vx_strview_ptr(&sv, &src_m->strpool);
                int32_t      len = sv.inl.len;
                if (len <= VX_STR_INLINE_MAX) {
                    dst_m->str_buf[r] = vx_strview_inline(p, len);
                } else {
                    if (vx_strpool_append(&dst_m->strpool, p, len, &dst_m->str_buf[r]) != VX_OK) {
                        vx_owner_release(&nc->hdr);
                        return NULL;
                    }
                }
            }
        }
    }

    uint32_t pos = new_n - 1u;
    if (dst_m->pk_buf)    dst_m->pk_buf[pos]    = pk;
    if (dst_m->score_buf) dst_m->score_buf[pos] = score;
    if (dst_m->str_buf) {
        if (label_len <= VX_STR_INLINE_MAX) {
            dst_m->str_buf[pos] = vx_strview_inline((const uint8_t *)label, (int32_t)label_len);
        } else {
            if (vx_strpool_append(&dst_m->strpool, (const uint8_t *)label,
                                  (int32_t)label_len, &dst_m->str_buf[pos]) != VX_OK) {
                vx_owner_release(&nc->hdr);
                return NULL;
            }
        }
    }
    nc->nrows = new_n;
    return nc;
}

static vx_status_t test_mark_cold_delmap(vx_table_state_t *nt, uint32_t cold_idx,
                                         uint32_t row_idx, uint64_t lsn_val) {
    vx_cold_seg_entry_t *ce = &nt->cold[cold_idx];
    uint32_t             ck = row_idx >> 12;
    uint32_t             lr = row_idx & (VX_BATCH_CAP - 1u);
    if (ck >= ce->nchunks) return VX_ERR_INVALID;

    uint32_t c_rows = ((uint64_t)(ck + 1u) * VX_BATCH_CAP <= ce->meta.nrows)
                          ? VX_BATCH_CAP : (ce->meta.nrows - ck * VX_BATCH_CAP);
    vx_delmap_t *src = ce->chunk_delmaps[ck];
    vx_delmap_t *tmp = src ? NULL : vx_delmap_create(c_rows);
    if (!src && !tmp) return VX_ERR_OOM;

    vx_delmap_t *ndm = vx_delmap_clone_and_set(src ? src : tmp, lr);
    if (tmp) vx_owner_release(&tmp->hdr);
    if (!ndm) return VX_ERR_OOM;

    if (ce->chunk_delmaps[ck]) vx_owner_release(&ce->chunk_delmaps[ck]->hdr);
    ce->chunk_delmaps[ck] = ndm;
    if (ce->meta.live_rows > 0u) ce->meta.live_rows--;
    ce->dirty_lsn = lsn_val;
    return VX_OK;
}

/* Compact binary mutation command format used inside test WAL payloads */
#define TEST_CMD_CREATE_TABLE 1u
#define TEST_CMD_PUT          2u
#define TEST_CMD_DEL          3u

typedef struct test_cmd {
    uint32_t cmd;
    uint32_t table_id;
    uint32_t ncols;
    uint64_t pk;
    int64_t  score;
    char     label[32];
    uint32_t label_len;
} test_cmd_t;

static _Atomic uint64_t g_next_chunk_id = 1ULL;

static void test_cat_destroy_local(vx_owner_t *owner) {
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

static void test_tbl_destroy_local(vx_owner_t *owner) {
    vx_table_state_t *t = (vx_table_state_t *)owner;
    if (!t) return;
    free(t->name);
    free(t->col_types);
    if (t->col_names) {
        for (uint32_t c = 0; c < t->ncols; ++c) free(t->col_names[c]);
        free(t->col_names);
    }
    if (t->indexes) {
        for (uint32_t i = 0; i < t->n_indexes; ++i) {
            free(t->indexes[i].name);
            free(t->indexes[i].col_ids);
        }
        free(t->indexes);
    }
    if (t->hot) {
        for (uint32_t i = 0; i < t->n_hot; ++i) {
            if (t->hot[i].chunk)  vx_owner_release(&t->hot[i].chunk->hdr);
            if (t->hot[i].delmap) vx_owner_release(&t->hot[i].delmap->hdr);
        }
        free(t->hot);
    }
    if (t->hot_pk_idx) vx_owner_release(t->hot_pk_idx);
    if (t->cold) {
        for (uint32_t i = 0; i < t->n_cold; ++i) {
            vx_cold_seg_entry_t *ce = &t->cold[i];
            if (ce->chunk_delmaps) {
                for (uint32_t k = 0; k < ce->nchunks; ++k) {
                    if (ce->chunk_delmaps[k]) vx_owner_release(&ce->chunk_delmaps[k]->hdr);
                }
                free(ce->chunk_delmaps);
            }
            if (ce->sec_idxs) {
                for (uint32_t j = 0; j < ce->n_sec_idxs; ++j) {
                    if (ce->sec_idxs[j]) vx_owner_release(&ce->sec_idxs[j]->hdr);
                }
                free(ce->sec_idxs);
            }
            if (ce->seg) vx_owner_release(&ce->seg->hdr);
        }
        free(t->cold);
    }
    free(t);
}

static vx_status_t test_clone_cat_and_tbl(const vx_catalog_t *in_cat, uint32_t tidx,
                                          vx_catalog_t **out_cat, vx_table_state_t **out_tbl) {
    vx_catalog_t *nxt = (vx_catalog_t *)calloc(1u, sizeof(*nxt));
    if (!nxt) return VX_ERR_OOM;
    vx_owner_init(&nxt->hdr, VX_OWN_CATALOG, test_cat_destroy_local);
    nxt->commit_seq = in_cat->commit_seq;
    if (in_cat->n_tables > 0u) {
        nxt->tables = (vx_table_state_t **)calloc(in_cat->n_tables, sizeof(*nxt->tables));
        if (!nxt->tables) { vx_owner_release(&nxt->hdr); return VX_ERR_OOM; }
        nxt->n_tables = in_cat->n_tables;
        for (uint32_t i = 0; i < in_cat->n_tables; ++i) {
            nxt->tables[i] = (vx_table_state_t *)vx_owner_retain(&in_cat->tables[i]->hdr);
        }
    }

    const vx_table_state_t *src = in_cat->tables[tidx];
    vx_table_state_t       *nt  = (vx_table_state_t *)calloc(1u, sizeof(*nt));
    if (!nt) { vx_owner_release(&nxt->hdr); return VX_ERR_OOM; }
    vx_owner_init(&nt->hdr, VX_OWN_TABLE, test_tbl_destroy_local);
    nt->table_id   = src->table_id;
    nt->ncols      = src->ncols;
    nt->pk_col_idx = src->pk_col_idx;
    if (src->name) {
        size_t nl = strlen(src->name);
        nt->name  = (char *)malloc(nl + 1u);
        if (!nt->name) goto fail;
        memcpy(nt->name, src->name, nl + 1u);
    }
    if (src->ncols > 0u) {
        nt->col_types = (vx_type_t *)malloc((size_t)src->ncols * sizeof(vx_type_t));
        nt->col_names = (char **)calloc(src->ncols, sizeof(char *));
        if (!nt->col_types || !nt->col_names) goto fail;
        memcpy(nt->col_types, src->col_types, (size_t)src->ncols * sizeof(vx_type_t));
        for (uint32_t c = 0; c < src->ncols; ++c) {
            size_t cl = strlen(src->col_names[c]);
            nt->col_names[c] = (char *)malloc(cl + 1u);
            if (!nt->col_names[c]) goto fail;
            memcpy(nt->col_names[c], src->col_names[c], cl + 1u);
        }
    }
    if (src->n_indexes > 0u && src->indexes) {
        nt->indexes = (vx_man_index_def_t *)calloc(src->n_indexes, sizeof(*nt->indexes));
        if (!nt->indexes) goto fail;
        for (uint32_t i = 0; i < src->n_indexes; ++i) {
            nt->indexes[i].index_id = src->indexes[i].index_id;
            nt->indexes[i].ncols    = src->indexes[i].ncols;
            nt->indexes[i].flags    = src->indexes[i].flags;
            nt->n_indexes           = i + 1u;
            if (src->indexes[i].name) {
                size_t nl = strlen(src->indexes[i].name);
                nt->indexes[i].name = (char *)malloc(nl + 1u);
                if (!nt->indexes[i].name) goto fail;
                memcpy(nt->indexes[i].name, src->indexes[i].name, nl + 1u);
            }
            if (src->indexes[i].ncols > 0u && src->indexes[i].col_ids) {
                nt->indexes[i].col_ids =
                    (uint32_t *)malloc((size_t)src->indexes[i].ncols * sizeof(uint32_t));
                if (!nt->indexes[i].col_ids) goto fail;
                memcpy(nt->indexes[i].col_ids, src->indexes[i].col_ids,
                       (size_t)src->indexes[i].ncols * sizeof(uint32_t));
            }
        }
    }
    if (src->n_hot > 0u) {
        nt->hot = (vx_hot_chunk_entry_t *)calloc(src->n_hot, sizeof(*nt->hot));
        if (!nt->hot) goto fail;
        nt->n_hot = src->n_hot;
        for (uint32_t h = 0; h < src->n_hot; ++h) {
            nt->hot[h].chunk     = (vx_chunk_t *)vx_owner_retain(&src->hot[h].chunk->hdr);
            nt->hot[h].delmap    = src->hot[h].delmap
                                       ? (vx_delmap_t *)vx_owner_retain(&src->hot[h].delmap->hdr)
                                       : NULL;
            nt->hot[h].hot_bytes = src->hot[h].hot_bytes;
        }
    }
    if (src->hot_pk_idx) nt->hot_pk_idx = vx_owner_retain(src->hot_pk_idx);
    if (src->n_cold > 0u) {
        nt->cold = (vx_cold_seg_entry_t *)calloc(src->n_cold, sizeof(*nt->cold));
        if (!nt->cold) goto fail;
        for (uint32_t s = 0; s < src->n_cold; ++s) {
            nt->cold[s].meta       = src->cold[s].meta;
            nt->cold[s].seg        = (vx_seg_t *)vx_owner_retain(&src->cold[s].seg->hdr);
            nt->cold[s].nchunks    = src->cold[s].nchunks;
            nt->cold[s].dirty_lsn  = src->cold[s].dirty_lsn;
            nt->n_cold             = s + 1u;
            if (src->cold[s].n_sec_idxs > 0u && src->cold[s].sec_idxs) {
                nt->cold[s].sec_idxs =
                    (vx_idx_file_t **)calloc(src->cold[s].n_sec_idxs, sizeof(vx_idx_file_t *));
                if (!nt->cold[s].sec_idxs) goto fail;
                for (uint32_t j = 0; j < src->cold[s].n_sec_idxs; ++j) {
                    if (src->cold[s].sec_idxs[j]) {
                        nt->cold[s].sec_idxs[j] =
                            (vx_idx_file_t *)vx_owner_retain(&src->cold[s].sec_idxs[j]->hdr);
                    }
                    nt->cold[s].n_sec_idxs = j + 1u;
                }
            }
            if (src->cold[s].nchunks > 0u) {
                nt->cold[s].chunk_delmaps =
                    (vx_delmap_t **)calloc(src->cold[s].nchunks, sizeof(vx_delmap_t *));
                if (!nt->cold[s].chunk_delmaps) goto fail;
                for (uint32_t k = 0; k < src->cold[s].nchunks; ++k) {
                    if (src->cold[s].chunk_delmaps && src->cold[s].chunk_delmaps[k]) {
                        nt->cold[s].chunk_delmaps[k] =
                            (vx_delmap_t *)vx_owner_retain(&src->cold[s].chunk_delmaps[k]->hdr);
                    }
                }
            }
        }
    }

    vx_owner_release(&nxt->tables[tidx]->hdr);
    nxt->tables[tidx] = nt;
    *out_cat = nxt;
    *out_tbl = nt;
    return VX_OK;

fail:
    vx_owner_release(&nt->hdr);
    vx_owner_release(&nxt->hdr);
    return VX_ERR_OOM;
}

vx_status_t vx_exec_apply_cow_mutation(vx_db_t *db, vx_catalog_t *in_cat,
                                       uint32_t op_type, const uint8_t *payload,
                                       uint32_t payload_len, vx_catalog_t **out_next_cat,
                                       uint64_t *out_table_bit, size_t *out_hot_added) {
    (void)op_type;
    if (!db || !in_cat || !payload || payload_len != sizeof(test_cmd_t) || !out_next_cat) {
        return VX_ERR_INVALID;
    }
    test_cmd_t cmd;
    memcpy(&cmd, payload, sizeof(cmd));

    *out_next_cat = NULL;
    if (out_table_bit) *out_table_bit = 1ULL << (cmd.table_id & 63u);
    if (out_hot_added) *out_hot_added = 0u;

    if (cmd.cmd == TEST_CMD_CREATE_TABLE) {
        vx_catalog_t *nxt = (vx_catalog_t *)calloc(1u, sizeof(*nxt));
        if (!nxt) return VX_ERR_OOM;
        vx_owner_init(&nxt->hdr, VX_OWN_CATALOG, test_cat_destroy_local);
        nxt->commit_seq = in_cat->commit_seq;
        nxt->tables     = (vx_table_state_t **)calloc(in_cat->n_tables + 1u, sizeof(*nxt->tables));
        if (!nxt->tables) { vx_owner_release(&nxt->hdr); return VX_ERR_OOM; }
        nxt->n_tables = in_cat->n_tables;
        for (uint32_t i = 0; i < in_cat->n_tables; ++i) {
            nxt->tables[i] = (vx_table_state_t *)vx_owner_retain(&in_cat->tables[i]->hdr);
        }

        vx_table_state_t *ts = (vx_table_state_t *)calloc(1u, sizeof(*ts));
        if (!ts) { vx_owner_release(&nxt->hdr); return VX_ERR_OOM; }
        vx_owner_init(&ts->hdr, VX_OWN_TABLE, test_tbl_destroy_local);
        nxt->tables[nxt->n_tables++] = ts;

        ts->table_id   = cmd.table_id;
        ts->ncols      = cmd.ncols;
        ts->pk_col_idx = 0u;
        char tname[32];
        snprintf(tname, sizeof(tname), "t_%u", cmd.table_id);
        ts->name = (char *)malloc(strlen(tname) + 1u);
        if (!ts->name) { vx_owner_release(&nxt->hdr); return VX_ERR_OOM; }
        memcpy(ts->name, tname, strlen(tname) + 1u);

        ts->col_types = (vx_type_t *)malloc((size_t)cmd.ncols * sizeof(vx_type_t));
        ts->col_names = (char **)calloc(cmd.ncols, sizeof(char *));
        if (!ts->col_types || !ts->col_names) { vx_owner_release(&nxt->hdr); return VX_ERR_OOM; }
        const vx_type_t defs[3]  = { VX_TYPE_U64, VX_TYPE_I64, VX_TYPE_STR };
        const char     *cdefs[3] = { "id", "score", "label" };
        for (uint32_t c = 0; c < cmd.ncols; ++c) {
            ts->col_types[c] = defs[c];
            ts->col_names[c] = (char *)malloc(strlen(cdefs[c]) + 1u);
            if (!ts->col_names[c]) { vx_owner_release(&nxt->hdr); return VX_ERR_OOM; }
            memcpy(ts->col_names[c], cdefs[c], strlen(cdefs[c]) + 1u);
        }
        *out_next_cat = nxt;
        return VX_OK;
    }

    uint32_t tidx = UINT32_MAX;
    for (uint32_t i = 0; i < in_cat->n_tables; ++i) {
        if (in_cat->tables[i]->table_id == cmd.table_id) { tidx = i; break; }
    }
    if (tidx == UINT32_MAX) return VX_ERR_SCHEMA;

    vx_catalog_t     *nxt = NULL;
    vx_table_state_t *nt  = NULL;
    vx_status_t       st  = test_clone_cat_and_tbl(in_cat, tidx, &nxt, &nt);
    if (st != VX_OK) return st;

    /* Handle existing PK (upsert tombstone / cold delmap) */
    vx_pk_loc_t loc;
    st = vx_db_pk_lookup(nt, cmd.pk, &loc);
    if (st == VX_OK && loc.found) {
        if (!loc.is_cold) {
            vx_hot_chunk_entry_t *he  = &nt->hot[loc.tier_idx];
            vx_delmap_t          *src = he->delmap;
            vx_delmap_t          *tmp = src ? NULL : vx_delmap_create(he->chunk->nrows);
            if (!src && !tmp) { st = VX_ERR_OOM; }
            else {
                vx_delmap_t *ndm = vx_delmap_clone_and_set(src ? src : tmp, loc.row_idx);
                if (tmp) vx_owner_release(&tmp->hdr);
                if (!ndm) st = VX_ERR_OOM;
                else {
                    if (he->delmap) vx_owner_release(&he->delmap->hdr);
                    he->delmap = ndm;
                }
            }
        } else {
            st = test_mark_cold_delmap(nt, loc.tier_idx, loc.row_idx, db->lsn + 1ULL);
        }
    }

    if (st == VX_OK && cmd.cmd == TEST_CMD_DEL) {
        if (loc.found && !loc.is_cold) {
            vx_owner_t *new_pk = NULL;
            st = vx_rhmap_cow_delete_pk(nt->hot_pk_idx, cmd.pk, &new_pk);
            if (st == VX_OK) {
                if (nt->hot_pk_idx) vx_owner_release(nt->hot_pk_idx);
                nt->hot_pk_idx = new_pk;
            }
        }
        if (st != VX_OK) { vx_owner_release(&nxt->hdr); return st; }
        *out_next_cat = nxt;
        return VX_OK;
    }

    if (st != VX_OK) { vx_owner_release(&nxt->hdr); return st; }

    /* TEST_CMD_PUT: append to tail hot chunk or allocate a new chunk */
    bool        reuse_tail = (nt->n_hot > 0u && nt->hot[nt->n_hot - 1u].chunk->nrows < VX_BATCH_CAP);
    vx_chunk_t *src_chunk  = reuse_tail ? nt->hot[nt->n_hot - 1u].chunk : NULL;
    uint64_t    new_cid    = atomic_fetch_add_explicit(&g_next_chunk_id, 1ULL, memory_order_relaxed);
    vx_chunk_t *new_chunk  = test_hot_chunk_clone_append(src_chunk, nt->ncols, nt->col_types,
                                                         new_cid, cmd.pk, cmd.score,
                                                         cmd.label, cmd.label_len);
    if (!new_chunk) { vx_owner_release(&nxt->hdr); return VX_ERR_OOM; }

    size_t   row_bytes = 32u + (size_t)cmd.label_len;
    uint32_t target_ci = 0u;
    uint32_t target_ri = new_chunk->nrows - 1u;

    if (reuse_tail) {
        target_ci = nt->n_hot - 1u;
        vx_owner_release(&nt->hot[target_ci].chunk->hdr);
        nt->hot[target_ci].chunk      = new_chunk;
        nt->hot[target_ci].hot_bytes += row_bytes;
        if (nt->hot[target_ci].delmap) {
            vx_delmap_t *dm = vx_delmap_create(new_chunk->nrows);
            if (!dm) { vx_owner_release(&nxt->hdr); return VX_ERR_OOM; }
            memcpy(dm->bits, nt->hot[target_ci].delmap->bits, sizeof(dm->bits));
            dm->generation = nt->hot[target_ci].delmap->generation + 1ULL;
            dm->live_count = nt->hot[target_ci].delmap->live_count + 1u;
            vx_owner_release(&nt->hot[target_ci].delmap->hdr);
            nt->hot[target_ci].delmap = dm;
        }
    } else {
        vx_hot_chunk_entry_t *nh = (vx_hot_chunk_entry_t *)realloc(
            nt->hot, (size_t)(nt->n_hot + 1u) * sizeof(*nh));
        if (!nh) {
            vx_owner_release(&new_chunk->hdr);
            vx_owner_release(&nxt->hdr);
            return VX_ERR_OOM;
        }
        nt->hot            = nh;
        target_ci          = nt->n_hot++;
        nt->hot[target_ci] = (vx_hot_chunk_entry_t){
            .chunk     = new_chunk,
            .delmap    = NULL,
            .hot_bytes = row_bytes
        };
    }

    vx_owner_t *new_pk = NULL;
    st = vx_rhmap_cow_upsert_pk(nt->hot_pk_idx, cmd.pk, target_ci, target_ri, &new_pk);
    if (st != VX_OK) { vx_owner_release(&nxt->hdr); return st; }
    if (nt->hot_pk_idx) vx_owner_release(nt->hot_pk_idx);
    nt->hot_pk_idx = new_pk;

    if (out_hot_added) *out_hot_added = row_bytes;
    *out_next_cat = nxt;
    return VX_OK;
}

static vx_status_t test_exec_tx_cmd(vx_db_t *db, const test_cmd_t *cmd, uint64_t *out_lsn) {
    vx_tx_t *tx = NULL;
    vx_status_t st = vx_db_tx_begin(db, &tx);
    if (st != VX_OK) return st;
    st = vx_tx_stage_op(tx, VX_WAL_OP_PUT_ROW, (const uint8_t *)cmd, sizeof(*cmd));
    if (st == VX_OK) st = vx_tx_commit(tx, out_lsn);
    vx_tx_destroy(tx);
    return st;
}

static void test_register_table_manifest(vx_db_t *db, uint32_t table_id, uint32_t ncols) {
    pthread_mutex_lock(&db->manifest_mu);
    vx_manifest_t *man = &db->manifest;
    vx_man_table_def_t *nt = (vx_man_table_def_t *)realloc(
        man->tables, (size_t)(man->ntables + 1u) * sizeof(*nt));
    CHECK(nt != NULL);
    man->tables = nt;

    vx_man_table_def_t *td = &man->tables[man->ntables++];
    memset(td, 0, sizeof(*td));
    td->table_id   = table_id;
    td->pk_col_idx = 0u;
    td->ncols      = ncols;

    char tname[32];
    snprintf(tname, sizeof(tname), "t_%u", table_id);
    td->name = (char *)malloc(strlen(tname) + 1u);
    CHECK(td->name != NULL);
    memcpy(td->name, tname, strlen(tname) + 1u);

    td->cols = (vx_man_col_def_t *)calloc(ncols, sizeof(*td->cols));
    CHECK(td->cols != NULL);
    const vx_type_t defs[3]  = { VX_TYPE_U64, VX_TYPE_I64, VX_TYPE_STR };
    const char     *cdefs[3] = { "id", "score", "label" };
    for (uint32_t c = 0; c < ncols; ++c) {
        td->cols[c].col_id = c;
        td->cols[c].type   = defs[c];
        td->cols[c].name   = (char *)malloc(strlen(cdefs[c]) + 1u);
        CHECK(td->cols[c].name != NULL);
        memcpy(td->cols[c].name, cdefs[c], strlen(cdefs[c]) + 1u);
    }

    CHECK(vx_manifest_publish(db->dir_path, man) == VX_OK);
    pthread_mutex_unlock(&db->manifest_mu);
}

static test_cmd_t make_put_cmd(uint32_t tid, uint64_t pk, int64_t score, const char *lbl) {
    test_cmd_t c;
    memset(&c, 0, sizeof(c));
    c.cmd      = TEST_CMD_PUT;
    c.table_id = tid;
    c.pk       = pk;
    c.score    = score;
    if (lbl) {
        size_t l    = strlen(lbl);
        if (l >= sizeof(c.label)) l = sizeof(c.label) - 1u;
        memcpy(c.label, lbl, l);
        c.label_len = (uint32_t)l;
    }
    return c;
}

/* ============================================================================
 * Test 1: LOCK Exclusivity & Orphan Sweep Ordering
 * ============================================================================ */
static void test_lock_and_orphan_sweep_order(void) {
    printf("[1/7] Testing <dir>/LOCK exclusivity & pre-manifest lock ordering...\n");
    const char *dir = "/tmp/vex_test_db_lock";
    reset_dir(dir);

    vx_db_t *db1 = NULL;
    CHECK(vx_db_open(dir, 1024u * 1024u, &db1) == VX_OK);
    CHECK(db1 != NULL);

    /* Plant orphan .tmp files while db1 holds LOCK */
    char man_tmp[PATH_MAX], seg_tmp[PATH_MAX];
    snprintf(man_tmp, sizeof(man_tmp), "%s/MANIFEST.tmp", dir);
    snprintf(seg_tmp, sizeof(seg_tmp), "%s/seg_999.vx.tmp", dir);
    int fd1 = open(man_tmp, O_CREAT | O_RDWR, 0644); CHECK(fd1 >= 0); close(fd1);
    int fd2 = open(seg_tmp, O_CREAT | O_RDWR, 0644); CHECK(fd2 >= 0); close(fd2);

    /* Second open must fail BEFORE touching MANIFEST.tmp or seg_999.vx.tmp */
    vx_db_t *db2 = NULL;
    CHECK(vx_db_open(dir, 1024u * 1024u, &db2) != VX_OK);
    CHECK(db2 == NULL);
    CHECK(file_exists(man_tmp));
    CHECK(file_exists(seg_tmp));

    vx_db_stats_t st;
    vx_db_stats(db1, &st);
    CHECK(st.n_tables == 0u);
    CHECK(st.hot_bytes == 0u);
    CHECK(st.flusher_last_err == VX_OK);
    CHECK(st.compactor_last_err == VX_OK);

    CHECK(vx_db_close(db1) == VX_OK);

    /* Reopen cleanly: now LOCK is acquired and orphan .tmp files are swept */
    CHECK(vx_db_open(dir, 1024u * 1024u, &db2) == VX_OK);
    CHECK(!file_exists(man_tmp));
    CHECK(!file_exists(seg_tmp));
    CHECK(vx_db_close(db2) == VX_OK);
}

/* ============================================================================
 * Test 2: Hot Chunks, Tiered PK Lookup, Tombstone Shadow, Partial Flush & Rebuild
 * ============================================================================ */
static void test_hot_cold_flush_and_pk_rebuild(void) {
    printf("[2/7] Testing Hot->Cold flush, hot_pk_idx rebuild & tiered PK lookup...\n");
    const char *dir = "/tmp/vex_test_db_flush";
    reset_dir(dir);

    vx_db_t *db = NULL;
    CHECK(vx_db_open(dir, 10u * 1024u * 1024u, &db) == VX_OK);

    test_cmd_t create0 = { .cmd = TEST_CMD_CREATE_TABLE, .table_id = 0u, .ncols = 3u };
    CHECK(test_exec_tx_cmd(db, &create0, NULL) == VX_OK);
    test_register_table_manifest(db, 0u, 3u);

    /* Insert 4150 rows in two commits: chunk 0 = 4096 rows (sealed), chunk 1 = 54 rows (tail) */
    vx_tx_t *tx = NULL;
    CHECK(vx_db_tx_begin(db, &tx) == VX_OK);
    for (uint64_t pk = 1ULL; pk <= 4150ULL; ++pk) {
        const char *lbl = (pk % 2u == 0u) ? "short" : "long_arrow_stringview_payload_value";
        test_cmd_t c = make_put_cmd(0u, pk, (int64_t)(pk * 10ULL), lbl);
        CHECK(vx_tx_stage_op(tx, VX_WAL_OP_PUT_ROW, (const uint8_t *)&c, sizeof(c)) == VX_OK);
    }
    CHECK(vx_tx_commit(tx, NULL) == VX_OK);
    vx_tx_destroy(tx);

    /* Delete PK=10 (hot chunk 0) and PK=4120 (tail chunk 1) */
    test_cmd_t d1 = { .cmd = TEST_CMD_DEL, .table_id = 0u, .pk = 10ULL };
    test_cmd_t d2 = { .cmd = TEST_CMD_DEL, .table_id = 0u, .pk = 4120ULL };
    CHECK(test_exec_tx_cmd(db, &d1, NULL) == VX_OK);
    CHECK(test_exec_tx_cmd(db, &d2, NULL) == VX_OK);

    /* Verify hot PK lookup + tombstones */
    vx_catalog_t *cat = vx_db_acquire_catalog(db);
    CHECK(cat != NULL && cat->n_tables == 1u);
    CHECK(cat->tables[0]->n_hot == 2u);
    vx_pk_loc_t loc;
    CHECK(vx_db_pk_lookup(cat->tables[0], 1ULL, &loc) == VX_OK && loc.found && !loc.is_cold);
    CHECK(vx_db_pk_lookup(cat->tables[0], 4150ULL, &loc) == VX_OK && loc.found && !loc.is_cold &&
          loc.tier_idx == 1u);
    CHECK(vx_db_pk_lookup(cat->tables[0], 10ULL, &loc) == VX_OK && !loc.found);
    CHECK(vx_db_pk_lookup(cat->tables[0], 4120ULL, &loc) == VX_OK && !loc.found);
    vx_owner_release(&cat->hdr);

    /* Partial background flush: flushes ONLY sealed chunk 0 (4096 rows), keeps tail chunk 1 -> index 0 */
    bool did_work = false;
    CHECK(vx_flusher_run_once(&db->flusher, &did_work) == VX_OK && did_work);

    cat = vx_db_acquire_catalog(db);
    CHECK(cat->tables[0]->n_cold == 1u);
    CHECK(cat->tables[0]->n_hot == 1u); /* tail chunk shifted from idx 1 -> idx 0 */
    /* Tail key PK=4150 must now resolve to hot chunk idx 0 (hot_pk_idx rebuilt!) */
    CHECK(vx_db_pk_lookup(cat->tables[0], 4150ULL, &loc) == VX_OK && loc.found && !loc.is_cold &&
          loc.tier_idx == 0u);
    /* Flushed key PK=1 must resolve to cold segment 0 */
    CHECK(vx_db_pk_lookup(cat->tables[0], 1ULL, &loc) == VX_OK && loc.found && loc.is_cold &&
          loc.tier_idx == 0u);
    /* Tombstoned keys stay absent */
    CHECK(vx_db_pk_lookup(cat->tables[0], 10ULL, &loc) == VX_OK && !loc.found);
    CHECK(vx_db_pk_lookup(cat->tables[0], 4120ULL, &loc) == VX_OK && !loc.found);
    vx_owner_release(&cat->hdr);

    /* Delete a cold key PK=25 and verify dirty_lsn + full checkpoint */
    test_cmd_t d3 = { .cmd = TEST_CMD_DEL, .table_id = 0u, .pk = 25ULL };
    CHECK(test_exec_tx_cmd(db, &d3, NULL) == VX_OK);

    CHECK(vx_db_checkpoint(db) == VX_OK);
    vx_db_stats_t st;
    vx_db_stats(db, &st);
    CHECK(st.n_hot_chunks == 0u);
    CHECK(st.hot_bytes == 0u);
    CHECK(st.n_cold_segments == 2u);
    CHECK(st.n_l0_segments == 2u);
    CHECK(st.n_sealed_wals == 0u);
    CHECK(st.checkpoint_lsn == st.lsn);

    CHECK(vx_db_close(db) == VX_OK);

    /* Reopen & verify durable MANIFEST mount (.vx + .del sidecars) */
    CHECK(vx_db_open(dir, 10u * 1024u * 1024u, &db) == VX_OK);
    cat = vx_db_acquire_catalog(db);
    CHECK(cat->tables[0]->n_cold == 2u);
    CHECK(vx_db_pk_lookup(cat->tables[0], 1ULL, &loc) == VX_OK && loc.found && loc.is_cold);
    CHECK(vx_db_pk_lookup(cat->tables[0], 4150ULL, &loc) == VX_OK && loc.found && loc.is_cold);
    CHECK(vx_db_pk_lookup(cat->tables[0], 25ULL, &loc) == VX_OK && !loc.found);
    CHECK(vx_db_pk_lookup(cat->tables[0], 10ULL, &loc) == VX_OK && !loc.found);
    vx_owner_release(&cat->hdr);

    CHECK(vx_db_close(db) == VX_OK);
}

/* ============================================================================
 * Test 3: SIGBUS Guard During Tiered PK Lookup
 * ============================================================================ */
static void test_sigbus_pk_lookup(void) {
#if !VX_TSAN_ENABLED && !defined(_WIN32)
    printf("[3/7] Testing SIGBUS isolation during vx_db_pk_lookup on truncated .vx...\n");
    const char *dir = "/tmp/vex_test_db_sigbus";
    reset_dir(dir);

    vx_db_t *db = NULL;
    CHECK(vx_db_open(dir, 1024u * 1024u, &db) == VX_OK);

    test_cmd_t create0 = { .cmd = TEST_CMD_CREATE_TABLE, .table_id = 0u, .ncols = 2u };
    CHECK(test_exec_tx_cmd(db, &create0, NULL) == VX_OK);
    test_register_table_manifest(db, 0u, 2u);

    vx_tx_t *tx = NULL;
    CHECK(vx_db_tx_begin(db, &tx) == VX_OK);
    for (uint64_t pk = 1ULL; pk <= 128ULL; ++pk) {
        test_cmd_t c = make_put_cmd(0u, pk, (int64_t)pk, NULL);
        CHECK(vx_tx_stage_op(tx, VX_WAL_OP_PUT_ROW, (const uint8_t *)&c, sizeof(c)) == VX_OK);
    }
    CHECK(vx_tx_commit(tx, NULL) == VX_OK);
    vx_tx_destroy(tx);
    CHECK(vx_db_checkpoint(db) == VX_OK);

    vx_catalog_t *cat = vx_db_acquire_catalog(db);
    CHECK(cat->tables[0]->n_cold == 1u);
    const vx_seg_t *seg = cat->tables[0]->cold[0].seg;

    /* Verify all cold segments pass full-file CRC32 scrub before corruption test */
    char crc_err[256] = { 0 };
    CHECK(vx_db_verify_all_segments_crc(db, crc_err, sizeof(crc_err)) == VX_OK);

    /* Flip one byte near the middle of the .vx file and confirm CRC32 mismatch */
    {
        struct stat sb;
        CHECK(stat(seg->file_path, &sb) == 0 && sb.st_size > 128);
        int cfd = open(seg->file_path, O_RDWR);
        CHECK(cfd >= 0);
        uint8_t byte = 0u;
        off_t flip_off = (off_t)(sb.st_size / 2);
        CHECK(pread(cfd, &byte, 1u, flip_off) == 1);
        byte ^= 0x5Au;
        CHECK(pwrite(cfd, &byte, 1u, flip_off) == 1);
        close(cfd);

        vx_status_t crc_rc = vx_db_verify_all_segments_crc(db, crc_err, sizeof(crc_err));
        CHECK(crc_rc == VX_ERR_CORRUPT);
        CHECK(strstr(crc_err, "CRC32 mismatch") != NULL);
    }

    /* Truncate underlying .vx file past header -> probing Bloom/RH mmap hits SIGBUS -> VX_ERR_IO */
    int fd = open(seg->file_path, O_RDWR);
    CHECK(fd >= 0);
    CHECK(ftruncate(fd, 64) == 0);
    close(fd);

    vx_pk_loc_t loc;
    vx_status_t lrc = vx_db_pk_lookup(cat->tables[0], 42ULL, &loc);
    CHECK(lrc == VX_ERR_IO);
    CHECK(vx_db_verify_all_segments_crc(db, crc_err, sizeof(crc_err)) == VX_ERR_IO);

    vx_owner_release(&cat->hdr);
    CHECK(vx_db_close(db) == VX_OK);
#else
    printf("[3/7] Skipping SIGBUS ftruncate test under TSan/Win32.\n");
#endif
}

/* ============================================================================
 * Test 4: Leveled Compaction (4 L0 -> L1 + >=25% Tombstones + Catch-Up Deletes)
 * ============================================================================ */
static void test_leveled_compaction_and_del_gc(void) {
    printf("[4/7] Testing 4-L0->L1 compaction, tombstone GC & delete catch-up...\n");
    const char *dir = "/tmp/vex_test_db_compact";
    reset_dir(dir);

    vx_db_t *db = NULL;
    CHECK(vx_db_open(dir, 1024u * 1024u, &db) == VX_OK);

    test_cmd_t create0 = { .cmd = TEST_CMD_CREATE_TABLE, .table_id = 0u, .ncols = 2u };
    CHECK(test_exec_tx_cmd(db, &create0, NULL) == VX_OK);
    test_register_table_manifest(db, 0u, 2u);

    /* Produce 4 L0 segments via 4 checkpoints (20 rows each = 80 rows total) */
    for (uint32_t b = 0; b < 4u; ++b) {
        vx_tx_t *tx = NULL;
        CHECK(vx_db_tx_begin(db, &tx) == VX_OK);
        for (uint32_t i = 0; i < 20u; ++i) {
            uint64_t pk = (uint64_t)(b * 20u + i + 1u);
            test_cmd_t c = make_put_cmd(0u, pk, (int64_t)(pk * 3u), NULL);
            CHECK(vx_tx_stage_op(tx, VX_WAL_OP_PUT_ROW, (const uint8_t *)&c, sizeof(c)) == VX_OK);
        }
        CHECK(vx_tx_commit(tx, NULL) == VX_OK);
        vx_tx_destroy(tx);
        CHECK(vx_db_checkpoint(db) == VX_OK);
    }

    /* Stop async compactor briefly or let vx_compactor_run_once run deterministically */
    bool c_did = false;
    while (vx_compactor_run_once(&db->compactor, &c_did) == VX_OK && c_did) {}

    vx_db_stats_t st;
    vx_db_stats(db, &st);
    CHECK(st.n_cold_segments == 1u);
    CHECK(st.n_l0_segments == 0u);

    vx_catalog_t *cat = vx_db_acquire_catalog(db);
    CHECK(cat->tables[0]->cold[0].meta.level == 1u);
    CHECK(cat->tables[0]->cold[0].meta.nrows == 80u);
    uint64_t old_l1_id = cat->tables[0]->cold[0].meta.segment_id;
    vx_owner_release(&cat->hdr);

    /* Delete 30/80 rows (37.5% >= 25% threshold) -> checkpoint writes _g1.del -> compaction GCs */
    vx_tx_t *dtx = NULL;
    CHECK(vx_db_tx_begin(db, &dtx) == VX_OK);
    for (uint64_t pk = 1ULL; pk <= 30ULL; ++pk) {
        test_cmd_t d = { .cmd = TEST_CMD_DEL, .table_id = 0u, .pk = pk };
        CHECK(vx_tx_stage_op(dtx, VX_WAL_OP_PUT_ROW, (const uint8_t *)&d, sizeof(d)) == VX_OK);
    }
    CHECK(vx_tx_commit(dtx, NULL) == VX_OK);
    vx_tx_destroy(dtx);
    CHECK(vx_db_checkpoint(db) == VX_OK);

    vx_db_stats(db, &st);
    CHECK(st.avg_tombstone_ratio > 0.25);

    while (vx_compactor_run_once(&db->compactor, &c_did) == VX_OK && c_did) {}

    vx_db_stats(db, &st);
    CHECK(st.n_cold_segments == 1u);
    CHECK(st.avg_tombstone_ratio == 0.0);

    cat = vx_db_acquire_catalog(db);
    CHECK(cat->tables[0]->cold[0].meta.nrows == 50u);
    CHECK(cat->tables[0]->cold[0].meta.live_rows == 50u);
    CHECK(cat->tables[0]->cold[0].meta.del_gen == 0ULL);

    char old_seg[PATH_MAX], old_del[PATH_MAX];
    CHECK(vx_seg_format_path(dir, old_l1_id, old_seg, sizeof(old_seg)) == VX_OK);
    CHECK(vx_del_format_path(dir, old_l1_id, 1ULL, old_del, sizeof(old_del)) == VX_OK);
    vx_owner_release(&cat->hdr);

    CHECK(vx_db_close(db) == VX_OK);

    /* Retired .vx and .del files must have been unlinked on catalog release */
    CHECK(!file_exists(old_seg));
    CHECK(!file_exists(old_del));

    /* Reopen & verify all 50 live keys remain and 30 deleted keys are gone */
    CHECK(vx_db_open(dir, 1024u * 1024u, &db) == VX_OK);
    cat = vx_db_acquire_catalog(db);
    for (uint64_t pk = 1ULL; pk <= 80ULL; ++pk) {
        vx_pk_loc_t loc;
        CHECK(vx_db_pk_lookup(cat->tables[0], pk, &loc) == VX_OK);
        CHECK(loc.found == (pk > 30ULL));
    }
    vx_owner_release(&cat->hdr);
    CHECK(vx_db_close(db) == VX_OK);
}

/* ============================================================================
 * Test 5: ACID Transactions (RYOW, Rebase Across WAL Rotate, Conflicts & Ring Wrap)
 * ============================================================================ */
static void test_transactions_rebase_and_conflicts(void) {
    printf("[5/7] Testing ACID TX RYOW, WAL-rotation rebase, conflicts & ring wrap...\n");
    const char *dir = "/tmp/vex_test_db_tx";
    reset_dir(dir);

    vx_db_t *db = NULL;
    CHECK(vx_db_open(dir, 4u * 1024u * 1024u, &db) == VX_OK);

    test_cmd_t c0 = { .cmd = TEST_CMD_CREATE_TABLE, .table_id = 0u, .ncols = 2u };
    test_cmd_t c1 = { .cmd = TEST_CMD_CREATE_TABLE, .table_id = 1u, .ncols = 2u };
    CHECK(test_exec_tx_cmd(db, &c0, NULL) == VX_OK);
    CHECK(test_exec_tx_cmd(db, &c1, NULL) == VX_OK);
    test_register_table_manifest(db, 0u, 2u);
    test_register_table_manifest(db, 1u, 2u);

    /* 1. RYOW + Rebase across disjoint commit AND checkpoint (WAL rotation!) */
    vx_tx_t *tx1 = NULL;
    CHECK(vx_db_tx_begin(db, &tx1) == VX_OK);
    test_cmd_t put_t0 = make_put_cmd(0u, 100ULL, 999, NULL);
    CHECK(vx_tx_stage_op(tx1, VX_WAL_OP_PUT_ROW, (const uint8_t *)&put_t0, sizeof(put_t0)) == VX_OK);

    /* External readers must not see uncommitted tx1 writes */
    vx_catalog_t *ext = vx_db_acquire_catalog(db);
    vx_pk_loc_t loc;
    CHECK(vx_db_pk_lookup(ext->tables[0], 100ULL, &loc) == VX_OK && !loc.found);
    vx_owner_release(&ext->hdr);

    /* TX snapshot MUST see uncommitted tx1 writes (RYOW) */
    vx_catalog_t *ryow = (vx_catalog_t *)vx_tx_read_snapshot(tx1);
    CHECK(vx_db_pk_lookup(ryow->tables[0], 100ULL, &loc) == VX_OK && loc.found);
    vx_owner_release(&ryow->hdr);

    /* Concurrent disjoint write on table 1 + checkpoint rotating WAL */
    test_cmd_t put_t1 = make_put_cmd(1u, 200ULL, 555, NULL);
    CHECK(test_exec_tx_cmd(db, &put_t1, NULL) == VX_OK);
    CHECK(vx_db_checkpoint(db) == VX_OK);

    /* Now commit tx1 -> rebases onto post-checkpoint post-t1 catalog + appends to new WAL! */
    uint64_t lsn1 = 0;
    CHECK(vx_tx_commit(tx1, &lsn1) == VX_OK && lsn1 > 0ULL);
    vx_tx_destroy(tx1);

    /* 2. Read/Write conflict detection */
    vx_tx_t *txA = NULL, *txB = NULL;
    CHECK(vx_db_tx_begin(db, &txA) == VX_OK);
    vx_tx_record_read(txA, 1ULL << 0); /* read table 0 */
    test_cmd_t putA = make_put_cmd(1u, 201ULL, 10, NULL); /* write table 1 */
    CHECK(vx_tx_stage_op(txA, VX_WAL_OP_PUT_ROW, (const uint8_t *)&putA, sizeof(putA)) == VX_OK);

    CHECK(vx_db_tx_begin(db, &txB) == VX_OK);
    test_cmd_t putB = make_put_cmd(0u, 101ULL, 20, NULL); /* write table 0 */
    CHECK(vx_tx_stage_op(txB, VX_WAL_OP_PUT_ROW, (const uint8_t *)&putB, sizeof(putB)) == VX_OK);
    CHECK(vx_tx_commit(txB, NULL) == VX_OK);
    vx_tx_destroy(txB);

    /* txA read table 0 which txB wrote -> must return VX_ERR_CONFLICT */
    CHECK(vx_tx_commit(txA, NULL) == VX_ERR_CONFLICT);
    vx_tx_destroy(txA);

    /* 3. Ring-buffer wraparound conflict check (> VX_COMMIT_HIST_CAP commits) */
    vx_tx_t *tx_stale = NULL;
    CHECK(vx_db_tx_begin(db, &tx_stale) == VX_OK);
    test_cmd_t putS = make_put_cmd(1u, 202ULL, 77, NULL);
    CHECK(vx_tx_stage_op(tx_stale, VX_WAL_OP_PUT_ROW, (const uint8_t *)&putS, sizeof(putS)) == VX_OK);

    const bool saved_sync = db->wal->sync_on_write;
    db->wal->sync_on_write = false; /* avoid 4100 hardware fdatasyncs in ring-wrap test */
    for (uint32_t i = 0; i < VX_COMMIT_HIST_CAP + 4u; ++i) {
        test_cmd_t bump = make_put_cmd(0u, 5000ULL + (i & 31u), (int64_t)i, NULL);
        CHECK(test_exec_tx_cmd(db, &bump, NULL) == VX_OK);
    }
    db->wal->sync_on_write = saved_sync;
    CHECK(vx_tx_commit(tx_stale, NULL) == VX_ERR_CONFLICT);
    vx_tx_destroy(tx_stale);

    /* 4. Rollback leaves state intact */
    vx_tx_t *txR = NULL;
    CHECK(vx_db_tx_begin(db, &txR) == VX_OK);
    test_cmd_t putR = make_put_cmd(1u, 203ULL, 88, NULL);
    CHECK(vx_tx_stage_op(txR, VX_WAL_OP_PUT_ROW, (const uint8_t *)&putR, sizeof(putR)) == VX_OK);
    vx_tx_rollback(txR);
    vx_tx_destroy(txR);

    CHECK(vx_db_close(db) == VX_OK);

    /* Reopen across WAL replay + checkpoint durability check */
    CHECK(vx_db_open(dir, 4u * 1024u * 1024u, &db) == VX_OK);
    ext = vx_db_acquire_catalog(db);
    CHECK(vx_db_pk_lookup(ext->tables[0], 100ULL, &loc) == VX_OK && loc.found);
    CHECK(vx_db_pk_lookup(ext->tables[0], 101ULL, &loc) == VX_OK && loc.found);
    CHECK(vx_db_pk_lookup(ext->tables[1], 200ULL, &loc) == VX_OK && loc.found);
    CHECK(vx_db_pk_lookup(ext->tables[1], 201ULL, &loc) == VX_OK && !loc.found);
    CHECK(vx_db_pk_lookup(ext->tables[1], 202ULL, &loc) == VX_OK && !loc.found);
    CHECK(vx_db_pk_lookup(ext->tables[1], 203ULL, &loc) == VX_OK && !loc.found);
    vx_owner_release(&ext->hdr);
    CHECK(vx_db_close(db) == VX_OK);
}

/* ============================================================================
 * Test 6: WAL Replay (Single Frame + TX_BATCH + Torn Tail + hot_bytes)
 * ============================================================================ */
static void test_wal_replay_and_torn_tail(void) {
    printf("[6/7] Testing cold-start WAL replay, torn-tail healing & hot_bytes accounting...\n");
    const char *dir = "/tmp/vex_test_db_wal_replay";
    reset_dir(dir);

    vx_db_t *db = NULL;
    CHECK(vx_db_open(dir, 2u * 1024u * 1024u, &db) == VX_OK);

    test_cmd_t c0 = { .cmd = TEST_CMD_CREATE_TABLE, .table_id = 0u, .ncols = 2u };
    CHECK(test_exec_tx_cmd(db, &c0, NULL) == VX_OK);
    test_register_table_manifest(db, 0u, 2u);
    CHECK(vx_db_checkpoint(db) == VX_OK);

    /* Append an autocommit single WAL frame (VX_WAL_OP_PUT_ROW) */
    test_cmd_t single = make_put_cmd(0u, 777ULL, 123, NULL);
    pthread_mutex_lock(&db->write_mu);
    vx_catalog_t *cur  = atomic_load_explicit(&db->published_cat, memory_order_relaxed);
    vx_catalog_t *next = NULL;
    uint64_t      tbit = 0ULL;
    size_t        hadd = 0u;
    CHECK(vx_exec_apply_cow_mutation(db, cur, VX_WAL_OP_PUT_ROW,
                                     (const uint8_t *)&single, sizeof(single),
                                     &next, &tbit, &hadd) == VX_OK);
    uint64_t next_lsn = db->lsn + 1ULL;
    CHECK(vx_wal_mgr_append(db->wal, next_lsn, VX_WAL_OP_PUT_ROW,
                            (const uint8_t *)&single, sizeof(single)) == VX_OK);
    db->tx_ops.publish_ebr(db, &next->hdr, next_lsn, tbit);
    atomic_fetch_add_explicit(&db->flusher.hot_bytes, hadd, memory_order_relaxed);
    pthread_mutex_unlock(&db->write_mu);

    /* Also append a TX batch WITHOUT checkpointing */
    test_cmd_t txp = make_put_cmd(0u, 888ULL, 456, NULL);
    CHECK(test_exec_tx_cmd(db, &txp, NULL) == VX_OK);

    uint64_t active_seq = db->wal->active_seq;
    vx_db_stats_t pre_st;
    vx_db_stats(db, &pre_st);
    CHECK(pre_st.hot_bytes > 0u);
    CHECK(vx_db_close(db) == VX_OK);

    /* Append 13 torn garbage bytes to the active WAL file */
    char wpath[PATH_MAX];
    snprintf(wpath, sizeof(wpath), "%s/wal_%06" PRIu64 ".log", dir, active_seq);
    int wfd = open(wpath, O_WRONLY | O_APPEND);
    CHECK(wfd >= 0);
    const uint8_t junk[13] = { 'V', 'X', 'W', '2', 1, 2, 3, 4, 5, 6, 7, 8, 9 };
    CHECK(write(wfd, junk, sizeof(junk)) == (ssize_t)sizeof(junk));
    close(wfd);

    /* Reopen: heals torn tail, replays both frames, preserves hot_bytes! */
    CHECK(vx_db_open(dir, 2u * 1024u * 1024u, &db) == VX_OK);
    vx_db_stats_t post_st;
    vx_db_stats(db, &post_st);
    CHECK(post_st.hot_bytes == pre_st.hot_bytes);

    vx_catalog_t *cat = vx_db_acquire_catalog(db);
    vx_pk_loc_t loc;
    CHECK(vx_db_pk_lookup(cat->tables[0], 777ULL, &loc) == VX_OK && loc.found);
    CHECK(vx_db_pk_lookup(cat->tables[0], 888ULL, &loc) == VX_OK && loc.found);
    vx_owner_release(&cat->hdr);

    CHECK(vx_db_close(db) == VX_OK);
}

/* ============================================================================
 * Test 7: Concurrent Multi-Thread EBR Readers + Writers + Checkpoints (TSan/ASan)
 * ============================================================================ */
typedef struct mt_ctx {
    vx_db_t     *db;
    _Atomic bool stop;
    _Atomic uint64_t reads_ok;
} mt_ctx_t;

static void *mt_reader_fn(void *arg) {
    mt_ctx_t *mc = (mt_ctx_t *)arg;
    uint64_t  pk = 1ULL;
    while (!atomic_load_explicit(&mc->stop, memory_order_acquire)) {
        vx_catalog_t *cat = vx_db_acquire_catalog(mc->db);
        if (cat && cat->n_tables > 0u) {
            vx_pk_loc_t loc;
            CHECK(vx_db_pk_lookup(cat->tables[0], pk, &loc) == VX_OK);
            atomic_fetch_add_explicit(&mc->reads_ok, 1ULL, memory_order_relaxed);
        }
        if (cat) vx_owner_release(&cat->hdr);
        pk = (pk % 40ULL) + 1ULL;
    }
    return NULL;
}

typedef struct mt_writer_arg {
    vx_db_t *db;
    uint32_t table_id;
    uint64_t base_pk;
} mt_writer_arg_t;

static void *mt_writer_fn(void *arg) {
    mt_writer_arg_t *wa = (mt_writer_arg_t *)arg;
    for (uint32_t i = 0; i < 40u; ++i) {
        test_cmd_t c = make_put_cmd(wa->table_id, wa->base_pk + i, (int64_t)i, "mt_val");
        vx_status_t st = test_exec_tx_cmd(wa->db, &c, NULL);
        CHECK(st == VX_OK || st == VX_ERR_MEMLIM);
        if (i == 15u || i == 30u) {
            (void)vx_db_checkpoint(wa->db);
        }
    }
    return NULL;
}

static void test_mt_ebr_tx_checkpoint_stress(void) {
    printf("[7/7] Testing concurrent EBR readers, disjoint writers & checkpoint stress...\n");
    const char *dir = "/tmp/vex_test_db_mt";
    reset_dir(dir);

    vx_db_t *db = NULL;
    CHECK(vx_db_open(dir, 512u * 1024u, &db) == VX_OK);

    test_cmd_t c0 = { .cmd = TEST_CMD_CREATE_TABLE, .table_id = 0u, .ncols = 3u };
    test_cmd_t c1 = { .cmd = TEST_CMD_CREATE_TABLE, .table_id = 1u, .ncols = 3u };
    CHECK(test_exec_tx_cmd(db, &c0, NULL) == VX_OK);
    CHECK(test_exec_tx_cmd(db, &c1, NULL) == VX_OK);
    test_register_table_manifest(db, 0u, 3u);
    test_register_table_manifest(db, 1u, 3u);

    mt_ctx_t ctx = { .db = db, .stop = false, .reads_ok = 0u };
    pthread_t readers[4];
    for (int i = 0; i < 4; ++i) {
        CHECK(pthread_create(&readers[i], NULL, mt_reader_fn, &ctx) == 0);
    }

    mt_writer_arg_t w0 = { .db = db, .table_id = 0u, .base_pk = 1ULL };
    mt_writer_arg_t w1 = { .db = db, .table_id = 1u, .base_pk = 1000ULL };
    pthread_t writers[2];
    CHECK(pthread_create(&writers[0], NULL, mt_writer_fn, &w0) == 0);
    CHECK(pthread_create(&writers[1], NULL, mt_writer_fn, &w1) == 0);

    for (int i = 0; i < 2; ++i) CHECK(pthread_join(writers[i], NULL) == 0);
    atomic_store_explicit(&ctx.stop, true, memory_order_release);
    for (int i = 0; i < 4; ++i) CHECK(pthread_join(readers[i], NULL) == 0);

    CHECK(atomic_load_explicit(&ctx.reads_ok, memory_order_acquire) > 0ULL);
    CHECK(vx_db_close(db) == VX_OK);
}

static vx_status_t db_test_on_idx_hit(void *ctx, uint32_t row_idx, bool *out_stop) {
    (void)row_idx;
    uint32_t *cnt = (uint32_t *)ctx;
    (*cnt)++;
    if (out_stop) *out_stop = false;
    return VX_OK;
}

static void test_companion_idx_lifecycle(void) {
    printf("[8/8] Testing companion .idx bundles across flush, compaction, unlink & reopen...\n");
    const char *dir = "/tmp/vex_test_db_idx_bundle";
    reset_dir(dir);

    vx_db_t *db = NULL;
    CHECK(vx_db_open(dir, 1024u * 1024u, &db) == VX_OK);

    test_register_table_manifest(db, 0u, 3u);

    /* Add a Hash secondary index (index_id=1 on col 1 "score") to MANIFEST and reopen */
    pthread_mutex_lock(&db->manifest_mu);
    vx_man_table_def_t *td = &db->manifest.tables[0];
    td->n_indexes = 1u;
    td->indexes   = (vx_man_index_def_t *)calloc(1u, sizeof(*td->indexes));
    CHECK(td->indexes != NULL);
    td->indexes[0].index_id   = 1u;
    td->indexes[0].ncols      = 1u;
    td->indexes[0].flags      = VX_IDX_FLAG_HASH;
    td->indexes[0].name       = strdup("idx_t0_score");
    td->indexes[0].col_ids    = (uint32_t *)malloc(sizeof(uint32_t));
    CHECK(td->indexes[0].name != NULL && td->indexes[0].col_ids != NULL);
    td->indexes[0].col_ids[0] = 1u;
    CHECK(vx_manifest_publish(db->dir_path, &db->manifest) == VX_OK);
    pthread_mutex_unlock(&db->manifest_mu);

    CHECK(vx_db_close(db) == VX_OK);
    db = NULL;

    CHECK(vx_db_open(dir, 1024u * 1024u, &db) == VX_OK);

    /* Flush 4 L0 segments (20 rows each) -> each must build companion seg_XXXXXXXX_i0001.idx */
    for (uint32_t b = 0; b < 4u; ++b) {
        vx_tx_t *tx = NULL;
        CHECK(vx_db_tx_begin(db, &tx) == VX_OK);
        for (uint32_t i = 0; i < 20u; ++i) {
            uint64_t pk = (uint64_t)(b * 20u + i + 1u);
            test_cmd_t c = make_put_cmd(0u, pk, (int64_t)(pk * 7u), "idx_row");
            CHECK(vx_tx_stage_op(tx, VX_WAL_OP_PUT_ROW, (const uint8_t *)&c, sizeof(c)) == VX_OK);
        }
        CHECK(vx_tx_commit(tx, NULL) == VX_OK);
        vx_tx_destroy(tx);
        CHECK(vx_db_checkpoint(db) == VX_OK);
    }

    char l0_idx_paths[4][PATH_MAX];
    vx_catalog_t *cat = vx_db_acquire_catalog(db);
    CHECK(cat->n_tables == 1u && cat->tables[0]->n_indexes == 1u);
    CHECK(cat->tables[0]->n_cold == 4u);

    uint8_t k8[8];
    vx_key_encode_i64(42LL * 7LL, k8);
    uint32_t l0_hits = 0u;
    for (uint32_t s = 0; s < 4u; ++s) {
        const vx_cold_seg_entry_t *ce = &cat->tables[0]->cold[s];
        CHECK(ce->n_sec_idxs == 1u && ce->sec_idxs != NULL && ce->sec_idxs[0] != NULL);
        CHECK(vx_idx_format_path(dir, ce->meta.segment_id, 1u,
                                 l0_idx_paths[s], sizeof(l0_idx_paths[s])) == VX_OK);
        CHECK(file_exists(l0_idx_paths[s]));

        CHECK(vx_idx_lookup_eq(ce->sec_idxs[0],
                               (const vx_delmap_t *const *)ce->chunk_delmaps,
                               k8, 8u, db_test_on_idx_hit, &l0_hits) == VX_OK);
    }
    CHECK(l0_hits == 1u);
    vx_owner_release(&cat->hdr);

    /* Compact 4 L0 -> L1: builds L1 .idx, retires 4 L0 .idx files */
    bool c_did = false;
    while (vx_compactor_run_once(&db->compactor, &c_did) == VX_OK && c_did) {}

    cat = vx_db_acquire_catalog(db);
    CHECK(cat->tables[0]->n_cold == 1u);
    CHECK(cat->tables[0]->cold[0].meta.level == 1u);
    CHECK(cat->tables[0]->cold[0].n_sec_idxs == 1u);
    CHECK(cat->tables[0]->cold[0].sec_idxs[0] != NULL);
    char l1_idx_path[PATH_MAX];
    CHECK(vx_idx_format_path(dir, cat->tables[0]->cold[0].meta.segment_id, 1u,
                             l1_idx_path, sizeof(l1_idx_path)) == VX_OK);
    CHECK(file_exists(l1_idx_path));
    uint32_t l1_hits = 0u;
    CHECK(vx_idx_lookup_eq(cat->tables[0]->cold[0].sec_idxs[0],
                           (const vx_delmap_t *const *)cat->tables[0]->cold[0].chunk_delmaps,
                           k8, 8u, db_test_on_idx_hit, &l1_hits) == VX_OK);
    CHECK(l1_hits == 1u);
    vx_owner_release(&cat->hdr);

    CHECK(vx_db_close(db) == VX_OK);
    for (uint32_t s = 0; s < 4u; ++s) {
        CHECK(!file_exists(l0_idx_paths[s]));
    }
    CHECK(file_exists(l1_idx_path));

    /* Reopen DB -> orphan sweep must preserve L1 .idx and initial catalog must mount it */
    CHECK(vx_db_open(dir, 1024u * 1024u, &db) == VX_OK);
    cat = vx_db_acquire_catalog(db);
    CHECK(cat->tables[0]->n_cold == 1u);
    CHECK(cat->tables[0]->cold[0].n_sec_idxs == 1u);
    CHECK(cat->tables[0]->cold[0].sec_idxs[0] != NULL);
    uint32_t reopen_hits = 0u;
    CHECK(vx_idx_lookup_eq(cat->tables[0]->cold[0].sec_idxs[0],
                           (const vx_delmap_t *const *)cat->tables[0]->cold[0].chunk_delmaps,
                           k8, 8u, db_test_on_idx_hit, &reopen_hits) == VX_OK);
    CHECK(reopen_hits == 1u);
    vx_owner_release(&cat->hdr);
    CHECK(vx_db_close(db) == VX_OK);
}

#if defined(VEX_ENABLE_OOM_INJECT) && VEX_ENABLE_OOM_INJECT
static void clear_dir_no_shell(const char *dir) {
    struct stat sb;
    if (stat(dir, &sb) != 0) {
        CHECK(mkdir(dir, 0755) == 0);
        return;
    }
    DIR *dp = opendir(dir);
    if (!dp) return;
    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char full[PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name);
        (void)unlink(full);
    }
    closedir(dp);
}

static vx_status_t oom_db_full_cycle(void *ctx) {
    (void)ctx;
    const char *dir = "/tmp/vex_test_db_oom";
    vx_oom_pause();
    clear_dir_no_shell(dir);
    vx_oom_resume();

    vx_db_t *db = NULL;
    vx_status_t st = vx_db_open(dir, 1024u * 1024u, &db);
    if (st != VX_OK) return st;
    db->wal->sync_on_write = false;

    vx_tx_t *tx = NULL;
    st = vx_db_tx_begin(db, &tx);
    if (st != VX_OK) { (void)vx_db_close(db); return st; }

    test_cmd_t c0 = { .cmd = TEST_CMD_CREATE_TABLE, .table_id = 0u, .ncols = 3u };
    st = vx_tx_stage_op(tx, VX_WAL_OP_PUT_ROW, (const uint8_t *)&c0, sizeof(c0));
    for (uint64_t pk = 1ULL; st == VX_OK && pk <= 3ULL; ++pk) {
        test_cmd_t put = make_put_cmd(0u, pk, (int64_t)pk, "oom_long_label_value");
        st = vx_tx_stage_op(tx, VX_WAL_OP_PUT_ROW, (const uint8_t *)&put, sizeof(put));
    }
    if (st == VX_OK) st = vx_tx_commit(tx, NULL);
    vx_tx_destroy(tx);
    if (st != VX_OK) { (void)vx_db_close(db); return st; }

    st = vx_db_checkpoint(db);
    if (st != VX_OK) { (void)vx_db_close(db); return st; }

    vx_catalog_t *cat = vx_db_acquire_catalog(db);
    if (cat && cat->n_tables > 0u) {
        vx_pk_loc_t loc;
        st = vx_db_pk_lookup(cat->tables[0], 2ULL, &loc);
        if (st == VX_OK && !loc.found) st = VX_ERR_CORRUPT;
    }
    if (cat) vx_owner_release(&cat->hdr);

    vx_db_stats_t stats;
    vx_db_stats(db, &stats);
    vx_status_t cst = vx_db_close(db);
    return (st != VX_OK) ? st : cst;
}

static void run_db_oom_sweep(void) {
    printf("[OOM] Running exhaustive k=1..N OOM sweep on vx_db lifecycle...\n");
    vx_oom_arm(0);
    vx_status_t base_st = oom_db_full_cycle(NULL);
    uint64_t    total   = g_vx_oom_tls.count;
    vx_oom_disarm();
    CHECK(base_st == VX_OK);

    for (uint64_t k = 1ULL; k <= total + 1ULL; ++k) {
        vx_oom_arm(k);
        vx_status_t st = oom_db_full_cycle(NULL);
        uint64_t    tr = g_vx_oom_tls.triggered;
        vx_oom_disarm();
        if (tr == 0ULL) {
            CHECK(st == VX_OK);
            break;
        }
        CHECK(st != VX_OK);
    }
    printf("[PASS] OOM sweep oom_db_full_cycle (%llu allocation sites verified)\n",
           (unsigned long long)total);
}
#endif

int main(void) {
    printf("=== Vex v2.0 Central Engine Glue (src/vx_db.c) Test Suite ===\n");
    test_lock_and_orphan_sweep_order();
    test_hot_cold_flush_and_pk_rebuild();
    test_sigbus_pk_lookup();
    test_leveled_compaction_and_del_gc();
    test_transactions_rebase_and_conflicts();
    test_wal_replay_and_torn_tail();
    test_mt_ebr_tx_checkpoint_stress();
    test_companion_idx_lifecycle();
#if defined(VEX_ENABLE_OOM_INJECT) && VEX_ENABLE_OOM_INJECT
    run_db_oom_sweep();
#endif
    printf("=== ALL vx_db TESTS PASSED SUCCESSFULLY ===\n");
    return 0;
}

