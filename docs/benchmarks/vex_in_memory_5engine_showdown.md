# Vex In-Memory 5-Engine Showdown & Consolidated Suites

This document records the consolidated, strictly in-memory benchmark baseline comparing **Vex** (active V1 `vex._vex` CPython C11 extension with `AVX2` SIMD) against **DuckDB**, **Polars**, **SQLite3**, and **SurrealDB Embedded**, alongside single-core and 1-v-1 follow-up runs and a component-level breakdown of every Vex execution path observed in the numbers.

> [!NOTE]
> **Historical Pre-V2 Baseline:** These numbers and Sections 1–4.6 reflect the historical **V1 `vex._vex`** engine prior to V2 engine wiring (`-DVEX_V2_ENGINE=1`), and earlier `#L...` line anchors in Section 4 refer to that pre-V2 revision. Measured tables are preserved unmodified; see Section 4.7 and [aidocs/current_status.md](../../aidocs/current_status.md) for the completed V2 integration.

> [!CAUTION]
> All runs follow [docs/testing_policy.md](../testing_policy.md): **100% in-memory (`0` disk I/O)**, strict **`<= 50–60 MB` raw memory budget**, and **zero HDD-level benchmarks**.

---

## 1. Test Host, Runtime Versions & Fair Methodology

* **Host Hardware:** `x86_64`, `Intel(R) Core(TM) i5-10210U CPU @ 1.60GHz` (`4` cores / `8` logical CPUs), `7.5 GiB` RAM + `4.0 GiB` swap (`/` and `/tmp` sit on `sda` HDD `WDC WD10SPZX-24Z10`, so all runs here stay strictly in RAM).
* **Software Stack:**
  * **Python:** `3.14.7`
  * **Vex:** `2.0.0` Python package ([vex/](../../vex/)) running active V1 `vex._vex` extension (`vex.simd_backend() == "avx2"`, `workers=4` multi-core / `workers=1` single-core, `chunk_rows=4096`)
  * **DuckDB:** `2.0.0` (`:memory:`)
  * **Polars:** `2.1.0` (`DataFrame`)
  * **SQLite3:** `3.45.1` (`:memory:`, `PRAGMA temp_store = MEMORY`, `PRAGMA cache_size = -65536`, `PRAGMA synchronous = OFF`)
  * **SurrealDB Embedded:** `surrealdb-4.0.0` (`mem://`, `SCHEMAFULL`, `RecordID` links)
  * **NumPy:** `2.5.2`
* **Methodological Fairness Fixes Applied in [showdown_in_memory.py](../../benchmarks/showdown_in_memory.py):**
  1. **No DuckDB `.fetchall()` Tuple-Allocation Bias:** Large scan/filter/group results pull native columnar NumPy arrays via `.fetchnumpy()` instead of materializing tens of thousands of Python tuples, while SQLite uses its standard Python DB-API `.fetchall()`, Polars returns DataFrames, and Vex returns C-backed `Result` objects.
  2. **Symmetric NumPy Timing:** Workload #10 runs the full query + NumPy conversion + `.sum()` inside the timed loop for every engine; Workload #11 isolates pure zero-copy handoff (`col.np()` vs `Series.to_numpy(allow_copy=False)`) on an already-computed result outside the loop.
  3. **Realistic Ingestion & Cardinality:** Every engine ingests pre-built idiomatic inputs (`db.put()` dicts + `flush()` for Vex, `appender` for DuckDB, column arrays for Polars, `executemany` for SQLite, batched `INSERT ... RETURN NONE` for SurrealDB), and hash aggregation tests both low cardinality (`8` buckets) and high cardinality (`10,000` groups).
  4. **Sequential Peak-RSS Discipline & Ground-Truth Parity:** Engines run sequentially (`open -> ingest -> benchmark -> verify -> close -> gc.collect()`), enforcing `--max-mb 60.0` and asserting identical row counts, sums, min/max, group buckets, join revenues, Top-10 values, and PK sums across all 5 engines.

---

## 2. Primary Result: 5-Engine In-Memory Showdown

**Command executed:**
```bash
PYTHONPATH=. python3 benchmarks/showdown_in_memory.py --rows 50000 --iters 5
```

**Run config:** `orders=50,000 | users=10,000 | raw~=2.64 MiB (cap 60 MiB) | workers=4 | iters=5 | Storage=100% In-Memory`

| Workload | Vex (ms) | DuckDB (ms) | Polars (ms) | SQLite3 (ms) | SurrealDB (ms) | Vex Metric |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1. Bulk Insert (60,000 rows) | 61.64 | 104.07 | 10.24 | 59.96 | 3634.00 | 973.4 k/s |
| 2. Filter Scan (`amount > 900.0`) | 7.03 | 0.72 | 0.35 | 5.48 | 80.22 | 7.11 M/s |
| 3. Compound Filter (3 preds) | 7.76 | 0.76 | 0.31 | 3.30 | 23.94 | 6.44 M/s |
| 4. Global Multi-Agg (4 funcs) | 6.20 | 0.77 | 0.11 | 5.41 | 46.45 | 8.07 M/s |
| 5. Filtered Group-By (8 buckets) | **0.10** | 1.38 | 1.21 | 10.56 | 45.63 | **484.75 M/s** |
| 6. High-Card Group-By (10,000 groups) | 7.24 | 1.96 | 0.75 | 27.58 | 163.24 | 6.91 M/s |
| 7. Join / Link + Agg (`50,000 x 10,000`) | 16.94 | 4.27 | 2.58 | 26.07 | 400.56 | 2.95 M/s |
| 8. Top-K Filter + Sort (`[:10]`) | 23.10 | 0.87 | 1.37 | 3.41 | 65.92 | 2.16 M/s |
| 9. PK Point Lookups (500 ops) | 2.51 | 212.91 | 79.67 | 1.05 | 112.02 | 199.0 k ops/s |
| 10. Query -> NumPy + sum (50,000 `f64`) | 3.39 | 0.67 | 0.06 | 22.06 | 67.70 | 14.76 M/s |
| 11. Result -> NumPy View (0-copy) | **0.00** | - | **0.00** | - | - | **2.13 us (0-copy)** |

---

## 3. Consolidated Companion Suites (Multi-Core, Single-Core & SurrealDB)

### 3.1 Multi-Core Vex vs SQLite3 vs DuckDB ([bench_vs_sqlite.py](../../benchmarks/bench_vs_sqlite.py))

```bash
PYTHONPATH=. python3 benchmarks/bench_vs_sqlite.py --mode memory --rows 10000 --pk-lookups 500 --iters 3
```
`mode=memory | rows=10,000 | workers=4 | chunk_rows=4096 | iters=3`

| Benchmark | Vex (ms) | SQLite3 (ms) | DuckDB (ms) | Vex Throughput | vs SQLite3 | vs DuckDB |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1. Bulk Insert (12,000 rows) | 11.77 | 10.80 | 26.18 | 1,020k rows/s | 0.92x | 2.22x |
| 2. O(1) PK Lookups (500 ops) | 2.51 | 0.97 | 200.05 | 198.8k ops/s | 0.39x | 79.55x |
| 3. Filtered Group Agg (10,000 rows) | 0.03 | 1.79 | 0.96 | 312.2 M rows/s | 55.90x | 29.94x |
| 4. Hash Join + Agg (`10,000 x 2,000`) | 3.21 | 4.53 | 2.25 | 3.1 M rows/s | 1.41x | 0.70x |
| 5a. Query -> NumPy + sum (10,000 `f64`) | 0.54 | 4.41 | 0.40 | 18.5 M rows/s | 8.16x | 0.75x |
| 5b. Result -> NumPy Handoff (0-copy) | 0.00 | 0.40 | n/a | 1.2 us (0 B copied) | 345.44x | n/a |

### 3.2 Single-Core Vex vs SQLite3 vs DuckDB ([bench_single_core.py](../../benchmarks/bench_single_core.py))

```bash
PYTHONPATH=. python3 benchmarks/bench_single_core.py --mode memory --rows 10000 --pk-lookups 500 --pk-updates 100 --iters 3
```
`mode=memory | rows=10,000 | workers=1 | chunk_rows=4096 | iters=3`

| Single-Core Benchmark | Vex (ms) | SQLite3 (ms) | DuckDB (ms) | Vex Metric | vs SQLite3 | vs DuckDB |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1. Bulk Insert (12,000 rows) | 24.04 | 11.06 | 23.85 | 499k rows/s | 0.46x | 0.99x |
| 2. O(1) PK Lookups (500 ops) | 2.52 | 1.01 | 210.18 | 198.5k ops/s | 0.40x | 83.44x |
| 3. Branchless Filter Scan (>900.0) | 1.22 | 0.89 | 0.73 | 8.2 M rows/s | 0.73x | 0.60x |
| 4. Compound Range Filter (3 preds) | 1.27 | 0.61 | 0.62 | 7.8 M rows/s | 0.48x | 0.49x |
| 5. Multi-Agg (count, sum, min, max) | 0.83 | 1.05 | 0.87 | 12.1 M rows/s | 1.27x | 1.05x |
| 6. Filtered Group-By (8 buckets) | 0.03 | 1.81 | 1.24 | 359.9 M rows/s | 65.10x | 44.50x |
| 7. High-Card Group-By (2,000 groups) | 1.05 | 5.30 | 1.48 | 9.5 M rows/s | 5.03x | 1.40x |
| 8. Top-K Filter + Sort (`[:10]`) | 3.78 | 0.73 | 0.78 | 2.6 M rows/s | 0.19x | 0.21x |
| 9. Hash Join + Agg (`10,000 x 2,000`) | 2.53 | 4.78 | 2.29 | 3.9 M rows/s | 1.89x | 0.91x |
| 10. Query -> NumPy + sum (10,000 `f64`) | 0.57 | 4.84 | 0.34 | 17.5 M rows/s | 8.45x | 0.60x |
| 11. Result -> NumPy Handoff (0-copy) | 0.00 | 0.45 | n/a | 1.2 us (0 B copied) | 381.70x | n/a |
| 12. O(1) PK Updates (100 ops) | 2.27 | 0.21 | 44.34 | 44.1k ops/s | 0.09x | 19.54x |

### 3.3 Vex vs SurrealDB Embedded ([bench_vs_surrealdb.py](../../benchmarks/bench_vs_surrealdb.py))

```bash
PYTHONPATH=. python3 benchmarks/bench_vs_surrealdb.py --mode memory --rows 5000 --pk-lookups 200 --pk-updates 100 --iters 3
```
`mode=memory (RAM vs mem://) | orders=5,000 | workers=4 | iters=3`

| Benchmark | Vex (ms) | SurrealDB (ms) | Vex Metric | SurrealDB Metric | Vex Speedup |
| :--- | ---: | ---: | ---: | ---: | ---: |
| 1. Bulk Insert (6,000 rows) | 8.47 | 415.64 | 708.5k rows/s | 14.4k rows/s | 49.08x |
| 2. PK Point Lookups (200 ops) | 1.85 | 53.16 | 107.9k ops/s | 3.8k ops/s | 28.69x |
| 3. Filter Scan (`amount > 900.0`) | 0.42 | 9.85 | 11.89 M rows/s | 507.4k rows/s | 23.42x |
| 4. Compound Range Filter (3 preds) | 0.51 | 4.15 | 9.76 M rows/s | 1.20 M rows/s | 8.10x |
| 5. Multi-Agg (count, sum, min, max) | 0.74 | 5.54 | 6.73 M rows/s | 903.2k rows/s | 7.45x |
| 6. Filtered Group-By (8 buckets) | 0.14 | 5.74 | 36.65 M rows/s | 871.0k rows/s | 42.08x |
| 7. High-Card Group-By (1,000 groups) | 0.70 | 18.11 | 7.11 M rows/s | 276.1k rows/s | 25.75x |
| 8. Top-K Filter + Sort (`[:10]`) | 1.76 | 7.08 | 2.84 M rows/s | 706.2k rows/s | 4.03x |
| 9. Join / Link + Agg (`5,000 x 1,000`) | 1.29 | 36.11 | 3.89 M rows/s | 138.5k rows/s | 28.10x |
| 10. Query -> NumPy + sum (5,000 `f64`) | 0.26 | 7.97 | 18.92 M rows/s | 627.4k rows/s | 30.15x |
| 11. PK Point Updates (100 ops) | 2.39 | 31.17 | 41.9k ops/s | 3.2k ops/s | 13.07x |

---

## 4. Deep Dive: Every Vex Detail Behind These Numbers

### 4.1 Active Extension State (`vex._vex` V1 vs V2 C11 Engine in `src/`)

* **What executed here:** `vex/_vex.cpython-314-x86_64-linux-gnu.so` currently compiles the **V1 execution path** in [python/vex_py.c](../../python/vex_py.c).
* **Python initialization & knobs:** `py_vex_open()` ([python/vex_py.c](../../python/vex_py.c#L1706-L1755)) accepts `path=None` (`workers=4`, `chunk_rows=4096`, `max_readers=64`), parses `max_memory_bytes` without passing it to V1 `vx_db_open()`, and does not yet accept `work_mem_bytes` (raises `TypeError` if passed).
* **GIL release & concurrency gating:** Every engine call (`vex.open()`, `db.q()`, `db.put()`, `db.flush()`, `db.checkpoint()`, `db.tx()` commits, `db.close()`) drops the Python GIL via `Py_BEGIN_ALLOW_THREADS` / `Py_END_ALLOW_THREADS` inside an atomic `op_state` close gate (`vex_db_enter()` / `vex_db_leave()`), and uses PEP 489 multi-phase init with `Py_MOD_GIL_NOT_USED` and PEP 573 per-module state.
* **Package fix included in this baseline:** [vex/\_\_init\_\_.py](../../vex/__init__.py#L5-L27) and [vex/\_\_init\_\_.pyi](../../vex/__init__.pyi#L118-L120) now re-export `simd_backend()` directly from `vex._vex`.

### 4.2 Ingestion Path (`db.put()` -> SPSC Write Mesh -> Sharded PK Index)

* **How Workload #1 ran (`61.64 ms` / `973.4 k rows/s` on 60k rows; `11.77 ms` / `1,020k rows/s` on 12k rows):**
  * `py_db_put()` ([python/vex_py.c](../../python/vex_py.c#L700-L769)) bypasses VQL string formatting, lexing, and parsing completely: it iterates Python `dict` keys via `PyDict_Next`, converts Python scalars directly into typed `vx_val_t` structs, releases the GIL, and pushes binary `vx_put_msg_t` records into the per-thread SPSC write mesh (`vx_wmesh_t`).
  * `db.flush()` drains the write mesh in batches, packs 64-byte-aligned `4,096`-row columnar chunks (`vx_chunk_t`) with 16-byte Umbra-style German strings (`<= 12` bytes inline for `"AAPL"`/`"MSFT"`/`"IN"`/`"US"` — zero heap allocations per short string), updates chunk `min`/`max` zone maps, and inserts keys into the 128-way sharded Robin Hood primary-key hash map.
  * **Multi-core vs single-core delta:** `workers=4` ingested `12k` rows in `11.77 ms` (`1,020k rows/s`) vs `workers=1` in `24.04 ms` (`499k rows/s`) — showing ~`2x` batch-commit speedup over single-threaded flush while still indexing every PK upfront (unlike Polars `pl.DataFrame`, which ingested `60k` pre-aligned NumPy vectors in `10.24 ms` with no PK hash index).

### 4.3 Primary-Key Point Lookups & Updates (`try_pk_fast_path` + 128-Way Robin Hood PK Index)

* **How Workload #9 (`2.51 ms` for `500` ops = `199.0 k ops/s`) & Single-Core #12 (`2.27 ms` for `100` updates) work:**
  * Parameterized queries (`db.q("orders[$k] amount", k=k)`) bind `$k` straight into `vx_param_t` in C with zero string formatting and match V1 `try_pk_fast_path()`.
  * Rather than scanning chunks, Vex hashes `k` into one of `128` sharded Copy-On-Write Robin Hood hash tables (1-based PSL, backward-shift deletion, zero key sentinels so `0` and `UINT64_MAX` remain valid) and materializes only the matched scalar cell.
  * That is **85x faster than DuckDB** (`212.91 ms`), **32x faster than Polars** (`79.67 ms`), and **45x faster than SurrealDB** (`112.02 ms`). SQLite (`1.05 ms` lookup / `0.21 ms` update) retains lower per-call overhead for tight Python single-row loops because Vex currently re-parses the VQL query string on every `db.q()` invocation inside the 500-op loop (`~5 µs/call` including Python C-API entry, VQL parse, EBR epoch pin/unpin, and `Result` object allocation).

### 4.4 Morsel SIMD AVX2 Fast Path (`try_morsel_fast_path`)

* **Why Workload #5 (`0.10 ms` / `484.75 M rows/s` on 50k rows; `0.03 ms` / `359.9 M rows/s` single-core) beat every competitor by 12x–456x:**
  * `orders[amount > 500.0] by bucket { n: count(), s: sum(amount) } sort bucket` matches the exact V1 `try_morsel_fast_path()` pattern (single numeric predicate `col op lit` + 0 or 1 integer group key + `[count(), sum(col)]`).
  * Vex enters lock-free EBR MVCC (`vx_ebr_t`), evaluates `vx_zone_map_t` `min`/`max` chunk pruning in $O(1)$, and dispatches isolated `-mavx2` runtime SIMD kernels directly over 64-byte-aligned `chunk->cols` arrays across worker threads without copying or materializing any intermediate table.

### 4.5 Why General V1 Analytical Queries Trail DuckDB & Polars by 4x–26x

* **The `materialize_table()` bottleneck (Workloads #2, #3, #4, #6, #7, #8, #10):**
  * Inside V1 `vx_exec_program()`, **any** query outside `try_pk_fast_path()` and `try_morsel_fast_path()` falls back to V1 `materialize_table()` — copying all live rows across chunks into an intermediate working table (`vx_wtable_t`) before executing filters, multi-aggregates, high-cardinality hash groups, joins, sorts, or single-column projections.
  * **Impact on Workload #8 (`Top-K Filter + Sort`, `23.10 ms` vs DuckDB `0.87 ms`, Polars `1.37 ms`):** V1 filters via `materialize_table()`, runs a full sort over all ~`40,000` paid rows, and only then slices `[:10]`.
  * **Impact on Workload #2 & #3 (`7.03 ms` / `7.76 ms` vs Polars `0.35 ms` / `0.31 ms`):** Plain filter + projection (`orders[amount > 900.0] id, amount`) and 3-predicate compound filters do not hit V1 `try_morsel_fast_path()`, paying the full table materialization pass on every call.
  * **Impact on Workload #10 (`3.39 ms` vs Polars `0.06 ms`, DuckDB `0.67 ms`):** Although `col.np()` itself is zero-copy (`2.13 µs`), calling `db.q("orders amount")` copies the `50,000`-row `amount` column into a `vx_result_t` via `materialize_table()` first.

### 4.6 Zero-Copy PEP 3118 Export & Lifetime Pinning (Workload #11)

* **How `2.13 µs` (`0.00 ms`, `0 B` copied) works:**
  * `vex_colview_getbuffer()` ([python/vex_py.c](../../python/vex_py.c#L1225-L1248)) exposes read-only 1D C-contiguous `Py_buffer` views (`"q"`, `"Q"`, `"d"`, `"?"`) directly over 64-byte-aligned C result memory using precomputed immutable `shape`/`strides` arrays (race-free under free-threaded Python).
  * Each `Py_buffer` increments the reference chain `ColumnView -> Result -> vx_result_t*`, ensuring `arr` remains valid even if the caller runs `del res` or `db.close()` while a NumPy view is still held.

### 4.7 What Implemented V2 C11 Modules in `src/` Directly Address

Following the pre-V2 benchmark run recorded above, V2 [vx_exec.c](../../src/vx_exec.c), [vx_parser.c](../../src/vx_parser.c), and [python/vex_py.c](../../python/vex_py.c) (`-DVEX_V2_ENGINE=1`) wiring is now complete (see [aidocs/current_status.md](../../aidocs/current_status.md)). These V2 architectural changes in [src/](../../src/) directly address the V1 bottlenecks observed above:

* **Streaming 4,096-row push pipeline ([vx_pipeline.c](../../src/vx_pipeline.c), [vx_op_scan.c](../../src/vx_op_scan.c), [vx_op_filter.c](../../src/vx_op_filter.c), [vx_op_project.c](../../src/vx_op_project.c), [vx_op_slice.c](../../src/vx_op_slice.c)):** Replaces V1 `materialize_table()` with late-materialized `vx_batch_t` selection vectors (`vx_sel_t`) and `eager_cols` pushdown.
* **Bounded $O(N \log K)$ Top-K & spilling operators ([vx_sink_topk.c](../../src/vx_sink_topk.c), [vx_sink_hash_agg.c](../../src/vx_sink_hash_agg.c), [vx_grace_join.c](../../src/vx_grace_join.c), [vx_sink_sort.c](../../src/vx_sink_sort.c)):** Eliminates full sorting on `sort ... [:10]` and bounds operator memory under `work_mem_bytes`.
* **Cost optimizer & secondary indexes ([vx_plan.c](../../src/vx_plan.c), [vx_idx.c](../../src/vx_idx.c), [vx_art.c](../../src/vx_art.c)):** Fuses `Sort + Slice` into `TopK`, swaps inner-join build sides, adds NaN/`str4`/NULL-sound zone-map pruning, and supports immutable Hash + ART secondary indexes alongside out-of-core `.vx` `mmap` segments ([vx_seg.c](../../src/vx_seg.c), [vx_db.c](../../src/vx_db.c)) and Arrow C Stream export ([vex_arrow.c](../../python/vex_arrow.c)).

