#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "vx_alloc.h"
#include "vx_hash_agg.h"

typedef struct vx_hagg_scan_g {
    vx_hagg_table_t *table;
    _Atomic uint32_t next_part;
} vx_hagg_scan_g_t;

typedef struct vx_hagg_scan_l {
    vx_hagg_table_t *table;
    uint32_t         cur_part;
    uint32_t         cur_row;
    vx_hagg_part_t   spilled_part;
} vx_hagg_scan_l_t;

static size_t vx_hagg_type_size(vx_type_t t) {
    switch (t) {
    case VX_TYPE_BOOL: return sizeof(uint8_t);
    case VX_TYPE_I64:  return sizeof(int64_t);
    case VX_TYPE_U64:  return sizeof(uint64_t);
    case VX_TYPE_F64:  return sizeof(double);
    case VX_TYPE_STR:  return sizeof(vx_strview_t);
    }
    return 8u;
}

static void vx_hagg_set_valid(uint64_t *val, uint32_t row) {
    val[row >> 6] |= (1ULL << (row & 63u));
}

static vx_type_t vx_hagg_out_type(const vx_hagg_table_t *t, uint32_t a) {
    vx_agg_kind_t kind = t->agg_kinds[a];
    vx_type_t     at   = t->agg_types ? t->agg_types[a] : VX_TYPE_I64;
    if (kind == VX_AGG_COUNT_STAR || kind == VX_AGG_COUNT) {
        return (at == VX_TYPE_U64) ? VX_TYPE_U64 : VX_TYPE_I64;
    }
    if (kind == VX_AGG_AVG) return VX_TYPE_F64;
    return at;
}

static bool vx_hagg_all_parts_empty(const vx_hagg_table_t *t) {
    for (uint32_t p = 0u; p < VX_HAGG_NPARTS; ++p) {
        if (t->parts[p].n_groups > 0u) return false;
    }
    return true;
}

static vx_op_res_t vx_hagg_emit_ungrouped_empty(const vx_hagg_table_t *t,
                                                vx_exec_ctx_t *ctx,
                                                vx_batch_t *out) {
    if (t->n_aggs > out->cap_cols) return VX_OP_ERR;
    vx_batch_reset(out);

    for (uint32_t a = 0u; a < t->n_aggs; ++a) {
        vx_agg_kind_t kind = t->agg_kinds[a];
        vx_vec_t     *col  = &out->cols[a];
        vx_type_t     vt   = vx_hagg_out_type(t, a);

        size_t esz  = vx_hagg_type_size(vt);
        void  *data = vx_arena_calloc(ctx->scratch, 1u, esz);
        if (!data) {
            vx_batch_reset(out);
            return VX_OP_OOM;
        }

        col->type     = vt;
        col->kind     = VX_VEC_FLAT;
        col->phys_len = 1u;
        col->data     = data;
        col->strpool  = NULL;

        if (kind == VX_AGG_COUNT_STAR || kind == VX_AGG_COUNT) {
            col->has_nulls = 0u;
            col->validity  = NULL;
        } else {
            uint64_t *val = (uint64_t *)vx_arena_calloc(ctx->scratch, 1u, sizeof(uint64_t));
            if (!val) {
                vx_batch_reset(out);
                return VX_OP_OOM;
            }
            col->has_nulls = 1u;
            col->validity  = val;
        }
        col->owner = vx_owner_retain(&ctx->scratch->hdr);
    }

    out->ncols           = t->n_aggs;
    out->sel.count       = 1u;
    out->sel.is_identity = true;
    return VX_OP_HAVE_MORE_OUTPUT;
}

static vx_status_t vx_hagg_scan_init_global(const vx_source_t *s, vx_exec_ctx_t *ctx,
                                            void **gstate) {
    (void)ctx;
    const vx_hagg_scan_cfg_t *cfg = (const vx_hagg_scan_cfg_t *)s->plan_cfg;
    if (!cfg || !cfg->table) return VX_ERR_INVALID;

    vx_hagg_scan_g_t *g = (vx_hagg_scan_g_t *)calloc(1u, sizeof(*g));
    if (!g) return VX_ERR_OOM;

    /* Logical table is heap-allocated and reference-counted via vx_owner_t */
    union { const vx_hagg_table_t *c; vx_hagg_table_t *m; } u = { .c = cfg->table };
    g->table = u.m;
    vx_owner_retain(&g->table->hdr);
    atomic_init(&g->next_part, 0u);

    *gstate = g;
    return VX_OK;
}

static vx_status_t vx_hagg_scan_init_local(const vx_source_t *s, vx_exec_ctx_t *ctx,
                                           void *gstate, void **lstate) {
    (void)s;
    (void)ctx;
    vx_hagg_scan_g_t *g = (vx_hagg_scan_g_t *)gstate;
    vx_hagg_scan_l_t *l = (vx_hagg_scan_l_t *)calloc(1u, sizeof(*l));
    if (!l) return VX_ERR_OOM;
    l->table    = g->table;
    l->cur_part = UINT32_MAX;
    l->cur_row  = 0u;
    *lstate = l;
    return VX_OK;
}

static vx_op_res_t vx_hagg_scan_next(const vx_source_t *s, vx_exec_ctx_t *ctx,
                                     void *gstate, void *lstate, vx_batch_t *out) {
    (void)s;
    vx_hagg_scan_g_t *g = (vx_hagg_scan_g_t *)gstate;
    vx_hagg_scan_l_t *l = (vx_hagg_scan_l_t *)lstate;
    vx_hagg_table_t  *t = g->table;

    for (;;) {
        if (ctx->cancelled && atomic_load_explicit(ctx->cancelled, memory_order_relaxed)) {
            if (t->is_spilled) vx_hagg_release_spilled_part(t, &l->spilled_part);
            return VX_OP_FINISHED;
        }

        const vx_hagg_part_t *pt = (l->cur_part < VX_HAGG_NPARTS)
            ? (t->is_spilled ? &l->spilled_part : &t->parts[l->cur_part])
            : NULL;

        if (!pt || l->cur_row >= pt->n_groups) {
            if (t->is_spilled) {
                vx_hagg_release_spilled_part(t, &l->spilled_part);
            }

            uint32_t pid = atomic_fetch_add_explicit(&g->next_part, 1u, memory_order_relaxed);
            if (pid >= VX_HAGG_NPARTS) {
                l->cur_part = UINT32_MAX;
                return VX_OP_FINISHED;
            }

            l->cur_part = pid;
            l->cur_row  = 0u;

            if (t->is_spilled) {
                vx_status_t mst = vx_hagg_materialize_spilled_part(t, pid, &l->spilled_part);
                if (mst != VX_OK) {
                    if (mst == VX_ERR_OOM) return VX_OP_OOM;
                    if (ctx->err && ctx->err->code == VX_OK) ctx->err->code = mst;
                    return VX_OP_ERR;
                }
                pt = &l->spilled_part;
            } else {
                pt = &t->parts[pid];
            }

            if (pt->n_groups == 0u) {
                if (pid == 0u && t->n_keys == 0u && !t->is_spilled && vx_hagg_all_parts_empty(t)) {
                    l->cur_part = UINT32_MAX;
                    return vx_hagg_emit_ungrouped_empty(t, ctx, out);
                }
                continue;
            }
        }

        uint32_t rem  = pt->n_groups - l->cur_row;
        uint32_t n    = (rem > VX_BATCH_CAP) ? VX_BATCH_CAP : rem;
        uint32_t base = l->cur_row;
        l->cur_row   += n;

        uint32_t total_cols = t->n_keys + t->n_aggs;
        if (total_cols > out->cap_cols) return VX_OP_ERR;
        vx_batch_reset(out);

        uint32_t nwords = (n + 63u) >> 6;

        /* Materialize grouping key columns */
        for (uint32_t k = 0u; k < t->n_keys; ++k) {
            vx_type_t  kt  = t->key_types[k];
            vx_vec_t  *col = &out->cols[k];
            size_t     esz = vx_hagg_type_size(kt);

            void     *data = vx_arena_calloc(ctx->scratch, n, esz);
            uint64_t *val  = (uint64_t *)vx_arena_calloc(ctx->scratch, nwords, sizeof(uint64_t));
            if (!data || !val) {
                vx_batch_reset(out);
                return VX_OP_OOM;
            }

            bool any_null = false;
            for (uint32_t r = 0u; r < n; ++r) {
                const vx_key_val_t *kv = &pt->keys[(size_t)(base + r) * t->n_keys + k];
                if (kv->is_null) {
                    any_null = true;
                    continue;
                }
                vx_hagg_set_valid(val, r);
                switch (kt) {
                case VX_TYPE_BOOL: ((uint8_t *)data)[r]      = kv->v.b ? 1u : 0u; break;
                case VX_TYPE_I64:  ((int64_t *)data)[r]      = kv->v.i64; break;
                case VX_TYPE_U64:  ((uint64_t *)data)[r]     = kv->v.u64; break;
                case VX_TYPE_F64:  ((double *)data)[r]       = kv->v.f64; break;
                case VX_TYPE_STR:  ((vx_strview_t *)data)[r] = kv->v.sv; break;
                }
            }

            col->type      = kt;
            col->kind      = VX_VEC_FLAT;
            col->phys_len  = n;
            col->data      = data;
            col->has_nulls = any_null ? 1u : 0u;
            col->validity  = any_null ? val : NULL;
            col->strpool   = (kt == VX_TYPE_STR) ? &pt->strpool : NULL;
            col->owner     = vx_owner_retain(&ctx->scratch->hdr);
        }

        /* Materialize aggregate output columns */
        for (uint32_t a = 0u; a < t->n_aggs; ++a) {
            vx_agg_kind_t kind = t->agg_kinds[a];
            vx_vec_t     *col  = &out->cols[t->n_keys + a];
            vx_type_t     vt   = vx_hagg_out_type(t, a);

            size_t    esz  = vx_hagg_type_size(vt);
            void     *data = vx_arena_calloc(ctx->scratch, n, esz);
            uint64_t *val  = (kind == VX_AGG_COUNT_STAR || kind == VX_AGG_COUNT)
                ? NULL
                : (uint64_t *)vx_arena_calloc(ctx->scratch, nwords, sizeof(uint64_t));
            if (!data || ((kind != VX_AGG_COUNT_STAR && kind != VX_AGG_COUNT) && !val)) {
                vx_batch_reset(out);
                return VX_OP_OOM;
            }

            bool any_null = false;
            for (uint32_t r = 0u; r < n; ++r) {
                const vx_agg_val_t *st = &pt->aggs[(size_t)(base + r) * t->n_aggs + a];
                if (kind == VX_AGG_COUNT_STAR || kind == VX_AGG_COUNT) {
                    if (vt == VX_TYPE_U64) ((uint64_t *)data)[r] = st->count;
                    else                   ((int64_t *)data)[r]  = (int64_t)st->count;
                    continue;
                }
                if (st->count == 0ULL) {
                    any_null = true;
                    continue;
                }
                vx_hagg_set_valid(val, r);
                if (kind == VX_AGG_SUM) {
                    switch (vt) {
                    case VX_TYPE_I64:  ((int64_t *)data)[r]  = st->v.i64; break;
                    case VX_TYPE_U64:  ((uint64_t *)data)[r] = st->v.u64; break;
                    case VX_TYPE_F64:  ((double *)data)[r]   = st->v.f64_sum.sum + st->v.f64_sum.comp; break;
                    case VX_TYPE_BOOL: ((uint8_t *)data)[r]  = st->v.u64 ? 1u : 0u; break;
                    default: break;
                    }
                } else if (kind == VX_AGG_AVG) {
                    ((double *)data)[r] = (st->v.f64_sum.sum + st->v.f64_sum.comp) / (double)st->count;
                } else {
                    /* VX_AGG_MIN / VX_AGG_MAX */
                    switch (vt) {
                    case VX_TYPE_BOOL: ((uint8_t *)data)[r]      = st->v.b ? 1u : 0u; break;
                    case VX_TYPE_I64:  ((int64_t *)data)[r]      = st->v.i64; break;
                    case VX_TYPE_U64:  ((uint64_t *)data)[r]     = st->v.u64; break;
                    case VX_TYPE_F64:  ((double *)data)[r]       = st->v.f64; break;
                    case VX_TYPE_STR:  ((vx_strview_t *)data)[r] = st->v.sv; break;
                    }
                }
            }

            col->type      = vt;
            col->kind      = VX_VEC_FLAT;
            col->phys_len  = n;
            col->data      = data;
            col->has_nulls = any_null ? 1u : 0u;
            col->validity  = any_null ? val : NULL;
            col->strpool   = (vt == VX_TYPE_STR) ? &pt->strpool : NULL;
            col->owner     = vx_owner_retain(&ctx->scratch->hdr);
        }

        out->ncols           = total_cols;
        out->sel.count       = n;
        out->sel.is_identity = true;
        return VX_OP_HAVE_MORE_OUTPUT;
    }
}

static void vx_hagg_scan_destroy_local(void *lstate) {
    vx_hagg_scan_l_t *l = (vx_hagg_scan_l_t *)lstate;
    if (!l) return;
    if (l->table && l->table->is_spilled) {
        vx_hagg_release_spilled_part(l->table, &l->spilled_part);
    }
    free(l);
}

static void vx_hagg_scan_destroy_global(void *gstate) {
    vx_hagg_scan_g_t *g = (vx_hagg_scan_g_t *)gstate;
    if (!g) return;
    if (g->table) vx_owner_release(&g->table->hdr);
    free(g);
}

const vx_source_vtbl_t VX_SOURCE_HASH_AGG_SCAN = {
    .name           = "HashAggScan",
    .init_global    = vx_hagg_scan_init_global,
    .init_local     = vx_hagg_scan_init_local,
    .next_batch     = vx_hagg_scan_next,
    .destroy_local  = vx_hagg_scan_destroy_local,
    .destroy_global = vx_hagg_scan_destroy_global
};
