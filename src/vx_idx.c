#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "vx_platform_win32.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#if !defined(_WIN32)
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "vx_alloc.h"
#include "vx_arena.h"
#include "vx_crc32.h"
#include "vx_failpoint.h"
#include "vx_idx.h"

#define VX_IDX_ART_MAX_DEPTH 4096u
#define VX_IDX_HASH_META_OFF sizeof(vx_idx_hdr_t)                             /* 64 */
#define VX_IDX_HASH_DATA_OFF (sizeof(vx_idx_hdr_t) + sizeof(vx_hash_meta_t))  /* 96 */

/* ============================================================================
 * 1. Path, Bounds, Hashing & Growable Serialization Buffer Helpers
 * ============================================================================ */

static inline int vx_idx_fdatasync(int fd) {
#if defined(__linux__)
    return fdatasync(fd);
#else
    return fsync(fd);
#endif
}

vx_status_t vx_idx_format_path(const char *dir_path, uint64_t segment_id, uint32_t index_id,
                               char *out_buf, size_t buf_sz) {
    if (!dir_path || !out_buf || buf_sz == 0u) return VX_ERR_INVALID;
    int n = snprintf(out_buf, buf_sz, "%s/seg_%08" PRIu64 "_i%04u.idx",
                     dir_path, segment_id, index_id);
    return (n > 0 && (size_t)n < buf_sz) ? VX_OK : VX_ERR_INVALID;
}

static inline uint64_t vx_idx_align8(uint64_t v) {
    return (v + 7ULL) & ~7ULL;
}

static inline bool vx_idx_is_pow2_u32(uint32_t x) {
    return x != 0u && (x & (x - 1u)) == 0u;
}

static inline uint32_t vx_idx_next_pow2_u32(uint64_t x) {
    if (x <= 1ULL) return 1u;
    uint32_t p = 1u;
    while ((uint64_t)p < x && p < (1u << 31)) p <<= 1;
    return p;
}

static inline bool vx_idx_mul_u64(uint64_t a, uint64_t b, uint64_t *out) {
    if (a != 0ULL && b > UINT64_MAX / a) return false;
    *out = a * b;
    return true;
}

static inline bool vx_idx_range_in(uint64_t off, uint64_t len, uint64_t lo, uint64_t hi) {
    return off >= lo && off <= hi && len <= (hi - off);
}

static inline bool vx_idx_is_deleted(const vx_delmap_t *const *chunk_delmaps, uint32_t r) {
    if (!chunk_delmaps) return false;
    const vx_delmap_t *dm = chunk_delmaps[r >> 12];
    if (!dm) return false;
    uint32_t lr = r & (VX_BATCH_CAP - 1u);
    return ((dm->bits[lr >> 6] >> (lr & 63u)) & 1ULL) != 0ULL;
}

static uint64_t vx_idx_hash_key(const uint8_t *key, uint32_t len, uint64_t seed) {
    uint64_t h = 14695981039346656037ULL ^ seed ^ ((uint64_t)len * 0x9e3779b97f4a7c15ULL);
    for (uint32_t i = 0; i < len; ++i) {
        h ^= (uint64_t)key[i];
        h *= 1099511628211ULL;
    }
    h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ULL;
    h = (h ^ (h >> 27)) * 0x94d049bb133111ebULL;
    return h ^ (h >> 31);
}

static int vx_idx_cmp_bytes(const uint8_t *a, uint32_t la, const uint8_t *b, uint32_t lb) {
    uint32_t m = (la < lb) ? la : lb;
    if (m > 0u) {
        int c = memcmp(a, b, m);
        if (c != 0) return c;
    }
    return (la < lb) ? -1 : (la > lb ? 1 : 0);
}

static int vx_idx_entry_cmp(const void *pa, const void *pb) {
    const vx_art_entry_t *a = (const vx_art_entry_t *)pa;
    const vx_art_entry_t *b = (const vx_art_entry_t *)pb;
    int c = vx_idx_cmp_bytes(a->key, a->key_len, b->key, b->key_len);
    if (c != 0) return c;
    return (a->row_idx < b->row_idx) ? -1 : (a->row_idx > b->row_idx ? 1 : 0);
}

static vx_status_t vx_idx_write_all(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return VX_ERR_IO;
        }
        off += (size_t)n;
    }
    return VX_OK;
}

static void vx_idx_madvise_random(const void *ptr, size_t len) {
#if defined(MADV_RANDOM)
    if (!ptr || len == 0u) return;
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) return;
    uintptr_t mask = (uintptr_t)ps - 1u;
    uintptr_t base = (uintptr_t)ptr & ~mask;
    size_t    adj  = len + (size_t)((uintptr_t)ptr - base);
    (void)madvise((void *)base, adj, MADV_RANDOM);
#else
    (void)ptr; (void)len;
#endif
}

typedef struct vx_ibuf {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} vx_ibuf_t;

static vx_status_t vx_ibuf_reserve(vx_ibuf_t *b, size_t add) {
    if (add > SIZE_MAX - b->len) return VX_ERR_OOM;
    size_t need = b->len + add;
    if (need <= b->cap) return VX_OK;
    size_t ncap = b->cap ? b->cap * 2u : (64u * 1024u);
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2u) { ncap = need; break; }
        ncap *= 2u;
    }
    uint8_t *nd = (uint8_t *)realloc(b->data, ncap);
    if (!nd) return VX_ERR_OOM;
    b->data = nd;
    b->cap  = ncap;
    return VX_OK;
}

static vx_status_t vx_ibuf_alloc8(vx_ibuf_t *b, size_t raw_len, uint64_t *out_off) {
    size_t aligned = (size_t)vx_idx_align8((uint64_t)raw_len);
    vx_status_t st = vx_ibuf_reserve(b, aligned);
    if (st != VX_OK) return st;
    *out_off = (uint64_t)b->len;
    memset(b->data + b->len, 0, aligned);
    b->len += aligned;
    return VX_OK;
}

static vx_status_t vx_ibuf_pad64(vx_ibuf_t *b) {
    size_t rem = b->len & 63u;
    if (rem == 0u) return VX_OK;
    size_t pad = 64u - rem;
    vx_status_t st = vx_ibuf_reserve(b, pad);
    if (st != VX_OK) return st;
    memset(b->data + b->len, 0, pad);
    b->len += pad;
    return VX_OK;
}

/* ============================================================================
 * 2. Immutable Robin Hood Hash .idx Builder (VX_IDX_KIND_HASH)
 * ============================================================================ */
typedef struct vx_idx_group {
    const uint8_t *key;
    uint32_t       key_len;
    uint32_t       start;
    uint32_t       count;
} vx_idx_group_t;

static void vx_hash_rh_insert(vx_hash_slot_t *slots, uint32_t cap_mask,
                              vx_hash_slot_t cur, uint32_t *io_max_psl) {
    uint32_t pos = (uint32_t)cur.hash & cap_mask;
    for (;;) {
        if (slots[pos].leaf_off == 0ULL) {
            slots[pos] = cur;
            if (cur.psl > *io_max_psl) *io_max_psl = cur.psl;
            return;
        }
        if (cur.psl > slots[pos].psl) {
            vx_hash_slot_t tmp = slots[pos];
            slots[pos]         = cur;
            if (cur.psl > *io_max_psl) *io_max_psl = cur.psl;
            cur = tmp;
        }
        pos = (pos + 1u) & cap_mask;
        cur.psl++;
    }
}

static vx_status_t vx_hash_idx_build_file(const char *final_path, uint32_t table_id,
                                          uint32_t index_id, uint64_t segment_id,
                                          uint16_t ncols, bool is_unique,
                                          vx_art_entry_t *entries, uint32_t n_entries) {
    vx_idx_group_t *groups = NULL;
    vx_hash_slot_t *slots  = NULL;
    vx_ibuf_t       buf;
    memset(&buf, 0, sizeof(buf));

    /* Reserve [0..64) vx_idx_hdr_t + [64..96) vx_hash_meta_t */
    uint64_t    reserved_off = 0ULL;
    vx_status_t st           = vx_ibuf_alloc8(&buf, VX_IDX_HASH_DATA_OFF, &reserved_off);
    if (st != VX_OK) return st;

    const uint64_t seed =
        ((segment_id * 0x9e3779b97f4a7c15ULL) ^ ((uint64_t)index_id * 0xbf58476d1ce4e5b9ULL)) | 1ULL;

    uint32_t ngroups = 0u;
    uint32_t rh_cap  = 0u;
    uint32_t max_psl = 0u;

    if (n_entries > 0u) {
        qsort(entries, n_entries, sizeof(*entries), vx_idx_entry_cmp);

        groups = (vx_idx_group_t *)malloc((size_t)n_entries * sizeof(*groups));
        if (!groups) { st = VX_ERR_OOM; goto cleanup; }

        uint32_t i = 0u;
        while (i < n_entries) {
            uint32_t start = i++;
            while (i < n_entries &&
                   vx_idx_cmp_bytes(entries[start].key, entries[start].key_len,
                                    entries[i].key, entries[i].key_len) == 0) {
                i++;
            }
            uint32_t cnt = i - start;
            if (is_unique && cnt > 1u) {
                st = VX_ERR_UNIQUE;
                goto cleanup;
            }
            groups[ngroups++] = (vx_idx_group_t){
                .key     = entries[start].key,
                .key_len = entries[start].key_len,
                .start   = start,
                .count   = cnt
            };
        }

        uint64_t need_cap = ((uint64_t)ngroups * 10ULL + 6ULL) / 7ULL;
        rh_cap            = vx_idx_next_pow2_u32(need_cap < 16ULL ? 16ULL : need_cap);
        if ((uint64_t)rh_cap < need_cap) { st = VX_ERR_OOM; goto cleanup; }

        slots = (vx_hash_slot_t *)calloc(rh_cap, sizeof(*slots));
        if (!slots) { st = VX_ERR_OOM; goto cleanup; }

        for (uint32_t g = 0; g < ngroups; ++g) {
            const vx_idx_group_t *grp         = &groups[g];
            uint64_t              row_or_post = 0ULL;

            if (grp->count == 1u) {
                row_or_post = (uint64_t)entries[grp->start].row_idx;
            } else {
                uint64_t post_off = 0ULL;
                size_t   pbytes   = (size_t)grp->count * sizeof(uint32_t);
                st = vx_ibuf_alloc8(&buf, pbytes, &post_off);
                if (st != VX_OK) goto cleanup;

                uint32_t *dst = (uint32_t *)(buf.data + post_off);
                for (uint32_t k = 0; k < grp->count; ++k) {
                    dst[k] = entries[grp->start + k].row_idx;
                }
                row_or_post = post_off;
            }

            uint64_t leaf_off = 0ULL;
            st = vx_ibuf_alloc8(&buf, sizeof(vx_art_leaf_t) + grp->key_len, &leaf_off);
            if (st != VX_OK) goto cleanup;

            vx_art_leaf_t leaf = {
                .key_len         = grp->key_len,
                .nrows           = grp->count,
                .row_or_post_off = row_or_post
            };
            memcpy(buf.data + leaf_off, &leaf, sizeof(leaf));
            if (grp->key_len > 0u) {
                memcpy(buf.data + leaf_off + sizeof(leaf), grp->key, grp->key_len);
            }

            vx_hash_slot_t slot = {
                .hash     = vx_idx_hash_key(grp->key, grp->key_len, seed),
                .leaf_off = leaf_off,
                .psl      = 0u,
                .key_len  = grp->key_len
            };
            vx_hash_rh_insert(slots, rh_cap - 1u, slot, &max_psl);
        }
    }

    uint64_t payload_end_off = (uint64_t)buf.len;
    uint64_t slots_off       = 0ULL;

    if (rh_cap > 0u) {
        st = vx_ibuf_pad64(&buf);
        if (st != VX_OK) goto cleanup;
        payload_end_off = (uint64_t)buf.len;
        slots_off       = (uint64_t)buf.len;

        size_t sbytes = (size_t)rh_cap * sizeof(vx_hash_slot_t);
        st = vx_ibuf_reserve(&buf, sbytes);
        if (st != VX_OK) goto cleanup;
        memcpy(buf.data + buf.len, slots, sbytes);
        buf.len += sbytes;
    }

    vx_hash_meta_t meta = {
        .seed            = seed,
        .n_groups        = ngroups,
        .payload_end_off = payload_end_off,
        .rh_cap          = rh_cap,
        .max_psl         = max_psl
    };
    memcpy(buf.data + VX_IDX_HASH_META_OFF, &meta, sizeof(meta));

    vx_idx_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, VX_IDX_MAGIC, 8u);
    hdr.version       = VX_IDX_VERSION;
    hdr.kind          = VX_IDX_KIND_HASH;
    hdr.is_unique     = is_unique ? 1u : 0u;
    hdr.ncols         = ncols;
    hdr.table_id      = table_id;
    hdr.index_id      = index_id;
    hdr.segment_id    = segment_id;
    hdr.nrows_indexed = n_entries;
    hdr.root_off      = slots_off;
    hdr.file_bytes    = (uint64_t)buf.len;
    hdr.aux_param     = rh_cap;

    memcpy(buf.data, &hdr, sizeof(hdr));
    uint32_t crc = vx_crc32_update(0u, buf.data, 56u);
    if (buf.len > sizeof(hdr)) {
        crc = vx_crc32_update(crc, buf.data + sizeof(hdr), buf.len - sizeof(hdr));
    }
    hdr.file_crc32 = crc;
    memcpy(buf.data + 56u, &hdr.file_crc32, sizeof(hdr.file_crc32));

    char tmp_path[PATH_MAX];
    int  tn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", final_path);
    if (tn <= 0 || (size_t)tn >= sizeof(tmp_path)) { st = VX_ERR_INVALID; goto cleanup; }

    int fd = vx_open_bin(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { st = VX_ERR_IO; goto cleanup; }

    st = vx_idx_write_all(fd, buf.data, buf.len);
    if (st == VX_OK && vx_idx_fdatasync(fd) != 0) st = VX_ERR_IO;
    if (close(fd) != 0 && st == VX_OK) st = VX_ERR_IO;

    VX_FAILPOINT("idx_hash_pre_rename");
    if (st == VX_OK && vx_rename_atomic(tmp_path, final_path) != 0) st = VX_ERR_IO;
    if (st != VX_OK) (void)vx_unlink(tmp_path);

cleanup:
    free(slots);
    free(groups);
    free(buf.data);
    return st;
}

/* ============================================================================
 * 3. Unified Zero-Deserialization .idx Loader (Hash + ART)
 * ============================================================================ */
static void vx_idx_destroy_cb(vx_owner_t *owner) {
    vx_idx_file_t *f = (vx_idx_file_t *)owner;
    if (!f) return;
    if (f->mmap_base && f->mmap_base != MAP_FAILED && f->mmap_len > 0u) {
        (void)munmap((void *)(uintptr_t)f->mmap_base, f->mmap_len);
    }
    if (f->fd >= 0) close(f->fd);
    if (f->file_path) {
        if (atomic_load_explicit(&f->unlink_on_destroy, memory_order_acquire)) {
            (void)vx_unlink(f->file_path);
        }
        free(f->file_path);
    }
    free(f);
}

vx_status_t vx_idx_open(const char *path, vx_idx_file_t **out_idx) {
    if (!path || !out_idx) return VX_ERR_INVALID;
    *out_idx = NULL;

    int fd = vx_open_bin(path, O_RDONLY, 0644);
    if (fd < 0) return VX_ERR_IO;

    vx_stat_t sb;
    if (vx_fstat64(fd, &sb) != 0 || sb.st_size < (int64_t)sizeof(vx_idx_hdr_t)) {
        close(fd);
        return VX_ERR_CORRUPT;
    }

    const size_t fsize = (size_t)sb.st_size;
    void        *map   = mmap(NULL, fsize, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map == MAP_FAILED) { close(fd); return VX_ERR_IO; }

    const vx_idx_hdr_t *hdr = (const vx_idx_hdr_t *)map;
    if (memcmp(hdr->magic, VX_IDX_MAGIC, 8u) != 0 ||
        hdr->version != VX_IDX_VERSION ||
        hdr->file_bytes != (uint64_t)fsize ||
        (hdr->kind != VX_IDX_KIND_HASH && hdr->kind != VX_IDX_KIND_ART)) {
        munmap(map, fsize);
        close(fd);
        return VX_ERR_CORRUPT;
    }

    uint32_t crc = vx_crc32_update(0u, map, 56u);
    if (fsize > sizeof(vx_idx_hdr_t)) {
        crc = vx_crc32_update(crc, (const uint8_t *)map + sizeof(vx_idx_hdr_t),
                              fsize - sizeof(vx_idx_hdr_t));
    }
    if (crc != hdr->file_crc32) {
        munmap(map, fsize);
        close(fd);
        return VX_ERR_CORRUPT;
    }

    if (hdr->kind == VX_IDX_KIND_ART) {
        if (hdr->aux_param > VX_IDX_ART_MAX_DEPTH) {
            munmap(map, fsize);
            close(fd);
            return VX_ERR_CORRUPT;
        }
    } else {
        if (fsize < VX_IDX_HASH_DATA_OFF) {
            munmap(map, fsize);
            close(fd);
            return VX_ERR_CORRUPT;
        }
        const vx_hash_meta_t *meta =
            (const vx_hash_meta_t *)((const uint8_t *)map + VX_IDX_HASH_META_OFF);
        if (meta->rh_cap != hdr->aux_param) {
            munmap(map, fsize);
            close(fd);
            return VX_ERR_CORRUPT;
        }
        if (meta->rh_cap > 0u) {
            uint64_t sbytes = 0ULL;
            if (!vx_idx_is_pow2_u32(meta->rh_cap) ||
                meta->max_psl >= meta->rh_cap ||
                (hdr->root_off & 63ULL) != 0ULL ||
                meta->payload_end_off < VX_IDX_HASH_DATA_OFF ||
                meta->payload_end_off > hdr->root_off ||
                !vx_idx_mul_u64(meta->rh_cap, sizeof(vx_hash_slot_t), &sbytes) ||
                !vx_idx_range_in(hdr->root_off, sbytes, VX_IDX_HASH_DATA_OFF, (uint64_t)fsize)) {
                munmap(map, fsize);
                close(fd);
                return VX_ERR_CORRUPT;
            }
            vx_idx_madvise_random((const uint8_t *)map + hdr->root_off, (size_t)sbytes);
        } else if (hdr->root_off != 0ULL || meta->n_groups != 0ULL || meta->max_psl != 0u) {
            munmap(map, fsize);
            close(fd);
            return VX_ERR_CORRUPT;
        }
    }

    vx_idx_file_t *idx = (vx_idx_file_t *)calloc(1u, sizeof(*idx));
    if (!idx) { munmap(map, fsize); close(fd); return VX_ERR_OOM; }

    vx_owner_init(&idx->hdr, VX_OWN_INDEX, vx_idx_destroy_cb);
    atomic_init(&idx->unlink_on_destroy, false);
    idx->fd        = fd;
    idx->mmap_base = (const uint8_t *)map;
    idx->mmap_len  = fsize;
    idx->file_hdr  = hdr;

    size_t plen    = strlen(path);
    idx->file_path = (char *)malloc(plen + 1u);
    if (!idx->file_path) { vx_owner_release(&idx->hdr); return VX_ERR_OOM; }
    memcpy(idx->file_path, path, plen + 1u);

    *out_idx = idx;
    return VX_OK;
}

/* ============================================================================
 * 4. Unified Point Equality Dispatch (vx_idx_lookup_eq: Hash + ART)
 * ============================================================================ */
static vx_status_t vx_hash_emit_leaf(const vx_idx_file_t *idx, uint64_t payload_end,
                                     const vx_delmap_t *const *chunk_delmaps,
                                     const vx_art_leaf_t *leaf,
                                     vx_idx_hit_fn on_hit, void *ctx) {
    bool stop = false;
    if (leaf->nrows == 0u) return VX_OK;
    if (leaf->nrows == 1u) {
        uint32_t r = (uint32_t)leaf->row_or_post_off;
        if (!vx_idx_is_deleted(chunk_delmaps, r)) {
            return on_hit(ctx, r, &stop);
        }
        return VX_OK;
    }

    uint64_t pbytes = 0ULL;
    if (!vx_idx_mul_u64(leaf->nrows, sizeof(uint32_t), &pbytes) ||
        !vx_idx_range_in(leaf->row_or_post_off, pbytes, VX_IDX_HASH_DATA_OFF, payload_end)) {
        return VX_ERR_CORRUPT;
    }
    const uint32_t *rows = (const uint32_t *)(idx->mmap_base + leaf->row_or_post_off);
    for (uint32_t i = 0; i < leaf->nrows && !stop; ++i) {
        uint32_t r = rows[i];
        if (!vx_idx_is_deleted(chunk_delmaps, r)) {
            vx_status_t st = on_hit(ctx, r, &stop);
            if (st != VX_OK) return st;
        }
    }
    return VX_OK;
}

static vx_status_t vx_hash_idx_lookup_eq(const vx_idx_file_t *idx,
                                         const vx_delmap_t *const *chunk_delmaps,
                                         const uint8_t *enc_key, uint32_t key_len,
                                         vx_idx_hit_fn on_hit, void *ctx) {
    if (key_len > 0u && !enc_key) return VX_ERR_INVALID;
    const vx_idx_hdr_t *hdr = idx->file_hdr;
    if (hdr->aux_param == 0u || hdr->root_off == 0ULL) return VX_OK;

    const vx_hash_meta_t *meta =
        (const vx_hash_meta_t *)(idx->mmap_base + VX_IDX_HASH_META_OFF);
    const vx_hash_slot_t *slots =
        (const vx_hash_slot_t *)(idx->mmap_base + hdr->root_off);

    const uint64_t h    = vx_idx_hash_key(enc_key, key_len, meta->seed);
    const uint32_t mask = meta->rh_cap - 1u;
    uint32_t       pos  = (uint32_t)h & mask;

    for (uint32_t psl = 0u; psl <= meta->max_psl; ++psl) {
        const vx_hash_slot_t *s = &slots[pos];
        if (s->leaf_off == 0ULL || psl > s->psl) {
            return VX_OK; /* Robin Hood early termination */
        }
        if (s->hash == h && s->key_len == key_len) {
            if (!vx_idx_range_in(s->leaf_off, sizeof(vx_art_leaf_t),
                                 VX_IDX_HASH_DATA_OFF, meta->payload_end_off)) {
                return VX_ERR_CORRUPT;
            }
            const vx_art_leaf_t *leaf = (const vx_art_leaf_t *)(idx->mmap_base + s->leaf_off);
            if (leaf->key_len != key_len ||
                !vx_idx_range_in(s->leaf_off + sizeof(vx_art_leaf_t), key_len,
                                 VX_IDX_HASH_DATA_OFF, meta->payload_end_off)) {
                return VX_ERR_CORRUPT;
            }
            const uint8_t *lkey = idx->mmap_base + s->leaf_off + sizeof(vx_art_leaf_t);
            if (key_len == 0u || memcmp(lkey, enc_key, key_len) == 0) {
                return vx_hash_emit_leaf(idx, meta->payload_end_off, chunk_delmaps,
                                         leaf, on_hit, ctx);
            }
        }
        pos = (pos + 1u) & mask;
    }
    return VX_OK;
}

vx_status_t vx_idx_lookup_eq(const vx_idx_file_t *idx, const vx_delmap_t *const *chunk_delmaps,
                             const uint8_t *enc_key, uint32_t key_len,
                             vx_idx_hit_fn on_hit, void *ctx) {
    if (!idx || !idx->file_hdr || !on_hit) return VX_ERR_INVALID;
    if (idx->file_hdr->kind == VX_IDX_KIND_HASH) {
        return vx_hash_idx_lookup_eq(idx, chunk_delmaps, enc_key, key_len, on_hit, ctx);
    }
    if (idx->file_hdr->kind == VX_IDX_KIND_ART) {
        return vx_art_lookup_eq(idx, chunk_delmaps, enc_key, key_len, on_hit, ctx);
    }
    return VX_ERR_CORRUPT;
}

/* ============================================================================
 * 5. Build Companion .idx Directly From Cold vx_seg_t (vx_idx_build_from_seg)
 * ============================================================================ */
static inline bool vx_idx_vec_valid(const vx_vec_t *v, uint32_t r) {
    return !v->has_nulls || !v->validity ||
           (((v->validity[r >> 6] >> (r & 63u)) & 1ULL) != 0ULL);
}

static inline uint32_t vx_idx_vec_vidx(const vx_vec_t *v, uint32_t r) {
    if (v->kind == VX_VEC_CONST) return 0u;
    if (v->kind == VX_VEC_DICT)  return ((const uint32_t *)v->data)[r];
    return r;
}

static inline const void *vx_idx_vec_base(const vx_vec_t *v) {
    return (v->kind == VX_VEC_DICT) ? v->dict_vals : v->data;
}

static vx_status_t vx_idx_bind_seg_col(const vx_seg_t *seg, uint32_t chunk_k, uint32_t col_id,
                                       vx_arena_t *scratch, vx_vec_t *out_vec) {
    const vx_chunk_t        *ch = seg->chunk_views[chunk_k];
    const vx_col_chunk_t    *cc = &ch->cols[col_id];
    const vx_seg_col_desc_t *cd = &seg->col_dir[col_id];
    const vx_strpool_t      *sp = cc->strpool
        ? cc->strpool
        : ((cd->type == VX_TYPE_STR && seg->strpool.nbufs > 0u) ? &seg->strpool : NULL);

    if (cc->encoding == VX_ENC_PLAIN) {
        memset(out_vec, 0, sizeof(*out_vec));
        out_vec->type      = cc->type;
        out_vec->kind      = VX_VEC_FLAT;
        out_vec->has_nulls = cc->has_nulls;
        out_vec->phys_len  = ch->nrows;
        out_vec->data      = cc->data;
        out_vec->validity  = cc->has_nulls ? cc->validity : NULL;
        out_vec->strpool   = sp;
        out_vec->owner     = NULL; /* pinned by caller's active seg */
        return VX_OK;
    }

    const vx_seg_chunk_meta_t *cm =
        (const vx_seg_chunk_meta_t *)(seg->mmap_base + cd->chunk_meta_off) + chunk_k;
    vx_enc_col_ctx_t ec = {
        .page_data  = cc->data,
        .page_len   = cm->page_len,
        .validity   = cc->validity,
        .dict_vals  = cd->dict_off ? (seg->mmap_base + cd->dict_off) : NULL,
        .dict_count = cd->dict_count,
        .strpool    = sp,
        .type       = cc->type,
        .encoding   = cc->encoding,
        .has_nulls  = cc->has_nulls,
        .nrows      = ch->nrows
    };
    return vx_enc_decode_col_chunk(&ec, scratch, out_vec);
}

vx_status_t vx_idx_build_from_seg(const char *dir_path, const vx_seg_t *seg,
                                  const vx_man_index_def_t *idx_def,
                                  vx_idx_file_t **out_idx) {
    if (!dir_path || !seg || !seg->file_hdr || !idx_def || !out_idx ||
        idx_def->ncols == 0u || !idx_def->col_ids) {
        return VX_ERR_INVALID;
    }
    *out_idx = NULL;

    const vx_seg_hdr_t *sh = seg->file_hdr;
    for (uint32_t j = 0; j < idx_def->ncols; ++j) {
        if (idx_def->col_ids[j] >= sh->ncols) return VX_ERR_SCHEMA;
    }

    char idx_path[PATH_MAX];
    vx_status_t st = vx_idx_format_path(dir_path, sh->segment_id, idx_def->index_id,
                                        idx_path, sizeof(idx_path));
    if (st != VX_OK) return st;

    const bool is_unique = (idx_def->flags & VX_IDX_FLAG_UNIQUE) != 0u;
    const bool use_hash  = (idx_def->flags & VX_IDX_FLAG_HASH) != 0u ||
                           (!(idx_def->flags & VX_IDX_FLAG_ART) && is_unique);

    vx_arena_t     *key_arena      = vx_arena_create(64u * 1024u, 4u * 1024u * 1024u, 0u);
    vx_arena_t     *decode_scratch = vx_arena_create(64u * 1024u, 1024u * 1024u, 0u);
    vx_vec_t       *col_vecs       = (vx_vec_t *)calloc(idx_def->ncols, sizeof(*col_vecs));
    vx_art_entry_t *entries        = (sh->nrows > 0ULL)
        ? (vx_art_entry_t *)malloc((size_t)sh->nrows * sizeof(*entries)) : NULL;

    if (!key_arena || !decode_scratch || !col_vecs || (sh->nrows > 0ULL && !entries)) {
        st = VX_ERR_OOM;
        goto cleanup;
    }

    uint32_t n_entries = 0u;

    for (uint32_t k = 0; k < seg->nchunks; ++k) {
        const vx_chunk_t *ch = seg->chunk_views[k];
        vx_arena_reset(decode_scratch);

        uint32_t bound = 0u;
        for (uint32_t j = 0; j < idx_def->ncols; ++j) {
            st = vx_idx_bind_seg_col(seg, k, idx_def->col_ids[j], decode_scratch, &col_vecs[j]);
            if (st != VX_OK) break;
            bound = j + 1u;
        }
        if (st != VX_OK) {
            for (uint32_t j = 0; j < bound; ++j) vx_owner_release(col_vecs[j].owner);
            goto cleanup;
        }

        for (uint32_t r = 0; r < ch->nrows; ++r) {
            /* Pass 1: skip NULL / NaN keys and compute exact encoded composite key length */
            bool   skip    = false;
            size_t enc_len = 0u;

            for (uint32_t j = 0; j < idx_def->ncols; ++j) {
                const vx_vec_t *v = &col_vecs[j];
                if (!vx_idx_vec_valid(v, r)) { skip = true; break; }

                uint32_t    vi   = vx_idx_vec_vidx(v, r);
                const void *base = vx_idx_vec_base(v);
                switch (v->type) {
                case VX_TYPE_BOOL: enc_len += 1u; break;
                case VX_TYPE_I64:
                case VX_TYPE_U64:  enc_len += 8u; break;
                case VX_TYPE_F64:
                    if (isnan(((const double *)base)[vi])) { skip = true; break; }
                    enc_len += 8u;
                    break;
                case VX_TYPE_STR: {
                    const vx_strview_t *sv = &((const vx_strview_t *)base)[vi];
                    const uint8_t      *sp = vx_strview_ptr(sv, v->strpool);
                    size_t              z  = 0u;
                    for (int32_t b = 0; b < sv->inl.len; ++b) {
                        if (sp[b] == 0x00u) z++;
                    }
                    enc_len += (size_t)sv->inl.len + z + 2u;
                    break;
                }
                }
                if (skip) break;
            }
            if (skip) continue;
            if (enc_len > (size_t)UINT32_MAX) {
                for (uint32_t j = 0; j < bound; ++j) vx_owner_release(col_vecs[j].owner);
                st = VX_ERR_OOM;
                goto cleanup;
            }

            /* Pass 2: encode order-preserving binary key into key_arena */
            uint8_t *kbuf = (uint8_t *)vx_arena_alloc_aligned(key_arena, enc_len ? enc_len : 1u, 1u);
            if (!kbuf) {
                for (uint32_t j = 0; j < bound; ++j) vx_owner_release(col_vecs[j].owner);
                st = VX_ERR_OOM;
                goto cleanup;
            }

            size_t pos = 0u;
            for (uint32_t j = 0; j < idx_def->ncols; ++j) {
                const vx_vec_t *v    = &col_vecs[j];
                uint32_t        vi   = vx_idx_vec_vidx(v, r);
                const void     *base = vx_idx_vec_base(v);
                switch (v->type) {
                case VX_TYPE_BOOL:
                    vx_key_encode_bool(((const uint8_t *)base)[vi], kbuf + pos);
                    pos += 1u;
                    break;
                case VX_TYPE_I64:
                    vx_key_encode_i64(((const int64_t *)base)[vi], kbuf + pos);
                    pos += 8u;
                    break;
                case VX_TYPE_U64:
                    vx_key_encode_u64(((const uint64_t *)base)[vi], kbuf + pos);
                    pos += 8u;
                    break;
                case VX_TYPE_F64:
                    vx_key_encode_f64(((const double *)base)[vi], kbuf + pos);
                    pos += 8u;
                    break;
                case VX_TYPE_STR: {
                    const vx_strview_t *sv = &((const vx_strview_t *)base)[vi];
                    const uint8_t      *sp = vx_strview_ptr(sv, v->strpool);
                    pos += vx_key_encode_str(sp, sv->inl.len, kbuf + pos);
                    break;
                }
                }
            }

            entries[n_entries++] = (vx_art_entry_t){
                .key     = kbuf,
                .key_len = (uint32_t)pos,
                .row_idx = (k << 12) | r
            };
        }

        for (uint32_t j = 0; j < bound; ++j) vx_owner_release(col_vecs[j].owner);
    }

    if (use_hash) {
        st = vx_hash_idx_build_file(idx_path, sh->table_id, idx_def->index_id, sh->segment_id,
                                    (uint16_t)idx_def->ncols, is_unique, entries, n_entries);
    } else {
        st = vx_art_build_file(idx_path, sh->table_id, idx_def->index_id, sh->segment_id,
                               (uint16_t)idx_def->ncols, is_unique, entries, n_entries);
    }

    if (st == VX_OK) {
        st = vx_idx_open(idx_path, out_idx);
        if (st != VX_OK) (void)vx_unlink(idx_path);
    }

cleanup:
    free(entries);
    free(col_vecs);
    if (decode_scratch) vx_owner_release(&decode_scratch->hdr);
    if (key_arena)      vx_owner_release(&key_arena->hdr);
    return st;
}
