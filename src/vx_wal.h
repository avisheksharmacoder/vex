#pragma once
#include "vx_platform_win32.h"
#if !defined(_WIN32)
#include <pthread.h>
#endif
#include <stdbool.h>
#include <stdint.h>
#include "vx_manifest.h"
#include "vx_tx.h"

#define VX_WAL_FILE_MAGIC        "VXWL02\0\0"
#define VX_WAL_FILE_VERSION      2u
#define VX_WAL_DEFAULT_MAX_BYTES (64ULL * 1024ULL * 1024ULL) /* 64 MiB auto-rotate */

/* 32-byte header at offset 0 of every wal_NNNNNN.log file.
 * Followed immediately by M17 vx_wal_rec_hdr_t ("VXW2") frames at offset 32. */
typedef struct vx_wal_file_hdr {
    uint8_t  magic[8];    /* "VXWL02\0\0" */
    uint32_t version;     /* VX_WAL_FILE_VERSION (2) */
    uint32_t flags;
    uint64_t wal_seq;     /* strictly monotonic segment number (1, 2, 3, ...) */
    uint32_t hdr_crc32;   /* IEEE 802.3 CRC32 over bytes [0..24) */
    uint32_t _pad;
} vx_wal_file_hdr_t;
_Static_assert(sizeof(vx_wal_file_hdr_t) == 32, "vx_wal_file_hdr_t must be 32 bytes");
_Static_assert(offsetof(vx_wal_file_hdr_t, hdr_crc32) == 24, "hdr_crc32 offset mismatch");

/* Metadata for each older sealed WAL segment awaiting checkpoint pruning */
typedef struct vx_wal_sealed {
    uint64_t wal_seq;
    uint64_t max_lsn;     /* highest LSN written in this file (0 if empty) */
} vx_wal_sealed_t;

typedef struct vx_wal_mgr {
    char            *dir_path;
    int              lock_fd;        /* permanent exclusive flock on <dir>/LOCK */
    int              active_fd;      /* O_RDWR fd for wal_<active_seq>.log */
    uint64_t         active_seq;
    uint64_t         active_size;    /* current byte length of active WAL */
    uint64_t         active_max_lsn; /* highest LSN appended to active WAL (0 if empty) */
    uint64_t         max_seg_bytes;  /* size-based rotation ceiling */
    bool             sync_on_write;

    pthread_mutex_t  sealed_mu;      /* guards sealed[] between write_mu & background pruner */
    vx_wal_sealed_t *sealed;
    uint32_t         n_sealed;
    uint32_t         cap_sealed;
} vx_wal_mgr_t;

typedef struct vx_wal_recover_stats {
    uint64_t max_lsn;
    uint64_t frames_skipped;
    uint64_t frames_replayed;
    uint32_t segments_scanned;
    uint32_t segments_pruned;
    bool     healed_tail;
} vx_wal_recover_stats_t;

/* Acquires/releases permanent exclusive non-blocking flock on <dir_path>/LOCK. */
vx_status_t vx_wal_mgr_acquire_lock(const char *dir_path, int *out_lock_fd);
void        vx_wal_mgr_release_lock(int lock_fd);

/* Acquires <dir>/LOCK (or consumes prelocked_fd >= 0 on VX_OK; caller keeps ownership
 * of prelocked_fd on failure), sweeps wal_*.log.tmp, replays all wal_*.log files in
 * ascending wal_seq order for frames with lsn > checkpoint_lsn, prunes obsolete older
 * segments, and opens the active WAL ready for appends. */
vx_status_t vx_wal_mgr_open_and_recover_locked(const char *dir_path, int prelocked_fd,
                                               uint64_t checkpoint_lsn,
                                               uint64_t max_seg_bytes, bool sync_on_write,
                                               vx_wal_apply_fn wal_apply, void *apply_ctx,
                                               vx_wal_mgr_t **out_mgr,
                                               vx_wal_recover_stats_t *out_stats);

vx_status_t vx_wal_mgr_open_and_recover(const char *dir_path, uint64_t checkpoint_lsn,
                                        uint64_t max_seg_bytes, bool sync_on_write,
                                        vx_wal_apply_fn wal_apply, void *apply_ctx,
                                        vx_wal_mgr_t **out_mgr,
                                        vx_wal_recover_stats_t *out_stats);

/* Appends one framed VXW2 record (QUERY / PUT_ROW / QUERY_PARAMS / TX_BATCH).
 * Caller MUST hold db->write_mu. Auto-rotates when active_size >= max_seg_bytes. */
vx_status_t vx_wal_mgr_append(vx_wal_mgr_t *mgr, uint64_t lsn, uint32_t op_type,
                              const uint8_t *payload, uint32_t payload_len);

/* Called under db->write_mu inside M14 snapshot_flush() at `flush_lsn`:
 * seals active WAL (if non-empty) and rotates to wal_{seq+1}.log so concurrent
 * post-flush writes never mix into the WAL segment being checkpointed. */
vx_status_t vx_wal_mgr_rotate_for_checkpoint(vx_wal_mgr_t *mgr, uint64_t flush_lsn);

/* Called OUTSIDE write_mu by M14 flusher AFTER MANIFEST commits `checkpoint_lsn`:
 * unlinks every sealed WAL segment with max_lsn <= checkpoint_lsn and fsyncs dir. */
vx_status_t vx_wal_mgr_prune(vx_wal_mgr_t *mgr, uint64_t checkpoint_lsn,
                             uint32_t *out_unlinked);

/* Flushes active WAL, releases <dir>/LOCK, and frees manager. */
vx_status_t vx_wal_mgr_close(vx_wal_mgr_t *mgr);

