#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "vx_alloc.h"
#include "vx_op.h"

/* Immutable slice plan configuration (layout-compatible with vx_lslice_cfg_t prefix) */
typedef struct vx_slice_cfg {
    uint64_t offset;
    uint64_t limit;
    bool     has_limit;
} vx_slice_cfg_t;

typedef struct vx_slice_gstate {
    _Atomic uint64_t seen;
} vx_slice_gstate_t;

static vx_status_t vx_slice_init_global(const vx_op_t *op, vx_exec_ctx_t *ctx, void **gstate) {
    (void)op;
    (void)ctx;
    vx_slice_gstate_t *gs = (vx_slice_gstate_t *)calloc(1u, sizeof(*gs));
    if (!gs) return VX_ERR_OOM;
    atomic_init(&gs->seen, 0ULL);
    *gstate = gs;
    return VX_OK;
}

static vx_status_t vx_slice_init_local(const vx_op_t *op, vx_exec_ctx_t *ctx,
                                       void *gstate, void **lstate) {
    (void)op;
    (void)ctx;
    (void)gstate;
    *lstate = NULL;
    return VX_OK;
}

static vx_op_res_t vx_slice_execute(const vx_op_t *op, vx_exec_ctx_t *ctx,
                                    void *gstate, void *lstate,
                                    vx_batch_t *in, vx_batch_t *out) {
    (void)lstate;
    const vx_slice_cfg_t *cfg = (const vx_slice_cfg_t *)op->plan_cfg;
    vx_slice_gstate_t    *gs  = (vx_slice_gstate_t *)gstate;

    if (!cfg) {
        vx_batch_forward_shallow(in, out);
        return VX_OP_NEED_MORE_INPUT;
    }

    if (cfg->has_limit && cfg->limit == 0ULL) {
        vx_batch_reset(out);
        if (ctx && ctx->cancelled) {
            atomic_store_explicit(ctx->cancelled, true, memory_order_release);
        }
        return VX_OP_FINISHED;
    }

    const uint64_t limit_end = cfg->has_limit
        ? ((cfg->offset > UINT64_MAX - cfg->limit) ? UINT64_MAX : (cfg->offset + cfg->limit))
        : UINT64_MAX;

    const uint32_t n = in->sel.count;
    if (n == 0u) {
        vx_batch_reset(out);
        if (cfg->has_limit &&
            atomic_load_explicit(&gs->seen, memory_order_relaxed) >= limit_end) {
            if (ctx && ctx->cancelled) {
                atomic_store_explicit(ctx->cancelled, true, memory_order_release);
            }
            return VX_OP_FINISHED;
        }
        return VX_OP_NEED_MORE_INPUT;
    }

    uint64_t start = atomic_fetch_add_explicit(&gs->seen, (uint64_t)n, memory_order_relaxed);
    uint64_t end   = ((uint64_t)n > UINT64_MAX - start) ? UINT64_MAX : (start + (uint64_t)n);

    if (cfg->has_limit && start >= limit_end) {
        vx_batch_reset(out);
        if (ctx && ctx->cancelled) {
            atomic_store_explicit(ctx->cancelled, true, memory_order_release);
        }
        return VX_OP_FINISHED;
    }

    if (end <= cfg->offset) {
        vx_batch_reset(out);
        return VX_OP_NEED_MORE_INPUT;
    }

    uint32_t lo          = (start < cfg->offset) ? (uint32_t)(cfg->offset - start) : 0u;
    uint64_t end_clamped = (cfg->has_limit && end > limit_end) ? limit_end : end;
    uint32_t hi          = (uint32_t)(end_clamped - start);

    vx_batch_forward_shallow(in, out);

    if (lo > 0u || hi < n) {
        uint32_t cnt = hi - lo;
        if (in->sel.is_identity) {
            for (uint32_t i = 0u; i < cnt; ++i) {
                out->sel.idx[i] = lo + i;
            }
        } else {
            memcpy(out->sel.idx, in->sel.idx + lo, (size_t)cnt * sizeof(uint32_t));
        }
        out->sel.count       = cnt;
        out->sel.is_identity = false;
    }

    if (cfg->has_limit && end >= limit_end) {
        if (ctx && ctx->cancelled) {
            atomic_store_explicit(ctx->cancelled, true, memory_order_release);
        }
        return VX_OP_FINISHED;
    }
    return VX_OP_NEED_MORE_INPUT;
}

static void vx_slice_destroy_local(void *lstate) {
    (void)lstate;
}

static void vx_slice_destroy_global(void *gstate) {
    free(gstate);
}

const vx_op_vtbl_t VX_OP_SLICE = {
    .name           = "Slice",
    .init_global    = vx_slice_init_global,
    .init_local     = vx_slice_init_local,
    .execute        = vx_slice_execute,
    .destroy_local  = vx_slice_destroy_local,
    .destroy_global = vx_slice_destroy_global
};

