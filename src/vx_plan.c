#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vx_plan.h"

#define VX_COST_SEQ_CHUNK      1.0    /* cost unit: 1 sequential SIMD 4096-row chunk scan */
#define VX_COST_RANDOM_ROW     0.015  /* cost unit: 1 random row fetch via index */
#define VX_COST_PK_POINT       0.5    /* cost unit: 1 tiered PK lookup */
#define VX_COST_HASH_PROBE     1.0    /* cost unit: 1 secondary Hash .idx probe */
#define VX_COST_ART_TRAVERSE   2.5    /* cost unit: 1 ART tree descent per cold segment */
#define VX_SEL_HASH_THRESHOLD  0.05   /* pick HashIdxScan below 5% selectivity */
#define VX_SEL_ART_THRESHOLD   0.02   /* pick ARTScan below 2% selectivity */

/* ============================================================================
 * 1. Table Metadata & Zone-Map Pruning Helpers (Sound for NULL, NaN & str4)
 * ============================================================================ */
static const vx_plan_table_meta_t *vx_find_tmeta(const vx_plan_table_meta_t *tables,
                                                 uint32_t n_tables, uint32_t table_id) {
    if (!tables) return NULL;
    for (uint32_t i = 0; i < n_tables; ++i) {
        if (tables[i].state && tables[i].state->table_id == table_id) return &tables[i];
    }
    return NULL;
}

static uint64_t vx_table_live_rows(const vx_table_state_t *ts, uint32_t *out_total_chunks) {
    uint64_t live   = 0ULL;
    uint32_t chunks = 0u;
    if (!ts) {
        if (out_total_chunks) *out_total_chunks = 0u;
        return 0ULL;
    }

    for (uint32_t h = 0; h < ts->n_hot; ++h) {
        chunks++;
        if (ts->hot[h].delmap) live += ts->hot[h].delmap->live_count;
        else if (ts->hot[h].chunk) live += ts->hot[h].chunk->nrows;
    }
    for (uint32_t s = 0; s < ts->n_cold; ++s) {
        live   += ts->cold[s].meta.live_rows;
        chunks += ts->cold[s].nchunks;
    }
    if (out_total_chunks) *out_total_chunks = chunks;
    return live;
}

static uint32_t vx_table_avg_row_bytes(const vx_table_state_t *ts) {
    if (!ts || ts->ncols == 0u || !ts->col_types) return 16u;
    uint32_t bytes = 0u;
    for (uint32_t c = 0; c < ts->ncols; ++c) {
        switch (ts->col_types[c]) {
        case VX_TYPE_BOOL: bytes += 1u;  break;
        case VX_TYPE_I64:
        case VX_TYPE_U64:
        case VX_TYPE_F64:  bytes += 8u;  break;
        case VX_TYPE_STR:  bytes += 24u; break; /* 16B view + avg out-of-line bytes */
        }
    }
    return bytes ? bytes : 8u;
}

static void vx_lit_str4(const vx_lit_val_t *lit, uint8_t out[4]) {
    memset(out, 0, 4u);
    if (lit->v.str.bytes && lit->v.str.len > 0) {
        size_t m = (lit->v.str.len < 4) ? (size_t)lit->v.str.len : 4u;
        memcpy(out, lit->v.str.bytes, m);
    }
}

/* Returns false ONLY when it is mathematically guaranteed that 0 rows in `z` can match `p`. */
static bool vx_zone_may_match(const vx_zone_t *z, vx_type_t col_type, const vx_lpred_t *p) {
    if (p->kind == VX_PRED_CONST_BOOL) return p->const_val;
    if (p->kind == VX_PRED_GENERAL)    return true;
    if (p->kind == VX_PRED_IS_NULL)    return z->null_count > 0u;
    if (p->kind == VX_PRED_IS_NOTNULL) return z->has_bounds != 0u;

    /* VX_PRED_CMP_LIT: NULLs never satisfy comparisons */
    if (!z->has_bounds) return false;

    const vx_cmp_op_t op = p->op;
    switch (col_type) {
    case VX_TYPE_BOOL: {
        uint64_t lit = p->lit.v.b ? 1ULL : 0ULL;
        uint64_t mn  = z->min_val.u64;
        uint64_t mx  = z->max_val.u64;
        switch (op) {
        case VX_CMP_EQ: return lit >= mn && lit <= mx;
        case VX_CMP_NE: return !(mn == lit && mx == lit);
        case VX_CMP_LT: return mn <  lit;
        case VX_CMP_LE: return mn <= lit;
        case VX_CMP_GT: return mx >  lit;
        case VX_CMP_GE: return mx >= lit;
        }
        break;
    }
    case VX_TYPE_I64: {
        int64_t lit = p->lit.v.i64;
        int64_t mn  = z->min_val.i64;
        int64_t mx  = z->max_val.i64;
        switch (op) {
        case VX_CMP_EQ: return lit >= mn && lit <= mx;
        case VX_CMP_NE: return !(mn == lit && mx == lit);
        case VX_CMP_LT: return mn <  lit;
        case VX_CMP_LE: return mn <= lit;
        case VX_CMP_GT: return mx >  lit;
        case VX_CMP_GE: return mx >= lit;
        }
        break;
    }
    case VX_TYPE_U64: {
        uint64_t lit = p->lit.v.u64;
        uint64_t mn  = z->min_val.u64;
        uint64_t mx  = z->max_val.u64;
        switch (op) {
        case VX_CMP_EQ: return lit >= mn && lit <= mx;
        case VX_CMP_NE: return !(mn == lit && mx == lit);
        case VX_CMP_LT: return mn <  lit;
        case VX_CMP_LE: return mn <= lit;
        case VX_CMP_GT: return mx >  lit;
        case VX_CMP_GE: return mx >= lit;
        }
        break;
    }
    case VX_TYPE_F64: {
        double lit = p->lit.v.f64;
        if (isnan(lit)) return (op == VX_CMP_NE);
        double mn = z->min_val.f64;
        double mx = z->max_val.f64;
        switch (op) {
        case VX_CMP_EQ: return lit >= mn && lit <= mx;
        case VX_CMP_NE: return !(mn == lit && mx == lit);
        case VX_CMP_LT: return mn <  lit;
        case VX_CMP_LE: return mn <= lit;
        case VX_CMP_GT: return mx >  lit;
        case VX_CMP_GE: return mx >= lit;
        }
        break;
    }
    case VX_TYPE_STR: {
        uint8_t p4[4];
        vx_lit_str4(&p->lit, p4);
        int cmp_min = memcmp(z->min_val.str4, p4, 4u);
        int cmp_max = memcmp(z->max_val.str4, p4, 4u);
        /* Equal 4-byte prefixes can still differ past byte 3, so only strict bounds prune. */
        switch (op) {
        case VX_CMP_EQ: return cmp_min <= 0 && cmp_max >= 0;
        case VX_CMP_NE: return true;
        case VX_CMP_LT:
        case VX_CMP_LE: return cmp_min <= 0;
        case VX_CMP_GT:
        case VX_CMP_GE: return cmp_max >= 0;
        }
        break;
    }
    }
    return true;
}

static inline vx_type_t vx_resolve_col_type(const vx_table_state_t *ts,
                                            const vx_chunk_t *ch, uint32_t col_idx) {
    if (ts && ts->col_types && col_idx < ts->ncols) return ts->col_types[col_idx];
    return ch->cols[col_idx].type;
}

/* Evaluates conjunctive pushed predicates against all Hot + Cold chunk zone maps. */
static uint32_t vx_count_surviving_chunks(const vx_table_state_t *ts,
                                          const vx_lpred_t *preds, uint32_t n_preds,
                                          uint32_t *out_total_chunks) {
    uint32_t total = 0u;
    uint32_t kept  = 0u;
    if (!ts) {
        if (out_total_chunks) *out_total_chunks = 0u;
        return 0u;
    }

    /* Hot RAM chunks */
    for (uint32_t h = 0; h < ts->n_hot; ++h) {
        total++;
        const vx_chunk_t *ch = ts->hot[h].chunk;
        if (!ch || ch->nrows == 0u) continue;
        if (ts->hot[h].delmap && ts->hot[h].delmap->live_count == 0u) continue;

        bool ok = true;
        for (uint32_t i = 0; i < n_preds && ok; ++i) {
            const vx_lpred_t *p = &preds[i];
            if (p->kind == VX_PRED_GENERAL) continue;
            if (p->kind == VX_PRED_CONST_BOOL) { ok = p->const_val; continue; }
            if (p->col_idx < ch->ncols && ch->cols) {
                ok = vx_zone_may_match(&ch->cols[p->col_idx].zone,
                                       vx_resolve_col_type(ts, ch, p->col_idx), p);
            }
        }
        if (ok) kept++;
    }

    /* Cold mmap .vx segments: test segment-level zone first, then per-4096-row chunk zones */
    for (uint32_t s = 0; s < ts->n_cold; ++s) {
        const vx_cold_seg_entry_t *ce = &ts->cold[s];
        total += ce->nchunks;
        if (ce->meta.live_rows == 0u || !ce->seg || !ce->seg->col_dir || !ce->seg->file_hdr) continue;

        bool seg_ok = true;
        for (uint32_t i = 0; i < n_preds && seg_ok; ++i) {
            const vx_lpred_t *p = &preds[i];
            if (p->kind == VX_PRED_GENERAL) continue;
            if (p->kind == VX_PRED_CONST_BOOL) { seg_ok = p->const_val; continue; }
            if (p->col_idx < ce->seg->file_hdr->ncols) {
                vx_type_t ct = (ts->col_types && p->col_idx < ts->ncols)
                                   ? ts->col_types[p->col_idx]
                                   : (vx_type_t)ce->seg->col_dir[p->col_idx].type;
                seg_ok = vx_zone_may_match(&ce->seg->col_dir[p->col_idx].seg_zone, ct, p);
            }
        }
        if (!seg_ok) continue; /* entire segment pruned in O(1) */
        if (!ce->seg->chunk_views) continue;

        for (uint32_t k = 0; k < ce->nchunks && k < ce->seg->nchunks; ++k) {
            const vx_chunk_t *cv = ce->seg->chunk_views[k];
            if (!cv || cv->nrows == 0u) continue;
            if (ce->chunk_delmaps && ce->chunk_delmaps[k] && ce->chunk_delmaps[k]->live_count == 0u) {
                continue;
            }
            bool ok = true;
            for (uint32_t i = 0; i < n_preds && ok; ++i) {
                const vx_lpred_t *p = &preds[i];
                if (p->kind == VX_PRED_GENERAL) continue;
                if (p->kind == VX_PRED_CONST_BOOL) { ok = p->const_val; continue; }
                if (p->col_idx < cv->ncols && cv->cols) {
                    ok = vx_zone_may_match(&cv->cols[p->col_idx].zone,
                                           vx_resolve_col_type(ts, cv, p->col_idx), p);
                }
            }
            if (ok) kept++;
        }
    }

    if (out_total_chunks) *out_total_chunks = total;
    return kept;
}

/* ============================================================================
 * 2. Contradiction Detection & Constant Folding on Conjunctive Predicates
 * ============================================================================ */
static int vx_cmp_lit_same_type(const vx_lit_val_t *a, const vx_lit_val_t *b) {
    switch (a->type) {
    case VX_TYPE_BOOL: return (a->v.b != 0) - (b->v.b != 0);
    case VX_TYPE_I64:  return (a->v.i64 < b->v.i64) ? -1 : (a->v.i64 > b->v.i64 ? 1 : 0);
    case VX_TYPE_U64:  return (a->v.u64 < b->v.u64) ? -1 : (a->v.u64 > b->v.u64 ? 1 : 0);
    case VX_TYPE_F64:  return (a->v.f64 < b->v.f64) ? -1 : (a->v.f64 > b->v.f64 ? 1 : 0);
    case VX_TYPE_STR: {
        int32_t m = (a->v.str.len < b->v.str.len) ? a->v.str.len : b->v.str.len;
        if (m > 0 && a->v.str.bytes && b->v.str.bytes) {
            int c = memcmp(a->v.str.bytes, b->v.str.bytes, (size_t)m);
            if (c != 0) return c;
        }
        return (a->v.str.len < b->v.str.len) ? -1 : (a->v.str.len > b->v.str.len ? 1 : 0);
    }
    }
    return 0;
}

/* Detects provably unsatisfiable conjuncts (WHERE false, col==1 && col==2, col>10 && col<5,
 * col == NULL && col > 0, or ordered comparison against NaN). */
static bool vx_preds_are_contradictory(const vx_lpred_t *preds, uint32_t n_preds) {
    for (uint32_t i = 0; i < n_preds; ++i) {
        const vx_lpred_t *a = &preds[i];
        if (a->kind == VX_PRED_CONST_BOOL && !a->const_val) return true;
        if (a->kind == VX_PRED_CMP_LIT && a->lit.type == VX_TYPE_F64 &&
            isnan(a->lit.v.f64) && a->op != VX_CMP_NE) {
            return true;
        }

        for (uint32_t j = i + 1u; j < n_preds; ++j) {
            const vx_lpred_t *b = &preds[j];
            if (a->kind == VX_PRED_GENERAL || b->kind == VX_PRED_GENERAL) continue;
            if (a->kind == VX_PRED_CONST_BOOL || b->kind == VX_PRED_CONST_BOOL) continue;
            if (a->col_idx != b->col_idx) continue;

            if ((a->kind == VX_PRED_IS_NULL && b->kind != VX_PRED_IS_NULL) ||
                (b->kind == VX_PRED_IS_NULL && a->kind != VX_PRED_IS_NULL)) {
                return true;
            }
            if (a->kind != VX_PRED_CMP_LIT || b->kind != VX_PRED_CMP_LIT) continue;
            if (a->lit.type != b->lit.type) continue;

            /* Any surviving NaN comparison here is VX_CMP_NE (x != NaN), which never contradicts */
            if (a->lit.type == VX_TYPE_F64 && (isnan(a->lit.v.f64) || isnan(b->lit.v.f64))) {
                continue;
            }

            int cmp = vx_cmp_lit_same_type(&a->lit, &b->lit);
            if (a->op == VX_CMP_EQ && b->op == VX_CMP_EQ && cmp != 0) return true;
            if (a->op == VX_CMP_EQ && b->op == VX_CMP_NE && cmp == 0) return true;
            if (b->op == VX_CMP_EQ && a->op == VX_CMP_NE && cmp == 0) return true;

            /* Lower vs upper bound conflict */
            bool a_lo = (a->op == VX_CMP_GT || a->op == VX_CMP_GE || a->op == VX_CMP_EQ);
            bool b_hi = (b->op == VX_CMP_LT || b->op == VX_CMP_LE || b->op == VX_CMP_EQ);
            if (a_lo && b_hi) {
                bool strict = (a->op == VX_CMP_GT || b->op == VX_CMP_LT);
                if (cmp > 0 || (cmp == 0 && strict)) return true;
            }
            bool b_lo = (b->op == VX_CMP_GT || b->op == VX_CMP_GE || b->op == VX_CMP_EQ);
            bool a_hi = (a->op == VX_CMP_LT || a->op == VX_CMP_LE || a->op == VX_CMP_EQ);
            if (b_lo && a_hi) {
                bool strict = (b->op == VX_CMP_GT || a->op == VX_CMP_LT);
                if (cmp < 0 || (cmp == 0 && strict)) return true;
            }
        }
    }
    return false;
}

/* ============================================================================
 * 3. Logical Rewrite Passes (Arena-Allocated, Non-Destructive)
 * ============================================================================ */
static vx_status_t vx_append_preds(vx_arena_t *a, vx_lpred_t **io_arr, uint32_t *io_cnt,
                                   const vx_lpred_t *add, uint32_t n_add) {
    if (n_add == 0u) return VX_OK;
    if (n_add > UINT32_MAX - *io_cnt) return VX_ERR_INVALID;
    uint32_t    tot  = *io_cnt + n_add;
    vx_lpred_t *next = (vx_lpred_t *)vx_arena_alloc(a, (size_t)tot * sizeof(*next));
    if (!next) return VX_ERR_OOM;
    if (*io_cnt > 0u && *io_arr) memcpy(next, *io_arr, (size_t)(*io_cnt) * sizeof(*next));
    memcpy(next + *io_cnt, add, (size_t)n_add * sizeof(*next));
    *io_arr = next;
    *io_cnt = tot;
    return VX_OK;
}

/* Shallow-clones a logical node and its mutable node_cfg struct into plan_arena so input IR is never mutated. */
static vx_status_t vx_clone_lplan_node(vx_arena_t *a, const vx_lplan_t *src, vx_lplan_t **out_copy) {
    if (!src) { *out_copy = NULL; return VX_OK; }
    vx_lplan_t *cp = (vx_lplan_t *)vx_arena_calloc(a, 1u, sizeof(*cp));
    if (!cp) return VX_ERR_OOM;
    *cp = *src;

    if (src->node_cfg) {
        size_t cfg_sz = 0u;
        switch (src->kind) {
        case VX_LOP_SCAN:    cfg_sz = sizeof(vx_lscan_cfg_t);    break;
        case VX_LOP_FILTER:  cfg_sz = sizeof(vx_lfilter_cfg_t);  break;
        case VX_LOP_PROJECT: cfg_sz = sizeof(vx_lproject_cfg_t); break;
        case VX_LOP_JOIN:    cfg_sz = sizeof(vx_ljoin_cfg_t);    break;
        case VX_LOP_AGG:     cfg_sz = sizeof(vx_lagg_cfg_t);     break;
        case VX_LOP_SORT:    cfg_sz = sizeof(vx_lsort_cfg_t);    break;
        case VX_LOP_SLICE:   cfg_sz = sizeof(vx_lslice_cfg_t);   break;
        case VX_LOP_TOPK:    cfg_sz = sizeof(vx_ltopk_cfg_t);    break;
        }
        if (cfg_sz > 0u) {
            void *cfg_cp = vx_arena_alloc(a, cfg_sz);
            if (!cfg_cp) return VX_ERR_OOM;
            memcpy(cfg_cp, src->node_cfg, cfg_sz);
            cp->node_cfg = cfg_cp;
        }
    }

    *out_copy = cp;
    return VX_OK;
}

static vx_status_t vx_wrap_filter(vx_arena_t *a, vx_lplan_t *child,
                                  const vx_lpred_t *preds, uint32_t n_preds,
                                  vx_lplan_t **out) {
    if (n_preds == 0u) { *out = child; return VX_OK; }
    vx_lplan_t       *f  = (vx_lplan_t *)vx_arena_calloc(a, 1u, sizeof(*f));
    vx_lfilter_cfg_t *fc = (vx_lfilter_cfg_t *)vx_arena_calloc(a, 1u, sizeof(*fc));
    vx_lpred_t       *cp = (vx_lpred_t *)vx_arena_alloc(a, (size_t)n_preds * sizeof(*cp));
    if (!f || !fc || !cp) return VX_ERR_OOM;

    memcpy(cp, preds, (size_t)n_preds * sizeof(*cp));
    fc->preds   = cp;
    fc->n_preds = n_preds;
    f->kind     = VX_LOP_FILTER;
    f->left     = child;
    f->node_cfg = fc;
    *out        = f;
    return VX_OK;
}

/* Pass 1: Predicate Pushdown + Constant Folding + Short-Circuit Empty Scans */
static vx_status_t vx_pass_pushdown_preds(vx_arena_t *a, const vx_lplan_t *node_in,
                                          const vx_lpred_t *incoming, uint32_t n_in,
                                          vx_lplan_t **out_node) {
    if (!node_in) { *out_node = NULL; return VX_OK; }

    /* Drop tautological `CONST_BOOL(true)` predicates before pushing */
    vx_lpred_t *active   = NULL;
    uint32_t    n_active = 0u;
    if (n_in > 0u) {
        active = (vx_lpred_t *)vx_arena_alloc(a, (size_t)n_in * sizeof(*active));
        if (!active) return VX_ERR_OOM;
        for (uint32_t i = 0; i < n_in; ++i) {
            if (incoming[i].kind == VX_PRED_CONST_BOOL && incoming[i].const_val) continue;
            active[n_active++] = incoming[i];
        }
    }

    if (node_in->kind == VX_LOP_FILTER) {
        /* Merge consecutive filters and push combined conjuncts downward */
        const vx_lfilter_cfg_t *fc = (const vx_lfilter_cfg_t *)node_in->node_cfg;
        if (!fc) return VX_ERR_INVALID;
        vx_status_t st = vx_append_preds(a, &active, &n_active, fc->preds, fc->n_preds);
        if (st != VX_OK) return st;
        return vx_pass_pushdown_preds(a, node_in->left, active, n_active, out_node);
    }

    vx_lplan_t *node = NULL;
    vx_status_t st   = vx_clone_lplan_node(a, node_in, &node);
    if (st != VX_OK) return st;

    switch (node->kind) {
    case VX_LOP_SCAN: {
        vx_lscan_cfg_t *sc = (vx_lscan_cfg_t *)node->node_cfg;
        if (!sc) return VX_ERR_INVALID;
        if (sc->n_pushed_preds > 0u && sc->pushed_preds) {
            vx_lpred_t *orig_p = sc->pushed_preds;
            uint32_t    orig_n = sc->n_pushed_preds;
            sc->pushed_preds   = NULL;
            sc->n_pushed_preds = 0u;
            st = vx_append_preds(a, &sc->pushed_preds, &sc->n_pushed_preds, orig_p, orig_n);
            if (st != VX_OK) return st;
        }
        st = vx_append_preds(a, &sc->pushed_preds, &sc->n_pushed_preds, active, n_active);
        if (st != VX_OK) return st;

        if (vx_preds_are_contradictory(sc->pushed_preds, sc->n_pushed_preds)) {
            sc->short_circuit_empty = true;
        }
        *out_node = node;
        return VX_OK;
    }

    case VX_LOP_PROJECT: {
        /* Push predicates that reference ONLY pass-through projected columns; remap indices */
        const vx_lproject_cfg_t *pc = (const vx_lproject_cfg_t *)node->node_cfg;
        if (!pc) return VX_ERR_INVALID;
        vx_lpred_t *push = n_active ? (vx_lpred_t *)vx_arena_alloc(a, (size_t)n_active * sizeof(*push)) : NULL;
        vx_lpred_t *stay = n_active ? (vx_lpred_t *)vx_arena_alloc(a, (size_t)n_active * sizeof(*stay)) : NULL;
        if (n_active && (!push || !stay)) return VX_ERR_OOM;

        uint32_t n_push = 0u, n_stay = 0u;
        for (uint32_t i = 0; i < n_active; ++i) {
            vx_lpred_t p = active[i];
            if (p.kind == VX_PRED_CONST_BOOL && !p.const_val) {
                push[n_push++] = p;
            } else if ((p.kind == VX_PRED_CMP_LIT || p.kind == VX_PRED_IS_NULL ||
                        p.kind == VX_PRED_IS_NOTNULL) &&
                       p.col_idx < pc->n_out_cols && pc->in_col_map &&
                       pc->in_col_map[p.col_idx] != UINT32_MAX) {
                uint32_t mapped = pc->in_col_map[p.col_idx];
                p.col_idx       = mapped;
                vx_cm_clear(&p.cols_used);
                vx_cm_set(&p.cols_used, mapped);
                push[n_push++] = p;
            } else {
                stay[n_stay++] = p;
            }
        }

        st = vx_pass_pushdown_preds(a, node->left, push, n_push, &node->left);
        if (st != VX_OK) return st;
        return vx_wrap_filter(a, node, stay, n_stay, out_node);
    }

    case VX_LOP_JOIN: {
        /* Split conjuncts into Left-only, Right-only (INNER only), and post-join residuals */
        const vx_ljoin_cfg_t *jc = (const vx_ljoin_cfg_t *)node->node_cfg;
        if (!jc) return VX_ERR_INVALID;
        vx_colmask_t left_mask, right_mask;
        vx_cm_clear(&left_mask);
        vx_cm_clear(&right_mask);
        for (uint32_t c = 0; c < jc->left_ncols; ++c) vx_cm_set(&left_mask, c);
        for (uint32_t c = 0; c < jc->right_ncols; ++c) vx_cm_set(&right_mask, jc->left_ncols + c);

        vx_lpred_t *to_l = n_active ? (vx_lpred_t *)vx_arena_alloc(a, (size_t)n_active * sizeof(*to_l)) : NULL;
        vx_lpred_t *to_r = n_active ? (vx_lpred_t *)vx_arena_alloc(a, (size_t)n_active * sizeof(*to_r)) : NULL;
        vx_lpred_t *stay = n_active ? (vx_lpred_t *)vx_arena_alloc(a, (size_t)n_active * sizeof(*stay)) : NULL;
        if (n_active && (!to_l || !to_r || !stay)) return VX_ERR_OOM;

        uint32_t n_l = 0u, n_r = 0u, n_s = 0u;
        for (uint32_t i = 0; i < n_active; ++i) {
            vx_lpred_t p = active[i];
            if (p.kind != VX_PRED_CONST_BOOL && vx_cm_count(&p.cols_used) > 0u &&
                vx_cm_subset(&p.cols_used, &left_mask)) {
                to_l[n_l++] = p;
            } else if (jc->join_type == VX_JOIN_INNER && p.kind != VX_PRED_CONST_BOOL &&
                       vx_cm_count(&p.cols_used) > 0u &&
                       vx_cm_subset(&p.cols_used, &right_mask)) {
                /* Shift right-side column indices down by jc->left_ncols */
                if (p.kind == VX_PRED_CMP_LIT || p.kind == VX_PRED_IS_NULL ||
                    p.kind == VX_PRED_IS_NOTNULL) {
                    p.col_idx -= jc->left_ncols;
                }
                vx_colmask_t shifted;
                vx_cm_clear(&shifted);
                for (uint32_t c = 0; c < jc->right_ncols; ++c) {
                    if (vx_cm_test(&p.cols_used, jc->left_ncols + c)) vx_cm_set(&shifted, c);
                }
                p.cols_used  = shifted;
                to_r[n_r++]  = p;
            } else {
                stay[n_s++] = p;
            }
        }

        st = vx_pass_pushdown_preds(a, node->left, to_l, n_l, &node->left);
        if (st == VX_OK) st = vx_pass_pushdown_preds(a, node->right, to_r, n_r, &node->right);
        if (st != VX_OK) return st;
        return vx_wrap_filter(a, node, stay, n_s, out_node);
    }

    case VX_LOP_SORT: {
        /* Filters commute cleanly below SORT (never below SLICE/TOPK/AGG) */
        st = vx_pass_pushdown_preds(a, node->left, active, n_active, &node->left);
        if (st != VX_OK) return st;
        *out_node = node;
        return VX_OK;
    }

    default: {
        /* SLICE, TOPK, AGG are pushdown barriers (HAVING filters stay above AGG) */
        st = vx_pass_pushdown_preds(a, node->left, NULL, 0u, &node->left);
        if (st != VX_OK) return st;
        return vx_wrap_filter(a, node, active, n_active, out_node);
    }
    }
}

/* Pass 2: Top-Down Projection Pushdown (computes required_cols + Scan eager_cols) */
static void vx_pass_pushdown_proj(vx_lplan_t *node, vx_colmask_t req) {
    if (!node) return;
    node->required_cols = req;

    switch (node->kind) {
    case VX_LOP_SCAN: {
        vx_lscan_cfg_t *sc = (vx_lscan_cfg_t *)node->node_cfg;
        vx_cm_clear(&sc->eager_cols);
        for (uint32_t i = 0; i < sc->n_pushed_preds; ++i) {
            vx_cm_or(&sc->eager_cols, &sc->pushed_preds[i].cols_used);
        }
        vx_cm_or(&node->required_cols, &sc->eager_cols);
        break;
    }
    case VX_LOP_FILTER: {
        const vx_lfilter_cfg_t *fc = (const vx_lfilter_cfg_t *)node->node_cfg;
        for (uint32_t i = 0; i < fc->n_preds; ++i) vx_cm_or(&req, &fc->preds[i].cols_used);
        vx_pass_pushdown_proj(node->left, req);
        break;
    }
    case VX_LOP_PROJECT: {
        const vx_lproject_cfg_t *pc = (const vx_lproject_cfg_t *)node->node_cfg;
        vx_colmask_t child_req = pc->expr_cols;
        if (pc->in_col_map) {
            for (uint32_t c = 0; c < pc->n_out_cols; ++c) {
                if (pc->in_col_map[c] != UINT32_MAX) vx_cm_set(&child_req, pc->in_col_map[c]);
            }
        }
        vx_pass_pushdown_proj(node->left, child_req);
        break;
    }
    case VX_LOP_JOIN: {
        const vx_ljoin_cfg_t *jc = (const vx_ljoin_cfg_t *)node->node_cfg;
        vx_colmask_t lreq, rreq;
        vx_cm_clear(&lreq);
        vx_cm_clear(&rreq);
        for (uint32_t k = 0; k < jc->n_keys; ++k) {
            vx_cm_set(&lreq, jc->left_keys[k]);
            vx_cm_set(&rreq, jc->right_keys[k]);
        }
        for (uint32_t c = 0; c < jc->left_ncols; ++c) {
            if (vx_cm_test(&req, c)) vx_cm_set(&lreq, c);
        }
        for (uint32_t c = 0; c < jc->right_ncols; ++c) {
            if (vx_cm_test(&req, jc->left_ncols + c)) vx_cm_set(&rreq, c);
        }
        vx_pass_pushdown_proj(node->left, lreq);
        vx_pass_pushdown_proj(node->right, rreq);
        break;
    }
    case VX_LOP_AGG: {
        const vx_lagg_cfg_t *ac = (const vx_lagg_cfg_t *)node->node_cfg;
        vx_colmask_t creq;
        vx_cm_clear(&creq);
        for (uint32_t k = 0; k < ac->n_keys; ++k) vx_cm_set(&creq, ac->key_cols[k]);
        for (uint32_t a = 0; a < ac->n_aggs; ++a) {
            if (ac->aggs[a].kind != VX_AGG_COUNT_STAR) vx_cm_set(&creq, ac->aggs[a].table_col_idx);
        }
        vx_pass_pushdown_proj(node->left, creq);
        break;
    }
    case VX_LOP_SORT: {
        const vx_lsort_cfg_t *sc = (const vx_lsort_cfg_t *)node->node_cfg;
        for (uint32_t k = 0; k < sc->n_keys; ++k) vx_cm_set(&req, sc->key_cols[k]);
        vx_pass_pushdown_proj(node->left, req);
        break;
    }
    case VX_LOP_SLICE:
        vx_pass_pushdown_proj(node->left, req);
        break;
    case VX_LOP_TOPK: {
        const vx_ltopk_cfg_t *tc = (const vx_ltopk_cfg_t *)node->node_cfg;
        for (uint32_t k = 0; k < tc->sort.n_keys; ++k) vx_cm_set(&req, tc->sort.key_cols[k]);
        vx_pass_pushdown_proj(node->left, req);
        break;
    }
    }
}

/* ============================================================================
 * 4. Cost-Based Access Path Selection (PK / Secondary Hash / ART / TableScan)
 * ============================================================================ */
static double vx_estimate_pred_selectivity(const vx_lpred_t *preds, uint32_t n_preds,
                                           uint32_t chunks_total, uint32_t chunks_kept) {
    if (n_preds == 0u) return 1.0;
    double sel = 1.0;

    for (uint32_t i = 0; i < n_preds; ++i) {
        const vx_lpred_t *p = &preds[i];
        if (p->kind == VX_PRED_CONST_BOOL) {
            if (!p->const_val) return 0.0;
            continue;
        }
        if (p->kind == VX_PRED_IS_NULL)    { sel *= 0.05; continue; }
        if (p->kind == VX_PRED_IS_NOTNULL) { sel *= 0.95; continue; }
        if (p->kind == VX_PRED_GENERAL)    { sel *= 0.50; continue; }

        switch (p->op) {
        case VX_CMP_EQ: sel *= (p->lit.type == VX_TYPE_BOOL) ? 0.50 : 0.01; break;
        case VX_CMP_NE: sel *= 0.90; break;
        case VX_CMP_LT:
        case VX_CMP_LE:
        case VX_CMP_GT:
        case VX_CMP_GE: sel *= 0.25; break;
        }
    }

    /* Cap selectivity by empirical zone-map survival ratio */
    if (chunks_total > 0u) {
        double z_ratio = (double)chunks_kept / (double)chunks_total;
        if (z_ratio < sel) sel = z_ratio;
    }
    return sel;
}

static vx_access_choice_t vx_choose_access_path(const vx_lscan_cfg_t *sc,
                                                const vx_plan_table_meta_t *tmeta,
                                                bool disable_indexes) {
    vx_access_choice_t best;
    memset(&best, 0, sizeof(best));

    const vx_table_state_t *ts = tmeta ? tmeta->state : NULL;
    best.total_col_count       = ts ? ts->ncols : sc->table_ncols;
    best.eager_col_count       = vx_cm_count(&sc->eager_cols);

    if (sc->short_circuit_empty) {
        best.path = VX_ACCESS_EMPTY;
        return best;
    }

    uint32_t       total_chunks = 0u;
    const uint64_t live_rows    = vx_table_live_rows(ts, &total_chunks);
    const uint32_t kept_chunks  = vx_count_surviving_chunks(ts, sc->pushed_preds,
                                                            sc->n_pushed_preds, &total_chunks);
    best.chunks_total           = total_chunks;
    best.chunks_after_zmap      = kept_chunks;

    if (live_rows == 0ULL || kept_chunks == 0u) {
        best.path = VX_ACCESS_EMPTY;
        return best;
    }

    /* Baseline: Morsel SIMD TableScan over zone-map-surviving chunks */
    double seq_sel    = vx_estimate_pred_selectivity(sc->pushed_preds, sc->n_pushed_preds,
                                                     total_chunks, kept_chunks);
    uint64_t seq_rows = (uint64_t)ceil((double)live_rows * seq_sel);
    if (seq_rows < 1ULL) seq_rows = 1ULL;
    if (seq_rows > live_rows) seq_rows = live_rows;

    /* Cost scales with chunks scanned and fraction of eager columns read */
    double col_factor = (best.total_col_count > 0u)
                            ? (0.25 + 0.75 * ((double)best.eager_col_count / (double)best.total_col_count))
                            : 1.0;
    double seq_cost   = (double)kept_chunks * VX_COST_SEQ_CHUNK * col_factor;

    best.path            = VX_ACCESS_TABLE_SCAN;
    best.est_selectivity = seq_sel;
    best.est_rows        = seq_rows;
    best.est_cost        = seq_cost;

    if (disable_indexes || !ts) return best;

    /* Rule 1: Primary Key Point Lookup (pk == lit) -> always O(1) */
    if (ts->pk_col_idx != UINT32_MAX) {
        for (uint32_t i = 0; i < sc->n_pushed_preds; ++i) {
            const vx_lpred_t *p = &sc->pushed_preds[i];
            if (p->kind == VX_PRED_CMP_LIT && p->op == VX_CMP_EQ &&
                p->col_idx == ts->pk_col_idx) {
                best.path            = VX_ACCESS_PK_POINT;
                best.index_name      = "PRIMARY";
                best.est_selectivity = 1.0 / (double)live_rows;
                best.est_rows        = 1ULL;
                best.est_cost        = VX_COST_PK_POINT;
                return best;
            }
        }
    }

    /* Rule 2 & 3: Evaluate all registered M16 Secondary Indexes (Hash & ART) */
    const uint32_t n_cold = ts->n_cold ? ts->n_cold : 1u;
    for (uint32_t idx_i = 0; idx_i < tmeta->n_indexes; ++idx_i) {
        const vx_man_index_def_t *id = &tmeta->indexes[idx_i];
        if (!id->col_ids || id->ncols == 0u) continue;
        const bool is_unique = (id->flags & VX_IDX_FLAG_UNIQUE) != 0u;
        const bool is_art    = (id->flags & VX_IDX_FLAG_ART) != 0u;
        const bool is_hash   = (id->flags & VX_IDX_FLAG_HASH) != 0u || (!is_art && is_unique);

        /* Count leading equality-constrained index key columns */
        uint32_t eq_prefix = 0u;
        while (eq_prefix < id->ncols) {
            uint32_t key_col = id->col_ids[eq_prefix];
            bool col_eq = false;
            for (uint32_t i = 0; i < sc->n_pushed_preds; ++i) {
                const vx_lpred_t *p = &sc->pushed_preds[i];
                if (p->kind == VX_PRED_CMP_LIT && p->col_idx == key_col && p->op == VX_CMP_EQ) {
                    col_eq = true;
                    break;
                }
            }
            if (!col_eq) break;
            eq_prefix++;
        }

        const bool full_eq = (eq_prefix == id->ncols);
        bool has_lo = false, has_hi = false;
        if (eq_prefix < id->ncols) {
            const uint32_t range_col = id->col_ids[eq_prefix];
            for (uint32_t i = 0; i < sc->n_pushed_preds; ++i) {
                const vx_lpred_t *p = &sc->pushed_preds[i];
                if (p->kind != VX_PRED_CMP_LIT || p->col_idx != range_col) continue;
                if (p->op == VX_CMP_GT || p->op == VX_CMP_GE) has_lo = true;
                if (p->op == VX_CMP_LT || p->op == VX_CMP_LE) has_hi = true;
            }
        }

        /* Candidate A: Full-key Equality via Secondary Hash (or ART point lookup) */
        if (full_eq && (is_hash || is_art)) {
            uint64_t cand_rows = is_unique ? 1ULL : seq_rows;
            double   cand_sel  = (double)cand_rows / (double)live_rows;
            double   cand_cost = (double)n_cold * VX_COST_HASH_PROBE +
                                 (double)cand_rows * VX_COST_RANDOM_ROW;

            if ((is_unique || cand_sel < VX_SEL_HASH_THRESHOLD) && cand_cost < best.est_cost) {
                best.path            = is_hash ? VX_ACCESS_SEC_HASH : VX_ACCESS_SEC_ART_RANGE;
                best.index_id        = id->index_id;
                best.index_name      = id->name;
                best.est_selectivity = cand_sel;
                best.est_rows        = cand_rows;
                best.est_cost        = cand_cost;
            }
        }

        /* Candidate B: Range / Prefix Scan via Secondary ART */
        if (is_art && (has_lo || has_hi || (eq_prefix > 0u && !full_eq))) {
            /* Closed interval [a..b] or prefix+range has tighter selectivity than half-open bound */
            double range_sel = ((has_lo && has_hi) || (eq_prefix > 0u && (has_lo || has_hi)))
                                   ? 0.015
                                   : ((eq_prefix > 0u) ? 0.015 : 0.15);
            if (total_chunks > 0u) {
                double z_ratio = (double)kept_chunks / (double)total_chunks;
                if (z_ratio < range_sel) range_sel = z_ratio;
            }
            uint64_t cand_rows = (uint64_t)ceil((double)live_rows * range_sel);
            if (cand_rows < 1ULL) cand_rows = 1ULL;

            double cand_cost = (double)n_cold * VX_COST_ART_TRAVERSE +
                               (double)cand_rows * VX_COST_RANDOM_ROW;

            bool under_sel_cap   = (range_sel < VX_SEL_ART_THRESHOLD);
            bool under_fetch_cap = (cand_rows < (uint64_t)kept_chunks * 64ULL);

            if (under_sel_cap && under_fetch_cap && cand_cost < best.est_cost) {
                best.path            = VX_ACCESS_SEC_ART_RANGE;
                best.index_id        = id->index_id;
                best.index_name      = id->name;
                best.est_selectivity = range_sel;
                best.est_rows        = cand_rows;
                best.est_cost        = cand_cost;
            }
        }
    }

    return best;
}

/* ============================================================================
 * 5. Physical Plan Lowering (Top-K Fusion, Join Ordering & Cost Propagation)
 * ============================================================================ */
/* True if physical subtree emits rows in deterministic sort order */
static bool vx_pnode_is_ordered(const vx_pnode_t *pn) {
    if (!pn) return false;
    if (pn->lop_kind == VX_LOP_SORT || pn->lop_kind == VX_LOP_TOPK) return true;
    if (pn->lop_kind == VX_LOP_PROJECT || pn->lop_kind == VX_LOP_FILTER) {
        return vx_pnode_is_ordered(pn->left);
    }
    return false;
}

static vx_status_t vx_build_physical_node(vx_arena_t *a, vx_lplan_t *node,
                                          const vx_plan_table_meta_t *tables, uint32_t n_tables,
                                          const vx_plan_opts_t *opts, bool *io_uses_grace,
                                          vx_pnode_t **out_pnode) {
    if (!node) { *out_pnode = NULL; return VX_OK; }

    /* Rule: Fuse SLICE(SORT(child)) -> TOPK when (offset + limit) fits comfortably in work_mem */
    if (node->kind == VX_LOP_SLICE && node->left && node->left->kind == VX_LOP_SORT) {
        const vx_lslice_cfg_t *sl = (const vx_lslice_cfg_t *)node->node_cfg;
        const vx_lsort_cfg_t  *so = (const vx_lsort_cfg_t *)node->left->node_cfg;
        if (!sl || !so) return VX_ERR_INVALID;
        if (sl->has_limit && sl->limit <= UINT64_MAX - sl->offset) {
            uint64_t k_total = sl->offset + sl->limit;
            size_t   wmem    = opts->work_mem_bytes ? opts->work_mem_bytes : (64u * 1024u * 1024u);
            uint32_t rbytes  = node->avg_row_bytes ? node->avg_row_bytes : 32u;
            uint64_t est_b   = (k_total <= UINT64_MAX / rbytes) ? (k_total * (uint64_t)rbytes) : UINT64_MAX;
            if (k_total <= 1000000ULL && est_b <= (uint64_t)(wmem / 2u)) {
                vx_ltopk_cfg_t *tc = (vx_ltopk_cfg_t *)vx_arena_calloc(a, 1u, sizeof(*tc));
                if (!tc) return VX_ERR_OOM;
                tc->sort       = *so;
                tc->slice      = *sl;
                node->kind     = VX_LOP_TOPK;
                node->left     = node->left->left; /* bypass separate SORT node */
                node->node_cfg = tc;
            }
        }
    }

    vx_pnode_t *pn = (vx_pnode_t *)vx_arena_calloc(a, 1u, sizeof(*pn));
    if (!pn) return VX_ERR_OOM;
    pn->lop_kind = node->kind;

    switch (node->kind) {
    case VX_LOP_SCAN: {
        const vx_lscan_cfg_t       *sc    = (const vx_lscan_cfg_t *)node->node_cfg;
        if (!sc) return VX_ERR_INVALID;
        const vx_plan_table_meta_t *tmeta = vx_find_tmeta(tables, n_tables, sc->table_id);

        pn->access          = vx_choose_access_path(sc, tmeta, opts->disable_indexes);
        pn->est_rows        = pn->access.est_rows;
        pn->est_cost        = pn->access.est_cost;
        node->est_rows      = pn->est_rows;
        node->avg_row_bytes = vx_table_avg_row_bytes(tmeta ? tmeta->state : NULL);

        const char *tname = sc->table_name ? sc->table_name : "?";
        switch (pn->access.path) {
        case VX_ACCESS_EMPTY:
            pn->op_name = "EmptyScan";
            snprintf(pn->detail, sizeof(pn->detail), "%s, pruned=all", tname);
            break;
        case VX_ACCESS_PK_POINT:
            pn->op_name = "PKLookup";
            snprintf(pn->detail, sizeof(pn->detail), "%s, pk=O(1)", tname);
            break;
        case VX_ACCESS_SEC_HASH:
            pn->op_name = "HashIdxScan";
            snprintf(pn->detail, sizeof(pn->detail), "%s, idx=%s",
                     tname, pn->access.index_name ? pn->access.index_name : "hash");
            break;
        case VX_ACCESS_SEC_ART_RANGE:
            pn->op_name = "ARTScan";
            snprintf(pn->detail, sizeof(pn->detail), "%s, idx=%s, sel=%.3f",
                     tname, pn->access.index_name ? pn->access.index_name : "art",
                     pn->access.est_selectivity);
            break;
        case VX_ACCESS_TABLE_SCAN:
            pn->op_name = "TableScan";
            snprintf(pn->detail, sizeof(pn->detail), "%s, zmap=%u/%u chunks, eager=%u/%u cols",
                     tname, pn->access.chunks_after_zmap, pn->access.chunks_total,
                     pn->access.eager_col_count, pn->access.total_col_count);
            break;
        }
        break;
    }

    case VX_LOP_FILTER: {
        vx_status_t st = vx_build_physical_node(a, node->left, tables, n_tables,
                                                opts, io_uses_grace, &pn->left);
        if (st != VX_OK) return st;

        const vx_lfilter_cfg_t *fc = (const vx_lfilter_cfg_t *)node->node_cfg;
        if (!fc || !pn->left) return VX_ERR_INVALID;
        double sel          = vx_estimate_pred_selectivity(fc->preds, fc->n_preds, 0u, 0u);
        pn->op_name         = "Filter";
        pn->preserve_order  = vx_pnode_is_ordered(pn->left);
        pn->est_rows        = (uint64_t)ceil((double)pn->left->est_rows * sel);
        pn->est_cost        = pn->left->est_cost + (double)pn->left->est_rows * 0.0005;
        node->est_rows      = pn->est_rows;
        node->avg_row_bytes = node->left->avg_row_bytes;
        snprintf(pn->detail, sizeof(pn->detail), "%u residual pred(s)", fc->n_preds);
        break;
    }

    case VX_LOP_PROJECT: {
        vx_status_t st = vx_build_physical_node(a, node->left, tables, n_tables,
                                                opts, io_uses_grace, &pn->left);
        if (st != VX_OK) return st;

        const vx_lproject_cfg_t *pc = (const vx_lproject_cfg_t *)node->node_cfg;
        if (!pc || !pn->left) return VX_ERR_INVALID;
        pn->op_name         = "Project";
        pn->preserve_order  = vx_pnode_is_ordered(pn->left);
        pn->est_rows        = pn->left->est_rows;
        pn->est_cost        = pn->left->est_cost + (double)pn->est_rows * 0.0002;
        node->est_rows      = pn->est_rows;
        node->avg_row_bytes = pc->n_out_cols * 8u;
        snprintf(pn->detail, sizeof(pn->detail), "%u col(s)", pc->n_out_cols);
        break;
    }

    case VX_LOP_JOIN: {
        vx_status_t st = vx_build_physical_node(a, node->left, tables, n_tables,
                                                opts, io_uses_grace, &pn->left);
        if (st == VX_OK) {
            st = vx_build_physical_node(a, node->right, tables, n_tables,
                                        opts, io_uses_grace, &pn->right);
        }
        if (st != VX_OK) return st;

        vx_ljoin_cfg_t *jc = (vx_ljoin_cfg_t *)node->node_cfg;
        if (!jc || !pn->left || !pn->right) return VX_ERR_INVALID;
        uint64_t l_rows  = pn->left->est_rows;
        uint64_t r_rows  = pn->right->est_rows;
        uint64_t l_unit  = (uint64_t)(node->left->avg_row_bytes + 24u);
        uint64_t r_unit  = (uint64_t)(node->right->avg_row_bytes + 24u);
        uint64_t l_bytes = (l_rows <= UINT64_MAX / l_unit) ? (l_rows * l_unit) : UINT64_MAX;
        uint64_t r_bytes = (r_rows <= UINT64_MAX / r_unit) ? (r_rows * r_unit) : UINT64_MAX;

        /* Swap INNER join inputs so the smaller side becomes HashJoinBuild */
        if (jc->join_type == VX_JOIN_INNER && l_bytes < r_bytes) {
            jc->swapped_build = true;
            uint64_t tmp      = l_bytes;
            l_bytes           = r_bytes;
            r_bytes           = tmp;
        }

        size_t wmem = opts->work_mem_bytes ? opts->work_mem_bytes : (64u * 1024u * 1024u);
        if ((double)r_bytes * 1.5 > (double)wmem) {
            jc->use_grace_spill = true;
            *io_uses_grace      = true;
        }

        pn->op_name = jc->use_grace_spill ? "GraceHashJoin" : "HashJoin";
        if (jc->join_type == VX_JOIN_LEFT) {
            pn->est_rows = l_rows;
        } else if (jc->join_type == VX_JOIN_SEMI || jc->join_type == VX_JOIN_ANTI) {
            pn->est_rows = (l_rows + 1ULL) / 2ULL;
        } else {
            uint64_t mn  = (l_rows < r_rows) ? l_rows : r_rows;
            pn->est_rows = mn ? mn : 1ULL;
        }

        double spill_mul    = jc->use_grace_spill ? 2.4 : 1.0;
        pn->est_cost        = pn->left->est_cost + pn->right->est_cost +
                              ((double)(l_rows + r_rows) * 0.002 * spill_mul);
        node->est_rows      = pn->est_rows;
        node->avg_row_bytes = node->left->avg_row_bytes + node->right->avg_row_bytes;

        const char *jtype = (jc->join_type == VX_JOIN_INNER) ? "INNER" :
                            (jc->join_type == VX_JOIN_LEFT)  ? "LEFT"  :
                            (jc->join_type == VX_JOIN_SEMI)  ? "SEMI"  : "ANTI";
        snprintf(pn->detail, sizeof(pn->detail), "%s, build=%s%s",
                 jtype, jc->swapped_build ? "left" : "right",
                 jc->use_grace_spill ? ", spill=64p" : "");
        break;
    }

    case VX_LOP_AGG: {
        vx_status_t st = vx_build_physical_node(a, node->left, tables, n_tables,
                                                opts, io_uses_grace, &pn->left);
        if (st != VX_OK) return st;

        const vx_lagg_cfg_t *ac = (const vx_lagg_cfg_t *)node->node_cfg;
        if (!ac || !pn->left) return VX_ERR_INVALID;
        pn->op_name         = "HashAgg";
        pn->est_rows        = (ac->n_keys == 0u) ? 1ULL : ((pn->left->est_rows + 9ULL) / 10ULL);
        pn->est_cost        = pn->left->est_cost + (double)pn->left->est_rows * 0.0015;
        node->est_rows      = pn->est_rows;
        node->avg_row_bytes = (ac->n_keys + ac->n_aggs) * 16u;
        snprintf(pn->detail, sizeof(pn->detail), "keys=%u, aggs=%u", ac->n_keys, ac->n_aggs);
        break;
    }

    case VX_LOP_SORT: {
        vx_status_t st = vx_build_physical_node(a, node->left, tables, n_tables,
                                                opts, io_uses_grace, &pn->left);
        if (st != VX_OK) return st;

        const vx_lsort_cfg_t *so = (const vx_lsort_cfg_t *)node->node_cfg;
        if (!so || !pn->left) return VX_ERR_INVALID;
        uint64_t n          = pn->left->est_rows;
        double   nlog       = (n > 1ULL) ? ((double)n * log2((double)n)) : 1.0;
        pn->op_name         = "ExternalSort";
        pn->preserve_order  = true;
        pn->est_rows        = n;
        pn->est_cost        = pn->left->est_cost + nlog * 0.0005;
        node->est_rows      = pn->est_rows;
        node->avg_row_bytes = node->left->avg_row_bytes;
        snprintf(pn->detail, sizeof(pn->detail), "keys=%u%s%s",
                 so->n_keys,
                 so->primary_key_name ? ", " : "",
                 so->primary_key_name ? so->primary_key_name : "");
        break;
    }

    case VX_LOP_SLICE: {
        vx_status_t st = vx_build_physical_node(a, node->left, tables, n_tables,
                                                opts, io_uses_grace, &pn->left);
        if (st != VX_OK) return st;

        vx_lslice_cfg_t *sl = (vx_lslice_cfg_t *)node->node_cfg;
        if (!sl || !pn->left) return VX_ERR_INVALID;
        sl->preserve_order  = vx_pnode_is_ordered(pn->left);
        pn->preserve_order  = sl->preserve_order;
        uint64_t rem        = (pn->left->est_rows > sl->offset) ? (pn->left->est_rows - sl->offset) : 0ULL;
        pn->op_name         = "Slice";
        pn->est_rows        = (sl->has_limit && sl->limit < rem) ? sl->limit : rem;
        pn->est_cost        = pn->left->est_cost;
        node->est_rows      = pn->est_rows;
        node->avg_row_bytes = node->left->avg_row_bytes;
        if (sl->has_limit) {
            snprintf(pn->detail, sizeof(pn->detail), "offset=%llu, limit=%llu%s",
                     (unsigned long long)sl->offset, (unsigned long long)sl->limit,
                     sl->preserve_order ? ", serial" : "");
        } else {
            snprintf(pn->detail, sizeof(pn->detail), "offset=%llu%s",
                     (unsigned long long)sl->offset,
                     sl->preserve_order ? ", serial" : "");
        }
        break;
    }

    case VX_LOP_TOPK: {
        vx_status_t st = vx_build_physical_node(a, node->left, tables, n_tables,
                                                opts, io_uses_grace, &pn->left);
        if (st != VX_OK) return st;

        const vx_ltopk_cfg_t *tc = (const vx_ltopk_cfg_t *)node->node_cfg;
        if (!tc || !pn->left) return VX_ERR_INVALID;
        uint64_t k_tot      = tc->slice.offset + tc->slice.limit;
        double   logk       = (k_tot > 1ULL) ? log2((double)k_tot) : 1.0;
        pn->op_name         = "TopK";
        pn->preserve_order  = true;
        pn->est_rows        = (tc->slice.limit < pn->left->est_rows)
                                  ? tc->slice.limit : pn->left->est_rows;
        pn->est_cost        = pn->left->est_cost + (double)pn->left->est_rows * logk * 0.0002;
        node->est_rows      = pn->est_rows;
        node->avg_row_bytes = node->left->avg_row_bytes;
        snprintf(pn->detail, sizeof(pn->detail), "limit=%llu, offset=%llu%s%s",
                 (unsigned long long)tc->slice.limit, (unsigned long long)tc->slice.offset,
                 tc->sort.primary_key_name ? ", sort=" : "",
                 tc->sort.primary_key_name ? tc->sort.primary_key_name : "");
        break;
    }
    }

    *out_pnode = pn;
    return VX_OK;
}

/* ============================================================================
 * 6. Public Entry Points & `?` Explain Tree Formatter
 * ============================================================================ */
vx_status_t vx_plan_optimize(vx_lplan_t *logical_root,
                             const vx_plan_table_meta_t *tables, uint32_t n_tables,
                             const vx_plan_opts_t *opts, vx_plan_result_t *out_plan) {
    if (!logical_root || !out_plan) return VX_ERR_INVALID;
    memset(out_plan, 0, sizeof(*out_plan));

    vx_plan_opts_t def_opts = {
        .work_mem_bytes  = 64u * 1024u * 1024u,
        .disable_indexes = false,
        .explain_only    = false
    };
    const vx_plan_opts_t *o = opts ? opts : &def_opts;

    vx_arena_t *arena = vx_arena_create(16u * 1024u, 256u * 1024u, 0u);
    if (!arena) return VX_ERR_OOM;

    /* Pass 1: Constant folding + Predicate Pushdown (cloning IR into plan_arena) */
    vx_lplan_t *rewritten = NULL;
    vx_status_t st        = vx_pass_pushdown_preds(arena, logical_root, NULL, 0u, &rewritten);
    if (st != VX_OK || !rewritten) {
        vx_owner_release(&arena->hdr);
        return (st != VX_OK) ? st : VX_ERR_INVALID;
    }

    /* Pass 2: Top-Down Projection Pushdown + Late-Materialization Eager Column Split */
    vx_colmask_t root_req = vx_cm_count(&logical_root->required_cols) > 0u
                                ? logical_root->required_cols
                                : rewritten->required_cols;
    vx_pass_pushdown_proj(rewritten, root_req);

    /* Pass 3: Bottom-Up Cost Model, Top-K Fusion, Join Ordering & Physical Tree */
    vx_pnode_t *proot      = NULL;
    bool        uses_grace = false;
    st = vx_build_physical_node(arena, rewritten, tables, n_tables, o, &uses_grace, &proot);
    if (st != VX_OK) {
        vx_owner_release(&arena->hdr);
        return st;
    }

    out_plan->root            = proot;
    out_plan->opt_logical     = rewritten;
    out_plan->uses_grace_join = uses_grace;
    out_plan->plan_arena      = arena;
    return VX_OK;
}

void vx_plan_destroy(vx_plan_result_t *plan) {
    if (!plan) return;
    if (plan->plan_arena) vx_owner_release(&plan->plan_arena->hdr);
    memset(plan, 0, sizeof(*plan));
}

/* --- Bounded Box-Drawing Formatter for `?` Explain Plans --- */
typedef struct vx_fmt_cur {
    char  *buf;
    size_t cap;
    size_t pos;
    bool   truncated;
} vx_fmt_cur_t;

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
static void vx_fmt_append(vx_fmt_cur_t *c, const char *fmt, ...) {
    if (c->pos >= c->cap) { c->truncated = true; return; }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(c->buf + c->pos, c->cap - c->pos, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= c->cap - c->pos) {
        c->pos       = c->cap - 1u;
        c->truncated = true;
    } else {
        c->pos += (size_t)n;
    }
}

static void vx_fmt_node_rec(vx_fmt_cur_t *c, const vx_pnode_t *pn,
                            bool *ancestor_last, uint32_t depth, bool is_last) {
    if (!pn) return;

    /* Prefix indentation */
    if (depth > 0u) {
        for (uint32_t d = 1u; d < depth; ++d) {
            vx_fmt_append(c, ancestor_last[d] ? "   " : "\xE2\x94\x82  "); /* "│  " */
        }
        vx_fmt_append(c, is_last ? "\xE2\x94\x94\xE2\x94\x80 "  /* "└─ " */
                                 : "\xE2\x94\x9C\xE2\x94\x80 "); /* "├─ " */
    }

    /* Operator header + detail + cost annotation */
    if (pn->detail[0]) {
        vx_fmt_append(c, "%s (%s)  [est_rows=%llu, cost=%.1f]\n",
                      pn->op_name ? pn->op_name : "Op",
                      pn->detail,
                      (unsigned long long)pn->est_rows,
                      pn->est_cost);
    } else {
        vx_fmt_append(c, "%s  [est_rows=%llu, cost=%.1f]\n",
                      pn->op_name ? pn->op_name : "Op",
                      (unsigned long long)pn->est_rows,
                      pn->est_cost);
    }

    if (depth >= 63u) return;
    ancestor_last[depth] = is_last;

    if (pn->left && pn->right) {
        vx_fmt_node_rec(c, pn->left,  ancestor_last, depth + 1u, false);
        vx_fmt_node_rec(c, pn->right, ancestor_last, depth + 1u, true);
    } else if (pn->left) {
        vx_fmt_node_rec(c, pn->left,  ancestor_last, depth + 1u, true);
    } else if (pn->right) {
        vx_fmt_node_rec(c, pn->right, ancestor_last, depth + 1u, true);
    }
}

vx_status_t vx_plan_format_explain(const vx_pnode_t *root, char *buf, size_t buf_cap) {
    if (!root || !buf || buf_cap == 0u) return VX_ERR_INVALID;
    buf[0] = '\0';

    vx_fmt_cur_t cur = { .buf = buf, .cap = buf_cap, .pos = 0u, .truncated = false };
    bool         ancestor_last[64] = { 0 };
    vx_fmt_node_rec(&cur, root, ancestor_last, 0u, true);
    return cur.truncated ? VX_ERR_OOM : VX_OK;
}
