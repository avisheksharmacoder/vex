#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <assert.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "vx_types.h"
#include "vx_owner.h"
#include "vx_manifest.h"
#include "vx_tx.h"
#include "vx_wal.h"

static void reset_dir(const char *dir) {
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s && mkdir -p %s", dir, dir);
    assert(system(cmd) == 0);
}

static bool file_exists(const char *path) {
    struct stat sb;
    return stat(path, &sb) == 0;
}

typedef struct replay_log {
    uint64_t lsns[64];
    uint32_t count;
} replay_log_t;

static vx_status_t record_apply_cb(void *ctx, const vx_wal_frame_t *frame) {
    replay_log_t *rl = (replay_log_t *)ctx;
    assert(rl->count < 64u);
    rl->lsns[rl->count++] = frame->lsn;
    return VX_OK;
}

/* 1. Fresh init, <dir>/LOCK exclusivity, and clean reopen */
static void test_lock_and_init(void) {
    printf("[1/6] Testing <dir>/LOCK exclusivity and fresh wal_000001.log creation...\n");
    const char *dir = "/tmp/vex_test_wal_1";
    reset_dir(dir);

    vx_wal_mgr_t *mgr = NULL;
    vx_wal_recover_stats_t stats;
    assert(vx_wal_mgr_open_and_recover(dir, 0ULL, 0ULL, true, NULL, NULL, &mgr, &stats) == VX_OK);
    assert(mgr != NULL);
    assert(mgr->active_seq == 1ULL);
    assert(mgr->active_size == sizeof(vx_wal_file_hdr_t));

    char path[256];
    snprintf(path, sizeof(path), "%s/LOCK", dir);
    assert(file_exists(path));
    snprintf(path, sizeof(path), "%s/wal_000001.log", dir);
    assert(file_exists(path));

    /* Second opener must be rejected due to <dir>/LOCK */
    vx_wal_mgr_t *mgr2 = NULL;
    assert(vx_wal_mgr_open_and_recover(dir, 0ULL, 0ULL, true, NULL, NULL, &mgr2, NULL) == VX_ERR_IO);
    assert(mgr2 == NULL);

    assert(vx_wal_mgr_close(mgr) == VX_OK);

    /* Reopen succeeds after close releases LOCK */
    assert(vx_wal_mgr_open_and_recover(dir, 0ULL, 0ULL, true, NULL, NULL, &mgr2, &stats) == VX_OK);
    assert(mgr2->active_seq == 1ULL);
    assert(stats.segments_scanned == 1u);
    assert(vx_wal_mgr_close(mgr2) == VX_OK);
}

/* 2. Auto-rotation on max_seg_bytes & LOCK preservation across rotations */
static void test_size_auto_rotation(void) {
    printf("[2/6] Testing size-based auto-rotation and LOCK invariance...\n");
    const char *dir = "/tmp/vex_test_wal_2";
    reset_dir(dir);

    /* Force rotation after header(32) + 2 frames(2 * (32 + 64) = 192 -> 224) */
    vx_wal_mgr_t *mgr = NULL;
    assert(vx_wal_mgr_open_and_recover(dir, 0ULL, 200ULL, false, NULL, NULL, &mgr, NULL) == VX_OK);

    uint8_t payload[64];
    memset(payload, 0xAB, sizeof(payload));
    for (uint64_t lsn = 1; lsn <= 6; ++lsn) {
        assert(vx_wal_mgr_append(mgr, lsn, VX_WAL_OP_PUT_ROW, payload, sizeof(payload)) == VX_OK);
    }

    assert(mgr->active_seq >= 3ULL);
    assert(mgr->n_sealed >= 2u);

    /* Exclusive LOCK must still block a competing opener even after rotations */
    vx_wal_mgr_t *competing = NULL;
    assert(vx_wal_mgr_open_and_recover(dir, 0ULL, 200ULL, false, NULL, NULL, &competing, NULL) == VX_ERR_IO);

    assert(vx_wal_mgr_close(mgr) == VX_OK);

    /* Replay all rotated segments in ascending order */
    replay_log_t rl = { 0 };
    vx_wal_recover_stats_t stats;
    assert(vx_wal_mgr_open_and_recover(dir, 2ULL, 200ULL, false, record_apply_cb, &rl, &mgr, &stats) == VX_OK);
    assert(stats.frames_skipped == 2ULL);
    assert(stats.frames_replayed == 4ULL);
    assert(stats.max_lsn == 6ULL);
    assert(rl.count == 4u && rl.lsns[0] == 3ULL && rl.lsns[3] == 6ULL);
    assert(vx_wal_mgr_close(mgr) == VX_OK);
}

/* 3. Seal-at-snapshot checkpoint rotation + O(1) prune + LOCK still intact */
static void test_checkpoint_rotate_and_prune(void) {
    printf("[3/6] Testing checkpoint seal-at-snapshot rotation and selective prune...\n");
    const char *dir = "/tmp/vex_test_wal_3";
    reset_dir(dir);

    vx_wal_mgr_t *mgr = NULL;
    assert(vx_wal_mgr_open_and_recover(dir, 0ULL, 0ULL, false, NULL, NULL, &mgr, NULL) == VX_OK);

    const char *msg = "row";
    for (uint64_t lsn = 1; lsn <= 5; ++lsn) {
        assert(vx_wal_mgr_append(mgr, lsn, VX_WAL_OP_PUT_ROW, (const uint8_t *)msg, 3u) == VX_OK);
    }

    /* Simulate M14 snapshot_flush at flush_lsn = 5 */
    assert(vx_wal_mgr_rotate_for_checkpoint(mgr, 5ULL) == VX_OK);
    assert(mgr->active_seq == 2ULL);
    assert(mgr->n_sealed == 1u);

    /* Redundant rotate on empty active WAL is a no-op */
    assert(vx_wal_mgr_rotate_for_checkpoint(mgr, 5ULL) == VX_OK);
    assert(mgr->active_seq == 2ULL);

    /* Concurrent writes with lsn > 5 land in wal_000002.log */
    assert(vx_wal_mgr_append(mgr, 6ULL, VX_WAL_OP_PUT_ROW, (const uint8_t *)msg, 3u) == VX_OK);
    assert(vx_wal_mgr_append(mgr, 7ULL, VX_WAL_OP_PUT_ROW, (const uint8_t *)msg, 3u) == VX_OK);

    /* Rotate again at lsn = 7, write lsn = 8 into wal_000003.log */
    assert(vx_wal_mgr_rotate_for_checkpoint(mgr, 7ULL) == VX_OK);
    assert(mgr->active_seq == 3ULL);
    assert(vx_wal_mgr_append(mgr, 8ULL, VX_WAL_OP_PUT_ROW, (const uint8_t *)msg, 3u) == VX_OK);

    /* Prune checkpoint_lsn = 5: wal_000001.log unlinked, wal_000002 & wal_000003 kept */
    uint32_t unlinked = 99u;
    assert(vx_wal_mgr_prune(mgr, 5ULL, &unlinked) == VX_OK);
    assert(unlinked == 1u);

    char p1[256], p2[256], p3[256];
    snprintf(p1, sizeof(p1), "%s/wal_000001.log", dir);
    snprintf(p2, sizeof(p2), "%s/wal_000002.log", dir);
    snprintf(p3, sizeof(p3), "%s/wal_000003.log", dir);
    assert(!file_exists(p1));
    assert(file_exists(p2));
    assert(file_exists(p3));

    /* <dir>/LOCK remains held after unlinking sealed segment */
    vx_wal_mgr_t *blocked = NULL;
    assert(vx_wal_mgr_open_and_recover(dir, 5ULL, 0ULL, false, NULL, NULL, &blocked, NULL) == VX_ERR_IO);

    assert(vx_wal_mgr_close(mgr) == VX_OK);

    /* Cold recovery with checkpoint_lsn = 5 replays 6, 7, 8 cleanly */
    replay_log_t rl = { 0 };
    vx_wal_recover_stats_t stats;
    assert(vx_wal_mgr_open_and_recover(dir, 5ULL, 0ULL, false, record_apply_cb, &rl, &mgr, &stats) == VX_OK);
    assert(stats.frames_skipped == 0ULL);
    assert(stats.frames_replayed == 3ULL);
    assert(stats.max_lsn == 8ULL);
    assert(rl.count == 3u && rl.lsns[0] == 6ULL && rl.lsns[2] == 8ULL);
    assert(vx_wal_mgr_close(mgr) == VX_OK);
}

/* 4. Sweeps wal_*.log.tmp & auto-heals torn tail ONLY on highest segment */
static void test_orphan_tmp_and_tail_heal(void) {
    printf("[4/6] Testing wal_*.log.tmp sweep and highest-segment torn-tail healing...\n");
    const char *dir = "/tmp/vex_test_wal_4";
    reset_dir(dir);

    vx_wal_mgr_t *mgr = NULL;
    assert(vx_wal_mgr_open_and_recover(dir, 0ULL, 0ULL, false, NULL, NULL, &mgr, NULL) == VX_OK);
    const char *msg = "ok";
    assert(vx_wal_mgr_append(mgr, 10ULL, VX_WAL_OP_PUT_ROW, (const uint8_t *)msg, 2u) == VX_OK);
    assert(vx_wal_mgr_rotate_for_checkpoint(mgr, 10ULL) == VX_OK);
    assert(vx_wal_mgr_append(mgr, 11ULL, VX_WAL_OP_PUT_ROW, (const uint8_t *)msg, 2u) == VX_OK);
    assert(vx_wal_mgr_close(mgr) == VX_OK);

    /* Drop stale .log.tmp and append torn tail to highest segment wal_000002.log */
    char tmp_wal[256], wal2[256];
    snprintf(tmp_wal, sizeof(tmp_wal), "%s/wal_000003.log.tmp", dir);
    int tfd = open(tmp_wal, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(tfd >= 0);
    assert(write(tfd, "halfhdr", 7) == 7);
    close(tfd);

    snprintf(wal2, sizeof(wal2), "%s/wal_000002.log", dir);
    struct stat sb_before;
    assert(stat(wal2, &sb_before) == 0);
    int wfd = open(wal2, O_WRONLY | O_APPEND);
    assert(wfd >= 0);
    assert(write(wfd, "VXW2_torn", 9) == 9);
    close(wfd);

    replay_log_t rl = { 0 };
    vx_wal_recover_stats_t stats;
    assert(vx_wal_mgr_open_and_recover(dir, 10ULL, 0ULL, false, record_apply_cb, &rl, &mgr, &stats) == VX_OK);
    assert(!file_exists(tmp_wal));
    assert(stats.healed_tail == true);
    assert(stats.frames_skipped == 1ULL);
    assert(stats.frames_replayed == 1ULL);
    assert(stats.segments_pruned == 1u); /* wal_000001.log has max_lsn=10 <= checkpoint_lsn=10 */
    assert(rl.count == 1u && rl.lsns[0] == 11ULL);

    struct stat sb_after;
    assert(stat(wal2, &sb_after) == 0);
    assert(sb_after.st_size == sb_before.st_size);
    assert(vx_wal_mgr_close(mgr) == VX_OK);
}

/* 5. Older sealed WAL corruption MUST return VX_ERR_CORRUPT (never auto-healed) */
static void test_sealed_corruption_rejected(void) {
    printf("[5/6] Testing sealed older WAL corruption & header CRC32 rejection...\n");
    const char *dir = "/tmp/vex_test_wal_5";
    reset_dir(dir);

    vx_wal_mgr_t *mgr = NULL;
    assert(vx_wal_mgr_open_and_recover(dir, 0ULL, 0ULL, false, NULL, NULL, &mgr, NULL) == VX_OK);
    const char *msg = "data";
    assert(vx_wal_mgr_append(mgr, 1ULL, VX_WAL_OP_PUT_ROW, (const uint8_t *)msg, 4u) == VX_OK);
    assert(vx_wal_mgr_rotate_for_checkpoint(mgr, 1ULL) == VX_OK);
    assert(vx_wal_mgr_append(mgr, 2ULL, VX_WAL_OP_PUT_ROW, (const uint8_t *)msg, 4u) == VX_OK);
    assert(vx_wal_mgr_close(mgr) == VX_OK);

    /* Corrupt trailing bytes of sealed wal_000001.log (NOT the last segment) */
    char wal1[256];
    snprintf(wal1, sizeof(wal1), "%s/wal_000001.log", dir);
    int fd = open(wal1, O_WRONLY | O_APPEND);
    assert(fd >= 0);
    assert(write(fd, "corrupt", 7) == 7);
    close(fd);

    vx_wal_mgr_t *bad_mgr = NULL;
    assert(vx_wal_mgr_open_and_recover(dir, 0ULL, 0ULL, false, NULL, NULL, &bad_mgr, NULL) == VX_ERR_CORRUPT);
    assert(bad_mgr == NULL);

    /* Test header corruption rejection on single segment */
    const char *dir2 = "/tmp/vex_test_wal_5b";
    reset_dir(dir2);
    assert(vx_wal_mgr_open_and_recover(dir2, 0ULL, 0ULL, false, NULL, NULL, &mgr, NULL) == VX_OK);
    assert(vx_wal_mgr_close(mgr) == VX_OK);

    char wal_hdr[256];
    snprintf(wal_hdr, sizeof(wal_hdr), "%s/wal_000001.log", dir2);
    fd = open(wal_hdr, O_RDWR);
    assert(fd >= 0);
    assert(pwrite(fd, "BAD", 3, 0) == 3);
    close(fd);
    assert(vx_wal_mgr_open_and_recover(dir2, 0ULL, 0ULL, false, NULL, NULL, &bad_mgr, NULL) == VX_ERR_CORRUPT);
}

/* 6. Open TX spanning checkpoint WAL rotation commits to new wal_{seq+1}.log */
typedef struct mock_cat {
    vx_owner_t hdr;
    int64_t    val;
} mock_cat_t;

static void mock_cat_free(vx_owner_t *o) { free(o); }

typedef struct mock_tx_db {
    pthread_mutex_t write_mu;
    vx_owner_t     *pub;
    uint64_t        seq;
    uint64_t        lsn;
} mock_tx_db_t;

static vx_owner_t *tx_acq(void *c, uint64_t *s) {
    mock_tx_db_t *d = (mock_tx_db_t *)c;
    if (s) *s = d->seq;
    return vx_owner_retain(d->pub);
}
static vx_owner_t *tx_pub(void *c, uint64_t *s) {
    mock_tx_db_t *d = (mock_tx_db_t *)c;
    if (s) *s = d->seq;
    return d->pub;
}
static vx_status_t tx_apply(void *c, vx_owner_t *in, uint32_t op, const uint8_t *p, uint32_t l,
                            vx_owner_t **out, uint64_t *bit, size_t *hb) {
    (void)c; (void)op;
    if (l != sizeof(int64_t)) return VX_ERR_INVALID;
    int64_t delta = 0;
    memcpy(&delta, p, sizeof(delta));
    mock_cat_t *nc = (mock_cat_t *)calloc(1, sizeof(*nc));
    vx_owner_init(&nc->hdr, VX_OWN_CATALOG, mock_cat_free);
    nc->val = ((mock_cat_t *)in)->val + delta;
    *out = &nc->hdr;
    if (bit) *bit = 1ULL;
    if (hb)  *hb  = 64u;
    return VX_OK;
}
static bool tx_conflict(void *c, uint64_t b, uint64_t r, uint64_t w) {
    (void)c; (void)b; (void)r; (void)w; return false;
}
static uint64_t tx_next_lsn(void *c) {
    return ++((mock_tx_db_t *)c)->lsn;
}
static void tx_publish(void *c, vx_owner_t *nc, uint64_t lsn, uint64_t w) {
    (void)lsn; (void)w;
    mock_tx_db_t *d = (mock_tx_db_t *)c;
    vx_owner_t *old = d->pub;
    d->pub = nc;
    d->seq++;
    vx_owner_release(old);
}

static const vx_tx_db_ops_t g_tx_ops = {
    .acquire_snapshot   = tx_acq,
    .current_published  = tx_pub,
    .apply_cow_op       = tx_apply,
    .has_write_conflict = tx_conflict,
    .next_lsn           = tx_next_lsn,
    .publish_ebr        = tx_publish
};

static vx_status_t replay_tx_cb(void *ctx, const vx_wal_frame_t *frame) {
    if (frame->op_type == VX_WAL_OP_TX_BATCH) {
        return vx_tx_replay_batch(ctx, &g_tx_ops, frame);
    }
    return VX_OK;
}

static void test_tx_across_rotation(void) {
    printf("[6/6] Testing open TX surviving checkpoint WAL rotation...\n");
    const char *dir = "/tmp/vex_test_wal_6";
    reset_dir(dir);

    vx_wal_mgr_t *mgr = NULL;
    assert(vx_wal_mgr_open_and_recover(dir, 0ULL, 0ULL, true, NULL, NULL, &mgr, NULL) == VX_OK);

    mock_tx_db_t db = { 0 };
    pthread_mutex_init(&db.write_mu, NULL);
    mock_cat_t *c0 = (mock_cat_t *)calloc(1, sizeof(*c0));
    vx_owner_init(&c0->hdr, VX_OWN_CATALOG, mock_cat_free);
    db.pub = &c0->hdr;
    db.seq = 1;
    db.lsn = 0;

    /* Begin TX while wal_000001.log is active */
    vx_tx_t *tx = NULL;
    assert(vx_tx_begin(&db, &g_tx_ops, &db.write_mu, mgr, 1ULL, &tx) == VX_OK);
    int64_t delta = 42;
    assert(vx_tx_stage_op(tx, VX_WAL_OP_PUT_ROW, (const uint8_t *)&delta, sizeof(delta)) == VX_OK);

    /* Write earlier LSN + force checkpoint rotation BEFORE TX commits */
    pthread_mutex_lock(&db.write_mu);
    const char *pre = "pre_flush";
    assert(vx_wal_mgr_append(mgr, 1ULL, VX_WAL_OP_PUT_ROW, (const uint8_t *)pre, 9u) == VX_OK);
    db.lsn = 1;
    assert(vx_wal_mgr_rotate_for_checkpoint(mgr, 1ULL) == VX_OK);
    assert(mgr->active_seq == 2ULL);
    pthread_mutex_unlock(&db.write_mu);

    /* TX commits cleanly into wal_000002.log (lsn = 2) and prunes wal_000001.log */
    uint64_t clsn = 0;
    assert(vx_tx_commit(tx, &clsn) == VX_OK);
    assert(clsn == 2ULL);
    vx_tx_destroy(tx);

    uint32_t pruned = 0;
    assert(vx_wal_mgr_prune(mgr, 1ULL, &pruned) == VX_OK);
    assert(pruned == 1u);
    assert(vx_wal_mgr_close(mgr) == VX_OK);
    vx_owner_release(db.pub);

    /* Reopen with checkpoint_lsn = 1 and replay wal_000002.log */
    mock_cat_t *c1 = (mock_cat_t *)calloc(1, sizeof(*c1));
    vx_owner_init(&c1->hdr, VX_OWN_CATALOG, mock_cat_free);
    db.pub = &c1->hdr;
    db.seq = 1;
    db.lsn = 1;

    vx_wal_recover_stats_t rstats;
    assert(vx_wal_mgr_open_and_recover(dir, 1ULL, 0ULL, true, replay_tx_cb, &db, &mgr, &rstats) == VX_OK);
    assert(rstats.frames_replayed == 1ULL);
    assert(((mock_cat_t *)db.pub)->val == 42);

    assert(vx_wal_mgr_close(mgr) == VX_OK);
    vx_owner_release(db.pub);
    pthread_mutex_destroy(&db.write_mu);
}

int main(void) {
    printf("=== V2 Numbered WAL Segment Rotation & Recovery Verification ===\n");
    test_lock_and_init();
    test_size_auto_rotation();
    test_checkpoint_rotate_and_prune();
    test_orphan_tmp_and_tail_heal();
    test_sealed_corruption_rejected();
    test_tx_across_rotation();
    printf("All 6 Numbered WAL tests passed successfully!\n");
    return 0;
}

