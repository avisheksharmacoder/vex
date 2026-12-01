#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <assert.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "vx_alloc.h"
#include "vx_art_fmt.h"
#include "vx_chunk.h"
#include "vx_enc.h"
#include "vx_idx.h"
#include "vx_manifest.h"
#include "vx_mmap_guard.h"
#include "vx_owner.h"
#include "vx_seg.h"
#include "vx_str.h"
#include "vx_types.h"

#if defined(__SANITIZE_THREAD__)
#define VX_TSAN_ENABLED 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define VX_TSAN_ENABLED 1
#endif
#endif
#ifndef VX_TSAN_ENABLED
#define VX_TSAN_ENABLED 0
#endif

#define CHECK(cond) do {                                                 \
    if (!(cond)) {                                                       \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
        abort();                                                         \
    }                                                                    \
} while (0)

#if defined(VEX_ENABLE_OOM_INJECT) && VEX_ENABLE_OOM_INJECT
_Thread_local vx_oom_tls_t g_vx_oom_tls = { 0 };
#endif

extern uint32_t vx_crc32_update(uint32_t crc, const void *buf, size_t len);

static void reset_dir(const char *dir) {
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s' && mkdir -p '%s'", dir, dir);
    CHECK(system(cmd) == 0);
}

static bool file_exists(const char *path) {
    struct stat sb;
    return stat(path, &sb) == 0;
}

typedef struct hit_collect {
    uint32_t *rows;
    uint32_t  count;
    uint32_t  cap;
    uint32_t  stop_after; /* 0 = unlimited */
} hit_collect_t;

static vx_status_t on_hit_collect(void *ctx, uint32_t row_idx, bool *out_stop) {
    hit_collect_t *hc = (hit_collect_t *)ctx;
    if (hc->rows && hc->count < hc->cap) {
        hc->rows[hc->count] = row_idx;
    }
    hc->count++;
    if (hc->stop_after > 0u && hc->count >= hc->stop_after) {
        *out_stop = true;
    }
    return VX_OK;
}

static void dummy_owner_destroy(vx_owner_t *o) {
    (void)o;
}

static void set_valid(uint64_t *bits, uint32_t row, bool valid) {
    uint32_t w = row >> 6;
    uint64_t m = 1ULL << (row & 63u);
    if (valid) bits[w] |= m;
    else       bits[w] &= ~m;
}

/* ============================================================================
 * Test 1: Hash .idx Format, Empty Index, Inline/Posting Lists & Early Stop
 * ============================================================================ */
static void test_hash_idx_empty_and_posting_lists(void) {
    printf("[1/7] Testing vx_idx_format_path, empty Hash .idx, unique & posting lists...\n");
    const char *dir = "/tmp/vex_test_idx_1";
    reset_dir(dir);

    /* Verify exact zero-padded formatting matches vx_manifest sweep grammar */
    char pbuf[256];
    CHECK(vx_idx_format_path(dir, 42ULL, 7u, pbuf, sizeof(pbuf)) == VX_OK);
    CHECK(strcmp(pbuf, "/tmp/vex_test_idx_1/seg_00000042_i0007.idx") == 0);

    /* Create segment:
     * Col 0: U64 PK (unique, some duplicated in col 2)
     * Col 1: I64 all-NULL (to verify 0-entry empty Hash .idx)
     * Col 2: U64 group (rows 0..24 have value 999 -> posting list; row 25..49 unique!)
     */
    const uint32_t N = 64u;
    vx_type_t types[3] = { VX_TYPE_U64, VX_TYPE_I64, VX_TYPE_U64 };

    uint64_t *c0 = (uint64_t *)calloc(N, sizeof(uint64_t));
    int64_t  *c1 = (int64_t *)calloc(N, sizeof(int64_t));
    uint64_t *v1 = (uint64_t *)calloc(VX_BITMAP_WORDS, sizeof(uint64_t));
    uint64_t *c2 = (uint64_t *)calloc(N, sizeof(uint64_t));
    CHECK(c0 && c1 && v1 && c2);

    for (uint32_t r = 0; r < N; ++r) {
        c0[r] = 1000ULL + r;
        c2[r] = (r < 25u) ? 999ULL : (2000ULL + r);
    }

    vx_chunk_t ch;
    memset(&ch, 0, sizeof(ch));
    vx_owner_init(&ch.hdr, VX_OWN_CHUNK, dummy_owner_destroy);
    ch.nrows = N;
    ch.ncols = 3u;
    vx_col_chunk_t cols[3];
    memset(cols, 0, sizeof(cols));
    cols[0].type = VX_TYPE_U64; cols[0].data = c0;
    cols[1].type = VX_TYPE_I64; cols[1].data = c1; cols[1].has_nulls = 1u; cols[1].validity = v1;
    cols[2].type = VX_TYPE_U64; cols[2].data = c2;
    ch.cols = cols;

    const vx_chunk_t *chunks[1] = { &ch };
    char seg_path[PATH_MAX];
    CHECK(vx_seg_format_path(dir, 1ULL, seg_path, sizeof(seg_path)) == VX_OK);

    vx_seg_write_cfg_t wcfg = {
        .table_id   = 1u,
        .segment_id = 1ULL,
        .lsn_max    = 10ULL,
        .ncols      = 3u,
        .pk_col_idx = 0u,
        .col_types  = types,
        .chunks     = chunks,
        .delmaps    = NULL,
        .nchunks    = 1u,
        .spill_dir  = dir
    };
    vx_seg_write_info_t winfo;
    CHECK(vx_seg_write(seg_path, &wcfg, &winfo) == VX_OK);

    vx_seg_t *seg = NULL;
    CHECK(vx_seg_open(seg_path, &seg) == VX_OK);

    /* 1A. Empty Hash .idx (col 1 all-NULL) */
    uint32_t cid_empty[1] = { 1u };
    vx_man_index_def_t def_empty = {
        .index_id = 1u, .name = "idx_empty", .col_ids = cid_empty, .ncols = 1u,
        .flags = VX_IDX_FLAG_HASH
    };
    vx_idx_file_t *idx_empty = NULL;
    CHECK(vx_idx_build_from_seg(dir, seg, &def_empty, &idx_empty) == VX_OK);
    CHECK(idx_empty->file_hdr->kind == VX_IDX_KIND_HASH);
    CHECK(idx_empty->file_hdr->aux_param == 0u);
    CHECK(idx_empty->file_hdr->root_off == 0ULL);

    uint8_t k8[8];
    vx_key_encode_i64(0, k8);
    uint32_t hits[64];
    hit_collect_t hc = { .rows = hits, .cap = 64u };
    CHECK(vx_idx_lookup_eq(idx_empty, NULL, k8, 8u, on_hit_collect, &hc) == VX_OK);
    CHECK(hc.count == 0u);

    /* vx_art_open() must reject a HASH .idx file with VX_ERR_CORRUPT */
    vx_idx_file_t *wrong_kind = NULL;
    CHECK(vx_art_open(idx_empty->file_path, &wrong_kind) == VX_ERR_CORRUPT);
    vx_idx_close(idx_empty);

    /* 1B. Unique Hash violation (VX_IDX_FLAG_UNIQUE on col 2 with duplicates) */
    uint32_t cid_grp[1] = { 2u };
    vx_man_index_def_t def_uniq_fail = {
        .index_id = 2u, .name = "idx_u_fail", .col_ids = cid_grp, .ncols = 1u,
        .flags = VX_IDX_FLAG_UNIQUE /* defaults to Hash! */
    };
    vx_idx_file_t *idx_u = NULL;
    CHECK(vx_idx_build_from_seg(dir, seg, &def_uniq_fail, &idx_u) == VX_ERR_UNIQUE);

    /* 1C. Non-unique Hash .idx on col 2 (25 rows in posting list + single inline leaves) */
    vx_man_index_def_t def_hash = {
        .index_id = 3u, .name = "idx_grp", .col_ids = cid_grp, .ncols = 1u,
        .flags = VX_IDX_FLAG_HASH
    };
    vx_idx_file_t *idx_h = NULL;
    CHECK(vx_idx_build_from_seg(dir, seg, &def_hash, &idx_h) == VX_OK);

    /* Probe key=999 (25 hits) */
    vx_key_encode_u64(999ULL, k8);
    memset(&hc, 0, sizeof(hc)); hc.rows = hits; hc.cap = 64u;
    CHECK(vx_idx_lookup_eq(idx_h, NULL, k8, 8u, on_hit_collect, &hc) == VX_OK);
    CHECK(hc.count == 25u);
    for (uint32_t i = 0; i < 25u; ++i) CHECK(hits[i] == i);

    /* Early termination after 5 hits */
    memset(&hc, 0, sizeof(hc)); hc.rows = hits; hc.cap = 64u; hc.stop_after = 5u;
    CHECK(vx_idx_lookup_eq(idx_h, NULL, k8, 8u, on_hit_collect, &hc) == VX_OK);
    CHECK(hc.count == 5u);

    /* Probe with delmap filtering out even rows in posting list */
    vx_delmap_t *dm = vx_delmap_create(N);
    CHECK(dm != NULL);
    for (uint32_t r = 0; r < 25u; r += 2u) {
        dm->bits[r >> 6] |= (1ULL << (r & 63u));
        dm->live_count--;
    }
    const vx_delmap_t *dms[1] = { dm };
    memset(&hc, 0, sizeof(hc)); hc.rows = hits; hc.cap = 64u;
    CHECK(vx_idx_lookup_eq(idx_h, dms, k8, 8u, on_hit_collect, &hc) == VX_OK);
    CHECK(hc.count == 12u); /* 1, 3, ..., 23 */
    for (uint32_t i = 0; i < 12u; ++i) CHECK(hits[i] == (i * 2u + 1u));

    /* Probe inline single-row key=2040 (row 40) */
    vx_key_encode_u64(2040ULL, k8);
    memset(&hc, 0, sizeof(hc)); hc.rows = hits; hc.cap = 64u;
    CHECK(vx_idx_lookup_eq(idx_h, dms, k8, 8u, on_hit_collect, &hc) == VX_OK);
    CHECK(hc.count == 1u && hits[0] == 40u);

    vx_owner_release(&dm->hdr);
    vx_idx_close(idx_h);
    vx_owner_release(&seg->hdr);
    free(c0); free(c1); free(v1); free(c2);
}

/* ============================================================================
 * Test 2: M15-Encoded Columns (FoR+BP, RLE, Dict) + Multi-Col Composite Keys
 * ============================================================================ */
static void test_m15_encoded_and_composite_indexes(void) {
    printf("[2/7] Testing Hash & ART build/lookup over M15 FoR+BP, RLE, Dict & composite keys...\n");
    const char *dir = "/tmp/vex_test_idx_m15";
    reset_dir(dir);

    /* 2 chunks (500 rows total) crafted to trigger VX_ENC_FOR_BP, VX_ENC_RLE, VX_ENC_DICT */
    const uint32_t C0 = 256u, C1 = 244u;
    vx_type_t types[5] = { VX_TYPE_U64, VX_TYPE_I64, VX_TYPE_U64, VX_TYPE_BOOL, VX_TYPE_STR };

    vx_chunk_t *chunks[2];
    vx_col_chunk_t *col_allocs[2];
    vx_strpool_t strpools[2];

    for (int ci = 0; ci < 2; ++ci) {
        uint32_t nr = (ci == 0) ? C0 : C1;
        uint32_t base = (ci == 0) ? 0u : C0;
        vx_chunk_t *ch = (vx_chunk_t *)calloc(1u, sizeof(*ch));
        vx_col_chunk_t *cols = (vx_col_chunk_t *)calloc(5u, sizeof(*cols));
        CHECK(ch && cols);
        vx_owner_init(&ch->hdr, VX_OWN_CHUNK, dummy_owner_destroy);
        ch->nrows = nr;
        ch->ncols = 5u;
        ch->cols  = cols;

        uint64_t     *pk   = (uint64_t *)malloc(nr * sizeof(uint64_t));
        int64_t      *forb = (int64_t *)malloc(nr * sizeof(int64_t));
        uint64_t     *rle  = (uint64_t *)malloc(nr * sizeof(uint64_t));
        uint8_t      *bcol = (uint8_t *)malloc(nr * sizeof(uint8_t));
        vx_strview_t *strs = (vx_strview_t *)calloc(nr, sizeof(vx_strview_t));
        CHECK(pk && forb && rle && bcol && strs);
        CHECK(vx_strpool_init(&strpools[ci], 4u) == VX_OK);

        static const char *dict_words[4] = {
            "alpha_long_string_token_00",
            "beta_long_string_token_01",
            "gamma_long_string_token_02",
            "delta_long_string_token_03"
        };

        for (uint32_t r = 0; r < nr; ++r) {
            uint32_t gr = base + r;
            pk[r]   = (uint64_t)gr;
            forb[r] = 1000000LL + (int64_t)(gr % 16u); /* narrow 4-bit range -> FOR_BP */
            rle[r]  = (uint64_t)(gr / 32u);            /* long runs of 32 -> RLE */
            bcol[r] = (uint8_t)((gr & 1u) != 0u);
            if (gr % 10u == 0u) {
                /* Embed NUL byte inside inline string to exercise escaped String encoding */
                uint8_t emb[6] = { 'a', 0x00, 'b', (uint8_t)('0' + (gr % 7u)), 'c', 'd' };
                strs[r] = vx_strview_inline(emb, 6);
            } else {
                const char *w = dict_words[gr % 4u];
                CHECK(vx_strpool_append(&strpools[ci], (const uint8_t *)w,
                                        (int32_t)strlen(w), &strs[r]) == VX_OK);
            }
        }

        cols[0].type = VX_TYPE_U64;  cols[0].data = pk;
        cols[1].type = VX_TYPE_I64;  cols[1].data = forb;
        cols[2].type = VX_TYPE_U64;  cols[2].data = rle;
        cols[3].type = VX_TYPE_BOOL; cols[3].data = bcol;
        cols[4].type = VX_TYPE_STR;  cols[4].data = strs; cols[4].strpool = &strpools[ci];
        chunks[ci] = ch;
        col_allocs[ci] = cols;
    }

    char seg_path[PATH_MAX];
    CHECK(vx_seg_format_path(dir, 2ULL, seg_path, sizeof(seg_path)) == VX_OK);
    vx_seg_write_cfg_t wcfg = {
        .table_id   = 1u, .segment_id = 2ULL, .lsn_max = 20ULL,
        .ncols = 5u, .pk_col_idx = 0u, .col_types = types,
        .chunks = (const vx_chunk_t *const *)chunks, .nchunks = 2u, .spill_dir = dir
    };
    vx_seg_write_info_t winfo;
    CHECK(vx_seg_write(seg_path, &wcfg, &winfo) == VX_OK);

    for (int ci = 0; ci < 2; ++ci) {
        free((void *)col_allocs[ci][0].data);
        free((void *)col_allocs[ci][1].data);
        free((void *)col_allocs[ci][2].data);
        free((void *)col_allocs[ci][3].data);
        free((void *)col_allocs[ci][4].data);
        vx_strpool_destroy(&strpools[ci]);
        free(col_allocs[ci]);
        free(chunks[ci]);
    }

    vx_seg_t *seg = NULL;
    CHECK(vx_seg_open(seg_path, &seg) == VX_OK);

    /* Build Hash index on STR column (col 4) across multi-chunk VX_ENC_PLAIN segment */
    uint32_t c_str[1] = { 4u };
    vx_man_index_def_t d_str = {
        .index_id = 1u, .name = "h_str", .col_ids = c_str, .ncols = 1u, .flags = VX_IDX_FLAG_HASH
    };
    vx_idx_file_t *h_str = NULL;
    CHECK(vx_idx_build_from_seg(dir, seg, &d_str, &h_str) == VX_OK);

    /* Probe embedded-NUL string matching gr % 10 == 0 && gr % 7 == 3 */
    uint8_t emb_needle[6] = { 'a', 0x00, 'b', '3', 'c', 'd' };
    uint8_t enc_needle[128];
    size_t  eklen = vx_key_encode_str(emb_needle, 6, enc_needle);
    uint32_t hits[600];
    hit_collect_t hc = { .rows = hits, .cap = 600u };
    CHECK(vx_idx_lookup_eq(h_str, NULL, enc_needle, (uint32_t)eklen, on_hit_collect, &hc) == VX_OK);
    CHECK(hc.count > 0u);
    for (uint32_t i = 0; i < hc.count; ++i) {
        CHECK((hits[i] % 10u) == 0u && (hits[i] % 7u) == 3u);
    }

    /* Probe out-of-line strpool string "alpha_long_string_token_00" (gr % 4 == 0 && gr % 10 != 0) */
    const char *a_str = "alpha_long_string_token_00";
    eklen = vx_key_encode_str((const uint8_t *)a_str, (int32_t)strlen(a_str), enc_needle);
    memset(&hc, 0, sizeof(hc)); hc.rows = hits; hc.cap = 600u;
    CHECK(vx_idx_lookup_eq(h_str, NULL, enc_needle, (uint32_t)eklen, on_hit_collect, &hc) == VX_OK);
    CHECK(hc.count == 100u); /* 500/4 = 125 minus multiples of 20 (25) = 100 rows */
    for (uint32_t i = 0; i < hc.count; ++i) {
        CHECK((hits[i] % 4u) == 0u && (hits[i] % 10u) != 0u);
    }
    vx_idx_close(h_str);

    /* Build ART composite [BOOL, I64, U64] */
    uint32_t c_comp[3] = { 3u, 1u, 2u };
    vx_man_index_def_t d_comp = {
        .index_id = 2u, .name = "art_comp", .col_ids = c_comp, .ncols = 3u, .flags = VX_IDX_FLAG_ART
    };
    vx_idx_file_t *art_comp = NULL;
    CHECK(vx_idx_build_from_seg(dir, seg, &d_comp, &art_comp) == VX_OK);

    /* Lookup composite key for gr=35: bool=1, col1=1000000+(35%16)=1000003, col2=35/32=1 */
    uint8_t comp_k[1 + 8 + 8];
    vx_key_encode_bool(1u, comp_k);
    vx_key_encode_i64(1000003LL, comp_k + 1u);
    vx_key_encode_u64(1ULL, comp_k + 9u);
    memset(&hc, 0, sizeof(hc)); hc.rows = hits; hc.cap = 600u;
    CHECK(vx_idx_lookup_eq(art_comp, NULL, comp_k, sizeof(comp_k), on_hit_collect, &hc) == VX_OK);
    CHECK(hc.count == 2u && hits[0] == 35u && hits[1] == 51u);

    /* Hash index on composite key [bool, i64, u64, str] */
    uint32_t c_comp4[4] = { 3u, 1u, 2u, 4u };
    vx_man_index_def_t d_hcomp = {
        .index_id = 3u, .name = "h_comp4", .col_ids = c_comp4, .ncols = 4u, .flags = VX_IDX_FLAG_HASH
    };
    vx_idx_file_t *h_comp = NULL;
    CHECK(vx_idx_build_from_seg(dir, seg, &d_hcomp, &h_comp) == VX_OK);

    uint8_t comp4_k[128];
    memcpy(comp4_k, comp_k, 17u);
    const char *d_tok = "delta_long_string_token_03"; /* 35 % 4 == 3, 35 % 10 != 0 */
    size_t slen4 = vx_key_encode_str((const uint8_t *)d_tok, (int32_t)strlen(d_tok), comp4_k + 17u);
    memset(&hc, 0, sizeof(hc)); hc.rows = hits; hc.cap = 600u;
    CHECK(vx_idx_lookup_eq(h_comp, NULL, comp4_k, (uint32_t)(17u + slen4), on_hit_collect, &hc) == VX_OK);
    CHECK(hc.count == 2u && hits[0] == 35u && hits[1] == 51u);

    vx_idx_close(art_comp);
    vx_idx_close(h_comp);
    vx_owner_release(&seg->hdr);

    /* Sub-test: M15-encoded synthetic cold segment (VX_ENC_FOR_BP, VX_ENC_RLE, VX_ENC_DICT) */
    {
        const uint32_t M = 64u;
        int64_t  i64_vals[64];
        uint64_t u64_vals[64];
        uint32_t str_codes[64];
        uint64_t val0 = UINT64_MAX;
        uint64_t val2 = UINT64_MAX;
        set_valid(&val0, 2u, false);
        set_valid(&val0, 17u, false);
        set_valid(&val2, 5u, false);

        for (uint32_t r = 0; r < M; ++r) {
            i64_vals[r]  = 5000000LL + (int64_t)(r % 8u);
            u64_vals[r]  = 100ULL + (uint64_t)(r / 16u);
            str_codes[r] = (r == 5u) ? 0u : (r % 4u);
        }

        vx_seg_t syn_seg;
        memset(&syn_seg, 0, sizeof(syn_seg));
        vx_owner_init(&syn_seg.hdr, VX_OWN_SEGMENT, dummy_owner_destroy);
        CHECK(vx_strpool_init(&syn_seg.strpool, 4u) == VX_OK);

        const uint8_t emb_long[] = "dict_emb\0nul_long_token_two";
        const char *tok1 = "dict_long_string_token_one";
        vx_strview_t dict[4];
        dict[0] = vx_strview_inline((const uint8_t *)"in_tok_0", 8);
        CHECK(vx_strpool_append(&syn_seg.strpool, (const uint8_t *)tok1,
                                (int32_t)strlen(tok1), &dict[1]) == VX_OK);
        CHECK(vx_strpool_append(&syn_seg.strpool, emb_long,
                                (int32_t)(sizeof(emb_long) - 1u), &dict[2]) == VX_OK);
        dict[3] = vx_strview_inline((const uint8_t *)"tiny", 4);

        const size_t seg_buf_cap = 32768u;
        uint8_t *seg_buf = calloc(1u, seg_buf_cap);
        CHECK(seg_buf != NULL);
        size_t off = 64u;

        /* Copy validity bitmaps into seg_buf */
        uint64_t val0_off = off;
        memcpy(seg_buf + off, &val0, sizeof(val0));
        off += 64u;
        uint64_t val2_off = off;
        memcpy(seg_buf + off, &val2, sizeof(val2));
        off += 64u;

        /* Col 0: FOR_BP (I64) */
        size_t for_off = off, for_len = 0u;
        CHECK(vx_enc_for_bp_encode(i64_vals, VX_TYPE_I64, (const uint64_t *)(seg_buf + val0_off),
                                   M, seg_buf + for_off, seg_buf_cap - for_off, &for_len) == VX_OK);
        off = (size_t)vx_align64((uint64_t)(for_off + for_len));

        /* Col 1: RLE (U64) */
        size_t rle_off = off, rle_len = 0u;
        CHECK(vx_enc_rle_encode(u64_vals, VX_TYPE_U64, NULL, NULL,
                                M, seg_buf + rle_off, seg_buf_cap - rle_off, &rle_len) == VX_OK);
        off = (size_t)vx_align64((uint64_t)(rle_off + rle_len));

        /* Col 2: DICT (STR) */
        size_t dict_off = off, dict_len = sizeof(dict);
        memcpy(seg_buf + dict_off, dict, dict_len);
        off = (size_t)vx_align64((uint64_t)(dict_off + dict_len));
        size_t code_off = off, code_len = 0u;
        CHECK(vx_enc_dict_encode(str_codes, M, 4u,
                                 seg_buf + code_off, seg_buf_cap - code_off, &code_len) == VX_OK);
        off = (size_t)vx_align64((uint64_t)(code_off + code_len));

        /* Per-column chunk_meta[1] */
        vx_seg_chunk_meta_t cm0 = { .page_off = 0u, .page_len = (uint32_t)for_len };
        vx_seg_chunk_meta_t cm1 = { .page_off = 0u, .page_len = (uint32_t)rle_len };
        vx_seg_chunk_meta_t cm2 = { .page_off = 0u, .page_len = (uint32_t)code_len };
        size_t cm0_off = off; memcpy(seg_buf + off, &cm0, sizeof(cm0)); off += 64u;
        size_t cm1_off = off; memcpy(seg_buf + off, &cm1, sizeof(cm1)); off += 64u;
        size_t cm2_off = off; memcpy(seg_buf + off, &cm2, sizeof(cm2)); off += 64u;

        vx_seg_hdr_t syn_hdr;
        memset(&syn_hdr, 0, sizeof(syn_hdr));
        memcpy(syn_hdr.magic, VX_SEG_MAGIC, 8u);
        syn_hdr.version    = VX_SEG_VERSION;
        syn_hdr.table_id   = 1u;
        syn_hdr.ncols      = 3u;
        syn_hdr.segment_id = 99ULL;
        syn_hdr.nrows      = M;
        syn_hdr.lsn_max    = 1ULL;

        vx_seg_footer_t syn_footer;
        memset(&syn_footer, 0, sizeof(syn_footer));
        memcpy(syn_footer.magic, VX_SEG_MAGIC, 8u);
        syn_footer.file_bytes = off;
        syn_footer.nchunks    = 1u;

        vx_seg_col_desc_t cds[3];
        memset(cds, 0, sizeof(cds));
        cds[0] = (vx_seg_col_desc_t){
            .col_id = 0u, .type = VX_TYPE_I64, .encoding = VX_ENC_FOR_BP, .has_nulls = 1u,
            .data_off = for_off, .data_len = for_len,
            .validity_off = val0_off, .validity_len = sizeof(val0),
            .chunk_meta_off = cm0_off
        };
        cds[1] = (vx_seg_col_desc_t){
            .col_id = 1u, .type = VX_TYPE_U64, .encoding = VX_ENC_RLE, .has_nulls = 0u,
            .data_off = rle_off, .data_len = rle_len,
            .chunk_meta_off = cm1_off
        };
        cds[2] = (vx_seg_col_desc_t){
            .col_id = 2u, .type = VX_TYPE_STR, .encoding = VX_ENC_DICT, .has_nulls = 1u,
            .data_off = code_off, .data_len = code_len,
            .validity_off = val2_off, .validity_len = sizeof(val2),
            .chunk_meta_off = cm2_off, .dict_off = dict_off, .dict_len = dict_len, .dict_count = 4u
        };

        vx_col_chunk_t syn_cols[3];
        memset(syn_cols, 0, sizeof(syn_cols));
        syn_cols[0] = (vx_col_chunk_t){
            .type = VX_TYPE_I64, .encoding = VX_ENC_FOR_BP, .has_nulls = 1u,
            .data = seg_buf + for_off, .validity = (const uint64_t *)(seg_buf + val0_off)
        };
        syn_cols[1] = (vx_col_chunk_t){
            .type = VX_TYPE_U64, .encoding = VX_ENC_RLE, .has_nulls = 0u,
            .data = seg_buf + rle_off
        };
        syn_cols[2] = (vx_col_chunk_t){
            .type = VX_TYPE_STR, .encoding = VX_ENC_DICT, .has_nulls = 1u,
            .data = seg_buf + code_off, .validity = (const uint64_t *)(seg_buf + val2_off),
            .strpool = &syn_seg.strpool
        };

        vx_chunk_t syn_chunk;
        memset(&syn_chunk, 0, sizeof(syn_chunk));
        vx_owner_init(&syn_chunk.hdr, VX_OWN_CHUNK, dummy_owner_destroy);
        syn_chunk.nrows   = M;
        syn_chunk.ncols   = 3u;
        syn_chunk.tier    = VX_TIER_COLD_MMAP;
        syn_chunk.backing = &syn_seg.hdr;
        syn_chunk.cols    = syn_cols;

        vx_chunk_t *syn_views[1] = { &syn_chunk };
        syn_seg.mmap_base   = seg_buf;
        syn_seg.mmap_len    = off;
        syn_seg.file_hdr    = &syn_hdr;
        syn_seg.footer      = &syn_footer;
        syn_seg.col_dir     = cds;
        syn_seg.chunk_views = syn_views;
        syn_seg.nchunks     = 1u;

        /* 1) Hash on single DICT column (col 2): embedded NUL + out-of-line strpool, excluding NULL row 5 */
        uint32_t m15_c_dict[1] = { 2u };
        vx_man_index_def_t m15_d_dict = {
            .index_id = 10u, .name = "m15_h_dict", .col_ids = m15_c_dict, .ncols = 1u,
            .flags = VX_IDX_FLAG_HASH
        };
        vx_idx_file_t *m15_h_dict = NULL;
        CHECK(vx_idx_build_from_seg(dir, &syn_seg, &m15_d_dict, &m15_h_dict) == VX_OK);
        CHECK(m15_h_dict->file_hdr->nrows_indexed == 63u);

        eklen = vx_key_encode_str(emb_long, (int32_t)(sizeof(emb_long) - 1u), enc_needle);
        memset(&hc, 0, sizeof(hc)); hc.rows = hits; hc.cap = 600u;
        CHECK(vx_idx_lookup_eq(m15_h_dict, NULL, enc_needle, (uint32_t)eklen, on_hit_collect, &hc) == VX_OK);
        CHECK(hc.count == 16u);
        for (uint32_t i = 0; i < hc.count; ++i) CHECK((hits[i] % 4u) == 2u);

        eklen = vx_key_encode_str((const uint8_t *)"in_tok_0", 8, enc_needle);
        memset(&hc, 0, sizeof(hc)); hc.rows = hits; hc.cap = 600u;
        CHECK(vx_idx_lookup_eq(m15_h_dict, NULL, enc_needle, (uint32_t)eklen, on_hit_collect, &hc) == VX_OK);
        CHECK(hc.count == 16u);
        for (uint32_t i = 0; i < hc.count; ++i) CHECK((hits[i] % 4u) == 0u && hits[i] != 5u);
        vx_idx_close(m15_h_dict);

        /* 2) Composite Hash [FOR_BP, RLE, DICT] excludes rows 2, 5, 17 -> 61 indexed rows */
        uint32_t m15_c_comp[3] = { 0u, 1u, 2u };
        vx_man_index_def_t m15_d_hcomp = {
            .index_id = 11u, .name = "m15_h_comp", .col_ids = m15_c_comp, .ncols = 3u,
            .flags = VX_IDX_FLAG_HASH
        };
        vx_idx_file_t *m15_h_comp = NULL;
        CHECK(vx_idx_build_from_seg(dir, &syn_seg, &m15_d_hcomp, &m15_h_comp) == VX_OK);
        CHECK(m15_h_comp->file_hdr->nrows_indexed == 61u);

        /* Key for r=16 & r=24: i64=5000000, u64=101, str="in_tok_0" */
        uint8_t m15_k[64];
        vx_key_encode_i64(5000000LL, m15_k);
        vx_key_encode_u64(101ULL, m15_k + 8u);
        size_t sl0 = vx_key_encode_str((const uint8_t *)"in_tok_0", 8, m15_k + 16u);
        memset(&hc, 0, sizeof(hc)); hc.rows = hits; hc.cap = 600u;
        CHECK(vx_idx_lookup_eq(m15_h_comp, NULL, m15_k, (uint32_t)(16u + sl0), on_hit_collect, &hc) == VX_OK);
        CHECK(hc.count == 2u && hits[0] == 16u && hits[1] == 24u);

        /* Key for r=2 (NULL in col 0) vs r=10 (valid): only row 10 is indexed */
        vx_key_encode_i64(5000002LL, m15_k);
        vx_key_encode_u64(100ULL, m15_k + 8u);
        size_t sl2 = vx_key_encode_str(emb_long, (int32_t)(sizeof(emb_long) - 1u), m15_k + 16u);
        memset(&hc, 0, sizeof(hc)); hc.rows = hits; hc.cap = 600u;
        CHECK(vx_idx_lookup_eq(m15_h_comp, NULL, m15_k, (uint32_t)(16u + sl2), on_hit_collect, &hc) == VX_OK);
        CHECK(hc.count == 1u && hits[0] == 10u);
        vx_idx_close(m15_h_comp);

        /* 3) Composite ART [FOR_BP, RLE, DICT] -> eq probe + unbounded range scan */
        vx_man_index_def_t m15_d_acomp = {
            .index_id = 12u, .name = "m15_art_comp", .col_ids = m15_c_comp, .ncols = 3u,
            .flags = VX_IDX_FLAG_ART
        };
        vx_idx_file_t *m15_a_comp = NULL;
        CHECK(vx_idx_build_from_seg(dir, &syn_seg, &m15_d_acomp, &m15_a_comp) == VX_OK);
        CHECK(m15_a_comp->file_hdr->nrows_indexed == 61u);

        memset(&hc, 0, sizeof(hc)); hc.rows = hits; hc.cap = 600u;
        CHECK(vx_idx_lookup_eq(m15_a_comp, NULL, m15_k, (uint32_t)(16u + sl2), on_hit_collect, &hc) == VX_OK);
        CHECK(hc.count == 1u && hits[0] == 10u);

        vx_art_bound_t lo = { .unbounded = true }, hi = { .unbounded = true };
        memset(&hc, 0, sizeof(hc)); hc.rows = hits; hc.cap = 600u;
        CHECK(vx_art_scan_range(m15_a_comp, NULL, lo, hi, on_hit_collect, &hc) == VX_OK);
        CHECK(hc.count == 61u);
        vx_idx_close(m15_a_comp);

        vx_strpool_destroy(&syn_seg.strpool);
        free(seg_buf);
    }
}

/* ============================================================================
 * Test 3: SQL NULL and IEEE NaN Exclusion & -0.0 == +0.0 Normalization
 * ============================================================================ */
static void test_null_and_nan_exclusion(void) {
    printf("[3/7] Testing SQL NULL & IEEE NaN exclusion + -0.0/+0.0 unique behavior...\n");
    const char *dir = "/tmp/vex_test_idx_nan";
    reset_dir(dir);

    const uint32_t N = 12u;
    vx_type_t types[2] = { VX_TYPE_U64, VX_TYPE_F64 };
    uint64_t *pks = (uint64_t *)calloc(N, sizeof(uint64_t));
    double   *fvals = (double *)calloc(N, sizeof(double));
    uint64_t *val  = (uint64_t *)calloc(VX_BITMAP_WORDS, sizeof(uint64_t));
    CHECK(pks && fvals && val);

    for (uint32_t r = 0; r < N; ++r) {
        pks[r] = r + 1u;
        set_valid(val, r, true);
    }
    /* Rows 0,1 = NULL; Rows 2,3 = NaN; Row 4 = -0.0; Rows 5..11 = unique finite floats */
    set_valid(val, 0u, false);
    set_valid(val, 1u, false);
    fvals[2] = NAN;
    fvals[3] = -NAN;
    fvals[4] = -0.0;
    for (uint32_t r = 5u; r < N; ++r) fvals[r] = (double)r * 1.25;

    vx_chunk_t ch;
    memset(&ch, 0, sizeof(ch));
    vx_owner_init(&ch.hdr, VX_OWN_CHUNK, dummy_owner_destroy);
    ch.nrows = N; ch.ncols = 2u;
    vx_col_chunk_t cols[2];
    memset(cols, 0, sizeof(cols));
    cols[0].type = VX_TYPE_U64; cols[0].data = pks;
    cols[1].type = VX_TYPE_F64; cols[1].data = fvals; cols[1].has_nulls = 1u; cols[1].validity = val;
    ch.cols = cols;

    const vx_chunk_t *chunks[1] = { &ch };
    char seg_path[PATH_MAX];
    CHECK(vx_seg_format_path(dir, 10ULL, seg_path, sizeof(seg_path)) == VX_OK);
    vx_seg_write_cfg_t wcfg = {
        .table_id = 1u, .segment_id = 10ULL, .lsn_max = 1ULL, .ncols = 2u,
        .pk_col_idx = 0u, .col_types = types, .chunks = chunks, .nchunks = 1u, .spill_dir = dir
    };
    vx_seg_write_info_t winfo;
    CHECK(vx_seg_write(seg_path, &wcfg, &winfo) == VX_OK);

    vx_seg_t *seg = NULL;
    CHECK(vx_seg_open(seg_path, &seg) == VX_OK);

    /* Unique Hash index on F64 must succeed (2 NULLs + 2 NaNs excluded -> 8 unique keys) */
    uint32_t cf[1] = { 1u };
    vx_man_index_def_t dh = {
        .index_id = 1u, .name = "uf", .col_ids = cf, .ncols = 1u,
        .flags = VX_IDX_FLAG_UNIQUE | VX_IDX_FLAG_HASH
    };
    vx_idx_file_t *uh = NULL;
    CHECK(vx_idx_build_from_seg(dir, seg, &dh, &uh) == VX_OK);
    CHECK(uh->file_hdr->nrows_indexed == 8u);

    /* Lookup +0.0 finds row 4 (-0.0) */
    uint8_t fk[8];
    vx_key_encode_f64(+0.0, fk);
    uint32_t hits[16];
    hit_collect_t hc = { .rows = hits, .cap = 16u };
    CHECK(vx_idx_lookup_eq(uh, NULL, fk, 8u, on_hit_collect, &hc) == VX_OK);
    CHECK(hc.count == 1u && hits[0] == 4u);

    /* Probing NaN key (even if encoded manually) must never match any indexed row */
    vx_key_encode_f64(NAN, fk);
    memset(&hc, 0, sizeof(hc)); hc.rows = hits; hc.cap = 16u;
    CHECK(vx_idx_lookup_eq(uh, NULL, fk, 8u, on_hit_collect, &hc) == VX_OK);
    CHECK(hc.count == 0u);
    vx_idx_close(uh);

    /* Also build Unique ART and verify unbounded scan emits only 8 valid non-NaN rows */
    vx_man_index_def_t da = {
        .index_id = 2u, .name = "ua", .col_ids = cf, .ncols = 1u,
        .flags = VX_IDX_FLAG_UNIQUE | VX_IDX_FLAG_ART
    };
    vx_idx_file_t *ua = NULL;
    CHECK(vx_idx_build_from_seg(dir, seg, &da, &ua) == VX_OK);
    CHECK(ua->file_hdr->nrows_indexed == 8u);
    vx_art_bound_t lo = { .unbounded = true }, hi = { .unbounded = true };
    memset(&hc, 0, sizeof(hc)); hc.rows = hits; hc.cap = 16u;
    CHECK(vx_art_scan_range(ua, NULL, lo, hi, on_hit_collect, &hc) == VX_OK);
    CHECK(hc.count == 8u);
    vx_idx_close(ua);
    vx_owner_release(&seg->hdr);

    /* Now set row 5 = +0.0 alongside row 4 = -0.0 -> MUST fail VX_ERR_UNIQUE */
    fvals[5] = +0.0;
    char seg_path2[PATH_MAX];
    CHECK(vx_seg_format_path(dir, 11ULL, seg_path2, sizeof(seg_path2)) == VX_OK);
    wcfg.segment_id = 11ULL;
    CHECK(vx_seg_write(seg_path2, &wcfg, &winfo) == VX_OK);
    CHECK(vx_seg_open(seg_path2, &seg) == VX_OK);
    CHECK(vx_idx_build_from_seg(dir, seg, &dh, &uh) == VX_ERR_UNIQUE);

    vx_owner_release(&seg->hdr);
    free(pks); free(fvals); free(val);
}

/* ============================================================================
 * Test 4: Hash .idx Corruption Bounds Checks & SIGBUS Isolation
 * ============================================================================ */
typedef struct idx_sigbus_ctx {
    const vx_idx_file_t *idx;
    const uint8_t       *key;
    uint32_t             klen;
} idx_sigbus_ctx_t;

#if !VX_TSAN_ENABLED && !defined(_WIN32)
static vx_status_t guarded_idx_lookup_cb(void *raw) {
    idx_sigbus_ctx_t *c = (idx_sigbus_ctx_t *)raw;
    uint32_t hit = 0u;
    hit_collect_t hc = { .rows = &hit, .cap = 1u };
    return vx_idx_lookup_eq(c->idx, NULL, c->key, c->klen, on_hit_collect, &hc);
}
#endif

static void test_corruption_and_sigbus_guard(void) {
    printf("[4/7] Testing Hash .idx corruption validation & SIGBUS-guarded probes...\n");
    const char *dir = "/tmp/vex_test_idx_corrupt";
    reset_dir(dir);

    const uint32_t N = 256u;
    vx_type_t types[1] = { VX_TYPE_U64 };
    uint64_t *vals = (uint64_t *)malloc(N * sizeof(uint64_t));
    CHECK(vals != NULL);
    for (uint32_t r = 0; r < N; ++r) vals[r] = r * 17ULL;

    vx_chunk_t ch;
    memset(&ch, 0, sizeof(ch));
    vx_owner_init(&ch.hdr, VX_OWN_CHUNK, dummy_owner_destroy);
    ch.nrows = N; ch.ncols = 1u;
    vx_col_chunk_t col = { .type = VX_TYPE_U64, .data = vals };
    ch.cols = &col;

    const vx_chunk_t *chunks[1] = { &ch };
    char seg_path[PATH_MAX];
    CHECK(vx_seg_format_path(dir, 20ULL, seg_path, sizeof(seg_path)) == VX_OK);
    vx_seg_write_cfg_t wcfg = {
        .table_id = 1u, .segment_id = 20ULL, .lsn_max = 1ULL, .ncols = 1u,
        .pk_col_idx = 0u, .col_types = types, .chunks = chunks, .nchunks = 1u, .spill_dir = dir
    };
    vx_seg_write_info_t winfo;
    CHECK(vx_seg_write(seg_path, &wcfg, &winfo) == VX_OK);
    vx_seg_t *seg = NULL;
    CHECK(vx_seg_open(seg_path, &seg) == VX_OK);

    uint32_t cid[1] = { 0u };
    vx_man_index_def_t def = {
        .index_id = 1u, .name = "hc", .col_ids = cid, .ncols = 1u, .flags = VX_IDX_FLAG_HASH
    };
    vx_idx_file_t *idx = NULL;
    CHECK(vx_idx_build_from_seg(dir, seg, &def, &idx) == VX_OK);
    char ipath[PATH_MAX];
    snprintf(ipath, sizeof(ipath), "%s", idx->file_path);

    /* Make a mutable copy to inject structural corruption */
    char bad_path[PATH_MAX];
    snprintf(bad_path, sizeof(bad_path), "%s/bad.idx", dir);
    int src_fd = open(ipath, O_RDONLY);
    int dst_fd = open(bad_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(src_fd >= 0 && dst_fd >= 0);
    size_t flen = idx->mmap_len;
    uint8_t *copy = (uint8_t *)malloc(flen);
    CHECK(copy != NULL);
    CHECK(read(src_fd, copy, flen) == (ssize_t)flen);
    close(src_fd);

    /* Helper macro rewrites CRC and verifies vx_idx_open rejects with VX_ERR_CORRUPT */
    {
        uint8_t *mut = (uint8_t *)malloc(flen);
        CHECK(mut != NULL);

        /* Case A: rh_cap != hdr->aux_param */
        memcpy(mut, copy, flen);
        vx_hash_meta_t hm;
        memcpy(&hm, mut + 64u, sizeof(hm));
        hm.rh_cap += 1u;
        memcpy(mut + 64u, &hm, sizeof(hm));
        uint32_t crc = vx_crc32_update(0u, mut, 56u);
        crc = vx_crc32_update(crc, mut + 64u, flen - 64u);
        memcpy(mut + 56u, &crc, 4u);
        CHECK(pwrite(dst_fd, mut, flen, 0) == (ssize_t)flen);
        vx_idx_file_t *bad_idx = NULL;
        CHECK(vx_idx_open(bad_path, &bad_idx) == VX_ERR_CORRUPT);

        /* Case B: max_psl >= rh_cap */
        memcpy(mut, copy, flen);
        memcpy(&hm, mut + 64u, sizeof(hm));
        hm.max_psl = hm.rh_cap;
        memcpy(mut + 64u, &hm, sizeof(hm));
        crc = vx_crc32_update(0u, mut, 56u);
        crc = vx_crc32_update(crc, mut + 64u, flen - 64u);
        memcpy(mut + 56u, &crc, 4u);
        CHECK(pwrite(dst_fd, mut, flen, 0) == (ssize_t)flen);
        CHECK(vx_idx_open(bad_path, &bad_idx) == VX_ERR_CORRUPT);

        /* Case C: payload_end_off > root_off */
        memcpy(mut, copy, flen);
        memcpy(&hm, mut + 64u, sizeof(hm));
        hm.payload_end_off += 64u;
        memcpy(mut + 64u, &hm, sizeof(hm));
        crc = vx_crc32_update(0u, mut, 56u);
        crc = vx_crc32_update(crc, mut + 64u, flen - 64u);
        memcpy(mut + 56u, &crc, 4u);
        CHECK(pwrite(dst_fd, mut, flen, 0) == (ssize_t)flen);
        CHECK(vx_idx_open(bad_path, &bad_idx) == VX_ERR_CORRUPT);

        free(mut);
    }
    close(dst_fd);
    free(copy);

    /* Case D: SIGBUS guard catches truncated .idx page fault cleanly */
#if !VX_TSAN_ENABLED && !defined(_WIN32)
    CHECK(vx_mmap_guard_init() == VX_OK);
    /* Write many rows so file > 4096B (multiple OS pages!) */
    const uint32_t BIG = 4096u;
    uint64_t *big_vals = (uint64_t *)malloc(BIG * sizeof(uint64_t));
    CHECK(big_vals != NULL);
    for (uint32_t r = 0; r < BIG; ++r) big_vals[r] = r;
    ch.nrows = BIG;
    col.data = big_vals;
    char seg2[PATH_MAX];
    CHECK(vx_seg_format_path(dir, 21ULL, seg2, sizeof(seg2)) == VX_OK);
    wcfg.segment_id = 21ULL;
    CHECK(vx_seg_write(seg2, &wcfg, &winfo) == VX_OK);
    vx_seg_t *bseg = NULL;
    CHECK(vx_seg_open(seg2, &bseg) == VX_OK);
    vx_idx_file_t *bidx = NULL;
    CHECK(vx_idx_build_from_seg(dir, bseg, &def, &bidx) == VX_OK);
    CHECK(bidx->mmap_len > 8192u);

    int tfd = open(bidx->file_path, O_RDWR);
    CHECK(tfd >= 0);
    CHECK(ftruncate(tfd, 128) == 0); /* shrinks backing file to 1 page, leaving slot array unbacked */
    close(tfd);

    uint8_t probe_k[8];
    vx_key_encode_u64(1234ULL, probe_k);
    idx_sigbus_ctx_t sctx = { .idx = bidx, .key = probe_k, .klen = 8u };
    vx_mmap_fault_info_t fault;
    /* Probe inside SIGBUS guard: may fault cleanly with VX_ERR_IO if slot sits past page 0,
     * try a handful of keys to force hitting an unbacked page beyond offset 4096 */
    vx_status_t saw_io = VX_OK;
    for (uint64_t k = 0; k < 256u; ++k) {
        vx_key_encode_u64(k, probe_k);
        vx_status_t st = vx_mmap_guarded_call(guarded_idx_lookup_cb, &sctx,
                                              bidx->mmap_base, bidx->mmap_len, &fault);
        if (st == VX_ERR_IO) { saw_io = st; break; }
    }
    CHECK(saw_io == VX_ERR_IO && fault.faulted);

    vx_idx_close(bidx);
    vx_owner_release(&bseg->hdr);
    free(big_vals);
#endif

    /* Also verify unlink_on_destroy works cleanly on idx */
    atomic_store_explicit(&idx->unlink_on_destroy, true, memory_order_release);
    vx_idx_close(idx);
    CHECK(!file_exists(ipath));

    vx_owner_release(&seg->hdr);
    free(vals);
}

/* ============================================================================
 * Test 5: Manifest Sweep of Format-Path .idx & .idx.tmp Files
 * ============================================================================ */
static void test_manifest_sweep_formatted_idx(void) {
    printf("[5/7] Testing vx_manifest_sweep_orphans with seg_%%08_i%%04.idx grammar...\n");
    const char *dir = "/tmp/vex_test_idx_sweep";
    reset_dir(dir);

    char valid_idx[PATH_MAX], orphan_idx[PATH_MAX], cross_tbl_idx[PATH_MAX], tmp_idx[PATH_MAX + 8u];
    CHECK(vx_idx_format_path(dir, 5ULL, 1u, valid_idx, sizeof(valid_idx)) == VX_OK);
    CHECK(vx_idx_format_path(dir, 5ULL, 9u, orphan_idx, sizeof(orphan_idx)) == VX_OK);
    CHECK(vx_idx_format_path(dir, 6ULL, 1u, cross_tbl_idx, sizeof(cross_tbl_idx)) == VX_OK);
    snprintf(tmp_idx, sizeof(tmp_idx), "%s.tmp", valid_idx);

    int f1 = open(valid_idx, O_CREAT | O_WRONLY, 0644);     CHECK(f1 >= 0); close(f1);
    int f2 = open(orphan_idx, O_CREAT | O_WRONLY, 0644);    CHECK(f2 >= 0); close(f2);
    int f3 = open(cross_tbl_idx, O_CREAT | O_WRONLY, 0644); CHECK(f3 >= 0); close(f3);
    int f4 = open(tmp_idx, O_CREAT | O_WRONLY, 0644);       CHECK(f4 >= 0); close(f4);

    vx_man_seg_t segs[2] = {
        { .segment_id = 5ULL, .table_id = 1u },
        { .segment_id = 6ULL, .table_id = 2u }
    };
    vx_man_index_def_t idef = { .index_id = 1u };
    vx_man_table_def_t tdefs[2] = {
        { .table_id = 1u, .n_indexes = 1u, .indexes = &idef },
        { .table_id = 2u, .n_indexes = 0u, .indexes = NULL }
    };
    vx_manifest_t man = {
        .ntables = 2u, .tables = tdefs, .nsegments = 2u, .segments = segs
    };

    uint32_t removed = 0u;
    CHECK(vx_manifest_sweep_orphans(dir, &man, &removed) == VX_OK);
    CHECK(removed == 3u);
    CHECK(file_exists(valid_idx));
    CHECK(!file_exists(orphan_idx));
    CHECK(!file_exists(cross_tbl_idx));
    CHECK(!file_exists(tmp_idx));
}

/* ============================================================================
 * Test 6: Multi-Threaded Concurrent Hash + ART Lookups (TSan Verification)
 * ============================================================================ */
typedef struct mt_idx_arg {
    vx_idx_file_t     *hash_idx;
    vx_idx_file_t     *art_idx;
    const vx_delmap_t *const *delmaps;
    _Atomic uint64_t   total_hits;
} mt_idx_arg_t;

static void *mt_lookup_worker(void *arg) {
    mt_idx_arg_t *ma = (mt_idx_arg_t *)arg;
    uint32_t hits[32];
    for (uint32_t iter = 0; iter < 500u; ++iter) {
        uint8_t k8[8];
        vx_key_encode_u64((uint64_t)(iter % 200u), k8);

        hit_collect_t hc = { .rows = hits, .cap = 32u };
        CHECK(vx_idx_lookup_eq(ma->hash_idx, ma->delmaps, k8, 8u, on_hit_collect, &hc) == VX_OK);
        atomic_fetch_add_explicit(&ma->total_hits, hc.count, memory_order_relaxed);

        hc.count = 0u;
        CHECK(vx_idx_lookup_eq(ma->art_idx, ma->delmaps, k8, 8u, on_hit_collect, &hc) == VX_OK);
        atomic_fetch_add_explicit(&ma->total_hits, hc.count, memory_order_relaxed);
    }
    return NULL;
}

static void test_mt_concurrent_probes(void) {
    printf("[6/7] Testing multi-threaded concurrent Hash & ART mmap probes...\n");
    const char *dir = "/tmp/vex_test_idx_mt";
    reset_dir(dir);

    const uint32_t N = 200u;
    vx_type_t types[1] = { VX_TYPE_U64 };
    uint64_t *vals = (uint64_t *)malloc(N * sizeof(uint64_t));
    CHECK(vals != NULL);
    for (uint32_t r = 0; r < N; ++r) vals[r] = r;

    vx_chunk_t ch;
    memset(&ch, 0, sizeof(ch));
    vx_owner_init(&ch.hdr, VX_OWN_CHUNK, dummy_owner_destroy);
    ch.nrows = N; ch.ncols = 1u;
    vx_col_chunk_t col = { .type = VX_TYPE_U64, .data = vals };
    ch.cols = &col;

    const vx_chunk_t *chunks[1] = { &ch };
    char seg_path[PATH_MAX];
    CHECK(vx_seg_format_path(dir, 30ULL, seg_path, sizeof(seg_path)) == VX_OK);
    vx_seg_write_cfg_t wcfg = {
        .table_id = 1u, .segment_id = 30ULL, .lsn_max = 1ULL, .ncols = 1u,
        .pk_col_idx = 0u, .col_types = types, .chunks = chunks, .nchunks = 1u, .spill_dir = dir
    };
    vx_seg_write_info_t winfo;
    CHECK(vx_seg_write(seg_path, &wcfg, &winfo) == VX_OK);
    vx_seg_t *seg = NULL;
    CHECK(vx_seg_open(seg_path, &seg) == VX_OK);

    uint32_t cid[1] = { 0u };
    vx_man_index_def_t dh = { .index_id = 1u, .col_ids = cid, .ncols = 1u, .flags = VX_IDX_FLAG_HASH };
    vx_man_index_def_t da = { .index_id = 2u, .col_ids = cid, .ncols = 1u, .flags = VX_IDX_FLAG_ART };
    vx_idx_file_t *hi = NULL, *ai = NULL;
    CHECK(vx_idx_build_from_seg(dir, seg, &dh, &hi) == VX_OK);
    CHECK(vx_idx_build_from_seg(dir, seg, &da, &ai) == VX_OK);

    vx_delmap_t *dm = vx_delmap_create(N);
    dm->bits[0] |= 1ULL; dm->live_count--;
    const vx_delmap_t *dms[1] = { dm };

    mt_idx_arg_t arg = { .hash_idx = hi, .art_idx = ai, .delmaps = dms, .total_hits = 0u };
    pthread_t th[4];
    for (int i = 0; i < 4; ++i) CHECK(pthread_create(&th[i], NULL, mt_lookup_worker, &arg) == 0);
    for (int i = 0; i < 4; ++i) CHECK(pthread_join(th[i], NULL) == 0);

    CHECK(atomic_load_explicit(&arg.total_hits, memory_order_acquire) > 0ULL);
    vx_owner_release(&dm->hdr);
    vx_idx_close(hi);
    vx_idx_close(ai);
    vx_owner_release(&seg->hdr);
    free(vals);
}

/* ============================================================================
 * Test 7: Exhaustive k=1..N OOM Sweep for Hash + ART Index Build & Open
 * ============================================================================ */
#if defined(VEX_ENABLE_OOM_INJECT) && VEX_ENABLE_OOM_INJECT
typedef struct oom_idx_ctx {
    const char *dir;
    vx_seg_t   *seg;
    uint32_t    flags;
} oom_idx_ctx_t;

static vx_status_t oom_idx_build_and_lookup(void *raw) {
    oom_idx_ctx_t *ctx = (oom_idx_ctx_t *)raw;
    uint32_t cols[2] = { 1u, 2u }; /* FoR+BP I64 + Dict STR */
    vx_man_index_def_t def = {
        .index_id = 1u, .name = "oom_idx", .col_ids = cols, .ncols = 2u, .flags = ctx->flags
    };
    vx_idx_file_t *idx = NULL;
    vx_status_t st = vx_idx_build_from_seg(ctx->dir, ctx->seg, &def, &idx);
    if (st != VX_OK) return st;

    uint8_t probe[64];
    vx_key_encode_i64(503LL, probe);
    const char *s = "tok_three_long_string_entry";
    size_t sl = vx_key_encode_str((const uint8_t *)s, (int32_t)strlen(s), probe + 8u);
    uint32_t hit = 0u;
    hit_collect_t hc = { .rows = &hit, .cap = 1u };
    st = vx_idx_lookup_eq(idx, NULL, probe, (uint32_t)(8u + sl), on_hit_collect, &hc);
    if (st == VX_OK && hc.count == 0u) st = VX_ERR_CORRUPT;

    atomic_store_explicit(&idx->unlink_on_destroy, true, memory_order_release);
    vx_idx_close(idx);
    return st;
}

static void run_oom_sweep_idx(void) {
    printf("[7/7] Running exhaustive k=1..N OOM sweep on Hash & ART builds (encoded seg)...\n");
    const char *dir = "/tmp/vex_test_idx_oom";
    reset_dir(dir);

    const uint32_t N = 32u;
    vx_type_t types[3] = { VX_TYPE_U64, VX_TYPE_I64, VX_TYPE_STR };
    uint64_t     *pk   = (uint64_t *)malloc(N * sizeof(uint64_t));
    int64_t      *i64s = (int64_t *)malloc(N * sizeof(int64_t));
    vx_strview_t *strs = (vx_strview_t *)calloc(N, sizeof(vx_strview_t));
    vx_strpool_t  sp;
    CHECK(pk && i64s && strs);
    CHECK(vx_strpool_init(&sp, 4u) == VX_OK);

    const char *words[4] = {
        "tok_zero_long_string_entry",
        "tok_one_long_string_entry",
        "tok_two_long_string_entry",
        "tok_three_long_string_entry"
    };
    for (uint32_t r = 0; r < N; ++r) {
        pk[r]   = r;
        i64s[r] = 500LL + (int64_t)(r % 4u);
        const char *w = words[r % 4u];
        CHECK(vx_strpool_append(&sp, (const uint8_t *)w, (int32_t)strlen(w), &strs[r]) == VX_OK);
    }

    vx_chunk_t ch;
    memset(&ch, 0, sizeof(ch));
    vx_owner_init(&ch.hdr, VX_OWN_CHUNK, dummy_owner_destroy);
    ch.nrows = N; ch.ncols = 3u;
    vx_col_chunk_t cols[3];
    memset(cols, 0, sizeof(cols));
    cols[0].type = VX_TYPE_U64; cols[0].data = pk;
    cols[1].type = VX_TYPE_I64; cols[1].data = i64s;
    cols[2].type = VX_TYPE_STR; cols[2].data = strs; cols[2].strpool = &sp;
    ch.cols = cols;

    const vx_chunk_t *chunks[1] = { &ch };
    char seg_path[PATH_MAX];
    CHECK(vx_seg_format_path(dir, 40ULL, seg_path, sizeof(seg_path)) == VX_OK);
    vx_seg_write_cfg_t wcfg = {
        .table_id = 1u, .segment_id = 40ULL, .lsn_max = 1ULL, .ncols = 3u,
        .pk_col_idx = 0u, .col_types = types, .chunks = chunks, .nchunks = 1u, .spill_dir = dir
    };
    vx_seg_write_info_t winfo;
    CHECK(vx_seg_write(seg_path, &wcfg, &winfo) == VX_OK);
    vx_seg_t *seg = NULL;
    CHECK(vx_seg_open(seg_path, &seg) == VX_OK);

    const uint32_t modes[2]   = { VX_IDX_FLAG_HASH, VX_IDX_FLAG_ART };
    const char    *mnames[2]  = { "hash_idx_encoded_seg", "art_idx_encoded_seg" };
    for (int m = 0; m < 2; ++m) {
        oom_idx_ctx_t ctx = { .dir = dir, .seg = seg, .flags = modes[m] };
        vx_oom_arm(0);
        vx_status_t base_st = oom_idx_build_and_lookup(&ctx);
        uint64_t    total   = g_vx_oom_tls.count;
        vx_oom_disarm();
        CHECK(base_st == VX_OK);

        for (uint64_t k = 1ULL; k <= total + 1ULL; ++k) {
            vx_oom_arm(k);
            vx_status_t st = oom_idx_build_and_lookup(&ctx);
            uint64_t    tr = g_vx_oom_tls.triggered;
            vx_oom_disarm();
            if (tr == 0ULL) {
                CHECK(st == VX_OK);
                break;
            }
            CHECK(st != VX_OK);
        }
        printf("[PASS] OOM sweep %-24s (%llu allocation sites verified)\n",
               mnames[m], (unsigned long long)total);
    }

    vx_owner_release(&seg->hdr);
    vx_strpool_destroy(&sp);
    free(pk); free(i64s); free(strs);
}
#else
static void run_oom_sweep_idx(void) {
    printf("[7/7] (Skipped OOM injection sweep; compiled without VEX_ENABLE_OOM_INJECT=1)\n");
}
#endif

int main(void) {
    printf("=== Vex v2.0 Hash/ART Index & Encoding Verification Suite (docs/v2/31) ===\n");
    test_hash_idx_empty_and_posting_lists();
    test_m15_encoded_and_composite_indexes();
    test_null_and_nan_exclusion();
    test_corruption_and_sigbus_guard();
    test_manifest_sweep_formatted_idx();
    test_mt_concurrent_probes();
    run_oom_sweep_idx();
    printf("=== ALL docs/v2/31 INDEX TESTS PASSED SUCCESSFULLY ===\n");
    return 0;
}
