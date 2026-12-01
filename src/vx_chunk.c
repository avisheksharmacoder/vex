#include "vx_chunk.h"
#include "vx_alloc.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct vx_hot_chunk_wrap {
    vx_chunk_t    pub;      /* MUST be at offset 0 for (vx_chunk_t *) / vx_owner_t */
    uint32_t      cap_rows;
    vx_strpool_t *pools;    /* array[ncols] when any VX_TYPE_STR column exists */
} vx_hot_chunk_wrap_t;

static size_t vx_col_elem_size(vx_type_t t) {
    switch (t) {
    case VX_TYPE_BOOL: return sizeof(uint8_t);
    case VX_TYPE_I64:  return sizeof(int64_t);
    case VX_TYPE_U64:  return sizeof(uint64_t);
    case VX_TYPE_F64:  return sizeof(double);
    case VX_TYPE_STR:  return sizeof(vx_strview_t);
    }
    return 8u;
}

static size_t vx_align64(size_t n) {
    return (n + 63u) & ~(size_t)63u;
}

static void vx_hot_chunk_destroy(vx_owner_t *owner) {
    vx_hot_chunk_wrap_t *w = (vx_hot_chunk_wrap_t *)owner;
    if (!w) return;

    if (w->pub.cols) {
        for (uint32_t c = 0; c < w->pub.ncols; ++c) {
            vx_free((void *)(uintptr_t)w->pub.cols[c].data);
            vx_free((void *)(uintptr_t)w->pub.cols[c].validity);
            if (w->pools && w->pub.cols[c].type == VX_TYPE_STR) {
                vx_strpool_destroy(&w->pools[c]);
            }
        }
        vx_free(w->pub.cols);
    }
    vx_free(w->pools);
    if (w->pub.backing) vx_owner_release(w->pub.backing);
    vx_free(w);
}

static uint32_t vx_str_prefix_u32(const uint8_t *p, int32_t len, uint8_t out4[4]) {
    memset(out4, 0, 4u);
    if (p && len > 0) {
        size_t n = (len < 4) ? (size_t)len : 4u;
        memcpy(out4, p, n);
    }
    return 0u;
}

static void vx_zone_update_val(vx_col_chunk_t *cc, const vx_val_t *v) {
    if (v->is_null) {
        cc->zone.null_count++;
        return;
    }

    if (cc->type == VX_TYPE_F64 && isnan(v->v.f64)) {
        return;
    }

    if (!cc->zone.has_bounds) {
        cc->zone.has_bounds = 1u;
        switch (cc->type) {
        case VX_TYPE_I64:
            cc->zone.min_val.i64 = v->v.i64;
            cc->zone.max_val.i64 = v->v.i64;
            break;
        case VX_TYPE_U64:
            cc->zone.min_val.u64 = v->v.u64;
            cc->zone.max_val.u64 = v->v.u64;
            break;
        case VX_TYPE_F64:
            cc->zone.min_val.f64 = (v->v.f64 == 0.0) ? 0.0 : v->v.f64;
            cc->zone.max_val.f64 = cc->zone.min_val.f64;
            break;
        case VX_TYPE_BOOL:
            cc->zone.min_val.u64 = v->v.b ? 1ULL : 0ULL;
            cc->zone.max_val.u64 = cc->zone.min_val.u64;
            break;
        case VX_TYPE_STR: {
            uint8_t p4[4];
            vx_str_prefix_u32((const uint8_t *)v->v.str.ptr, v->v.str.len, p4);
            memcpy(cc->zone.min_val.str4, p4, 4u);
            memcpy(cc->zone.max_val.str4, p4, 4u);
            break;
        }
        }
        return;
    }

    switch (cc->type) {
    case VX_TYPE_I64:
        if (v->v.i64 < cc->zone.min_val.i64) cc->zone.min_val.i64 = v->v.i64;
        if (v->v.i64 > cc->zone.max_val.i64) cc->zone.max_val.i64 = v->v.i64;
        break;
    case VX_TYPE_U64:
        if (v->v.u64 < cc->zone.min_val.u64) cc->zone.min_val.u64 = v->v.u64;
        if (v->v.u64 > cc->zone.max_val.u64) cc->zone.max_val.u64 = v->v.u64;
        break;
    case VX_TYPE_F64: {
        double fv = (v->v.f64 == 0.0) ? 0.0 : v->v.f64;
        if (fv < cc->zone.min_val.f64) cc->zone.min_val.f64 = fv;
        if (fv > cc->zone.max_val.f64) cc->zone.max_val.f64 = fv;
        break;
    }
    case VX_TYPE_BOOL: {
        uint64_t bv = v->v.b ? 1ULL : 0ULL;
        if (bv < cc->zone.min_val.u64) cc->zone.min_val.u64 = bv;
        if (bv > cc->zone.max_val.u64) cc->zone.max_val.u64 = bv;
        break;
    }
    case VX_TYPE_STR: {
        uint8_t p4[4];
        vx_str_prefix_u32((const uint8_t *)v->v.str.ptr, v->v.str.len, p4);
        if (memcmp(p4, cc->zone.min_val.str4, 4u) < 0) memcpy(cc->zone.min_val.str4, p4, 4u);
        if (memcmp(p4, cc->zone.max_val.str4, 4u) > 0) memcpy(cc->zone.max_val.str4, p4, 4u);
        break;
    }
    }
}

size_t vx_chunk_hot_bytes_estimate(const vx_chunk_t *ch) {
    if (!ch) return 0u;
    size_t bytes = sizeof(vx_hot_chunk_wrap_t) + (size_t)ch->ncols * sizeof(vx_col_chunk_t);
    size_t vwords = ((size_t)ch->nrows + 63u) >> 6;
    for (uint32_t c = 0; c < ch->ncols; ++c) {
        const vx_col_chunk_t *cc = &ch->cols[c];
        bytes += (size_t)ch->nrows * vx_col_elem_size(cc->type);
        if (cc->has_nulls) bytes += vwords * sizeof(uint64_t);
        if (cc->type == VX_TYPE_STR && cc->strpool) {
            for (uint32_t b = 0; b < cc->strpool->nbufs; ++b) {
                if (cc->strpool->lens[b] > 0) bytes += (size_t)cc->strpool->lens[b];
            }
        }
    }
    return bytes;
}

vx_status_t vx_chunk_cow_append_rows(const vx_chunk_t *src, uint64_t chunk_id,
                                     uint64_t row_id_base, uint32_t ncols,
                                     const vx_type_t *col_types,
                                     const vx_val_t *rows_vals, uint32_t n_new_rows,
                                     vx_chunk_t **out_chunk, size_t *out_hot_bytes) {
    if (!col_types || !rows_vals || n_new_rows == 0u || !out_chunk) return VX_ERR_INVALID;
    if (ncols == 0u) return VX_ERR_INVALID;
    *out_chunk = NULL;
    if (out_hot_bytes) *out_hot_bytes = 0u;

    uint32_t src_rows = src ? src->nrows : 0u;
    if (src && src->ncols != ncols) return VX_ERR_INVALID;
    if ((uint64_t)src_rows + (uint64_t)n_new_rows > (uint64_t)VX_BATCH_CAP) {
        return VX_ERR_INVALID;
    }
    uint32_t dst_rows = src_rows + n_new_rows;

    vx_hot_chunk_wrap_t *w = (vx_hot_chunk_wrap_t *)calloc(1u, sizeof(*w));
    if (!w) return VX_ERR_OOM;
    vx_owner_init(&w->pub.hdr, VX_OWN_CHUNK, vx_hot_chunk_destroy);
    w->pub.chunk_id    = chunk_id;
    w->pub.row_id_base = row_id_base;
    w->pub.nrows       = dst_rows;
    w->pub.ncols       = ncols;
    w->pub.tier        = VX_TIER_HOT_RAM;
    w->cap_rows        = dst_rows;

    w->pub.cols = (vx_col_chunk_t *)calloc(ncols, sizeof(vx_col_chunk_t));
    if (!w->pub.cols) {
        vx_owner_release(&w->pub.hdr);
        return VX_ERR_OOM;
    }

    bool has_str = false;
    for (uint32_t c = 0; c < ncols; ++c) {
        if (col_types[c] == VX_TYPE_STR) {
            has_str = true;
            break;
        }
    }
    if (has_str) {
        w->pools = (vx_strpool_t *)calloc(ncols, sizeof(vx_strpool_t));
        if (!w->pools) {
            vx_owner_release(&w->pub.hdr);
            return VX_ERR_OOM;
        }
    }

    size_t dst_vwords = ((size_t)dst_rows + 63u) >> 6;
    size_t src_vwords = ((size_t)src_rows + 63u) >> 6;
    if (dst_vwords == 0u) dst_vwords = 1u;

    for (uint32_t c = 0; c < ncols; ++c) {
        vx_col_chunk_t *dc = &w->pub.cols[c];
        dc->type           = col_types[c];
        dc->encoding       = VX_ENC_PLAIN;

        size_t esz    = vx_col_elem_size(dc->type);
        size_t dbytes = vx_align64((size_t)dst_rows * esz);
        if (dbytes < 64u) dbytes = 64u;
        void *dptr = vx_aligned_alloc64(dbytes);
        if (!dptr) {
            vx_owner_release(&w->pub.hdr);
            return VX_ERR_OOM;
        }
        memset(dptr, 0, dbytes);
        dc->data = dptr;

        bool need_nulls = (src && src->cols[c].has_nulls);
        if (!need_nulls) {
            for (uint32_t r = 0; r < n_new_rows; ++r) {
                if (rows_vals[(size_t)r * ncols + c].is_null) {
                    need_nulls = true;
                    break;
                }
            }
        }

        uint64_t *vptr = NULL;
        if (need_nulls) {
            size_t vbytes = vx_align64(dst_vwords * sizeof(uint64_t));
            if (vbytes < 64u) vbytes = 64u;
            vptr = (uint64_t *)vx_aligned_alloc64(vbytes);
            if (!vptr) {
                vx_owner_release(&w->pub.hdr);
                return VX_ERR_OOM;
            }
            memset(vptr, 0, vbytes);
            if (src && src->cols[c].has_nulls && src->cols[c].validity) {
                memcpy(vptr, src->cols[c].validity, src_vwords * sizeof(uint64_t));
            } else if (src_rows > 0u) {
                for (uint32_t r = 0; r < src_rows; ++r) {
                    vptr[r >> 6] |= (1ULL << (r & 63u));
                }
            }
            dc->has_nulls = 1u;
            dc->validity  = vptr;
        }

        if (dc->type == VX_TYPE_STR) {
            if (vx_strpool_init(&w->pools[c], 4u) != VX_OK) {
                vx_owner_release(&w->pub.hdr);
                return VX_ERR_OOM;
            }
            dc->strpool = &w->pools[c];
        }

        if (src && src_rows > 0u) {
            const vx_col_chunk_t *sc = &src->cols[c];
            dc->zone = sc->zone;
            if (dc->type != VX_TYPE_STR) {
                memcpy(dptr, sc->data, (size_t)src_rows * esz);
            } else {
                const vx_strview_t *ssv = (const vx_strview_t *)sc->data;
                vx_strview_t       *dsv = (vx_strview_t *)dptr;
                for (uint32_t r = 0; r < src_rows; ++r) {
                    if (sc->has_nulls && sc->validity &&
                        ((sc->validity[r >> 6] >> (r & 63u)) & 1ULL) == 0ULL) {
                        continue;
                    }
                    const uint8_t *sp = vx_strview_ptr(&ssv[r], sc->strpool);
                    if (vx_strpool_append(dc->strpool, sp, ssv[r].inl.len, &dsv[r]) != VX_OK) {
                        vx_owner_release(&w->pub.hdr);
                        return VX_ERR_OOM;
                    }
                }
            }
        }

        /* Append new rows */
        for (uint32_t nr = 0; nr < n_new_rows; ++nr) {
            uint32_t        dr  = src_rows + nr;
            const vx_val_t *val = &rows_vals[(size_t)nr * ncols + c];

            vx_zone_update_val(dc, val);
            if (val->is_null) continue;
            if (vptr) vptr[dr >> 6] |= (1ULL << (dr & 63u));

            switch (dc->type) {
            case VX_TYPE_I64:
                ((int64_t *)dptr)[dr] = val->v.i64;
                break;
            case VX_TYPE_U64:
                ((uint64_t *)dptr)[dr] = val->v.u64;
                break;
            case VX_TYPE_F64:
                ((double *)dptr)[dr] = val->v.f64;
                break;
            case VX_TYPE_BOOL:
                ((uint8_t *)dptr)[dr] = val->v.b ? 1u : 0u;
                break;
            case VX_TYPE_STR: {
                vx_strview_t *dsv = (vx_strview_t *)dptr;
                if (vx_strpool_append(dc->strpool, (const uint8_t *)val->v.str.ptr,
                                      val->v.str.len, &dsv[dr]) != VX_OK) {
                    vx_owner_release(&w->pub.hdr);
                    return VX_ERR_OOM;
                }
                break;
            }
            }
        }
    }

    if (out_hot_bytes) *out_hot_bytes = vx_chunk_hot_bytes_estimate(&w->pub);
    *out_chunk = &w->pub;
    return VX_OK;
}

vx_status_t vx_chunk_cow_append_row(const vx_chunk_t *src, uint64_t chunk_id,
                                    uint64_t row_id_base, uint32_t ncols,
                                    const vx_type_t *col_types, const vx_val_t *vals,
                                    vx_chunk_t **out_chunk, size_t *out_hot_bytes) {
    return vx_chunk_cow_append_rows(src, chunk_id, row_id_base, ncols, col_types,
                                    vals, 1u, out_chunk, out_hot_bytes);
}
