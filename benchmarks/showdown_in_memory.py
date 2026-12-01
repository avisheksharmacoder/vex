#!/usr/bin/env python3
"""Fair, strictly in-memory 5-engine benchmark: Vex vs DuckDB vs Polars vs SQLite3 vs SurrealDB.

Adheres strictly to benchmarks/BENCHMARK_BOUNDARIES.md and docs/testing_policy.md:
  * Everything stays 100% in memory (zero files written to disk).
  * Enforces a hard <= 60 MB dataset memory cap (default 50,000 orders / 10,000 users).
  * Fixes .fetchall() tuple-materialization bias for DuckDB (uses .fetchnumpy()) and
    eliminates asymmetric query re-execution in NumPy export comparisons.
  * Evaluates engines sequentially and closes each before opening the next to keep peak RSS low.
"""

from __future__ import annotations

import argparse
import gc
import json
import math
import os
import platform
import random
import sqlite3
import statistics
import sys
import time
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Any, Callable

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

import numpy as np
import vex

try:
    import duckdb
except ImportError:
    duckdb = None  # type: ignore[assignment]

try:
    import polars as pl
except ImportError:
    pl = None  # type: ignore[assignment]

try:
    from surrealdb import RecordID, Surreal
except ImportError:
    RecordID = None  # type: ignore[assignment,misc]
    Surreal = None  # type: ignore[assignment,misc]

COUNTRIES = ("IN", "US", "JP", "DE", "UK", "SG", "BR", "CA")
SYMBOLS = ("AAPL", "MSFT", "GOOG", "AMZN")
ALL_ENGINES = ("vex", "duckdb", "polars", "sqlite", "surrealdb")
ENGINE_LABELS = {
    "vex": "Vex",
    "duckdb": "DuckDB",
    "polars": "Polars",
    "sqlite": "SQLite3",
    "surrealdb": "SurrealDB",
}


@dataclass
class BenchRow:
    benchmark: str
    times_ms: dict[str, float | None]
    vex_metric: str


def time_fn(fn: Callable[[], Any], *, iters: int, warmup: int = 1) -> tuple[float, Any]:
    """Run warmup + timed iterations; return (median_ms, last_result)."""
    last = None
    for _ in range(warmup):
        last = fn()

    samples_ms: list[float] = []
    for _ in range(iters):
        t0 = time.perf_counter()
        last = fn()
        samples_ms.append((time.perf_counter() - t0) * 1000.0)
    return statistics.median(samples_ms), last


def estimate_raw_mb(n_orders: int, n_users: int) -> float:
    """Estimate compact columnar memory footprint in MiB (orders + users)."""
    # orders: id(8) + user_id(8) + bucket(8) + amount(8) + paid(1) + symbol(16B view) = 49B
    # users:  id(8) + country(16B view) + tier(8) = 32B
    raw_bytes = n_orders * 49 + n_users * 32
    return raw_bytes / (1024.0 * 1024.0)


def fmt_rate_rows(n_rows: int, ms: float) -> str:
    rate = n_rows / (ms / 1000.0)
    if rate >= 1e6:
        return f"{rate / 1e6:.2f} M/s"
    if rate >= 1e3:
        return f"{rate / 1e3:,.1f} k/s"
    return f"{rate:,.0f}/s"


def fmt_rate_ops(n_ops: int, ms: float) -> str:
    rate = n_ops / (ms / 1000.0)
    if rate >= 1e3:
        return f"{rate / 1e3:,.1f} k ops/s"
    return f"{rate:,.0f} ops/s"


def build_datasets(
    n_orders: int,
    n_users: int,
    n_lookups: int,
    seed: int,
    need_surreal: bool,
) -> dict[str, Any]:
    """Pre-generate deterministic inputs & ground truth outside timed regions."""
    rng = random.Random(seed)

    user_ids: list[int] = []
    user_countries: list[str] = []
    user_tiers: list[int] = []
    user_tuples: list[tuple[int, str, int]] = []
    user_dicts: list[dict[str, Any]] = []
    surreal_users: list[dict[str, Any]] = []
    country_by_uid = [""] * (n_users + 1)

    for uid in range(1, n_users + 1):
        c = COUNTRIES[uid % len(COUNTRIES)]
        tier = uid % 5
        country_by_uid[uid] = c
        user_ids.append(uid)
        user_countries.append(c)
        user_tiers.append(tier)
        user_tuples.append((uid, c, tier))
        user_dicts.append({"id": uid, "country": c, "tier": tier})
        if need_surreal:
            surreal_users.append({"id": RecordID("users", uid), "country": c, "tier": tier})

    order_ids: list[int] = []
    order_uids: list[int] = []
    order_buckets: list[int] = []
    order_amounts: list[float] = []
    order_paid_bool: list[bool] = []
    order_symbols: list[str] = []
    order_tuples_sqlite: list[tuple[int, int, int, float, int, str]] = []
    order_tuples_duck: list[tuple[int, int, int, float, bool, str]] = []
    order_dicts: list[dict[str, Any]] = []
    surreal_orders: list[dict[str, Any]] = []

    expect_agg = {b: [0, 0.0] for b in range(8)}
    expect_join = {c: [0, 0.0] for c in COUNTRIES}
    expect_total_amt = 0.0
    expect_min_amt = float("inf")
    expect_max_amt = float("-inf")
    expect_gt900_cnt = 0
    expect_range_cnt = 0
    paid_amounts: list[float] = []

    for oid in range(1, n_orders + 1):
        uid = ((oid * 2654435761) % n_users) + 1
        bucket = oid & 7
        amount = float((oid * 37) % 1000) + 0.5
        paid = (oid % 5) != 0
        sym = SYMBOLS[oid & 3]

        order_ids.append(oid)
        order_uids.append(uid)
        order_buckets.append(bucket)
        order_amounts.append(amount)
        order_paid_bool.append(paid)
        order_symbols.append(sym)
        order_tuples_sqlite.append((oid, uid, bucket, amount, 1 if paid else 0, sym))
        order_tuples_duck.append((oid, uid, bucket, amount, paid, sym))
        order_dicts.append(
            {
                "id": oid,
                "user_id": uid,
                "bucket": bucket,
                "amount": amount,
                "paid": paid,
                "symbol": sym,
            }
        )
        if need_surreal:
            surreal_orders.append(
                {
                    "id": RecordID("orders", oid),
                    "user_id": RecordID("users", uid),
                    "bucket": bucket,
                    "amount": amount,
                    "paid": paid,
                    "symbol": sym,
                }
            )

        expect_total_amt += amount
        if amount < expect_min_amt:
            expect_min_amt = amount
        if amount > expect_max_amt:
            expect_max_amt = amount
        if amount > 900.0:
            expect_gt900_cnt += 1
        if bucket == 3 and 200.0 <= amount <= 600.0:
            expect_range_cnt += 1
        if amount > 500.0:
            expect_agg[bucket][0] += 1
            expect_agg[bucket][1] += amount
        if paid:
            paid_amounts.append(amount)
            c = country_by_uid[uid]
            expect_join[c][0] += 1
            expect_join[c][1] += amount

    paid_amounts.sort(reverse=True)
    expect_topk = paid_amounts[:10]

    lookup_keys = [rng.randint(1, n_orders) for _ in range(n_lookups)]
    surreal_lookup_rids = [RecordID("orders", k) for k in lookup_keys] if need_surreal else []
    expect_pk_sum = sum(float((k * 37) % 1000) + 0.5 for k in lookup_keys)

    return {
        "n_orders": n_orders,
        "n_users": n_users,
        "user_cols": {
            "id": np.array(user_ids, dtype=np.uint64),
            "country": user_countries,
            "tier": np.array(user_tiers, dtype=np.int64),
        },
        "order_cols": {
            "id": np.array(order_ids, dtype=np.uint64),
            "user_id": np.array(order_uids, dtype=np.uint64),
            "bucket": np.array(order_buckets, dtype=np.int64),
            "amount": np.array(order_amounts, dtype=np.float64),
            "paid": np.array(order_paid_bool, dtype=np.bool_),
            "symbol": order_symbols,
        },
        "user_tuples": user_tuples,
        "user_dicts": user_dicts,
        "surreal_users": surreal_users,
        "order_tuples_sqlite": order_tuples_sqlite,
        "order_tuples_duck": order_tuples_duck,
        "order_dicts": order_dicts,
        "surreal_orders": surreal_orders,
        "lookup_keys": lookup_keys,
        "surreal_lookup_rids": surreal_lookup_rids,
        "expect_agg": expect_agg,
        "expect_join": expect_join,
        "expect_total_amt": expect_total_amt,
        "expect_min_amt": expect_min_amt,
        "expect_max_amt": expect_max_amt,
        "expect_gt900_cnt": expect_gt900_cnt,
        "expect_range_cnt": expect_range_cnt,
        "expect_topk": expect_topk,
        "expect_pk_sum": expect_pk_sum,
    }


def verify_agg(rows: list[tuple[Any, ...]], expect: dict[int, list[Any]], label: str) -> None:
    assert len(rows) == 8, f"{label}: expected 8 buckets, got {len(rows)}"
    for b in range(8):
        rb, cnt, total = rows[b]
        assert int(rb) == b, f"{label}: bucket mismatch {rb} != {b}"
        assert int(cnt) == expect[b][0], f"{label}: count mismatch on bucket {b}"
        assert math.isclose(float(total), expect[b][1], rel_tol=1e-9), (
            f"{label}: sum mismatch on bucket {b}: {total} vs {expect[b][1]}"
        )


def verify_join(rows: list[tuple[Any, ...]], expect: dict[str, list[Any]], label: str) -> None:
    assert len(rows) == len(expect), f"{label}: expected {len(expect)} countries, got {len(rows)}"
    for country, cnt, rev in rows:
        exp_cnt, exp_rev = expect[country]
        assert int(cnt) == exp_cnt, f"{label}: count mismatch for {country}"
        assert math.isclose(float(rev), exp_rev, rel_tol=1e-9), (
            f"{label}: rev mismatch for {country}: {rev} vs {exp_rev}"
        )


def bench_vex(data: dict[str, Any], args: argparse.Namespace) -> dict[str, tuple[float, str]]:
    n_orders = data["n_orders"]
    n_users = data["n_users"]
    total_rows = n_orders + n_users
    out: dict[str, tuple[float, str]] = {}

    db = vex.open(None, workers=args.workers, chunk_rows=args.chunk_rows, wal_sync=False)
    try:
        db.q("table users { id: u64 key, country: str, tier: i64 }")
        db.q(
            "table orders { id: u64 key, user_id: u64 -> users.id, "
            "bucket: i64, amount: f64, paid: bool, symbol: str }"
        )

        gc.collect()
        t0 = time.perf_counter()
        with db.tx() as tx:
            for u in data["user_dicts"]:
                tx.put("users", u)
            for o in data["order_dicts"]:
                tx.put("orders", o)
        ins_ms = (time.perf_counter() - t0) * 1000.0
        assert db.q("orders { n: count() }")["n"][0] == n_orders
        out["ingest"] = (ins_ms, fmt_rate_rows(total_rows, ins_ms))

        # 2. Filter scan (> 900.0) without tuple allocation
        ms, res = time_fn(lambda: db.q("orders[amount > 900.0] id, amount"), iters=args.iters)
        assert res.nrows == data["expect_gt900_cnt"]
        out["filter"] = (ms, fmt_rate_rows(n_orders, ms))

        # 3. Compound range filter (3 preds)
        ms, res = time_fn(
            lambda: db.q("orders[bucket == 3 and amount >= 200.0 and amount <= 600.0] amount"),
            iters=args.iters,
        )
        assert res.nrows == data["expect_range_cnt"]
        out["compound"] = (ms, fmt_rate_rows(n_orders, ms))

        # 4. Global multi-agg
        ms, row = time_fn(
            lambda: db.q("orders { n: count(), s: sum(amount), mi: min(amount), ma: max(amount) }").rows()[0],
            iters=args.iters,
        )
        assert row[0] == n_orders
        assert math.isclose(row[1], data["expect_total_amt"], rel_tol=1e-9)
        assert math.isclose(row[2], data["expect_min_amt"], rel_tol=1e-9)
        assert math.isclose(row[3], data["expect_max_amt"], rel_tol=1e-9)
        out["global_agg"] = (ms, fmt_rate_rows(n_orders, ms))

        # 5. Filtered group-by (8 buckets)
        ms, rows = time_fn(
            lambda: db.q("orders[amount > 500.0] by bucket { n: count(), s: sum(amount) } sort bucket").rows(),
            iters=args.iters,
        )
        verify_agg(rows, data["expect_agg"], "Vex group-by")
        out["group_low"] = (ms, fmt_rate_rows(n_orders, ms))

        # 6. High-cardinality group-by (by user_id)
        ms, res = time_fn(
            lambda: db.q("orders by user_id { n: count(), s: sum(amount) }"),
            iters=args.iters,
        )
        assert res.nrows == n_users
        out["group_high"] = (ms, fmt_rate_rows(n_orders, ms))

        # 7. Inner hash join + agg
        ms, rows = time_fn(
            lambda: db.q("orders[paid] & users by users.country { n: count(), rev: sum(amount) } sort -rev").rows(),
            iters=args.iters,
        )
        verify_join(rows, data["expect_join"], "Vex join")
        out["join_agg"] = (ms, fmt_rate_rows(n_orders, ms))

        # 8. Top-K filter + sort ([:10])
        ms, topk = time_fn(
            lambda: [r[0] for r in db.q("orders[paid] amount sort -amount [:10]").rows()],
            iters=args.iters,
        )
        assert len(topk) == 10 and all(math.isclose(a, b, rel_tol=1e-9) for a, b in zip(topk, data["expect_topk"]))
        out["topk"] = (ms, fmt_rate_rows(n_orders, ms))

        # 9. PK lookups
        keys = data["lookup_keys"]

        def pk_fn() -> float:
            acc = 0.0
            for k in keys:
                acc += db.q("orders[$k] amount", k=k)["amount"][0]
            return acc

        ms, psum = time_fn(pk_fn, iters=args.iters)
        assert math.isclose(psum, data["expect_pk_sum"], rel_tol=1e-9)
        out["pk_lookup"] = (ms, fmt_rate_ops(len(keys), ms))

        # 10. End-to-end query -> NumPy + sum (symmetric: full query inside timed fn)
        def np_e2e() -> float:
            arr = db.q("orders amount")["amount"].np()
            assert arr.flags.writeable is False
            return float(arr.sum())

        ms, nsum = time_fn(np_e2e, iters=args.iters)
        assert math.isclose(nsum, data["expect_total_amt"], rel_tol=1e-9)
        out["np_e2e"] = (ms, fmt_rate_rows(n_orders, ms))

        # 11. Pure zero-copy view handoff (pre-executed result -> ndarray)
        pinned = db.q("orders amount")
        col_view = pinned["amount"]
        ms, a1 = time_fn(col_view.np, iters=max(args.iters * 10, 50))
        a2 = col_view.np()
        assert a1.__array_interface__["data"][0] == a2.__array_interface__["data"][0]
        out["np_view"] = (ms, f"{ms * 1000.0:.2f} us (0-copy)")
    finally:
        db.close()

    return out


def bench_duckdb(data: dict[str, Any], args: argparse.Namespace) -> dict[str, tuple[float, str]]:
    assert duckdb is not None
    n_orders = data["n_orders"]
    n_users = data["n_users"]
    total_rows = n_orders + n_users
    out: dict[str, tuple[float, str]] = {}

    con = duckdb.connect(":memory:", config={"threads": args.workers})
    try:
        con.execute("CREATE TABLE users (id UBIGINT PRIMARY KEY, country VARCHAR NOT NULL, tier BIGINT NOT NULL)")
        con.execute(
            "CREATE TABLE orders (id UBIGINT PRIMARY KEY, user_id UBIGINT NOT NULL, bucket BIGINT NOT NULL, "
            "amount DOUBLE NOT NULL, paid BOOLEAN NOT NULL, symbol VARCHAR NOT NULL)"
        )

        gc.collect()
        t0 = time.perf_counter()
        if hasattr(con, "appender"):
            with con.appender("users") as app:
                app.append_rows(data["user_tuples"])
            with con.appender("orders") as app:
                app.append_rows(data["order_tuples_duck"])
        else:
            con.executemany("INSERT INTO users VALUES (?, ?, ?)", data["user_tuples"])
            con.executemany("INSERT INTO orders VALUES (?, ?, ?, ?, ?, ?)", data["order_tuples_duck"])
        ins_ms = (time.perf_counter() - t0) * 1000.0
        assert con.execute("SELECT COUNT(*) FROM orders").fetchone()[0] == n_orders
        out["ingest"] = (ins_ms, fmt_rate_rows(total_rows, ins_ms))

        # Use .fetchnumpy() on large row outputs to avoid Python tuple allocation bias
        ms, cols = time_fn(
            lambda: con.execute("SELECT id, amount FROM orders WHERE amount > 900.0").fetchnumpy(),
            iters=args.iters,
        )
        assert len(cols["id"]) == data["expect_gt900_cnt"]
        out["filter"] = (ms, fmt_rate_rows(n_orders, ms))

        ms, cols = time_fn(
            lambda: con.execute(
                "SELECT amount FROM orders WHERE bucket = 3 AND amount >= 200.0 AND amount <= 600.0"
            ).fetchnumpy(),
            iters=args.iters,
        )
        assert len(cols["amount"]) == data["expect_range_cnt"]
        out["compound"] = (ms, fmt_rate_rows(n_orders, ms))

        ms, row = time_fn(
            lambda: con.execute("SELECT count(*), sum(amount), min(amount), max(amount) FROM orders").fetchone(),
            iters=args.iters,
        )
        assert row[0] == n_orders
        assert math.isclose(row[1], data["expect_total_amt"], rel_tol=1e-9)
        assert math.isclose(row[2], data["expect_min_amt"], rel_tol=1e-9)
        assert math.isclose(row[3], data["expect_max_amt"], rel_tol=1e-9)
        out["global_agg"] = (ms, fmt_rate_rows(n_orders, ms))

        ms, rows = time_fn(
            lambda: con.execute(
                "SELECT bucket, count(*), sum(amount) FROM orders WHERE amount > 500.0 GROUP BY bucket ORDER BY bucket"
            ).fetchall(),
            iters=args.iters,
        )
        verify_agg(rows, data["expect_agg"], "DuckDB group-by")
        out["group_low"] = (ms, fmt_rate_rows(n_orders, ms))

        ms, cols = time_fn(
            lambda: con.execute("SELECT user_id, count(*), sum(amount) FROM orders GROUP BY user_id").fetchnumpy(),
            iters=args.iters,
        )
        assert len(cols["user_id"]) == n_users
        out["group_high"] = (ms, fmt_rate_rows(n_orders, ms))

        ms, rows = time_fn(
            lambda: con.execute(
                "SELECT u.country, count(*), sum(o.amount) "
                "FROM orders o INNER JOIN users u ON o.user_id = u.id "
                "WHERE o.paid GROUP BY u.country ORDER BY sum(o.amount) DESC"
            ).fetchall(),
            iters=args.iters,
        )
        verify_join(rows, data["expect_join"], "DuckDB join")
        out["join_agg"] = (ms, fmt_rate_rows(n_orders, ms))

        ms, rows = time_fn(
            lambda: con.execute(
                "SELECT amount FROM orders WHERE paid ORDER BY amount DESC LIMIT 10"
            ).fetchall(),
            iters=args.iters,
        )
        topk = [r[0] for r in rows]
        assert len(topk) == 10 and all(math.isclose(a, b, rel_tol=1e-9) for a, b in zip(topk, data["expect_topk"]))
        out["topk"] = (ms, fmt_rate_rows(n_orders, ms))

        keys = data["lookup_keys"]

        def pk_fn() -> float:
            acc = 0.0
            for k in keys:
                acc += con.execute("SELECT amount FROM orders WHERE id = ?", [k]).fetchone()[0]
            return acc

        ms, psum = time_fn(pk_fn, iters=max(1, min(3, args.iters)))
        assert math.isclose(psum, data["expect_pk_sum"], rel_tol=1e-9)
        out["pk_lookup"] = (ms, fmt_rate_ops(len(keys), ms))

        def np_e2e() -> float:
            arr = con.execute("SELECT amount FROM orders").fetchnumpy()["amount"]
            return float(arr.sum())

        ms, nsum = time_fn(np_e2e, iters=args.iters)
        assert math.isclose(nsum, data["expect_total_amt"], rel_tol=1e-9)
        out["np_e2e"] = (ms, fmt_rate_rows(n_orders, ms))
    finally:
        con.close()

    return out


def bench_polars(data: dict[str, Any], args: argparse.Namespace) -> dict[str, tuple[float, str]]:
    assert pl is not None
    n_orders = data["n_orders"]
    n_users = data["n_users"]
    total_rows = n_orders + n_users
    out: dict[str, tuple[float, str]] = {}

    u_cols = data["user_cols"]
    o_cols = data["order_cols"]

    gc.collect()
    t0 = time.perf_counter()
    users_df = pl.DataFrame(
        {
            "id": pl.Series("id", u_cols["id"], dtype=pl.UInt64),
            "country": pl.Series("country", u_cols["country"], dtype=pl.String),
            "tier": pl.Series("tier", u_cols["tier"], dtype=pl.Int64),
        }
    )
    orders_df = pl.DataFrame(
        {
            "id": pl.Series("id", o_cols["id"], dtype=pl.UInt64),
            "user_id": pl.Series("user_id", o_cols["user_id"], dtype=pl.UInt64),
            "bucket": pl.Series("bucket", o_cols["bucket"], dtype=pl.Int64),
            "amount": pl.Series("amount", o_cols["amount"], dtype=pl.Float64),
            "paid": pl.Series("paid", o_cols["paid"], dtype=pl.Boolean),
            "symbol": pl.Series("symbol", o_cols["symbol"], dtype=pl.String),
        }
    )
    ins_ms = (time.perf_counter() - t0) * 1000.0
    assert orders_df.height == n_orders
    out["ingest"] = (ins_ms, fmt_rate_rows(total_rows, ins_ms))

    ms, res_df = time_fn(
        lambda: orders_df.filter(pl.col("amount") > 900.0).select(["id", "amount"]),
        iters=args.iters,
    )
    assert res_df.height == data["expect_gt900_cnt"]
    out["filter"] = (ms, fmt_rate_rows(n_orders, ms))

    ms, res_df = time_fn(
        lambda: orders_df.filter(
            (pl.col("bucket") == 3) & (pl.col("amount") >= 200.0) & (pl.col("amount") <= 600.0)
        ).select(["amount"]),
        iters=args.iters,
    )
    assert res_df.height == data["expect_range_cnt"]
    out["compound"] = (ms, fmt_rate_rows(n_orders, ms))

    ms, res_df = time_fn(
        lambda: orders_df.select(
            [
                pl.len().alias("n"),
                pl.col("amount").sum().alias("s"),
                pl.col("amount").min().alias("mi"),
                pl.col("amount").max().alias("ma"),
            ]
        ),
        iters=args.iters,
    )
    row = res_df.row(0)
    assert row[0] == n_orders
    assert math.isclose(row[1], data["expect_total_amt"], rel_tol=1e-9)
    assert math.isclose(row[2], data["expect_min_amt"], rel_tol=1e-9)
    assert math.isclose(row[3], data["expect_max_amt"], rel_tol=1e-9)
    out["global_agg"] = (ms, fmt_rate_rows(n_orders, ms))

    ms, res_df = time_fn(
        lambda: (
            orders_df.filter(pl.col("amount") > 500.0)
            .group_by("bucket")
            .agg([pl.len().alias("n"), pl.col("amount").sum().alias("s")])
            .sort("bucket")
        ),
        iters=args.iters,
    )
    verify_agg(res_df.rows(), data["expect_agg"], "Polars group-by")
    out["group_low"] = (ms, fmt_rate_rows(n_orders, ms))

    ms, res_df = time_fn(
        lambda: orders_df.group_by("user_id").agg(
            [pl.len().alias("n"), pl.col("amount").sum().alias("s")]
        ),
        iters=args.iters,
    )
    assert res_df.height == n_users
    out["group_high"] = (ms, fmt_rate_rows(n_orders, ms))

    ms, res_df = time_fn(
        lambda: (
            orders_df.filter(pl.col("paid"))
            .join(users_df, left_on="user_id", right_on="id", how="inner")
            .group_by("country")
            .agg([pl.len().alias("n"), pl.col("amount").sum().alias("rev")])
            .sort("rev", descending=True)
        ),
        iters=args.iters,
    )
    verify_join(res_df.rows(), data["expect_join"], "Polars join")
    out["join_agg"] = (ms, fmt_rate_rows(n_orders, ms))

    ms, res_df = time_fn(
        lambda: orders_df.filter(pl.col("paid")).select("amount").top_k(10, by="amount"),
        iters=args.iters,
    )
    topk = res_df["amount"].to_list()
    assert len(topk) == 10 and all(math.isclose(a, b, rel_tol=1e-9) for a, b in zip(topk, data["expect_topk"]))
    out["topk"] = (ms, fmt_rate_rows(n_orders, ms))

    # Note: Polars is scan-based (no persistent hash PK index), so single-key lookups scan
    keys = data["lookup_keys"]

    def pk_fn() -> float:
        acc = 0.0
        for k in keys:
            acc += float(orders_df.filter(pl.col("id") == k)["amount"][0])
        return acc

    ms, psum = time_fn(pk_fn, iters=max(1, min(3, args.iters)))
    assert math.isclose(psum, data["expect_pk_sum"], rel_tol=1e-9)
    out["pk_lookup"] = (ms, fmt_rate_ops(len(keys), ms))

    def np_e2e() -> float:
        arr = orders_df.select("amount").to_series().to_numpy()
        return float(arr.sum())

    ms, nsum = time_fn(np_e2e, iters=args.iters)
    assert math.isclose(nsum, data["expect_total_amt"], rel_tol=1e-9)
    out["np_e2e"] = (ms, fmt_rate_rows(n_orders, ms))

    series_amount = orders_df["amount"]
    ms, arr = time_fn(lambda: series_amount.to_numpy(allow_copy=False), iters=max(args.iters * 10, 50))
    assert len(arr) == n_orders
    out["np_view"] = (ms, f"{ms * 1000.0:.2f} us")

    return out


def bench_sqlite(data: dict[str, Any], args: argparse.Namespace) -> dict[str, tuple[float, str]]:
    n_orders = data["n_orders"]
    n_users = data["n_users"]
    total_rows = n_orders + n_users
    out: dict[str, tuple[float, str]] = {}

    con = sqlite3.connect(":memory:")
    try:
        con.execute("PRAGMA temp_store = MEMORY")
        con.execute("PRAGMA cache_size = -65536")
        con.execute("PRAGMA synchronous = OFF")
        con.execute("CREATE TABLE users (id INTEGER PRIMARY KEY, country TEXT NOT NULL, tier INTEGER NOT NULL)")
        con.execute(
            "CREATE TABLE orders (id INTEGER PRIMARY KEY, user_id INTEGER NOT NULL, bucket INTEGER NOT NULL, "
            "amount REAL NOT NULL, paid INTEGER NOT NULL, symbol TEXT NOT NULL)"
        )

        gc.collect()
        t0 = time.perf_counter()
        with con:
            con.executemany("INSERT INTO users VALUES (?, ?, ?)", data["user_tuples"])
            con.executemany("INSERT INTO orders VALUES (?, ?, ?, ?, ?, ?)", data["order_tuples_sqlite"])
        ins_ms = (time.perf_counter() - t0) * 1000.0
        assert con.execute("SELECT COUNT(*) FROM orders").fetchone()[0] == n_orders
        out["ingest"] = (ins_ms, fmt_rate_rows(total_rows, ins_ms))

        ms, rows = time_fn(
            lambda: con.execute("SELECT id, amount FROM orders WHERE amount > 900.0").fetchall(),
            iters=args.iters,
        )
        assert len(rows) == data["expect_gt900_cnt"]
        out["filter"] = (ms, fmt_rate_rows(n_orders, ms))

        ms, rows = time_fn(
            lambda: con.execute(
                "SELECT amount FROM orders WHERE bucket = 3 AND amount >= 200.0 AND amount <= 600.0"
            ).fetchall(),
            iters=args.iters,
        )
        assert len(rows) == data["expect_range_cnt"]
        out["compound"] = (ms, fmt_rate_rows(n_orders, ms))

        ms, row = time_fn(
            lambda: con.execute("SELECT COUNT(*), SUM(amount), MIN(amount), MAX(amount) FROM orders").fetchone(),
            iters=args.iters,
        )
        assert row[0] == n_orders
        assert math.isclose(row[1], data["expect_total_amt"], rel_tol=1e-9)
        assert math.isclose(row[2], data["expect_min_amt"], rel_tol=1e-9)
        assert math.isclose(row[3], data["expect_max_amt"], rel_tol=1e-9)
        out["global_agg"] = (ms, fmt_rate_rows(n_orders, ms))

        ms, rows = time_fn(
            lambda: con.execute(
                "SELECT bucket, COUNT(*), SUM(amount) FROM orders WHERE amount > 500.0 GROUP BY bucket ORDER BY bucket"
            ).fetchall(),
            iters=args.iters,
        )
        verify_agg(rows, data["expect_agg"], "SQLite group-by")
        out["group_low"] = (ms, fmt_rate_rows(n_orders, ms))

        ms, rows = time_fn(
            lambda: con.execute("SELECT user_id, COUNT(*), SUM(amount) FROM orders GROUP BY user_id").fetchall(),
            iters=args.iters,
        )
        assert len(rows) == n_users
        out["group_high"] = (ms, fmt_rate_rows(n_orders, ms))

        ms, rows = time_fn(
            lambda: con.execute(
                "SELECT u.country, COUNT(*), SUM(o.amount) "
                "FROM orders o INNER JOIN users u ON o.user_id = u.id "
                "WHERE o.paid = 1 GROUP BY u.country ORDER BY SUM(o.amount) DESC"
            ).fetchall(),
            iters=args.iters,
        )
        verify_join(rows, data["expect_join"], "SQLite join")
        out["join_agg"] = (ms, fmt_rate_rows(n_orders, ms))

        ms, rows = time_fn(
            lambda: con.execute("SELECT amount FROM orders WHERE paid = 1 ORDER BY amount DESC LIMIT 10").fetchall(),
            iters=args.iters,
        )
        topk = [r[0] for r in rows]
        assert len(topk) == 10 and all(math.isclose(a, b, rel_tol=1e-9) for a, b in zip(topk, data["expect_topk"]))
        out["topk"] = (ms, fmt_rate_rows(n_orders, ms))

        keys = data["lookup_keys"]

        def pk_fn() -> float:
            cur = con.cursor()
            acc = 0.0
            for k in keys:
                acc += cur.execute("SELECT amount FROM orders WHERE id = ?", (k,)).fetchone()[0]
            return acc

        ms, psum = time_fn(pk_fn, iters=args.iters)
        assert math.isclose(psum, data["expect_pk_sum"], rel_tol=1e-9)
        out["pk_lookup"] = (ms, fmt_rate_ops(len(keys), ms))

        def np_e2e() -> float:
            arr = np.fromiter(
                (r[0] for r in con.execute("SELECT amount FROM orders")),
                dtype=np.float64,
                count=n_orders,
            )
            return float(arr.sum())

        ms, nsum = time_fn(np_e2e, iters=args.iters)
        assert math.isclose(nsum, data["expect_total_amt"], rel_tol=1e-9)
        out["np_e2e"] = (ms, fmt_rate_rows(n_orders, ms))
    finally:
        con.close()

    return out


def bench_surrealdb(data: dict[str, Any], args: argparse.Namespace) -> dict[str, tuple[float, str]]:
    assert Surreal is not None
    n_orders = data["n_orders"]
    n_users = data["n_users"]
    total_rows = n_orders + n_users
    out: dict[str, tuple[float, str]] = {}

    db = Surreal("mem://")
    db.connect()
    try:
        db.use("bench", "bench")
        db.query(
            """
            REMOVE TABLE IF EXISTS orders;
            REMOVE TABLE IF EXISTS users;
            DEFINE TABLE users SCHEMAFULL;
            DEFINE FIELD country ON users TYPE string;
            DEFINE FIELD tier ON users TYPE int;
            DEFINE TABLE orders SCHEMAFULL;
            DEFINE FIELD user_id ON orders TYPE record<users>;
            DEFINE FIELD bucket ON orders TYPE int;
            DEFINE FIELD amount ON orders TYPE float;
            DEFINE FIELD paid ON orders TYPE bool;
            DEFINE FIELD symbol ON orders TYPE string;
            """
        ).execute()

        bsz = args.surreal_batch_size
        gc.collect()
        t0 = time.perf_counter()
        for i in range(0, n_users, bsz):
            db.query("INSERT INTO users $rows RETURN NONE", {"rows": data["surreal_users"][i : i + bsz]}).execute()
        for i in range(0, n_orders, bsz):
            db.query("INSERT INTO orders $rows RETURN NONE", {"rows": data["surreal_orders"][i : i + bsz]}).execute()
        ins_ms = (time.perf_counter() - t0) * 1000.0
        assert db.query("SELECT count() AS n FROM orders GROUP ALL").execute()[0][0]["n"] == n_orders
        out["ingest"] = (ins_ms, fmt_rate_rows(total_rows, ins_ms))

        ms, rows = time_fn(
            lambda: db.query("SELECT id, amount FROM orders WHERE amount > 900.0").execute()[0],
            iters=args.iters,
        )
        assert len(rows) == data["expect_gt900_cnt"]
        out["filter"] = (ms, fmt_rate_rows(n_orders, ms))

        ms, rows = time_fn(
            lambda: db.query(
                "SELECT VALUE amount FROM orders WHERE bucket = 3 AND amount >= 200.0 AND amount <= 600.0"
            ).execute()[0],
            iters=args.iters,
        )
        assert len(rows) == data["expect_range_cnt"]
        out["compound"] = (ms, fmt_rate_rows(n_orders, ms))

        ms, row = time_fn(
            lambda: db.query(
                "SELECT count() AS n, math::sum(amount) AS s, "
                "math::min(amount) AS mi, math::max(amount) AS ma FROM orders GROUP ALL"
            ).execute()[0][0],
            iters=args.iters,
        )
        assert row["n"] == n_orders
        assert math.isclose(row["s"], data["expect_total_amt"], rel_tol=1e-9)
        assert math.isclose(row["mi"], data["expect_min_amt"], rel_tol=1e-9)
        assert math.isclose(row["ma"], data["expect_max_amt"], rel_tol=1e-9)
        out["global_agg"] = (ms, fmt_rate_rows(n_orders, ms))

        ms, rows = time_fn(
            lambda: [
                (r["bucket"], r["n"], r["s"])
                for r in db.query(
                    "SELECT bucket, count() AS n, math::sum(amount) AS s "
                    "FROM orders WHERE amount > 500.0 GROUP BY bucket ORDER BY bucket"
                ).execute()[0]
            ],
            iters=args.iters,
        )
        verify_agg(rows, data["expect_agg"], "SurrealDB group-by")
        out["group_low"] = (ms, fmt_rate_rows(n_orders, ms))

        ms, rows = time_fn(
            lambda: db.query("SELECT user_id, count() AS n, math::sum(amount) AS s FROM orders GROUP BY user_id").execute()[0],
            iters=args.iters,
        )
        assert len(rows) == n_users
        out["group_high"] = (ms, fmt_rate_rows(n_orders, ms))

        ms, rows = time_fn(
            lambda: [
                (r["country"], r["n"], r["rev"])
                for r in db.query(
                    "SELECT user_id.country AS country, count() AS n, math::sum(amount) AS rev "
                    "FROM orders WHERE paid = true GROUP BY country ORDER BY rev DESC"
                ).execute()[0]
            ],
            iters=args.iters,
        )
        verify_join(rows, data["expect_join"], "SurrealDB join")
        out["join_agg"] = (ms, fmt_rate_rows(n_orders, ms))

        ms, topk = time_fn(
            lambda: db.query("SELECT VALUE amount FROM orders WHERE paid = true ORDER BY amount DESC LIMIT 10").execute()[0],
            iters=args.iters,
        )
        assert len(topk) == 10 and all(math.isclose(a, b, rel_tol=1e-9) for a, b in zip(topk, data["expect_topk"]))
        out["topk"] = (ms, fmt_rate_rows(n_orders, ms))

        rids = data["surreal_lookup_rids"]

        def pk_fn() -> float:
            acc = 0.0
            for rid in rids:
                acc += db.query("SELECT VALUE amount FROM ONLY $id", {"id": rid}).execute()[0]
            return acc

        ms, psum = time_fn(pk_fn, iters=max(1, min(3, args.iters)))
        assert math.isclose(psum, data["expect_pk_sum"], rel_tol=1e-9)
        out["pk_lookup"] = (ms, fmt_rate_ops(len(rids), ms))

        def np_e2e() -> float:
            vals = db.query("SELECT VALUE amount FROM orders").execute()[0]
            arr = np.asarray(vals, dtype=np.float64)
            return float(arr.sum())

        ms, nsum = time_fn(np_e2e, iters=args.iters)
        assert math.isclose(nsum, data["expect_total_amt"], rel_tol=1e-9)
        out["np_e2e"] = (ms, fmt_rate_rows(n_orders, ms))
    finally:
        db.close()

    return out


def format_table(rows: list[BenchRow], engines: list[str]) -> str:
    headers = ["Workload", *(f"{ENGINE_LABELS[e]} (ms)" for e in engines), "Vex Metric"]
    body: list[list[str]] = []
    for row in rows:
        cells = [row.benchmark]
        for e in engines:
            v = row.times_ms.get(e)
            cells.append(f"{v:.2f}" if v is not None else "-")
        cells.append(row.vex_metric)
        body.append(cells)

    widths = [max(len(h), *(len(r[i]) for r in body)) for i, h in enumerate(headers)]
    out = [
        "| " + " | ".join(headers[i].ljust(widths[i]) for i in range(len(headers))) + " |",
        "|-" + "-|-".join("-" * widths[i] for i in range(len(headers))) + "-|",
    ]
    for r in body:
        out.append(
            "| "
            + " | ".join(r[i].ljust(widths[i]) if i == 0 else r[i].rjust(widths[i]) for i in range(len(headers)))
            + " |"
        )
    return "\n".join(out)


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(description="In-memory 5-engine benchmark within <= 50-60 MB budget.")
    p.add_argument("--rows", type=int, default=50_000, help="Order rows (default: 50000)")
    p.add_argument("--users", type=int, default=None, help="User rows (default: rows // 5)")
    p.add_argument("--pk-lookups", type=int, default=500, help="Random PK lookups (default: 500)")
    p.add_argument("--iters", type=int, default=5, help="Timed iterations per query (default: 5)")
    p.add_argument("--workers", type=int, default=min(4, os.cpu_count() or 1), help="Worker threads")
    p.add_argument("--chunk-rows", type=int, default=4096, help="Vex chunk rows (default: 4096)")
    p.add_argument("--surreal-batch-size", type=int, default=2500, help="Rows per SurrealDB INSERT batch")
    p.add_argument("--max-mb", type=float, default=60.0, help="Hard raw dataset memory ceiling in MiB (default: 60)")
    p.add_argument(
        "--engines",
        type=str,
        default=",".join(ALL_ENGINES),
        help="Comma-separated engines from: vex,duckdb,polars,sqlite,surrealdb",
    )
    p.add_argument("--seed", type=int, default=42, help="Deterministic RNG seed")
    p.add_argument("--json", type=Path, default=None, help="Optional JSON results output path")
    return p.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    n_orders = args.rows
    n_users = max(100, args.users if args.users is not None else n_orders // 5)

    raw_mb = estimate_raw_mb(n_orders, n_users)
    if raw_mb > args.max_mb:
        raise SystemExit(
            f"Refusing --rows={n_orders:,} (~{raw_mb:.2f} MiB raw): exceeds --max-mb={args.max_mb:.1f} MiB "
            "(see benchmarks/BENCHMARK_BOUNDARIES.md)."
        )

    requested = [e.strip().lower() for e in args.engines.split(",") if e.strip()]
    unknown = [e for e in requested if e not in ALL_ENGINES]
    if unknown:
        raise SystemExit(f"Unknown engines: {unknown}. Choose from {ALL_ENGINES}.")

    avail: list[str] = []
    for e in requested:
        if e == "duckdb" and duckdb is None:
            print("[skip] duckdb not installed")
        elif e == "polars" and pl is None:
            print("[skip] polars not installed")
        elif e == "surrealdb" and Surreal is None:
            print("[skip] surrealdb not installed")
        else:
            avail.append(e)

    if not avail:
        raise SystemExit("No selected engines available to run.")

    data = build_datasets(n_orders, n_users, args.pk_lookups, args.seed, need_surreal=("surrealdb" in avail))

    runners: dict[str, Callable[[dict[str, Any], argparse.Namespace], dict[str, tuple[float, str]]]] = {
        "vex": bench_vex,
        "duckdb": bench_duckdb,
        "polars": bench_polars,
        "sqlite": bench_sqlite,
        "surrealdb": bench_surrealdb,
    }

    per_engine: dict[str, dict[str, tuple[float, str]]] = {}
    for eng in avail:
        per_engine[eng] = runners[eng](data, args)
        gc.collect()

    workloads = [
        ("ingest", f"1. Bulk Insert ({n_orders + n_users:,} rows)"),
        ("filter", f"2. Filter Scan (amount > 900.0)"),
        ("compound", "3. Compound Filter (3 preds)"),
        ("global_agg", "4. Global Multi-Agg (4 funcs)"),
        ("group_low", "5. Filtered Group-By (8 buckets)"),
        ("group_high", f"6. High-Card Group-By ({n_users:,} groups)"),
        ("join_agg", f"7. Join / Link + Agg ({n_orders:,} x {n_users:,})"),
        ("topk", "8. Top-K Filter + Sort ([:10])"),
        ("pk_lookup", f"9. PK Point Lookups ({args.pk_lookups:,} ops)"),
        ("np_e2e", f"10. Query -> NumPy + sum ({n_orders:,} f64)"),
        ("np_view", "11. Result -> NumPy View (0-copy)"),
    ]

    table_rows: list[BenchRow] = []
    for key, label in workloads:
        times = {e: (per_engine[e][key][0] if key in per_engine[e] else None) for e in avail}
        vex_metric = per_engine["vex"][key][1] if "vex" in per_engine and key in per_engine["vex"] else "-"
        table_rows.append(BenchRow(benchmark=label, times_ms=times, vex_metric=vex_metric))

    print(
        f"In-Memory 5-Engine Showdown | orders={n_orders:,} | users={n_users:,} | "
        f"raw~={raw_mb:.2f} MiB (cap {args.max_mb:.0f} MiB) | workers={args.workers} | iters={args.iters}"
    )
    print(
        f"Env: Python {platform.python_version()} | {platform.machine()} ({os.cpu_count()} CPUs) | "
        f"Vex SIMD={vex.simd_backend()} | Storage=100% In-Memory\n"
    )
    print(format_table(table_rows, avail))

    if args.json is not None:
        payload = {
            "meta": {
                "storage": "in-memory",
                "orders": n_orders,
                "users": n_users,
                "raw_mib_estimate": round(raw_mb, 3),
                "max_mb": args.max_mb,
                "pk_lookups": args.pk_lookups,
                "workers": args.workers,
                "iters": args.iters,
                "simd_backend": vex.simd_backend(),
                "python": platform.python_version(),
                "engines": avail,
            },
            "results": [asdict(r) for r in table_rows],
        }
        args.json.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
        print(f"\nWrote JSON results to {args.json}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
