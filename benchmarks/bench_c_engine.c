#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "vx_db.h"
#include "vx_exec.h"
#include "vx_owner.h"
#include "vx_result.h"
#include "vx_simd.h"
#include "vx_tx.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static double bench_now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void print_sep(const char *title) {
    printf("\n==============================================================================\n");
    printf(" %s\n", title);
    printf("==============================================================================\n");
}

static void cleanup_dir(const char *dir) {
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    int rc = system(cmd);
    (void)rc;
}

int main(void) {
    char dir_tmpl[] = "/tmp/vex_c_bench_XXXXXX";
    char *db_dir = mkdtemp(dir_tmpl);
    if (!db_dir) {
        fprintf(stderr, "Failed to create temp directory: %s\n", strerror(errno));
        return 1;
    }

    const vx_simd_ops_t *simd = vx_simd_detect();
    printf("\n##############################################################################\n");
    printf("  VEX V2 PURE C11 ENGINE BENCHMARK SUITE (SIMD=%s)\n",
           (simd && simd->isa_name) ? simd->isa_name : "scalar");
    printf("##############################################################################\n");

    vx_db_t *db = NULL;
    if (vx_db_open_ex(db_dir, 0u, 0u, false, &db) != VX_OK || !db) {
        fprintf(stderr, "Failed to open db at %s\n", db_dir);
        cleanup_dir(db_dir);
        return 1;
    }

    char err_buf[256] = { 0 };
    vx_result_t *r = NULL;
    if (vx_db_query(db, NULL,
                    "table telemetry { id: u64 key, age: i64, score: f64, active: bool, symbol: str }",
                    NULL, 0u, false, &r, err_buf, sizeof(err_buf)) != VX_OK) {
        fprintf(stderr, "DDL failed: %s\n", err_buf);
        vx_db_close(db);
        cleanup_dir(db_dir);
        return 1;
    }
    if (r) vx_owner_release(&r->hdr);

    /* Keep within <= 50 MB / 100K rows boundary (docs/testing_policy.md) */
    const uint64_t n_rows = 50000ULL;
    const char *cols[5] = { "id", "age", "score", "active", "symbol" };
    const char *syms[4] = { "AAPL", "MSFT", "GOOG", "AMZN" };

    print_sep("1. C TX BATCH INGESTION THROUGHPUT (50,000 ROWS)");
    double t0 = bench_now_sec();
    vx_tx_t *tx = NULL;
    if (vx_db_tx_begin(db, &tx) != VX_OK || !tx) {
        fprintf(stderr, "Failed to begin tx\n");
        vx_db_close(db);
        cleanup_dir(db_dir);
        return 1;
    }
    for (uint64_t i = 0; i < n_rows; i++) {
        const char *s = syms[i % 4];
        vx_val_t vals[5] = {
            { .type = VX_TYPE_U64,  .is_null = false, .v.u64 = i + 1 },
            { .type = VX_TYPE_I64,  .is_null = false, .v.i64 = (int64_t)(20 + (i % 60)) },
            { .type = VX_TYPE_F64,  .is_null = false, .v.f64 = (double)((i * 3ULL) % 1000ULL) },
            { .type = VX_TYPE_BOOL, .is_null = false, .v.b   = ((i & 1ULL) == 0) },
            { .type = VX_TYPE_STR,  .is_null = false, .v.str = { .ptr = s, .len = (int32_t)strlen(s) } }
        };
        if (vx_db_put_row(db, tx, "telemetry", cols, vals, 5u, false, false,
                          err_buf, sizeof(err_buf)) != VX_OK) {
            fprintf(stderr, "Insert failed: %s\n", err_buf);
            vx_tx_destroy(tx);
            vx_db_close(db);
            cleanup_dir(db_dir);
            return 1;
        }
    }
    uint64_t commit_lsn = 0;
    if (vx_tx_commit(tx, &commit_lsn) != VX_OK) {
        fprintf(stderr, "Commit failed\n");
        vx_tx_destroy(tx);
        vx_db_close(db);
        cleanup_dir(db_dir);
        return 1;
    }
    vx_tx_destroy(tx);
    double dt_ingest = bench_now_sec() - t0;
    double ingest_rate = (double)n_rows / dt_ingest;
    double ingest_mb = ((double)n_rows * 33.0 / (1024.0 * 1024.0)) / dt_ingest;

    printf("  Rows Ingested:        %lu\n", (unsigned long)n_rows);
    printf("  Columns:              5 (id, age, score, active, symbol)\n");
    printf("  Time Taken:           %.4f s\n", dt_ingest);
    printf("  Ingestion Rate:       %.2f M rows/sec (%.0f rows/s)\n", ingest_rate / 1e6, ingest_rate);
    printf("  Effective Bandwidth:  %.2f MB/sec\n", ingest_mb);

    print_sep("2. C OLAP QUERY ENGINE BENCHMARKS (50,000 ROWS)");

    struct {
        const char *label;
        const char *query;
        int iters;
    } benchmarks[] = {
        { "Full Scan & Projection (2 cols)", "telemetry id, score", 30 },
        { "Numeric Filter (score > 500.0)", "telemetry[score > 500.0] id, score", 30 },
        { "Compound Filter (score > 500.0 and age > 40)", "telemetry[score > 500.0 and age > 40] id, score, age", 30 },
        { "Global Aggregations (count, sum, min, max)", "telemetry { n: count(), total: sum(score), lo: min(score), hi: max(score) }", 50 },
        { "Filter + Hash Group-By", "telemetry[score > 250.0] by symbol { n: count(), total_score: sum(score) }", 50 },
        { NULL, NULL, 0 }
    };

    for (int b = 0; benchmarks[b].label != NULL; b++) {
        const char *lbl = benchmarks[b].label;
        const char *q = benchmarks[b].query;
        int iters = benchmarks[b].iters;

        r = NULL;
        if (vx_db_query(db, NULL, q, NULL, 0u, false, &r, err_buf, sizeof(err_buf)) != VX_OK || !r) {
            fprintf(stderr, "Warmup query failed: %s (%s)\n", q, err_buf);
            vx_db_close(db);
            cleanup_dir(db_dir);
            return 1;
        }
        vx_owner_release(&r->hdr);

        t0 = bench_now_sec();
        for (int i = 0; i < iters; i++) {
            r = NULL;
            if (vx_db_query(db, NULL, q, NULL, 0u, false, &r, err_buf, sizeof(err_buf)) != VX_OK || !r) {
                fprintf(stderr, "Query failed: %s (%s)\n", q, err_buf);
                vx_db_close(db);
                cleanup_dir(db_dir);
                return 1;
            }
            vx_owner_release(&r->hdr);
        }
        double dt = bench_now_sec() - t0;
        double total_rows = (double)n_rows * (double)iters;
        double rows_per_sec = total_rows / dt;
        double lat_ms = (dt / (double)iters) * 1000.0;

        printf("  * %s:\n", lbl);
        printf("      Query:        %s\n", q);
        printf("      Latency:      %.3f ms / query\n", lat_ms);
        printf("      Throughput:   %.2f M rows/sec\n", rows_per_sec / 1e6);
        printf("      Rows Scanned: %lu across %d iters\n\n", (unsigned long)total_rows, iters);
    }

    vx_db_close(db);
    cleanup_dir(db_dir);

    printf("##############################################################################\n");
    printf("  C ENGINE BENCHMARK COMPLETE\n");
    printf("##############################################################################\n\n");
    return 0;
}
