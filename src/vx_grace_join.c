#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "vx_platform_win32.h"
#include <math.h>
#if !defined(_WIN32)
#include <pthread.h>
#include <unistd.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vx_grace_join.h"

#define VX_GHJ_PART_BUF_CAP (32u * 1024u) /* 32 KiB per worker-local partition buffer */
#define VX_GHJ_IO_BUF_BYTES (16u * 1024u) /* 16 KiB stdio buffer per open spill file */

/* ============================================================================
 * 1. Portable 64-Bit Spill File & Salted Radix Hash Helpers
 * ============================================================================ */
static inline int vx_fseek64(FILE *fp, int64_t off, int whence) {
#if defined(_WIN32)
    return _fseeki64(fp, off, whence);
#else
    return fseeko(fp, (off_t)off, whence);
#endif
}

static FILE *vx_ghj_open_tmp(const char *spill_dir) {
#if !defined(_WIN32)
    const char *dir = (spill_dir && spill_dir[0]) ? spill_dir : "/tmp";
    char        tmpl[512];
    int         n = snprintf(tmpl, sizeof(tmpl), "%s/vex_ghj_XXXXXX", dir);
    if (n <= 0 || (size_t)n >= sizeof(tmpl)) return NULL;

    int fd = mkstemp(tmpl);
    if (fd < 0) return NULL;
    (void)unlink(tmpl); /* OS reclaims automatically on close or SIGKILL */

    FILE *fp = fdopen(fd, "w+b");
    if (!fp) { close(fd); return NULL; }
    (void)setvbuf(fp, NULL, _IOFBF, VX_GHJ_IO_BUF_BYTES);
    return fp;
#else
    char        dir_buf[PATH_MAX];
    const char *dir = spill_dir;
    if (!dir || !dir[0]) {
        DWORD dn = GetTempPathA((DWORD)sizeof(dir_buf), dir_buf);
        if (dn == 0 || dn >= sizeof(dir_buf)) {
            FILE *fp = tmpfile();
            if (fp) (void)setvbuf(fp, NULL, _IOFBF, VX_GHJ_IO_BUF_BYTES);
            return fp;
        }
        dir = dir_buf;
    }
    size_t dlen    = strlen(dir);
    bool   has_sep = (dlen > 0u && (dir[dlen - 1u] == '\\' || dir[dlen - 1u] == '/'));
    char   tmpl[PATH_MAX];
    int    n = snprintf(tmpl, sizeof(tmpl), has_sep ? "%svxghjXXXXXX" : "%s\\vxghjXXXXXX", dir);
    if (n <= 0 || (size_t)n >= sizeof(tmpl) || _mktemp_s(tmpl, sizeof(tmpl)) != 0) return NULL;

    int fd = vx_win32_open(tmpl, _O_RDWR | _O_CREAT | _O_EXCL | _O_TEMPORARY,
                           _S_IREAD | _S_IWRITE);
    if (fd < 0) return NULL;
    FILE *fp = _fdopen(fd, "w+b");
    if (!fp) { close(fd); return NULL; }
    (void)setvbuf(fp, NULL, _IOFBF, VX_GHJ_IO_BUF_BYTES);
    return fp;
#endif
}

static inline uint64_t vx_ghj_mix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static inline uint64_t vx_ghj_hash_combine(uint64_t h, uint64_t k) {
    return vx_ghj_mix64(h ^ (k + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2)));
}

static inline uint64_t vx_ghj_hash_bytes(const uint8_t *p, int32_t len) {
    uint64_t h = 14695981039346656037ULL ^ (uint64_t)(uint32_t)len;
    for (int32_t i = 0; i < len; ++i) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return vx_ghj_mix64(h);
}

static const uint64_t k_ghj_level_salts[VX_GHJ_MAX_DEPTH + 1u] = {
    0x517cc1b727220a95ULL,
    0x9e3779b97f4a7c15ULL,
    0xbf58476d1ce4e5b9ULL,
    0x94d049bb133111ebULL
};

/* Returns false if any join key is NULL or NaN (unmatchable in SQL equi-join). */
static bool vx_ghj_hash_row(const vx_batch_t *in, const vx_ghj_side_cfg_t *side,
                            uint32_t depth, uint32_t r, uint64_t *out_hash) {
    uint64_t h = k_ghj_level_salts[depth <= VX_GHJ_MAX_DEPTH ? depth : VX_GHJ_MAX_DEPTH];

    for (uint32_t k = 0; k < side->nkeys; ++k) {
        uint32_t        pos  = side->key_col_pos[k];
        const vx_vec_t *kc   = &in->cols[side->in_batch_cols[pos]];
        if (!vx_svec_valid(kc, r)) return false;

        uint32_t    vi   = vx_svec_vidx(kc, r);
        const void *base = vx_svec_base(kc);
        uint64_t    kh   = 0;

        switch (side->col_types[pos]) {
        case VX_TYPE_BOOL: kh = vx_ghj_mix64(((const uint8_t *)base)[vi]); break;
        case VX_TYPE_I64:  kh = vx_ghj_mix64((uint64_t)((const int64_t *)base)[vi]); break;
        case VX_TYPE_U64:  kh = vx_ghj_mix64(((const uint64_t *)base)[vi]); break;
        case VX_TYPE_F64: {
            double d = ((const double *)base)[vi];
            if (isnan(d)) return false;
            uint64_t bits = 0;
            if (d != 0.0) memcpy(&bits, &d, sizeof(bits)); /* -0.0 -> +0.0 */
            kh = vx_ghj_mix64(bits);
            break;
        }
        case VX_TYPE_STR: {
            const vx_strview_t *sv = &((const vx_strview_t *)base)[vi];
            const uint8_t      *p  = vx_strview_ptr(sv, kc->strpool);
            kh = vx_ghj_hash_bytes(p, sv->inl.len);
            break;
        }
        }
        h = vx_ghj_hash_combine(h, kh);
    }
    *out_hash = h;
    return true;
}

/* ============================================================================
 * 2. Spill Partition Descriptor & Parallel Radix Partition Sink
 * ============================================================================ */
typedef struct vx_spill_part {
    pthread_mutex_t mu;
    FILE           *fp;    /* lazily opened on first flush -> 0 FDs for empty partitions */
    uint64_t        nrows;
    uint64_t        bytes;
} vx_spill_part_t;

typedef struct vx_spill_part_set {
    vx_spill_part_t parts[VX_GHJ_FANOUT];
    vx_spill_part_t null_part; /* stores NULL/NaN probe rows for LEFT/ANTI */
    const char     *spill_dir;
    uint64_t        total_rows;
    uint64_t        total_bytes;
} vx_spill_part_set_t;

static vx_status_t vx_part_append_bytes(vx_spill_part_t *pt, const char *spill_dir,
                                        const uint8_t *buf, size_t len, uint64_t nrows) {
    if (len == 0) return VX_OK;
    pthread_mutex_lock(&pt->mu);
    if (!pt->fp) {
        pt->fp = vx_ghj_open_tmp(spill_dir);
        if (!pt->fp) {
            pthread_mutex_unlock(&pt->mu);
            return VX_ERR_IO;
        }
    }
    if (fwrite(buf, 1u, len, pt->fp) != len) {
        pthread_mutex_unlock(&pt->mu);
        return VX_ERR_IO;
    }
    pt->nrows += nrows;
    pt->bytes += (uint64_t)len;
    pthread_mutex_unlock(&pt->mu);
    return VX_OK;
}

static void vx_part_set_destroy(vx_spill_part_set_t *ps) {
    if (!ps) return;
    for (uint32_t p = 0; p < VX_GHJ_FANOUT; ++p) {
        if (ps->parts[p].fp) fclose(ps->parts[p].fp);
        pthread_mutex_destroy(&ps->parts[p].mu);
    }
    if (ps->null_part.fp) fclose(ps->null_part.fp);
    pthread_mutex_destroy(&ps->null_part.mu);
    free(ps);
}

static vx_spill_part_set_t *vx_part_set_create(const char *spill_dir) {
    vx_spill_part_set_t *ps = (vx_spill_part_set_t *)calloc(1u, sizeof(*ps));
    if (!ps) return NULL;
    ps->spill_dir = spill_dir;

    uint32_t inited = 0;
    for (uint32_t p = 0; p < VX_GHJ_FANOUT; ++p) {
        if (pthread_mutex_init(&ps->parts[p].mu, NULL) != 0) goto fail;
        inited = p + 1u;
    }
    if (pthread_mutex_init(&ps->null_part.mu, NULL) != 0) goto fail;
    return ps;

fail:
    for (uint32_t p = 0; p < inited; ++p) pthread_mutex_destroy(&ps->parts[p].mu);
    free(ps);
    return NULL;
}

typedef struct vx_radix_sink_cfg {
    const vx_ghj_side_cfg_t *side;
    vx_sort_cfg_t            pack_cfg; /* reuses vx_sort.h row packer */
    uint32_t                 depth;
    bool                     keep_null_keys; /* true only on Probe side for LEFT/ANTI */
    const char              *spill_dir;
} vx_radix_sink_cfg_t;

typedef struct vx_radix_wbuf {
    uint8_t *buf;
    size_t   used;
    size_t   cap;
    uint64_t nrows;
} vx_radix_wbuf_t;

typedef struct vx_radix_lstate {
    const vx_radix_sink_cfg_t *cfg;
    vx_spill_part_set_t       *gset;
    vx_radix_wbuf_t            wbufs[VX_GHJ_FANOUT + 1u]; /* index 64 = null_part */
} vx_radix_lstate_t;

static vx_status_t vx_radix_flush_wbuf(vx_radix_lstate_t *l, uint32_t slot) {
    vx_radix_wbuf_t *wb = &l->wbufs[slot];
    if (wb->used == 0) return VX_OK;

    vx_spill_part_t *dst = (slot == VX_GHJ_FANOUT)
        ? &l->gset->null_part : &l->gset->parts[slot];
    vx_status_t st = vx_part_append_bytes(dst, l->cfg->spill_dir, wb->buf, wb->used, wb->nrows);
    wb->used  = 0;
    wb->nrows = 0;
    return st;
}

static vx_status_t vx_radix_init_g(const vx_sink_t *sk, vx_exec_ctx_t *ctx, void **gs) {
    (void)ctx;
    const vx_radix_sink_cfg_t *cfg = (const vx_radix_sink_cfg_t *)sk->plan_cfg;
    vx_spill_part_set_t       *ps  = vx_part_set_create(cfg->spill_dir);
    if (!ps) return VX_ERR_OOM;
    *gs = ps;
    return VX_OK;
}

static vx_status_t vx_radix_init_l(const vx_sink_t *sk, vx_exec_ctx_t *ctx, void *gs, void **ls) {
    (void)ctx;
    vx_radix_lstate_t *l = (vx_radix_lstate_t *)calloc(1u, sizeof(*l));
    if (!l) return VX_ERR_OOM;
    l->cfg  = (const vx_radix_sink_cfg_t *)sk->plan_cfg;
    l->gset = (vx_spill_part_set_t *)gs;
    *ls     = l;
    return VX_OK;
}

static vx_op_res_t vx_radix_consume(const vx_sink_t *sk, vx_exec_ctx_t *ctx,
                                    void *gs, void *ls, vx_batch_t *in) {
    (void)sk; (void)gs;
    if (in->sel.count == 0) return VX_OP_NEED_MORE_INPUT;

    vx_radix_lstate_t         *l    = (vx_radix_lstate_t *)ls;
    const vx_radix_sink_cfg_t *cfg  = l->cfg;
    const vx_ghj_side_cfg_t   *side = cfg->side;

    /* Step 1: Materialize ONLY join keys first */
    for (uint32_t k = 0; k < side->nkeys; ++k) {
        uint32_t    pos = side->key_col_pos[k];
        vx_status_t st  = vx_batch_materialize_col(in, side->in_batch_cols[pos],
                                                   side->in_table_cols[pos], ctx->scratch);
        if (st != VX_OK) return (st == VX_ERR_OOM) ? VX_OP_OOM : VX_OP_ERR;
    }

    uint32_t live_rows[VX_BATCH_CAP];
    uint8_t  live_slot[VX_BATCH_CAP];
    uint32_t live_n = 0;

    const uint32_t n  = in->sel.count;
    const bool     id = in->sel.is_identity;

    for (uint32_t i = 0; i < n; ++i) {
        uint32_t r = id ? i : in->sel.idx[i];
        uint64_t h = 0;
        if (vx_ghj_hash_row(in, side, cfg->depth, r, &h)) {
            live_rows[live_n] = r;
            live_slot[live_n] = (uint8_t)((h >> 58) & (VX_GHJ_FANOUT - 1u));
            live_n++;
        } else if (cfg->keep_null_keys) {
            live_rows[live_n] = r;
            live_slot[live_n] = (uint8_t)VX_GHJ_FANOUT; /* null_part */
            live_n++;
        }
    }

    if (live_n == 0) return VX_OP_NEED_MORE_INPUT; /* skip payload columns completely */

    /* Step 2: Late-materialize remaining payload columns only when >= 1 row survives */
    for (uint32_t c = 0; c < side->ncols; ++c) {
        vx_status_t st = vx_batch_materialize_col(in, side->in_batch_cols[c],
                                                  side->in_table_cols[c], ctx->scratch);
        if (st != VX_OK) return (st == VX_ERR_OOM) ? VX_OP_OOM : VX_OP_ERR;
    }

    /* Step 3: Pack surviving rows into per-partition staging buffers, flushing at 32 KiB */
    for (uint32_t i = 0; i < live_n; ++i) {
        uint32_t         r    = live_rows[i];
        uint32_t         slot = live_slot[i];
        uint32_t         sb   = 0;
        size_t           tot  = vx_sort_row_measure(&cfg->pack_cfg, in, r, &sb);
        vx_radix_wbuf_t *wb   = &l->wbufs[slot];

        if (wb->used > 0 && wb->used + tot > wb->cap) {
            vx_status_t st = vx_radix_flush_wbuf(l, slot);
            if (st != VX_OK) return VX_OP_ERR;
        }
        if (tot > wb->cap) {
            size_t   ncap = (tot > VX_GHJ_PART_BUF_CAP) ? tot : VX_GHJ_PART_BUF_CAP;
            uint8_t *nb   = (uint8_t *)realloc(wb->buf, ncap);
            if (!nb) return VX_OP_OOM;
            wb->buf = nb;
            wb->cap = ncap;
        }

        vx_sort_row_pack(&cfg->pack_cfg, in, r, tot, sb, (vx_sort_row_t *)(wb->buf + wb->used));
        wb->used += tot;
        wb->nrows++;
    }

    return VX_OP_NEED_MORE_INPUT;
}

static vx_status_t vx_radix_combine(const vx_sink_t *sk, vx_exec_ctx_t *ctx, void *gs, void *ls) {
    (void)sk; (void)ctx; (void)gs;
    vx_radix_lstate_t *l = (vx_radix_lstate_t *)ls;
    for (uint32_t slot = 0; slot <= VX_GHJ_FANOUT; ++slot) {
        vx_status_t st = vx_radix_flush_wbuf(l, slot);
        if (st != VX_OK) return st;
    }
    return VX_OK;
}

static vx_status_t vx_radix_finalize(const vx_sink_t *sk, vx_exec_ctx_t *ctx, void *gs) {
    (void)sk; (void)ctx;
    vx_spill_part_set_t *ps = (vx_spill_part_set_t *)gs;
    for (uint32_t p = 0; p < VX_GHJ_FANOUT; ++p) {
        if (ps->parts[p].fp) {
            if (fflush(ps->parts[p].fp) != 0 || vx_fseek64(ps->parts[p].fp, 0, SEEK_SET) != 0) {
                return VX_ERR_IO;
            }
        }
        ps->total_rows  += ps->parts[p].nrows;
        ps->total_bytes += ps->parts[p].bytes;
    }
    if (ps->null_part.fp) {
        if (fflush(ps->null_part.fp) != 0 || vx_fseek64(ps->null_part.fp, 0, SEEK_SET) != 0) {
            return VX_ERR_IO;
        }
    }
    return VX_OK;
}

static void vx_radix_destroy_l(void *ls) {
    vx_radix_lstate_t *l = (vx_radix_lstate_t *)ls;
    if (!l) return;
    for (uint32_t slot = 0; slot <= VX_GHJ_FANOUT; ++slot) free(l->wbufs[slot].buf);
    free(l);
}

static void vx_radix_destroy_g(void *gs) {
    vx_part_set_destroy((vx_spill_part_set_t *)gs);
}

static const vx_sink_vtbl_t VX_SINK_RADIX_PART = {
    .name           = "RadixPartitionSink",
    .init_global    = vx_radix_init_g,
    .init_local     = vx_radix_init_l,
    .sink           = vx_radix_consume,
    .combine        = vx_radix_combine,
    .finalize       = vx_radix_finalize,
    .destroy_local  = vx_radix_destroy_l,
    .destroy_global = vx_radix_destroy_g
};

/* ============================================================================
 * 3. Parallel Spill Partition Scanner (supports optional work_mem chunk cap)
 * ============================================================================ */
typedef struct vx_spill_scan_cfg {
    vx_spill_part_t *part;
    vx_sort_cfg_t    unpack_cfg;
    size_t           chunk_budget_bytes; /* 0 = scan entire file; >0 = stop after budget */
    bool             rewind_on_init;
    bool            *out_hit_eof;        /* optional: set true once fp reaches EOF */
} vx_spill_scan_cfg_t;

typedef struct vx_spill_scan_g {
    pthread_mutex_t  mu;
    FILE            *fp;
    size_t           min_row_size;
    size_t           bytes_read;
    size_t           budget;
    bool             eof;
    bool            *out_hit_eof;
} vx_spill_scan_g_t;

static vx_status_t vx_sscan_init_g(const vx_source_t *s, vx_exec_ctx_t *ctx, void **gs) {
    (void)ctx;
    const vx_spill_scan_cfg_t *cfg = (const vx_spill_scan_cfg_t *)s->plan_cfg;
    vx_spill_scan_g_t         *g   = (vx_spill_scan_g_t *)calloc(1u, sizeof(*g));
    if (!g) return VX_ERR_OOM;

    if (pthread_mutex_init(&g->mu, NULL) != 0) { free(g); return VX_ERR_OOM; }
    g->fp           = cfg->part ? cfg->part->fp : NULL;
    g->min_row_size = vx_sr_str_off(cfg->unpack_cfg.ncols);
    g->budget       = cfg->chunk_budget_bytes;
    g->eof          = (!g->fp || cfg->part->nrows == 0);
    g->out_hit_eof  = cfg->out_hit_eof;

    if (!g->eof && cfg->rewind_on_init) {
        if (vx_fseek64(g->fp, 0, SEEK_SET) != 0) {
            pthread_mutex_destroy(&g->mu);
            free(g);
            return VX_ERR_IO;
        }
    }
    if (g->eof && g->out_hit_eof) *g->out_hit_eof = true;
    *gs = g;
    return VX_OK;
}

static vx_status_t vx_sscan_init_l(const vx_source_t *s, vx_exec_ctx_t *c, void *g, void **l) {
    (void)s; (void)c; (void)g; *l = NULL; return VX_OK;
}

static vx_op_res_t vx_sscan_next(const vx_source_t *s, vx_exec_ctx_t *ctx,
                                 void *gs, void *ls, vx_batch_t *out) {
    (void)ls;
    const vx_spill_scan_cfg_t *cfg = (const vx_spill_scan_cfg_t *)s->plan_cfg;
    vx_spill_scan_g_t         *g   = (vx_spill_scan_g_t *)gs;

    const vx_sort_row_t *rows[VX_BATCH_CAP];
    uint32_t             cnt = 0;

    pthread_mutex_lock(&g->mu);
    if (g->eof || (g->budget > 0 && g->bytes_read >= g->budget)) {
        pthread_mutex_unlock(&g->mu);
        return VX_OP_FINISHED;
    }

    while (cnt < VX_BATCH_CAP) {
        if (g->budget > 0 && cnt > 0 && g->bytes_read >= g->budget) break;

        vx_sort_row_t hdr;
        size_t got = fread(&hdr, 1u, sizeof(hdr), g->fp);
        if (got == 0) {
            if (ferror(g->fp)) {
                pthread_mutex_unlock(&g->mu);
                return VX_OP_ERR;
            }
            g->eof = true;
            if (g->out_hit_eof) *g->out_hit_eof = true;
            break;
        }
        if (got != sizeof(hdr) || hdr.total_bytes < g->min_row_size) {
            pthread_mutex_unlock(&g->mu);
            return VX_OP_ERR;
        }

        uint8_t *dst = (uint8_t *)vx_arena_alloc_aligned(ctx->scratch, hdr.total_bytes, 8u);
        if (!dst) {
            pthread_mutex_unlock(&g->mu);
            return VX_OP_OOM;
        }
        memcpy(dst, &hdr, sizeof(hdr));
        size_t rem = hdr.total_bytes - sizeof(hdr);
        if (rem > 0 && fread(dst + sizeof(hdr), 1u, rem, g->fp) != rem) {
            pthread_mutex_unlock(&g->mu);
            return VX_OP_ERR;
        }

        rows[cnt++]    = (const vx_sort_row_t *)dst;
        g->bytes_read += hdr.total_bytes + 24u; /* include estimated HT overhead */
    }
    pthread_mutex_unlock(&g->mu);

    if (cnt == 0) return VX_OP_FINISHED;

    vx_status_t st = vx_sort_unpack_batch(&cfg->unpack_cfg, rows, cnt, ctx->scratch, out);
    return (st == VX_OK) ? VX_OP_HAVE_MORE_OUTPUT
                         : ((st == VX_ERR_OOM) ? VX_OP_OOM : VX_OP_ERR);
}

static void vx_sscan_destroy_l(void *ls) { (void)ls; }
static void vx_sscan_destroy_g(void *gs) {
    vx_spill_scan_g_t *g = (vx_spill_scan_g_t *)gs;
    if (!g) return;
    pthread_mutex_destroy(&g->mu);
    free(g);
}

static const vx_source_vtbl_t VX_SOURCE_SPILL_SCAN = {
    .name           = "SpillPartScan",
    .init_global    = vx_sscan_init_g,
    .init_local     = vx_sscan_init_l,
    .next_batch     = vx_sscan_next,
    .destroy_local  = vx_sscan_destroy_l,
    .destroy_global = vx_sscan_destroy_g
};

/* ============================================================================
 * 4. BorrowSink Adapter (Streams All 64 Partitions Into One Final M12 Sink)
 * ============================================================================ */
typedef struct vx_borrow_sink_cfg {
    const vx_sink_t *inner;
    void            *shared_gstate;
} vx_borrow_sink_cfg_t;

typedef struct vx_bsink_lwrap {
    const vx_sink_t *inner;
    void            *inner_l;
} vx_bsink_lwrap_t;

static vx_status_t vx_bsink_init_g(const vx_sink_t *sk, vx_exec_ctx_t *ctx, void **gs) {
    (void)ctx;
    *gs = ((const vx_borrow_sink_cfg_t *)sk->plan_cfg)->shared_gstate;
    return VX_OK;
}
static vx_status_t vx_bsink_init_l_safe(const vx_sink_t *sk, vx_exec_ctx_t *ctx,
                                        void *gs, void **ls) {
    const vx_sink_t  *in = ((const vx_borrow_sink_cfg_t *)sk->plan_cfg)->inner;
    vx_bsink_lwrap_t *w  = (vx_bsink_lwrap_t *)malloc(sizeof(*w));
    if (!w) return VX_ERR_OOM;
    w->inner   = in;
    w->inner_l = NULL;
    vx_status_t st = in->vtbl->init_local(in, ctx, gs, &w->inner_l);
    if (st != VX_OK) { free(w); return st; }
    *ls = w;
    return VX_OK;
}
static vx_op_res_t vx_bsink_consume_safe(const vx_sink_t *sk, vx_exec_ctx_t *ctx,
                                         void *gs, void *ls, vx_batch_t *b) {
    (void)sk;
    vx_bsink_lwrap_t *w = (vx_bsink_lwrap_t *)ls;
    return w->inner->vtbl->sink(w->inner, ctx, gs, w->inner_l, b);
}
static vx_status_t vx_bsink_combine_safe(const vx_sink_t *sk, vx_exec_ctx_t *ctx,
                                         void *gs, void *ls) {
    (void)sk;
    vx_bsink_lwrap_t *w = (vx_bsink_lwrap_t *)ls;
    return w->inner->vtbl->combine(w->inner, ctx, gs, w->inner_l);
}
static vx_status_t vx_bsink_finalize(const vx_sink_t *sk, vx_exec_ctx_t *ctx, void *gs) {
    (void)sk; (void)ctx; (void)gs; return VX_OK; /* caller finalizes once after all 64 parts */
}
static void vx_bsink_destroy_l_safe(void *ls) {
    vx_bsink_lwrap_t *w = (vx_bsink_lwrap_t *)ls;
    if (!w) return;
    w->inner->vtbl->destroy_local(w->inner_l);
    free(w);
}
static void vx_bsink_destroy_g(void *gs) { (void)gs; } /* owned by orchestrator */

static const vx_sink_vtbl_t VX_SINK_BORROW = {
    .name           = "BorrowSink",
    .init_global    = vx_bsink_init_g,
    .init_local     = vx_bsink_init_l_safe,
    .sink           = vx_bsink_consume_safe,
    .combine        = vx_bsink_combine_safe,
    .finalize       = vx_bsink_finalize,
    .destroy_local  = vx_bsink_destroy_l_safe,
    .destroy_global = vx_bsink_destroy_g
};

/* ============================================================================
 * 5. Single-Partition Build + Probe Execution (Reusing M12 Operators)
 * ============================================================================ */
static void vx_ghj_destroy_empty_ht(vx_owner_t *o) {
    vx_hj_table_t *ht = (vx_hj_table_t *)o;
    free(ht->pay_cols);
    free(ht);
}

/* Allocates a zero-row vx_hj_table_t with typed pay_cols[] for empty LEFT/ANTI probes. */
static vx_hj_table_t *vx_ghj_create_empty_ht(const vx_ghj_side_cfg_t *build_side) {
    vx_hj_table_t *ht = (vx_hj_table_t *)calloc(1u, sizeof(*ht));
    if (!ht) return NULL;
    vx_owner_init(&ht->hdr, VX_OWN_JOIN_HT, vx_ghj_destroy_empty_ht);
    ht->nkeys          = build_side->nkeys;
    ht->n_payload_cols = build_side->ncols;
    if (build_side->ncols > 0) {
        ht->pay_cols = (vx_hj_col_t *)calloc(build_side->ncols, sizeof(*ht->pay_cols));
        if (!ht->pay_cols) { free(ht); return NULL; }
        for (uint32_t c = 0; c < build_side->ncols; ++c) {
            ht->pay_cols[c].type = build_side->col_types[c];
        }
    }
    return ht;
}

static vx_status_t vx_ghj_probe_with_ht(const vx_ghj_cfg_t *cfg,
                                        const vx_ghj_side_cfg_t *probe_side,
                                        vx_spill_part_t *probe_part,
                                        vx_hj_table_t *ht, bool swapped,
                                        vx_pool_t *pool, vx_exec_ctx_t *root_ctx,
                                        void *final_sink_g) {
    vx_join_key_t *pkeys = (vx_join_key_t *)calloc(probe_side->nkeys, sizeof(*pkeys));
    vx_hj_out_col_t *ocols = (vx_hj_out_col_t *)calloc(cfg->n_out_cols, sizeof(*ocols));
    vx_op_t *ops = (vx_op_t *)calloc(1u + cfg->n_post_ops, sizeof(*ops));
    if (!pkeys || !ocols || !ops) {
        free(pkeys); free(ocols); free(ops);
        return VX_ERR_OOM;
    }

    for (uint32_t k = 0; k < probe_side->nkeys; ++k) {
        uint32_t pos = probe_side->key_col_pos[k];
        pkeys[k] = (vx_join_key_t){
            .type          = probe_side->col_types[pos],
            .batch_col_idx = pos,
            .table_col_idx = pos
        };
    }
    for (uint32_t c = 0; c < cfg->n_out_cols; ++c) {
        ocols[c] = cfg->out_cols[c];
        if (swapped) ocols[c].from_build = !ocols[c].from_build;
    }

    vx_spill_scan_cfg_t pscan_cfg = {
        .part               = probe_part,
        .unpack_cfg         = { .ncols = probe_side->ncols, .col_types = probe_side->col_types },
        .chunk_budget_bytes = 0,
        .rewind_on_init     = true,
        .out_hit_eof        = NULL
    };

    vx_hj_probe_cfg_t probe_cfg = {
        .join_type  = cfg->join_type,
        .ht         = ht,
        .probe_keys = pkeys,
        .nkeys      = probe_side->nkeys,
        .out_cols   = ocols,
        .n_out_cols = cfg->n_out_cols
    };

    ops[0] = (vx_op_t){
        .vtbl      = &VX_OP_HASH_JOIN_PROBE,
        .out_types = cfg->out_types,
        .out_ncols = cfg->n_out_cols,
        .plan_cfg  = &probe_cfg
    };
    for (uint32_t i = 0; i < cfg->n_post_ops; ++i) ops[1u + i] = cfg->post_ops[i];

    vx_borrow_sink_cfg_t bcfg = { .inner = &cfg->final_sink, .shared_gstate = final_sink_g };
    vx_pipeline_t pipe = {
        .source = {
            .vtbl      = &VX_SOURCE_SPILL_SCAN,
            .out_types = probe_side->col_types,
            .out_ncols = probe_side->ncols,
            .plan_cfg  = &pscan_cfg
        },
        .ops   = ops,
        .n_ops = 1u + cfg->n_post_ops,
        .sink  = { .vtbl = &VX_SINK_BORROW, .plan_cfg = &bcfg }
    };

    void       *ignored_g = NULL;
    vx_status_t st        = vx_pipeline_execute(&pipe, pool, root_ctx, &ignored_g);

    free(pkeys);
    free(ocols);
    free(ops);
    return st;
}

static vx_status_t vx_ghj_build_and_probe_direct(const vx_ghj_cfg_t *cfg,
                                                 const vx_ghj_side_cfg_t *build_side,
                                                 const vx_ghj_side_cfg_t *probe_side,
                                                 vx_spill_part_t *build_part,
                                                 vx_spill_part_t *probe_part,
                                                 bool swapped, size_t chunk_budget,
                                                 vx_pool_t *pool, vx_exec_ctx_t *root_ctx,
                                                 void *final_sink_g) {
    vx_join_key_t *bkeys = (vx_join_key_t *)calloc(build_side->nkeys, sizeof(*bkeys));
    uint32_t      *pcols = (uint32_t *)calloc(build_side->ncols ? build_side->ncols : 1u,
                                              sizeof(*pcols));
    if (!bkeys || !pcols) { free(bkeys); free(pcols); return VX_ERR_OOM; }

    for (uint32_t k = 0; k < build_side->nkeys; ++k) {
        uint32_t pos = build_side->key_col_pos[k];
        bkeys[k] = (vx_join_key_t){
            .type          = build_side->col_types[pos],
            .batch_col_idx = pos,
            .table_col_idx = pos
        };
    }
    for (uint32_t c = 0; c < build_side->ncols; ++c) pcols[c] = c;

    vx_hj_build_cfg_t bcfg = {
        .keys               = bkeys,
        .nkeys              = build_side->nkeys,
        .payload_batch_cols = pcols,
        .payload_table_cols = pcols,
        .payload_types      = build_side->col_types,
        .n_payload_cols     = build_side->ncols
    };

    if (build_part->fp && vx_fseek64(build_part->fp, 0, SEEK_SET) != 0) {
        free(bkeys); free(pcols);
        return VX_ERR_IO;
    }

    vx_status_t st      = VX_OK;
    bool        hit_eof = false;

    do {
        vx_spill_scan_cfg_t bscan_cfg = {
            .part               = build_part,
            .unpack_cfg         = { .ncols = build_side->ncols, .col_types = build_side->col_types },
            .chunk_budget_bytes = chunk_budget,
            .rewind_on_init     = false,
            .out_hit_eof        = &hit_eof
        };
        vx_pipeline_t bpipe = {
            .source = {
                .vtbl      = &VX_SOURCE_SPILL_SCAN,
                .out_types = build_side->col_types,
                .out_ncols = build_side->ncols,
                .plan_cfg  = &bscan_cfg
            },
            .ops   = NULL,
            .n_ops = 0,
            .sink  = { .vtbl = &VX_SINK_HASH_JOIN_BUILD, .plan_cfg = &bcfg }
        };

        void *bg = NULL;
        st = vx_pipeline_execute(&bpipe, pool, root_ctx, &bg);
        if (st != VX_OK) break;

        vx_hj_table_t *ht = vx_hj_build_take(bg);
        if (ht->nrows > 0) {
            st = vx_ghj_probe_with_ht(cfg, probe_side, probe_part, ht, swapped,
                                      pool, root_ctx, final_sink_g);
        }
        vx_owner_release(&ht->hdr);
    } while (st == VX_OK && chunk_budget > 0 && !hit_eof);

    free(bkeys);
    free(pcols);
    return st;
}

/* ============================================================================
 * 6. Recursive Partition Driver & Top-Level Orchestrator
 * ============================================================================ */
static vx_status_t vx_ghj_partition_stream(const vx_ghj_side_cfg_t *side, uint32_t depth,
                                           bool keep_null_keys, const char *spill_dir,
                                           vx_pool_t *pool, vx_exec_ctx_t *root_ctx,
                                           vx_spill_part_set_t **out_set) {
    vx_radix_sink_cfg_t rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.side                   = side;
    rcfg.pack_cfg.ncols         = side->ncols;
    rcfg.pack_cfg.col_types     = side->col_types;
    rcfg.pack_cfg.batch_col_ids = side->in_batch_cols;
    rcfg.pack_cfg.table_col_ids = side->in_table_cols;
    rcfg.depth                  = depth;
    rcfg.keep_null_keys         = keep_null_keys;
    rcfg.spill_dir              = spill_dir;

    vx_pipeline_t pipe = {
        .source = side->source,
        .ops    = side->pre_ops,
        .n_ops  = side->n_pre_ops,
        .sink   = { .vtbl = &VX_SINK_RADIX_PART, .plan_cfg = &rcfg }
    };

    void       *gs = NULL;
    vx_status_t st = vx_pipeline_execute(&pipe, pool, root_ctx, &gs);
    if (st != VX_OK) return st;
    *out_set = (vx_spill_part_set_t *)gs;
    return VX_OK;
}

static vx_status_t vx_ghj_repartition_one(const vx_ghj_side_cfg_t *orig_side,
                                          vx_spill_part_t *src_part, uint32_t next_depth,
                                          const char *spill_dir, vx_pool_t *pool,
                                          vx_exec_ctx_t *root_ctx, vx_spill_part_set_t **out_set) {
    uint32_t *id_cols = (uint32_t *)malloc((orig_side->ncols ? orig_side->ncols : 1u) * sizeof(uint32_t));
    if (!id_cols) return VX_ERR_OOM;
    for (uint32_t c = 0; c < orig_side->ncols; ++c) id_cols[c] = c;

    vx_spill_scan_cfg_t scfg = {
        .part               = src_part,
        .unpack_cfg         = { .ncols = orig_side->ncols, .col_types = orig_side->col_types },
        .chunk_budget_bytes = 0,
        .rewind_on_init     = true,
        .out_hit_eof        = NULL
    };

    vx_ghj_side_cfg_t sub_side = {
        .source = {
            .vtbl      = &VX_SOURCE_SPILL_SCAN,
            .out_types = orig_side->col_types,
            .out_ncols = orig_side->ncols,
            .plan_cfg  = &scfg
        },
        .pre_ops       = NULL,
        .n_pre_ops     = 0,
        .ncols         = orig_side->ncols,
        .col_types     = orig_side->col_types,
        .in_batch_cols = id_cols,
        .in_table_cols = id_cols,
        .key_col_pos   = orig_side->key_col_pos,
        .nkeys         = orig_side->nkeys
    };

    /* NULL/NaN keys were already separated at depth 0 */
    vx_status_t st = vx_ghj_partition_stream(&sub_side, next_depth, false, spill_dir,
                                             pool, root_ctx, out_set);
    free(id_cols);
    return st;
}

static vx_status_t vx_ghj_solve_pair(const vx_ghj_cfg_t *cfg,
                                     vx_spill_part_t *probe_part, vx_spill_part_t *build_part,
                                     uint32_t depth, size_t work_mem,
                                     vx_pool_t *pool, vx_exec_ctx_t *root_ctx,
                                     void *final_sink_g) {
    if (probe_part->nrows == 0) return VX_OK;

    /* Empty build partition fast paths */
    if (build_part->nrows == 0) {
        if (cfg->join_type == VX_JOIN_INNER || cfg->join_type == VX_JOIN_SEMI) {
            return VX_OK;
        }
        vx_hj_table_t *empty_ht = vx_ghj_create_empty_ht(&cfg->build_side);
        if (!empty_ht) return VX_ERR_OOM;
        vx_status_t st = vx_ghj_probe_with_ht(cfg, &cfg->probe_side, probe_part, empty_ht,
                                              false, pool, root_ctx, final_sink_g);
        vx_owner_release(&empty_ht->hdr);
        return st;
    }

    /* Per-partition smaller-side build selection for VX_JOIN_INNER */
    bool                     swapped    = false;
    const vx_ghj_side_cfg_t *b_side     = &cfg->build_side;
    const vx_ghj_side_cfg_t *p_side     = &cfg->probe_side;
    vx_spill_part_t         *b_part     = build_part;
    vx_spill_part_t         *p_part     = probe_part;

    if (cfg->join_type == VX_JOIN_INNER && cfg->allow_build_swap &&
        probe_part->bytes < build_part->bytes) {
        swapped = true;
        b_side  = &cfg->probe_side;
        p_side  = &cfg->build_side;
        b_part  = probe_part;
        p_part  = build_part;
    }

    /* Estimate in-memory vx_hj_table_t footprint (~24B hash/chain overhead per row) */
    uint64_t est_ht_bytes = b_part->bytes + b_part->nrows * 24ULL;
    if (est_ht_bytes <= (uint64_t)work_mem && b_part->nrows < (uint64_t)(UINT32_MAX - 1u)) {
        return vx_ghj_build_and_probe_direct(cfg, b_side, p_side, b_part, p_part,
                                             swapped, 0u, pool, root_ctx, final_sink_g);
    }

    /* Overflow path 1: Recursive salted radix repartitioning (handles hash skew) */
    if (depth < VX_GHJ_MAX_DEPTH) {
        vx_spill_part_set_t *sub_probe = NULL;
        vx_spill_part_set_t *sub_build = NULL;

        vx_status_t st = vx_ghj_repartition_one(&cfg->probe_side, probe_part, depth + 1u,
                                                cfg->spill_dir, pool, root_ctx, &sub_probe);
        if (st == VX_OK) {
            st = vx_ghj_repartition_one(&cfg->build_side, build_part, depth + 1u,
                                        cfg->spill_dir, pool, root_ctx, &sub_build);
        }
        for (uint32_t p = 0; st == VX_OK && p < VX_GHJ_FANOUT; ++p) {
            st = vx_ghj_solve_pair(cfg, &sub_probe->parts[p], &sub_build->parts[p],
                                   depth + 1u, work_mem, pool, root_ctx, final_sink_g);
        }
        vx_part_set_destroy(sub_probe);
        vx_part_set_destroy(sub_build);
        return st;
    }

    /* Overflow path 2: Max-depth single-key skew fallback */
    if (cfg->join_type == VX_JOIN_INNER) {
        /* Chunked build-probe stays strictly inside work_mem with exact INNER semantics */
        return vx_ghj_build_and_probe_direct(cfg, b_side, p_side, b_part, p_part,
                                             swapped, work_mem, pool, root_ctx, final_sink_g);
    }
    return VX_ERR_MEMLIM; /* single-key LEFT/SEMI/ANTI skew exceeded work_mem */
}

vx_status_t vx_grace_hash_join_execute(const vx_ghj_cfg_t *cfg, vx_pool_t *pool,
                                       vx_exec_ctx_t *root_ctx, void **out_sink_gstate) {
    if (!cfg || !root_ctx || !out_sink_gstate) return VX_ERR_INVALID;
    *out_sink_gstate = NULL;

    const size_t work_mem = (root_ctx->work_mem_bytes >= VX_GHJ_MIN_WORK_MEM)
                                ? root_ctx->work_mem_bytes : VX_GHJ_MIN_WORK_MEM;
    const bool keep_nulls = (cfg->join_type == VX_JOIN_LEFT || cfg->join_type == VX_JOIN_ANTI);

    vx_spill_part_set_t *build_parts = NULL;
    vx_spill_part_set_t *probe_parts = NULL;
    void                *final_g     = NULL;
    bool                 sink_inited = false;

    /* Phase 1: Partition Build and Probe inputs in parallel into 64 radix spill files */
    vx_status_t st = vx_ghj_partition_stream(&cfg->build_side, 0u, false, cfg->spill_dir,
                                             pool, root_ctx, &build_parts);
    if (st != VX_OK) goto cleanup;

    st = vx_ghj_partition_stream(&cfg->probe_side, 0u, keep_nulls, cfg->spill_dir,
                                 pool, root_ctx, &probe_parts);
    if (st != VX_OK) goto cleanup;

    /* Phase 2: Initialize downstream final_sink ONCE across all 64 partitions */
    st = cfg->final_sink.vtbl->init_global(&cfg->final_sink, root_ctx, &final_g);
    if (st != VX_OK) goto cleanup;
    sink_inited = true;

    /* Phase 3: Join each partition pair p = 0..63, freeing partition FDs immediately after use */
    for (uint32_t p = 0; st == VX_OK && p < VX_GHJ_FANOUT; ++p) {
        st = vx_ghj_solve_pair(cfg, &probe_parts->parts[p], &build_parts->parts[p],
                               0u, work_mem, pool, root_ctx, final_g);
        if (probe_parts->parts[p].fp) { fclose(probe_parts->parts[p].fp); probe_parts->parts[p].fp = NULL; }
        if (build_parts->parts[p].fp) { fclose(build_parts->parts[p].fp); build_parts->parts[p].fp = NULL; }
    }

    /* Phase 4: Emit NULL/NaN probe rows for LEFT / ANTI joins against an empty HT */
    if (st == VX_OK && keep_nulls && probe_parts->null_part.nrows > 0) {
        vx_hj_table_t *empty_ht = vx_ghj_create_empty_ht(&cfg->build_side);
        if (!empty_ht) {
            st = VX_ERR_OOM;
        } else {
            st = vx_ghj_probe_with_ht(cfg, &cfg->probe_side, &probe_parts->null_part,
                                      empty_ht, false, pool, root_ctx, final_g);
            vx_owner_release(&empty_ht->hdr);
        }
    }

    if (st == VX_OK) {
        st = cfg->final_sink.vtbl->finalize(&cfg->final_sink, root_ctx, final_g);
    }

cleanup:
    vx_part_set_destroy(probe_parts);
    vx_part_set_destroy(build_parts);

    if (st != VX_OK) {
        if (sink_inited) cfg->final_sink.vtbl->destroy_global(final_g);
        return st;
    }
    *out_sink_gstate = final_g;
    return VX_OK;
}

