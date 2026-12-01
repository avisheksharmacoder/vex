#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "vx_platform_win32.h"
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif
#include "vx_failpoint.h"
#include "vx_alloc.h"
#include "vx_crc32.h"
#include "vx_wal.h"

/* ============================================================================
 * 1. Path Formatting, Parsing & Low-Level Helpers
 * ============================================================================ */
static int vx_wal_fdatasync(int fd) {
#if defined(__linux__)
    return fdatasync(fd);
#else
    return fsync(fd);
#endif
}

static vx_status_t vx_wal_format_path(const char *dir, uint64_t seq,
                                      char *out, size_t cap) {
    int n = snprintf(out, cap, "%s/wal_%06" PRIu64 ".log", dir, seq);
    return (n > 0 && (size_t)n < cap) ? VX_OK : VX_ERR_INVALID;
}

static vx_status_t vx_wal_join_name(const char *dir, const char *name,
                                    char *out, size_t cap) {
    size_t dl = strlen(dir);
    size_t nl = strlen(name);
    if (dl + 1u + nl + 1u > cap) return VX_ERR_INVALID;
    memcpy(out, dir, dl);
    out[dl] = '/';
    memcpy(out + dl + 1u, name, nl + 1u);
    return VX_OK;
}

static vx_status_t vx_wal_write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p   = (const uint8_t *)buf;
    size_t         off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return VX_ERR_IO;
        }
        off += (size_t)n;
    }
    return VX_OK;
}

static vx_status_t vx_wal_read_hdr(int fd, vx_wal_file_hdr_t *out_hdr, uint64_t *out_fsize) {
    vx_stat_t sb;
    if (vx_fstat64(fd, &sb) != 0 || sb.st_size < (int64_t)sizeof(*out_hdr)) {
        return VX_ERR_CORRUPT;
    }
    size_t   got = 0;
    uint8_t *p   = (uint8_t *)out_hdr;
    while (got < sizeof(*out_hdr)) {
        ssize_t n = pread(fd, p + got, sizeof(*out_hdr) - got, (int64_t)got);
        if (n < 0) {
            if (errno == EINTR) continue;
            return VX_ERR_IO;
        }
        if (n == 0) return VX_ERR_CORRUPT;
        got += (size_t)n;
    }
    if (memcmp(out_hdr->magic, VX_WAL_FILE_MAGIC, 8u) != 0 ||
        out_hdr->version != VX_WAL_FILE_VERSION ||
        out_hdr->wal_seq == 0ULL) {
        return VX_ERR_CORRUPT;
    }
    uint32_t calc = vx_crc32_update(0u, out_hdr, 24u);
    if (calc != out_hdr->hdr_crc32) return VX_ERR_CORRUPT;

    if (out_fsize) *out_fsize = (uint64_t)sb.st_size;
    return VX_OK;
}

static bool vx_wal_parse_u64(const char *s, uint64_t *out, const char **end_out) {
    if (*s < '0' || *s > '9') return false;
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9') {
        uint64_t d = (uint64_t)(*s - '0');
        if (v > (UINT64_MAX - d) / 10ULL) return false;
        v = v * 10ULL + d;
        ++s;
    }
    *out     = v;
    *end_out = s;
    return true;
}

typedef enum vx_wal_name_kind {
    VX_WN_OTHER = 0,
    VX_WN_TMP,
    VX_WN_LOG
} vx_wal_name_kind_t;

static vx_wal_name_kind_t vx_wal_classify_name(const char *name, uint64_t *out_seq) {
    if (strncmp(name, "wal_", 4u) != 0) return VX_WN_OTHER;
    const char *p   = name + 4u;
    uint64_t    seq = 0;
    if (!vx_wal_parse_u64(p, &seq, &p) || seq == 0ULL) return VX_WN_OTHER;
    if (strcmp(p, ".log") == 0) {
        *out_seq = seq;
        return VX_WN_LOG;
    }
    if (strcmp(p, ".log.tmp") == 0) {
        return VX_WN_TMP;
    }
    return VX_WN_OTHER;
}

static int vx_cmp_u64_asc(const void *a, const void *b) {
    uint64_t va = *(const uint64_t *)a;
    uint64_t vb = *(const uint64_t *)b;
    return (va < vb) ? -1 : (va > vb ? 1 : 0);
}

/* ============================================================================
 * 2. Atomic New Segment Creation & Rotation Primitive
 * ============================================================================ */
static vx_status_t vx_wal_create_segment(const char *dir_path, uint64_t seq, int *out_fd) {
    char final_path[PATH_MAX], tmp_path[PATH_MAX];
    vx_status_t st = vx_wal_format_path(dir_path, seq, final_path, sizeof(final_path));
    if (st != VX_OK) return st;

    size_t flen = strlen(final_path);
    if (flen + 5u > sizeof(tmp_path)) return VX_ERR_INVALID;
    memcpy(tmp_path, final_path, flen);
    memcpy(tmp_path + flen, ".tmp", 5u);

    int fd = vx_open_bin(tmp_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return VX_ERR_IO;

    vx_wal_file_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, VX_WAL_FILE_MAGIC, 8u);
    hdr.version   = VX_WAL_FILE_VERSION;
    hdr.wal_seq   = seq;
    hdr.hdr_crc32 = vx_crc32_update(0u, &hdr, 24u);

    st = vx_wal_write_all(fd, &hdr, sizeof(hdr));
    if (st == VX_OK && vx_wal_fdatasync(fd) != 0) st = VX_ERR_IO;

    VX_FAILPOINT("wal_rotate_pre_rename");

#if defined(_WIN32)
    /* Windows requires closing the tmp handle before MoveFileExW */
    if (close(fd) != 0 && st == VX_OK) st = VX_ERR_IO;
    fd = -1;
    if (st == VX_OK && vx_rename_atomic(tmp_path, final_path) != 0) st = VX_ERR_IO;
    if (st == VX_OK) {
        fd = vx_win32_open(final_path, O_RDWR, 0644);
        if (fd < 0 || vx_lseek64(fd, (int64_t)sizeof(hdr), SEEK_SET) < 0) st = VX_ERR_IO;
    }
#else
    if (st == VX_OK && vx_rename_atomic(tmp_path, final_path) != 0) st = VX_ERR_IO;
    if (st == VX_OK) st = vx_fsync_dir(dir_path);
#endif

    if (st != VX_OK) {
        if (fd >= 0) close(fd);
        (void)vx_unlink(tmp_path);
        return st;
    }

    *out_fd = fd;
    return VX_OK;
}

static vx_status_t vx_wal_record_sealed(vx_wal_mgr_t *mgr, uint64_t seq, uint64_t max_lsn) {
    pthread_mutex_lock(&mgr->sealed_mu);
    if (mgr->n_sealed == mgr->cap_sealed) {
        uint32_t         ncap = mgr->cap_sealed ? mgr->cap_sealed * 2u : 16u;
        vx_wal_sealed_t *ns   = (vx_wal_sealed_t *)realloc(mgr->sealed, (size_t)ncap * sizeof(*ns));
        if (!ns) {
            pthread_mutex_unlock(&mgr->sealed_mu);
            return VX_ERR_OOM;
        }
        mgr->sealed     = ns;
        mgr->cap_sealed = ncap;
    }
    mgr->sealed[mgr->n_sealed++] = (vx_wal_sealed_t){ .wal_seq = seq, .max_lsn = max_lsn };
    pthread_mutex_unlock(&mgr->sealed_mu);
    return VX_OK;
}

/* Syncs active WAL, creates wal_{active_seq+1}.log, records old segment in sealed[].
 * Caller MUST hold db->write_mu. */
static vx_status_t vx_wal_rotate_locked(vx_wal_mgr_t *mgr, uint64_t sealed_max_lsn) {
    /* Sync current active WAL first so sealed segments are NEVER torn on recovery */
    if (mgr->active_fd >= 0 && vx_wal_fdatasync(mgr->active_fd) != 0) {
        return VX_ERR_IO;
    }

    const uint64_t next_seq = mgr->active_seq + 1ULL;
    int            next_fd  = -1;
    vx_status_t    st       = vx_wal_create_segment(mgr->dir_path, next_seq, &next_fd);
    if (st != VX_OK) return st;

    const uint64_t old_seq = mgr->active_seq;
    const int      old_fd  = mgr->active_fd;

    st = vx_wal_record_sealed(mgr, old_seq, sealed_max_lsn);
    if (st != VX_OK) {
        close(next_fd);
        char p[PATH_MAX];
        if (vx_wal_format_path(mgr->dir_path, next_seq, p, sizeof(p)) == VX_OK) (void)vx_unlink(p);
        return st;
    }

    mgr->active_fd      = next_fd;
    mgr->active_seq     = next_seq;
    mgr->active_size    = sizeof(vx_wal_file_hdr_t);
    mgr->active_max_lsn = 0ULL;

    if (old_fd >= 0) close(old_fd);
    return VX_OK;
}

/* ============================================================================
 * 3. Runtime Append, Checkpoint Rotation & Background Prune
 * ============================================================================ */
vx_status_t vx_wal_mgr_append(vx_wal_mgr_t *mgr, uint64_t lsn, uint32_t op_type,
                              const uint8_t *payload, uint32_t payload_len) {
    if (!mgr || mgr->active_fd < 0 || lsn == 0ULL) return VX_ERR_INVALID;

    /* Auto-rotate before appending if active WAL hit max_seg_bytes (and already has >= 1 record) */
    if (mgr->active_size >= mgr->max_seg_bytes &&
        mgr->active_size > sizeof(vx_wal_file_hdr_t)) {
        vx_status_t rst = vx_wal_rotate_locked(mgr, mgr->active_max_lsn);
        if (rst != VX_OK) return rst;
    }

    vx_status_t st = vx_wal_append_frame(mgr->active_fd, lsn, op_type,
                                         payload, payload_len, mgr->sync_on_write);
    if (st != VX_OK) return st;

    mgr->active_size += sizeof(vx_wal_rec_hdr_t) + (uint64_t)payload_len;
    if (lsn > mgr->active_max_lsn) mgr->active_max_lsn = lsn;
    return VX_OK;
}

vx_status_t vx_wal_mgr_rotate_for_checkpoint(vx_wal_mgr_t *mgr, uint64_t flush_lsn) {
    if (!mgr || mgr->active_fd < 0) return VX_ERR_INVALID;

    /* No-op if active WAL has zero frames since last rotation */
    if (mgr->active_size <= sizeof(vx_wal_file_hdr_t)) return VX_OK;

    uint64_t sealed_max = (mgr->active_max_lsn > flush_lsn) ? mgr->active_max_lsn : flush_lsn;
    return vx_wal_rotate_locked(mgr, sealed_max);
}

vx_status_t vx_wal_mgr_prune(vx_wal_mgr_t *mgr, uint64_t checkpoint_lsn,
                             uint32_t *out_unlinked) {
    if (!mgr) return VX_ERR_INVALID;
    if (out_unlinked) *out_unlinked = 0;

    uint64_t  stack_del[64];
    uint64_t *to_delete = NULL;
    bool      heap_del  = false;
    uint32_t  n_del     = 0;

    /* Detach obsolete sealed entries under sealed_mu; perform disk unlinks lock-free */
    pthread_mutex_lock(&mgr->sealed_mu);
    if (mgr->n_sealed > 0) {
        if (mgr->n_sealed <= 64u) {
            to_delete = stack_del;
        } else {
            to_delete = (uint64_t *)malloc((size_t)mgr->n_sealed * sizeof(*to_delete));
            if (!to_delete) {
                pthread_mutex_unlock(&mgr->sealed_mu);
                return VX_ERR_OOM;
            }
            heap_del = true;
        }
        uint32_t keep = 0;
        for (uint32_t i = 0; i < mgr->n_sealed; ++i) {
            if (mgr->sealed[i].max_lsn <= checkpoint_lsn) {
                to_delete[n_del++] = mgr->sealed[i].wal_seq;
            } else {
                mgr->sealed[keep++] = mgr->sealed[i];
            }
        }
        mgr->n_sealed = keep;
    }
    pthread_mutex_unlock(&mgr->sealed_mu);

    uint32_t unlinked = 0;
    for (uint32_t i = 0; i < n_del; ++i) {
        char path[PATH_MAX];
        if (vx_wal_format_path(mgr->dir_path, to_delete[i], path, sizeof(path)) == VX_OK) {
            if (vx_unlink(path) == 0) unlinked++;
        }
    }
    if (heap_del) free(to_delete);

    if (out_unlinked) *out_unlinked = unlinked;
    return (unlinked > 0) ? vx_fsync_dir(mgr->dir_path) : VX_OK;
}

/* ============================================================================
 * 4. Cold-Start Open, Exclusive <dir>/LOCK & Multi-Segment Replay
 * ============================================================================ */
vx_status_t vx_wal_mgr_acquire_lock(const char *dir_path, int *out_lock_fd) {
    if (!dir_path || !out_lock_fd) return VX_ERR_INVALID;
    *out_lock_fd = -1;

    char lock_path[PATH_MAX];
    if (vx_wal_join_name(dir_path, "LOCK", lock_path, sizeof(lock_path)) != VX_OK) {
        return VX_ERR_INVALID;
    }

    int fd = vx_open_bin(lock_path, O_RDWR | O_CREAT, 0644);
    if (fd < 0) return VX_ERR_IO;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        close(fd);
        return VX_ERR_IO;
    }
    *out_lock_fd = fd;
    return VX_OK;
}

void vx_wal_mgr_release_lock(int lock_fd) {
    if (lock_fd >= 0) {
        (void)flock(lock_fd, LOCK_UN);
        close(lock_fd);
    }
}

vx_status_t vx_wal_mgr_open_and_recover_locked(const char *dir_path, int prelocked_fd,
                                               uint64_t checkpoint_lsn,
                                               uint64_t max_seg_bytes, bool sync_on_write,
                                               vx_wal_apply_fn wal_apply, void *apply_ctx,
                                               vx_wal_mgr_t **out_mgr,
                                               vx_wal_recover_stats_t *out_stats) {
    if (!dir_path || !out_mgr) return VX_ERR_INVALID;
    *out_mgr = NULL;

    vx_wal_recover_stats_t stats;
    memset(&stats, 0, sizeof(stats));
    stats.max_lsn = checkpoint_lsn;

    vx_wal_mgr_t *mgr = (vx_wal_mgr_t *)calloc(1u, sizeof(*mgr));
    if (!mgr) return VX_ERR_OOM;

    mgr->lock_fd       = -1;
    mgr->active_fd     = -1;
    mgr->max_seg_bytes = max_seg_bytes ? max_seg_bytes : VX_WAL_DEFAULT_MAX_BYTES;
    mgr->sync_on_write = sync_on_write;

    if (pthread_mutex_init(&mgr->sealed_mu, NULL) != 0) {
        free(mgr);
        return VX_ERR_OOM;
    }
    size_t dlen   = strlen(dir_path);
    mgr->dir_path = (char *)malloc(dlen + 1u);
    if (!mgr->dir_path) {
        pthread_mutex_destroy(&mgr->sealed_mu);
        free(mgr);
        return VX_ERR_OOM;
    }
    memcpy(mgr->dir_path, dir_path, dlen + 1u);

    vx_status_t     st            = VX_OK;
    uint64_t       *seqs          = NULL;
    uint32_t        n_seqs        = 0;
    uint32_t        cap_seqs      = 0;
    bool            swept_tmp     = false;
    const bool      acquired_here = (prelocked_fd < 0);
    vx_wal_reader_t reader;
    memset(&reader, 0, sizeof(reader));

    /* Step 1: Acquire permanent exclusive OS flock on <dir>/LOCK (unless pre-held) */
    if (acquired_here) {
        st = vx_wal_mgr_acquire_lock(dir_path, &mgr->lock_fd);
        if (st != VX_OK) goto fail;
    } else {
        mgr->lock_fd = prelocked_fd;
    }

    /* Step 2: Discover all wal_NNNNNN.log files and sweep half-created wal_*.log.tmp */
    DIR *dp = opendir(dir_path);
    if (!dp) { st = VX_ERR_IO; goto fail; }

    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        uint64_t           seq  = 0;
        vx_wal_name_kind_t kind = vx_wal_classify_name(ent->d_name, &seq);
        if (kind == VX_WN_TMP) {
            char full[PATH_MAX];
            if (vx_wal_join_name(dir_path, ent->d_name, full, sizeof(full)) == VX_OK) {
                if (vx_unlink(full) == 0) swept_tmp = true;
            }
        } else if (kind == VX_WN_LOG) {
            if (n_seqs == cap_seqs) {
                uint32_t  ncap = cap_seqs ? cap_seqs * 2u : 16u;
                uint64_t *ns   = (uint64_t *)realloc(seqs, (size_t)ncap * sizeof(*ns));
                if (!ns) { closedir(dp); st = VX_ERR_OOM; goto fail; }
                seqs     = ns;
                cap_seqs = ncap;
            }
            seqs[n_seqs++] = seq;
        }
    }
    closedir(dp);
    if (swept_tmp) (void)vx_fsync_dir(dir_path);

    /* Fresh DB: initialize wal_000001.log */
    if (n_seqs == 0) {
        st = vx_wal_create_segment(dir_path, 1ULL, &mgr->active_fd);
        if (st != VX_OK) goto fail;
        mgr->active_seq     = 1ULL;
        mgr->active_size    = sizeof(vx_wal_file_hdr_t);
        mgr->active_max_lsn = 0ULL;
        free(seqs);
        if (out_stats) *out_stats = stats;
        *out_mgr = mgr;
        return VX_OK;
    }

    qsort(seqs, n_seqs, sizeof(*seqs), vx_cmp_u64_asc);

    /* Step 3: Replay segments in ascending wal_seq order */
    for (uint32_t i = 0; i < n_seqs; ++i) {
        const uint64_t seq     = seqs[i];
        const bool     is_last = (i + 1u == n_seqs);

        char path[PATH_MAX];
        st = vx_wal_format_path(dir_path, seq, path, sizeof(path));
        if (st != VX_OK) goto fail;

        int fd = vx_open_bin(path, O_RDWR, 0644);
        if (fd < 0) { st = VX_ERR_IO; goto fail; }

        vx_wal_file_hdr_t fhdr;
        uint64_t          fsize = 0;
        st = vx_wal_read_hdr(fd, &fhdr, &fsize);
        if (st != VX_OK || fhdr.wal_seq != seq) {
            close(fd);
            st = VX_ERR_CORRUPT;
            goto fail;
        }

        uint64_t off         = sizeof(vx_wal_file_hdr_t);
        uint64_t seg_max_lsn = 0ULL;
        stats.segments_scanned++;

        for (;;) {
            vx_wal_frame_t frame;
            memset(&frame, 0, sizeof(frame));
            uint64_t frame_start = off;
            bool     eof         = false;

            vx_status_t wr = vx_wal_read_next_frame(&reader, fd, &off, &frame, &eof);
            if (wr == VX_ERR_CORRUPT) {
                if (!is_last) {
                    /* Sealed older WAL cannot be torn (fdatasync'd before rotate) */
                    close(fd);
                    st = VX_ERR_CORRUPT;
                    goto fail;
                }
                if (vx_ftruncate64(fd, (int64_t)frame_start) != 0 || vx_wal_fdatasync(fd) != 0) {
                    close(fd);
                    st = VX_ERR_IO;
                    goto fail;
                }
                off               = frame_start;
                stats.healed_tail = true;
                break;
            }
            if (wr != VX_OK) { close(fd); st = wr; goto fail; }
            if (eof) break;

            if (frame.lsn > seg_max_lsn) seg_max_lsn = frame.lsn;

            if (frame.lsn <= checkpoint_lsn) {
                stats.frames_skipped++;
                continue;
            }
            if (wal_apply) {
                st = wal_apply(apply_ctx, &frame);
                if (st != VX_OK) { close(fd); goto fail; }
            }
            stats.frames_replayed++;
            if (frame.lsn > stats.max_lsn) stats.max_lsn = frame.lsn;
        }

        if (is_last) {
            if (vx_lseek64(fd, (int64_t)off, SEEK_SET) < 0) {
                close(fd);
                st = VX_ERR_IO;
                goto fail;
            }
            mgr->active_fd      = fd;
            mgr->active_seq     = seq;
            mgr->active_size    = off;
            mgr->active_max_lsn = seg_max_lsn;
        } else {
            close(fd);
            st = vx_wal_record_sealed(mgr, seq, seg_max_lsn);
            if (st != VX_OK) goto fail;
        }
    }

    vx_wal_reader_destroy(&reader);
    free(seqs);

    /* Step 4: Immediately prune older sealed WAL segments <= checkpoint_lsn */
    st = vx_wal_mgr_prune(mgr, checkpoint_lsn, &stats.segments_pruned);
    if (st != VX_OK) goto fail;

    if (out_stats) *out_stats = stats;
    *out_mgr = mgr;
    return VX_OK;

fail:
    vx_wal_reader_destroy(&reader);
    free(seqs);
    if (!acquired_here) mgr->lock_fd = -1;
    (void)vx_wal_mgr_close(mgr);
    return st;
}

vx_status_t vx_wal_mgr_open_and_recover(const char *dir_path, uint64_t checkpoint_lsn,
                                        uint64_t max_seg_bytes, bool sync_on_write,
                                        vx_wal_apply_fn wal_apply, void *apply_ctx,
                                        vx_wal_mgr_t **out_mgr,
                                        vx_wal_recover_stats_t *out_stats) {
    return vx_wal_mgr_open_and_recover_locked(dir_path, -1, checkpoint_lsn, max_seg_bytes,
                                              sync_on_write, wal_apply, apply_ctx,
                                              out_mgr, out_stats);
}

vx_status_t vx_wal_mgr_close(vx_wal_mgr_t *mgr) {
    if (!mgr) return VX_OK;
    vx_status_t st = VX_OK;

    if (mgr->active_fd >= 0) {
        if (vx_wal_fdatasync(mgr->active_fd) != 0) st = VX_ERR_IO;
        if (close(mgr->active_fd) != 0 && st == VX_OK) st = VX_ERR_IO;
        mgr->active_fd = -1;
    }
    if (mgr->lock_fd >= 0) {
        (void)flock(mgr->lock_fd, LOCK_UN);
        close(mgr->lock_fd);
        mgr->lock_fd = -1;
    }
    free(mgr->sealed);
    free(mgr->dir_path);
    pthread_mutex_destroy(&mgr->sealed_mu);
    free(mgr);
    return st;
}
