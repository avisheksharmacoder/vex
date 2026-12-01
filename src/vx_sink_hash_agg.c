#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "vx_platform_win32.h"
#include "vx_alloc.h"
#include "vx_hash_agg.h"

#define VX_HAGG_NULL_HASH     0x243f6a8885a308d3ULL
#define VX_HAGG_CANON_NAN_U64 0x7ff8000000000000ULL
#define VX_HAGG_LOCAL_MIN     (256u * 1024u)
#define VX_HAGG_LOCAL_MAX     (4u * 1024u * 1024u)
#define VX_HAGG_SPILL_IOBUF   (16u * 1024u)

/* ============================================================================
 * 1. Spill Temp File, Vector Access & SQL-Compliant Key Hashing / Equality
 * ============================================================================ */
static inline int vx_ha_fseek64(FILE *fp, int64_t off, int whence) {
#if defined(_WIN32)
    return _fseeki64(fp, off, whence);
#else
    return fseeko(fp, (off_t)off, whence);
#endif
}

static FILE *vx_ha_open_tmp(const char *spill_dir) {
#if !defined(_WIN32)
    const char *dir = (spill_dir && spill_dir[0]) ? spill_dir : "/tmp";
    char        tmpl[512];
    int         n = snprintf(tmpl, sizeof(tmpl), "%s/vex_hagg_XXXXXX", dir);
    if (n <= 0 || (size_t)n >= sizeof(tmpl)) return NULL;

    int fd = mkstemp(tmpl);
    if (fd < 0) return NULL;
    (void)unlink(tmpl); /* OS reclaims automatically on close or SIGKILL */

    FILE *fp = fdopen(fd, "w+b");
    if (!fp) {
        close(fd);
        return NULL;
    }
    (void)setvbuf(fp, NULL, _IOFBF, VX_HAGG_SPILL_IOBUF);
    return fp;
#else
    char        dir_buf[PATH_MAX];
    const char *dir = spill_dir;
    if (!dir || !dir[0]) {
        DWORD dn = GetTempPathA((DWORD)sizeof(dir_buf), dir_buf);
        if (dn == 0 || dn >= sizeof(dir_buf)) {
            FILE *fp = tmpfile();
            if (fp) (void)setvbuf(fp, NULL, _IOFBF, VX_HAGG_SPILL_IOBUF);
            return fp;
        }
        dir = dir_buf;
    }
    size_t dlen    = strlen(dir);
    bool   has_sep = (dlen > 0u && (dir[dlen - 1u] == '\\' || dir[dlen - 1u] == '/'));
    char   tmpl[PATH_MAX];
    int    n = snprintf(tmpl, sizeof(tmpl), has_sep ? "%svxhaggXXXXXX" : "%s\\vxhaggXXXXXX", dir);
    if (n <= 0 || (size_t)n >= sizeof(tmpl) || _mktemp_s(tmpl, sizeof(tmpl)) != 0) return NULL;

    int fd = vx_win32_open(tmpl, _O_RDWR | _O_CREAT | _O_EXCL | _O_TEMPORARY,
                           _S_IREAD | _S_IWRITE);
    if (fd < 0) return NULL;
    FILE *fp = _fdopen(fd, "w+b");
    if (!fp) {
        close(fd);
        return NULL;
    }
    (void)setvbuf(fp, NULL, _IOFBF, VX_HAGG_SPILL_IOBUF);
    return fp;
#endif
}

static inline bool vx_ha_vec_valid(const vx_vec_t *v, uint32_t r) {
    if (!v->has_nulls || !v->validity) return true;
    uint32_t idx = (v->kind == VX_VEC_CONST) ? 0u : r;
    return ((v->validity[idx >> 6] >> (idx & 63u)) & 1ULL) != 0ULL;
}

static inline uint32_t vx_ha_vec_vidx(const vx_vec_t *v, uint32_t r) {
    if (v->kind == VX_VEC_CONST) return 0u;
    if (v->kind == VX_VEC_DICT)  return ((const uint32_t *)v->data)[r];
    return r;
}

static inline const void *vx_ha_vec_base(const vx_vec_t *v) {
    return (v->kind == VX_VEC_DICT) ? v->dict_vals : v->data;
}

static inline uint64_t vx_ha_mix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static inline uint64_t vx_ha_hash_combine(uint64_t h, uint64_t k) {
    return vx_ha_mix64(h ^ (k + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2)));
}

static inline uint64_t vx_ha_hash_bytes(const uint8_t *p, int32_t len) {
    uint64_t h = 14695981039346656037ULL ^ (uint64_t)(uint32_t)len;
    for (int32_t i = 0; i < len; ++i) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return vx_ha_mix64(h);
}

/* Normalizes -0.0 -> +0.0 and any NaN -> canonical qNaN for consistent GROUP BY keys. */
static inline uint64_t vx_ha_canon_f64_bits(double d) {
    if (isnan(d)) return VX_HAGG_CANON_NAN_U64;
    if (d == 0.0) return 0ULL;
    uint64_t bits = 0ULL;
    memcpy(&bits, &d, sizeof(bits));
    return bits;
}

static inline double vx_ha_canon_f64(double d) {
    uint64_t bits = vx_ha_canon_f64_bits(d);
    double   out  = 0.0;
    memcpy(&out, &bits, sizeof(out));
    return out;
}

static inline double vx_ha_f64_min(double a, double b) {
    if (isnan(a) || isnan(b)) return (double)NAN;
    if (a < b) return a;
    if (b < a) return b;
    return signbit(a) ? a : b;
}

static inline double vx_ha_f64_max(double a, double b) {
    if (isnan(a) || isnan(b)) return (double)NAN;
    if (a > b) return a;
    if (b > a) return b;
    return signbit(a) ? b : a;
}

/* Neumaier compensated addition; guards non-finite operands against Inf - Inf = NaN. */
static inline void vx_ha_f64_neumaier_add(double *sum, double *comp, double x) {
    if (!isfinite(*sum) || !isfinite(x)) {
        *sum += x;
        *comp = 0.0;
        return;
    }
    double t = *sum + x;
    if (!isfinite(t)) {
        *sum  = t;
        *comp = 0.0;
        return;
    }
    if (fabs(*sum) >= fabs(x)) {
        *comp += (*sum - t) + x;
    } else {
        *comp += (x - t) + *sum;
    }
    *sum = t;
}

static uint64_t vx_ha_hash_key_vals(const vx_key_val_t *kv, const vx_type_t *types,
                                    uint32_t n_keys, const vx_strpool_t *const *pools) {
    uint64_t h = 0x517cc1b727220a95ULL;
    for (uint32_t k = 0; k < n_keys; ++k) {
        uint64_t kh = VX_HAGG_NULL_HASH;
        if (!kv[k].is_null) {
            switch (types[k]) {
            case VX_TYPE_BOOL: kh = vx_ha_mix64(kv[k].v.b ? 1ULL : 0ULL); break;
            case VX_TYPE_I64:  kh = vx_ha_mix64((uint64_t)kv[k].v.i64); break;
            case VX_TYPE_U64:  kh = vx_ha_mix64(kv[k].v.u64); break;
            case VX_TYPE_F64:  kh = vx_ha_mix64(vx_ha_canon_f64_bits(kv[k].v.f64)); break;
            case VX_TYPE_STR: {
                const vx_strpool_t *pl = pools ? pools[k] : NULL;
                const uint8_t      *p  = vx_strview_ptr(&kv[k].v.sv, pl);
                kh = vx_ha_hash_bytes(p, kv[k].v.sv.inl.len);
                break;
            }
            }
        }
        h = vx_ha_hash_combine(h, kh);
    }
    return h;
}

/* SQL GROUP BY equality: NULL == NULL, -0.0 == +0.0, NaN == NaN. */
static bool vx_ha_keys_eq(const vx_key_val_t *a, const vx_strpool_t *pa,
                          const vx_key_val_t *b, const vx_strpool_t *const *pbs,
                          const vx_type_t *types, uint32_t n_keys) {
    for (uint32_t k = 0; k < n_keys; ++k) {
        if (a[k].is_null != b[k].is_null) return false;
        if (a[k].is_null) continue;
        switch (types[k]) {
        case VX_TYPE_BOOL: if ((a[k].v.b != 0) != (b[k].v.b != 0)) return false; break;
        case VX_TYPE_I64:  if (a[k].v.i64 != b[k].v.i64) return false; break;
        case VX_TYPE_U64:  if (a[k].v.u64 != b[k].v.u64) return false; break;
        case VX_TYPE_F64:
            if (vx_ha_canon_f64_bits(a[k].v.f64) != vx_ha_canon_f64_bits(b[k].v.f64)) return false;
            break;
        case VX_TYPE_STR: {
            const vx_strpool_t *pb = pbs ? pbs[k] : NULL;
            if (!vx_strview_eq(a[k].v.sv, pa, b[k].v.sv, pb)) return false;
            break;
        }
        }
    }
    return true;
}

/* ============================================================================
 * 2. Associative Partial Aggregate Update & Merge Primitives
 * ============================================================================ */
static vx_status_t vx_ha_intern_sv(vx_strpool_t *dst_pool, vx_strview_t src_sv,
                                   const vx_strpool_t *src_pool, vx_strview_t *out_sv,
                                   size_t *io_mem) {
    if (vx_strview_is_inline(src_sv)) {
        *out_sv = src_sv;
        return VX_OK;
    }
    const uint8_t *bytes = vx_strview_ptr(&src_sv, src_pool);
    vx_status_t    st    = vx_strpool_append(dst_pool, bytes, src_sv.inl.len, out_sv);
    if (st == VX_OK && io_mem) *io_mem += (size_t)src_sv.inl.len;
    return st;
}

static vx_status_t vx_ha_merge_agg_one(vx_agg_val_t *dst, const vx_agg_val_t *src,
                                       vx_agg_kind_t kind, vx_type_t out_type,
                                       vx_strpool_t *dst_pool, const vx_strpool_t *src_pool,
                                       size_t *io_mem) {
    if (src->count == 0ULL) return VX_OK;

    if (kind == VX_AGG_COUNT_STAR || kind == VX_AGG_COUNT) {
        dst->count += src->count;
        return VX_OK;
    }

    if (kind == VX_AGG_SUM || kind == VX_AGG_AVG) {
        if (dst->count == 0ULL) {
            *dst = *src;
            return VX_OK;
        }
        dst->count += src->count;
        if (kind == VX_AGG_AVG || out_type == VX_TYPE_F64) {
            vx_ha_f64_neumaier_add(&dst->v.f64_sum.sum, &dst->v.f64_sum.comp,
                                   src->v.f64_sum.sum);
            if (isfinite(dst->v.f64_sum.sum)) {
                vx_ha_f64_neumaier_add(&dst->v.f64_sum.sum, &dst->v.f64_sum.comp,
                                       src->v.f64_sum.comp);
            }
        } else if (out_type == VX_TYPE_I64) {
            dst->v.i64 = (int64_t)((uint64_t)dst->v.i64 + (uint64_t)src->v.i64);
        } else {
            dst->v.u64 += src->v.u64;
        }
        return VX_OK;
    }

    /* VX_AGG_MIN / VX_AGG_MAX */
    const bool is_min = (kind == VX_AGG_MIN);
    if (dst->count == 0ULL) {
        dst->count = src->count;
        if (out_type == VX_TYPE_STR) {
            return vx_ha_intern_sv(dst_pool, src->v.sv, src_pool, &dst->v.sv, io_mem);
        }
        dst->v = src->v;
        return VX_OK;
    }

    dst->count += src->count;
    bool take_src = false;
    switch (out_type) {
    case VX_TYPE_BOOL: take_src = is_min ? (src->v.b < dst->v.b)     : (src->v.b > dst->v.b);     break;
    case VX_TYPE_I64:  take_src = is_min ? (src->v.i64 < dst->v.i64) : (src->v.i64 > dst->v.i64); break;
    case VX_TYPE_U64:  take_src = is_min ? (src->v.u64 < dst->v.u64) : (src->v.u64 > dst->v.u64); break;
    case VX_TYPE_F64:
        dst->v.f64 = is_min ? vx_ha_f64_min(dst->v.f64, src->v.f64)
                            : vx_ha_f64_max(dst->v.f64, src->v.f64);
        return VX_OK;
    case VX_TYPE_STR: {
        int c = vx_strview_cmp(src->v.sv, src_pool, dst->v.sv, dst_pool);
        take_src = is_min ? (c < 0) : (c > 0);
        if (take_src) {
            return vx_ha_intern_sv(dst_pool, src->v.sv, src_pool, &dst->v.sv, io_mem);
        }
        return VX_OK;
    }
    }
    if (take_src) dst->v = src->v;
    return VX_OK;
}

static vx_status_t vx_ha_update_agg_from_row(vx_agg_val_t *dst, const vx_agg_spec_t *spec,
                                             const vx_vec_t *v, uint32_t r,
                                             vx_strpool_t *dst_pool, size_t *io_mem) {
    if (spec->kind == VX_AGG_COUNT_STAR) {
        dst->count++;
        return VX_OK;
    }
    if (!vx_ha_vec_valid(v, r)) return VX_OK; /* skip NULL */

    if (spec->kind == VX_AGG_COUNT) {
        dst->count++;
        return VX_OK;
    }

    const uint32_t vi   = vx_ha_vec_vidx(v, r);
    const void    *base = vx_ha_vec_base(v);
    vx_agg_val_t   one;
    memset(&one, 0, sizeof(one));
    one.count = 1ULL;

    if (spec->kind == VX_AGG_AVG) {
        switch (spec->in_type) {
        case VX_TYPE_I64: one.v.f64_sum.sum = (double)((const int64_t *)base)[vi]; break;
        case VX_TYPE_U64: one.v.f64_sum.sum = (double)((const uint64_t *)base)[vi]; break;
        case VX_TYPE_F64: one.v.f64_sum.sum = ((const double *)base)[vi]; break;
        default: return VX_ERR_SCHEMA;
        }
        one.v.f64_sum.comp = 0.0;
        return vx_ha_merge_agg_one(dst, &one, VX_AGG_AVG, VX_TYPE_F64, dst_pool, NULL, io_mem);
    }

    if (spec->kind == VX_AGG_SUM) {
        if (spec->out_type == VX_TYPE_F64) {
            switch (spec->in_type) {
            case VX_TYPE_I64: one.v.f64_sum.sum = (double)((const int64_t *)base)[vi]; break;
            case VX_TYPE_U64: one.v.f64_sum.sum = (double)((const uint64_t *)base)[vi]; break;
            case VX_TYPE_F64: one.v.f64_sum.sum = ((const double *)base)[vi]; break;
            default: return VX_ERR_SCHEMA;
            }
            one.v.f64_sum.comp = 0.0;
            return vx_ha_merge_agg_one(dst, &one, VX_AGG_SUM, VX_TYPE_F64, dst_pool, NULL, io_mem);
        }
        switch (spec->in_type) {
        case VX_TYPE_BOOL:
            if (spec->out_type == VX_TYPE_I64) one.v.i64 = ((const uint8_t *)base)[vi] ? 1 : 0;
            else                               one.v.u64 = ((const uint8_t *)base)[vi] ? 1ULL : 0ULL;
            break;
        case VX_TYPE_I64: one.v.i64 = ((const int64_t *)base)[vi]; break;
        case VX_TYPE_U64: one.v.u64 = ((const uint64_t *)base)[vi]; break;
        default: return VX_ERR_SCHEMA;
        }
        return vx_ha_merge_agg_one(dst, &one, VX_AGG_SUM, spec->out_type, dst_pool, NULL, io_mem);
    }

    switch (spec->in_type) {
    case VX_TYPE_BOOL: one.v.b   = ((const uint8_t *)base)[vi] ? 1u : 0u; break;
    case VX_TYPE_I64:  one.v.i64 = ((const int64_t *)base)[vi]; break;
    case VX_TYPE_U64:  one.v.u64 = ((const uint64_t *)base)[vi]; break;
    case VX_TYPE_F64:  one.v.f64 = ((const double *)base)[vi]; break;
    case VX_TYPE_STR:  one.v.sv  = ((const vx_strview_t *)base)[vi]; break;
    }
    return vx_ha_merge_agg_one(dst, &one, spec->kind, spec->out_type,
                               dst_pool, v->strpool, io_mem);
}

/* ============================================================================
 * 3. Compact Open-Addressing Partition Hash Table (Exact Byte Accounting)
 * ============================================================================ */
typedef struct vx_hagg_ht {
    uint32_t      n_keys;
    uint32_t      n_aggs;
    uint32_t      n_groups;
    uint32_t      cap_groups;
    uint32_t      cap_buckets; /* power of 2; 0 = empty, else gid + 1 */
    uint32_t     *buckets;
    uint64_t     *hashes;
    vx_key_val_t *keys;        /* [cap_groups * n_keys] */
    vx_agg_val_t *aggs;        /* [cap_groups * n_aggs] */
    vx_strpool_t  strpool;
    size_t        mem_bytes;   /* exact tracked heap footprint */
} vx_hagg_ht_t;

static void vx_hagg_ht_init(vx_hagg_ht_t *ht, uint32_t n_keys, uint32_t n_aggs) {
    memset(ht, 0, sizeof(*ht));
    ht->n_keys = n_keys;
    ht->n_aggs = n_aggs;
}

static void vx_hagg_ht_destroy(vx_hagg_ht_t *ht) {
    if (!ht) return;
    free(ht->buckets);
    free(ht->hashes);
    free(ht->keys);
    free(ht->aggs);
    vx_strpool_destroy(&ht->strpool);
    memset(ht, 0, sizeof(*ht));
}

static vx_status_t vx_hagg_ht_rehash(vx_hagg_ht_t *ht, uint32_t new_cap) {
    const uint64_t max_b = (uint64_t)(SIZE_MAX / sizeof(uint32_t));
    if (new_cap == 0u || (uint64_t)new_cap > max_b) return VX_ERR_OOM;
    uint32_t *nb = (uint32_t *)calloc(new_cap, sizeof(*nb));
    if (!nb) return VX_ERR_OOM;

    const uint32_t mask = new_cap - 1u;
    for (uint32_t g = 0u; g < ht->n_groups; ++g) {
        uint32_t pos = (uint32_t)ht->hashes[g] & mask;
        while (nb[pos] != 0u) pos = (pos + 1u) & mask;
        nb[pos] = g + 1u;
    }

    size_t old_b = (size_t)ht->cap_buckets * sizeof(uint32_t);
    size_t new_b = (size_t)new_cap * sizeof(uint32_t);
    ht->mem_bytes = ht->mem_bytes - old_b + new_b;

    free(ht->buckets);
    ht->buckets     = nb;
    ht->cap_buckets = new_cap;
    return VX_OK;
}

static vx_status_t vx_hagg_ht_grow_groups(vx_hagg_ht_t *ht) {
    if (ht->cap_groups > (UINT32_MAX - 1u) / 2u) return VX_ERR_OOM;
    uint32_t       ncap  = ht->cap_groups ? ht->cap_groups * 2u : 64u;
    const uint64_t max_h = (uint64_t)(SIZE_MAX / sizeof(uint64_t));

    if ((uint64_t)ncap > max_h) return VX_ERR_OOM;
    uint64_t *nh = (uint64_t *)realloc(ht->hashes, (size_t)ncap * sizeof(*nh));
    if (!nh) return VX_ERR_OOM;
    ht->hashes = nh;

    if (ht->n_keys > 0u) {
        const uint64_t max_k = (uint64_t)(SIZE_MAX / ((size_t)ht->n_keys * sizeof(vx_key_val_t)));
        if ((uint64_t)ncap > max_k) return VX_ERR_OOM;
        vx_key_val_t *nk = (vx_key_val_t *)realloc(ht->keys,
                                                   (size_t)ncap * ht->n_keys * sizeof(*nk));
        if (!nk) return VX_ERR_OOM;
        ht->keys = nk;
    }
    if (ht->n_aggs > 0u) {
        const uint64_t max_a = (uint64_t)(SIZE_MAX / ((size_t)ht->n_aggs * sizeof(vx_agg_val_t)));
        if ((uint64_t)ncap > max_a) return VX_ERR_OOM;
        vx_agg_val_t *na = (vx_agg_val_t *)realloc(ht->aggs,
                                                   (size_t)ncap * ht->n_aggs * sizeof(*na));
        if (!na) return VX_ERR_OOM;
        ht->aggs = na;
    }

    size_t per_grp = sizeof(uint64_t) +
                     (size_t)ht->n_keys * sizeof(vx_key_val_t) +
                     (size_t)ht->n_aggs * sizeof(vx_agg_val_t);
    ht->mem_bytes += (size_t)(ncap - ht->cap_groups) * per_grp;
    ht->cap_groups = ncap;
    return VX_OK;
}

static vx_status_t vx_hagg_ht_find_or_insert(vx_hagg_ht_t *ht, uint64_t hash,
                                             const vx_key_val_t *probe_keys,
                                             const vx_strpool_t *const *key_pools,
                                             const vx_type_t *key_types,
                                             uint32_t *out_gid) {
    if (ht->n_keys == 0u) {
        if (ht->n_groups == 0u) {
            vx_status_t st = vx_hagg_ht_grow_groups(ht);
            if (st != VX_OK) return st;
            ht->hashes[0] = 0ULL;
            if (ht->n_aggs > 0u) memset(ht->aggs, 0, (size_t)ht->n_aggs * sizeof(vx_agg_val_t));
            ht->n_groups = 1u;
        }
        *out_gid = 0u;
        return VX_OK;
    }

    if (ht->cap_buckets == 0u || ((size_t)(ht->n_groups + 1u) * 10u >= (size_t)ht->cap_buckets * 7u)) {
        if (ht->cap_buckets > UINT32_MAX / 2u) return VX_ERR_OOM;
        uint32_t    ncap = ht->cap_buckets ? ht->cap_buckets * 2u : 128u;
        vx_status_t st   = vx_hagg_ht_rehash(ht, ncap);
        if (st != VX_OK) return st;
    }

    const uint32_t mask = ht->cap_buckets - 1u;
    uint32_t       pos  = (uint32_t)hash & mask;

    for (;;) {
        uint32_t slot = ht->buckets[pos];
        if (slot == 0u) {
            if (ht->n_groups == ht->cap_groups) {
                vx_status_t st = vx_hagg_ht_grow_groups(ht);
                if (st != VX_OK) return st;
            }
            uint32_t      gid = ht->n_groups;
            vx_key_val_t *dk  = &ht->keys[(size_t)gid * ht->n_keys];
            for (uint32_t k = 0; k < ht->n_keys; ++k) {
                dk[k] = probe_keys[k];
                if (!dk[k].is_null && key_types[k] == VX_TYPE_STR) {
                    const vx_strpool_t *kp = key_pools ? key_pools[k] : NULL;
                    vx_status_t st = vx_ha_intern_sv(&ht->strpool, dk[k].v.sv, kp,
                                                     &dk[k].v.sv, &ht->mem_bytes);
                    if (st != VX_OK) return st;
                }
            }
            if (ht->n_aggs > 0u) {
                memset(&ht->aggs[(size_t)gid * ht->n_aggs], 0,
                       (size_t)ht->n_aggs * sizeof(vx_agg_val_t));
            }
            ht->hashes[gid]  = hash;
            ht->buckets[pos] = gid + 1u;
            ht->n_groups++;
            *out_gid = gid;
            return VX_OK;
        }

        uint32_t gid = slot - 1u;
        if (ht->hashes[gid] == hash &&
            vx_ha_keys_eq(&ht->keys[(size_t)gid * ht->n_keys], &ht->strpool,
                          probe_keys, key_pools, key_types, ht->n_keys)) {
            *out_gid = gid;
            return VX_OK;
        }
        pos = (pos + 1u) & mask;
    }
}

/* ============================================================================
 * 4. Partial-Group Spill Codec (Write HT -> Spill File; Read Spill File -> HT)
 * ============================================================================ */
typedef struct vx_hagg_spill_hdr {
    uint32_t rec_bytes; /* total serialized bytes including this 16B header */
    uint32_t _pad;
    uint64_t hash;
} vx_hagg_spill_hdr_t;
_Static_assert(sizeof(vx_hagg_spill_hdr_t) == 16, "vx_hagg_spill_hdr_t must be 16 bytes");

static inline bool vx_ha_is_f64_sum_agg(vx_agg_kind_t kind, vx_type_t type) {
    return (kind == VX_AGG_AVG) || (kind == VX_AGG_SUM && type == VX_TYPE_F64);
}

static vx_status_t vx_hagg_spill_write_group(FILE *fp, uint64_t hash,
                                             const vx_key_val_t *keys, const vx_type_t *ktypes,
                                             uint32_t n_keys,
                                             const vx_agg_val_t *aggs, const vx_agg_kind_t *akinds,
                                             const vx_type_t *atypes, uint32_t n_aggs,
                                             const vx_strpool_t *pool,
                                             uint8_t **io_buf, size_t *io_cap,
                                             uint64_t *io_written_bytes) {
    /* Pass 1: measure exact serialized length */
    size_t need = sizeof(vx_hagg_spill_hdr_t);
    for (uint32_t k = 0; k < n_keys; ++k) {
        need += 1u;
        if (!keys[k].is_null) {
            if (ktypes[k] == VX_TYPE_STR) need += sizeof(int32_t) + (size_t)keys[k].v.sv.inl.len;
            else                          need += 8u;
        }
    }
    for (uint32_t a = 0; a < n_aggs; ++a) {
        need += sizeof(uint64_t); /* count */
        if (aggs[a].count > 0ULL &&
            akinds[a] != VX_AGG_COUNT_STAR && akinds[a] != VX_AGG_COUNT) {
            if (vx_ha_is_f64_sum_agg(akinds[a], atypes[a])) {
                need += 16u; /* sum + Neumaier comp */
            } else if (atypes[a] == VX_TYPE_STR) {
                need += sizeof(int32_t) + (size_t)aggs[a].v.sv.inl.len;
            } else {
                need += 8u;
            }
        }
    }
    if (need > (size_t)UINT32_MAX) return VX_ERR_OOM;

    if (need > *io_cap) {
        size_t   ncap = *io_cap ? *io_cap : 4096u;
        while (ncap < need) ncap *= 2u;
        uint8_t *nb   = (uint8_t *)realloc(*io_buf, ncap);
        if (!nb) return VX_ERR_OOM;
        *io_buf = nb;
        *io_cap = ncap;
    }

    /* Pass 2: encode */
    uint8_t *buf = *io_buf;
    vx_hagg_spill_hdr_t hdr = { .rec_bytes = (uint32_t)need, ._pad = 0u, .hash = hash };
    memcpy(buf, &hdr, sizeof(hdr));
    size_t pos = sizeof(hdr);

    for (uint32_t k = 0; k < n_keys; ++k) {
        buf[pos++] = keys[k].is_null ? 1u : 0u;
        if (!keys[k].is_null) {
            if (ktypes[k] == VX_TYPE_STR) {
                int32_t        len = keys[k].v.sv.inl.len;
                const uint8_t *p   = vx_strview_ptr(&keys[k].v.sv, pool);
                memcpy(buf + pos, &len, sizeof(len));
                pos += sizeof(len);
                if (len > 0) {
                    memcpy(buf + pos, p, (size_t)len);
                    pos += (size_t)len;
                }
            } else {
                uint64_t raw = 0ULL;
                switch (ktypes[k]) {
                case VX_TYPE_BOOL: raw = keys[k].v.b ? 1ULL : 0ULL; break;
                case VX_TYPE_I64:  memcpy(&raw, &keys[k].v.i64, 8u); break;
                case VX_TYPE_U64:  raw = keys[k].v.u64; break;
                case VX_TYPE_F64:  memcpy(&raw, &keys[k].v.f64, 8u); break;
                default: break;
                }
                memcpy(buf + pos, &raw, 8u);
                pos += 8u;
            }
        }
    }

    for (uint32_t a = 0; a < n_aggs; ++a) {
        memcpy(buf + pos, &aggs[a].count, sizeof(uint64_t));
        pos += sizeof(uint64_t);
        if (aggs[a].count > 0ULL &&
            akinds[a] != VX_AGG_COUNT_STAR && akinds[a] != VX_AGG_COUNT) {
            if (vx_ha_is_f64_sum_agg(akinds[a], atypes[a])) {
                memcpy(buf + pos, &aggs[a].v.f64_sum.sum, sizeof(double));
                pos += sizeof(double);
                memcpy(buf + pos, &aggs[a].v.f64_sum.comp, sizeof(double));
                pos += sizeof(double);
            } else if (atypes[a] == VX_TYPE_STR) {
                int32_t        len = aggs[a].v.sv.inl.len;
                const uint8_t *p   = vx_strview_ptr(&aggs[a].v.sv, pool);
                memcpy(buf + pos, &len, sizeof(len));
                pos += sizeof(len);
                if (len > 0) {
                    memcpy(buf + pos, p, (size_t)len);
                    pos += (size_t)len;
                }
            } else {
                uint64_t raw = 0ULL;
                switch (atypes[a]) {
                case VX_TYPE_BOOL: raw = aggs[a].v.b ? 1ULL : 0ULL; break;
                case VX_TYPE_I64:  memcpy(&raw, &aggs[a].v.i64, 8u); break;
                case VX_TYPE_U64:  raw = aggs[a].v.u64; break;
                case VX_TYPE_F64:  memcpy(&raw, &aggs[a].v.f64, 8u); break;
                default: break;
                }
                memcpy(buf + pos, &raw, 8u);
                pos += 8u;
            }
        }
    }

    if (fwrite(buf, 1u, need, fp) != need) return VX_ERR_IO;
    if (io_written_bytes) *io_written_bytes += (uint64_t)need;
    return VX_OK;
}

static vx_status_t vx_hagg_spill_read_into_ht(FILE *fp, vx_hagg_ht_t *dst_ht,
                                              const vx_type_t *ktypes, uint32_t n_keys,
                                              const vx_agg_kind_t *akinds, const vx_type_t *atypes,
                                              uint32_t n_aggs, size_t mem_limit) {
    if (!fp) return VX_OK;
    if (vx_ha_fseek64(fp, 0, SEEK_SET) != 0) return VX_ERR_IO;

    uint8_t            *rec_buf = NULL;
    size_t              rec_cap = 0u;
    vx_key_val_t       *tmp_k   = n_keys ? (vx_key_val_t *)calloc(n_keys, sizeof(*tmp_k)) : NULL;
    vx_agg_val_t       *tmp_a   = n_aggs ? (vx_agg_val_t *)calloc(n_aggs, sizeof(*tmp_a)) : NULL;
    const vx_strpool_t **kpools = n_keys ? (const vx_strpool_t **)calloc(n_keys, sizeof(*kpools)) : NULL;
    if ((n_keys && (!tmp_k || !kpools)) || (n_aggs && !tmp_a)) {
        free(tmp_k);
        free(tmp_a);
        free(kpools);
        return VX_ERR_OOM;
    }

    vx_status_t st = VX_OK;
    for (;;) {
        vx_hagg_spill_hdr_t hdr;
        size_t got = fread(&hdr, 1u, sizeof(hdr), fp);
        if (got == 0u) {
            if (ferror(fp)) st = VX_ERR_IO;
            break;
        }
        if (got != sizeof(hdr) || hdr.rec_bytes < sizeof(hdr)) {
            st = VX_ERR_CORRUPT;
            break;
        }

        if (hdr.rec_bytes > rec_cap) {
            size_t   ncap = rec_cap ? rec_cap : 4096u;
            while (ncap < hdr.rec_bytes) ncap *= 2u;
            uint8_t *nb   = (uint8_t *)realloc(rec_buf, ncap);
            if (!nb) {
                st = VX_ERR_OOM;
                break;
            }
            rec_buf = nb;
            rec_cap = ncap;
        }

        size_t rem = hdr.rec_bytes - sizeof(hdr);
        if (rem > 0u && fread(rec_buf + sizeof(hdr), 1u, rem, fp) != rem) {
            st = VX_ERR_CORRUPT;
            break;
        }

        /* Single transient view pool pointing directly into rec_buf (zero copy before intern) */
        const uint8_t *rec_ptr  = rec_buf;
        int64_t        rec_len  = (int64_t)hdr.rec_bytes;
        vx_strpool_t   rec_pool = {
            .ptrs = &rec_ptr, .lens = &rec_len, .owners = NULL, .nbufs = 1u, .cap = 1u
        };

        size_t pos = sizeof(hdr);
        for (uint32_t k = 0; k < n_keys; ++k) {
            kpools[k] = &rec_pool;
            if (pos >= hdr.rec_bytes) { st = VX_ERR_CORRUPT; goto done; }
            tmp_k[k].is_null = (rec_buf[pos++] != 0u);
            if (!tmp_k[k].is_null) {
                if (ktypes[k] == VX_TYPE_STR) {
                    int32_t slen = 0;
                    if (sizeof(slen) > hdr.rec_bytes - pos) { st = VX_ERR_CORRUPT; goto done; }
                    memcpy(&slen, rec_buf + pos, sizeof(slen));
                    pos += sizeof(slen);
                    if (slen < 0 || (size_t)slen > hdr.rec_bytes - pos) {
                        st = VX_ERR_CORRUPT;
                        goto done;
                    }
                    if (slen <= VX_STR_INLINE_MAX) {
                        tmp_k[k].v.sv = vx_strview_inline(rec_buf + pos, slen);
                    } else {
                        tmp_k[k].v.sv.out.len     = slen;
                        memcpy(tmp_k[k].v.sv.out.prefix, rec_buf + pos, 4u);
                        tmp_k[k].v.sv.out.buf_idx = 0;
                        tmp_k[k].v.sv.out.offset  = (int32_t)pos;
                    }
                    pos += (size_t)slen;
                } else {
                    if (8u > hdr.rec_bytes - pos) { st = VX_ERR_CORRUPT; goto done; }
                    uint64_t raw = 0ULL;
                    memcpy(&raw, rec_buf + pos, 8u);
                    pos += 8u;
                    switch (ktypes[k]) {
                    case VX_TYPE_BOOL: tmp_k[k].v.b   = (uint8_t)(raw & 1u); break;
                    case VX_TYPE_I64:  memcpy(&tmp_k[k].v.i64, &raw, 8u); break;
                    case VX_TYPE_U64:  tmp_k[k].v.u64 = raw; break;
                    case VX_TYPE_F64:  memcpy(&tmp_k[k].v.f64, &raw, 8u); break;
                    default: break;
                    }
                }
            }
        }

        for (uint32_t a = 0; a < n_aggs; ++a) {
            memset(&tmp_a[a], 0, sizeof(tmp_a[a]));
            if (sizeof(uint64_t) > hdr.rec_bytes - pos) { st = VX_ERR_CORRUPT; goto done; }
            memcpy(&tmp_a[a].count, rec_buf + pos, sizeof(uint64_t));
            pos += sizeof(uint64_t);

            if (tmp_a[a].count > 0ULL &&
                akinds[a] != VX_AGG_COUNT_STAR && akinds[a] != VX_AGG_COUNT) {
                if (vx_ha_is_f64_sum_agg(akinds[a], atypes[a])) {
                    if (16u > hdr.rec_bytes - pos) { st = VX_ERR_CORRUPT; goto done; }
                    memcpy(&tmp_a[a].v.f64_sum.sum, rec_buf + pos, sizeof(double));
                    pos += sizeof(double);
                    memcpy(&tmp_a[a].v.f64_sum.comp, rec_buf + pos, sizeof(double));
                    pos += sizeof(double);
                } else if (atypes[a] == VX_TYPE_STR) {
                    int32_t slen = 0;
                    if (sizeof(slen) > hdr.rec_bytes - pos) { st = VX_ERR_CORRUPT; goto done; }
                    memcpy(&slen, rec_buf + pos, sizeof(slen));
                    pos += sizeof(slen);
                    if (slen < 0 || (size_t)slen > hdr.rec_bytes - pos) {
                        st = VX_ERR_CORRUPT;
                        goto done;
                    }
                    if (slen <= VX_STR_INLINE_MAX) {
                        tmp_a[a].v.sv = vx_strview_inline(rec_buf + pos, slen);
                    } else {
                        tmp_a[a].v.sv.out.len     = slen;
                        memcpy(tmp_a[a].v.sv.out.prefix, rec_buf + pos, 4u);
                        tmp_a[a].v.sv.out.buf_idx = 0;
                        tmp_a[a].v.sv.out.offset  = (int32_t)pos;
                    }
                    pos += (size_t)slen;
                } else {
                    if (8u > hdr.rec_bytes - pos) { st = VX_ERR_CORRUPT; goto done; }
                    uint64_t raw = 0ULL;
                    memcpy(&raw, rec_buf + pos, 8u);
                    pos += 8u;
                    switch (atypes[a]) {
                    case VX_TYPE_BOOL: tmp_a[a].v.b   = (uint8_t)(raw & 1u); break;
                    case VX_TYPE_I64:  memcpy(&tmp_a[a].v.i64, &raw, 8u); break;
                    case VX_TYPE_U64:  tmp_a[a].v.u64 = raw; break;
                    case VX_TYPE_F64:  memcpy(&tmp_a[a].v.f64, &raw, 8u); break;
                    default: break;
                    }
                }
            }
        }

        uint32_t gid = 0u;
        st = vx_hagg_ht_find_or_insert(dst_ht, hdr.hash, tmp_k, kpools, ktypes, &gid);
        if (st != VX_OK) break;

        vx_agg_val_t *dst_a = &dst_ht->aggs[(size_t)gid * n_aggs];
        for (uint32_t a = 0; a < n_aggs; ++a) {
            st = vx_ha_merge_agg_one(&dst_a[a], &tmp_a[a], akinds[a], atypes[a],
                                     &dst_ht->strpool, &rec_pool, &dst_ht->mem_bytes);
            if (st != VX_OK) goto done;
        }

        if (mem_limit > 0u && dst_ht->mem_bytes > mem_limit) {
            st = VX_ERR_MEMLIM;
            break;
        }
    }

done:
    free(rec_buf);
    free(tmp_k);
    free(tmp_a);
    free(kpools);
    return st;
}

/* ============================================================================
 * 5. vx_hagg_table_t Ownership & Lazy Spilled-Partition Replay
 * ============================================================================ */
static void vx_hagg_part_free(vx_hagg_part_t *p) {
    if (!p) return;
    free(p->keys);
    free(p->aggs);
    vx_strpool_destroy(&p->strpool);
    memset(p, 0, sizeof(*p));
}

static void vx_hagg_table_destroy(vx_owner_t *owner) {
    vx_hagg_table_t *t = (vx_hagg_table_t *)owner;
    if (!t) return;
    for (uint32_t p = 0u; p < VX_HAGG_NPARTS; ++p) {
        vx_hagg_part_free(&t->parts[p]);
        if (t->spill_fps[p]) fclose(t->spill_fps[p]);
    }
    free(t->key_types);
    free(t->agg_kinds);
    free(t->agg_types);
    pthread_cond_destroy(&t->replay_cv);
    pthread_mutex_destroy(&t->replay_mu);
    free(t);
}

vx_status_t vx_hagg_materialize_spilled_part(vx_hagg_table_t *t, uint32_t part_id,
                                             vx_hagg_part_t *out_part) {
    if (!t || !out_part || part_id >= VX_HAGG_NPARTS) return VX_ERR_INVALID;
    memset(out_part, 0, sizeof(*out_part));

    FILE    *fp        = t->spill_fps[part_id];
    uint64_t est_bytes = t->spill_bytes[part_id] * 2ULL; /* HT overhead margin */
    if (!fp || t->spill_bytes[part_id] == 0ULL) {
        if (fp) {
            fclose(fp);
            t->spill_fps[part_id] = NULL;
        }
        return VX_OK;
    }

    /* Enforce total concurrent partition replay RAM <= work_mem_bytes */
    size_t limit   = t->work_mem_bytes ? t->work_mem_bytes : VX_HAGG_MIN_WORK_MEM;
    size_t reserve = (est_bytes > (uint64_t)limit) ? limit : (size_t)est_bytes;
    pthread_mutex_lock(&t->replay_mu);
    while (t->replay_active_bytes > 0u &&
           t->replay_active_bytes + reserve > limit) {
        pthread_cond_wait(&t->replay_cv, &t->replay_mu);
    }
    t->replay_active_bytes += reserve;
    pthread_mutex_unlock(&t->replay_mu);

    vx_hagg_ht_t ht;
    vx_hagg_ht_init(&ht, t->n_keys, t->n_aggs);

    vx_status_t st = vx_hagg_spill_read_into_ht(fp, &ht, t->key_types, t->n_keys,
                                                t->agg_kinds, t->agg_types, t->n_aggs,
                                                limit);
    fclose(fp);
    t->spill_fps[part_id] = NULL;

    if (st != VX_OK) {
        vx_hagg_ht_destroy(&ht);
        pthread_mutex_lock(&t->replay_mu);
        t->replay_active_bytes = (t->replay_active_bytes >= reserve)
                                     ? (t->replay_active_bytes - reserve) : 0u;
        pthread_cond_broadcast(&t->replay_cv);
        pthread_mutex_unlock(&t->replay_mu);
        return st;
    }

    /* Zero-copy transfer of dense group arrays + strpool out of ht */
    out_part->n_groups  = ht.n_groups;
    out_part->mem_bytes = reserve;
    out_part->keys      = ht.keys;
    out_part->aggs      = ht.aggs;
    out_part->strpool   = ht.strpool;
    free(ht.buckets);
    free(ht.hashes);
    return VX_OK;
}

void vx_hagg_release_spilled_part(vx_hagg_table_t *t, vx_hagg_part_t *part) {
    if (!t || !part) return;
    size_t reserved = part->mem_bytes;
    vx_hagg_part_free(part);

    if (reserved > 0u) {
        pthread_mutex_lock(&t->replay_mu);
        t->replay_active_bytes = (t->replay_active_bytes >= reserved)
                                     ? (t->replay_active_bytes - reserved) : 0u;
        pthread_cond_broadcast(&t->replay_cv);
        pthread_mutex_unlock(&t->replay_mu);
    }
}

/* ============================================================================
 * 6. Parallel 64-Partition HashAggSink (In-Memory Fast Path + Auto-Spill)
 * ============================================================================ */
typedef struct vx_hagg_sink_g {
    const vx_hagg_cfg_t *cfg;
    size_t               work_mem;
    size_t               local_budget;
    vx_agg_kind_t       *agg_kinds;
    vx_type_t           *agg_types;

    _Atomic size_t       mem_bytes;
    _Atomic bool         spilled;

    pthread_mutex_t      part_mu[VX_HAGG_NPARTS];
    vx_hagg_ht_t         inmem_hts[VX_HAGG_NPARTS];
    FILE                *spill_fps[VX_HAGG_NPARTS];
    uint64_t             spill_bytes[VX_HAGG_NPARTS];

    vx_hagg_table_t     *final_table;
} vx_hagg_sink_g_t;

typedef struct vx_hagg_sink_l {
    vx_hagg_ht_t         local_ht;
    uint8_t             *ser_buf;
    size_t               ser_cap;
    vx_key_val_t        *row_keys;
    const vx_strpool_t **key_pools;
} vx_hagg_sink_l_t;

static vx_status_t vx_hagg_flush_ht_to_fp_locked(vx_hagg_sink_g_t *g, uint32_t pid,
                                                 const vx_hagg_ht_t *src,
                                                 uint8_t **io_buf, size_t *io_cap) {
    if (src->n_groups == 0u) return VX_OK;
    if (!g->spill_fps[pid]) {
        g->spill_fps[pid] = vx_ha_open_tmp(g->cfg->spill_dir);
        if (!g->spill_fps[pid]) return VX_ERR_IO;
    }
    for (uint32_t i = 0u; i < src->n_groups; ++i) {
        vx_status_t st = vx_hagg_spill_write_group(
            g->spill_fps[pid], src->hashes[i],
            src->n_keys ? &src->keys[(size_t)i * src->n_keys] : NULL, g->cfg->key_types, src->n_keys,
            src->n_aggs ? &src->aggs[(size_t)i * src->n_aggs] : NULL, g->agg_kinds, g->agg_types, src->n_aggs,
            &src->strpool, io_buf, io_cap, &g->spill_bytes[pid]);
        if (st != VX_OK) return st;
    }
    return VX_OK;
}

/* Transitions global state to spill mode and evicts all in-memory global partitions to disk. */
static vx_status_t vx_hagg_evict_all_global(vx_hagg_sink_g_t *g, uint8_t **io_buf, size_t *io_cap) {
    atomic_store_explicit(&g->spilled, true, memory_order_release);

    for (uint32_t p = 0u; p < VX_HAGG_NPARTS; ++p) {
        pthread_mutex_lock(&g->part_mu[p]);
        vx_hagg_ht_t *ht = &g->inmem_hts[p];
        vx_status_t   st = VX_OK;
        if (ht->n_groups > 0u) {
            st = vx_hagg_flush_ht_to_fp_locked(g, p, ht, io_buf, io_cap);
            size_t freed = ht->mem_bytes;
            vx_hagg_ht_destroy(ht);
            vx_hagg_ht_init(ht, g->cfg->n_keys, g->cfg->n_aggs);
            atomic_fetch_sub_explicit(&g->mem_bytes, freed, memory_order_acq_rel);
        }
        pthread_mutex_unlock(&g->part_mu[p]);
        if (st != VX_OK) return st;
    }
    return VX_OK;
}

/* Flushes a worker's local pre-aggregated HT into the 64 global partitions (RAM or spill). */
static vx_status_t vx_hagg_flush_local(vx_hagg_sink_g_t *g, vx_hagg_sink_l_t *l) {
    vx_hagg_ht_t *lht = &l->local_ht;
    if (lht->n_groups == 0u) return VX_OK;

    const vx_hagg_cfg_t *cfg = g->cfg;
    for (uint32_t k = 0; k < cfg->n_keys; ++k) l->key_pools[k] = &lht->strpool;

    /* Group local entries by radix partition 0..63 to touch each part_mu[p] at most once */
    uint32_t counts[VX_HAGG_NPARTS]  = { 0 };
    uint32_t offsets[VX_HAGG_NPARTS] = { 0 };
    uint32_t *order = (uint32_t *)malloc((size_t)lht->n_groups * sizeof(uint32_t));
    if (!order) return VX_ERR_OOM;

    for (uint32_t i = 0u; i < lht->n_groups; ++i) {
        uint32_t p = cfg->n_keys ? (uint32_t)((lht->hashes[i] >> 58) & (VX_HAGG_NPARTS - 1u)) : 0u;
        counts[p]++;
    }
    uint32_t run = 0u;
    for (uint32_t p = 0u; p < VX_HAGG_NPARTS; ++p) {
        offsets[p] = run;
        run       += counts[p];
        counts[p]  = offsets[p];
    }
    for (uint32_t i = 0u; i < lht->n_groups; ++i) {
        uint32_t p = cfg->n_keys ? (uint32_t)((lht->hashes[i] >> 58) & (VX_HAGG_NPARTS - 1u)) : 0u;
        order[counts[p]++] = i;
    }

    vx_status_t st         = VX_OK;
    bool        need_evict = false;

    for (uint32_t p = 0u; st == VX_OK && p < VX_HAGG_NPARTS; ++p) {
        uint32_t begin = offsets[p];
        uint32_t end   = counts[p];
        if (begin == end) continue;

        pthread_mutex_lock(&g->part_mu[p]);
        if (atomic_load_explicit(&g->spilled, memory_order_acquire)) {
            if (!g->spill_fps[p]) {
                g->spill_fps[p] = vx_ha_open_tmp(cfg->spill_dir);
                if (!g->spill_fps[p]) st = VX_ERR_IO;
            }
            for (uint32_t idx = begin; st == VX_OK && idx < end; ++idx) {
                uint32_t gi = order[idx];
                st = vx_hagg_spill_write_group(
                    g->spill_fps[p], lht->hashes[gi],
                    cfg->n_keys ? &lht->keys[(size_t)gi * cfg->n_keys] : NULL, cfg->key_types, cfg->n_keys,
                    cfg->n_aggs ? &lht->aggs[(size_t)gi * cfg->n_aggs] : NULL, g->agg_kinds, g->agg_types, cfg->n_aggs,
                    &lht->strpool, &l->ser_buf, &l->ser_cap, &g->spill_bytes[p]);
            }
        } else {
            vx_hagg_ht_t *ght     = &g->inmem_hts[p];
            size_t        old_mem = ght->mem_bytes;

            for (uint32_t idx = begin; st == VX_OK && idx < end; ++idx) {
                uint32_t gi  = order[idx];
                uint32_t gid = 0u;
                st = vx_hagg_ht_find_or_insert(
                    ght, lht->hashes[gi],
                    cfg->n_keys ? &lht->keys[(size_t)gi * cfg->n_keys] : NULL,
                    l->key_pools, cfg->key_types, &gid);
                if (st != VX_OK) break;

                vx_agg_val_t       *dst_a = &ght->aggs[(size_t)gid * cfg->n_aggs];
                const vx_agg_val_t *src_a = &lht->aggs[(size_t)gi * cfg->n_aggs];
                for (uint32_t a = 0u; a < cfg->n_aggs; ++a) {
                    st = vx_ha_merge_agg_one(&dst_a[a], &src_a[a], g->agg_kinds[a], g->agg_types[a],
                                             &ght->strpool, &lht->strpool, &ght->mem_bytes);
                    if (st != VX_OK) break;
                }
            }

            if (ght->mem_bytes > old_mem) {
                size_t delta = ght->mem_bytes - old_mem;
                size_t total = atomic_fetch_add_explicit(&g->mem_bytes, delta,
                                                         memory_order_acq_rel) + delta;
                if (cfg->n_keys > 0u && total > g->work_mem) need_evict = true;
            }
        }
        pthread_mutex_unlock(&g->part_mu[p]);
    }

    free(order);
    vx_hagg_ht_destroy(lht);
    vx_hagg_ht_init(lht, cfg->n_keys, cfg->n_aggs);

    if (st == VX_OK && need_evict) {
        st = vx_hagg_evict_all_global(g, &l->ser_buf, &l->ser_cap);
    }
    return st;
}

static vx_status_t vx_hagg_init_g(const vx_sink_t *sk, vx_exec_ctx_t *ctx, void **gs) {
    const vx_hagg_cfg_t *cfg = (const vx_hagg_cfg_t *)sk->plan_cfg;
    if (!cfg) return VX_ERR_INVALID;
    if (cfg->n_keys > 0u && (!cfg->key_batch_cols || !cfg->key_table_cols || !cfg->key_types)) {
        return VX_ERR_INVALID;
    }
    if (cfg->n_aggs > 0u && !cfg->aggs) return VX_ERR_INVALID;

    vx_hagg_sink_g_t *g = (vx_hagg_sink_g_t *)calloc(1u, sizeof(*g));
    if (!g) return VX_ERR_OOM;

    g->cfg = cfg;
    size_t req_wm = ctx ? ctx->work_mem_bytes : 0u;
    g->work_mem   = (req_wm >= VX_HAGG_MIN_WORK_MEM) ? req_wm : VX_HAGG_MIN_WORK_MEM;
    size_t nw     = (ctx && ctx->nworkers) ? (size_t)ctx->nworkers : 1u;
    size_t lb     = g->work_mem / (nw * 4u);
    if (lb < VX_HAGG_LOCAL_MIN) lb = VX_HAGG_LOCAL_MIN;
    if (lb > VX_HAGG_LOCAL_MAX) lb = VX_HAGG_LOCAL_MAX;
    g->local_budget = lb;

    atomic_init(&g->mem_bytes, 0u);
    atomic_init(&g->spilled, false);

    if (cfg->n_aggs > 0u) {
        g->agg_kinds = (vx_agg_kind_t *)malloc((size_t)cfg->n_aggs * sizeof(*g->agg_kinds));
        g->agg_types = (vx_type_t *)malloc((size_t)cfg->n_aggs * sizeof(*g->agg_types));
        if (!g->agg_kinds || !g->agg_types) {
            free(g->agg_kinds);
            free(g->agg_types);
            free(g);
            return VX_ERR_OOM;
        }
        for (uint32_t a = 0u; a < cfg->n_aggs; ++a) {
            g->agg_kinds[a] = cfg->aggs[a].kind;
            g->agg_types[a] = cfg->aggs[a].out_type;
        }
    }

    uint32_t inited = 0u;
    for (uint32_t p = 0u; p < VX_HAGG_NPARTS; ++p) {
        if (pthread_mutex_init(&g->part_mu[p], NULL) != 0) goto fail;
        inited = p + 1u;
        vx_hagg_ht_init(&g->inmem_hts[p], cfg->n_keys, cfg->n_aggs);
    }

    *gs = g;
    return VX_OK;

fail:
    for (uint32_t p = 0u; p < inited; ++p) pthread_mutex_destroy(&g->part_mu[p]);
    free(g->agg_kinds);
    free(g->agg_types);
    free(g);
    return VX_ERR_OOM;
}

static vx_status_t vx_hagg_init_l(const vx_sink_t *sk, vx_exec_ctx_t *ctx, void *gs, void **ls) {
    (void)sk;
    (void)ctx;
    vx_hagg_sink_g_t *g = (vx_hagg_sink_g_t *)gs;
    vx_hagg_sink_l_t *l = (vx_hagg_sink_l_t *)calloc(1u, sizeof(*l));
    if (!l) return VX_ERR_OOM;

    vx_hagg_ht_init(&l->local_ht, g->cfg->n_keys, g->cfg->n_aggs);
    if (g->cfg->n_keys > 0u) {
        l->row_keys  = (vx_key_val_t *)calloc(g->cfg->n_keys, sizeof(*l->row_keys));
        l->key_pools = (const vx_strpool_t **)calloc(g->cfg->n_keys, sizeof(*l->key_pools));
        if (!l->row_keys || !l->key_pools) {
            free(l->row_keys);
            free(l->key_pools);
            free(l);
            return VX_ERR_OOM;
        }
    }
    *ls = l;
    return VX_OK;
}

static inline vx_op_res_t vx_ha_propagate_err(vx_exec_ctx_t *ctx, vx_status_t st) {
    if (st == VX_ERR_OOM) return VX_OP_OOM;
    if (ctx && ctx->err && ctx->err->code == VX_OK) ctx->err->code = st;
    return VX_OP_ERR;
}

static vx_op_res_t vx_hagg_consume(const vx_sink_t *sk, vx_exec_ctx_t *ctx,
                                   void *gs, void *ls, vx_batch_t *in) {
    (void)sk;
    if (in->sel.count == 0u) return VX_OP_NEED_MORE_INPUT;

    vx_hagg_sink_g_t    *g   = (vx_hagg_sink_g_t *)gs;
    vx_hagg_sink_l_t    *l   = (vx_hagg_sink_l_t *)ls;
    const vx_hagg_cfg_t *cfg = g->cfg;

    /* Late-materialize referenced key and aggregate input columns */
    for (uint32_t k = 0u; k < cfg->n_keys; ++k) {
        vx_status_t st = vx_batch_materialize_col(in, cfg->key_batch_cols[k],
                                                  cfg->key_table_cols[k], ctx->scratch);
        if (st != VX_OK) return vx_ha_propagate_err(ctx, st);
        l->key_pools[k] = in->cols[cfg->key_batch_cols[k]].strpool;
    }
    for (uint32_t a = 0u; a < cfg->n_aggs; ++a) {
        if (cfg->aggs[a].kind == VX_AGG_COUNT_STAR) continue;
        vx_status_t st = vx_batch_materialize_col(in, cfg->aggs[a].batch_col_idx,
                                                  cfg->aggs[a].table_col_idx, ctx->scratch);
        if (st != VX_OK) return vx_ha_propagate_err(ctx, st);
    }

    const uint32_t n  = in->sel.count;
    const bool     id = in->sel.is_identity;

    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t r = id ? i : in->sel.idx[i];

        for (uint32_t k = 0u; k < cfg->n_keys; ++k) {
            const vx_vec_t *kc = &in->cols[cfg->key_batch_cols[k]];
            if (!vx_ha_vec_valid(kc, r)) {
                l->row_keys[k].is_null = true;
                memset(&l->row_keys[k].v, 0, sizeof(l->row_keys[k].v));
            } else {
                uint32_t    vi   = vx_ha_vec_vidx(kc, r);
                const void *base = vx_ha_vec_base(kc);
                l->row_keys[k].is_null = false;
                switch (cfg->key_types[k]) {
                case VX_TYPE_BOOL: l->row_keys[k].v.b   = ((const uint8_t *)base)[vi] ? 1u : 0u; break;
                case VX_TYPE_I64:  l->row_keys[k].v.i64 = ((const int64_t *)base)[vi]; break;
                case VX_TYPE_U64:  l->row_keys[k].v.u64 = ((const uint64_t *)base)[vi]; break;
                case VX_TYPE_F64:  l->row_keys[k].v.f64 = vx_ha_canon_f64(((const double *)base)[vi]); break;
                case VX_TYPE_STR:  l->row_keys[k].v.sv  = ((const vx_strview_t *)base)[vi]; break;
                }
            }
        }

        uint64_t hash = cfg->n_keys
            ? vx_ha_hash_key_vals(l->row_keys, cfg->key_types, cfg->n_keys, l->key_pools) : 0ULL;

        uint32_t    gid = 0u;
        vx_status_t st  = vx_hagg_ht_find_or_insert(&l->local_ht, hash, l->row_keys,
                                                    l->key_pools, cfg->key_types, &gid);
        if (st != VX_OK) return vx_ha_propagate_err(ctx, st);

        vx_agg_val_t *dst_a = &l->local_ht.aggs[(size_t)gid * cfg->n_aggs];
        for (uint32_t a = 0u; a < cfg->n_aggs; ++a) {
            const vx_vec_t *vc = (cfg->aggs[a].kind == VX_AGG_COUNT_STAR)
                                     ? NULL : &in->cols[cfg->aggs[a].batch_col_idx];
            st = vx_ha_update_agg_from_row(&dst_a[a], &cfg->aggs[a], vc, r,
                                           &l->local_ht.strpool, &l->local_ht.mem_bytes);
            if (st != VX_OK) return vx_ha_propagate_err(ctx, st);
        }

        /* Bounded local pre-aggregation: flush early when local HT crosses budget */
        if (cfg->n_keys > 0u && l->local_ht.mem_bytes >= g->local_budget) {
            st = vx_hagg_flush_local(g, l);
            if (st != VX_OK) return vx_ha_propagate_err(ctx, st);
            /* Restore input key_pools pointers after local flush */
            for (uint32_t k = 0u; k < cfg->n_keys; ++k) {
                l->key_pools[k] = in->cols[cfg->key_batch_cols[k]].strpool;
            }
        }
    }

    return VX_OP_NEED_MORE_INPUT;
}

static vx_status_t vx_hagg_combine(const vx_sink_t *sk, vx_exec_ctx_t *ctx, void *gs, void *ls) {
    (void)sk;
    (void)ctx;
    return vx_hagg_flush_local((vx_hagg_sink_g_t *)gs, (vx_hagg_sink_l_t *)ls);
}

static vx_status_t vx_hagg_finalize(const vx_sink_t *sk, vx_exec_ctx_t *ctx, void *gs) {
    (void)sk;
    (void)ctx;
    vx_hagg_sink_g_t    *g   = (vx_hagg_sink_g_t *)gs;
    const vx_hagg_cfg_t *cfg = g->cfg;

    vx_hagg_table_t *t = (vx_hagg_table_t *)calloc(1u, sizeof(*t));
    if (!t) return VX_ERR_OOM;

    if (pthread_mutex_init(&t->replay_mu, NULL) != 0) {
        free(t);
        return VX_ERR_OOM;
    }
    if (pthread_cond_init(&t->replay_cv, NULL) != 0) {
        pthread_mutex_destroy(&t->replay_mu);
        free(t);
        return VX_ERR_OOM;
    }

    vx_owner_init(&t->hdr, VX_OWN_AGG_HT, vx_hagg_table_destroy);
    t->n_parts        = VX_HAGG_NPARTS;
    t->n_keys         = cfg->n_keys;
    t->n_aggs         = cfg->n_aggs;
    t->work_mem_bytes = g->work_mem;
    t->is_spilled     = atomic_load_explicit(&g->spilled, memory_order_acquire);

    if (cfg->n_keys > 0u) {
        t->key_types = (vx_type_t *)malloc((size_t)cfg->n_keys * sizeof(vx_type_t));
        if (!t->key_types) {
            vx_owner_release(&t->hdr);
            return VX_ERR_OOM;
        }
        memcpy(t->key_types, cfg->key_types, (size_t)cfg->n_keys * sizeof(vx_type_t));
    }
    if (cfg->n_aggs > 0u) {
        t->agg_kinds = (vx_agg_kind_t *)malloc((size_t)cfg->n_aggs * sizeof(vx_agg_kind_t));
        t->agg_types = (vx_type_t *)malloc((size_t)cfg->n_aggs * sizeof(vx_type_t));
        if (!t->agg_kinds || !t->agg_types) {
            vx_owner_release(&t->hdr);
            return VX_ERR_OOM;
        }
        memcpy(t->agg_kinds, g->agg_kinds, (size_t)cfg->n_aggs * sizeof(vx_agg_kind_t));
        memcpy(t->agg_types, g->agg_types, (size_t)cfg->n_aggs * sizeof(vx_type_t));
    }

    if (t->is_spilled) {
        /* Flush & transfer spill files; HashAggScan replays one partition at a time */
        for (uint32_t p = 0u; p < VX_HAGG_NPARTS; ++p) {
            if (g->spill_fps[p]) {
                if (fflush(g->spill_fps[p]) != 0 || vx_ha_fseek64(g->spill_fps[p], 0, SEEK_SET) != 0) {
                    vx_owner_release(&t->hdr);
                    return VX_ERR_IO;
                }
            }
            t->spill_fps[p]   = g->spill_fps[p];
            t->spill_bytes[p] = g->spill_bytes[p];
            g->spill_fps[p]   = NULL;
        }
    } else {
        /* Zero-copy handoff of finalized in-memory partition arrays */
        for (uint32_t p = 0u; p < VX_HAGG_NPARTS; ++p) {
            vx_hagg_ht_t *ht = &g->inmem_hts[p];
            t->parts[p].n_groups  = ht->n_groups;
            t->parts[p].mem_bytes = ht->mem_bytes;
            t->parts[p].keys      = ht->keys;
            t->parts[p].aggs      = ht->aggs;
            t->parts[p].strpool   = ht->strpool;
            t->total_groups      += ht->n_groups;

            free(ht->buckets);
            free(ht->hashes);
            memset(ht, 0, sizeof(*ht));
        }
        /* Ungrouped aggregation on empty input still produces 1 row (count=0, others=NULL) */
        if (cfg->n_keys == 0u && t->total_groups == 0ULL) {
            if (cfg->n_aggs > 0u) {
                t->parts[0].aggs = (vx_agg_val_t *)calloc(cfg->n_aggs, sizeof(vx_agg_val_t));
                if (!t->parts[0].aggs) {
                    vx_owner_release(&t->hdr);
                    return VX_ERR_OOM;
                }
            }
            t->parts[0].n_groups = 1u;
            t->total_groups      = 1ULL;
        }
    }

    g->final_table = t;
    return VX_OK;
}

vx_hagg_table_t *vx_hagg_sink_take(void *sink_gstate) {
    vx_hagg_sink_g_t *g = (vx_hagg_sink_g_t *)sink_gstate;
    if (!g) return NULL;
    vx_hagg_table_t *t = g->final_table;
    g->final_table     = NULL;
    return t;
}

static void vx_hagg_destroy_l(void *ls) {
    vx_hagg_sink_l_t *l = (vx_hagg_sink_l_t *)ls;
    if (!l) return;
    vx_hagg_ht_destroy(&l->local_ht);
    free(l->ser_buf);
    free(l->row_keys);
    free(l->key_pools);
    free(l);
}

static void vx_hagg_destroy_g(void *gs) {
    vx_hagg_sink_g_t *g = (vx_hagg_sink_g_t *)gs;
    if (!g) return;
    if (g->final_table) vx_owner_release(&g->final_table->hdr);
    for (uint32_t p = 0u; p < VX_HAGG_NPARTS; ++p) {
        vx_hagg_ht_destroy(&g->inmem_hts[p]);
        if (g->spill_fps[p]) fclose(g->spill_fps[p]);
        pthread_mutex_destroy(&g->part_mu[p]);
    }
    free(g->agg_kinds);
    free(g->agg_types);
    free(g);
}

const vx_sink_vtbl_t VX_SINK_HASH_AGG = {
    .name           = "HashAggSink",
    .init_global    = vx_hagg_init_g,
    .init_local     = vx_hagg_init_l,
    .sink           = vx_hagg_consume,
    .combine        = vx_hagg_combine,
    .finalize       = vx_hagg_finalize,
    .destroy_local  = vx_hagg_destroy_l,
    .destroy_global = vx_hagg_destroy_g
};
