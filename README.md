# Vex

**Vex** is a zero-dependency C11 out-of-core columnar database engine featuring numbered CRC32 WAL durability (`VXWL02`/`VXW2`), immutable `mmap` segments (`VXSEG02` `.vx`) with atomic `MANIFEST` + `.del` tombstones, companion Hash & ART secondary indexes (`.idx`), a 6-keyword Pythonic query language, optimistic ACID transactions (`vx_tx_t`), runtime AVX2/NEON/scalar SIMD dispatch, and first-class GIL-free CPython bindings (`vex._vex`) with zero-copy PEP 3118 and Arrow C Data/Stream export.

Unlike traditional databases that treat Python as a foreign scripting client—incurring serialization bottlenecks, coarse locking, or IPC latency—Vex compiles directly into CPython (`vex._vex`) with zero-copy NumPy/`memoryview` and Arrow C Stream exports, GIL-free execution across queries, ingestion, checkpoints, and transactions, and lock-free Epoch-Based Reclamation (EBR) MVCC so analytical readers never block on incoming writes.

## Features

* **Zero-Copy NumPy & Arrow Interop**: Exposes 64-byte-aligned C memory directly via PEP 3118 (`col.np()`, `memoryview(col)`) alongside Arrow C Schema, Stream, and Array capsules (`__arrow_c_schema__`, `__arrow_c_stream__`, `__arrow_c_array__`) for PyArrow, Polars, and DuckDB with safe `vx_owner_t` lifetime pinning.
* **GIL-Free & Free-Threaded Ready**: Releases the Python GIL across queries, `db.put()`, checkpoints, stats, and ACID transactions, with PEP 489 multi-phase init, PEP 573 per-module state, `Py_MOD_GIL_NOT_USED`, `Py_BEGIN_CRITICAL_SECTION` guards, PEP 561 type stubs (`vex/py.typed`, `vex/__init__.pyi`), and `cibuildwheel` v4 support for CPython `3.11`–`3.15` (including native `3.14t`/`3.15t` free-threaded wheels).
* **Out-of-Core Tiered Storage (`Hot RAM` + `Cold mmap`)**: Keeps active writes in 64B-aligned 4,096-row hot chunks and evicts sealed data under `max_memory_bytes` to zero-deserialization `VXSEG02` `.vx` segments with split-block Bloom filters, compact M15 encodings (`VX_ENC_DICT`, `VX_ENC_FOR_BP`, `VX_ENC_RLE`), and leveled background compaction with `SIGBUS`/SEH `mmap` guards (`src/vx_mmap_guard.c`).
* **Lock-Free EBR MVCC**: 1,024-slot thread-local Epoch-Based Reclamation (`vx_ebr_t`) publishes immutable COW catalogs atomically so analytical readers run lock-free without blocking or contending with commits or background flushes.
* **Vectorized Streaming Pipeline & Spilling Operators**: Volcano-push 4,096-row batches with late materialization (`VX_VEC_DEFERRED`), `TopK` fusion, bounded `ExternalSort`, 64-partition spilling `HashAgg`, spilling `GraceHashJoin` (bounded by `work_mem_bytes`), and 8 batch-at-a-time scalar built-ins (`len`, `lower`, `upper`, `startswith`, `contains`, `coalesce`, `abs`, `round`).
* **Vectorized SIMD Kernels**: Runtime CPUID+OSXSAVE AVX2 (`src/vx_simd_avx2.c`, isolated `-mavx2`), ARM64 NEON (`src/vx_simd_neon.c`), and portable scalar fallbacks accelerate numeric filters, 4B-prefix StringView filters, null checks, sums, and min/max reductions.
* **Arrow-Compatible German Strings**: 16-byte `vx_strview_t` inline strings `<= 12` bytes directly and store 4-byte prefixes + `vx_strpool_t` variadic buffer offsets for longer UTF-8 values.
* **Sound Zone-Map Pruning & Secondary Indexes**: Per-chunk `vx_zone_t` bounds skip unneeded 4,096-row blocks in $O(1)$ time with sound handling for `NULL`, IEEE `NaN`, and `str4` prefixes, paired with cost-based `.idx` Robin Hood hash and ART ordered range index access paths (`vx_plan.c`).
* **Pipelined Query Language**: Minimal keyword-first Pythonic syntax (`by`, `sort`, `del`, `table`, `index`, `unique`) supporting `[...]` filters/slicing/PK lookups, `|` pipe stages, `skip`/`take`, `desc`/`asc`, and compile-time safety guards.
* **O(1) Robin Hood Primary Keys**: 128-way sharded COW hot PK map (1-based PSL, zero key sentinels) + cold segment Bloom/Robin Hood indexes resolve 64-bit PK lookups (including `0` and `UINT64_MAX`) without scanning chunks.
* **Optimistic ACID Transactions**: `with db.tx():` provides snapshot isolation, Read-Your-Own-Writes (RYOW) staging, automatic TLS context routing for `db.q()`/`db.put()`, and atomic `VX_WAL_OP_TX_BATCH` commit/conflict detection (`VexConflictError`).
* **Numbered CRC32 WAL & Atomic Manifest**: `<dir>/LOCK` exclusive OS `flock`, rotating `VXWL02` `wal_*.log` (`VXW2` CRC32 frames) with torn-tail auto-healing, and atomic `VXMAN02` `MANIFEST` + versioned `VXDEL02` `.del` sidecars.
* **Interactive CLI/REPL & VQL Studio**: Zero-dependency `vex.cli` (`repl`, `stats`, `check`, `migrate`), Browser Studio (`make gui-web`), and Tkinter desktop GUI (`make gui`).
* **Zero External Runtime Dependencies**: Pure C11 core compiling to a self-contained CPython extension with zero daemons or network overhead.

## Quick Start

```python
import vex

# Open a directory-backed V2 database (pass path=None for a temporary auto-cleaned database)
with vex.open("./app_data", max_memory_bytes=64 * 1024 * 1024, wal_sync=True) as db:
    # 1. Define schemas (supports {...} or (...) syntax, plus foreign keys for auto-joins)
    db.q("table users  { id: u64 key, name: str, country: str, age: i64 }")
    db.q("table orders { id: u64 key, user_id: u64 -> users.id, amount: f64, paid: bool }")
    db.q("index orders(user_id)")

    # 2. Insert via VQL or parser-bypassing db.put(), or stage atomically in db.tx()
    db.q('users += [{ id: 1, name: "Aarav", country: "IN", age: 29 }, { id: 2, name: "Meera", country: "IN", age: 31 }]')
    with db.tx() as tx:
        tx.put("orders", {"id": 10, "user_id": 1, "amount": 250.5, "paid": True})
        tx.put("orders", {"id": 11, "user_id": 1, "amount": 149.5, "paid": True})

    # 3. Query top-to-bottom (GIL-free, parameterized, inline or `|` piped stages)
    res = db.q(
        'orders[paid, amount > $min] & users by users.country { n: count(), rev: sum(amount) } sort -rev [:10]',
        min=100.0,
    )
    print(res.to_dicts())     # [{'country': 'IN', 'n': 2, 'rev': 400.0}]

    # 4. Zero-copy NumPy / PEP 3118 or Arrow C Stream handoff
    rev_np = res["rev"].np()  # read-only view directly over 64B-aligned C memory

    # 5. Flush hot RAM chunks + dirty .del sidecars into immutable .vx segments & prune WALs
    db.checkpoint()
```

---

## VQL Studio & CLI

```bash
# Build V2 extension and start the Web Studio server (auto-opens browser)
make gui-web

# Or run directly with custom host/port flags (without auto-opening a tab)
PYTHONPATH=. python3 -m vex.web_studio --host 127.0.0.1 --port 8765 --no-browser

# Interactive CLI / REPL, storage telemetry, CRC scrub, or V1->V2 migration
python3 -m vex.cli repl ./app_data
python3 -m vex.cli stats ./app_data --json
python3 -m vex.cli check ./app_data
```

Launch the interactive Browser Studio (`http://127.0.0.1:8765/`) to write syntax-highlighted VQL, inspect live engine metrics and storage state, and browse the built-in language reference:

**Stopping the server:** Press `Ctrl+C` (`SIGINT`) in the terminal running the server to trigger a clean shutdown (`srv.server_close()` closes the active database session and releases the port). If running in the background, stop it with `pkill -f vex.web_studio`. *(For the desktop UI, run `make gui` / [python/vex_gui.py](python/vex_gui.py).)*

![Vex VQL Studio showing VQL editor, live engine metrics, WAL hex inspector, and query output](images/Vex%20studio.png)

![Built-in Vex Query Language Reference inside VQL Studio](images/vex%20studio%20docs.png)

---

## The 6-Keyword Query Language

Start with a table name, filter/slice/lookup with `[...]` or `|` pipes, pick columns or expressions, aggregate with `by ... {...}`, and flow left-to-right.

**Core statement keywords:** `by`, `sort`, `del`, `table`, `index`, `unique` *(plus expression/clause modifiers `and`/`&&`, `or`/`||`, `not`/`!`, `in`, `is`, `as`, `asc`, `desc`, `skip`, `offset`, `take`, `limit`, `key`, `true`, `false`, `null`, and meta commands `tables`, `schema`)*.

| Operation | Vex Syntax | Notes |
| --- | --- | --- |
| **Full scan** | `users` | All live rows & columns |
| **Select & alias** | `orders id, total: price * qty` | Also supports `expr as total` & 8 built-ins |
| **O(1) PK lookup** | `users[42] name, age` | Hot Robin Hood map + Cold Bloom/RH index |
| **Filter (inline / piped)** | `users[age >= $min, country == "IN"]` or `users \| age >= $min` | Comma inside `[...]` means `and` |
| **Slice / limit** | `users[:10]` / `users skip 20 take 10` | Python slice or `skip`/`take`/`offset`/`limit` |
| **Sort** | `users sort -age, name` or `users sort age desc, name asc` | Fuses with slice into bounded Top-K |
| **Inner / Left / Full join** | `orders & users` / `orders + users(user_id)` / `orders ++ users(user_id == id)` | Auto-joins via declared `->` FK |
| **Distinct / Aggregate** | `users by country` / `orders by country { n: count(), rev: sum(amount) } [rev > 5000]` | `count`, `sum`, `avg`, `min`, `max` |
| **Multi-step bind** | `vips = orders[amount > 500]` followed by `vips sort -amount [:5]` | Replaces nested subqueries |
| **Insert / Upsert** | `users += { id: 1, name: "A" }` / `users \|= { id: 1, age: 30 }` | Single dict or `[...]` batch |
| **Update / Delete** | `users[42] = { age: 31 }` / `del users[age < 18]` | Also `users[42] -=` or piped `\| del` / `\| col = val` |
| **DDL & Indexes** | `table t { id: u64 key, uid: u64 -> users.id }` / `index t(uid)` / `unique t(name)` | `table t (...)` and `index(t.c)` also valid |
| **Explain & Meta** | `? users[age > 25] name` / `tables` / `schema users` | Populates `res.explain` with physical plan |

**Built-in safety guards:**

* `del users` and `users = {...}` are **syntax errors**—full-table mutations require explicit `[:]` (`del users[:]`).
* Auto-joins (`a + b` without `(lcol == rcol)`) require a declared foreign key to prevent accidental Cartesian explosions.

---

## Python-Native Features

Vex compiles straight into CPython (`vex._vex`) with direct C-API and Arrow integration (see [docs/python_nativeness.md](docs/python_nativeness.md) for details):

* **In-Process CPython C-API Extension (`vex._vex`):** Built via [setup.py](setup.py) against V2 `src/` (`-DVEX_V2_ENGINE=1`) with `os.PathLike` support (`PyUnicode_FSConverter`).
* **PEP 3118 Zero-Copy Buffers (`ColumnView`):** Numeric (`i64` `"q"`, `u64` `"Q"`, `f64` `"d"`) and `bool` (`"?"`) columns expose read-only 1D C-contiguous `Py_buffer` views directly over `vx_result_get_contiguous_col` (`memoryview(col)`, `col.np()`, zero-copy when `nbatches <= 1`, lazy contiguous stitch when `nbatches > 1`). Strings export via `.to_list()` or Arrow StringView.
* **Arrow C Data & C Stream Interop ([python/vex_arrow.c](python/vex_arrow.c)):** `Result.__arrow_c_schema__()`, `Result.__arrow_c_stream__()`, and `ColumnView.__arrow_c_array__()` stream multi-batch results (including native 16B Arrow StringView `"vz"`) directly into PyArrow, Polars, and DuckDB without Python row loops or intermediate copying.
* **Atomic Ownership Lifetime Pinning:** Python objects (`ColumnView`, `Result`) and exported Arrow capsules retain C `vx_owner_t` references (`vx_result_t*`, backing `vx_vec_t` arenas, chunks, and mmap'd `.vx` segments), so exported views remain valid even after `del res` or `db.close()`.
* **GIL-Free Concurrency & Close Gate:** Releases the GIL (`Py_BEGIN_ALLOW_THREADS`) across `vex.open()`, `db.q()`, `db.put()`, `db.checkpoint()`, `db.stats()`, `Transaction.commit()`/`rollback()`, `db.close()`, and `_verify_all_segments_crc()`. An atomic `op_state` gate drains in-flight calls cleanly during `close()`.
* **Free-Threaded & Cross-Platform Packaging ([pyproject.toml](pyproject.toml), [.github/workflows/release.yml](.github/workflows/release.yml)):** Implements PEP 489 multi-phase init (`Py_mod_exec`), PEP 573 per-module state (`VexModState`), `Py_MOD_PER_INTERPRETER_GIL_SUPPORTED`, `Py_MOD_GIL_NOT_USED`, and `Py_BEGIN_CRITICAL_SECTION` guards, with `cibuildwheel` v4 configured for Python `3.11`–`3.15` (including native `cp314t`/`cp315t`), Windows AMD64 (`delvewheel` + Win32 SEH), and PyPI OIDC Trusted Publishing.
* **Parser-Bypassing `db.put()` & Parameter Unpacking (`$param`):** `db.put()` unpacks Python dict items via `PyDict_Next` into `vx_val_t` structs and calls `vx_db_put_row()` directly without lexing/parsing; `db.q(..., **params)` binds `$name` directly from Python scalars without string formatting.
* **PEP 561 Typing & Stdlib Tooling:** Ships [vex/py.typed](vex/py.typed) and [vex/\_\_init\_\_.pyi](vex/__init__.pyi) for `mypy`/`pyright` and IDE autocomplete.

---

## Python API Reference (`vex._vex` V2.0)

* `vex.open(path=None, *, max_memory_bytes=0, work_mem_bytes=..., wal_sync=True, ...)` — Opens or creates a directory-backed V2 database (`path=None` creates a private temp directory cleaned on close; rejects existing regular non-directory files; accepts legacy V1 kwargs cleanly for compatibility with `fsync` mapping to `wal_sync`).
* `vex.simd_backend() -> str` — Returns the active runtime SIMD backend (`"avx2"`, `"neon"`, or `"scalar"`).
* `db.q(query, sync=..., **params) -> Result` — Executes 1..N VQL statements with the GIL released; binds `$name` parameters safely. Automatically joins the active thread's `with db.tx():` transaction if open.
* `db.put(table, row_dict, upsert=True, sync=...)` — Bypasses the VQL parser and writes (or stages in active `tx`) structured Python dicts via `vx_db_put_row()`.
* `db.tx() -> Transaction` — Optimistic multi-statement ACID transaction (`tx.q`, `tx.put`, `tx.commit`, `tx.rollback`, context manager); raises `VexConflictError` on concurrent write-set conflict.
* `db.checkpoint()` — Flushes hot RAM chunks and dirty `.del` overlays into `.vx`/`.del` files, commits `MANIFEST`, and prunes sealed WAL segments.
* `db.stats() -> dict` — Returns `hot_bytes`, `max_memory_bytes`, `lsn`, `checkpoint_lsn`, `manifest_gen`, `n_tables`, `n_hot_chunks`, `n_cold_segments`, `n_l0_segments`, `n_sealed_wals`, `avg_tombstone_ratio`, `flusher_last_err`, and `compactor_last_err`.
* `db.close()` / `db.flush()` — Closes the DB safely after draining active calls (`flush()` is retained as a no-op compatibility method).
* `Result`: `len(res)`, `res.columns`, `res.dtypes`, `res.nbatches`, `res.nrows`, `res.ncols`, `res["col"] -> ColumnView`, `res[idx] -> tuple`, `iter(res)`, `res.to_dicts()`, `res.rows()`, `res.dicts()`, `res.explain`, `res.__arrow_c_schema__()`, `res.__arrow_c_stream__()`.
* `ColumnView`: `col.name`, `col.dtype`, `col.has_nulls`, `len(col)`, `col[idx]`, `iter(col)`, `memoryview(col)`, `col.np()`, `col.to_list()`, `col.__arrow_c_array__()`.

---

## Architecture & V2.0 Implementation Status

All V2 C11 milestones (**M11–M18**) and Python extension/CI wiring are implemented in the unified `src/` + `vex._vex` build:

* **V2.0 Core & Storage ([docs/architecture.md](docs/architecture.md)):** Chained-slab `vx_arena_t`, 16B Arrow StringView `vx_strview_t` + `vx_strpool_t`, refcounted `vx_owner_t`, runtime `vx_simd_ops_t` (AVX2/NEON/scalar), 4,096-row streaming push pipeline (`Scan`, `Filter`, `Project`, `Slice`, `HashJoin`, `TopK`, `ExternalSort`, spilling `HashAgg` & `GraceHashJoin`), `VXSEG02` `.vx` segments + `VXMAN02` `MANIFEST` + `VXDEL02` `.del` + `<dir>/LOCK` + rotating `VXWL02` `wal_*.log`, background flusher & leveled compactor, `SIGBUS`/SEH `mmap` guards, OCC `VX_WAL_OP_TX_BATCH` transactions, M15 cold encodings (`DICT`/`FOR_BP`/`RLE`), M16 `.idx` Hash & ART secondary indexes, and `plan_arena` cost optimizer.
* **Status & Known Caveats:** See [docs/v2-engine/README.md](docs/v2-engine/README.md) and [aidocs/current_status.md](aidocs/current_status.md) for the verified C/sanitizer/Python matrix and remaining legacy test/fuzzer caveats.

---

## Benchmarks (Vex V2.0)

In-memory (`wal_sync=False`, `AVX2`) head-to-head runs on `50,000` orders / `10,000` users (`~2.64 MiB`, `iters=5`, [showdown_in_memory.py](benchmarks/showdown_in_memory.py)) against **DuckDB 2.0.0**, **Polars 2.1.0**, **SQLite3 3.45.1**, **SurrealDB 4.0.0**, and the **Vex V1 baseline**:

| Workload (`50k` orders / `10k` users) | Vex V2 (ms) | V1 Baseline (ms) | DuckDB (ms) | Polars (ms) | SQLite3 (ms) | SurrealDB (ms) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **Filter Scan** (`amount > 900.0`) | **0.26** | 7.03 *(27x)* | 0.86 | 0.88 | 5.68 | 95.76 |
| **Compound Filter** (`3` preds) | **0.14** | 7.76 *(55x)* | 1.12 | 0.40 | 3.22 | 18.60 |
| **Filtered Group-By** (`8` buckets) | **0.93** | 0.10 | 1.96 | 1.49 | 11.09 | 49.42 |
| **Join + Agg** (`50k x 10k`) | **3.16** | 16.94 *(5.4x)* | 6.00 | 3.54 | 34.22 | 450.83 |
| **Top-K Filter + Sort** (`[:10]`) | **1.01** | 23.10 *(22.9x)* | 1.17 | 1.65 | 4.25 | 68.24 |
| **Query -> NumPy + sum** (`50k f64`) | **0.06** | 3.39 *(56.5x)* | 0.57 | **0.06** | 24.07 | 71.06 |
| **Result -> NumPy View** (`0-copy`) | **1.23 us** | 2.13 us | — | 0.00 ms | — | — |
| **PK Lookups** (`500` ops) | 4.72 | 2.51 | 243.48 | 93.21 | **1.15** | 148.82 |
| **Bulk Insert** (`60k` rows) | 680.90 | 61.64 | 145.75 | 329.52 *(Run 2: 9.14)* | 60.12 | 4001.70 |

* In single-core `10,000`-row runs ([bench_single_core.py](benchmarks/bench_single_core.py)), Vex V2 outperformed both **SQLite3** and **DuckDB** on every analytical workload (`#3–#10`).
* See **[docs/benchmarks/vex_v2_showdown_and_v1_comparison.md](docs/benchmarks/vex_v2_showdown_and_v1_comparison.md)** for Run 1 & Run 2 numbers, companion suites, GIL-free scaling (`1..8` threads), and C11 `libvex.a` results, and **[benchmarks/](benchmarks/)** to reproduce locally (all bounded `<= 50–60 MB` per [docs/testing_policy.md](docs/testing_policy.md)).

---

## Build, Sanitize & Test

See [aidocs/build_and_test.md](aidocs/build_and_test.md) for sanitizer options, `setarch -R` TSan execution, and details *(all tests strictly obey the $\le 50\text{ MB}$ policy in [docs/testing_policy.md](docs/testing_policy.md))*.

```bash
# Build C library and run full core, sanitizer, SIMD parity, and 24 V2 C suites
make lib
make -j4 check
make -j4 check-v2

# Build CPython vex._vex (-DVEX_V2_ENGINE=1) and run V2 Python test suites
make build-py
make check-py

# Build sdist and wheel artifacts (override PYTHON=/path/to/python if needed)
make wheel
```

---

## Documentation Index

* **[docs/index.md](docs/index.md)** — Overview & documentation sitemap
* **[docs/benchmarks/vex_v2_showdown_and_v1_comparison.md](docs/benchmarks/vex_v2_showdown_and_v1_comparison.md)** — V2 head-to-head benchmarks vs DuckDB, Polars, SQLite3 & SurrealDB (+ V1 comparison)
* **[docs/architecture.md](docs/architecture.md)** — V2 engine storage, EBR/OCC, planner, streaming pipeline, SIMD & WAL architecture
* **[docs/query_language.md](docs/query_language.md)** — VQL syntax, joins, aggregations, indexes, built-ins, safety guards & explain plans
* **[docs/python_nativeness.md](docs/python_nativeness.md)** — CPython C-API, PEP 3118, Arrow C Data/Stream, free-threading & ownership pinning
* **[docs/v2-engine/README.md](docs/v2-engine/README.md)** — V2 engine architecture tracker, deliverables & changelog
* **[aidocs/README.md](aidocs/README.md)** — Concise developer/agent guide, module map, build commands & current status

## License

This project is licensed under the MIT License - see the [LICENSE](LICENSE) file for details.
