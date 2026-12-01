import math
import os
from pathlib import Path
import shutil
import sys
import tempfile
import threading
import time

import numpy as np

# Ensure repo root is in path
sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), "..")))
import vex


def format_rate(rate):
    if rate >= 1e9:
        return f"{rate / 1e9:,.2f} B/s"
    if rate >= 1e6:
        return f"{rate / 1e6:,.2f} M/s"
    if rate >= 1e3:
        return f"{rate / 1e3:,.2f} k/s"
    return f"{rate:,.1f}/s"


def print_header(title):
    print("\n" + "=" * 78)
    print(f" {title.upper()}")
    print("=" * 78)


def benchmark_ingestion(n_rows=50_000):
    print_header(f"1. Vex V2 Ingestion Throughput ({n_rows:,} rows)")

    db = vex.open(None, wal_sync=False)
    db.q("table telemetry { id: u64 key, age: i64, score: f64, active: bool, symbol: str }")

    symbols = ["AAPL", "MSFT", "GOOG", "AMZN"]
    t_start = time.perf_counter()
    with db.tx() as tx:
        for i in range(n_rows):
            row = {
                "id": i + 1,
                "age": 20 + (i % 60),
                "score": (i * 1.5) % 1000.0,
                "active": (i % 2 == 0),
                "symbol": symbols[i % 4],
            }
            tx.put("telemetry", row)
    t_ingest = time.perf_counter() - t_start

    bytes_per_row = 33
    total_bytes = n_rows * bytes_per_row
    mb_sec = (total_bytes / (1024 * 1024)) / t_ingest
    rows_sec = n_rows / t_ingest

    print(f"  Rows Ingested:        {n_rows:,}")
    print("  Columns:              5 (id, age, score, active, symbol)")
    print(f"  Time Taken:           {t_ingest:.3f} s")
    print(f"  Ingestion Rate:       {format_rate(rows_sec)} rows/sec ({rows_sec:,.0f} rows/s)")
    print(f"  Effective Bandwidth:  {mb_sec:.2f} MB/sec")
    return db


def benchmark_queries(db, n_rows=50_000):
    print_header("2. V2 Analytical Query & SIMD Scan Throughput")

    queries = [
        ("Full Table Scan & Projection (2 cols)", "telemetry id, score", 20),
        ("Numeric Filter (score > 500.0)", "telemetry[score > 500.0] id, score", 20),
        ("Compound Filter (score > 500.0 and age > 40)", "telemetry[score > 500.0 and age > 40] id, score, age", 20),
        ("Global Aggregations (count, sum, min, max)", "telemetry { n: count(), total: sum(score), lo: min(score), hi: max(score) }", 50),
        ("Filter + Hash Group-By", "telemetry[score > 250.0] by symbol { n: count(), total_score: sum(score) }", 50),
    ]

    for label, query_str, iters in queries:
        _ = db.q(query_str)

        t0 = time.perf_counter()
        for _ in range(iters):
            _res = db.q(query_str)
        dt = time.perf_counter() - t0

        total_rows_scanned = n_rows * iters
        rows_per_sec = total_rows_scanned / dt
        latency_ms = (dt / iters) * 1000.0

        print(f"  * {label}:")
        print(f"      Query:        {query_str}")
        print(f"      Latency:      {latency_ms:.3f} ms / query")
        print(f"      Throughput:   {format_rate(rows_per_sec)} rows/sec")
        print(f"      Rows Scanned: {total_rows_scanned:,} rows across {iters} iters")
        print()


def benchmark_zerocopy_numpy(db):
    print_header("3. Zero-Copy Python Buffer Protocol & NumPy Vector Math")

    res = db.q("telemetry score")
    col = res["score"]

    t0 = time.perf_counter()
    iters = 50_000
    for _ in range(iters):
        _arr = col.np()
    dt = time.perf_counter() - t0
    latency_us = (dt / iters) * 1_000_000.0

    arr1 = col.np()
    arr2 = np.asarray(col)

    print("  Buffer Protocol Export:")
    print(f"    Export Latency:         {latency_us:.2f} us per call ({iters:,} iters)")
    print(f"    NumPy Array Shape:      {arr1.shape}, Dtype: {arr1.dtype}, Bytes: {arr1.nbytes:,}")
    print(f"    Buffer Zero-Copy Check: arr1.ctypes.data == arr2.ctypes.data ({arr1.ctypes.data == arr2.ctypes.data})")
    print(f"    Zero-copy write lock:   arr1.flags.writeable is {arr1.flags.writeable} (immutable)")

    n_math_iters = 500
    t0 = time.perf_counter()
    for _ in range(n_math_iters):
        _s = np.sum(arr1)
        _m = np.mean(arr1)
        _std = np.std(arr1)
    dt_math = time.perf_counter() - t0

    math_ops = len(arr1) * 3 * n_math_iters
    ops_per_sec = math_ops / dt_math
    print("  NumPy In-Memory Vector Compute (Sum, Mean, Std):")
    print(f"    Compute Latency:        {(dt_math / n_math_iters) * 1000.0:.3f} ms / pass")
    print(f"    Vector Math Rate:       {format_rate(ops_per_sec)} ops/sec")


def benchmark_gil_free_concurrency(db, n_rows=50_000):
    print_header("4. Multi-Threaded Read Concurrency (GIL-Free EBR)")

    query = "telemetry[score > 500.0] { cnt: count(), s: sum(score) }"

    for num_threads in (1, 2, 4, 8):
        queries_per_thread = 50
        total_queries = num_threads * queries_per_thread

        def worker():
            for _ in range(queries_per_thread):
                _ = db.q(query)

        t0 = time.perf_counter()
        threads = [threading.Thread(target=worker) for _ in range(num_threads)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        dt = time.perf_counter() - t0

        qps = total_queries / dt
        total_rows_scanned = total_queries * n_rows
        scan_rate = total_rows_scanned / dt

        print(
            f"  Threads: {num_threads:>2} | Duration: {dt:.3f}s | "
            f"QPS: {qps:>8,.1f} queries/s | Scan Rate: {format_rate(scan_rate)} rows/s"
        )


def benchmark_wal_persistence():
    print_header("5. V2 Directory WAL + Checkpoint Recovery Smoke Check (OS Page Cache)")

    tmpdir = tempfile.mkdtemp(prefix="vex_v2_bench_dir_")
    try:
        n_batches = 100
        batch_size = 100
        n_rows = n_batches * batch_size
        print(f"  Writing {n_rows:,} rows ({n_batches} batches of {batch_size}) to V2 directory...")
        t0 = time.perf_counter()
        with vex.open(tmpdir, wal_sync=False) as db:
            db.q("table events { id: u64 key, val: f64 }")
            for b in range(n_batches):
                items = ", ".join(
                    f"{{ id: {b * batch_size + i + 1}, val: {(b * batch_size + i + 1) * 1.5} }}"
                    for i in range(batch_size)
                )
                db.q(f"events += [{items}]")
        t_write = time.perf_counter() - t0
        dir_bytes = sum(p.stat().st_size for p in Path(tmpdir).rglob("*") if p.is_file())
        dir_mb = dir_bytes / (1024 * 1024)
        print(f"    WAL Write + Commit:   {t_write:.3f} s ({n_rows / t_write:,.0f} rows/s, {dir_mb:.2f} MB)")

        t0 = time.perf_counter()
        with vex.open(tmpdir, wal_sync=False) as db:
            res = db.q("events { total: sum(val), cnt: count() }")
            t_recovery = time.perf_counter() - t0
            cnt = res["cnt"][0]
            assert cnt == n_rows
            expected = sum((i + 1) * 1.5 for i in range(n_rows))
            assert math.isclose(res["total"][0], expected, rel_tol=1e-9)

        print(f"    Reopen & Recovery:    {t_recovery:.3f} s ({n_rows / t_recovery:,.0f} rows recovered/s)")
    finally:
        shutil.rmtree(tmpdir, ignore_errors=True)


if __name__ == "__main__":
    print("\n" + "#" * 78)
    print(f"  VEX V2.0 COLUMNAR DATABASE BENCHMARK SUITE (SIMD={vex.simd_backend()})")
    print("#" * 78)

    n_rows = 50_000
    db = benchmark_ingestion(n_rows=n_rows)
    try:
        benchmark_queries(db, n_rows=n_rows)
        benchmark_zerocopy_numpy(db)
        benchmark_gil_free_concurrency(db, n_rows=n_rows)
    finally:
        db.close()

    benchmark_wal_persistence()

    print("\n" + "#" * 78)
    print("  BENCHMARK COMPLETE")
    print("#" * 78 + "\n")
