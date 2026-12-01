#include "vx_exec.h"
#include "vx_alloc.h"
#include "vx_arena.h"
#include "vx_art_fmt.h"
#include "vx_batch.h"
#include "vx_chunk.h"
#include "vx_ebr.h"
#include "vx_grace_join.h"
#include "vx_hash_agg.h"
#include "vx_hash_join.h"
#include "vx_idx.h"
#include "vx_mmap_guard.h"
#include "vx_op_scan.h"
#include "vx_parser.h"
#include "vx_rhmap.h"
#include "vx_seg.h"
#include "vx_sort.h"
#include "vx_str.h"
#include "vx_wal.h"

#define vx_pred_kind    vx_plan_pred_kind_tag
#define vx_pred_kind_t  vx_plan_pred_kind_t
#define VX_PRED_IS_NULL VX_PLAN_PRED_IS_NULL
#include "vx_plan.h"
#undef vx_pred_kind
#undef vx_pred_kind_t
#undef VX_PRED_IS_NULL

#define VX_LPRED_CMP_LIT    ((vx_plan_pred_kind_t)0)
#define VX_LPRED_IS_NULL    ((vx_plan_pred_kind_t)1)
#define VX_LPRED_IS_NOTNULL ((vx_plan_pred_kind_t)2)
#define VX_LPRED_CONST_BOOL ((vx_plan_pred_kind_t)3)
#define VX_LPRED_GENERAL    ((vx_plan_pred_kind_t)4)

#include "vx_op_filter.h"
#include "vx_op_project.h"

#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * 1. Error & Value Helpers
 * ============================================================================ */
static void vx_errf(char *err_buf, size_t err_sz, const char *fmt, ...) {
    if (!err_buf || err_sz == 0u || err_buf[0] != '\0') return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err_buf, err_sz, fmt, ap);
    va_end(ap);
}

static size_t vx_exec_type_size(vx_type_t t) {
    switch (t) {
    case VX_TYPE_BOOL: return sizeof(uint8_t);
    case VX_TYPE_I64:  return sizeof(int64_t);
    case VX_TYPE_U64:  return sizeof(uint64_t);
    case VX_TYPE_F64:  return sizeof(double);
    case VX_TYPE_STR:  return sizeof(vx_strview_t);
    }
    return 8u;
}

static const char *vx_type_name(vx_type_t t) {
    switch (t) {
    case VX_TYPE_I64:  return "i64";
    case VX_TYPE_U64:  return "u64";
    case VX_TYPE_F64:  return "f64";
    case VX_TYPE_BOOL: return "bool";
    case VX_TYPE_STR:  return "str";
    }
    return "unknown";
}

static bool vx_val_to_f64(const vx_val_t *v, double *out) {
    if (!v || v->is_null) return false;
    switch (v->type) {
    case VX_TYPE_I64:  *out = (double)v->v.i64; return true;
    case VX_TYPE_U64:  *out = (double)v->v.u64; return true;
    case VX_TYPE_F64:  *out = v->v.f64; return true;
    case VX_TYPE_BOOL: *out = v->v.b ? 1.0 : 0.0; return true;
    default:           return false;
    }
}

static bool vx_val_to_pk_u64(const vx_val_t *v, vx_type_t pk_type, uint64_t *out) {
    if (!v || v->is_null) return false;
    if (pk_type == VX_TYPE_U64) {
        if (v->type == VX_TYPE_U64) { *out = v->v.u64; return true; }
        if (v->type == VX_TYPE_I64 && v->v.i64 >= 0) { *out = (uint64_t)v->v.i64; return true; }
        return false;
    }
    if (pk_type == VX_TYPE_I64) {
        if (v->type == VX_TYPE_I64) { *out = (uint64_t)v->v.i64; return true; }
        if (v->type == VX_TYPE_U64 && v->v.u64 <= (uint64_t)INT64_MAX) { *out = v->v.u64; return true; }
        return false;
    }
    return false;
}

static vx_val_t vx_val_from_chunk_row(const vx_chunk_t *ch, uint32_t col, uint32_t row) {
    vx_val_t v;
    memset(&v, 0, sizeof(v));
    const vx_col_chunk_t *cc = &ch->cols[col];
    v.type = cc->type;
    if (cc->has_nulls && cc->validity && ((cc->validity[row >> 6] >> (row & 63u)) & 1ULL) == 0ULL) {
        v.is_null = true;
        return v;
    }
    switch (cc->type) {
    case VX_TYPE_I64:  v.v.i64 = ((const int64_t *)cc->data)[row]; break;
    case VX_TYPE_U64:  v.v.u64 = ((const uint64_t *)cc->data)[row]; break;
    case VX_TYPE_F64:  v.v.f64 = ((const double *)cc->data)[row]; break;
    case VX_TYPE_BOOL: v.v.b   = (((const uint8_t *)cc->data)[row] != 0u); break;
    case VX_TYPE_STR: {
        const vx_strview_t *sv = &((const vx_strview_t *)cc->data)[row];
        v.v.str.len = sv->inl.len;
        v.v.str.ptr = (const char *)vx_strview_ptr(sv, cc->strpool);
        break;
    }
    }
    return v;
}

static vx_val_t vx_val_from_vec_row(const vx_vec_t *vec, uint32_t row) {
    vx_val_t v;
    memset(&v, 0, sizeof(v));
    v.type = vec->type;
    if (vec->kind == VX_VEC_CONST) row = 0u;
    if (vec->has_nulls && vec->validity && ((vec->validity[row >> 6] >> (row & 63u)) & 1ULL) == 0ULL) {
        v.is_null = true;
        return v;
    }
    const void *arr = vec->data;
    uint32_t    idx = row;
    if (vec->kind == VX_VEC_DICT) {
        idx = ((const uint32_t *)vec->data)[row];
        arr = vec->dict_vals;
    }
    switch (vec->type) {
    case VX_TYPE_I64:  v.v.i64 = ((const int64_t *)arr)[idx]; break;
    case VX_TYPE_U64:  v.v.u64 = ((const uint64_t *)arr)[idx]; break;
    case VX_TYPE_F64:  v.v.f64 = ((const double *)arr)[idx]; break;
    case VX_TYPE_BOOL: v.v.b   = (((const uint8_t *)arr)[idx] != 0u); break;
    case VX_TYPE_STR: {
        const vx_strview_t *sv = &((const vx_strview_t *)arr)[idx];
        v.v.str.len = sv->inl.len;
        v.v.str.ptr = (const char *)vx_strview_ptr(sv, vec->strpool);
        break;
    }
    }
    return v;
}

static bool vx_val_cmp_op(const vx_val_t *a, const vx_val_t *b, vx_cmp_op_t op) {
    if (a->is_null || b->is_null) return false;

    if (a->type == VX_TYPE_STR && b->type == VX_TYPE_STR) {
        int32_t     la = a->v.str.len, lb = b->v.str.len;
        int32_t     ml = (la < lb) ? la : lb;
        int         c  = (ml > 0) ? memcmp(a->v.str.ptr, b->v.str.ptr, (size_t)ml) : 0;
        if (c == 0) c  = (la < lb) ? -1 : ((la > lb) ? 1 : 0);
        switch (op) {
        case VX_CMP_EQ: return c == 0;
        case VX_CMP_NE: return c != 0;
        case VX_CMP_LT: return c < 0;
        case VX_CMP_LE: return c <= 0;
        case VX_CMP_GT: return c > 0;
        case VX_CMP_GE: return c >= 0;
        }
        return false;
    }

    if (a->type == VX_TYPE_BOOL && b->type == VX_TYPE_BOOL) {
        uint8_t ba = a->v.b ? 1u : 0u;
        uint8_t bb = b->v.b ? 1u : 0u;
        switch (op) {
        case VX_CMP_EQ: return ba == bb;
        case VX_CMP_NE: return ba != bb;
        case VX_CMP_LT: return ba < bb;
        case VX_CMP_LE: return ba <= bb;
        case VX_CMP_GT: return ba > bb;
        case VX_CMP_GE: return ba >= bb;
        }
        return false;
    }

    if (a->type == VX_TYPE_F64 || b->type == VX_TYPE_F64) {
        double da = 0.0, db_val = 0.0;
        if (!vx_val_to_f64(a, &da) || !vx_val_to_f64(b, &db_val)) return false;
        switch (op) {
        case VX_CMP_EQ: return da == db_val;
        case VX_CMP_NE: return da != db_val;
        case VX_CMP_LT: return da < db_val;
        case VX_CMP_LE: return da <= db_val;
        case VX_CMP_GT: return da > db_val;
        case VX_CMP_GE: return da >= db_val;
        }
        return false;
    }

    /* Mixed or identical integer comparison */
    if (a->type == VX_TYPE_U64 && b->type == VX_TYPE_U64) {
        switch (op) {
        case VX_CMP_EQ: return a->v.u64 == b->v.u64;
        case VX_CMP_NE: return a->v.u64 != b->v.u64;
        case VX_CMP_LT: return a->v.u64 < b->v.u64;
        case VX_CMP_LE: return a->v.u64 <= b->v.u64;
        case VX_CMP_GT: return a->v.u64 > b->v.u64;
        case VX_CMP_GE: return a->v.u64 >= b->v.u64;
        }
        return false;
    }
    if (a->type == VX_TYPE_I64 && b->type == VX_TYPE_I64) {
        switch (op) {
        case VX_CMP_EQ: return a->v.i64 == b->v.i64;
        case VX_CMP_NE: return a->v.i64 != b->v.i64;
        case VX_CMP_LT: return a->v.i64 < b->v.i64;
        case VX_CMP_LE: return a->v.i64 <= b->v.i64;
        case VX_CMP_GT: return a->v.i64 > b->v.i64;
        case VX_CMP_GE: return a->v.i64 >= b->v.i64;
        }
        return false;
    }
    if (a->type == VX_TYPE_U64 && b->type == VX_TYPE_I64) {
        if (b->v.i64 < 0) return (op == VX_CMP_NE || op == VX_CMP_GT || op == VX_CMP_GE);
        uint64_t bu = (uint64_t)b->v.i64;
        switch (op) {
        case VX_CMP_EQ: return a->v.u64 == bu;
        case VX_CMP_NE: return a->v.u64 != bu;
        case VX_CMP_LT: return a->v.u64 < bu;
        case VX_CMP_LE: return a->v.u64 <= bu;
        case VX_CMP_GT: return a->v.u64 > bu;
        case VX_CMP_GE: return a->v.u64 >= bu;
        }
        return false;
    }
    if (a->type == VX_TYPE_I64 && b->type == VX_TYPE_U64) {
        if (a->v.i64 < 0) return (op == VX_CMP_NE || op == VX_CMP_LT || op == VX_CMP_LE);
        uint64_t au = (uint64_t)a->v.i64;
        switch (op) {
        case VX_CMP_EQ: return au == b->v.u64;
        case VX_CMP_NE: return au != b->v.u64;
        case VX_CMP_LT: return au < b->v.u64;
        case VX_CMP_LE: return au <= b->v.u64;
        case VX_CMP_GT: return au > b->v.u64;
        case VX_CMP_GE: return au >= b->v.u64;
        }
        return false;
    }
    return false;
}

static size_t vx_encode_lit_key(vx_type_t t, const vx_val_t *v, uint8_t *out) {
    switch (t) {
    case VX_TYPE_U64:  vx_key_encode_u64(v->v.u64, out); return 8u;
    case VX_TYPE_I64:  vx_key_encode_i64(v->v.i64, out); return 8u;
    case VX_TYPE_F64:  vx_key_encode_f64(v->v.f64, out); return 8u;
    case VX_TYPE_BOOL: vx_key_encode_bool(v->v.b ? 1u : 0u, out); return 1u;
    case VX_TYPE_STR:
        return vx_key_encode_str((const uint8_t *)v->v.str.ptr, v->v.str.len, out);
    }
    return 0u;
}

static size_t vx_encode_plan_lit_key(const vx_lit_val_t *lv, uint8_t *out) {
    switch (lv->type) {
    case VX_TYPE_U64:  vx_key_encode_u64(lv->v.u64, out); return 8u;
    case VX_TYPE_I64:  vx_key_encode_i64(lv->v.i64, out); return 8u;
    case VX_TYPE_F64:  vx_key_encode_f64(lv->v.f64, out); return 8u;
    case VX_TYPE_BOOL: vx_key_encode_bool(lv->v.b ? 1u : 0u, out); return 1u;
    case VX_TYPE_STR:  return vx_key_encode_str(lv->v.str.bytes, lv->v.str.len, out);
    }
    return 0u;
}

static vx_val_t vx_val_from_lit(const vx_lit_val_t *lv) {
    vx_val_t v;
    memset(&v, 0, sizeof(v));
    v.type = lv->type;
    switch (lv->type) {
    case VX_TYPE_I64:  v.v.i64 = lv->v.i64; break;
    case VX_TYPE_U64:  v.v.u64 = lv->v.u64; break;
    case VX_TYPE_F64:  v.v.f64 = lv->v.f64; break;
    case VX_TYPE_BOOL: v.v.b   = (lv->v.b != 0u); break;
    case VX_TYPE_STR:
        v.v.str.ptr = (const char *)lv->v.str.bytes;
        v.v.str.len = lv->v.str.len;
        break;
    }
    return v;
}

/* ============================================================================
 * 2. General Bound AST Evaluator + ExprFilter / ExprProject Operators
 * ============================================================================ */
typedef struct col_slot_map {
    uint32_t batch_col_idx[64];
    uint32_t table_col_idx[64];
    uint32_t orig_table_id[64];
    uint32_t orig_col_idx[64];
    uint32_t n_entries;
} col_slot_map_t;

static bool resolve_ast_ident_batch(const vx_ast_expr_t *e, const col_slot_map_t *map,
                                    uint32_t *out_bcol, uint32_t *out_tcol) {
    if (!map) {
        *out_bcol = e->bound_col_idx;
        *out_tcol = e->bound_col_idx;
        return true;
    }
    for (uint32_t i = 0u; i < map->n_entries; ++i) {
        if (map->orig_table_id[i] == e->orig_table_id &&
            map->orig_col_idx[i] == e->orig_col_idx &&
            e->orig_table_id != 0u && e->orig_table_id != UINT32_MAX) {
            *out_bcol = map->batch_col_idx[i];
            *out_tcol = map->table_col_idx[i];
            return true;
        }
    }
    if (e->bound_col_idx < map->n_entries) {
        *out_bcol = map->batch_col_idx[e->bound_col_idx];
        *out_tcol = map->table_col_idx[e->bound_col_idx];
        return true;
    }
    return false;
}

static bool materialize_expr_cols(vx_ast_expr_t *e, const col_slot_map_t *map,
                                  vx_batch_t *b, vx_arena_t *scratch) {
    if (!e) return true;
    switch (e->kind) {
    case VX_AEXPR_IDENT: {
        uint32_t bcol = 0u, tcol = 0u;
        if (!resolve_ast_ident_batch(e, map, &bcol, &tcol)) return false;
        if (bcol >= b->ncols) return false;
        return vx_batch_materialize_col(b, bcol, tcol, scratch) == VX_OK;
    }
    case VX_AEXPR_UNARY:
    case VX_AEXPR_IS_NULL:
    case VX_AEXPR_IS_NOT_NULL:
        return materialize_expr_cols(e->u.unary.operand, map, b, scratch);
    case VX_AEXPR_BINARY:
        return materialize_expr_cols(e->u.binary.lhs, map, b, scratch) &&
               materialize_expr_cols(e->u.binary.rhs, map, b, scratch);
    case VX_AEXPR_CALL:
        for (uint32_t i = 0u; i < e->u.call.nargs; ++i) {
            if (!materialize_expr_cols(e->u.call.args[i], map, b, scratch)) return false;
        }
        return true;
    case VX_AEXPR_LIST:
        for (uint32_t i = 0u; i < e->u.list.nitems; ++i) {
            if (!materialize_expr_cols(e->u.list.items[i], map, b, scratch)) return false;
        }
        return true;
    default:
        return true;
    }
}

static vx_val_t eval_scalar_ast(const vx_ast_expr_t *e, const col_slot_map_t *map,
                                const vx_batch_t *b, uint32_t row, vx_arena_t *scratch,
                                bool *out_oom) {
    vx_val_t out;
    memset(&out, 0, sizeof(out));
    out.type = e->val_type;

    if (e->is_const) return e->const_val;

    switch (e->kind) {
    case VX_AEXPR_NULL:
        out.is_null = true;
        return out;
    case VX_AEXPR_IDENT: {
        uint32_t bcol = 0u, tcol = 0u;
        (void)tcol;
        if (!resolve_ast_ident_batch(e, map, &bcol, &tcol) || bcol >= b->ncols) {
            out.is_null = true;
            return out;
        }
        return vx_val_from_vec_row(&b->cols[bcol], row);
    }
    case VX_AEXPR_IS_NULL:
    case VX_AEXPR_IS_NOT_NULL: {
        vx_val_t v = eval_scalar_ast(e->u.unary.operand, map, b, row, scratch, out_oom);
        out.type = VX_TYPE_BOOL;
        out.v.b  = (e->kind == VX_AEXPR_IS_NULL) ? v.is_null : !v.is_null;
        return out;
    }
    case VX_AEXPR_UNARY: {
        vx_val_t v = eval_scalar_ast(e->u.unary.operand, map, b, row, scratch, out_oom);
        if (e->u.unary.op == VX_AUNOP_NOT) {
            out.type = VX_TYPE_BOOL;
            if (v.is_null) { out.is_null = true; return out; }
            out.v.b = !v.v.b;
            return out;
        }
        if (v.is_null) { out.is_null = true; return out; }
        if (e->val_type == VX_TYPE_F64) {
            double dv = 0.0;
            vx_val_to_f64(&v, &dv);
            out.type  = VX_TYPE_F64;
            out.v.f64 = -dv;
        } else {
            out.type  = VX_TYPE_I64;
            out.v.i64 = (v.type == VX_TYPE_U64) ? -(int64_t)v.v.u64 : -v.v.i64;
        }
        return out;
    }
    case VX_AEXPR_BINARY: {
        if (e->u.binary.op == VX_ABINOP_AND) {
            vx_val_t l = eval_scalar_ast(e->u.binary.lhs, map, b, row, scratch, out_oom);
            if (*out_oom) return out;
            out.type = VX_TYPE_BOOL;
            if (!l.is_null && !l.v.b) { out.v.b = false; return out; }
            vx_val_t r = eval_scalar_ast(e->u.binary.rhs, map, b, row, scratch, out_oom);
            if (*out_oom) return out;
            if (!r.is_null && !r.v.b) { out.v.b = false; return out; }
            if (l.is_null || r.is_null) { out.is_null = true; return out; }
            out.v.b = l.v.b && r.v.b;
            return out;
        }
        if (e->u.binary.op == VX_ABINOP_OR) {
            vx_val_t l = eval_scalar_ast(e->u.binary.lhs, map, b, row, scratch, out_oom);
            if (*out_oom) return out;
            out.type = VX_TYPE_BOOL;
            if (!l.is_null && l.v.b) { out.v.b = true; return out; }
            vx_val_t r = eval_scalar_ast(e->u.binary.rhs, map, b, row, scratch, out_oom);
            if (*out_oom) return out;
            if (!r.is_null && r.v.b) { out.v.b = true; return out; }
            if (l.is_null || r.is_null) { out.is_null = true; return out; }
            out.v.b = l.v.b || r.v.b;
            return out;
        }
        vx_val_t l = eval_scalar_ast(e->u.binary.lhs, map, b, row, scratch, out_oom);
        if (*out_oom) return out;
        if (e->u.binary.op == VX_ABINOP_IN) {
            out.type = VX_TYPE_BOOL;
            if (l.is_null) { out.is_null = true; return out; }
            const vx_ast_expr_t *lst = e->u.binary.rhs;
            for (uint32_t i = 0u; i < lst->u.list.nitems; ++i) {
                vx_val_t it = eval_scalar_ast(lst->u.list.items[i], map, b, row, scratch, out_oom);
                if (*out_oom) return out;
                if (vx_val_cmp_op(&l, &it, VX_CMP_EQ)) {
                    out.v.b = true;
                    return out;
                }
            }
            out.v.b = false;
            return out;
        }
        vx_val_t r = eval_scalar_ast(e->u.binary.rhs, map, b, row, scratch, out_oom);
        if (*out_oom) return out;
        if (e->u.binary.op >= VX_ABINOP_EQ && e->u.binary.op <= VX_ABINOP_GE) {
            out.type = VX_TYPE_BOOL;
            if (l.is_null || r.is_null) { out.is_null = true; return out; }
            vx_cmp_op_t cop = (e->u.binary.op == VX_ABINOP_EQ) ? VX_CMP_EQ :
                              (e->u.binary.op == VX_ABINOP_NE) ? VX_CMP_NE :
                              (e->u.binary.op == VX_ABINOP_LT) ? VX_CMP_LT :
                              (e->u.binary.op == VX_ABINOP_LE) ? VX_CMP_LE :
                              (e->u.binary.op == VX_ABINOP_GT) ? VX_CMP_GT : VX_CMP_GE;
            out.v.b = vx_val_cmp_op(&l, &r, cop);
            return out;
        }
        if (l.is_null || r.is_null) { out.is_null = true; return out; }
        if (e->val_type == VX_TYPE_F64) {
            double dl = 0.0, dr = 0.0;
            vx_val_to_f64(&l, &dl);
            vx_val_to_f64(&r, &dr);
            out.v.f64 =
                (e->u.binary.op == VX_ABINOP_MUL) ? (dl * dr) :
                (e->u.binary.op == VX_ABINOP_DIV) ? ((dr == 0.0) ? NAN : (dl / dr)) :
                (e->u.binary.op == VX_ABINOP_MOD) ? ((dr == 0.0) ? NAN : fmod(dl, dr)) :
                (e->u.binary.op == VX_ABINOP_ADD) ? (dl + dr) : (dl - dr);
            return out;
        }
        if (e->val_type == VX_TYPE_U64) {
            uint64_t ul = (l.type == VX_TYPE_U64) ? l.v.u64 : (uint64_t)l.v.i64;
            uint64_t ur = (r.type == VX_TYPE_U64) ? r.v.u64 : (uint64_t)r.v.i64;
            if (e->u.binary.op == VX_ABINOP_MOD && ur == 0ULL) { out.is_null = true; return out; }
            out.v.u64 = (e->u.binary.op == VX_ABINOP_MUL) ? (ul * ur) :
                        (e->u.binary.op == VX_ABINOP_MOD) ? (ul % ur) :
                        (e->u.binary.op == VX_ABINOP_ADD) ? (ul + ur) : (ul - ur);
            return out;
        }
        int64_t il = (l.type == VX_TYPE_U64) ? (int64_t)l.v.u64 : l.v.i64;
        int64_t ir = (r.type == VX_TYPE_U64) ? (int64_t)r.v.u64 : r.v.i64;
        if (e->u.binary.op == VX_ABINOP_MOD && ir == 0) { out.is_null = true; return out; }
        out.v.i64 = (e->u.binary.op == VX_ABINOP_MUL) ? (il * ir) :
                    (e->u.binary.op == VX_ABINOP_MOD) ? (il % ir) :
                    (e->u.binary.op == VX_ABINOP_ADD) ? (il + ir) : (il - ir);
        return out;
    }
    case VX_AEXPR_CALL: {
        vx_val_t av[4];
        memset(av, 0, sizeof(av));
        for (uint32_t i = 0u; i < e->u.call.nargs && i < 4u; ++i) {
            av[i] = eval_scalar_ast(e->u.call.args[i], map, b, row, scratch, out_oom);
            if (*out_oom) return out;
        }
        switch (e->u.call.builtin_id) {
        case VX_FN_LEN:
            out.type = VX_TYPE_I64;
            if (av[0].is_null) { out.is_null = true; return out; }
            out.v.i64 = (int64_t)av[0].v.str.len;
            return out;
        case VX_FN_LOWER:
        case VX_FN_UPPER: {
            out.type = VX_TYPE_STR;
            if (av[0].is_null) { out.is_null = true; return out; }
            int32_t slen = av[0].v.str.len;
            char   *buf  = (char *)vx_arena_alloc(scratch, (size_t)slen + 1u);
            if (!buf) { *out_oom = true; out.is_null = true; return out; }
            for (int32_t i = 0; i < slen; ++i) {
                unsigned char ch = (unsigned char)av[0].v.str.ptr[i];
                if (e->u.call.builtin_id == VX_FN_LOWER) {
                    buf[i] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + ('a' - 'A')) : (char)ch;
                } else {
                    buf[i] = (ch >= 'a' && ch <= 'z') ? (char)(ch - ('a' - 'A')) : (char)ch;
                }
            }
            buf[slen]      = '\0';
            out.v.str.ptr  = buf;
            out.v.str.len  = slen;
            return out;
        }
        case VX_FN_STARTSWITH:
            out.type = VX_TYPE_BOOL;
            if (av[0].is_null || av[1].is_null) { out.is_null = true; return out; }
            out.v.b = (av[0].v.str.len >= av[1].v.str.len &&
                       (av[1].v.str.len == 0 ||
                        memcmp(av[0].v.str.ptr, av[1].v.str.ptr, (size_t)av[1].v.str.len) == 0));
            return out;
        case VX_FN_CONTAINS: {
            out.type = VX_TYPE_BOOL;
            if (av[0].is_null || av[1].is_null) { out.is_null = true; return out; }
            int32_t hl = av[0].v.str.len, nl = av[1].v.str.len;
            if (nl == 0) { out.v.b = true; return out; }
            if (nl > hl) { out.v.b = false; return out; }
            bool hit = false;
            for (int32_t i = 0; i <= hl - nl; ++i) {
                if (memcmp(av[0].v.str.ptr + i, av[1].v.str.ptr, (size_t)nl) == 0) {
                    hit = true;
                    break;
                }
            }
            out.v.b = hit;
            return out;
        }
        case VX_FN_COALESCE:
            for (uint32_t i = 0u; i < e->u.call.nargs && i < 4u; ++i) {
                if (!av[i].is_null) return av[i];
            }
            out.is_null = true;
            return out;
        case VX_FN_ABS:
            if (av[0].is_null) { out.is_null = true; return out; }
            if (av[0].type == VX_TYPE_F64) {
                out.type  = VX_TYPE_F64;
                out.v.f64 = fabs(av[0].v.f64);
            } else if (av[0].type == VX_TYPE_U64) {
                out.type  = VX_TYPE_U64;
                out.v.u64 = av[0].v.u64;
            } else {
                out.type  = VX_TYPE_I64;
                out.v.i64 = (av[0].v.i64 == INT64_MIN) ? INT64_MIN :
                            (av[0].v.i64 < 0 ? -av[0].v.i64 : av[0].v.i64);
            }
            return out;
        case VX_FN_ROUND: {
            out.type = VX_TYPE_F64;
            if (av[0].is_null) { out.is_null = true; return out; }
            double dv = 0.0;
            vx_val_to_f64(&av[0], &dv);
            if (e->u.call.nargs == 2u && !av[1].is_null) {
                int64_t prec = (av[1].type == VX_TYPE_U64) ? (int64_t)av[1].v.u64 : av[1].v.i64;
                double  fac  = pow(10.0, (double)prec);
                out.v.f64    = round(dv * fac) / fac;
            } else {
                out.v.f64 = round(dv);
            }
            return out;
        }
        }
        break;
    }
    default:
        break;
    }
    out.is_null = true;
    return out;
}

/* --- Custom AST Filter Operator --- */
typedef struct expr_filter_cfg {
    vx_ast_expr_t **preds;
    uint32_t        n_preds;
    col_slot_map_t  map;
} expr_filter_cfg_t;

static vx_status_t ef_init_g(const vx_op_t *op, vx_exec_ctx_t *ctx, void **gs) {
    (void)op; (void)ctx; *gs = NULL; return VX_OK;
}
static vx_status_t ef_init_l(const vx_op_t *op, vx_exec_ctx_t *ctx, void *gs, void **ls) {
    (void)op; (void)ctx; (void)gs; *ls = NULL; return VX_OK;
}
static void ef_destroy_l(void *ls) { (void)ls; }
static void ef_destroy_g(void *gs) { (void)gs; }

static vx_op_res_t ef_process(const vx_op_t *op, vx_exec_ctx_t *ctx,
                              void *gs, void *ls, vx_batch_t *in, vx_batch_t *out) {
    (void)gs; (void)ls;
    const expr_filter_cfg_t *cfg = (const expr_filter_cfg_t *)op->plan_cfg;
    if (in->sel.count == 0u) return VX_OP_NEED_MORE_INPUT;

    for (uint32_t p = 0u; p < cfg->n_preds; ++p) {
        if (!materialize_expr_cols(cfg->preds[p], &cfg->map, in, ctx->scratch)) {
            if (ctx->err) ctx->err->code = VX_ERR_OOM;
            return VX_OP_OOM;
        }
    }

    vx_sel_t out_sel;
    uint32_t nkeep = 0u;
    bool     all   = in->sel.is_identity;
    bool     oom   = false;

    for (uint32_t i = 0u; i < in->sel.count; ++i) {
        uint32_t row  = in->sel.is_identity ? i : in->sel.idx[i];
        bool     pass = true;
        for (uint32_t p = 0u; p < cfg->n_preds; ++p) {
            vx_val_t v = eval_scalar_ast(cfg->preds[p], &cfg->map, in, row, ctx->scratch, &oom);
            if (oom) {
                if (ctx->err) ctx->err->code = VX_ERR_OOM;
                return VX_OP_OOM;
            }
            if (v.is_null || !v.v.b) {
                pass = false;
                break;
            }
        }
        if (pass) {
            out_sel.idx[nkeep++] = row;
        } else {
            all = false;
        }
    }

    if (nkeep == 0u) return VX_OP_NEED_MORE_INPUT;
    in->sel.count       = nkeep;
    in->sel.is_identity = all;
    if (nkeep > 0u) memcpy(in->sel.idx, out_sel.idx, nkeep * sizeof(uint32_t));
    vx_batch_forward_shallow(in, out);
    return VX_OP_NEED_MORE_INPUT;
}

static const vx_op_vtbl_t VX_OP_EXPR_FILTER = {
    .name           = "ExprFilter",
    .init_global    = ef_init_g,
    .init_local     = ef_init_l,
    .execute        = ef_process,
    .destroy_local  = ef_destroy_l,
    .destroy_global = ef_destroy_g
};

/* --- Custom AST Project Operator --- */
typedef struct expr_project_cfg {
    uint32_t        n_out_cols;
    vx_ast_expr_t **exprs;
    vx_type_t      *out_types;
    col_slot_map_t  map;
} expr_project_cfg_t;

static vx_status_t ep_init_g(const vx_op_t *op, vx_exec_ctx_t *ctx, void **gs) {
    (void)op; (void)ctx; *gs = NULL; return VX_OK;
}
static vx_status_t ep_init_l(const vx_op_t *op, vx_exec_ctx_t *ctx, void *gs, void **ls) {
    (void)op; (void)ctx; (void)gs; *ls = NULL; return VX_OK;
}
static void ep_destroy_l(void *ls) { (void)ls; }
static void ep_destroy_g(void *gs) { (void)gs; }

static vx_op_res_t ep_process(const vx_op_t *op, vx_exec_ctx_t *ctx,
                              void *gs, void *ls, vx_batch_t *in, vx_batch_t *out) {
    (void)gs; (void)ls;
    const expr_project_cfg_t *cfg = (const expr_project_cfg_t *)op->plan_cfg;
    uint32_t nrows = in->sel.count;
    if (nrows == 0u) return VX_OP_NEED_MORE_INPUT;

    for (uint32_t o = 0u; o < cfg->n_out_cols; ++o) {
        if (!materialize_expr_cols(cfg->exprs[o], &cfg->map, in, ctx->scratch)) {
            if (ctx->err) ctx->err->code = VX_ERR_OOM;
            return VX_OP_OOM;
        }
    }

    vx_batch_reset(out);
    out->ncols           = cfg->n_out_cols;
    out->sel.count       = nrows;
    out->sel.is_identity = true;
    for (uint32_t i = 0u; i < nrows; ++i) out->sel.idx[i] = i;

    for (uint32_t o = 0u; o < cfg->n_out_cols; ++o) {
        const vx_ast_expr_t *ex   = cfg->exprs[o];
        vx_vec_t            *ovec = &out->cols[o];
        vx_type_t            vt   = cfg->out_types[o];

        if (ex->kind == VX_AEXPR_IDENT) {
            uint32_t bcol = 0u, tcol = 0u;
            (void)tcol;
            if (!resolve_ast_ident_batch(ex, &cfg->map, &bcol, &tcol) || bcol >= in->ncols) {
                if (ctx->err) ctx->err->code = VX_ERR_INVALID;
                return VX_OP_ERR;
            }
            const vx_vec_t *ivec = &in->cols[bcol];
            if (in->sel.is_identity && ivec->kind == VX_VEC_FLAT) {
                *ovec       = *ivec;
                ovec->owner = vx_owner_retain(ivec->owner);
                continue;
            }
        }

        size_t    esz  = vx_exec_type_size(vt);
        void     *data = vx_arena_alloc_aligned(ctx->scratch, (size_t)nrows * esz, 64u);
        size_t    vw   = ((size_t)nrows + 63u) >> 6;
        uint64_t *val  = (uint64_t *)vx_arena_calloc(ctx->scratch, vw ? vw : 1u, sizeof(uint64_t));
        if (!data || !val) {
            vx_batch_reset(out);
            if (ctx->err) ctx->err->code = VX_ERR_OOM;
            return VX_OP_OOM;
        }
        memset(data, 0, (size_t)nrows * esz);

        vx_strpool_t *sp        = NULL;
        bool          any_nulls = false;
        bool          oom       = false;

        for (uint32_t r = 0u; r < nrows; ++r) {
            uint32_t src_row = in->sel.is_identity ? r : in->sel.idx[r];
            vx_val_t v       = eval_scalar_ast(ex, &cfg->map, in, src_row, ctx->scratch, &oom);
            if (oom) {
                vx_batch_reset(out);
                if (ctx->err) ctx->err->code = VX_ERR_OOM;
                return VX_OP_OOM;
            }
            if (v.is_null) {
                any_nulls = true;
                continue;
            }
            val[r >> 6] |= (1ULL << (r & 63u));
            switch (vt) {
            case VX_TYPE_I64:
                ((int64_t *)data)[r] = (v.type == VX_TYPE_U64) ? (int64_t)v.v.u64 : v.v.i64;
                break;
            case VX_TYPE_U64:
                ((uint64_t *)data)[r] = (v.type == VX_TYPE_I64) ? (uint64_t)v.v.i64 : v.v.u64;
                break;
            case VX_TYPE_F64: {
                double df = 0.0;
                vx_val_to_f64(&v, &df);
                ((double *)data)[r] = df;
                break;
            }
            case VX_TYPE_BOOL:
                ((uint8_t *)data)[r] = v.v.b ? 1u : 0u;
                break;
            case VX_TYPE_STR: {
                vx_strview_t *sv = &((vx_strview_t *)data)[r];
                if (v.v.str.len <= VX_STR_INLINE_MAX) {
                    *sv = vx_strview_inline((const uint8_t *)v.v.str.ptr, v.v.str.len);
                } else {
                    if (!sp) {
                        sp = (vx_strpool_t *)vx_arena_calloc(ctx->scratch, 1u, sizeof(*sp));
                        const uint8_t **ptrs = (const uint8_t **)vx_arena_alloc(
                            ctx->scratch, (size_t)nrows * sizeof(*ptrs));
                        int64_t *lens = (int64_t *)vx_arena_alloc(
                            ctx->scratch, (size_t)nrows * sizeof(*lens));
                        if (!sp || !ptrs || !lens) {
                            vx_batch_reset(out);
                            if (ctx->err) ctx->err->code = VX_ERR_OOM;
                            return VX_OP_OOM;
                        }
                        sp->ptrs = ptrs;
                        sp->lens = lens;
                        sp->cap  = nrows;
                    }
                    uint8_t *copy = (uint8_t *)vx_arena_alloc(ctx->scratch, (size_t)v.v.str.len);
                    if (!copy) {
                        vx_batch_reset(out);
                        if (ctx->err) ctx->err->code = VX_ERR_OOM;
                        return VX_OP_OOM;
                    }
                    memcpy(copy, v.v.str.ptr, (size_t)v.v.str.len);
                    uint32_t bidx     = sp->nbufs++;
                    sp->ptrs[bidx]    = copy;
                    sp->lens[bidx]    = (int64_t)v.v.str.len;
                    memset(sv, 0, sizeof(*sv));
                    sv->out.len = v.v.str.len;
                    memcpy(sv->out.prefix, copy, 4u);
                    sv->out.buf_idx = (int32_t)bidx;
                    sv->out.offset  = 0;
                }
                break;
            }
            }
        }

        ovec->type      = vt;
        ovec->kind      = VX_VEC_FLAT;
        ovec->phys_len  = nrows;
        ovec->has_nulls = any_nulls ? 1u : 0u;
        ovec->data      = data;
        ovec->validity  = any_nulls ? val : NULL;
        ovec->strpool   = sp;
        ovec->owner     = vx_owner_retain(&ctx->scratch->hdr);
    }

    return VX_OP_NEED_MORE_INPUT;
}

static const vx_op_vtbl_t VX_OP_EXPR_PROJECT = {
    .name           = "ExprProject",
    .init_global    = ep_init_g,
    .init_local     = ep_init_l,
    .execute        = ep_process,
    .destroy_local  = ep_destroy_l,
    .destroy_global = ep_destroy_g
};

/* ============================================================================
 * 3. Custom V2 Sources (EMPTY, PK_POINT, SEC_IDX)
 * ============================================================================ */
static vx_status_t empty_init_g(const vx_source_t *s, vx_exec_ctx_t *ctx, void **gs) {
    (void)s; (void)ctx; *gs = NULL; return VX_OK;
}
static vx_status_t empty_init_l(const vx_source_t *s, vx_exec_ctx_t *ctx, void *gs, void **ls) {
    (void)s; (void)ctx; (void)gs; *ls = NULL; return VX_OK;
}
static vx_op_res_t empty_next(const vx_source_t *s, vx_exec_ctx_t *ctx,
                              void *gs, void *ls, vx_batch_t *out) {
    (void)s; (void)ctx; (void)gs; (void)ls; (void)out; return VX_OP_FINISHED;
}
static void empty_destroy_l(void *ls) { (void)ls; }
static void empty_destroy_g(void *gs) { (void)gs; }

const vx_source_vtbl_t VX_SOURCE_EMPTY = {
    .name           = "EmptySource",
    .init_global    = empty_init_g,
    .init_local     = empty_init_l,
    .next_batch     = empty_next,
    .destroy_local  = empty_destroy_l,
    .destroy_global = empty_destroy_g
};

/* --- PK_POINT Source --- */
typedef struct pk_src_gstate {
    _Atomic bool          claimed;
    bool                  found;
    const vx_chunk_t     *chunk;
    vx_owner_t           *chunk_owner;
    uint32_t              local_row;
} pk_src_gstate_t;

static vx_status_t pk_init_g(const vx_source_t *s, vx_exec_ctx_t *ctx, void **gs) {
    (void)ctx;
    const vx_pk_src_cfg_t *cfg = (const vx_pk_src_cfg_t *)s->plan_cfg;
    if (!cfg || !cfg->ts) return VX_ERR_INVALID;

    pk_src_gstate_t *st = (pk_src_gstate_t *)calloc(1u, sizeof(*st));
    if (!st) return VX_ERR_OOM;

    vx_pk_loc_t loc;
    vx_status_t lrc = vx_db_pk_lookup(cfg->ts, cfg->pk_val, &loc);
    if (lrc != VX_OK) {
        free(st);
        return lrc;
    }

    if (loc.found) {
        st->found = true;
        if (loc.is_cold) {
            const vx_cold_seg_entry_t *ce = &cfg->ts->cold[loc.tier_idx];
            uint32_t ck   = loc.row_idx / VX_BATCH_CAP;
            uint32_t lrow = loc.row_idx % VX_BATCH_CAP;
            if (ck >= ce->seg->nchunks || lrow >= ce->seg->chunk_views[ck]->nrows) {
                free(st);
                return VX_ERR_CORRUPT;
            }
            st->chunk       = ce->seg->chunk_views[ck];
            st->chunk_owner = vx_owner_retain(&ce->seg->hdr);
            st->local_row   = lrow;
        } else {
            st->chunk       = cfg->ts->hot[loc.tier_idx].chunk;
            st->chunk_owner = vx_owner_retain((vx_owner_t *)(uintptr_t)&st->chunk->hdr);
            st->local_row   = loc.row_idx;
        }
    }
    *gs = st;
    return VX_OK;
}

static vx_status_t pk_init_l(const vx_source_t *s, vx_exec_ctx_t *ctx, void *gs, void **ls) {
    (void)s; (void)ctx; *ls = gs; return VX_OK;
}

static vx_op_res_t pk_next(const vx_source_t *s, vx_exec_ctx_t *ctx,
                           void *gs, void *ls, vx_batch_t *out) {
    (void)ls;
    const vx_pk_src_cfg_t *cfg = (const vx_pk_src_cfg_t *)s->plan_cfg;
    pk_src_gstate_t       *st  = (pk_src_gstate_t *)gs;
    if (!st->found || atomic_exchange_explicit(&st->claimed, true, memory_order_acq_rel)) {
        return VX_OP_FINISHED;
    }

    vx_batch_reset(out);
    out->ncols           = cfg->out_ncols;
    out->sel.count       = 1u;
    out->sel.idx[0]      = st->local_row;
    out->sel.is_identity = (st->local_row == 0u);
    out->row_src.src_ctx   = (void *)st->chunk;
    out->row_src.src_owner = vx_owner_retain(st->chunk_owner);
    out->row_src.fetch_col = vx_scan_fetch_col;
    out->row_src.row_offset = 0u;

    for (uint32_t b = 0u; b < cfg->out_ncols; ++b) {
        vx_status_t rc = vx_bind_col_chunk(st->chunk, cfg->col_ids[b], &out->sel,
                                           ctx->scratch, &out->cols[b]);
        if (rc != VX_OK) {
            if (ctx->err) ctx->err->code = rc;
            return (rc == VX_ERR_OOM) ? VX_OP_OOM : VX_OP_ERR;
        }
    }
    return VX_OP_HAVE_MORE_OUTPUT;
}

static void pk_destroy_l(void *ls) { (void)ls; }
static void pk_destroy_g(void *gs) {
    pk_src_gstate_t *st = (pk_src_gstate_t *)gs;
    if (!st) return;
    if (st->chunk_owner) vx_owner_release(st->chunk_owner);
    free(st);
}

const vx_source_vtbl_t VX_SOURCE_PK_POINT = {
    .name           = "PKLookupSource",
    .init_global    = pk_init_g,
    .init_local     = pk_init_l,
    .next_batch     = pk_next,
    .destroy_local  = pk_destroy_l,
    .destroy_global = pk_destroy_g
};

/* --- SEC_IDX Source (Cold .idx + Hot Scan Runs) --- */
typedef struct idx_hit_item {
    const vx_chunk_t *chunk;
    vx_owner_t       *owner;
    uint32_t          local_row;
} idx_hit_item_t;

typedef struct idx_src_gstate {
    idx_hit_item_t *hits;
    uint32_t        n_hits;
    uint32_t        cap_hits;
    _Atomic uint32_t cursor;
    pthread_mutex_t mu;
    bool            has_mu;
} idx_src_gstate_t;

static vx_status_t idx_push_hit(idx_src_gstate_t *gs, const vx_chunk_t *chunk,
                                vx_owner_t *owner, uint32_t lrow) {
    if (gs->n_hits == gs->cap_hits) {
        uint32_t ncap = gs->cap_hits ? gs->cap_hits * 2u : 64u;
        idx_hit_item_t *nh = (idx_hit_item_t *)realloc(gs->hits, (size_t)ncap * sizeof(*nh));
        if (!nh) return VX_ERR_OOM;
        gs->hits     = nh;
        gs->cap_hits = ncap;
    }
    gs->hits[gs->n_hits].chunk     = chunk;
    gs->hits[gs->n_hits].owner     = vx_owner_retain(owner);
    gs->hits[gs->n_hits].local_row = lrow;
    gs->n_hits++;
    return VX_OK;
}

typedef struct cold_hit_ctx {
    idx_src_gstate_t *gs;
    const vx_seg_t   *seg;
    vx_status_t       err;
} cold_hit_ctx_t;

static vx_status_t on_cold_idx_hit(void *vctx, uint32_t seg_row_idx, bool *out_stop) {
    cold_hit_ctx_t *hc = (cold_hit_ctx_t *)vctx;
    uint32_t ck   = seg_row_idx / VX_BATCH_CAP;
    uint32_t lrow = seg_row_idx % VX_BATCH_CAP;
    if (ck >= hc->seg->nchunks || lrow >= hc->seg->chunk_views[ck]->nrows) {
        hc->err   = VX_ERR_CORRUPT;
        *out_stop = true;
        return VX_ERR_CORRUPT;
    }
    vx_status_t st = idx_push_hit(hc->gs, hc->seg->chunk_views[ck],
                                  (vx_owner_t *)&hc->seg->hdr, lrow);
    if (st != VX_OK) {
        hc->err   = st;
        *out_stop = true;
    }
    return st;
}

typedef struct guarded_idx_probe {
    const vx_idx_src_cfg_t    *cfg;
    const vx_cold_seg_entry_t *ce;
    const vx_idx_file_t       *idx;
    cold_hit_ctx_t            *hc;
} guarded_idx_probe_t;

static vx_status_t guarded_idx_probe_fn(void *vctx) {
    guarded_idx_probe_t *gp = (guarded_idx_probe_t *)vctx;
    if (gp->cfg->is_eq) {
        return vx_idx_lookup_eq(gp->idx, (const vx_delmap_t *const *)gp->ce->chunk_delmaps,
                                gp->cfg->eq_bytes, gp->cfg->eq_len, on_cold_idx_hit, gp->hc);
    }
    vx_art_bound_t lo = {
        .key       = gp->cfg->lo_bytes,
        .len       = gp->cfg->lo_len,
        .inclusive = gp->cfg->lo_inc,
        .unbounded = !gp->cfg->has_lo
    };
    vx_art_bound_t hi = {
        .key       = gp->cfg->hi_bytes,
        .len       = gp->cfg->hi_len,
        .inclusive = gp->cfg->hi_inc,
        .unbounded = !gp->cfg->has_hi
    };
    return vx_art_scan_range(gp->idx, (const vx_delmap_t *const *)gp->ce->chunk_delmaps,
                             lo, hi, on_cold_idx_hit, gp->hc);
}

static bool chunk_row_is_live(const vx_delmap_t *dm, uint32_t row) {
    return !dm || ((dm->bits[row >> 6] >> (row & 63u)) & 1ULL) == 0ULL;
}

static vx_status_t collect_hot_or_fallback_chunk(idx_src_gstate_t *gs, const vx_chunk_t *ch,
                                                 const vx_delmap_t *dm, vx_owner_t *owner,
                                                 uint32_t key_col, const vx_idx_src_cfg_t *cfg) {
    for (uint32_t r = 0u; r < ch->nrows; ++r) {
        if (!chunk_row_is_live(dm, r)) continue;
        if (ch->cols[key_col].encoding == VX_ENC_PLAIN) {
            vx_val_t kv = vx_val_from_chunk_row(ch, key_col, r);
            if (kv.is_null) continue;
            if (cfg->is_eq && cfg->key_type == kv.type) {
                if (!vx_val_cmp_op(&kv, &cfg->eq_val, VX_CMP_EQ)) continue;
            } else if (!cfg->is_eq && cfg->key_type == kv.type) {
                if (cfg->has_lo &&
                    !vx_val_cmp_op(&kv, &cfg->lo_val, cfg->lo_inc ? VX_CMP_GE : VX_CMP_GT)) {
                    continue;
                }
                if (cfg->has_hi &&
                    !vx_val_cmp_op(&kv, &cfg->hi_val, cfg->hi_inc ? VX_CMP_LE : VX_CMP_LT)) {
                    continue;
                }
            }
        }
        vx_status_t st = idx_push_hit(gs, ch, owner, r);
        if (st != VX_OK) return st;
    }
    return VX_OK;
}

static vx_status_t idx_init_g(const vx_source_t *s, vx_exec_ctx_t *ctx, void **gs) {
    (void)ctx;
    const vx_idx_src_cfg_t *cfg = (const vx_idx_src_cfg_t *)s->plan_cfg;
    if (!cfg || !cfg->ts || cfg->idx_pos >= cfg->ts->n_indexes) return VX_ERR_INVALID;

    idx_src_gstate_t *st = (idx_src_gstate_t *)calloc(1u, sizeof(*st));
    if (!st) return VX_ERR_OOM;
    if (pthread_mutex_init(&st->mu, NULL) != 0) {
        free(st);
        return VX_ERR_OOM;
    }
    st->has_mu = true;

    const vx_table_state_t   *ts     = cfg->ts;
    const vx_man_index_def_t *idxdef = &ts->indexes[cfg->idx_pos];
    uint32_t                  lead_c = idxdef->col_ids[0];
    vx_status_t               rc     = VX_OK;

    /* 1. Cold segments: use companion .idx under SIGBUS guard (or fallback scan if NULL) */
    for (uint32_t c = 0u; c < ts->n_cold && rc == VX_OK; ++c) {
        const vx_cold_seg_entry_t *ce = &ts->cold[c];
        if (ce->n_sec_idxs > cfg->idx_pos && ce->sec_idxs && ce->sec_idxs[cfg->idx_pos]) {
            const vx_idx_file_t *idxf = ce->sec_idxs[cfg->idx_pos];
            cold_hit_ctx_t       hc   = { .gs = st, .seg = ce->seg, .err = VX_OK };
            guarded_idx_probe_t  gp   = { .cfg = cfg, .ce = ce, .idx = idxf, .hc = &hc };
            vx_mmap_fault_info_t fi;
            memset(&fi, 0, sizeof(fi));
            rc = vx_mmap_guarded_call(guarded_idx_probe_fn, &gp, idxf->mmap_base,
                                      idxf->mmap_len, &fi);
            if (rc == VX_OK && hc.err != VX_OK) rc = hc.err;
        } else {
            for (uint32_t k = 0u; k < ce->nchunks && rc == VX_OK; ++k) {
                const vx_delmap_t *dm = ce->chunk_delmaps ? ce->chunk_delmaps[k] : NULL;
                rc = collect_hot_or_fallback_chunk(st, ce->seg->chunk_views[k], dm,
                                                   (vx_owner_t *)&ce->seg->hdr, lead_c, cfg);
            }
        }
    }

    /* 2. Hot chunks: filter live rows matching leading key (OP_FILTER checks full preds) */
    for (uint32_t h = 0u; h < ts->n_hot && rc == VX_OK; ++h) {
        rc = collect_hot_or_fallback_chunk(st, ts->hot[h].chunk, ts->hot[h].delmap,
                                           (vx_owner_t *)&ts->hot[h].chunk->hdr, lead_c, cfg);
    }

    if (rc != VX_OK) {
        for (uint32_t i = 0u; i < st->n_hits; ++i) vx_owner_release(st->hits[i].owner);
        free(st->hits);
        pthread_mutex_destroy(&st->mu);
        free(st);
        return rc;
    }

    *gs = st;
    return VX_OK;
}

static vx_status_t idx_init_l(const vx_source_t *s, vx_exec_ctx_t *ctx, void *gs, void **ls) {
    (void)s; (void)ctx; *ls = gs; return VX_OK;
}

static vx_op_res_t idx_next(const vx_source_t *s, vx_exec_ctx_t *ctx,
                            void *gs, void *ls, vx_batch_t *out) {
    (void)ls;
    const vx_idx_src_cfg_t *cfg = (const vx_idx_src_cfg_t *)s->plan_cfg;
    idx_src_gstate_t       *st  = (idx_src_gstate_t *)gs;

    uint32_t start = 0u, end = 0u;
    const vx_chunk_t *batch_chunk = NULL;
    vx_owner_t       *batch_owner = NULL;

    pthread_mutex_lock(&st->mu);
    uint32_t cur = atomic_load_explicit(&st->cursor, memory_order_relaxed);
    if (cur < st->n_hits) {
        start       = cur;
        batch_chunk = st->hits[cur].chunk;
        batch_owner = st->hits[cur].owner;
        end         = cur + 1u;
        while (end < st->n_hits && (end - start) < VX_BATCH_CAP &&
               st->hits[end].chunk == batch_chunk) {
            end++;
        }
        atomic_store_explicit(&st->cursor, end, memory_order_relaxed);
    }
    pthread_mutex_unlock(&st->mu);

    if (start >= end || !batch_chunk) return VX_OP_FINISHED;

    uint32_t cnt = end - start;
    vx_batch_reset(out);
    out->ncols           = cfg->out_ncols;
    out->sel.count       = cnt;
    out->sel.is_identity = (cnt == batch_chunk->nrows);
    for (uint32_t i = 0u; i < cnt; ++i) {
        out->sel.idx[i] = st->hits[start + i].local_row;
        if (out->sel.idx[i] != i) out->sel.is_identity = false;
    }

    out->row_src.src_ctx    = (void *)batch_chunk;
    out->row_src.src_owner  = vx_owner_retain(batch_owner);
    out->row_src.fetch_col  = vx_scan_fetch_col;
    out->row_src.row_offset = 0u;

    for (uint32_t b = 0u; b < cfg->out_ncols; ++b) {
        vx_status_t rc = vx_bind_col_chunk(batch_chunk, cfg->col_ids[b], &out->sel,
                                           ctx->scratch, &out->cols[b]);
        if (rc != VX_OK) {
            if (ctx->err) ctx->err->code = rc;
            return (rc == VX_ERR_OOM) ? VX_OP_OOM : VX_OP_ERR;
        }
    }
    return VX_OP_HAVE_MORE_OUTPUT;
}

static void idx_destroy_l(void *ls) { (void)ls; }
static void idx_destroy_g(void *gs) {
    idx_src_gstate_t *st = (idx_src_gstate_t *)gs;
    if (!st) return;
    for (uint32_t i = 0u; i < st->n_hits; ++i) vx_owner_release(st->hits[i].owner);
    free(st->hits);
    if (st->has_mu) pthread_mutex_destroy(&st->mu);
    free(st);
}

const vx_source_vtbl_t VX_SOURCE_SEC_IDX = {
    .name           = "SecIdxSource",
    .init_global    = idx_init_g,
    .init_local     = idx_init_l,
    .next_batch     = idx_next,
    .destroy_local  = idx_destroy_l,
    .destroy_global = idx_destroy_g
};

/* ============================================================================
 * 4. Physical Plan Lowering (vx_pnode_t -> Pipeline Stages / GraceHashJoin)
 * ============================================================================ */
typedef struct exec_cleanup_item {
    void (*fn)(void *);
    void *arg;
} exec_cleanup_item_t;

typedef struct exec_cleanup_list {
    exec_cleanup_item_t *items;
    uint32_t             n;
    uint32_t             cap;
} exec_cleanup_list_t;

static void cleanup_owner_cb(void *p) { vx_owner_release((vx_owner_t *)p); }
static void cleanup_topk_gs_cb(void *p) { VX_SINK_TOPK.destroy_global(p); }
static void cleanup_sort_gs_cb(void *p) { VX_SINK_EXT_SORT.destroy_global(p); }

static bool cleanup_push(exec_cleanup_list_t *cl, void (*fn)(void *), void *arg) {
    if (!arg || !fn) return true;
    if (cl->n == cl->cap) {
        uint32_t ncap = cl->cap ? cl->cap * 2u : 16u;
        exec_cleanup_item_t *ni =
            (exec_cleanup_item_t *)realloc(cl->items, (size_t)ncap * sizeof(*ni));
        if (!ni) {
            fn(arg);
            return false;
        }
        cl->items = ni;
        cl->cap   = ncap;
    }
    cl->items[cl->n].fn  = fn;
    cl->items[cl->n].arg = arg;
    cl->n++;
    return true;
}

static void cleanup_run_all(exec_cleanup_list_t *cl) {
    for (uint32_t i = cl->n; i > 0u; --i) {
        cl->items[i - 1u].fn(cl->items[i - 1u].arg);
    }
    free(cl->items);
    cl->items = NULL;
    cl->n     = 0u;
    cl->cap   = 0u;
}

typedef struct lower_schema {
    uint32_t    ncols;
    const char *names[64];
    vx_type_t   types[64];
    uint32_t    batch_col[64];     /* logical col c -> current dense batch slot */
    uint32_t    table_col[64];     /* logical col c -> table_col_idx (for Scan/PK/SecIdx) */
    uint32_t    orig_table_id[64];
    uint32_t    orig_col_idx[64];
} lower_schema_t;

typedef struct lower_stream {
    bool                 is_grace;
    const vx_pnode_t    *grace_pnode;
    const vx_lplan_t    *grace_lplan;
    vx_source_t          source;
    vx_op_t              ops[64];
    uint32_t             n_ops;
    bool                 serial_only;
    lower_schema_t       schema;
} lower_stream_t;

typedef struct lower_ctx {
    vx_db_t             *db;
    const vx_catalog_t  *cat;
    vx_arena_t          *arena;
    exec_cleanup_list_t *cleanups;
    const vx_simd_ops_t *simd;
    char                *err_buf;
    size_t               err_sz;
} lower_ctx_t;

static const vx_table_state_t *find_tbl_by_id(const vx_catalog_t *cat, uint32_t table_id) {
    if (!cat) return NULL;
    for (uint32_t i = 0u; i < cat->n_tables; ++i) {
        if (cat->tables[i]->table_id == table_id) return cat->tables[i];
    }
    return NULL;
}

static vx_status_t lower_node_stream(lower_ctx_t *lc, const vx_pnode_t *pn,
                                     const vx_lplan_t *lp, lower_stream_t *out);

static void fill_slot_map_from_schema(const lower_schema_t *sch, col_slot_map_t *map) {
    memset(map, 0, sizeof(*map));
    map->n_entries = sch->ncols;
    for (uint32_t i = 0u; i < sch->ncols && i < 64u; ++i) {
        map->batch_col_idx[i] = sch->batch_col[i];
        map->table_col_idx[i] = sch->table_col[i];
        map->orig_table_id[i] = sch->orig_table_id[i];
        map->orig_col_idx[i]  = sch->orig_col_idx[i];
    }
}

static vx_status_t extract_dense_batch_schema(lower_ctx_t *lc, const lower_schema_t *sch,
                                              uint32_t *out_ncols, const vx_type_t **out_types) {
    uint32_t max_p1 = 0u;
    for (uint32_t c = 0u; c < sch->ncols && c < 64u; ++c) {
        if (sch->batch_col[c] != UINT32_MAX && sch->batch_col[c] + 1u > max_p1) {
            max_p1 = sch->batch_col[c] + 1u;
        }
    }
    vx_type_t *ts = (vx_type_t *)vx_arena_calloc(lc->arena, max_p1 ? max_p1 : 1u, sizeof(vx_type_t));
    if (!ts) return VX_ERR_OOM;
    for (uint32_t c = 0u; c < sch->ncols && c < 64u; ++c) {
        if (sch->batch_col[c] != UINT32_MAX) {
            ts[sch->batch_col[c]] = sch->types[c];
        }
    }
    *out_ncols = max_p1;
    *out_types = ts;
    return VX_OK;
}

static vx_status_t push_filter_preds(lower_ctx_t *lc, const vx_lpred_t *preds, uint32_t n_preds,
                                     const lower_schema_t *sch, vx_op_t *ops, uint32_t *n_ops) {
    if (n_preds == 0u) return VX_OK;

    uint32_t n_simd = 0u, n_gen = 0u;
    for (uint32_t i = 0u; i < n_preds; ++i) {
        if (preds[i].kind == VX_LPRED_CONST_BOOL && !preds[i].const_val) continue;
        if (preds[i].kind == VX_LPRED_CONST_BOOL && preds[i].const_val) continue;
        if (preds[i].kind == VX_LPRED_GENERAL) n_gen++;
        else n_simd++;
    }
    if (n_simd == 0u && n_gen == 0u) return VX_OK;

    uint32_t         bncols = 0u;
    const vx_type_t *btypes = NULL;
    vx_status_t      rc     = extract_dense_batch_schema(lc, sch, &bncols, &btypes);
    if (rc != VX_OK) return rc;

    if (n_simd > 0u) {
        vx_filter_cfg_t  *fc = (vx_filter_cfg_t *)vx_arena_calloc(lc->arena, 1u, sizeof(*fc));
        vx_filter_pred_t *fp = (vx_filter_pred_t *)vx_arena_calloc(lc->arena, n_simd, sizeof(*fp));
        if (!fc || !fp) return VX_ERR_OOM;

        uint32_t k = 0u;
        for (uint32_t i = 0u; i < n_preds; ++i) {
            const vx_lpred_t *lp = &preds[i];
            if (lp->kind == VX_LPRED_CONST_BOOL || lp->kind == VX_LPRED_GENERAL) continue;
            if (lp->col_idx >= sch->ncols) return VX_ERR_INVALID;

            if (lp->kind == VX_LPRED_IS_NULL) fp[k].kind = VX_PRED_IS_NULL;
            else if (lp->kind == VX_LPRED_IS_NOTNULL) fp[k].kind = VX_PRED_IS_NOT_NULL;
            else {
                fp[k].kind = VX_PRED_COL_LIT;
                fp[k].cmp  = lp->op;
                fp[k].type = sch->types[lp->col_idx];
                switch (lp->lit.type) {
                case VX_TYPE_I64:  fp[k].lit.i64 = lp->lit.v.i64; break;
                case VX_TYPE_U64:  fp[k].lit.u64 = lp->lit.v.u64; break;
                case VX_TYPE_F64:  fp[k].lit.f64 = lp->lit.v.f64; break;
                case VX_TYPE_BOOL: fp[k].lit.b   = lp->lit.v.b;   break;
                case VX_TYPE_STR:
                    fp[k].lit.str.ptr = lp->lit.v.str.bytes;
                    fp[k].lit.str.len = lp->lit.v.str.len;
                    break;
                }
            }
            fp[k].batch_col_idx = sch->batch_col[lp->col_idx];
            fp[k].table_col_idx = sch->table_col[lp->col_idx];
            k++;
        }
        fc->preds  = fp;
        fc->npreds = k;
        if (*n_ops >= 64u) return VX_ERR_INVALID;
        ops[*n_ops].vtbl      = &VX_OP_FILTER;
        ops[*n_ops].out_ncols = bncols;
        ops[*n_ops].out_types = btypes;
        ops[*n_ops].plan_cfg  = fc;
        (*n_ops)++;
    }

    if (n_gen > 0u) {
        expr_filter_cfg_t *ec = (expr_filter_cfg_t *)vx_arena_calloc(lc->arena, 1u, sizeof(*ec));
        vx_ast_expr_t    **pa = (vx_ast_expr_t **)vx_arena_calloc(lc->arena, n_gen, sizeof(*pa));
        if (!ec || !pa) return VX_ERR_OOM;

        uint32_t k = 0u;
        for (uint32_t i = 0u; i < n_preds; ++i) {
            if (preds[i].kind != VX_LPRED_GENERAL) continue;
            if (!preds[i].expr_ast) return VX_ERR_INVALID;
            pa[k++] = (vx_ast_expr_t *)preds[i].expr_ast;
        }
        ec->preds   = pa;
        ec->n_preds = n_gen;
        fill_slot_map_from_schema(sch, &ec->map);
        if (*n_ops >= 64u) return VX_ERR_INVALID;
        ops[*n_ops].vtbl      = &VX_OP_EXPR_FILTER;
        ops[*n_ops].out_ncols = bncols;
        ops[*n_ops].out_types = btypes;
        ops[*n_ops].plan_cfg  = ec;
        (*n_ops)++;
    }
    return VX_OK;
}

static vx_status_t lower_scan_leaf(lower_ctx_t *lc, const vx_pnode_t *pn,
                                   const vx_lplan_t *lp, lower_stream_t *out) {
    const vx_lscan_cfg_t  *sc = (const vx_lscan_cfg_t *)lp->node_cfg;
    const vx_table_state_t *ts = find_tbl_by_id(lc->cat, sc->table_id);
    if (!ts) return VX_ERR_SCHEMA;

    memset(out, 0, sizeof(*out));
    out->schema.ncols = ts->ncols;

    for (uint32_t c = 0u; c < ts->ncols; ++c) {
        out->schema.names[c]         = ts->col_names[c];
        out->schema.types[c]         = ts->col_types[c];
        out->schema.table_col[c]     = c;
        out->schema.orig_table_id[c] = ts->table_id;
        out->schema.orig_col_idx[c]  = c;
        out->schema.batch_col[c]     = UINT32_MAX;
    }

    vx_colmask_t req = lp->required_cols;
    if (vx_cm_count(&req) == 0u && ts->ncols > 0u) vx_cm_set(&req, 0u);

    uint32_t   out_ncols  = vx_cm_count(&req);
    uint32_t  *col_ids    = (uint32_t *)vx_arena_alloc(lc->arena, (size_t)out_ncols * sizeof(uint32_t));
    vx_type_t *out_types  = (vx_type_t *)vx_arena_alloc(lc->arena, (size_t)out_ncols * sizeof(vx_type_t));
    uint8_t   *eager_cols = (uint8_t *)vx_arena_calloc(lc->arena, out_ncols, sizeof(uint8_t));
    if (!col_ids || !out_types || !eager_cols) return VX_ERR_OOM;

    uint32_t b = 0u;
    for (uint32_t c = 0u; c < ts->ncols; ++c) {
        if (vx_cm_test(&req, c)) {
            out->schema.batch_col[c] = b;
            col_ids[b]               = c;
            out_types[b]             = ts->col_types[c];
            if (vx_cm_test(&sc->eager_cols, c)) eager_cols[b] = 1u;
            b++;
        }
    }

    if (sc->short_circuit_empty || pn->access.path == VX_ACCESS_EMPTY) {
        out->source.vtbl      = &VX_SOURCE_EMPTY;
        out->source.out_ncols = out_ncols;
        out->source.out_types = out_types;
        out->serial_only      = true;
        return VX_OK;
    }

    if (pn->access.path == VX_ACCESS_PK_POINT) {
        const vx_lpred_t *pkp = NULL;
        for (uint32_t i = 0u; i < sc->n_pushed_preds; ++i) {
            if (sc->pushed_preds[i].kind == VX_LPRED_CMP_LIT &&
                sc->pushed_preds[i].op == VX_CMP_EQ &&
                sc->pushed_preds[i].col_idx == ts->pk_col_idx) {
                pkp = &sc->pushed_preds[i];
                break;
            }
        }
        if (pkp) {
            vx_pk_src_cfg_t *pcfg = (vx_pk_src_cfg_t *)vx_arena_calloc(lc->arena, 1u, sizeof(*pcfg));
            if (!pcfg) return VX_ERR_OOM;
            vx_val_t pk_v = vx_val_from_lit(&pkp->lit);
            uint64_t pk_u = 0ULL;
            if (!vx_val_to_pk_u64(&pk_v, ts->col_types[ts->pk_col_idx], &pk_u)) {
                out->source.vtbl      = &VX_SOURCE_EMPTY;
                out->source.out_ncols = out_ncols;
                out->source.out_types = out_types;
                out->serial_only      = true;
                return VX_OK;
            }
            pcfg->ts        = ts;
            pcfg->pk_val    = pk_u;
            pcfg->out_ncols = out_ncols;
            pcfg->col_ids   = col_ids;

            out->source.vtbl      = &VX_SOURCE_PK_POINT;
            out->source.out_ncols = out_ncols;
            out->source.out_types = out_types;
            out->source.plan_cfg  = pcfg;
            out->serial_only      = true;

            /* Push any extra non-PK residual predicates */
            for (uint32_t i = 0u; i < sc->n_pushed_preds; ++i) {
                if (&sc->pushed_preds[i] != pkp) {
                    vx_status_t st = push_filter_preds(lc, &sc->pushed_preds[i], 1u,
                                                       &out->schema, out->ops, &out->n_ops);
                    if (st != VX_OK) return st;
                }
            }
            return VX_OK;
        }
    }

    if (pn->access.path == VX_ACCESS_SEC_HASH || pn->access.path == VX_ACCESS_SEC_ART_RANGE) {
        uint32_t                  idx_pos = UINT32_MAX;
        const vx_man_index_def_t *idxdef  = NULL;
        for (uint32_t i = 0u; i < ts->n_indexes; ++i) {
            if (ts->indexes[i].index_id == pn->access.index_id) {
                idx_pos = i;
                idxdef  = &ts->indexes[i];
                break;
            }
        }
        if (idxdef && idxdef->ncols > 0u) {
            vx_idx_src_cfg_t *icfg = (vx_idx_src_cfg_t *)vx_arena_calloc(lc->arena, 1u, sizeof(*icfg));
            if (!icfg) return VX_ERR_OOM;
            icfg->ts        = ts;
            icfg->idx_pos   = idx_pos;
            icfg->out_ncols = out_ncols;
            icfg->col_ids   = col_ids;

            uint32_t eq_prefix = 0u;
            while (eq_prefix < idxdef->ncols) {
                uint32_t kcol = idxdef->col_ids[eq_prefix];
                bool found = false;
                for (uint32_t i = 0u; i < sc->n_pushed_preds; ++i) {
                    if (sc->pushed_preds[i].kind == VX_LPRED_CMP_LIT &&
                        sc->pushed_preds[i].op == VX_CMP_EQ &&
                        sc->pushed_preds[i].col_idx == kcol) {
                        found = true;
                        break;
                    }
                }
                if (!found) break;
                eq_prefix++;
            }

            if (eq_prefix == idxdef->ncols) {
                /* Full key equality */
                uint8_t *ebuf = (uint8_t *)vx_arena_alloc(lc->arena, 1024u);
                if (!ebuf) return VX_ERR_OOM;
                size_t total_len = 0u;
                for (uint32_t kc = 0u; kc < idxdef->ncols; ++kc) {
                    for (uint32_t i = 0u; i < sc->n_pushed_preds; ++i) {
                        const vx_lpred_t *p = &sc->pushed_preds[i];
                        if (p->kind == VX_LPRED_CMP_LIT && p->op == VX_CMP_EQ &&
                            p->col_idx == idxdef->col_ids[kc]) {
                            size_t need = (p->lit.type == VX_TYPE_STR)
                                              ? ((size_t)p->lit.v.str.len * 2u + 4u) : 16u;
                            if (total_len + need > 1024u) {
                                ebuf = NULL;
                                break;
                            }
                            if (kc == 0u) {
                                icfg->key_type = p->lit.type;
                                icfg->eq_val   = vx_val_from_lit(&p->lit);
                            }
                            total_len += vx_encode_plan_lit_key(&p->lit, ebuf + total_len);
                            break;
                        }
                    }
                    if (!ebuf) break;
                }
                if (ebuf && total_len > 0u) {
                    icfg->is_eq    = true;
                    icfg->eq_bytes = ebuf;
                    icfg->eq_len   = (uint32_t)total_len;

                    out->source.vtbl      = &VX_SOURCE_SEC_IDX;
                    out->source.out_ncols = out_ncols;
                    out->source.out_types = out_types;
                    out->source.plan_cfg  = icfg;
                    return push_filter_preds(lc, sc->pushed_preds, sc->n_pushed_preds,
                                             &out->schema, out->ops, &out->n_ops);
                }
            } else if (pn->access.path == VX_ACCESS_SEC_ART_RANGE && idxdef->ncols == 1u) {
                uint32_t rcol = idxdef->col_ids[0];
                const vx_lpred_t *lo_p = NULL, *hi_p = NULL;
                for (uint32_t i = 0u; i < sc->n_pushed_preds; ++i) {
                    const vx_lpred_t *p = &sc->pushed_preds[i];
                    if (p->kind != VX_LPRED_CMP_LIT || p->col_idx != rcol) continue;
                    if (p->op == VX_CMP_GT || p->op == VX_CMP_GE) lo_p = p;
                    if (p->op == VX_CMP_LT || p->op == VX_CMP_LE) hi_p = p;
                }
                if (lo_p || hi_p) {
                    icfg->key_type = ts->col_types[rcol];
                    if (lo_p) {
                        size_t sz = (lo_p->lit.type == VX_TYPE_STR)
                                        ? ((size_t)lo_p->lit.v.str.len * 2u + 4u) : 16u;
                        uint8_t *lb = (uint8_t *)vx_arena_alloc(lc->arena, sz);
                        if (!lb) return VX_ERR_OOM;
                        icfg->has_lo   = true;
                        icfg->lo_inc   = (lo_p->op == VX_CMP_GE);
                        icfg->lo_val   = vx_val_from_lit(&lo_p->lit);
                        icfg->lo_bytes = lb;
                        icfg->lo_len   = (uint32_t)vx_encode_plan_lit_key(&lo_p->lit, lb);
                    }
                    if (hi_p) {
                        size_t sz = (hi_p->lit.type == VX_TYPE_STR)
                                        ? ((size_t)hi_p->lit.v.str.len * 2u + 4u) : 16u;
                        uint8_t *hb = (uint8_t *)vx_arena_alloc(lc->arena, sz);
                        if (!hb) return VX_ERR_OOM;
                        icfg->has_hi   = true;
                        icfg->hi_inc   = (hi_p->op == VX_CMP_LE);
                        icfg->hi_val   = vx_val_from_lit(&hi_p->lit);
                        icfg->hi_bytes = hb;
                        icfg->hi_len   = (uint32_t)vx_encode_plan_lit_key(&hi_p->lit, hb);
                    }
                    out->source.vtbl      = &VX_SOURCE_SEC_IDX;
                    out->source.out_ncols = out_ncols;
                    out->source.out_types = out_types;
                    out->source.plan_cfg  = icfg;
                    return push_filter_preds(lc, sc->pushed_preds, sc->n_pushed_preds,
                                             &out->schema, out->ops, &out->n_ops);
                }
            }
        }
    }

    /* Full / Zone-Map Table Scan */
    uint32_t total_chunks = ts->n_hot;
    for (uint32_t c = 0u; c < ts->n_cold; ++c) total_chunks += ts->cold[c].nchunks;

    vx_scan_cfg_t *scfg = (vx_scan_cfg_t *)vx_arena_calloc(lc->arena, 1u, sizeof(*scfg));
    if (!scfg) return VX_ERR_OOM;
    scfg->catalog_owner = (vx_owner_t *)&lc->cat->hdr;
    scfg->nchunks       = total_chunks;
    scfg->out_ncols     = out_ncols;
    scfg->col_ids       = col_ids;
    scfg->eager_cols    = eager_cols;

    if (total_chunks > 0u) {
        const vx_chunk_t  **chunks  = (const vx_chunk_t **)vx_arena_alloc(
            lc->arena, (size_t)total_chunks * sizeof(vx_chunk_t *));
        const vx_delmap_t **delmaps = (const vx_delmap_t **)vx_arena_alloc(
            lc->arena, (size_t)total_chunks * sizeof(vx_delmap_t *));
        if (!chunks || !delmaps) return VX_ERR_OOM;
        uint32_t ci = 0u;
        for (uint32_t h = 0u; h < ts->n_hot; ++h) {
            chunks[ci]  = ts->hot[h].chunk;
            delmaps[ci] = ts->hot[h].delmap;
            ci++;
        }
        for (uint32_t c = 0u; c < ts->n_cold; ++c) {
            for (uint32_t k = 0u; k < ts->cold[c].nchunks; ++k) {
                chunks[ci]  = ts->cold[c].seg->chunk_views[k];
                delmaps[ci] = ts->cold[c].chunk_delmaps ? ts->cold[c].chunk_delmaps[k] : NULL;
                ci++;
            }
        }
        scfg->chunks  = chunks;
        scfg->delmaps = delmaps;
    }

    uint32_t nzp = 0u;
    for (uint32_t i = 0u; i < sc->n_pushed_preds; ++i) {
        vx_plan_pred_kind_t pk = sc->pushed_preds[i].kind;
        if (pk == VX_LPRED_CMP_LIT || pk == VX_LPRED_IS_NULL || pk == VX_LPRED_IS_NOTNULL) {
            nzp++;
        }
    }
    if (nzp > 0u) {
        vx_zone_pred_t *zp = (vx_zone_pred_t *)vx_arena_calloc(lc->arena, nzp, sizeof(*zp));
        if (!zp) return VX_ERR_OOM;
        uint32_t zi = 0u;
        for (uint32_t i = 0u; i < sc->n_pushed_preds; ++i) {
            const vx_lpred_t *p = &sc->pushed_preds[i];
            if (p->kind != VX_LPRED_CMP_LIT && p->kind != VX_LPRED_IS_NULL &&
                p->kind != VX_LPRED_IS_NOTNULL) {
                continue;
            }
            zp[zi].table_col_idx = p->col_idx;
            zp[zi].type          = ts->col_types[p->col_idx];
            if (p->kind == VX_LPRED_IS_NULL) zp[zi].kind = VX_ZPRED_IS_NULL;
            else if (p->kind == VX_LPRED_IS_NOTNULL) zp[zi].kind = VX_ZPRED_IS_NOT_NULL;
            else {
                zp[zi].kind = VX_ZPRED_CMP;
                zp[zi].cmp  = p->op;
                switch (p->lit.type) {
                case VX_TYPE_I64:  zp[zi].rhs.i64 = p->lit.v.i64; break;
                case VX_TYPE_U64:  zp[zi].rhs.u64 = p->lit.v.u64; break;
                case VX_TYPE_F64:  zp[zi].rhs.f64 = p->lit.v.f64; break;
                case VX_TYPE_BOOL: zp[zi].rhs.u64 = p->lit.v.b ? 1ULL : 0ULL; break;
                case VX_TYPE_STR: {
                    size_t sl = (p->lit.v.str.len > 0) ? (size_t)p->lit.v.str.len : 0u;
                    if (sl > 4u) sl = 4u;
                    if (sl > 0u && p->lit.v.str.bytes) memcpy(zp[zi].rhs.str4, p->lit.v.str.bytes, sl);
                    break;
                }
                }
            }
            zi++;
        }
        scfg->zone_preds   = zp;
        scfg->n_zone_preds = zi;
    }

    out->source.vtbl      = &VX_SOURCE_TABLE_SCAN;
    out->source.out_ncols = out_ncols;
    out->source.out_types = out_types;
    out->source.plan_cfg  = scfg;

    return push_filter_preds(lc, sc->pushed_preds, sc->n_pushed_preds,
                             &out->schema, out->ops, &out->n_ops);
}

static vx_status_t execute_stream_into_sink(lower_ctx_t *lc, lower_stream_t *st,
                                            vx_sink_t sink, void **out_gs) {
    vx_err_t     err;
    memset(&err, 0, sizeof(err));
    _Atomic bool cancelled = false;

    vx_exec_ctx_t rctx = {
        .worker_id      = 0u,
        .nworkers       = 1u,
        .simd           = lc->simd,
        .work_mem_bytes = lc->db->work_mem_bytes,
        .cancelled      = &cancelled,
        .err            = &err
    };

    if (!st->is_grace) {
        vx_pipeline_t pipe = {
            .source      = st->source,
            .ops         = st->n_ops ? st->ops : NULL,
            .n_ops       = st->n_ops,
            .sink        = sink,
            .max_workers = st->serial_only ? 1u : 0u
        };
        vx_status_t rc = vx_pipeline_execute(&pipe, lc->db->pool, &rctx, out_gs);
        if (rc != VX_OK && err.msg[0] != '\0') vx_errf(lc->err_buf, lc->err_sz, "%s", err.msg);
        return rc;
    }

    /* Execute out-of-core Grace Hash Join */
    const vx_pnode_t     *jpn = st->grace_pnode;
    const vx_lplan_t     *jlp = st->grace_lplan;
    const vx_ljoin_cfg_t *jc  = (const vx_ljoin_cfg_t *)jlp->node_cfg;
    lower_stream_t        lstr, rstr;
    vx_status_t           rc  = lower_node_stream(lc, jpn->left, jlp->left, &lstr);
    if (rc != VX_OK) return rc;
    rc = lower_node_stream(lc, jpn->right, jlp->right, &rstr);
    if (rc != VX_OK) return rc;
    if (lstr.is_grace || rstr.is_grace) {
        return VX_ERR_INVALID;
    }

    vx_colmask_t lreq = jlp->left->required_cols;
    vx_colmask_t rreq = jlp->right->required_cols;
    vx_cm_set(&lreq, jc->left_keys[0]);
    vx_cm_set(&rreq, jc->right_keys[0]);

    uint32_t   ln = 0u, rn = 0u;
    vx_type_t *ltypes = (vx_type_t *)vx_arena_alloc(lc->arena, jc->left_ncols * sizeof(vx_type_t));
    uint32_t  *l_bcol = (uint32_t *)vx_arena_alloc(lc->arena, jc->left_ncols * sizeof(uint32_t));
    uint32_t  *l_tcol = (uint32_t *)vx_arena_alloc(lc->arena, jc->left_ncols * sizeof(uint32_t));
    vx_type_t *rtypes = (vx_type_t *)vx_arena_alloc(lc->arena, jc->right_ncols * sizeof(vx_type_t));
    uint32_t  *r_bcol = (uint32_t *)vx_arena_alloc(lc->arena, jc->right_ncols * sizeof(uint32_t));
    uint32_t  *r_tcol = (uint32_t *)vx_arena_alloc(lc->arena, jc->right_ncols * sizeof(uint32_t));
    uint32_t   l_pos_map[64], r_pos_map[64];
    if (!ltypes || !l_bcol || !l_tcol || !rtypes || !r_bcol || !r_tcol) return VX_ERR_OOM;

    for (uint32_t c = 0u; c < jc->left_ncols; ++c) {
        if (vx_cm_test(&lreq, c) && lstr.schema.batch_col[c] != UINT32_MAX) {
            l_pos_map[c] = ln;
            ltypes[ln]   = lstr.schema.types[c];
            l_bcol[ln]   = lstr.schema.batch_col[c];
            l_tcol[ln]   = lstr.schema.table_col[c];
            ln++;
        }
    }
    for (uint32_t c = 0u; c < jc->right_ncols; ++c) {
        if (vx_cm_test(&rreq, c) && rstr.schema.batch_col[c] != UINT32_MAX) {
            r_pos_map[c] = rn;
            rtypes[rn]   = rstr.schema.types[c];
            r_bcol[rn]   = rstr.schema.batch_col[c];
            r_tcol[rn]   = rstr.schema.table_col[c];
            rn++;
        }
    }

    uint32_t *lk_pos = (uint32_t *)vx_arena_alloc(lc->arena, sizeof(uint32_t));
    uint32_t *rk_pos = (uint32_t *)vx_arena_alloc(lc->arena, sizeof(uint32_t));
    if (!lk_pos || !rk_pos) return VX_ERR_OOM;
    *lk_pos = l_pos_map[jc->left_keys[0]];
    *rk_pos = r_pos_map[jc->right_keys[0]];

    uint32_t         tot_out   = jc->left_ncols + jc->right_ncols;
    vx_colmask_t     jreq      = jlp->required_cols;
    uint32_t         nout_keep = vx_cm_count(&jreq);
    if (nout_keep == 0u) { vx_cm_set(&jreq, 0u); nout_keep = 1u; }
    vx_hj_out_col_t *jout      = (vx_hj_out_col_t *)vx_arena_calloc(lc->arena, nout_keep, sizeof(*jout));
    vx_type_t       *jtypes    = (vx_type_t *)vx_arena_alloc(lc->arena, nout_keep * sizeof(vx_type_t));
    if (!jout || !jtypes) return VX_ERR_OOM;

    uint32_t jo = 0u;
    for (uint32_t c = 0u; c < tot_out; ++c) {
        if (!vx_cm_test(&jreq, c)) continue;
        if (c < jc->left_ncols) {
            jout[jo].from_build    = false;
            jout[jo].src_col_idx   = l_pos_map[c];
            jout[jo].table_col_idx = lstr.schema.table_col[c];
            jtypes[jo]             = lstr.schema.types[c];
        } else {
            uint32_t rc_idx        = c - jc->left_ncols;
            jout[jo].from_build    = true;
            jout[jo].src_col_idx   = r_pos_map[rc_idx];
            jout[jo].table_col_idx = rstr.schema.table_col[rc_idx];
            jtypes[jo]             = rstr.schema.types[rc_idx];
        }
        jo++;
    }

    vx_ghj_cfg_t gcfg;
    memset(&gcfg, 0, sizeof(gcfg));
    gcfg.join_type                = jc->join_type;
    gcfg.allow_build_swap         = (jc->join_type == VX_JOIN_INNER);
    gcfg.probe_side.source        = lstr.source;
    gcfg.probe_side.pre_ops       = lstr.n_ops ? lstr.ops : NULL;
    gcfg.probe_side.n_pre_ops     = lstr.n_ops;
    gcfg.probe_side.ncols         = ln;
    gcfg.probe_side.col_types     = ltypes;
    gcfg.probe_side.in_batch_cols = l_bcol;
    gcfg.probe_side.in_table_cols = l_tcol;
    gcfg.probe_side.key_col_pos   = lk_pos;
    gcfg.probe_side.nkeys         = 1u;

    gcfg.build_side.source        = rstr.source;
    gcfg.build_side.pre_ops       = rstr.n_ops ? rstr.ops : NULL;
    gcfg.build_side.n_pre_ops     = rstr.n_ops;
    gcfg.build_side.ncols         = rn;
    gcfg.build_side.col_types     = rtypes;
    gcfg.build_side.in_batch_cols = r_bcol;
    gcfg.build_side.in_table_cols = r_tcol;
    gcfg.build_side.key_col_pos   = rk_pos;
    gcfg.build_side.nkeys         = 1u;

    gcfg.out_cols    = jout;
    gcfg.out_types   = jtypes;
    gcfg.n_out_cols  = nout_keep;
    gcfg.post_ops    = st->n_ops ? st->ops : NULL;
    gcfg.n_post_ops  = st->n_ops;
    gcfg.final_sink  = sink;
    gcfg.spill_dir   = lc->db->spill_dir;

    rc = vx_grace_hash_join_execute(&gcfg, lc->db->pool, &rctx, out_gs);
    if (rc != VX_OK && err.msg[0] != '\0') vx_errf(lc->err_buf, lc->err_sz, "%s", err.msg);
    return rc;
}

static vx_status_t lower_node_stream(lower_ctx_t *lc, const vx_pnode_t *pn,
                                     const vx_lplan_t *lp, lower_stream_t *out) {
    if (!pn || !lp) return VX_ERR_INVALID;

    switch (lp->kind) {
    case VX_LOP_SCAN:
        return lower_scan_leaf(lc, pn, lp, out);

    case VX_LOP_FILTER: {
        vx_status_t st = lower_node_stream(lc, pn->left, lp->left, out);
        if (st != VX_OK) return st;
        const vx_lfilter_cfg_t *fc = (const vx_lfilter_cfg_t *)lp->node_cfg;
        for (uint32_t i = 0u; i < fc->n_preds; ++i) {
            if (fc->preds[i].kind == VX_LPRED_CONST_BOOL && !fc->preds[i].const_val) {
                uint32_t         bncols = 0u;
                const vx_type_t *btypes = NULL;
                st = extract_dense_batch_schema(lc, &out->schema, &bncols, &btypes);
                if (st != VX_OK) return st;
                out->is_grace         = false;
                out->source.vtbl      = &VX_SOURCE_EMPTY;
                out->source.out_ncols = bncols;
                out->source.out_types = btypes;
                out->n_ops            = 0u;
                out->serial_only      = true;
                return VX_OK;
            }
        }
        return push_filter_preds(lc, fc->preds, fc->n_preds, &out->schema, out->ops, &out->n_ops);
    }

    case VX_LOP_PROJECT: {
        vx_status_t st = lower_node_stream(lc, pn->left, lp->left, out);
        if (st != VX_OK) return st;
        const vx_lproject_cfg_t *pc = (const vx_lproject_cfg_t *)lp->node_cfg;
        expr_project_cfg_t *epc = (expr_project_cfg_t *)vx_arena_calloc(lc->arena, 1u, sizeof(*epc));
        if (!epc) return VX_ERR_OOM;

        epc->n_out_cols = pc->n_out_cols;
        epc->exprs      = (vx_ast_expr_t **)pc->exprs_ast;
        epc->out_types  = pc->out_types;
        fill_slot_map_from_schema(&out->schema, &epc->map);

        if (out->n_ops >= 64u) return VX_ERR_INVALID;
        out->ops[out->n_ops].vtbl      = &VX_OP_EXPR_PROJECT;
        out->ops[out->n_ops].out_ncols = pc->n_out_cols;
        out->ops[out->n_ops].out_types = pc->out_types;
        out->ops[out->n_ops].plan_cfg  = epc;
        out->n_ops++;

        lower_schema_t nsch;
        memset(&nsch, 0, sizeof(nsch));
        nsch.ncols = pc->n_out_cols;
        for (uint32_t o = 0u; o < pc->n_out_cols; ++o) {
            nsch.names[o]         = pc->out_names[o];
            nsch.types[o]         = pc->out_types[o];
            nsch.batch_col[o]     = o;
            nsch.table_col[o]     = o;
            nsch.orig_table_id[o] = UINT32_MAX;
            nsch.orig_col_idx[o]  = o;
        }
        out->schema = nsch;
        return VX_OK;
    }

    case VX_LOP_SLICE: {
        vx_status_t st = lower_node_stream(lc, pn->left, lp->left, out);
        if (st != VX_OK) return st;
        const vx_lslice_cfg_t *sl     = (const vx_lslice_cfg_t *)lp->node_cfg;
        vx_lslice_cfg_t       *cp     = (vx_lslice_cfg_t *)vx_arena_alloc(lc->arena, sizeof(*cp));
        if (!cp) return VX_ERR_OOM;
        *cp = *sl;
        uint32_t         bncols = 0u;
        const vx_type_t *btypes = NULL;
        st = extract_dense_batch_schema(lc, &out->schema, &bncols, &btypes);
        if (st != VX_OK) return st;
        if (out->n_ops >= 64u) return VX_ERR_INVALID;
        out->ops[out->n_ops].vtbl      = &VX_OP_SLICE;
        out->ops[out->n_ops].out_ncols = bncols;
        out->ops[out->n_ops].out_types = btypes;
        out->ops[out->n_ops].plan_cfg  = cp;
        out->n_ops++;
        out->serial_only = true;
        return VX_OK;
    }

    case VX_LOP_SORT:
    case VX_LOP_TOPK: {
        lower_stream_t child;
        vx_status_t    st = lower_node_stream(lc, pn->left, lp->left, &child);
        if (st != VX_OK) return st;

        const vx_lsort_cfg_t *so  = (lp->kind == VX_LOP_SORT)
                                        ? (const vx_lsort_cfg_t *)lp->node_cfg
                                        : &((const vx_ltopk_cfg_t *)lp->node_cfg)->sort;
        vx_sort_cfg_t        *cfg = (vx_sort_cfg_t *)vx_arena_calloc(lc->arena, 1u, sizeof(*cfg));
        uint32_t              nc  = child.schema.ncols;
        vx_type_t            *ts  = (vx_type_t *)vx_arena_alloc(lc->arena, nc * sizeof(vx_type_t));
        uint32_t             *bc  = (uint32_t *)vx_arena_alloc(lc->arena, nc * sizeof(uint32_t));
        uint32_t             *tc  = (uint32_t *)vx_arena_alloc(lc->arena, nc * sizeof(uint32_t));
        vx_sort_key_t        *ks  = (vx_sort_key_t *)vx_arena_calloc(lc->arena, so->n_keys, sizeof(*ks));
        if (!cfg || !ts || !bc || !tc || !ks) return VX_ERR_OOM;

        /* Compact live input columns for sorter output schema (0..active_n-1) */
        uint32_t active_n = 0u;
        uint32_t out_map[64];
        for (uint32_t c = 0u; c < nc; ++c) {
            out_map[c] = UINT32_MAX;
            if (child.schema.batch_col[c] != UINT32_MAX) {
                out_map[c]   = active_n;
                ts[active_n] = child.schema.types[c];
                bc[active_n] = child.schema.batch_col[c];
                tc[active_n] = child.schema.table_col[c];
                active_n++;
            }
        }
        if (active_n == 0u) return VX_ERR_INVALID;

        for (uint32_t k = 0u; k < so->n_keys; ++k) {
            uint32_t lc_col = so->key_cols[k];
            if (lc_col >= nc || out_map[lc_col] == UINT32_MAX) return VX_ERR_INVALID;
            ks[k].out_col_idx = out_map[lc_col];
            ks[k].type        = child.schema.types[lc_col];
            ks[k].desc        = so->desc[k];
            ks[k].nulls_first = false;
        }
        cfg->ncols         = active_n;
        cfg->col_types     = ts;
        cfg->batch_col_ids = bc;
        cfg->table_col_ids = tc;
        cfg->keys          = ks;
        cfg->nkeys         = so->n_keys;
        cfg->spill_dir     = lc->db->spill_dir;
        if (lp->kind == VX_LOP_TOPK) {
            const vx_ltopk_cfg_t *tk = (const vx_ltopk_cfg_t *)lp->node_cfg;
            cfg->offset = tk->slice.offset;
            cfg->limit  = tk->slice.limit;
        }

        void *sort_gs = NULL;
        vx_sink_t sink = {
            .vtbl     = (lp->kind == VX_LOP_TOPK) ? &VX_SINK_TOPK : &VX_SINK_EXT_SORT,
            .plan_cfg = cfg
        };
        st = execute_stream_into_sink(lc, &child, sink, &sort_gs);
        if (st != VX_OK) return st;
        if (!cleanup_push(lc->cleanups,
                          (lp->kind == VX_LOP_TOPK) ? cleanup_topk_gs_cb : cleanup_sort_gs_cb,
                          sort_gs)) {
            return VX_ERR_OOM;
        }

        memset(out, 0, sizeof(*out));
        out->source.vtbl      = (lp->kind == VX_LOP_TOPK) ? &VX_SOURCE_TOPK_SCAN : &VX_SOURCE_EXT_SORT_SCAN;
        out->source.out_ncols = active_n;
        out->source.out_types = ts;
        out->source.plan_cfg  = sort_gs;
        out->serial_only      = true;
        out->schema.ncols     = nc;
        for (uint32_t c = 0u; c < nc; ++c) {
            out->schema.names[c]         = child.schema.names[c];
            out->schema.types[c]         = child.schema.types[c];
            out->schema.batch_col[c]     = out_map[c];
            out->schema.table_col[c]     = out_map[c];
            out->schema.orig_table_id[c] = child.schema.orig_table_id[c];
            out->schema.orig_col_idx[c]  = child.schema.orig_col_idx[c];
        }
        return VX_OK;
    }

    case VX_LOP_AGG: {
        lower_stream_t child;
        vx_status_t    st = lower_node_stream(lc, pn->left, lp->left, &child);
        if (st != VX_OK) return st;

        const vx_lagg_cfg_t *ac   = (const vx_lagg_cfg_t *)lp->node_cfg;
        vx_hagg_cfg_t       *cfg  = (vx_hagg_cfg_t *)vx_arena_calloc(lc->arena, 1u, sizeof(*cfg));
        uint32_t            *kbc  = ac->n_keys ? (uint32_t *)vx_arena_alloc(lc->arena, ac->n_keys * sizeof(uint32_t)) : NULL;
        uint32_t            *ktc  = ac->n_keys ? (uint32_t *)vx_arena_alloc(lc->arena, ac->n_keys * sizeof(uint32_t)) : NULL;
        vx_type_t           *ktp  = ac->n_keys ? (vx_type_t *)vx_arena_alloc(lc->arena, ac->n_keys * sizeof(vx_type_t)) : NULL;
        vx_agg_spec_t       *ags  = ac->n_aggs ? (vx_agg_spec_t *)vx_arena_alloc(lc->arena, ac->n_aggs * sizeof(vx_agg_spec_t)) : NULL;
        uint32_t             nout = ac->n_keys + ac->n_aggs;
        vx_type_t           *ots  = (vx_type_t *)vx_arena_alloc(lc->arena, (nout ? nout : 1u) * sizeof(vx_type_t));
        if (!cfg || (ac->n_keys && (!kbc || !ktc || !ktp)) || (ac->n_aggs && !ags) || !ots) {
            return VX_ERR_OOM;
        }

        lower_schema_t nsch;
        memset(&nsch, 0, sizeof(nsch));
        nsch.ncols = nout;
        for (uint32_t k = 0u; k < ac->n_keys; ++k) {
            uint32_t kc = ac->key_cols[k];
            if (kc >= child.schema.ncols || child.schema.batch_col[kc] == UINT32_MAX) return VX_ERR_INVALID;
            kbc[k]                = child.schema.batch_col[kc];
            ktc[k]                = child.schema.table_col[kc];
            ktp[k]                = child.schema.types[kc];
            ots[k]                = ktp[k];
            nsch.names[k]         = child.schema.names[kc];
            nsch.types[k]         = ots[k];
            nsch.batch_col[k]     = k;
            nsch.table_col[k]     = k;
            nsch.orig_table_id[k] = child.schema.orig_table_id[kc];
            nsch.orig_col_idx[k]  = child.schema.orig_col_idx[kc];
        }
        for (uint32_t a = 0u; a < ac->n_aggs; ++a) {
            ags[a] = ac->aggs[a];
            if (ags[a].kind != VX_AGG_COUNT_STAR) {
                uint32_t ic = ags[a].batch_col_idx;
                if (ic >= child.schema.ncols || child.schema.batch_col[ic] == UINT32_MAX) {
                    return VX_ERR_INVALID;
                }
                ags[a].batch_col_idx = child.schema.batch_col[ic];
                ags[a].table_col_idx = child.schema.table_col[ic];
            }
            uint32_t oid              = ac->n_keys + a;
            ots[oid]                  = ags[a].out_type;
            nsch.names[oid]           = (ags[a].kind == VX_AGG_COUNT_STAR || ags[a].kind == VX_AGG_COUNT) ? "count" : "agg";
            nsch.types[oid]           = ags[a].out_type;
            nsch.batch_col[oid]       = oid;
            nsch.table_col[oid]       = oid;
            nsch.orig_table_id[oid]   = UINT32_MAX;
            nsch.orig_col_idx[oid]    = oid;
        }
        cfg->key_batch_cols = kbc;
        cfg->key_table_cols = ktc;
        cfg->key_types      = ktp;
        cfg->n_keys         = ac->n_keys;
        cfg->aggs           = ags;
        cfg->n_aggs         = ac->n_aggs;
        cfg->spill_dir      = lc->db->spill_dir;

        void *hagg_gs = NULL;
        vx_sink_t sink = { .vtbl = &VX_SINK_HASH_AGG, .plan_cfg = cfg };
        st = execute_stream_into_sink(lc, &child, sink, &hagg_gs);
        if (st != VX_OK) return st;

        vx_hagg_table_t *ht = vx_hagg_sink_take(hagg_gs);
        VX_SINK_HASH_AGG.destroy_global(hagg_gs);
        if (!ht) return VX_ERR_OOM;
        if (!cleanup_push(lc->cleanups, cleanup_owner_cb, &ht->hdr)) return VX_ERR_OOM;

        vx_hagg_scan_cfg_t *scfg = (vx_hagg_scan_cfg_t *)vx_arena_calloc(lc->arena, 1u, sizeof(*scfg));
        if (!scfg) return VX_ERR_OOM;
        scfg->table = ht;

        memset(out, 0, sizeof(*out));
        out->source.vtbl      = &VX_SOURCE_HASH_AGG_SCAN;
        out->source.out_ncols = nout;
        out->source.out_types = ots;
        out->source.plan_cfg  = scfg;
        out->schema           = nsch;
        return VX_OK;
    }

    case VX_LOP_JOIN: {
        const vx_ljoin_cfg_t *jc = (const vx_ljoin_cfg_t *)lp->node_cfg;
        if (jc->use_grace_spill) {
            lower_stream_t ls_left, ls_right;
            vx_status_t st = lower_node_stream(lc, pn->left, lp->left, &ls_left);
            if (st != VX_OK) return st;
            st = lower_node_stream(lc, pn->right, lp->right, &ls_right);
            if (st != VX_OK) return st;

            memset(out, 0, sizeof(*out));
            out->is_grace    = true;
            out->grace_pnode = pn;
            out->grace_lplan = lp;

            uint32_t tot_out   = jc->left_ncols + jc->right_ncols;
            vx_colmask_t jreq  = lp->required_cols;
            if (vx_cm_count(&jreq) == 0u) vx_cm_set(&jreq, 0u);
            out->schema.ncols  = tot_out;
            uint32_t jo        = 0u;
            for (uint32_t c = 0u; c < tot_out; ++c) {
                const lower_schema_t *src_s = (c < jc->left_ncols) ? &ls_left.schema : &ls_right.schema;
                uint32_t sc_idx = (c < jc->left_ncols) ? c : (c - jc->left_ncols);
                out->schema.names[c]         = src_s->names[sc_idx];
                out->schema.types[c]         = src_s->types[sc_idx];
                out->schema.orig_table_id[c] = src_s->orig_table_id[sc_idx];
                out->schema.orig_col_idx[c]  = src_s->orig_col_idx[sc_idx];
                if (vx_cm_test(&jreq, c)) {
                    out->schema.batch_col[c] = jo;
                    out->schema.table_col[c] = jo;
                    jo++;
                } else {
                    out->schema.batch_col[c] = UINT32_MAX;
                    out->schema.table_col[c] = UINT32_MAX;
                }
            }
            return VX_OK;
        }

        /* In-memory Hash Join: build smaller/right, stream probe/left */
        bool swap = jc->swapped_build && jc->join_type == VX_JOIN_INNER;
        const vx_pnode_t *build_pn = swap ? pn->left : pn->right;
        const vx_lplan_t *build_lp = swap ? lp->left : lp->right;
        const vx_pnode_t *probe_pn = swap ? pn->right : pn->left;
        const vx_lplan_t *probe_lp = swap ? lp->right : lp->left;

        lower_stream_t build_st;
        vx_status_t rc = lower_node_stream(lc, build_pn, build_lp, &build_st);
        if (rc != VX_OK) return rc;

        vx_colmask_t build_req = build_lp->required_cols;
        uint32_t     bkey_lcol = swap ? jc->left_keys[0] : jc->right_keys[0];
        vx_cm_set(&build_req, bkey_lcol);

        uint32_t nb_pay = 0u;
        uint32_t b_lcol_to_pay[64];
        for (uint32_t c = 0u; c < build_st.schema.ncols; ++c) {
            b_lcol_to_pay[c] = UINT32_MAX;
            if (vx_cm_test(&build_req, c) && build_st.schema.batch_col[c] != UINT32_MAX) {
                b_lcol_to_pay[c] = nb_pay++;
            }
        }
        uint32_t  *pay_bcols = (uint32_t *)vx_arena_alloc(lc->arena, (nb_pay ? nb_pay : 1u) * sizeof(uint32_t));
        uint32_t  *pay_tcols = (uint32_t *)vx_arena_alloc(lc->arena, (nb_pay ? nb_pay : 1u) * sizeof(uint32_t));
        vx_type_t *pay_types = (vx_type_t *)vx_arena_alloc(lc->arena, (nb_pay ? nb_pay : 1u) * sizeof(vx_type_t));
        vx_join_key_t *bkey  = (vx_join_key_t *)vx_arena_calloc(lc->arena, 1u, sizeof(*bkey));
        vx_hj_build_cfg_t *bcfg = (vx_hj_build_cfg_t *)vx_arena_calloc(lc->arena, 1u, sizeof(*bcfg));
        if (!pay_bcols || !pay_tcols || !pay_types || !bkey || !bcfg) return VX_ERR_OOM;

        uint32_t pi = 0u;
        for (uint32_t c = 0u; c < build_st.schema.ncols; ++c) {
            if (b_lcol_to_pay[c] != UINT32_MAX) {
                pay_bcols[pi] = build_st.schema.batch_col[c];
                pay_tcols[pi] = build_st.schema.table_col[c];
                pay_types[pi] = build_st.schema.types[c];
                pi++;
            }
        }
        bkey->type          = build_st.schema.types[bkey_lcol];
        bkey->batch_col_idx = build_st.schema.batch_col[bkey_lcol];
        bkey->table_col_idx = build_st.schema.table_col[bkey_lcol];

        bcfg->keys               = bkey;
        bcfg->nkeys              = 1u;
        bcfg->payload_batch_cols = pay_bcols;
        bcfg->payload_table_cols = pay_tcols;
        bcfg->payload_types      = pay_types;
        bcfg->n_payload_cols     = nb_pay;

        void *b_gs = NULL;
        vx_sink_t bsink = { .vtbl = &VX_SINK_HASH_JOIN_BUILD, .plan_cfg = bcfg };
        rc = execute_stream_into_sink(lc, &build_st, bsink, &b_gs);
        if (rc != VX_OK) return rc;

        vx_hj_table_t *ht = vx_hj_build_take(b_gs);
        if (!ht) return VX_ERR_OOM;
        if (!cleanup_push(lc->cleanups, cleanup_owner_cb, &ht->hdr)) return VX_ERR_OOM;

        rc = lower_node_stream(lc, probe_pn, probe_lp, out);
        if (rc != VX_OK) return rc;

        uint32_t pkey_lcol = swap ? jc->right_keys[0] : jc->left_keys[0];
        if (out->schema.batch_col[pkey_lcol] == UINT32_MAX) return VX_ERR_INVALID;

        uint32_t         tot_out   = jc->left_ncols + jc->right_ncols;
        vx_colmask_t     jreq      = lp->required_cols;
        uint32_t         nout_keep = vx_cm_count(&jreq);
        if (nout_keep == 0u) { vx_cm_set(&jreq, 0u); nout_keep = 1u; }

        vx_join_key_t     *pkey       = (vx_join_key_t *)vx_arena_calloc(lc->arena, 1u, sizeof(*pkey));
        vx_hj_out_col_t   *jout       = (vx_hj_out_col_t *)vx_arena_calloc(lc->arena, nout_keep, sizeof(*jout));
        vx_hj_probe_cfg_t *pcfg       = (vx_hj_probe_cfg_t *)vx_arena_calloc(lc->arena, 1u, sizeof(*pcfg));
        vx_type_t         *jout_types = (vx_type_t *)vx_arena_alloc(lc->arena, nout_keep * sizeof(vx_type_t));
        if (!pkey || !jout || !pcfg || !jout_types) return VX_ERR_OOM;

        pkey->type          = out->schema.types[pkey_lcol];
        pkey->batch_col_idx = out->schema.batch_col[pkey_lcol];
        pkey->table_col_idx = out->schema.table_col[pkey_lcol];

        lower_schema_t jsch;
        memset(&jsch, 0, sizeof(jsch));
        jsch.ncols = tot_out;
        uint32_t jo = 0u;
        for (uint32_t c = 0u; c < tot_out; ++c) {
            bool is_left = (c < jc->left_ncols);
            uint32_t sc  = is_left ? c : (c - jc->left_ncols);
            bool from_b  = swap ? is_left : !is_left;
            const lower_schema_t *side = from_b ? &build_st.schema : &out->schema;

            jsch.names[c]         = side->names[sc];
            jsch.types[c]         = side->types[sc];
            jsch.orig_table_id[c] = side->orig_table_id[sc];
            jsch.orig_col_idx[c]  = side->orig_col_idx[sc];

            if (vx_cm_test(&jreq, c)) {
                jout[jo].from_build = from_b;
                if (from_b) {
                    jout[jo].src_col_idx   = b_lcol_to_pay[sc];
                    jout[jo].table_col_idx = b_lcol_to_pay[sc];
                } else {
                    jout[jo].src_col_idx   = side->batch_col[sc];
                    jout[jo].table_col_idx = side->table_col[sc];
                }
                jout_types[jo]    = jsch.types[c];
                jsch.batch_col[c] = jo;
                jsch.table_col[c] = jo;
                jo++;
            } else {
                jsch.batch_col[c] = UINT32_MAX;
                jsch.table_col[c] = UINT32_MAX;
            }
        }

        pcfg->join_type  = jc->join_type;
        pcfg->ht         = ht;
        pcfg->probe_keys = pkey;
        pcfg->nkeys      = 1u;
        pcfg->out_cols   = jout;
        pcfg->n_out_cols = nout_keep;

        if (out->n_ops >= 64u) return VX_ERR_INVALID;
        out->ops[out->n_ops].vtbl      = &VX_OP_HASH_JOIN_PROBE;
        out->ops[out->n_ops].out_ncols = nout_keep;
        out->ops[out->n_ops].out_types = jout_types;
        out->ops[out->n_ops].plan_cfg  = pcfg;
        out->n_ops++;
        out->schema = jsch;
        return VX_OK;
    }
    }
    return VX_ERR_INVALID;
}

static vx_status_t execute_query_plan(vx_db_t *db, const vx_catalog_t *cat,
                                      const vx_parsed_stmt_t *p, vx_result_t **out_res,
                                      char *err_buf, size_t err_sz) {
    *out_res = NULL;
    uint32_t nt = cat ? cat->n_tables : 0u;

    vx_plan_table_meta_t *tmetas = NULL;
    if (nt > 0u) {
        tmetas = (vx_plan_table_meta_t *)calloc(nt, sizeof(*tmetas));
        if (!tmetas) return VX_ERR_OOM;
        for (uint32_t i = 0u; i < nt; ++i) {
            tmetas[i].state     = cat->tables[i];
            tmetas[i].indexes   = cat->tables[i]->indexes;
            tmetas[i].n_indexes = cat->tables[i]->n_indexes;
        }
    }

    vx_plan_opts_t popts = {
        .work_mem_bytes = db->work_mem_bytes,
        .explain_only   = p->explain
    };
    vx_plan_result_t plan;
    memset(&plan, 0, sizeof(plan));
    vx_status_t st = vx_plan_optimize(p->lplan, tmetas, nt, &popts, &plan);
    free(tmetas);
    if (st != VX_OK) {
        vx_errf(err_buf, err_sz, "query planner failed (status=%d)", (int)st);
        return st;
    }

    if (p->explain) {
        char ebuf[4096];
        st = vx_plan_format_explain(plan.root, ebuf, sizeof(ebuf));
        vx_plan_destroy(&plan);
        if (st != VX_OK) return st;
        *out_res = vx_result_create_single_str("plan", ebuf);
        return *out_res ? VX_OK : VX_ERR_OOM;
    }

    vx_arena_t *qarena = vx_arena_create(8192u, 0u, 0u);
    if (!qarena) {
        vx_plan_destroy(&plan);
        return VX_ERR_OOM;
    }

    exec_cleanup_list_t cleanups;
    memset(&cleanups, 0, sizeof(cleanups));

    lower_ctx_t lc = {
        .db       = db,
        .cat      = cat,
        .arena    = qarena,
        .cleanups = &cleanups,
        .simd     = vx_simd_detect(),
        .err_buf  = err_buf,
        .err_sz   = err_sz
    };

    lower_stream_t root_st;
    st = lower_node_stream(&lc, plan.root, plan.opt_logical, &root_st);
    if (st == VX_OK) {
        /* If root schema has sparse or trailing dead columns after Sort/Join/Scan, keep p->out_ncols */
        uint32_t        res_ncols = p->out_ncols;
        uint32_t       *res_tcols = res_ncols
            ? (uint32_t *)vx_arena_calloc(qarena, res_ncols, sizeof(uint32_t))
            : NULL;
        if (res_ncols && !res_tcols) st = VX_ERR_OOM;
        for (uint32_t i = 0u; st == VX_OK && i < root_st.schema.ncols; ++i) {
            uint32_t bc = root_st.schema.batch_col[i];
            if (bc < res_ncols) res_tcols[bc] = root_st.schema.table_col[i];
        }
        vx_result_cfg_t rcfg      = {
            .ncols         = res_ncols,
            .col_names     = p->out_col_names,
            .col_types     = p->out_col_types,
            .table_col_ids = res_tcols
        };
        /* Ensure batch column order matches [0..res_ncols-1] if root wasn't dense projected */
        bool need_pack = false;
        for (uint32_t c = 0u; c < res_ncols; ++c) {
            if (root_st.schema.batch_col[c] != c) { need_pack = true; break; }
        }
        if (need_pack && res_ncols > 0u) {
            expr_project_cfg_t *epc = (expr_project_cfg_t *)vx_arena_calloc(qarena, 1u, sizeof(*epc));
            vx_ast_expr_t     **exs = (vx_ast_expr_t **)vx_arena_calloc(qarena, res_ncols, sizeof(*exs));
            vx_type_t          *ots = (vx_type_t *)vx_arena_alloc(qarena, res_ncols * sizeof(vx_type_t));
            if (!epc || !exs || !ots) st = VX_ERR_OOM;
            else {
                for (uint32_t c = 0u; c < res_ncols; ++c) {
                    vx_ast_expr_t *id = (vx_ast_expr_t *)vx_arena_calloc(qarena, 1u, sizeof(*id));
                    if (!id) { st = VX_ERR_OOM; break; }
                    id->kind          = VX_AEXPR_IDENT;
                    id->is_bound      = true;
                    id->bound_col_idx = c;
                    id->orig_table_id = root_st.schema.orig_table_id[c];
                    id->orig_col_idx  = root_st.schema.orig_col_idx[c];
                    id->val_type      = p->out_col_types[c];
                    exs[c]            = id;
                    ots[c]            = p->out_col_types[c];
                }
                if (st == VX_OK) {
                    epc->n_out_cols = res_ncols;
                    epc->exprs      = exs;
                    epc->out_types  = ots;
                    fill_slot_map_from_schema(&root_st.schema, &epc->map);
                    if (root_st.n_ops >= 64u) st = VX_ERR_INVALID;
                    else {
                        root_st.ops[root_st.n_ops].vtbl      = &VX_OP_EXPR_PROJECT;
                        root_st.ops[root_st.n_ops].out_ncols = res_ncols;
                        root_st.ops[root_st.n_ops].out_types = ots;
                        root_st.ops[root_st.n_ops].plan_cfg  = epc;
                        root_st.n_ops++;
                    }
                }
            }
        }

        if (st == VX_OK) {
            void     *res_gs = NULL;
            vx_sink_t rsink  = { .vtbl = &VX_SINK_RESULT, .plan_cfg = &rcfg };
            st = execute_stream_into_sink(&lc, &root_st, rsink, &res_gs);
            if (st == VX_OK) {
                *out_res = vx_result_sink_take(res_gs);
                if (!*out_res) st = VX_ERR_OOM;
            }
        }
    }

    cleanup_run_all(&cleanups);
    vx_owner_release(&qarena->hdr);
    vx_plan_destroy(&plan);
    return st;
}

/* ============================================================================
 * 5. WAL Binary Codecs & COW Mutations (Hot + Cold + Indexes + DDL)
 * ============================================================================ */
typedef struct buf_writer {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} buf_writer_t;

static bool bw_ensure(buf_writer_t *bw, size_t add) {
    if (add > SIZE_MAX - bw->len) return false;
    size_t need = bw->len + add;
    if (need <= bw->cap) return true;
    size_t ncap = bw->cap ? bw->cap * 2u : 256u;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2u) { ncap = need; break; }
        ncap *= 2u;
    }
    uint8_t *nd = (uint8_t *)realloc(bw->data, ncap);
    if (!nd) return false;
    bw->data = nd;
    bw->cap  = ncap;
    return true;
}

static bool bw_write(buf_writer_t *bw, const void *src, size_t n) {
    if (!bw_ensure(bw, n)) return false;
    if (n > 0u) memcpy(bw->data + bw->len, src, n);
    bw->len += n;
    return true;
}

static bool bw_u8(buf_writer_t *bw, uint8_t v)   { return bw_write(bw, &v, 1u); }
static bool bw_u32(buf_writer_t *bw, uint32_t v) { return bw_write(bw, &v, 4u); }
static bool bw_u64(buf_writer_t *bw, uint64_t v) { return bw_write(bw, &v, 8u); }

static bool bw_str32(buf_writer_t *bw, const char *s, size_t len) {
    if (len > UINT32_MAX) return false;
    return bw_u32(bw, (uint32_t)len) && bw_write(bw, s, len);
}

static bool bw_val(buf_writer_t *bw, const vx_val_t *v) {
    if (!bw_u8(bw, v->is_null ? 1u : 0u) || !bw_u8(bw, (uint8_t)v->type)) return false;
    if (v->is_null) return true;
    switch (v->type) {
    case VX_TYPE_I64:  return bw_u64(bw, (uint64_t)v->v.i64);
    case VX_TYPE_U64:  return bw_u64(bw, v->v.u64);
    case VX_TYPE_F64: {
        uint64_t bits = 0ULL;
        memcpy(&bits, &v->v.f64, 8u);
        return bw_u64(bw, bits);
    }
    case VX_TYPE_BOOL: return bw_u8(bw, v->v.b ? 1u : 0u);
    case VX_TYPE_STR:  return bw_str32(bw, v->v.str.ptr, v->v.str.len > 0 ? (size_t)v->v.str.len : 0u);
    }
    return false;
}

typedef struct buf_reader {
    const uint8_t *p;
    size_t         len;
    size_t         off;
} buf_reader_t;

static bool br_read(buf_reader_t *br, void *dst, size_t n) {
    if (n > br->len - br->off) return false;
    if (n > 0u) memcpy(dst, br->p + br->off, n);
    br->off += n;
    return true;
}
static bool br_u8(buf_reader_t *br, uint8_t *v)   { return br_read(br, v, 1u); }
static bool br_u32(buf_reader_t *br, uint32_t *v) { return br_read(br, v, 4u); }
static bool br_u64(buf_reader_t *br, uint64_t *v) { return br_read(br, v, 8u); }

static bool br_str_slice(buf_reader_t *br, const char **out_s, uint32_t *out_len) {
    uint32_t sl = 0u;
    if (!br_u32(br, &sl) || sl > br->len - br->off) return false;
    *out_s   = (const char *)(br->p + br->off);
    *out_len = sl;
    br->off += sl;
    return true;
}

static bool br_val(buf_reader_t *br, vx_val_t *v) {
    uint8_t is_null = 0u, tp = 0u;
    if (!br_u8(br, &is_null) || !br_u8(br, &tp)) return false;
    memset(v, 0, sizeof(*v));
    v->type    = (vx_type_t)tp;
    v->is_null = (is_null != 0u);
    if (v->is_null) return true;
    switch (v->type) {
    case VX_TYPE_I64: { uint64_t u = 0; if (!br_u64(br, &u)) return false; v->v.i64 = (int64_t)u; return true; }
    case VX_TYPE_U64: return br_u64(br, &v->v.u64);
    case VX_TYPE_F64: { uint64_t u = 0; if (!br_u64(br, &u)) return false; memcpy(&v->v.f64, &u, 8u); return true; }
    case VX_TYPE_BOOL: { uint8_t b = 0; if (!br_u8(br, &b)) return false; v->v.b = (b != 0u); return true; }
    case VX_TYPE_STR: {
        const char *sp = NULL; uint32_t sl = 0u;
        if (!br_str_slice(br, &sp, &sl) || sl > (uint32_t)INT32_MAX) return false;
        v->v.str.ptr = sp;
        v->v.str.len = (int32_t)sl;
        return true;
    }
    }
    return false;
}

static vx_status_t encode_put_wal(const char *table_name, const char *const *col_names,
                                  const vx_val_t *vals, uint32_t ncols, bool upsert,
                                  uint8_t **out_buf, uint32_t *out_len) {
    buf_writer_t bw = { 0 };
    bool ok = bw_write(&bw, "VXPR", 4u) &&
              bw_u8(&bw, upsert ? 1u : 0u) &&
              bw_str32(&bw, table_name, strlen(table_name)) &&
              bw_u32(&bw, ncols);
    for (uint32_t c = 0u; ok && c < ncols; ++c) {
        ok = bw_str32(&bw, col_names[c], strlen(col_names[c])) && bw_val(&bw, &vals[c]);
    }
    if (!ok || bw.len > UINT32_MAX) {
        free(bw.data);
        return VX_ERR_OOM;
    }
    *out_buf = bw.data;
    *out_len = (uint32_t)bw.len;
    return VX_OK;
}

static vx_status_t encode_query_wal(const char *query, const vx_param_t *params,
                                    uint32_t nparams, uint8_t **out_buf, uint32_t *out_len) {
    buf_writer_t bw = { 0 };
    bool ok = bw_write(&bw, "VXQ2", 4u) && bw_u32(&bw, nparams);
    for (uint32_t i = 0u; ok && i < nparams; ++i) {
        const char *pn = params[i].name ? params[i].name : "";
        ok = bw_str32(&bw, pn, strlen(pn)) && bw_val(&bw, &params[i].val);
    }
    ok = ok && bw_str32(&bw, query, strlen(query));
    if (!ok || bw.len > UINT32_MAX) {
        free(bw.data);
        return VX_ERR_OOM;
    }
    *out_buf = bw.data;
    *out_len = (uint32_t)bw.len;
    return VX_OK;
}

/* --- Index Unique Check & Row Tombstone COW Helpers --- */
typedef struct uni_cold_ctx {
    bool      found;
    uint32_t  skip_chunk_idx;
    uint32_t  skip_row_idx;
    bool      skip_cold;
    uint32_t  seg_idx;
} uni_cold_ctx_t;

static vx_status_t on_uni_hit(void *vctx, uint32_t seg_row_idx, bool *out_stop) {
    uni_cold_ctx_t *uc = (uni_cold_ctx_t *)vctx;
    uint32_t ck   = seg_row_idx / VX_BATCH_CAP;
    uint32_t lrow = seg_row_idx % VX_BATCH_CAP;
    if (uc->skip_cold && uc->skip_chunk_idx == ck && uc->skip_row_idx == lrow) {
        return VX_OK;
    }
    uc->found = true;
    *out_stop = true;
    return VX_OK;
}

static uint64_t hash_key_bytes_fnv(const uint8_t *p, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0u; i < n; ++i) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return h ? h : 1ULL;
}

static vx_status_t encode_idx_key_row_vals(const vx_man_index_def_t *id, const vx_val_t *row,
                                           uint8_t *key_buf, size_t buf_cap,
                                           size_t *out_len, bool *out_null) {
    *out_null = false;
    size_t klen = 0u;
    for (uint32_t kc = 0u; kc < id->ncols; ++kc) {
        uint32_t cid = id->col_ids[kc];
        if (row[cid].is_null) { *out_null = true; *out_len = 0u; return VX_OK; }
        size_t need = (row[cid].type == VX_TYPE_STR)
                          ? ((size_t)row[cid].v.str.len * 2u + 4u) : 16u;
        if (klen + need > buf_cap) return VX_ERR_INVALID;
        klen += vx_encode_lit_key(row[cid].type, &row[cid], key_buf + klen);
    }
    *out_len = klen;
    return VX_OK;
}

static vx_status_t check_unique_cold_segs(const vx_table_state_t *ts, uint32_t ii,
                                          const vx_man_index_def_t *id,
                                          const vx_val_t *row,
                                          const uint8_t *key_buf, size_t klen,
                                          bool has_skip, bool skip_cold,
                                          uint32_t skip_tier, uint32_t skip_row) {
    for (uint32_t c = 0u; c < ts->n_cold; ++c) {
        const vx_cold_seg_entry_t *ce = &ts->cold[c];
        if (ce->n_sec_idxs > ii && ce->sec_idxs && ce->sec_idxs[ii]) {
            uni_cold_ctx_t uc = {
                .found          = false,
                .skip_cold      = has_skip && skip_cold && (c == skip_tier),
                .skip_chunk_idx = skip_row / VX_BATCH_CAP,
                .skip_row_idx   = skip_row % VX_BATCH_CAP,
                .seg_idx        = c
            };
            vx_status_t st = vx_idx_lookup_eq(ce->sec_idxs[ii],
                                              (const vx_delmap_t *const *)ce->chunk_delmaps,
                                              key_buf, (uint32_t)klen, on_uni_hit, &uc);
            if (st != VX_OK) return st;
            if (uc.found) return VX_ERR_UNIQUE;
        } else {
            for (uint32_t k = 0u; k < ce->nchunks; ++k) {
                const vx_chunk_t  *ch = ce->seg->chunk_views[k];
                const vx_delmap_t *dm = ce->chunk_delmaps ? ce->chunk_delmaps[k] : NULL;
                for (uint32_t r = 0u; r < ch->nrows; ++r) {
                    uint32_t grow = k * VX_BATCH_CAP + r;
                    if (has_skip && skip_cold && c == skip_tier && grow == skip_row) continue;
                    if (!chunk_row_is_live(dm, r)) continue;
                    if (ch->cols[id->col_ids[0]].encoding == VX_ENC_PLAIN) {
                        bool all_eq = true;
                        for (uint32_t kc = 0u; kc < id->ncols; ++kc) {
                            vx_val_t ev = vx_val_from_chunk_row(ch, id->col_ids[kc], r);
                            if (!vx_val_cmp_op(&ev, &row[id->col_ids[kc]], VX_CMP_EQ)) {
                                all_eq = false;
                                break;
                            }
                        }
                        if (all_eq) return VX_ERR_UNIQUE;
                    }
                }
            }
        }
    }
    return VX_OK;
}

static vx_status_t check_unique_indexes_row(const vx_table_state_t *ts, const vx_val_t *row,
                                            bool has_skip, bool skip_cold,
                                            uint32_t skip_tier, uint32_t skip_row) {
    if (!ts || ts->n_indexes == 0u) return VX_OK;

    uint8_t key_buf[2048];
    for (uint32_t ii = 0u; ii < ts->n_indexes; ++ii) {
        const vx_man_index_def_t *id = &ts->indexes[ii];
        if ((id->flags & VX_IDX_FLAG_UNIQUE) == 0u || id->ncols == 0u) continue;

        bool   any_null = false;
        size_t klen     = 0u;
        vx_status_t est = encode_idx_key_row_vals(id, row, key_buf, sizeof(key_buf),
                                                  &klen, &any_null);
        if (est != VX_OK) return est;
        if (any_null) continue;

        /* Probe Hot chunks */
        for (uint32_t h = 0u; h < ts->n_hot; ++h) {
            const vx_chunk_t  *ch = ts->hot[h].chunk;
            const vx_delmap_t *dm = ts->hot[h].delmap;
            for (uint32_t r = 0u; r < ch->nrows; ++r) {
                if (has_skip && !skip_cold && h == skip_tier && r == skip_row) continue;
                if (!chunk_row_is_live(dm, r)) continue;
                bool all_eq = true;
                for (uint32_t kc = 0u; kc < id->ncols; ++kc) {
                    vx_val_t ev = vx_val_from_chunk_row(ch, id->col_ids[kc], r);
                    if (!vx_val_cmp_op(&ev, &row[id->col_ids[kc]], VX_CMP_EQ)) {
                        all_eq = false;
                        break;
                    }
                }
                if (all_eq) return VX_ERR_UNIQUE;
            }
        }

        vx_status_t cst = check_unique_cold_segs(ts, ii, id, row, key_buf, klen,
                                                 has_skip, skip_cold, skip_tier, skip_row);
        if (cst != VX_OK) return cst;
    }
    return VX_OK;
}

typedef struct uni_hot_slot {
    uint64_t hash;      /* 0 => empty */
    uint32_t tier_or_b; /* hot tier index when !in_batch */
    uint32_t row_idx;
    bool     in_batch;
} uni_hot_slot_t;

static vx_val_t uni_slot_col_val(const vx_table_state_t *ts, const vx_val_t *rows_vals,
                                 const uni_hot_slot_t *sl, uint32_t col_id) {
    if (sl->in_batch) return rows_vals[(size_t)sl->row_idx * ts->ncols + col_id];
    return vx_val_from_chunk_row(ts->hot[sl->tier_or_b].chunk, col_id, sl->row_idx);
}

static vx_status_t check_unique_indexes_batch(const vx_table_state_t *ts,
                                              const vx_val_t *rows_vals, uint32_t nrows) {
    if (!ts || ts->n_indexes == 0u || nrows == 0u) return VX_OK;
    if (nrows == 1u && ts->n_hot <= 1u) {
        return check_unique_indexes_row(ts, rows_vals, false, false, 0u, 0u);
    }

    size_t total_hot = 0u;
    for (uint32_t h = 0u; h < ts->n_hot; ++h) total_hot += ts->hot[h].chunk->nrows;

    uint8_t key_buf[2048];
    for (uint32_t ii = 0u; ii < ts->n_indexes; ++ii) {
        const vx_man_index_def_t *id = &ts->indexes[ii];
        if ((id->flags & VX_IDX_FLAG_UNIQUE) == 0u || id->ncols == 0u) continue;

        size_t need_cap = (total_hot + (size_t)nrows) * 2u;
        size_t cap      = 64u;
        while (cap < need_cap) cap <<= 1;
        size_t mask = cap - 1u;

        uni_hot_slot_t *ht = (uni_hot_slot_t *)calloc(cap, sizeof(*ht));
        if (!ht) return VX_ERR_OOM;

        vx_status_t bst = VX_OK;
        /* Index existing live Hot rows once in O(total_hot) */
        for (uint32_t h = 0u; h < ts->n_hot && bst == VX_OK; ++h) {
            const vx_chunk_t  *ch = ts->hot[h].chunk;
            const vx_delmap_t *dm = ts->hot[h].delmap;
            for (uint32_t r = 0u; r < ch->nrows; ++r) {
                if (!chunk_row_is_live(dm, r)) continue;
                bool   any_null = false;
                size_t klen     = 0u;
                for (uint32_t kc = 0u; kc < id->ncols; ++kc) {
                    vx_val_t kv = vx_val_from_chunk_row(ch, id->col_ids[kc], r);
                    if (kv.is_null) { any_null = true; break; }
                    size_t need = (kv.type == VX_TYPE_STR)
                                      ? ((size_t)kv.v.str.len * 2u + 4u) : 16u;
                    if (klen + need > sizeof(key_buf)) { bst = VX_ERR_INVALID; break; }
                    klen += vx_encode_lit_key(kv.type, &kv, key_buf + klen);
                }
                if (bst != VX_OK || any_null) {
                    if (bst != VX_OK) break;
                    continue;
                }
                uint64_t hv  = hash_key_bytes_fnv(key_buf, klen);
                size_t   pos = (size_t)hv & mask;
                while (ht[pos].hash != 0ULL) pos = (pos + 1u) & mask;
                ht[pos].hash      = hv;
                ht[pos].tier_or_b = h;
                ht[pos].row_idx   = r;
                ht[pos].in_batch  = false;
            }
        }

        /* Probe & insert each incoming batch row against Hot + earlier batch rows + Cold */
        for (uint32_t bi = 0u; bi < nrows && bst == VX_OK; ++bi) {
            const vx_val_t *row      = rows_vals + (size_t)bi * ts->ncols;
            bool            any_null = false;
            size_t          klen     = 0u;
            bst = encode_idx_key_row_vals(id, row, key_buf, sizeof(key_buf), &klen, &any_null);
            if (bst != VX_OK || any_null) continue;

            uint64_t hv  = hash_key_bytes_fnv(key_buf, klen);
            size_t   pos = (size_t)hv & mask;
            while (ht[pos].hash != 0ULL) {
                if (ht[pos].hash == hv) {
                    bool all_eq = true;
                    for (uint32_t kc = 0u; kc < id->ncols; ++kc) {
                        uint32_t cid = id->col_ids[kc];
                        vx_val_t ev  = uni_slot_col_val(ts, rows_vals, &ht[pos], cid);
                        if (!vx_val_cmp_op(&ev, &row[cid], VX_CMP_EQ)) {
                            all_eq = false;
                            break;
                        }
                    }
                    if (all_eq) { bst = VX_ERR_UNIQUE; break; }
                }
                pos = (pos + 1u) & mask;
            }
            if (bst != VX_OK) break;

            ht[pos].hash      = hv;
            ht[pos].tier_or_b = 0u;
            ht[pos].row_idx   = bi;
            ht[pos].in_batch  = true;

            bst = check_unique_cold_segs(ts, ii, id, row, key_buf, klen,
                                         false, false, 0u, 0u);
        }

        free(ht);
        if (bst != VX_OK) return bst;
    }
    return VX_OK;
}

static vx_status_t tombstone_row_cow(vx_table_state_t *nt, bool is_cold,
                                     uint32_t tier_idx, uint32_t row_idx,
                                     uint64_t cur_lsn_next, bool delete_pk) {
    if (!is_cold) {
        if (tier_idx >= nt->n_hot) return VX_ERR_INVALID;
        const vx_chunk_t  *ch = nt->hot[tier_idx].chunk;
        const vx_delmap_t *od = nt->hot[tier_idx].delmap;
        if (row_idx >= ch->nrows) return VX_ERR_INVALID;
        if (!od) {
            vx_delmap_t *nd = vx_delmap_create(ch->nrows);
            if (!nd) return VX_ERR_OOM;
            vx_delmap_t *nd2 = vx_delmap_clone_and_set(nd, row_idx);
            vx_owner_release(&nd->hdr);
            if (!nd2) return VX_ERR_OOM;
            nt->hot[tier_idx].delmap = nd2;
        } else {
            vx_delmap_t *nd = vx_delmap_clone_and_set(od, row_idx);
            if (!nd) return VX_ERR_OOM;
            vx_owner_release(&nt->hot[tier_idx].delmap->hdr);
            nt->hot[tier_idx].delmap = nd;
        }
        if (delete_pk && nt->pk_col_idx != UINT32_MAX) {
            vx_val_t pkv = vx_val_from_chunk_row(ch, nt->pk_col_idx, row_idx);
            uint64_t pk_u = 0ULL;
            if (vx_val_to_pk_u64(&pkv, nt->col_types[nt->pk_col_idx], &pk_u)) {
                vx_owner_t *npk = NULL;
                vx_status_t st  = vx_rhmap_cow_delete_pk(nt->hot_pk_idx, pk_u, &npk);
                if (st != VX_OK) return st;
                if (nt->hot_pk_idx) vx_owner_release(nt->hot_pk_idx);
                nt->hot_pk_idx = npk;
            }
        }
    } else {
        if (tier_idx >= nt->n_cold) return VX_ERR_INVALID;
        vx_cold_seg_entry_t *ce = &nt->cold[tier_idx];
        uint32_t ck   = row_idx / VX_BATCH_CAP;
        uint32_t lrow = row_idx % VX_BATCH_CAP;
        if (ck >= ce->nchunks || lrow >= ce->seg->chunk_views[ck]->nrows) return VX_ERR_INVALID;
        if (!ce->chunk_delmaps) {
            ce->chunk_delmaps = (vx_delmap_t **)calloc(ce->nchunks, sizeof(vx_delmap_t *));
            if (!ce->chunk_delmaps) return VX_ERR_OOM;
        }
        const vx_delmap_t *od = ce->chunk_delmaps[ck];
        if (!od) {
            vx_delmap_t *nd = vx_delmap_create(ce->seg->chunk_views[ck]->nrows);
            if (!nd) return VX_ERR_OOM;
            vx_delmap_t *nd2 = vx_delmap_clone_and_set(nd, lrow);
            vx_owner_release(&nd->hdr);
            if (!nd2) return VX_ERR_OOM;
            ce->chunk_delmaps[ck] = nd2;
        } else {
            vx_delmap_t *nd = vx_delmap_clone_and_set(od, lrow);
            if (!nd) return VX_ERR_OOM;
            vx_owner_release(&ce->chunk_delmaps[ck]->hdr);
            ce->chunk_delmaps[ck] = nd;
        }
        ce->dirty_lsn = cur_lsn_next;
        if (ce->meta.live_rows > 0u) ce->meta.live_rows--;

        if (delete_pk && nt->pk_col_idx != UINT32_MAX) {
            vx_val_t pkv = vx_val_from_chunk_row(ce->seg->chunk_views[ck], nt->pk_col_idx, lrow);
            uint64_t pk_u = 0ULL;
            if (vx_val_to_pk_u64(&pkv, nt->col_types[nt->pk_col_idx], &pk_u)) {
                vx_owner_t *npk = NULL;
                vx_status_t st  = vx_rhmap_cow_delete_pk(nt->hot_pk_idx, pk_u, &npk);
                if (st != VX_OK) return st;
                if (nt->hot_pk_idx) vx_owner_release(nt->hot_pk_idx);
                nt->hot_pk_idx = npk;
            }
        }
    }
    return VX_OK;
}

static vx_status_t table_append_rows_cow(vx_table_state_t *nt, const vx_val_t *rows_vals,
                                         uint32_t nrows_add, size_t *io_hot_added) {
    uint32_t done = 0u;
    while (done < nrows_add) {
        bool reuse_tail = (nt->n_hot > 0u &&
                           nt->hot[nt->n_hot - 1u].delmap == NULL &&
                           nt->hot[nt->n_hot - 1u].chunk->nrows < VX_HOT_CHUNK_TAIL_CAP);
        uint32_t tail_idx = reuse_tail ? (nt->n_hot - 1u) : nt->n_hot;
        const vx_chunk_t *src_ch = reuse_tail ? nt->hot[tail_idx].chunk : NULL;
        uint32_t space = src_ch ? (VX_HOT_CHUNK_TAIL_CAP - src_ch->nrows) : VX_BATCH_CAP;
        uint32_t take  = (nrows_add - done < space) ? (nrows_add - done) : space;

        uint64_t next_cid = 1ULL;
        if (nt->n_hot > 0u) next_cid = nt->hot[nt->n_hot - 1u].chunk->chunk_id + 1ULL;
        uint64_t cid  = src_ch ? src_ch->chunk_id : next_cid;
        uint64_t rbase = src_ch ? src_ch->row_id_base : (cid * VX_BATCH_CAP);
        uint32_t start_row = src_ch ? src_ch->nrows : 0u;

        vx_chunk_t *new_ch = NULL;
        size_t      new_hb = 0u;
        vx_status_t st = vx_chunk_cow_append_rows(src_ch, cid, rbase, nt->ncols,
                                                  nt->col_types,
                                                  rows_vals + (size_t)done * nt->ncols,
                                                  take, &new_ch, &new_hb);
        if (st != VX_OK) return st;

        if (reuse_tail) {
            size_t old_hb = nt->hot[tail_idx].hot_bytes;
            vx_owner_release(&nt->hot[tail_idx].chunk->hdr);
            nt->hot[tail_idx].chunk     = new_ch;
            nt->hot[tail_idx].hot_bytes = new_hb;
            if (new_hb > old_hb) *io_hot_added += (new_hb - old_hb);
        } else {
            vx_hot_chunk_entry_t *nh = (vx_hot_chunk_entry_t *)realloc(
                nt->hot, (size_t)(nt->n_hot + 1u) * sizeof(*nh));
            if (!nh) {
                vx_owner_release(&new_ch->hdr);
                return VX_ERR_OOM;
            }
            nt->hot                      = nh;
            nt->hot[nt->n_hot].chunk     = new_ch;
            nt->hot[nt->n_hot].delmap    = NULL;
            nt->hot[nt->n_hot].hot_bytes = new_hb;
            nt->n_hot++;
            *io_hot_added += new_hb;
        }

        if (nt->pk_col_idx != UINT32_MAX) {
            for (uint32_t i = 0u; i < take; ++i) {
                const vx_val_t *rv = &rows_vals[(size_t)(done + i) * nt->ncols + nt->pk_col_idx];
                uint64_t pk_u = 0ULL;
                if (!vx_val_to_pk_u64(rv, nt->col_types[nt->pk_col_idx], &pk_u)) {
                    return VX_ERR_INVALID;
                }
                vx_owner_t *npk = NULL;
                st = vx_rhmap_cow_upsert_pk(nt->hot_pk_idx, pk_u, tail_idx, start_row + i, &npk);
                if (st != VX_OK) return st;
                if (nt->hot_pk_idx) vx_owner_release(nt->hot_pk_idx);
                nt->hot_pk_idx = npk;
            }
        }
        done += take;
    }
    return VX_OK;
}

static vx_status_t apply_insert_rows_cow(vx_db_t *db, vx_catalog_t *cat, uint32_t tidx,
                                         const vx_val_t *rows_vals, uint32_t nrows,
                                         bool upsert, vx_catalog_t **out_cat,
                                         uint64_t *out_bit, size_t *out_hot) {
    (void)db;
    const vx_table_state_t *old_t = cat->tables[tidx];
    vx_catalog_t           *nxt   = vx_catalog_clone_shallow(cat, cat->commit_seq);
    vx_table_state_t       *nt    = nxt ? vx_table_state_clone(old_t, 0u) : NULL;
    if (!nxt || !nt) {
        if (nt) vx_owner_release(&nt->hdr);
        if (nxt) vx_owner_release(&nxt->hdr);
        return VX_ERR_OOM;
    }
    vx_owner_release(&nxt->tables[tidx]->hdr);
    nxt->tables[tidx] = nt;

    uint64_t    cur_lsn_next = db ? (db->lsn + 1ULL) : 1ULL;
    size_t      hot_add      = 0u;
    vx_status_t st           = VX_OK;

    if (!upsert && nrows > 0u) {
        if (nt->pk_col_idx != UINT32_MAX) {
            vx_rhmap_t seen_pk;
            size_t     init_cap = 16u;
            while (init_cap < (size_t)nrows * 2u) init_cap <<= 1;
            if (!vx_rhmap_init(&seen_pk, init_cap)) {
                vx_owner_release(&nxt->hdr);
                return VX_ERR_OOM;
            }
            for (uint32_t r = 0u; r < nrows; ++r) {
                const vx_val_t *row  = rows_vals + (size_t)r * nt->ncols;
                uint64_t        pk_u = 0ULL;
                if (!vx_val_to_pk_u64(&row[nt->pk_col_idx], nt->col_types[nt->pk_col_idx], &pk_u)) {
                    st = VX_ERR_INVALID;
                    break;
                }
                if (vx_rhmap_get(&seen_pk, pk_u, NULL)) {
                    st = VX_ERR_UNIQUE;
                    break;
                }
                if (!vx_rhmap_put(&seen_pk, pk_u, 1ULL)) {
                    st = VX_ERR_OOM;
                    break;
                }
                vx_pk_loc_t loc;
                st = vx_db_pk_lookup(nt, pk_u, &loc);
                if (st != VX_OK) break;
                if (loc.found) { st = VX_ERR_UNIQUE; break; }
            }
            vx_rhmap_destroy(&seen_pk);
        }
        if (st == VX_OK) {
            st = check_unique_indexes_batch(nt, rows_vals, nrows);
        }
        if (st == VX_OK) {
            st = table_append_rows_cow(nt, rows_vals, nrows, &hot_add);
        }
    } else {
        for (uint32_t r = 0u; r < nrows; ++r) {
            const vx_val_t *row = rows_vals + (size_t)r * nt->ncols;
            bool        has_skip  = false, skip_cold = false;
            uint32_t    skip_tier = 0u, skip_row = 0u;

            if (nt->pk_col_idx != UINT32_MAX) {
                uint64_t pk_u = 0ULL;
                if (!vx_val_to_pk_u64(&row[nt->pk_col_idx], nt->col_types[nt->pk_col_idx], &pk_u)) {
                    st = VX_ERR_INVALID;
                    break;
                }
                vx_pk_loc_t loc;
                st = vx_db_pk_lookup(nt, pk_u, &loc);
                if (st != VX_OK) break;
                if (loc.found) {
                    if (!upsert) { st = VX_ERR_UNIQUE; break; }
                    has_skip  = true;
                    skip_cold = loc.is_cold;
                    skip_tier = loc.tier_idx;
                    skip_row  = loc.row_idx;
                }
            }

            st = check_unique_indexes_row(nt, row, has_skip, skip_cold, skip_tier, skip_row);
            if (st != VX_OK) break;

            if (has_skip) {
                st = tombstone_row_cow(nt, skip_cold, skip_tier, skip_row, cur_lsn_next, false);
                if (st != VX_OK) break;
            }

            st = table_append_rows_cow(nt, row, 1u, &hot_add);
            if (st != VX_OK) break;
        }
    }

    if (st != VX_OK) {
        vx_owner_release(&nxt->hdr);
        return st;
    }

    *out_cat = nxt;
    if (out_bit) *out_bit = 1ULL << (nt->table_id & 63u);
    if (out_hot) *out_hot = hot_add;
    return VX_OK;
}

static vx_status_t apply_parsed_stmt_list_cow(vx_db_t *db, vx_catalog_t *in_cat,
                                              const vx_ast_bound_stmt_t *head,
                                              vx_catalog_t **out_next_cat,
                                              uint64_t *out_table_bit,
                                              size_t *out_hot_added) {
    vx_catalog_t *cur     = (vx_catalog_t *)vx_owner_retain(&in_cat->hdr);
    uint64_t      tbit    = 0ULL;
    size_t        hot_add = 0u;
    vx_status_t   st      = VX_OK;

    for (const vx_ast_bound_stmt_t *s = head; s && st == VX_OK; s = s->next) {
        if (s->kind == VX_STMT_CREATE_TABLE) {
            if (vx_catalog_find_table_by_name(cur, s->table_name, NULL) != NULL) {
                st = VX_ERR_INVALID;
                break;
            }
            vx_catalog_t *nxt = vx_catalog_clone_shallow(cur, cur->commit_seq);
            if (!nxt) { st = VX_ERR_OOM; break; }

            uint32_t new_tid = nxt->next_table_id++;
            const char *cnames[64];
            vx_type_t   ctypes[64];
            vx_fk_def_t cfks[64];
            memset(cfks, 0, sizeof(cfks));
            for (uint32_t c = 0u; c < s->ddl_ncols; ++c) {
                cnames[c] = s->ddl_cols[c].name;
                ctypes[c] = s->ddl_cols[c].type;
                if (s->ddl_cols[c].has_fk) {
                    cfks[c].has_fk   = true;
                    cfks[c].fk_table = (char *)s->ddl_cols[c].fk_table;
                    cfks[c].fk_col   = (char *)s->ddl_cols[c].fk_col;
                }
            }
            vx_table_state_t *nts = NULL;
            st = vx_table_state_create(s->table_name, new_tid, s->ddl_ncols, s->ddl_pk_col_idx,
                                       cnames, ctypes, cfks, &nts);
            if (st != VX_OK) { vx_owner_release(&nxt->hdr); break; }

            vx_table_state_t **ntarr = (vx_table_state_t **)realloc(
                nxt->tables, (size_t)(nxt->n_tables + 1u) * sizeof(*ntarr));
            if (!ntarr) {
                vx_owner_release(&nts->hdr);
                vx_owner_release(&nxt->hdr);
                st = VX_ERR_OOM;
                break;
            }
            nxt->tables                  = ntarr;
            nxt->tables[nxt->n_tables++] = nts;
            tbit                        |= 1ULL << (new_tid & 63u);

            vx_owner_release(&cur->hdr);
            cur = nxt;
        } else if (s->kind == VX_STMT_DROP_TABLE) {
            uint32_t tidx = 0u;
            vx_table_state_t *ts = vx_catalog_find_table_by_name(cur, s->table_name, &tidx);
            if (!ts) { st = VX_ERR_SCHEMA; break; }
            vx_catalog_t *nxt = vx_catalog_clone_shallow(cur, cur->commit_seq);
            if (!nxt) { st = VX_ERR_OOM; break; }
            tbit |= 1ULL << (nxt->tables[tidx]->table_id & 63u);
            vx_owner_release(&nxt->tables[tidx]->hdr);
            for (uint32_t j = tidx; j + 1u < nxt->n_tables; ++j) {
                nxt->tables[j] = nxt->tables[j + 1u];
            }
            nxt->n_tables--;
            vx_owner_release(&cur->hdr);
            cur = nxt;
        } else if (s->kind == VX_STMT_CREATE_INDEX) {
            uint32_t tidx = 0u;
            vx_table_state_t *ts = vx_catalog_find_table_by_name(cur, s->table_name, &tidx);
            if (!ts) { st = VX_ERR_SCHEMA; break; }

            vx_catalog_t     *nxt = vx_catalog_clone_shallow(cur, cur->commit_seq);
            vx_table_state_t *nt  = nxt ? vx_table_state_clone(ts, 0u) : NULL;
            if (!nxt || !nt) {
                if (nt) vx_owner_release(&nt->hdr);
                if (nxt) vx_owner_release(&nxt->hdr);
                st = VX_ERR_OOM;
                break;
            }
            vx_owner_release(&nxt->tables[tidx]->hdr);
            nxt->tables[tidx] = nt;

            uint32_t new_id = 1u;
            for (uint32_t i = 0u; i < nt->n_indexes; ++i) {
                if (nt->indexes[i].index_id >= new_id) new_id = nt->indexes[i].index_id + 1u;
            }

            vx_man_index_def_t *nidxs = (vx_man_index_def_t *)realloc(
                nt->indexes, (size_t)(nt->n_indexes + 1u) * sizeof(*nidxs));
            if (!nidxs) { vx_owner_release(&nxt->hdr); st = VX_ERR_OOM; break; }
            nt->indexes = nidxs;

            vx_man_index_def_t *nd = &nt->indexes[nt->n_indexes];
            memset(nd, 0, sizeof(*nd));
            nd->index_id = new_id;
            nd->ncols    = s->idx_ncols;
            nd->flags    = s->idx_flags;
            nd->name     = (char *)malloc(strlen(s->index_name) + 1u);
            nd->col_ids  = (uint32_t *)malloc((size_t)s->idx_ncols * sizeof(uint32_t));
            if (!nd->name || !nd->col_ids) {
                free(nd->name);
                free(nd->col_ids);
                vx_owner_release(&nxt->hdr);
                st = VX_ERR_OOM;
                break;
            }
            memcpy(nd->name, s->index_name, strlen(s->index_name) + 1u);
            memcpy(nd->col_ids, s->idx_col_ids, (size_t)s->idx_ncols * sizeof(uint32_t));
            nt->n_indexes++;

            /* Build companion .idx files for any existing Cold segments first */
            for (uint32_t c = 0u; c < nt->n_cold && st == VX_OK; ++c) {
                vx_cold_seg_entry_t *ce = &nt->cold[c];
                vx_idx_file_t      **ns = (vx_idx_file_t **)realloc(
                    ce->sec_idxs, (size_t)nt->n_indexes * sizeof(vx_idx_file_t *));
                if (!ns) { st = VX_ERR_OOM; break; }
                ce->sec_idxs = ns;
                for (uint32_t k = ce->n_sec_idxs; k < nt->n_indexes; ++k) ce->sec_idxs[k] = NULL;
                ce->n_sec_idxs = nt->n_indexes;

                st = vx_idx_build_from_seg(db->dir_path, ce->seg, nd,
                                           &ce->sec_idxs[nt->n_indexes - 1u]);
            }

            /* Validate global uniqueness on Hot rows against both Hot and newly indexed Cold */
            if (st == VX_OK && (nd->flags & VX_IDX_FLAG_UNIQUE)) {
                for (uint32_t h = 0u; h < nt->n_hot && st == VX_OK; ++h) {
                    const vx_chunk_t  *ch = nt->hot[h].chunk;
                    const vx_delmap_t *dm = nt->hot[h].delmap;
                    for (uint32_t r = 0u; r < ch->nrows && st == VX_OK; ++r) {
                        if (!chunk_row_is_live(dm, r)) continue;
                        vx_val_t row_buf[64];
                        for (uint32_t c = 0u; c < nt->ncols; ++c) row_buf[c] = vx_val_from_chunk_row(ch, c, r);
                        st = check_unique_indexes_row(nt, row_buf, true, false, h, r);
                    }
                }
            }

            if (st != VX_OK) {
                for (uint32_t c = 0u; c < nt->n_cold; ++c) {
                    vx_cold_seg_entry_t *ce = &nt->cold[c];
                    if (ce->n_sec_idxs == nt->n_indexes && ce->sec_idxs &&
                        ce->sec_idxs[nt->n_indexes - 1u]) {
                        atomic_store_explicit(&ce->sec_idxs[nt->n_indexes - 1u]->unlink_on_destroy,
                                              true, memory_order_release);
                    }
                }
                vx_owner_release(&nxt->hdr);
                break;
            }
            tbit |= 1ULL << (nt->table_id & 63u);
            vx_owner_release(&cur->hdr);
            cur = nxt;
        } else if (s->kind == VX_STMT_INSERT) {
            uint32_t tidx = 0u;
            vx_table_state_t *ts = vx_catalog_find_table_by_name(cur, s->table_name, &tidx);
            if (!ts) { st = VX_ERR_SCHEMA; break; }

            vx_val_t *batch_rows = (vx_val_t *)calloc((size_t)s->n_records * ts->ncols, sizeof(vx_val_t));
            if (!batch_rows) { st = VX_ERR_OOM; break; }
            for (uint32_t r = 0u; r < s->n_records; ++r) {
                memcpy(batch_rows + (size_t)r * ts->ncols, s->records[r].full_row,
                       (size_t)ts->ncols * sizeof(vx_val_t));
            }
            vx_catalog_t *nxt = NULL;
            size_t        ha  = 0u;
            uint64_t      tb  = 0ULL;
            st = apply_insert_rows_cow(db, cur, tidx, batch_rows, s->n_records, s->is_upsert,
                                       &nxt, &tb, &ha);
            free(batch_rows);
            if (st != VX_OK) break;
            hot_add += ha;
            tbit    |= tb;
            vx_owner_release(&cur->hdr);
            cur = nxt;
        } else if (s->kind == VX_STMT_DELETE || s->kind == VX_STMT_UPDATE) {
            uint32_t tidx = 0u;
            vx_table_state_t *ts = vx_catalog_find_table_by_name(cur, s->table_name, &tidx);
            if (!ts) { st = VX_ERR_SCHEMA; break; }

            vx_catalog_t     *nxt = vx_catalog_clone_shallow(cur, cur->commit_seq);
            vx_table_state_t *nt  = nxt ? vx_table_state_clone(ts, 0u) : NULL;
            if (!nxt || !nt) {
                if (nt) vx_owner_release(&nt->hdr);
                if (nxt) vx_owner_release(&nxt->hdr);
                st = VX_ERR_OOM;
                break;
            }
            vx_owner_release(&nxt->tables[tidx]->hdr);
            nxt->tables[tidx] = nt;

            uint64_t cur_lsn_next = db ? (db->lsn + 1ULL) : 1ULL;

            typedef struct matched_row_loc {
                bool     is_cold;
                uint32_t tier_idx;
                uint32_t row_idx;
                vx_val_t vals[64];
            } matched_row_loc_t;

            matched_row_loc_t *matches = NULL;
            uint32_t           n_match = 0u, cap_match = 0u;
            vx_arena_t        *str_hold = (s->kind == VX_STMT_UPDATE)
                                              ? vx_arena_create(4096u, 0u, 0u) : NULL;
            if (s->kind == VX_STMT_UPDATE && !str_hold) {
                vx_owner_release(&nxt->hdr);
                st = VX_ERR_OOM;
                break;
            }

            if (s->has_pk_target) {
                vx_pk_loc_t loc;
                st = vx_db_pk_lookup(ts, s->target_pk_u64, &loc);
                if (st == VX_OK && loc.found) {
                    matches = (matched_row_loc_t *)calloc(1u, sizeof(*matches));
                    if (!matches) st = VX_ERR_OOM;
                    else {
                        n_match           = 1u;
                        matches[0].is_cold  = loc.is_cold;
                        matches[0].tier_idx = loc.tier_idx;
                        matches[0].row_idx  = loc.row_idx;
                        const vx_chunk_t *ch = loc.is_cold
                                                   ? ts->cold[loc.tier_idx].seg->chunk_views[loc.row_idx / VX_BATCH_CAP]
                                                   : ts->hot[loc.tier_idx].chunk;
                        uint32_t lr = loc.is_cold ? (loc.row_idx % VX_BATCH_CAP) : loc.row_idx;
                        if (s->kind == VX_STMT_UPDATE) {
                            for (uint32_t c = 0u; c < ts->ncols; ++c) {
                                matches[0].vals[c] = vx_val_from_chunk_row(ch, c, lr);
                            }
                        }
                    }
                }
            } else {
                /* Scan & filter live Hot + Cold rows */
                vx_arena_t *eval_a = vx_arena_create(8192u, 0u, 0u);
                if (!eval_a) st = VX_ERR_OOM;
                else {
                    col_slot_map_t cmap;
                    memset(&cmap, 0, sizeof(cmap));
                    cmap.n_entries = ts->ncols;
                    for (uint32_t c = 0u; c < ts->ncols; ++c) {
                        cmap.batch_col_idx[c] = c;
                        cmap.table_col_idx[c] = c;
                        cmap.orig_table_id[c] = ts->table_id;
                        cmap.orig_col_idx[c]  = c;
                    }

                    const vx_lplan_t *lp = (const vx_lplan_t *)s->lplan;
                    const vx_lfilter_cfg_t *fcfg = (lp && lp->kind == VX_LOP_FILTER)
                                                       ? (const vx_lfilter_cfg_t *)lp->node_cfg : NULL;

                    vx_type_t bt[64];
                    for (uint32_t c = 0u; c < ts->ncols; ++c) bt[c] = ts->col_types[c];

                    for (uint32_t h = 0u; h < ts->n_hot + ts->n_cold && st == VX_OK; ++h) {
                        bool     is_cold = (h >= ts->n_hot);
                        uint32_t tid     = is_cold ? (h - ts->n_hot) : h;
                        uint32_t nk      = is_cold ? ts->cold[tid].nchunks : 1u;

                        for (uint32_t k = 0u; k < nk && st == VX_OK; ++k) {
                            const vx_chunk_t  *ch = is_cold ? ts->cold[tid].seg->chunk_views[k]
                                                            : ts->hot[tid].chunk;
                            const vx_delmap_t *dm = is_cold
                                                        ? (ts->cold[tid].chunk_delmaps ? ts->cold[tid].chunk_delmaps[k] : NULL)
                                                        : ts->hot[tid].delmap;
                            vx_arena_mark_t mk = vx_arena_mark(eval_a);
                            vx_batch_t b;
                            st = vx_batch_init(&b, ts->ncols, bt);
                            if (st != VX_OK) break;
                            b.ncols           = ts->ncols;
                            b.sel.count       = ch->nrows;
                            b.sel.is_identity = true;
                            for (uint32_t r = 0u; r < ch->nrows; ++r) b.sel.idx[r] = r;
                            b.row_src.src_ctx    = (void *)ch;
                            b.row_src.src_owner  = vx_owner_retain(
                                is_cold ? (vx_owner_t *)(uintptr_t)&ts->cold[tid].seg->hdr
                                        : (vx_owner_t *)(uintptr_t)&ch->hdr);
                            b.row_src.fetch_col  = vx_scan_fetch_col;
                            for (uint32_t c = 0u; c < ts->ncols && st == VX_OK; ++c) {
                                st = vx_bind_col_chunk(ch, c, &b.sel, eval_a, &b.cols[c]);
                                if (st == VX_OK) st = vx_batch_materialize_col(&b, c, c, eval_a);
                            }

                            for (uint32_t r = 0u; r < ch->nrows && st == VX_OK; ++r) {
                                if (!chunk_row_is_live(dm, r)) continue;
                                bool pass = true;
                                if (fcfg) {
                                    for (uint32_t pi = 0u; pi < fcfg->n_preds; ++pi) {
                                        const vx_lpred_t *pr = &fcfg->preds[pi];
                                        if (pr->kind == VX_LPRED_CONST_BOOL) {
                                            if (!pr->const_val) { pass = false; break; }
                                        } else if (pr->expr_ast) {
                                            bool oom = false;
                                            vx_val_t ev = eval_scalar_ast(
                                                (const vx_ast_expr_t *)pr->expr_ast,
                                                &cmap, &b, r, eval_a, &oom);
                                            if (oom) { st = VX_ERR_OOM; break; }
                                            if (ev.is_null || !ev.v.b) { pass = false; break; }
                                        }
                                    }
                                }
                                if (!pass || st != VX_OK) continue;

                                if (n_match == cap_match) {
                                    uint32_t ncap = cap_match ? cap_match * 2u : 16u;
                                    matched_row_loc_t *nm = (matched_row_loc_t *)realloc(
                                        matches, (size_t)ncap * sizeof(*nm));
                                    if (!nm) { st = VX_ERR_OOM; break; }
                                    matches   = nm;
                                    cap_match = ncap;
                                }
                                matched_row_loc_t *m = &matches[n_match++];
                                m->is_cold  = is_cold;
                                m->tier_idx = tid;
                                m->row_idx  = is_cold ? (k * VX_BATCH_CAP + r) : r;
                                if (s->kind == VX_STMT_UPDATE) {
                                    for (uint32_t c = 0u; c < ts->ncols; ++c) {
                                        m->vals[c] = vx_val_from_vec_row(&b.cols[c], r);
                                    }
                                    for (uint32_t pf = 0u; pf < s->n_patch; ++pf) {
                                        bool oom = false;
                                        vx_val_t nv = eval_scalar_ast(s->patch[pf].value,
                                                                      &cmap, &b, r, eval_a, &oom);
                                        if (oom) { st = VX_ERR_OOM; break; }
                                        uint32_t pcid = s->patch[pf].col_idx;
                                        if (nv.is_null) {
                                            m->vals[pcid].is_null = true;
                                        } else {
                                            m->vals[pcid].is_null = false;
                                            if (ts->col_types[pcid] == VX_TYPE_F64) {
                                                double dv = 0.0;
                                                vx_val_to_f64(&nv, &dv);
                                                m->vals[pcid].v.f64 = dv;
                                            } else if (ts->col_types[pcid] == VX_TYPE_U64 &&
                                                       nv.type == VX_TYPE_I64 && nv.v.i64 >= 0) {
                                                m->vals[pcid].v.u64 = (uint64_t)nv.v.i64;
                                            } else {
                                                m->vals[pcid] = nv;
                                            }
                                        }
                                    }
                                    /* Immediately persist string payloads in str_hold before rewind */
                                    for (uint32_t c = 0u; c < ts->ncols && st == VX_OK; ++c) {
                                        if (ts->col_types[c] == VX_TYPE_STR && !m->vals[c].is_null) {
                                            int32_t sl = m->vals[c].v.str.len;
                                            char *cp = (char *)vx_arena_alloc(str_hold, (size_t)sl + 1u);
                                            if (!cp) { st = VX_ERR_OOM; break; }
                                            if (sl > 0 && m->vals[c].v.str.ptr) {
                                                memcpy(cp, m->vals[c].v.str.ptr, (size_t)sl);
                                            }
                                            cp[sl] = '\0';
                                            m->vals[c].v.str.ptr = cp;
                                        }
                                    }
                                }
                            }
                            vx_batch_destroy(&b);
                            vx_arena_rewind(eval_a, mk);
                        }
                    }
                    vx_owner_release(&eval_a->hdr);
                }
            }

            if (st == VX_OK && s->kind == VX_STMT_UPDATE && s->has_pk_target && n_match == 1u) {
                /* Evaluate patch against the single matched row */
                vx_arena_t *pa = vx_arena_create(4096u, 0u, 0u);
                if (!pa) st = VX_ERR_OOM;
                else {
                    col_slot_map_t cmap;
                    memset(&cmap, 0, sizeof(cmap));
                    cmap.n_entries = ts->ncols;
                    vx_batch_t b;
                    vx_type_t bt[64];
                    for (uint32_t c = 0u; c < ts->ncols; ++c) {
                        bt[c] = ts->col_types[c];
                        cmap.batch_col_idx[c] = c;
                        cmap.table_col_idx[c] = c;
                        cmap.orig_table_id[c] = ts->table_id;
                        cmap.orig_col_idx[c]  = c;
                    }
                    st = vx_batch_init(&b, ts->ncols, bt);
                    if (st == VX_OK) {
                        const vx_chunk_t *ch = matches[0].is_cold
                                                   ? ts->cold[matches[0].tier_idx].seg->chunk_views[matches[0].row_idx / VX_BATCH_CAP]
                                                   : ts->hot[matches[0].tier_idx].chunk;
                        uint32_t lr = matches[0].is_cold ? (matches[0].row_idx % VX_BATCH_CAP)
                                                         : matches[0].row_idx;
                        b.ncols           = ts->ncols;
                        b.sel.count       = 1u;
                        b.sel.idx[0]      = lr;
                        b.sel.is_identity = (lr == 0u);
                        b.row_src.src_ctx   = (void *)ch;
                        b.row_src.src_owner = vx_owner_retain(
                            matches[0].is_cold
                                ? (vx_owner_t *)(uintptr_t)&ts->cold[matches[0].tier_idx].seg->hdr
                                : (vx_owner_t *)(uintptr_t)&ch->hdr);
                        b.row_src.fetch_col = vx_scan_fetch_col;
                        for (uint32_t c = 0u; c < ts->ncols && st == VX_OK; ++c) {
                            st = vx_bind_col_chunk(ch, c, &b.sel, pa, &b.cols[c]);
                            if (st == VX_OK) st = vx_batch_materialize_col(&b, c, c, pa);
                        }
                        for (uint32_t pf = 0u; pf < s->n_patch && st == VX_OK; ++pf) {
                            bool oom = false;
                            vx_val_t nv = eval_scalar_ast(s->patch[pf].value, &cmap, &b, lr, pa, &oom);
                            if (oom) { st = VX_ERR_OOM; break; }
                            uint32_t pcid = s->patch[pf].col_idx;
                            if (nv.is_null) {
                                matches[0].vals[pcid].is_null = true;
                            } else {
                                matches[0].vals[pcid].is_null = false;
                                if (ts->col_types[pcid] == VX_TYPE_F64) {
                                    double dv = 0.0; vx_val_to_f64(&nv, &dv);
                                    matches[0].vals[pcid].v.f64 = dv;
                                } else if (ts->col_types[pcid] == VX_TYPE_U64 && nv.type == VX_TYPE_I64 && nv.v.i64 >= 0) {
                                    matches[0].vals[pcid].v.u64 = (uint64_t)nv.v.i64;
                                } else {
                                    matches[0].vals[pcid] = nv;
                                }
                            }
                        }
                        if (st == VX_OK) {
                            st = tombstone_row_cow(nt, matches[0].is_cold, matches[0].tier_idx,
                                                   matches[0].row_idx, cur_lsn_next, true);
                            if (st == VX_OK) {
                                st = check_unique_indexes_row(nt, matches[0].vals, false, false, 0u, 0u);
                            }
                            if (st == VX_OK) {
                                st = table_append_rows_cow(nt, matches[0].vals, 1u, &hot_add);
                            }
                        }
                        vx_batch_destroy(&b);
                    }
                    vx_owner_release(&pa->hdr);
                }
            } else if (st == VX_OK) {
                for (uint32_t mi = 0u; mi < n_match && st == VX_OK; ++mi) {
                    st = tombstone_row_cow(nt, matches[mi].is_cold, matches[mi].tier_idx,
                                           matches[mi].row_idx, cur_lsn_next, true);
                }
                if (st == VX_OK && s->kind == VX_STMT_UPDATE) {
                    for (uint32_t mi = 0u; mi < n_match && st == VX_OK; ++mi) {
                        if (nt->pk_col_idx != UINT32_MAX) {
                            uint64_t pk_u = 0ULL;
                            if (!vx_val_to_pk_u64(&matches[mi].vals[nt->pk_col_idx],
                                                  nt->col_types[nt->pk_col_idx], &pk_u)) {
                                st = VX_ERR_INVALID;
                                break;
                            }
                            vx_pk_loc_t check;
                            st = vx_db_pk_lookup(nt, pk_u, &check);
                            if (st == VX_OK && check.found) st = VX_ERR_UNIQUE;
                        }
                        if (st == VX_OK) {
                            st = check_unique_indexes_row(nt, matches[mi].vals, false, false, 0u, 0u);
                        }
                        if (st == VX_OK) {
                            st = table_append_rows_cow(nt, matches[mi].vals, 1u, &hot_add);
                        }
                    }
                }
            }
            if (str_hold) vx_owner_release(&str_hold->hdr);

            free(matches);
            if (st != VX_OK) { vx_owner_release(&nxt->hdr); break; }
            tbit |= 1ULL << (nt->table_id & 63u);
            vx_owner_release(&cur->hdr);
            cur = nxt;
        }
    }

    if (st != VX_OK) {
        vx_owner_release(&cur->hdr);
        return st;
    }
    *out_next_cat = cur;
    if (out_table_bit) *out_table_bit = tbit;
    if (out_hot_added) *out_hot_added = hot_add;
    return VX_OK;
}

/* ============================================================================
 * 6. Public C API Entry Points (docs/v2/38)
 * ============================================================================ */
vx_status_t vx_exec_apply_cow_mutation(vx_db_t *db, vx_catalog_t *in_cat,
                                       uint32_t op_type,
                                       const uint8_t *payload, uint32_t payload_len,
                                       vx_catalog_t **out_next_cat,
                                       uint64_t *out_table_bit,
                                       size_t *out_hot_added) {
    if (!in_cat || !payload || payload_len < 4u || !out_next_cat) return VX_ERR_INVALID;
    *out_next_cat = NULL;
    if (out_table_bit) *out_table_bit = 0ULL;
    if (out_hot_added) *out_hot_added = 0u;

    if (op_type == VX_WAL_OP_PUT_ROW && memcmp(payload, "VXPR", 4u) == 0) {
        buf_reader_t br = { .p = payload + 4u, .len = payload_len - 4u, .off = 0u };
        uint8_t upsert = 0u;
        const char *tname_raw = NULL;
        uint32_t tname_len = 0u, ncols = 0u;
        if (!br_u8(&br, &upsert) || !br_str_slice(&br, &tname_raw, &tname_len) ||
            !br_u32(&br, &ncols) || ncols == 0u || ncols > 64u) {
            return VX_ERR_CORRUPT;
        }

        char tname[256];
        if (tname_len >= sizeof(tname)) return VX_ERR_INVALID;
        memcpy(tname, tname_raw, tname_len);
        tname[tname_len] = '\0';

        uint32_t tidx = 0u;
        const vx_table_state_t *ts = vx_catalog_find_table_by_name(in_cat, tname, &tidx);
        if (!ts) return VX_ERR_SCHEMA;

        vx_val_t dense_row[64];
        memset(dense_row, 0, sizeof(dense_row));
        for (uint32_t c = 0u; c < ts->ncols; ++c) {
            dense_row[c].type    = ts->col_types[c];
            dense_row[c].is_null = true;
        }

        for (uint32_t i = 0u; i < ncols; ++i) {
            const char *cn = NULL; uint32_t cl = 0u; vx_val_t val;
            if (!br_str_slice(&br, &cn, &cl) || !br_val(&br, &val)) return VX_ERR_CORRUPT;
            uint32_t cidx = UINT32_MAX;
            for (uint32_t c = 0u; c < ts->ncols; ++c) {
                if (strlen(ts->col_names[c]) == cl && memcmp(ts->col_names[c], cn, cl) == 0) {
                    cidx = c;
                    break;
                }
            }
            if (cidx == UINT32_MAX) return VX_ERR_SCHEMA;
            if (val.is_null) {
                dense_row[cidx].is_null = true;
            } else {
                dense_row[cidx].is_null = false;
                if (ts->col_types[cidx] == VX_TYPE_F64 && val.type != VX_TYPE_F64) {
                    double df = 0.0;
                    if (!vx_val_to_f64(&val, &df)) return VX_ERR_SCHEMA;
                    dense_row[cidx].v.f64 = df;
                } else if (ts->col_types[cidx] == VX_TYPE_U64 && val.type == VX_TYPE_I64 && val.v.i64 >= 0) {
                    dense_row[cidx].v.u64 = (uint64_t)val.v.i64;
                } else if (ts->col_types[cidx] == VX_TYPE_I64 && val.type == VX_TYPE_U64 &&
                           val.v.u64 <= (uint64_t)INT64_MAX) {
                    dense_row[cidx].v.i64 = (int64_t)val.v.u64;
                } else if (ts->col_types[cidx] != val.type) {
                    return VX_ERR_SCHEMA;
                } else {
                    dense_row[cidx] = val;
                }
            }
        }
        return apply_insert_rows_cow(db, in_cat, tidx, dense_row, 1u, upsert != 0u,
                                     out_next_cat, out_table_bit, out_hot_added);
    }

    if ((op_type == VX_WAL_OP_QUERY || op_type == VX_WAL_OP_QUERY_PARAMS) &&
        memcmp(payload, "VXQ2", 4u) == 0) {
        buf_reader_t br = { .p = payload + 4u, .len = payload_len - 4u, .off = 0u };
        uint32_t np = 0u;
        if (!br_u32(&br, &np) || np > 1024u) return VX_ERR_CORRUPT;

        vx_arena_t *pa = vx_arena_create(8192u, 0u, 0u);
        if (!pa) return VX_ERR_OOM;

        vx_param_t *params = np ? (vx_param_t *)vx_arena_calloc(pa, np, sizeof(vx_param_t)) : NULL;
        if (np && !params) { vx_owner_release(&pa->hdr); return VX_ERR_OOM; }

        for (uint32_t i = 0u; i < np; ++i) {
            const char *pn = NULL; uint32_t pl = 0u; vx_val_t pv;
            if (!br_str_slice(&br, &pn, &pl) || !br_val(&br, &pv)) {
                vx_owner_release(&pa->hdr);
                return VX_ERR_CORRUPT;
            }
            char *pnc = (char *)vx_arena_alloc(pa, pl + 1u);
            if (!pnc) { vx_owner_release(&pa->hdr); return VX_ERR_OOM; }
            memcpy(pnc, pn, pl); pnc[pl] = '\0';
            params[i].name = pnc;
            params[i].val  = pv;
        }
        const char *qraw = NULL; uint32_t qlen = 0u;
        if (!br_str_slice(&br, &qraw, &qlen)) {
            vx_owner_release(&pa->hdr);
            return VX_ERR_CORRUPT;
        }
        char *qstr = (char *)vx_arena_alloc(pa, qlen + 1u);
        if (!qstr) { vx_owner_release(&pa->hdr); return VX_ERR_OOM; }
        memcpy(qstr, qraw, qlen); qstr[qlen] = '\0';

        vx_parsed_stmt_t ps;
        char ebuf[256];
        ebuf[0] = '\0';
        vx_status_t st = VX_OK;
        if (!vx_parser_parse_and_bind(in_cat, qstr, params, np, pa, &ps, ebuf, sizeof(ebuf))) {
            st = (strstr(ebuf, "out of memory") != NULL) ? VX_ERR_OOM : VX_ERR_INVALID;
        } else {
            st = apply_parsed_stmt_list_cow(db, in_cat, (const vx_ast_bound_stmt_t *)ps.ast,
                                            out_next_cat, out_table_bit, out_hot_added);
            vx_parsed_stmt_destroy(&ps);
        }
        vx_owner_release(&pa->hdr);
        return st;
    }

    return VX_ERR_INVALID;
}

static size_t estimate_put_reserve(uint32_t ncols, const vx_val_t *vals) {
    size_t est = 256u + (size_t)ncols * 16u;
    for (uint32_t i = 0u; i < ncols; ++i) {
        if (!vals[i].is_null && vals[i].type == VX_TYPE_STR && vals[i].v.str.len > VX_STR_INLINE_MAX) {
            est += (size_t)vals[i].v.str.len + 16u;
        }
    }
    return est;
}

vx_status_t vx_db_put_row(vx_db_t *db, vx_tx_t *opt_tx,
                          const char *table_name,
                          const char *const *col_names,
                          const vx_val_t *vals, uint32_t ncols,
                          bool upsert, bool wal_sync,
                          char *err_buf, size_t err_sz) {
    (void)wal_sync;
    if (!db || !table_name || !col_names || !vals || ncols == 0u || ncols > 64u) {
        vx_errf(err_buf, err_sz, "invalid arguments to vx_db_put_row");
        return VX_ERR_INVALID;
    }
    if (err_buf && err_sz) err_buf[0] = '\0';

    uint8_t *wal_buf = NULL;
    uint32_t wal_len = 0u;
    vx_status_t st = encode_put_wal(table_name, col_names, vals, ncols, upsert, &wal_buf, &wal_len);
    if (st != VX_OK) {
        vx_errf(err_buf, err_sz, "out of memory encoding row");
        return st;
    }

    if (opt_tx) {
        st = vx_tx_stage_op(opt_tx, VX_WAL_OP_PUT_ROW, wal_buf, wal_len);
        free(wal_buf);
        if (st != VX_OK) vx_errf(err_buf, err_sz, "put failed (status=%d)", (int)st);
        return st;
    }

    size_t reserved = estimate_put_reserve(ncols, vals);
    st = db->tx_ops.reserve_hot(db, reserved);
    if (st != VX_OK) {
        free(wal_buf);
        vx_errf(err_buf, err_sz, "memory limit exceeded");
        return st;
    }

    pthread_mutex_lock(&db->write_mu);
    vx_catalog_t *cur      = atomic_load_explicit(&db->published_cat, memory_order_relaxed);
    vx_catalog_t *next     = NULL;
    uint64_t      tbit     = 0ULL;
    size_t        hot_add  = 0u;

    st = vx_exec_apply_cow_mutation(db, cur, VX_WAL_OP_PUT_ROW, wal_buf, wal_len,
                                    &next, &tbit, &hot_add);
    if (st != VX_OK) {
        pthread_mutex_unlock(&db->write_mu);
        db->tx_ops.release_hot(db, reserved);
        free(wal_buf);
        vx_errf(err_buf, err_sz, (st == VX_ERR_UNIQUE) ? "unique constraint violation" :
                                 (st == VX_ERR_SCHEMA) ? "schema or table mismatch" :
                                 "put_row failed (status=%d)", (int)st);
        return st;
    }

    uint64_t next_lsn = db->lsn + 1ULL;
    st = vx_wal_mgr_append(db->wal, next_lsn, VX_WAL_OP_PUT_ROW, wal_buf, wal_len);
    free(wal_buf);
    if (st != VX_OK) {
        vx_owner_release(&next->hdr);
        pthread_mutex_unlock(&db->write_mu);
        db->tx_ops.release_hot(db, reserved);
        vx_errf(err_buf, err_sz, "WAL append failed");
        return st;
    }

    db->tx_ops.publish_ebr(db, &next->hdr, next_lsn, tbit);
    if (hot_add > reserved) {
        atomic_fetch_add_explicit(&db->flusher.hot_bytes, hot_add - reserved, memory_order_relaxed);
    } else if (reserved > hot_add) {
        db->tx_ops.release_hot(db, reserved - hot_add);
    }
    pthread_mutex_unlock(&db->write_mu);
    return VX_OK;
}

static size_t estimate_parsed_reserve(const vx_ast_bound_stmt_t *head) {
    size_t est = 128u;
    for (const vx_ast_bound_stmt_t *s = head; s; s = s->next) {
        if (s->kind == VX_STMT_INSERT) {
            est += (size_t)s->n_records * 256u;
        } else if (s->kind == VX_STMT_UPDATE) {
            est += 1024u;
        }
    }
    return est;
}

vx_status_t vx_exec_apply_parsed_dml_ddl(vx_db_t *db, vx_tx_t *opt_tx,
                                         const vx_parsed_stmt_t *p, bool wal_sync,
                                         char *err_buf, size_t err_sz) {
    (void)wal_sync;
    if (!db || !p || !p->ast) return VX_ERR_INVALID;
    /* Internal helper called via vx_db_query for parsed AST directly without query string */
    const vx_ast_bound_stmt_t *head = (const vx_ast_bound_stmt_t *)p->ast;
    size_t reserved = estimate_parsed_reserve(head);

    if (opt_tx) {
        vx_catalog_t *cur = (vx_catalog_t *)vx_tx_read_snapshot(opt_tx);
        vx_catalog_t *next = NULL;
        uint64_t tbit = 0ULL;
        size_t   ha   = 0u;
        vx_status_t st = apply_parsed_stmt_list_cow(db, cur, head, &next, &tbit, &ha);
        vx_owner_release(&cur->hdr);
        if (st == VX_OK) {
            vx_owner_release(&next->hdr);
        } else {
            vx_errf(err_buf, err_sz, "statement execution failed (%d)", (int)st);
        }
        return st;
    }

    vx_status_t st = db->tx_ops.reserve_hot(db, reserved);
    if (st != VX_OK) return st;

    pthread_mutex_lock(&db->write_mu);
    vx_catalog_t *cur  = atomic_load_explicit(&db->published_cat, memory_order_relaxed);
    vx_catalog_t *next = NULL;
    uint64_t      tbit = 0ULL;
    size_t        ha   = 0u;
    st = apply_parsed_stmt_list_cow(db, cur, head, &next, &tbit, &ha);
    if (st != VX_OK) {
        pthread_mutex_unlock(&db->write_mu);
        db->tx_ops.release_hot(db, reserved);
        vx_errf(err_buf, err_sz, "mutation/DDL failed (%d)", (int)st);
        return st;
    }

    uint64_t next_lsn = db->lsn + 1ULL;
    db->tx_ops.publish_ebr(db, &next->hdr, next_lsn, tbit);
    if (ha > reserved) {
        atomic_fetch_add_explicit(&db->flusher.hot_bytes, ha - reserved, memory_order_relaxed);
    } else if (reserved > ha) {
        db->tx_ops.release_hot(db, reserved - ha);
    }
    pthread_mutex_unlock(&db->write_mu);
    return VX_OK;
}

static int cmp_cstr_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

vx_status_t vx_exec_eval_meta(const vx_catalog_t *cat, const vx_parsed_stmt_t *p,
                              vx_result_t **out_res, char *err_buf, size_t err_sz) {
    if (!p || !out_res) return VX_ERR_INVALID;
    *out_res = NULL;
    const vx_ast_bound_stmt_t *bst = (const vx_ast_bound_stmt_t *)p->ast;

    if (p->kind == VX_STMT_META_TABLES) {
        uint32_t nt = cat ? cat->n_tables : 0u;
        const char **names = nt ? (const char **)malloc((size_t)nt * sizeof(char *)) : NULL;
        if (nt && !names) return VX_ERR_OOM;
        for (uint32_t i = 0u; i < nt; ++i) names[i] = cat->tables[i]->name;
        if (nt > 1u) qsort(names, nt, sizeof(char *), cmp_cstr_ptr);

        const char     *cols[1]  = { "table" };
        const vx_type_t types[1] = { VX_TYPE_STR };
        vx_result_cfg_t rcfg     = { .ncols = 1u, .col_names = cols, .col_types = types };
        void           *rgs      = NULL, *rls = NULL;
        vx_exec_ctx_t   ctx;
        memset(&ctx, 0, sizeof(ctx));
        vx_arena_t *a = vx_arena_create(4096u, 0u, 0u);
        if (!a) { free(names); return VX_ERR_OOM; }
        ctx.scratch = a;

        vx_sink_t sink = { .vtbl = &VX_SINK_RESULT, .plan_cfg = &rcfg };
        vx_status_t st = sink.vtbl->init_global(&sink, &ctx, &rgs);
        if (st == VX_OK) st = sink.vtbl->init_local(&sink, &ctx, rgs, &rls);
        if (st == VX_OK && nt > 0u) {
            vx_batch_t b;
            st = vx_batch_init(&b, 1u, types);
            if (st == VX_OK) {
                uint32_t done = 0u;
                while (done < nt && st == VX_OK) {
                    uint32_t take = (nt - done < VX_BATCH_CAP) ? (nt - done) : VX_BATCH_CAP;
                    vx_batch_reset(&b);
                    vx_strview_t *sv = (vx_strview_t *)vx_arena_alloc_aligned(a, take * sizeof(*sv), 64u);
                    vx_strpool_t *sp = (vx_strpool_t *)vx_arena_calloc(a, 1u, sizeof(*sp));
                    if (!sv || !sp) { st = VX_ERR_OOM; break; }
                    sp->ptrs = (const uint8_t **)vx_arena_alloc(a, take * sizeof(uint8_t *));
                    sp->lens = (int64_t *)vx_arena_alloc(a, take * sizeof(int64_t));
                    if (!sp->ptrs || !sp->lens) { st = VX_ERR_OOM; break; }
                    sp->cap = take;

                    for (uint32_t i = 0u; i < take; ++i) {
                        size_t sl = strlen(names[done + i]);
                        if (sl <= VX_STR_INLINE_MAX) {
                            sv[i] = vx_strview_inline((const uint8_t *)names[done + i], (int32_t)sl);
                        } else {
                            uint8_t *cp = (uint8_t *)vx_arena_alloc(a, sl);
                            if (!cp) { st = VX_ERR_OOM; break; }
                            memcpy(cp, names[done + i], sl);
                            uint32_t bi = sp->nbufs++;
                            sp->ptrs[bi] = cp;
                            sp->lens[bi] = (int64_t)sl;
                            memset(&sv[i], 0, sizeof(sv[i]));
                            sv[i].out.len     = (int32_t)sl;
                            memcpy(sv[i].out.prefix, cp, 4u);
                            sv[i].out.buf_idx = (int32_t)bi;
                        }
                    }
                    if (st == VX_OK) {
                        b.ncols              = 1u;
                        b.sel.count          = take;
                        b.sel.is_identity    = true;
                        for (uint32_t i = 0u; i < take; ++i) b.sel.idx[i] = i;
                        b.cols[0].type       = VX_TYPE_STR;
                        b.cols[0].kind       = VX_VEC_FLAT;
                        b.cols[0].phys_len   = take;
                        b.cols[0].data       = sv;
                        b.cols[0].strpool    = sp;
                        b.cols[0].owner      = vx_owner_retain(&a->hdr);
                        if (sink.vtbl->sink(&sink, &ctx, rgs, rls, &b) != VX_OP_NEED_MORE_INPUT) {
                            st = VX_ERR_OOM;
                        }
                    }
                    done += take;
                }
                vx_batch_destroy(&b);
            }
        }
        if (st == VX_OK) {
            sink.vtbl->combine(&sink, &ctx, rgs, rls);
            sink.vtbl->finalize(&sink, &ctx, rgs);
            *out_res = vx_result_sink_take(rgs);
            if (!*out_res) st = VX_ERR_OOM;
        }
        if (rls) sink.vtbl->destroy_local(rls);
        if (st != VX_OK && rgs) sink.vtbl->destroy_global(rgs);
        vx_owner_release(&a->hdr);
        free(names);
        return st;
    }

    if (p->kind == VX_STMT_META_SCHEMA) {
        buf_writer_t bw = { 0 };
        const char *target = bst ? bst->schema_table : NULL;
        bool        found  = false;
        uint32_t    nt     = cat ? cat->n_tables : 0u;

        for (uint32_t i = 0u; i < nt; ++i) {
            const vx_table_state_t *ts = cat->tables[i];
            if (target && strcmp(ts->name, target) != 0) continue;
            found = true;
            char line[512];
            snprintf(line, sizeof(line), "%stable %s {\n", bw.len > 0u ? "\n" : "", ts->name);
            if (!bw_write(&bw, line, strlen(line))) { free(bw.data); return VX_ERR_OOM; }
            for (uint32_t c = 0u; c < ts->ncols; ++c) {
                const char *key_s = (ts->pk_col_idx == c) ? " key" : "";
                const char *comma = (c + 1u < ts->ncols) ? "," : "";
                if (ts->col_fks && ts->col_fks[c].has_fk) {
                    snprintf(line, sizeof(line), "  %s: %s%s -> %s.%s%s\n",
                             ts->col_names[c], vx_type_name(ts->col_types[c]), key_s,
                             ts->col_fks[c].fk_table, ts->col_fks[c].fk_col, comma);
                } else {
                    snprintf(line, sizeof(line), "  %s: %s%s%s\n",
                             ts->col_names[c], vx_type_name(ts->col_types[c]), key_s, comma);
                }
                if (!bw_write(&bw, line, strlen(line))) { free(bw.data); return VX_ERR_OOM; }
            }
            if (!bw_write(&bw, "}\n", 2u)) { free(bw.data); return VX_ERR_OOM; }
            for (uint32_t ix = 0u; ix < ts->n_indexes; ++ix) {
                const vx_man_index_def_t *id = &ts->indexes[ix];
                snprintf(line, sizeof(line), "%s %s(",
                         (id->flags & VX_IDX_FLAG_UNIQUE) ? "unique" : "index", ts->name);
                if (!bw_write(&bw, line, strlen(line))) { free(bw.data); return VX_ERR_OOM; }
                for (uint32_t k = 0u; k < id->ncols; ++k) {
                    const char *cn = ts->col_names[id->col_ids[k]];
                    if (!bw_write(&bw, cn, strlen(cn)) ||
                        (k + 1u < id->ncols && !bw_write(&bw, ", ", 2u))) {
                        free(bw.data);
                        return VX_ERR_OOM;
                    }
                }
                if (!bw_write(&bw, ")\n", 2u)) { free(bw.data); return VX_ERR_OOM; }
            }
        }
        if (target && !found) {
            free(bw.data);
            vx_errf(err_buf, err_sz, "unknown table '%s'", target);
            return VX_ERR_SCHEMA;
        }
        if (!bw_u8(&bw, '\0')) { free(bw.data); return VX_ERR_OOM; }
        *out_res = vx_result_create_single_str("schema", (const char *)bw.data);
        free(bw.data);
        return *out_res ? VX_OK : VX_ERR_OOM;
    }

    return VX_ERR_INVALID;
}

static uint64_t collect_lplan_read_mask(const vx_lplan_t *lp) {
    if (!lp) return 0ULL;
    uint64_t mask = 0ULL;
    if (lp->kind == VX_LOP_SCAN && lp->node_cfg) {
        const vx_lscan_cfg_t *sc = (const vx_lscan_cfg_t *)lp->node_cfg;
        mask |= 1ULL << (sc->table_id & 63u);
    }
    mask |= collect_lplan_read_mask(lp->left);
    mask |= collect_lplan_read_mask(lp->right);
    return mask;
}

vx_status_t vx_db_query(vx_db_t *db, vx_tx_t *opt_tx,
                        const char *query,
                        const vx_param_t *params, uint32_t nparams,
                        bool wal_sync,
                        vx_result_t **out_res,
                        char *err_buf, size_t err_sz) {
    (void)wal_sync;
    if (!db || !query || !out_res) {
        vx_errf(err_buf, err_sz, "invalid arguments to vx_db_query");
        return VX_ERR_INVALID;
    }
    *out_res = NULL;
    if (err_buf && err_sz) err_buf[0] = '\0';

    /* Step 1: Acquire consistent catalog snapshot for parse & bind */
    vx_catalog_t *snap_cat = NULL;
    if (opt_tx) {
        snap_cat = (vx_catalog_t *)vx_tx_read_snapshot(opt_tx);
    } else {
        snap_cat = vx_db_acquire_catalog(db);
    }
    if (!snap_cat) return VX_ERR_OOM;

    vx_arena_t *parse_arena = vx_arena_create(8192u, 0u, 0u);
    if (!parse_arena) {
        vx_owner_release(&snap_cat->hdr);
        return VX_ERR_OOM;
    }

    vx_parsed_stmt_t ps;
    if (!vx_parser_parse_and_bind(snap_cat, query, params, nparams, parse_arena,
                                  &ps, err_buf, err_sz)) {
        vx_status_t bst = (strstr(err_buf ? err_buf : "", "out of memory") != NULL)
                              ? VX_ERR_OOM : VX_ERR_INVALID;
        vx_owner_release(&parse_arena->hdr);
        vx_owner_release(&snap_cat->hdr);
        return bst;
    }

    vx_status_t st = VX_OK;
    const vx_ast_bound_stmt_t *head = (const vx_ast_bound_stmt_t *)ps.ast;
    bool has_dml_ddl = false;
    for (const vx_ast_bound_stmt_t *s = head; s; s = s->next) {
        if (s->kind != VX_STMT_QUERY && s->kind != VX_STMT_META_TABLES &&
            s->kind != VX_STMT_META_SCHEMA) {
            has_dml_ddl = true;
            break;
        }
    }

    if (has_dml_ddl && !ps.explain) {
        /* Execute all DML/DDL statements atomically to WAL + EBR */
        uint8_t *wal_buf = NULL;
        uint32_t wal_len = 0u;
        st = encode_query_wal(query, params, nparams, &wal_buf, &wal_len);
        if (st == VX_OK) {
            if (opt_tx) {
                st = vx_tx_stage_op(opt_tx, VX_WAL_OP_QUERY, wal_buf, wal_len);
            } else {
                size_t reserved = estimate_parsed_reserve(head);
                st = db->tx_ops.reserve_hot(db, reserved);
                if (st == VX_OK) {
                    pthread_mutex_lock(&db->write_mu);
                    vx_catalog_t *cur  = atomic_load_explicit(&db->published_cat, memory_order_relaxed);
                    vx_catalog_t *next = NULL;
                    uint64_t      tbit = 0ULL;
                    size_t        ha   = 0u;
                    st = vx_exec_apply_cow_mutation(db, cur, VX_WAL_OP_QUERY, wal_buf, wal_len,
                                                    &next, &tbit, &ha);
                    if (st == VX_OK) {
                        uint64_t next_lsn = db->lsn + 1ULL;
                        st = vx_wal_mgr_append(db->wal, next_lsn, VX_WAL_OP_QUERY, wal_buf, wal_len);
                        if (st == VX_OK) {
                            db->tx_ops.publish_ebr(db, &next->hdr, next_lsn, tbit);
                            if (ha > reserved) {
                                atomic_fetch_add_explicit(&db->flusher.hot_bytes, ha - reserved,
                                                          memory_order_relaxed);
                            } else if (reserved > ha) {
                                db->tx_ops.release_hot(db, reserved - ha);
                            }
                        } else {
                            vx_owner_release(&next->hdr);
                            db->tx_ops.release_hot(db, reserved);
                        }
                    } else {
                        db->tx_ops.release_hot(db, reserved);
                    }
                    pthread_mutex_unlock(&db->write_mu);
                }
            }
            free(wal_buf);
        }
        if (st != VX_OK) {
            vx_errf(err_buf, err_sz,
                    (st == VX_ERR_UNIQUE) ? "unique constraint violation" :
                    (st == VX_ERR_MEMLIM) ? "memory limit exceeded" :
                    (st == VX_ERR_OOM)    ? "out of memory" :
                                            "mutation/DDL failed (%d)", (int)st);
        } else if (ps.kind != VX_STMT_QUERY) {
            *out_res = vx_result_create_empty();
            if (!*out_res) st = VX_ERR_OOM;
        } else {
            /* Refresh catalog after leading DML/DDL before executing trailing query */
            vx_owner_release(&snap_cat->hdr);
            snap_cat = opt_tx ? (vx_catalog_t *)vx_tx_read_snapshot(opt_tx)
                              : vx_db_acquire_catalog(db);
            if (!snap_cat) st = VX_ERR_OOM;
        }
    }

    if (st == VX_OK && *out_res == NULL) {
        if (ps.kind == VX_STMT_META_TABLES || ps.kind == VX_STMT_META_SCHEMA) {
            st = vx_exec_eval_meta(snap_cat, &ps, out_res, err_buf, err_sz);
        } else if (ps.kind == VX_STMT_QUERY) {
            if (opt_tx) {
                uint64_t rmask = collect_lplan_read_mask((const vx_lplan_t *)ps.lplan);
                vx_catalog_t *tx_snap = (vx_catalog_t *)vx_tx_get_read_catalog(opt_tx, rmask);
                if (!tx_snap) {
                    st = VX_ERR_OOM;
                } else {
                    st = execute_query_plan(db, tx_snap, &ps, out_res, err_buf, err_sz);
                    vx_owner_release(&tx_snap->hdr);
                }
            } else {
                st = execute_query_plan(db, snap_cat, &ps, out_res, err_buf, err_sz);
            }
        } else if (ps.explain) {
            *out_res = vx_result_create_single_str("plan", "DDL/DML Statement\n");
            st       = *out_res ? VX_OK : VX_ERR_OOM;
        }
    }

    vx_parsed_stmt_destroy(&ps);
    vx_owner_release(&parse_arena->hdr);
    vx_owner_release(&snap_cat->hdr);
    return st;
}
