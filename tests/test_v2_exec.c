#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <assert.h>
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
#include "vx_db.h"
#include "vx_exec.h"
#include "vx_result.h"
#include "vx_str.h"

#if defined(VEX_ENABLE_OOM_INJECT) && VEX_ENABLE_OOM_INJECT
_Thread_local vx_oom_tls_t g_vx_oom_tls = { 0 };
#endif

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            abort();                                                                        \
        }                                                                                   \
    } while (0)

static void rm_rf_dir(const char *dir) {
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    int rc = system(cmd);
    (void)rc;
}

static void reset_dir(const char *dir) {
    rm_rf_dir(dir);
    CHECK(mkdir(dir, 0755) == 0);
}

static vx_result_t *must_q(vx_db_t *db, vx_tx_t *tx, const char *q,
                           const vx_param_t *params, uint32_t np) {
    char err[256] = { 0 };
    vx_result_t *res = NULL;
    vx_status_t st = vx_db_query(db, tx, q, params, np, true, &res, err, sizeof(err));
    if (st != VX_OK) {
        fprintf(stderr, "Query failed (%d): %s\n  Q: %s\n", (int)st, err, q);
        abort();
    }
    CHECK(res != NULL);
    return res;
}

static void must_exec(vx_db_t *db, vx_tx_t *tx, const char *q,
                      const vx_param_t *params, uint32_t np) {
    vx_result_t *res = must_q(db, tx, q, params, np);
    vx_owner_release(&res->hdr);
}

static void must_fail(vx_db_t *db, vx_tx_t *tx, const char *q, vx_status_t expect_err) {
    char err[256] = { 0 };
    vx_result_t *res = NULL;
    vx_status_t st = vx_db_query(db, tx, q, NULL, 0u, true, &res, err, sizeof(err));
    CHECK(st != VX_OK);
    if (expect_err != VX_OK) CHECK(st == expect_err);
    CHECK(res == NULL);
}

static bool res_is_null(const vx_result_t *r, uint32_t col, uint32_t row) {
    uint64_t acc = 0ULL;
    for (uint32_t b = 0u; b < r->nbatches; ++b) {
        uint32_t bn = r->batches[b].nrows;
        if (row < acc + bn) {
            uint32_t lr = (uint32_t)(row - acc);
            const vx_vec_t *v = &r->batches[b].cols[col];
            return v->has_nulls && v->validity &&
                   ((v->validity[lr >> 6] >> (lr & 63u)) & 1ULL) == 0ULL;
        }
        acc += bn;
    }
    abort();
}

static void res_locate(const vx_result_t *r, uint32_t col, uint32_t row,
                       const vx_vec_t **out_v, uint32_t *out_lr) {
    uint64_t acc = 0ULL;
    for (uint32_t b = 0u; b < r->nbatches; ++b) {
        uint32_t bn = r->batches[b].nrows;
        if (row < acc + bn) {
            *out_v  = &r->batches[b].cols[col];
            *out_lr = (uint32_t)(row - acc);
            return;
        }
        acc += bn;
    }
    abort();
}

static int64_t res_i64(const vx_result_t *r, uint32_t col, uint32_t row) {
    const vx_vec_t *v = NULL; uint32_t lr = 0u;
    res_locate(r, col, row, &v, &lr);
    CHECK(v->type == VX_TYPE_I64);
    return ((const int64_t *)v->data)[lr];
}

static uint64_t res_u64(const vx_result_t *r, uint32_t col, uint32_t row) {
    const vx_vec_t *v = NULL; uint32_t lr = 0u;
    res_locate(r, col, row, &v, &lr);
    CHECK(v->type == VX_TYPE_U64);
    return ((const uint64_t *)v->data)[lr];
}

static double res_f64(const vx_result_t *r, uint32_t col, uint32_t row) {
    const vx_vec_t *v = NULL; uint32_t lr = 0u;
    res_locate(r, col, row, &v, &lr);
    CHECK(v->type == VX_TYPE_F64);
    return ((const double *)v->data)[lr];
}

static bool res_bool(const vx_result_t *r, uint32_t col, uint32_t row) {
    const vx_vec_t *v = NULL; uint32_t lr = 0u;
    res_locate(r, col, row, &v, &lr);
    CHECK(v->type == VX_TYPE_BOOL);
    return ((const uint8_t *)v->data)[lr] != 0u;
}

static bool res_str_eq(const vx_result_t *r, uint32_t col, uint32_t row, const char *s) {
    const vx_vec_t *v = NULL; uint32_t lr = 0u;
    res_locate(r, col, row, &v, &lr);
    CHECK(v->type == VX_TYPE_STR);
    const vx_strview_t *sv = &((const vx_strview_t *)v->data)[lr];
    const uint8_t *p = vx_strview_ptr(sv, v->strpool);
    size_t sl = strlen(s);
    return (size_t)sv->inl.len == sl && (sl == 0u || memcmp(p, s, sl) == 0);
}

static const char *res_str_cstr_temp(const vx_result_t *r, uint32_t col, uint32_t row,
                                     char *buf, size_t bsz) {
    const vx_vec_t *v = NULL; uint32_t lr = 0u;
    res_locate(r, col, row, &v, &lr);
    const vx_strview_t *sv = &((const vx_strview_t *)v->data)[lr];
    const uint8_t *p = vx_strview_ptr(sv, v->strpool);
    size_t n = (size_t)sv->inl.len;
    if (n >= bsz) n = bsz - 1u;
    if (n > 0u) memcpy(buf, p, n);
    buf[n] = '\0';
    return buf;
}

/* ============================================================================
 * 1. DDL, DML, Meta, Safety Guards, Params & Built-ins
 * ============================================================================ */
static void test_ddl_dml_meta_and_builtins(void) {
    printf("[1/6] Testing DDL, DML, safety guards, meta, $params, builtins & pipe VQL...\n");
    const char *dir = "/tmp/vex_test_exec_1";
    reset_dir(dir);

    vx_db_t *db = NULL;
    CHECK(vx_db_open(dir, 16u * 1024u * 1024u, &db) == VX_OK);

    must_exec(db, NULL,
              "table users {\n"
              "  id: u64 key,\n"
              "  name: str,\n"
              "  email: str,\n"
              "  country: str,\n"
              "  age: i64,\n"
              "  score: f64,\n"
              "  active: bool\n"
              "}\n"
              "unique users(email)\n"
              "table tags (tag_id: u64 key, label: str)\n",
              NULL, 0u);

    /* Safety guards MUST reject bare deletes, unqualified updates & Cartesian joins */
    must_fail(db, NULL, "del users", VX_ERR_INVALID);
    must_fail(db, NULL, "users -=", VX_ERR_INVALID);
    must_fail(db, NULL, "users = { active: false }", VX_ERR_INVALID);
    must_fail(db, NULL, "users & tags", VX_ERR_INVALID);

    /* Meta: tables & schema */
    vx_result_t *mt = must_q(db, NULL, "tables", NULL, 0u);
    CHECK(mt->total_rows == 2u && mt->ncols == 1u);
    CHECK(res_str_eq(mt, 0u, 0u, "tags"));
    CHECK(res_str_eq(mt, 0u, 1u, "users"));
    vx_owner_release(&mt->hdr);

    vx_result_t *ms = must_q(db, NULL, "schema users", NULL, 0u);
    char sbuf[1024];
    res_str_cstr_temp(ms, 0u, 0u, sbuf, sizeof(sbuf));
    CHECK(strstr(sbuf, "table users") != NULL && strstr(sbuf, "unique users(email)") != NULL);
    vx_owner_release(&ms->hdr);
    must_fail(db, NULL, "schema nonexistent", VX_ERR_SCHEMA);

    /* Batch insert + single insert + vx_db_put_row (including >12B out-of-line strings & NULLs) */
    must_exec(db, NULL,
              "users += [\n"
              "  { id: 1, name: \"Ada Lovelace\", email: \"ada@analytical.engine.org\", country: \"UK\", age: 36, score: 95.5, active: true },\n"
              "  { id: 2, name: \"Grace\",        email: \"grace@navy.mil\",            country: \"US\", age: 45, score: 88.25, active: true },\n"
              "  { id: 3, name: \"Bob\",          country: \"IN\", age: 17, score: 40.0, active: false }\n"
              "]",
              NULL, 0u);

    /* Duplicate PK & duplicate unique index must fail with VX_ERR_UNIQUE */
    must_fail(db, NULL,
              "users += { id: 1, name: \"Dup\", email: \"x@y.com\", country: \"UK\", age: 20, score: 1.0, active: true }",
              VX_ERR_UNIQUE);
    must_fail(db, NULL,
              "users += { id: 9, name: \"DupEmail\", email: \"ada@analytical.engine.org\", country: \"UK\", age: 20, score: 1.0, active: true }",
              VX_ERR_UNIQUE);

    /* Direct vx_db_put_row insert & upsert */
    const char *pcols[] = { "id", "name", "email", "country", "age", "score", "active" };
    vx_val_t pvals[7] = {
        { .type = VX_TYPE_U64,  .v.u64 = 4ULL },
        { .type = VX_TYPE_STR,  .v.str = { .ptr = "Linus Torvalds", .len = 14 } },
        { .type = VX_TYPE_STR,  .v.str = { .ptr = "torvalds@kernel.org", .len = 19 } },
        { .type = VX_TYPE_STR,  .v.str = { .ptr = "FI", .len = 2 } },
        { .type = VX_TYPE_I64,  .v.i64 = 54 },
        { .type = VX_TYPE_F64,  .v.f64 = 99.75 },
        { .type = VX_TYPE_BOOL, .v.b   = true }
    };
    char err[256];
    CHECK(vx_db_put_row(db, NULL, "users", pcols, pvals, 7u, false, true, err, sizeof(err)) == VX_OK);
    CHECK(vx_db_put_row(db, NULL, "users", pcols, pvals, 7u, false, true, err, sizeof(err)) == VX_ERR_UNIQUE);

    /* Point PK lookup with $param + Explain plan verification */
    vx_param_t qp[1] = { { .name = "uid", .val = { .type = VX_TYPE_U64, .v.u64 = 4ULL } } };
    vx_result_t *exp = must_q(db, NULL, "? users[$uid] name, score", qp, 1u);
    res_str_cstr_temp(exp, 0u, 0u, sbuf, sizeof(sbuf));
    CHECK(strstr(sbuf, "PKLookup") != NULL);
    vx_owner_release(&exp->hdr);

    vx_result_t *pk_r = must_q(db, NULL, "users[$uid] name, score", qp, 1u);
    CHECK(pk_r->total_rows == 1u && pk_r->ncols == 2u);
    CHECK(res_str_eq(pk_r, 0u, 0u, "Linus Torvalds"));
    CHECK(fabs(res_f64(pk_r, 1u, 0u) - 99.75) < 1e-9);
    vx_owner_release(&pk_r->hdr);

    /* Expressions, NULL handling, IN list, OR/NOT, built-ins */
    vx_result_t *r = must_q(db, NULL,
                            "users[email == null or (country in [\"UK\", \"FI\"] and active)] "
                            "id, ln: lower(name), up: upper(country), nl: len(name), co: coalesce(email, \"none\"), sc: round(score), doubled: score * 2.0 "
                            "sort id",
                            NULL, 0u);
    CHECK(r->total_rows == 3u && r->ncols == 7u);
    CHECK(res_u64(r, 0u, 0u) == 1ULL && res_str_eq(r, 1u, 0u, "ada lovelace") &&
          res_str_eq(r, 2u, 0u, "UK") && res_i64(r, 3u, 0u) == 12 &&
          res_str_eq(r, 4u, 0u, "ada@analytical.engine.org") && fabs(res_f64(r, 5u, 0u) - 96.0) < 1e-9);
    CHECK(res_u64(r, 0u, 1u) == 3ULL && res_str_eq(r, 4u, 1u, "none"));
    CHECK(res_u64(r, 0u, 2u) == 4ULL && res_str_eq(r, 1u, 2u, "linus torvalds"));
    vx_owner_release(&r->hdr);

    /* Contradictory predicate empty short-circuit */
    vx_result_t *emp = must_q(db, NULL, "users[age > 50 and age < 10]", NULL, 0u);
    CHECK(emp->total_rows == 0u && emp->ncols == 7u);
    vx_owner_release(&emp->hdr);

    /* Pipe syntax + TopK + skip/take + desc */
    r = must_q(db, NULL,
               "users | active == true | startswith(name, \"A\") or score > 80.0 | sort score desc | skip 1 | take 2 | id, score",
               NULL, 0u);
    CHECK(r->total_rows == 2u && r->ncols == 2u);
    CHECK(res_u64(r, 0u, 0u) == 1ULL && res_u64(r, 0u, 1u) == 2ULL);
    vx_owner_release(&r->hdr);

    /* Point PK update + filtered update + upsert + deletes + drop table */
    must_exec(db, NULL, "users[3] = { age: age + 5, score: score + 10.0 }", NULL, 0u);
    r = must_q(db, NULL, "users[3] age, score", NULL, 0u);
    CHECK(r->total_rows == 1u && res_i64(r, 0u, 0u) == 22 && fabs(res_f64(r, 1u, 0u) - 50.0) < 1e-9);
    vx_owner_release(&r->hdr);

    must_exec(db, NULL, "users[country == \"IN\"] = { name: upper(name), active: true }", NULL, 0u);
    r = must_q(db, NULL, "users[3] name, active", NULL, 0u);
    CHECK(r->total_rows == 1u && res_str_eq(r, 0u, 0u, "BOB") && res_bool(r, 1u, 0u) == true);
    vx_owner_release(&r->hdr);

    must_exec(db, NULL, "del users[age < 30]", NULL, 0u);
    must_exec(db, NULL, "users[2] -=", NULL, 0u);
    r = must_q(db, NULL, "users id sort id", NULL, 0u);
    CHECK(r->total_rows == 2u && res_u64(r, 0u, 0u) == 1ULL && res_u64(r, 0u, 1u) == 4ULL);
    vx_owner_release(&r->hdr);

    must_exec(db, NULL, "tags += [{ tag_id: 1, label: \"a\" }, { tag_id: 2, label: \"b\" }]", NULL, 0u);
    must_exec(db, NULL, "del tags[:]", NULL, 0u);
    r = must_q(db, NULL, "tags { n: count() }", NULL, 0u);
    CHECK(r->total_rows == 1u && res_i64(r, 0u, 0u) == 0);
    vx_owner_release(&r->hdr);

    must_exec(db, NULL, "del table tags", NULL, 0u);
    must_fail(db, NULL, "tags", VX_ERR_INVALID);

    CHECK(vx_db_close(db) == VX_OK);
}

/* ============================================================================
 * 2. Tiered Hot+Cold, Secondary Indexes (Hash + ART), Post-Cold Index Build & Recovery
 * ============================================================================ */
static void test_indexes_cold_checkpoint_and_recovery(void) {
    printf("[2/6] Testing Hash/ART indexes, Cold checkpoint, WAL crash recovery & Hot+Cold parity...\n");
    const char *dir = "/tmp/vex_test_exec_2";
    reset_dir(dir);

    vx_db_t *db = NULL;
    CHECK(vx_db_open(dir, 16u * 1024u * 1024u, &db) == VX_OK);

    must_exec(db, NULL,
              "table items {\n"
              "  id: u64 key,\n"
              "  sku: str,\n"
              "  price: f64,\n"
              "  cat: str\n"
              "}\n"
              "unique items(sku)\n"
              "index items(price)\n",
              NULL, 0u);

    /* Helper buffer to batch-insert Cold (4200) and Hot (20480) rows cleanly under 50 MB */
    size_t qcap = 65536u;
    char  *qbuf = (char *)malloc(qcap);
    CHECK(qbuf != NULL);

    /* Insert 4200 items -> Checkpoint creates 1 Cold segment (2 chunks, ~1 MB) */
    for (uint64_t base = 1ULL; base <= 4200ULL; base += 500ULL) {
        uint64_t end = base + 499ULL;
        if (end > 4200ULL) end = 4200ULL;
        size_t pos = (size_t)snprintf(qbuf, qcap, "items += [");
        for (uint64_t i = base; i <= end; ++i) {
            double pr;
            if (i == 10ULL)       pr = 299.0; /* deleted later; verifies tombstone exclusion */
            else if (i == 198ULL) pr = 297.0;
            else if (i == 199ULL) pr = 298.5;
            else if (i == 200ULL) pr = 300.0;
            else pr = (i % 2ULL == 0ULL) ? (1000.0 + (double)(i % 400ULL)) : (10.0 + (double)(i % 100ULL));

            int n = snprintf(qbuf + pos, qcap - pos,
                             "%s{ id: %llu, sku: \"sku_long_prefix_%05llu\", price: %.1f, cat: \"%s\" }",
                             (i == base) ? "" : ", ",
                             (unsigned long long)i, (unsigned long long)i, pr,
                             (i % 2ULL == 0ULL) ? "even" : "odd");
            CHECK(n > 0 && pos + (size_t)n + 8u < qcap);
            pos += (size_t)n;
        }
        snprintf(qbuf + pos, qcap - pos, "]");
        must_exec(db, NULL, qbuf, NULL, 0u);
    }

    /* Checkpoint flushes Hot -> Cold .vx + companion .idx + MANIFEST and prunes WAL */
    CHECK(vx_db_checkpoint(db) == VX_OK);

    /* Now create another secondary index AFTER cold segment already exists! */
    must_exec(db, NULL, "index items(cat)", NULL, 0u);

    /* Mix Hot mutations on top of Cold segments: delete Cold 10, upsert Cold 20, add 20480 Hot rows */
    must_exec(db, NULL, "del items[10]", NULL, 0u);
    must_exec(db, NULL, "items |= { id: 20, sku: \"sku_long_prefix_00020_upd\", price: 300.0, cat: \"vip\" }", NULL, 0u);
    for (uint64_t base = 4201ULL; base <= 24680ULL; base += 500ULL) {
        uint64_t end = base + 499ULL;
        if (end > 24680ULL) end = 24680ULL;
        size_t pos = (size_t)snprintf(qbuf, qcap, "items += [");
        for (uint64_t i = base; i <= end; ++i) {
            double pr;
            if (i <= 4204ULL) pr = 301.5 + (double)(i - 4201ULL) * 1.5; /* 301.5, 303.0, 304.5, 306.0 */
            else pr = (i % 2ULL == 0ULL) ? (1000.0 + (double)(i % 400ULL)) : (10.0 + (double)(i % 100ULL));

            int n = snprintf(qbuf + pos, qcap - pos,
                             "%s{ id: %llu, sku: \"sku_long_prefix_%05llu\", price: %.1f, cat: \"hot\" }",
                             (i == base) ? "" : ", ",
                             (unsigned long long)i, (unsigned long long)i, pr);
            CHECK(n > 0 && pos + (size_t)n + 8u < qcap);
            pos += (size_t)n;
        }
        snprintf(qbuf + pos, qcap - pos, "]");
        must_exec(db, NULL, qbuf, NULL, 0u);
    }
    free(qbuf);

    /* Duplicate unique check against Cold segment (sku 50 still live in Cold!) must fail */
    must_fail(db, NULL,
              "items += { id: 99999, sku: \"sku_long_prefix_00050\", price: 1.0, cat: \"x\" }",
              VX_ERR_UNIQUE);

    /* Explain plan chooses HashIdxScan for sku equality and ARTScan for price range */
    char ebuf[2048];
    vx_result_t *eh = must_q(db, NULL, "? items[sku == \"sku_long_prefix_00050\"] id, price", NULL, 0u);
    res_str_cstr_temp(eh, 0u, 0u, ebuf, sizeof(ebuf));
    CHECK(strstr(ebuf, "HashIdxScan") != NULL);
    vx_owner_release(&eh->hdr);

    vx_result_t *ea = must_q(db, NULL, "? items[price >= 297.0, price <= 306.0] id, price sort id", NULL, 0u);
    res_str_cstr_temp(ea, 0u, 0u, ebuf, sizeof(ebuf));
    CHECK(strstr(ebuf, "ARTScan") != NULL);
    vx_owner_release(&ea->hdr);

    /* Deleted Cold PK 10 must return 0 rows, updated Cold->Hot PK 20 returns price=300 */
    vx_result_t *r10 = must_q(db, NULL, "items[10] id", NULL, 0u);
    CHECK(r10->total_rows == 0u);
    vx_owner_release(&r10->hdr);

    vx_result_t *r20 = must_q(db, NULL, "items[20] price, cat", NULL, 0u);
    CHECK(r20->total_rows == 1u && fabs(res_f64(r20, 0u, 0u) - 300.0) < 1e-9 && res_str_eq(r20, 1u, 0u, "vip"));
    vx_owner_release(&r20->hdr);

    /* Hash index lookup on Cold row */
    vx_result_t *r50 = must_q(db, NULL, "items[sku == \"sku_long_prefix_00050\"] id, price", NULL, 0u);
    CHECK(r50->total_rows == 1u && res_u64(r50, 0u, 0u) == 50ULL);
    vx_owner_release(&r50->hdr);

    /* ART range spanning Cold (id=198..200, upserted id=20) + Hot (id=4201..4204) */
    vx_result_t *rr = must_q(db, NULL, "items[price >= 297.0, price <= 306.0] id, price sort id", NULL, 0u);
    /* Prices in [297, 306]: id=20 (300.0), 198 (297.0), 199 (298.5), 200 (300.0), 4201..4204 (301.5..306.0) */
    CHECK(rr->total_rows == 8u);
    CHECK(res_u64(rr, 0u, 0u) == 20ULL);
    CHECK(res_u64(rr, 0u, 1u) == 198ULL);
    CHECK(res_u64(rr, 0u, 7u) == 4204ULL);
    vx_owner_release(&rr->hdr);

    /* Newly created post-Cold index query on cat */
    vx_result_t *rcat = must_q(db, NULL, "items[cat == \"vip\"] id", NULL, 0u);
    CHECK(rcat->total_rows == 1u && res_u64(rcat, 0u, 0u) == 20ULL);
    vx_owner_release(&rcat->hdr);

    /* Close & reopen without second checkpoint -> replays uncheckpointed WAL cleanly */
    CHECK(vx_db_close(db) == VX_OK);
    CHECK(vx_db_open(dir, 16u * 1024u * 1024u, &db) == VX_OK);

    vx_result_t *rr2 = must_q(db, NULL, "items[price >= 297.0, price <= 306.0] id, price sort id", NULL, 0u);
    CHECK(rr2->total_rows == 8u && res_u64(rr2, 0u, 0u) == 20ULL && res_u64(rr2, 0u, 7u) == 4204ULL);
    vx_owner_release(&rr2->hdr);

    vx_result_t *r10_re = must_q(db, NULL, "items[10] id", NULL, 0u);
    CHECK(r10_re->total_rows == 0u);
    vx_owner_release(&r10_re->hdr);

    /* Checkpoint again -> close -> reopen: verify schema + post-Cold index persisted in MANIFEST */
    CHECK(vx_db_checkpoint(db) == VX_OK);
    CHECK(vx_db_close(db) == VX_OK);
    CHECK(vx_db_open(dir, 16u * 1024u * 1024u, &db) == VX_OK);

    vx_result_t *cnt_r = must_q(db, NULL, "items { n: count() }", NULL, 0u);
    CHECK(res_i64(cnt_r, 0u, 0u) == 24679); /* 4200 - 1 deleted + 20480 hot = 24679 */
    vx_owner_release(&cnt_r->hdr);

    CHECK(vx_db_verify_all_segments_crc(db, ebuf, sizeof(ebuf)) == VX_OK);
    CHECK(vx_db_close(db) == VX_OK);
}

/* ============================================================================
 * 3. Joins, Grace Hash Join Spill Equivalence, Aggregations & Multi-Stmt Binding
 * ============================================================================ */
static void test_joins_agg_and_spill_equivalence(void) {
    printf("[3/6] Testing FK/explicit/LEFT joins, Aggs, GraceHashJoin & spill equivalence...\n");
    const char *dir = "/tmp/vex_test_exec_3";
    reset_dir(dir);

    /* Test high work_mem (in-memory) vs low work_mem (forced GraceHashJoin / HashAgg spill / ExtSort spill) */
    const size_t wmems[2] = { 64u * 1024u * 1024u, 32u * 1024u };
    int64_t      sum_rows[2] = { 0, 0 };
    double       top_tot[2]  = { 0.0, 0.0 };

    size_t qcap = 65536u;
    char  *qbuf = (char *)malloc(qcap);
    CHECK(qbuf != NULL);

    for (int pass = 0; pass < 2; ++pass) {
        reset_dir(dir);
        vx_db_t *db = NULL;
        CHECK(vx_db_open_ex(dir, 32u * 1024u * 1024u, wmems[pass], false, &db) == VX_OK);

        must_exec(db, NULL,
                  "table dept (dept_id: u64 key, dname: str)\n"
                  "table emp { emp_id: u64 key, dept_id: u64 -> dept.dept_id, salary: f64, tag: str }\n",
                  NULL, 0u);

        for (uint64_t base = 1ULL; base <= 1500ULL; base += 500ULL) {
            uint64_t end = base + 499ULL;
            if (end > 1500ULL) end = 1500ULL;
            size_t pos = (size_t)snprintf(qbuf, qcap, "dept += [");
            for (uint64_t d = base; d <= end; ++d) {
                int n = snprintf(qbuf + pos, qcap - pos,
                                 "%s{ dept_id: %llu, dname: \"department_name_%04llu\" }",
                                 (d == base) ? "" : ", ",
                                 (unsigned long long)d, (unsigned long long)d);
                CHECK(n > 0 && pos + (size_t)n + 8u < qcap);
                pos += (size_t)n;
            }
            snprintf(qbuf + pos, qcap - pos, "]");
            must_exec(db, NULL, qbuf, NULL, 0u);
        }

        for (uint64_t base = 1ULL; base <= 3000ULL; base += 500ULL) {
            uint64_t end = base + 499ULL;
            if (end > 3000ULL) end = 3000ULL;
            size_t pos = (size_t)snprintf(qbuf, qcap, "emp += [");
            for (uint64_t e = base; e <= end; ++e) {
                uint64_t did = (e % 45ULL) + 1ULL; /* depts 46..1500 unmatched for LEFT join */
                int n = snprintf(qbuf + pos, qcap - pos,
                                 "%s{ emp_id: %llu, dept_id: %llu, salary: %.1f, tag: \"employee_role_%02llu\" }",
                                 (e == base) ? "" : ", ",
                                 (unsigned long long)e, (unsigned long long)did,
                                 (double)(e % 100ULL) * 10.0, (unsigned long long)(e % 10ULL));
                CHECK(n > 0 && pos + (size_t)n + 8u < qcap);
                pos += (size_t)n;
            }
            snprintf(qbuf + pos, qcap - pos, "]");
            must_exec(db, NULL, qbuf, NULL, 0u);
        }

        /* Auto-FK join + group + HAVING filter + sort + topk */
        const char *jq =
            "emp & dept by dept.dept_id { n: count(), total: sum(salary), mean: avg(salary) } "
            "[n > 10] sort -total, dept_id [:5]";
        if (pass == 1) {
            vx_result_t *ex = must_q(db, NULL,
                                     "? emp & dept by dept.dept_id { total: sum(salary) }",
                                     NULL, 0u);
            char eb[2048];
            res_str_cstr_temp(ex, 0u, 0u, eb, sizeof(eb));
            CHECK(strstr(eb, "GraceHashJoin") != NULL);
            vx_owner_release(&ex->hdr);
        }

        vx_result_t *jr = must_q(db, NULL, jq, NULL, 0u);
        CHECK(jr->total_rows == 5u && jr->ncols == 4u);
        sum_rows[pass] = 0;
        for (uint32_t i = 0u; i < 5u; ++i) sum_rows[pass] += res_i64(jr, 1u, i);
        top_tot[pass] = res_f64(jr, 2u, 0u);

        /* Verify ColumnView contiguous stitching across multi-batch result */
        vx_vec_t col_vec;
        CHECK(vx_result_get_contiguous_col(jr, 0u, &col_vec) == VX_OK);
        CHECK(col_vec.phys_len == 5u);
        vx_owner_release(col_vec.owner);
        vx_owner_release(&jr->hdr);

        /* Explicit LEFT OUTER JOIN preserving unmatched dept 46..1500 (emp_id NULL) */
        vx_result_t *lj = must_q(db, NULL,
                                 "dept + emp(dept_id == dept_id) dept.dept_id, emp.emp_id sort dept_id",
                                 NULL, 0u);
        CHECK(lj->total_rows == 4455u);
        bool saw_null = false;
        for (uint32_t r = 3000u; r < 4455u; ++r) {
            if (res_is_null(lj, 1u, r)) saw_null = true;
        }
        CHECK(saw_null);
        vx_owner_release(&lj->hdr);

        /* Multi-statement script variable binding */
        vx_result_t *ms = must_q(db, NULL,
                                 "high = emp[salary >= 900.0] by dept_id { n: count() }\n"
                                 "high[n >= 5] dept_id, n sort -n, dept_id [:3]",
                                 NULL, 0u);
        CHECK(ms->total_rows == 3u && res_i64(ms, 1u, 0u) >= 5);
        vx_owner_release(&ms->hdr);

        CHECK(vx_db_close(db) == VX_OK);
    }
    free(qbuf);

    CHECK(sum_rows[0] == sum_rows[1]);
    CHECK(fabs(top_tot[0] - top_tot[1]) < 1e-6);
}

/* ============================================================================
 * 4. ACID Transactions (RYOW, Commit, Rollback, Unique Abort) & Multi-Stmt Script
 * ============================================================================ */
static void test_transactions_ryow_and_mixed_scripts(void) {
    printf("[4/6] Testing ACID transactions (RYOW, commit, rollback, unique abort)...\n");
    const char *dir = "/tmp/vex_test_exec_4";
    reset_dir(dir);

    vx_db_t *db = NULL;
    CHECK(vx_db_open(dir, 16u * 1024u * 1024u, &db) == VX_OK);

    /* Mixed DDL + DML + Query in a single vx_db_query call */
    vx_result_t *mr = must_q(db, NULL,
                             "table acct { id: u64 key, owner: str, bal: i64 }\n"
                             "unique acct(owner)\n"
                             "acct += [{ id: 1, owner: \"Alice\", bal: 500 }, { id: 2, owner: \"Bob\", bal: 500 }]\n"
                             "acct { tot: sum(bal) }",
                             NULL, 0u);
    CHECK(mr->total_rows == 1u && res_i64(mr, 0u, 0u) == 1000);
    vx_owner_release(&mr->hdr);

    /* TX 1: Explicit rollback after mutations + RYOW inside TX */
    vx_tx_t *tx1 = NULL;
    CHECK(vx_db_tx_begin(db, &tx1) == VX_OK);
    must_exec(db, tx1, "acct[1] = { bal: 200 }", NULL, 0u);
    must_exec(db, tx1, "acct += { id: 3, owner: \"Cara\", bal: 300 }", NULL, 0u);

    vx_result_t *ryow = must_q(db, tx1, "acct { n: count(), tot: sum(bal) }", NULL, 0u);
    CHECK(res_i64(ryow, 0u, 0u) == 3 && res_i64(ryow, 1u, 0u) == 1000);
    vx_owner_release(&ryow->hdr);

    /* Concurrent reader OUTSIDE TX sees pre-TX committed snapshot */
    vx_result_t *ext = must_q(db, NULL, "acct { n: count(), tot: sum(bal) }", NULL, 0u);
    CHECK(res_i64(ext, 0u, 0u) == 2 && res_i64(ext, 1u, 0u) == 1000);
    vx_owner_release(&ext->hdr);

    vx_tx_rollback(tx1);
    vx_tx_destroy(tx1);

    /* TX 2: Mid-TX unique constraint failure + rollback must leave DB untouched */
    vx_tx_t *tx2 = NULL;
    CHECK(vx_db_tx_begin(db, &tx2) == VX_OK);
    must_exec(db, tx2, "acct += { id: 3, owner: \"Cara\", bal: 100 }", NULL, 0u);
    must_fail(db, tx2, "acct += { id: 4, owner: \"Alice\", bal: 100 }", VX_ERR_UNIQUE);
    vx_tx_rollback(tx2);
    vx_tx_destroy(tx2);

    ext = must_q(db, NULL, "acct { n: count() }", NULL, 0u);
    CHECK(res_i64(ext, 0u, 0u) == 2);
    vx_owner_release(&ext->hdr);

    /* TX 3: Atomic commit + crash recovery reopen */
    vx_tx_t *tx3 = NULL;
    CHECK(vx_db_tx_begin(db, &tx3) == VX_OK);
    must_exec(db, tx3, "acct[1] = { bal: 350 }", NULL, 0u);
    must_exec(db, tx3, "acct[2] = { bal: 650 }", NULL, 0u);
    uint64_t clsn = 0ULL;
    CHECK(vx_tx_commit(tx3, &clsn) == VX_OK && clsn > 0ULL);
    vx_tx_destroy(tx3);

    CHECK(vx_db_close(db) == VX_OK);
    CHECK(vx_db_open(dir, 16u * 1024u * 1024u, &db) == VX_OK);

    ext = must_q(db, NULL, "acct[1] bal", NULL, 0u);
    CHECK(ext->total_rows == 1u && res_i64(ext, 0u, 0u) == 350);
    vx_owner_release(&ext->hdr);

    CHECK(vx_db_close(db) == VX_OK);
}

/* ============================================================================
 * 5. Concurrent TSan Readers + Writers Stress Test
 * ============================================================================ */
typedef struct tsan_ctx {
    vx_db_t     *db;
    _Atomic bool stop;
    _Atomic uint64_t reads_ok;
} tsan_ctx_t;

static void *tsan_reader_fn(void *arg) {
    tsan_ctx_t *tc = (tsan_ctx_t *)arg;
    while (!atomic_load_explicit(&tc->stop, memory_order_acquire)) {
        vx_result_t *r = NULL;
        char err[128] = { 0 };
        vx_status_t st = vx_db_query(tc->db, NULL, "acct { s: sum(bal) }", NULL, 0u, false,
                                     &r, err, sizeof(err));
        CHECK(st == VX_OK && r != NULL && r->total_rows == 1u);
        CHECK(res_i64(r, 0u, 0u) == 1000);
        vx_owner_release(&r->hdr);
        atomic_fetch_add_explicit(&tc->reads_ok, 1ULL, memory_order_relaxed);
    }
    return NULL;
}

static void test_concurrent_readers_writers(void) {
    printf("[5/6] Testing concurrent multi-thread readers & atomic TX transfers...\n");
    const char *dir = "/tmp/vex_test_exec_5";
    reset_dir(dir);

    vx_db_t *db = NULL;
    CHECK(vx_db_open(dir, 16u * 1024u * 1024u, &db) == VX_OK);
    must_exec(db, NULL,
              "table acct { id: u64 key, bal: i64 }\n"
              "acct += [{ id: 1, bal: 500 }, { id: 2, bal: 500 }]",
              NULL, 0u);

    tsan_ctx_t tc = { .db = db };
    atomic_init(&tc.stop, false);
    atomic_init(&tc.reads_ok, 0ULL);

    pthread_t readers[4];
    for (int i = 0; i < 4; ++i) CHECK(pthread_create(&readers[i], NULL, tsan_reader_fn, &tc) == 0);

    for (int it = 0; it < 20; ++it) {
        int64_t b1 = 500 - it;
        int64_t b2 = 500 + it;
        vx_tx_t *tx = NULL;
        CHECK(vx_db_tx_begin(db, &tx) == VX_OK);
        vx_param_t p1[1] = { { .name = "v", .val = { .type = VX_TYPE_I64, .v.i64 = b1 } } };
        vx_param_t p2[1] = { { .name = "v", .val = { .type = VX_TYPE_I64, .v.i64 = b2 } } };
        must_exec(db, tx, "acct[1] = { bal: $v }", p1, 1u);
        must_exec(db, tx, "acct[2] = { bal: $v }", p2, 1u);
        uint64_t lsn = 0ULL;
        CHECK(vx_tx_commit(tx, &lsn) == VX_OK);
        vx_tx_destroy(tx);
    }

    atomic_store_explicit(&tc.stop, true, memory_order_release);
    for (int i = 0; i < 4; ++i) pthread_join(readers[i], NULL);
    CHECK(atomic_load(&tc.reads_ok) > 0ULL);
    CHECK(vx_db_close(db) == VX_OK);
}

/* ============================================================================
 * 6. Exhaustive OOM Sweep Across Parse + Plan + Execute
 * ============================================================================ */
#if defined(VEX_ENABLE_OOM_INJECT) && VEX_ENABLE_OOM_INJECT
static vx_status_t oom_query_target(void *ctx) {
    vx_db_t     *db  = (vx_db_t *)ctx;
    vx_result_t *res = NULL;
    char         err[128] = { 0 };
    vx_status_t  st  = vx_db_query(
        db, NULL,
        "events[val >= 10] id, double_val: val * 2, tag: lower(label) sort -double_val [:3]",
        NULL, 0u, false, &res, err, sizeof(err));
    if (st == VX_OK) {
        CHECK(res != NULL);
        vx_owner_release(&res->hdr);
    } else {
        CHECK(res == NULL);
    }
    return st;
}
#endif

static void test_oom_exec_sweep(void) {
#if defined(VEX_ENABLE_OOM_INJECT) && VEX_ENABLE_OOM_INJECT
    if (!getenv("VEX_RUN_OOM_SWEEP")) {
        printf("[6/6] Skipping OOM sweep (set VEX_RUN_OOM_SWEEP=1 to run).\n");
        return;
    }
    printf("[6/6] Running exhaustive OOM sweep across full VQL parse+plan+execute...\n");
    const char *dir = "/tmp/vex_test_exec_6";
    reset_dir(dir);

    vx_db_t *db = NULL;
    CHECK(vx_db_open(dir, 16u * 1024u * 1024u, &db) == VX_OK);
    must_exec(db, NULL,
              "table events { id: u64 key, val: i64, label: str }\n"
              "events += ["
              "  { id: 1, val: 5,  label: \"LOW\" },"
              "  { id: 2, val: 20, label: \"MEDIUM_LABEL_OUT_OF_LINE\" },"
              "  { id: 3, val: 30, label: \"HIGH_LABEL_OUT_OF_LINE\" }"
              "]",
              NULL, 0u);

    vx_oom_arm(0);
    CHECK(oom_query_target(db) == VX_OK);
    uint64_t total = g_vx_oom_tls.count;
    vx_oom_disarm();

    for (uint64_t k = 1ULL; k <= total + 1ULL; ++k) {
        vx_oom_arm(k);
        vx_status_t st = oom_query_target(db);
        uint64_t    tr = g_vx_oom_tls.triggered;
        vx_oom_disarm();
        if (tr == 0ULL) {
            CHECK(st == VX_OK);
            break;
        }
        CHECK(st != VX_OK);
    }
    printf("    verified %llu allocation sites under OOM injection cleanly.\n",
           (unsigned long long)total);
    CHECK(vx_db_close(db) == VX_OK);
#else
    printf("[6/6] Skipping OOM sweep (build without -DVEX_ENABLE_OOM_INJECT=1).\n");
#endif
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== Starting V2 End-to-End Execution & Parser Test Suite ===\n");
    test_ddl_dml_meta_and_builtins();
    test_indexes_cold_checkpoint_and_recovery();
    test_joins_agg_and_spill_equivalence();
    test_transactions_ryow_and_mixed_scripts();
    test_concurrent_readers_writers();
    test_oom_exec_sweep();
    printf("=== ALL V2 EXECUTION TESTS PASSED SUCCESSFULLY! ===\n");
    return 0;
}