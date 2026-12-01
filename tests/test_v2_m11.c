#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vx_arena.h"
#include "vx_chunk.h"
#include "vx_platform_win32.h"
#include "vx_str.h"

#define CHECK(cond) do {                                                 \
    if (!(cond)) {                                                       \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
        abort();                                                         \
    }                                                                    \
} while (0)

static void dummy_owner_destroy(vx_owner_t *o) {
    (void)o;
}

static void test_arena_slabs_limits_and_rewind(void) {
    printf("[1/3] Testing vx_arena chained slabs, alignment, overflow & rewind...\n");

    /* Limit allows head slab + 1 extra slab, then rejects further growth */
    vx_arena_t *a = vx_arena_create(256u, 512u, 1024u);
    CHECK(a != NULL);
    CHECK(a->init_slab_cap == 256u);
    CHECK(a->max_slab_cap == 512u);

    /* Non-power-of-two alignment must fail cleanly */
    CHECK(vx_arena_alloc_aligned(a, 16u, 24u) == NULL);
    CHECK(a->oom_hit);
    a->oom_hit = false;

    /* Overflow check in vx_arena_calloc */
    CHECK(vx_arena_calloc(a, (SIZE_MAX / 2u) + 1u, 2u) == NULL);
    CHECK(a->oom_hit);
    a->oom_hit = false;

    /* Allocate first 128B in head slab and mark */
    uint8_t *p0 = (uint8_t *)vx_arena_alloc(a, 128u);
    CHECK(p0 != NULL && (((uintptr_t)p0) & (VX_ALIGN - 1u)) == 0u);
    memset(p0, 0x3Cu, 128u);

    vx_arena_mark_t mark = vx_arena_mark(a);
    size_t          used_at_mark = a->bytes_allocated;

    /* Large 256B aligned allocation triggers a second slab */
    void *p1 = vx_arena_alloc_aligned(a, 256u, 256u);
    CHECK(p1 != NULL && (((uintptr_t)p1) & 255u) == 0u);
    CHECK(a->bytes_allocated > used_at_mark);

    /* Next oversized allocation would exceed bytes_limit = 1024 */
    CHECK(vx_arena_alloc(a, 768u) == NULL);
    CHECK(a->oom_hit);

    /* Rewind frees trailing slab and preserves earlier p0 contents */
    vx_arena_rewind(a, mark);
    CHECK(a->bytes_allocated == used_at_mark);
    for (size_t i = 0; i < 128u; ++i) {
        CHECK(p0[i] == 0x3Cu);
    }

    /* Reset clears oom_hit and keeps head slab */
    vx_arena_reset(a);
    CHECK(!a->oom_hit);
    CHECK(a->head != NULL && a->head->next == NULL && a->head->used == 0u);

    /* Rewind with empty mark frees entire chain */
    vx_arena_mark_t empty_mark = { .slab = NULL, .used = 0u };
    vx_arena_rewind(a, empty_mark);
    CHECK(a->head == NULL && a->curr == NULL && a->bytes_allocated == 0u);

    vx_owner_release(&a->hdr);
}

static void test_strpool_copy_on_share_and_cmp(void) {
    printf("[2/3] Testing vx_strpool copy-on-share, inline padding & comparisons...\n");

    vx_strpool_t pool;
    CHECK(vx_strpool_init(&pool, 2u) == VX_OK);

    /* Verify vx_strview_inline zeroes unused trailing bytes even over dirty stack */
    vx_strview_t dirty;
    memset(&dirty, 0xA5, sizeof(dirty));
    dirty = vx_strview_inline((const uint8_t *)"alpha", 5);
    vx_strview_t clean = vx_strview_inline((const uint8_t *)"alpha", 5);
    CHECK(dirty.raw.lo == clean.raw.lo && dirty.raw.hi == clean.raw.hi);
    CHECK(vx_strview_eq(dirty, NULL, clean, NULL));

    /* Inline string does not allocate in pool */
    vx_strview_t s_inl;
    CHECK(vx_strpool_append(&pool, (const uint8_t *)"short", 5, &s_inl) == VX_OK);
    CHECK(pool.nbufs == 0u);

    /* Out-of-line append creates private vx_strbuf_t with refcnt == 1 */
    const char *long1 = "prefix_aaaa_payload_exceeds_12_bytes";
    const char *long2 = "prefix_bbbb_payload_exceeds_12_bytes";
    const char *long3 = "prefix_cccc_payload_exceeds_12_bytes";
    vx_strview_t s1, s2, s3;
    CHECK(vx_strpool_append(&pool, (const uint8_t *)long1, (int32_t)strlen(long1), &s1) == VX_OK);
    CHECK(pool.nbufs == 1u);
    CHECK(vx_strpool_append(&pool, (const uint8_t *)long2, (int32_t)strlen(long2), &s2) == VX_OK);
    CHECK(pool.nbufs == 1u); /* reused unshared private tail slab */

    /* Pin tail slab externally (refcnt > 1) -> next append MUST open a fresh slab */
    vx_owner_t *pinned = vx_owner_retain(pool.owners[0]);
    CHECK(vx_strpool_append(&pool, (const uint8_t *)long3, (int32_t)strlen(long3), &s3) == VX_OK);
    CHECK(pool.nbufs == 2u);
    CHECK(s3.out.buf_idx == 1 && s3.out.offset == 0);
    vx_owner_release(pinned);

    /* Attach external buffer -> subsequent append opens a fresh slab instead of mutating external */
    static const uint8_t ext_buf[] = "external_immutable_string_buffer_payload";
    vx_owner_t ext_owner;
    vx_owner_init(&ext_owner, VX_OWN_SEGMENT, dummy_owner_destroy);
    int32_t ext_idx = -1;
    CHECK(vx_strpool_attach_external(&pool, ext_buf, (int64_t)(sizeof(ext_buf) - 1u),
                                     &ext_owner, &ext_idx) == VX_OK);
    CHECK(ext_idx == 2 && pool.nbufs == 3u);

    vx_strview_t s4;
    CHECK(vx_strpool_append(&pool, (const uint8_t *)long1, (int32_t)strlen(long1), &s4) == VX_OK);
    CHECK(pool.nbufs == 4u);
    CHECK(s4.out.buf_idx == 3);
    CHECK(vx_strview_eq(s1, &pool, s4, &pool));
    CHECK(!vx_strview_eq(s1, &pool, s2, &pool));
    CHECK(vx_strview_cmp(s1, &pool, s2, &pool) < 0);
    CHECK(vx_strview_cmp(s2, &pool, s1, &pool) > 0);
    CHECK(vx_strview_cmp(s_inl, &pool, s1, &pool) > 0); /* "short" > "prefix_..." */

    /* Embedded NUL bytes compare accurately */
    uint8_t nb1[8] = { 'a', 'b', '\0', 'c', 'd' };
    uint8_t nb2[8] = { 'a', 'b', '\0', 'd', 'd' };
    vx_strview_t nsv1 = vx_strview_inline(nb1, 5);
    vx_strview_t nsv2 = vx_strview_inline(nb2, 5);
    CHECK(vx_strview_cmp(nsv1, NULL, nsv2, NULL) < 0);

    vx_strpool_destroy(&pool);
}

static void test_delmap_cow_from_bits_and_live_sel(void) {
    printf("[3/3] Testing vx_delmap_from_bits, COW idempotency & branchless live_sel...\n");

    vx_delmap_t *dm = vx_delmap_create(70u);
    CHECK(dm != NULL && dm->generation == 1ULL && dm->live_count == 70u);

    /* COW delete row 5 */
    vx_delmap_t *dm2 = vx_delmap_clone_and_set(dm, 5u);
    CHECK(dm2 != NULL && dm2 != dm);
    CHECK(dm2->generation == 2ULL && dm2->live_count == 69u);
    CHECK(dm->live_count == 70u && !vx_del_is_deleted(dm, 5u));
    CHECK(vx_del_is_deleted(dm2, 5u));

    /* Idempotent delete on row 5 retains dm2 without bumping generation */
    vx_delmap_t *dm2_idem = vx_delmap_clone_and_set(dm2, 5u);
    CHECK(dm2_idem == dm2);
    CHECK(dm2->generation == 2ULL);
    vx_owner_release(&dm2_idem->hdr);

    /* vx_delmap_from_bits constructor validation & parity */
    CHECK(vx_delmap_from_bits(3ULL, 70u, 71u, dm2->bits) == NULL);
    CHECK(vx_delmap_from_bits(3ULL, VX_BATCH_CAP + 1u, 0u, dm2->bits) == NULL);
    CHECK(vx_delmap_from_bits(3ULL, 70u, 69u, NULL) == NULL);

    vx_delmap_t *dm_copy = vx_delmap_from_bits(9ULL, 70u, 69u, dm2->bits);
    CHECK(dm_copy != NULL && dm_copy->generation == 9ULL && dm_copy->live_count == 69u);
    CHECK(vx_del_is_deleted(dm_copy, 5u));

    /* Exact ASan-checked buffer size across partial/mixed nibble lengths */
    const uint32_t shapes[] = { 1u, 3u, 5u, 17u, 63u, 65u, 67u, 4095u, 4096u };
    for (size_t si = 0; si < sizeof(shapes) / sizeof(shapes[0]); ++si) {
        uint32_t     n   = shapes[si];
        vx_delmap_t *d   = vx_delmap_create(n);
        uint32_t     exp = 0u;
        CHECK(d != NULL);

        /* Mixed density: delete every 3rd row in word 0, sparse in tail */
        for (uint32_t r = 0; r < n; ++r) {
            bool del = (r < 64u) ? ((r % 3u) == 0u) : ((r % 29u) != 0u);
            if (del) {
                d->bits[r >> 6] |= (1ULL << (r & 63u));
                d->live_count--;
            } else {
                exp++;
            }
        }

        uint32_t *exact_sel = (uint32_t *)malloc((size_t)n * sizeof(uint32_t));
        CHECK(exact_sel != NULL);
        uint32_t got = vx_delmap_live_sel(d, n, exact_sel);
        CHECK(got == exp);

        uint32_t idx = 0u;
        for (uint32_t r = 0; r < n; ++r) {
            if (!vx_del_is_deleted(d, r)) {
                CHECK(exact_sel[idx++] == r);
            }
        }
        CHECK(idx == got);

        free(exact_sel);
        vx_owner_release(&d->hdr);
    }

    vx_owner_release(&dm_copy->hdr);
    vx_owner_release(&dm2->hdr);
    vx_owner_release(&dm->hdr);
}

int main(void) {
    test_arena_slabs_limits_and_rewind();
    test_strpool_copy_on_share_and_cmp();
    test_delmap_cow_from_bits_and_live_sel();
    printf("[PASS] All M11 arena, StringView, and delmap foundation tests passed\n");
    return 0;
}

