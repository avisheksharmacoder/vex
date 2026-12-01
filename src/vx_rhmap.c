#include "vx_rhmap.h"
#include "vx_db.h"
#include "vx_alloc.h"

#include <stdlib.h>
#include <string.h>

#define VX_PK_SHARDS   128u
#define VX_PK_VAL_TOMB UINT64_MAX

static inline bool is_pow2(size_t v) {
    return v != 0 && (v & (v - 1)) == 0;
}

static inline uint64_t rh_hash(uint64_t k) {
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return k;
}

static bool rh_alloc_slots(size_t cap, vx_rh_slot_t **out) {
    void  *mem   = NULL;
    size_t bytes = cap * sizeof(vx_rh_slot_t);
    if (vx_aligned_alloc_posix(&mem, 64u, bytes) != 0 || !mem) {
        return false;
    }
    memset(mem, 0, bytes);
    *out = (vx_rh_slot_t *)mem;
    return true;
}

bool vx_rhmap_init(vx_rhmap_t *m, size_t initial_cap_pow2) {
    if (!m || initial_cap_pow2 < 2 || !is_pow2(initial_cap_pow2)) {
        return false;
    }
    vx_rh_slot_t *slots = NULL;
    if (!rh_alloc_slots(initial_cap_pow2, &slots)) {
        return false;
    }
    m->slots = slots;
    m->cap   = initial_cap_pow2;
    m->mask  = initial_cap_pow2 - 1u;
    m->len   = 0;
    return true;
}

void vx_rhmap_destroy(vx_rhmap_t *m) {
    if (!m) return;
    vx_aligned_free(m->slots);
    m->slots = NULL;
    m->cap   = 0;
    m->mask  = 0;
    m->len   = 0;
}

vx_rhmap_t *vx_rhmap_clone(const vx_rhmap_t *src) {
    if (!src || !src->slots || src->cap == 0) {
        return NULL;
    }
    vx_rhmap_t *dst = (vx_rhmap_t *)calloc(1u, sizeof(vx_rhmap_t));
    if (!dst) return NULL;
    if (!rh_alloc_slots(src->cap, &dst->slots)) {
        free(dst);
        return NULL;
    }
    memcpy(dst->slots, src->slots, src->cap * sizeof(vx_rh_slot_t));
    dst->cap  = src->cap;
    dst->mask = src->mask;
    dst->len  = src->len;
    return dst;
}

static void rh_insert_raw(vx_rhmap_t *m, uint64_t key, uint64_t val) {
    vx_rh_slot_t cur = { .key = key, .val = val, .psl = 1u, ._pad = 0u };
    size_t       idx = (size_t)rh_hash(key) & m->mask;

    for (;;) {
        vx_rh_slot_t *slot = &m->slots[idx];
        if (slot->psl == 0u) {
            *slot = cur;
            m->len++;
            return;
        }
        if (slot->key == cur.key) {
            slot->val = cur.val;
            return;
        }
        if (slot->psl < cur.psl) {
            vx_rh_slot_t tmp = *slot;
            *slot            = cur;
            cur              = tmp;
        }
        idx = (idx + 1u) & m->mask;
        cur.psl++;
    }
}

static bool rh_grow(vx_rhmap_t *m) {
    size_t new_cap = m->cap * 2u;
    if (new_cap < m->cap) return false;
    vx_rh_slot_t *new_slots = NULL;
    if (!rh_alloc_slots(new_cap, &new_slots)) return false;

    vx_rh_slot_t *old_slots = m->slots;
    size_t        old_cap   = m->cap;

    m->slots = new_slots;
    m->cap   = new_cap;
    m->mask  = new_cap - 1u;
    m->len   = 0;

    for (size_t i = 0; i < old_cap; i++) {
        if (old_slots[i].psl != 0u) {
            rh_insert_raw(m, old_slots[i].key, old_slots[i].val);
        }
    }
    vx_aligned_free(old_slots);
    return true;
}

bool vx_rhmap_put(vx_rhmap_t *m, uint64_t key, uint64_t val) {
    if (!m || !m->slots) return false;
    if ((m->len + 1u) * 4u > m->cap * 3u) {
        if (!rh_grow(m)) return false;
    }
    rh_insert_raw(m, key, val);
    return true;
}

bool vx_rhmap_get(const vx_rhmap_t *m, uint64_t key, uint64_t *out_val) {
    if (!m || !m->slots || m->len == 0) return false;
    size_t   idx = (size_t)rh_hash(key) & m->mask;
    uint32_t psl = 1u;

    for (;;) {
        const vx_rh_slot_t *slot = &m->slots[idx];
        if (slot->psl < psl) return false;
        if (slot->key == key) {
            if (out_val) *out_val = slot->val;
            return true;
        }
        idx = (idx + 1u) & m->mask;
        psl++;
    }
}

bool vx_rhmap_del(vx_rhmap_t *m, uint64_t key, uint64_t *out_old_val) {
    if (!m || !m->slots || m->len == 0) return false;
    size_t   idx = (size_t)rh_hash(key) & m->mask;
    uint32_t psl = 1u;

    for (;;) {
        vx_rh_slot_t *slot = &m->slots[idx];
        if (slot->psl < psl) return false;
        if (slot->key == key) {
            if (out_old_val) *out_old_val = slot->val;
            size_t next = (idx + 1u) & m->mask;
            while (m->slots[next].psl > 1u) {
                m->slots[idx] = m->slots[next];
                m->slots[idx].psl--;
                idx  = next;
                next = (next + 1u) & m->mask;
            }
            m->slots[idx].key = 0;
            m->slots[idx].val = 0;
            m->slots[idx].psl = 0;
            m->len--;
            return true;
        }
        idx = (idx + 1u) & m->mask;
        psl++;
    }
}

size_t vx_rhmap_len(const vx_rhmap_t *m) {
    return m ? m->len : 0;
}

size_t vx_rhmap_cap(const vx_rhmap_t *m) {
    return m ? m->cap : 0;
}

uint32_t vx_rhmap_max_psl(const vx_rhmap_t *m) {
    if (!m || !m->slots) return 0;
    uint32_t best = 0;
    for (size_t i = 0; i < m->cap; i++) {
        if (m->slots[i].psl > best) best = m->slots[i].psl;
    }
    return best;
}

/* ============================================================================
 * V2 128-Way Sharded COW Robin Hood Primary Key Index
 * ============================================================================ */
typedef struct vx_pk_shard {
    vx_owner_t hdr; /* VX_OWN_INDEX */
    vx_rhmap_t map;
} vx_pk_shard_t;

typedef struct vx_pk_index {
    vx_owner_t     hdr; /* VX_OWN_INDEX */
    vx_pk_shard_t *shards[VX_PK_SHARDS];
} vx_pk_index_t;

static void vx_pk_shard_destroy(vx_owner_t *o) {
    vx_pk_shard_t *s = (vx_pk_shard_t *)o;
    if (!s) return;
    vx_rhmap_destroy(&s->map);
    free(s);
}

static void vx_pk_index_destroy(vx_owner_t *o) {
    vx_pk_index_t *idx = (vx_pk_index_t *)o;
    if (!idx) return;
    for (uint32_t i = 0; i < VX_PK_SHARDS; ++i) {
        if (idx->shards[i]) vx_owner_release(&idx->shards[i]->hdr);
    }
    free(idx);
}

static vx_pk_shard_t *vx_pk_shard_create_empty(size_t init_cap) {
    vx_pk_shard_t *sh = (vx_pk_shard_t *)calloc(1u, sizeof(*sh));
    if (!sh) return NULL;
    vx_owner_init(&sh->hdr, VX_OWN_INDEX, vx_pk_shard_destroy);
    if (!vx_rhmap_init(&sh->map, init_cap)) {
        free(sh);
        return NULL;
    }
    return sh;
}

static vx_pk_shard_t *vx_pk_shard_clone(const vx_pk_shard_t *src) {
    vx_pk_shard_t *sh = (vx_pk_shard_t *)calloc(1u, sizeof(*sh));
    if (!sh) return NULL;
    vx_owner_init(&sh->hdr, VX_OWN_INDEX, vx_pk_shard_destroy);
    if (!rh_alloc_slots(src->map.cap, &sh->map.slots)) {
        free(sh);
        return NULL;
    }
    memcpy(sh->map.slots, src->map.slots, src->map.cap * sizeof(vx_rh_slot_t));
    sh->map.cap  = src->map.cap;
    sh->map.mask = src->map.mask;
    sh->map.len  = src->map.len;
    return sh;
}

static inline uint32_t vx_pk_shard_for_key(uint64_t pk) {
    return (uint32_t)(rh_hash(pk) & (VX_PK_SHARDS - 1u));
}

bool vx_rhmap_lookup_pk(vx_owner_t *hot_pk_idx, uint64_t pk,
                        uint32_t *out_chunk_idx, uint32_t *out_row_idx,
                        bool *out_is_tombstone) {
    if (!hot_pk_idx) return false;
    const vx_pk_index_t *idx   = (const vx_pk_index_t *)hot_pk_idx;
    const uint32_t       sid   = vx_pk_shard_for_key(pk);
    const vx_pk_shard_t *shard = idx->shards[sid];
    if (!shard) return false;

    uint64_t packed = 0;
    if (!vx_rhmap_get(&shard->map, pk, &packed)) return false;

    if (packed == VX_PK_VAL_TOMB) {
        if (out_chunk_idx)    *out_chunk_idx    = 0u;
        if (out_row_idx)      *out_row_idx      = 0u;
        if (out_is_tombstone) *out_is_tombstone = true;
        return true;
    }
    if (out_chunk_idx)    *out_chunk_idx    = vx_pk_chunk(packed);
    if (out_row_idx)      *out_row_idx      = vx_pk_row(packed);
    if (out_is_tombstone) *out_is_tombstone = false;
    return true;
}

vx_status_t vx_rhmap_cow_upsert_pk(vx_owner_t *src_or_null, uint64_t pk,
                                   uint32_t chunk_idx, uint32_t row_idx,
                                   vx_owner_t **out_pk_idx) {
    if (!out_pk_idx) return VX_ERR_INVALID;
    *out_pk_idx = NULL;

    const vx_pk_index_t *src = (const vx_pk_index_t *)src_or_null;
    vx_pk_index_t       *dst = (vx_pk_index_t *)calloc(1u, sizeof(*dst));
    if (!dst) return VX_ERR_OOM;
    vx_owner_init(&dst->hdr, VX_OWN_INDEX, vx_pk_index_destroy);

    const uint32_t sid = vx_pk_shard_for_key(pk);
    if (src) {
        for (uint32_t i = 0; i < VX_PK_SHARDS; ++i) {
            if (i != sid && src->shards[i]) {
                dst->shards[i] = (vx_pk_shard_t *)vx_owner_retain(&src->shards[i]->hdr);
            }
        }
    }

    vx_pk_shard_t *mut = (src && src->shards[sid])
                             ? vx_pk_shard_clone(src->shards[sid])
                             : vx_pk_shard_create_empty(16u);
    if (!mut) {
        vx_owner_release(&dst->hdr);
        return VX_ERR_OOM;
    }
    dst->shards[sid] = mut;

    uint64_t packed = (chunk_idx == UINT32_MAX && row_idx == UINT32_MAX)
                          ? VX_PK_VAL_TOMB
                          : vx_pk_pack(chunk_idx, row_idx);
    if (!vx_rhmap_put(&mut->map, pk, packed)) {
        vx_owner_release(&dst->hdr);
        return VX_ERR_OOM;
    }

    *out_pk_idx = &dst->hdr;
    return VX_OK;
}

vx_status_t vx_rhmap_cow_delete_pk(vx_owner_t *src_or_null, uint64_t pk,
                                   vx_owner_t **out_pk_idx) {
    return vx_rhmap_cow_upsert_pk(src_or_null, pk, UINT32_MAX, UINT32_MAX, out_pk_idx);
}

vx_status_t vx_rhmap_rebuild_from_hot(const vx_hot_chunk_entry_t *hot, uint32_t n_hot,
                                      uint32_t pk_col_idx, vx_owner_t **out_pk_idx) {
    if (!out_pk_idx) return VX_ERR_INVALID;
    *out_pk_idx = NULL;
    if (!hot || n_hot == 0u || pk_col_idx == UINT32_MAX) return VX_OK;

    vx_pk_index_t *dst = (vx_pk_index_t *)calloc(1u, sizeof(*dst));
    if (!dst) return VX_ERR_OOM;
    vx_owner_init(&dst->hdr, VX_OWN_INDEX, vx_pk_index_destroy);

    bool any_live = false;
    for (uint32_t ci = 0; ci < n_hot; ++ci) {
        const vx_chunk_t *ch = hot[ci].chunk;
        if (!ch || pk_col_idx >= ch->ncols) continue;

        const vx_col_chunk_t *col = &ch->cols[pk_col_idx];
        if ((col->type != VX_TYPE_U64 && col->type != VX_TYPE_I64) || !col->data) continue;

        const vx_delmap_t *dm   = hot[ci].delmap;
        const uint64_t    *vals = (const uint64_t *)col->data;
        for (uint32_t ri = 0; ri < ch->nrows; ++ri) {
            if (dm && vx_del_is_deleted(dm, ri)) continue;
            if (col->has_nulls && col->validity &&
                (((col->validity[ri >> 6] >> (ri & 63u)) & 1ULL) == 0ULL)) {
                continue;
            }

            uint64_t pk  = vals[ri];
            uint32_t sid = vx_pk_shard_for_key(pk);
            if (!dst->shards[sid]) {
                dst->shards[sid] = vx_pk_shard_create_empty(16u);
                if (!dst->shards[sid]) {
                    vx_owner_release(&dst->hdr);
                    return VX_ERR_OOM;
                }
            }
            if (!vx_rhmap_put(&dst->shards[sid]->map, pk, vx_pk_pack(ci, ri))) {
                vx_owner_release(&dst->hdr);
                return VX_ERR_OOM;
            }
            any_live = true;
        }
    }

    if (!any_live) {
        vx_owner_release(&dst->hdr);
        return VX_OK;
    }

    *out_pk_idx = &dst->hdr;
    return VX_OK;
}
