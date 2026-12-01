# Vex V2 Engine Architecture & Implementation Tracker

This document tracks the design, implementation, and verification progress for the **Vex V2 Engine** across Milestones **M11 through M18**, based on the formal specification in [docs/v2/1-docs](../v2/1-docs).

---

## 1. Executive Summary & V2 Vision

Vex V1.0 (M10) delivered a zero-dependency columnar in-memory database engine with CRC32 WAL durability, atomic `.snap` checkpoints, and zero-copy Python buffer interop.

The **V2 Engine** evolves Vex into an out-of-core, transaction-safe, streaming analytical engine capable of:
* **Zero-Deserialization `mmap` Engine**: Cold starts via immutable `.vx` binary segments (`VXSEG02`) and an atomic `MANIFEST` protocol (`VXW2` numbered WAL segments + `<dir>/LOCK`).
* **Bounded Memory Execution**: Two-tier Hot RAM / Cold `mmap` storage bounded by `max_memory_bytes`, with leveled compaction and out-of-core spilling operators (`work_mem`).
* **Vectorized 4,096-Row Streaming Pipeline**: Streaming `vx_batch_t` operators with late materialization and runtime-dispatched AVX2/NEON/scalar SIMD acceleration.
* **Arrow `StringView` ABI Parity**: Zero-copy 16-byte Arrow `StringView` compatibility, Arrow C Data Interface (`__arrow_c_stream__`), and free-threaded Python `3.14t`/`3.15t` packaging.
* **Multi-Statement ACID Transactions**: Snapshot isolation (`with db.tx():`) and framed atomic WAL batches (`VX_WAL_OP_TX_BATCH`).

---

## 2. Dependency Graph & Critical Path

```text
V1.0 Baseline (M10)
       │
       ▼
   [ M11 ] Chained Arenas, StringView ABI & Refcounted Lifetimes
       │
       ▼
   [ M12 ] 4,096-Row Vectorized Push Pipeline, Full SIMD & Built-ins
       │
       ▼
   [ M13 ] Immutable .vx Format, MANIFEST, mmap Cold Start & Tiered PK
       │
       ▼
   [ M14 ] Hot/Cold Eviction, max_memory_bytes & Leveled Compaction
       │
       ├──────────────────────────────────────────┐
       ▼                                          ▼
   [ M15 ] Cold Encodings &                   [ M16 ] Physical Secondary Indexes
           Spilling Join/Sort/Top-K                   (Hash + ART) & Cost Planner
       │                                          │
       │                                          ▼
       │                                      [ M17 ] Multi-Statement ACID TXs
       │                                              & Framed Atomic WAL
       │                                          │
       └────────────────────┬─────────────────────┘
                            ▼
   [ M18 ] Arrow C Stream, Free-Threaded Python (3.14t/3.15t) & Packaging
```

---

## 3. Milestone Tracking Matrix

| Milestone | Status | Primary Track | Depends On | Blocks | Core Unlock |
| :--- | :---: | :--- | :--- | :--- | :--- |
| **M11** | 🟢 `Completed` | Foundation | M10 (Baseline) | M12–M18 | Chained arenas (`vx_arena.c`), `StringView` ABI (`vx_str.c`), refcounted chunk/delmap lifetimes (`vx_owner.h`, `vx_delmap.c`), Python `ColumnView` V2 owner pinning |
| **M12** | 🟢 `Completed` | Core Engine | M11 | M13, M15, M16 | Streaming `vx_batch_t` pipeline, SIMD (`vx_simd.c`/`vx_simd_avx2.c`/`vx_simd_neon.c`), `Slice`, `HashAgg`, built-ins, V2 `vx_exec.c`/`vx_parser.c` lowering (`vx_exec.h`) |
| **M13** | 🟢 `Completed` | Storage | M11, M12 | M14, M16, M17 | Immutable `.vx` format, atomic `MANIFEST`, `<dir>/LOCK` + numbered WAL (`vx_wal.h/.c`), central `vx_db.h/.c` coordinator (`vx_db_open_ex`) |
| **M14** | 🟢 `Completed` | Runtime | M13 | M15, M16 | RAM bounded by `max_memory_bytes`, background flusher, leveled compaction, `vx_mmap_guard.h/.c` `SIGBUS`/SEH guard |
| **M15** | 🟢 `Completed` | Execution/Storage | M12, M14 | M18 | Cold encodings (Dict, FoR+Bitpack, RLE), Grace Hash Join (`vx_grace_join.h/.c`), spilling `HashAgg`, `TopK`, External k-way Sort |
| **M16** | 🟢 `Completed` | Query/Index | M12, M13, M14 | M17 | Immutable Robin Hood Hash & ART `.idx` (`vx_idx.h/.c`, `vx_art.c`), companion `.idx` retirement (`vx_db.c`), cost optimizer & `?` explain (`vx_plan.h/.c`) |
| **M17** | 🟢 `Completed` | Transactions | M13, M16 | M18 | Atomic `vx_tx` RYOW/rebase/OCC, framed atomic WAL batches (`vx_wal.c`, `vx_db.c`), Python `Transaction` & TLS `with db.tx():` |
| **M18** | 🟢 `Completed` | Ecosystem | M11, M15, M17 | — | Packaging (`pyproject.toml`, `.github/workflows/ci.yml`, `.github/workflows/release.yml`, `setup.py`), `src/vx_crc32.c`, `python/vex_arrow.c`, `python/vex_py.c` (`-DVEX_V2_ENGINE=1`), V2 `Makefile` (`docs/v2/39`), `tests/test_simd_parity.c`, `tests/test_core.py` |

*Status Legend:*
* ⚪ `Pending` — Not yet started
* 🟡 `In Progress` — Partial implementation
* 🟢 `Completed` — Implemented and verified locally on Linux (`x86_64`); CI matrix handles Win32/macOS/`3.14t`/`3.15t`

---

## 4. Milestone Specifications & Deliverables Checklist

### Milestone M11: Memory Hardening, StringView ABI & Refcounted Ownership
- [x] **Modules**: `src/vx_owner.h`, `src/vx_arena.c`, `src/vx_str.c`, `src/vx_chunk.h`, `src/vx_delmap.c`, `src/vx_ebr.h`, `src/vx_ebr.c`, `src/vx_alloc.h`, `python/vex_py.c`
- [x] **Deliverables**:
  - [x] Converted `vx_arena_t` (`src/vx_arena.c`) into a growable chained-slab allocator with `bytes_limit` caps and `vx_alloc.h` OOM injection support.
  - [x] Unified 16-byte Arrow `StringView`-compatible layout (`src/vx_str.h`, `src/vx_str.c`) with `vx_strpool_t` and refcounted `vx_strbuf_t` (`<= 12` bytes inlined).
  - [x] Atomic intrusive reference counting (`vx_owner_t`) across chunks, delmaps, string buffers, arenas, segments, catalogs, and indexes.
  - [x] Wired Python `Result` (`vx_result_t` via `vx_owner_t`) and `ColumnView` (`vx_result_get_contiguous_col`, `vec.owner`, `&res->hdr` aux pinning) in `python/vex_py.c`.

---

### Milestone M12: Vectorized 4,096-Row Push Pipeline, Full SIMD & Scalar Built-ins
- [x] **Modules**: `src/vx_batch.c`, `src/vx_batch_compact.c`, `src/vx_pipeline.c`, `src/vx_op_scan.c`, `src/vx_op_filter.c`, `src/vx_op_project.c`, `src/vx_op_slice.c`, `src/vx_op_hj_probe.c`, `src/vx_sink_result.c`, `src/vx_sink_hj_build.c`, `src/vx_sink_topk.c`, `src/vx_sink_sort.c`, `src/vx_simd.c`, `src/vx_simd_avx2.c`, `src/vx_simd_neon.c`, `src/vx_builtin.c`, `src/vx_lexer.c`, `src/vx_parser.c`, `src/vx_exec.c`
- [x] **Streaming Operators, SIMD Kernels & V2 Lowering**:
  - [x] Streaming 4,096-row `vx_batch_t` operators (`Scan`, `Filter`, `Project`, `Slice`, `HashJoinProbe`, `HashJoinBuild`, `HashAggSink`/`HashAggScan`, `TopKSink`/`TopKScan`, `ExternalSortSink`, `ResultCollector`) with late materialization (including `VX_SINK_RESULT` deferred-column materialization via `vx_result_cfg_t.table_col_ids`).
  - [x] V2 `vx_simd_ops_t` vtable dispatch (`src/vx_simd.c`, `src/vx_simd_avx2.c`, `src/vx_simd_neon.c`), cross-ISA parity harness (`tests/test_simd_parity.c`), and 8 scalar built-ins (`src/vx_builtin.c`).
  - [x] Replaced legacy V1 executor and wired full V2 parser/binder/lowering (`vx_parser_parse_and_bind`, `vx_db_query`, `vx_db_put_row`, `vx_exec_apply_cow_mutation`, root `required_cols`, unified piped/unpiped stage disambiguation).

---

### Milestone M13: Immutable `.vx` Segment Format, `MANIFEST` & Zero-Deserialization `mmap` Engine
- [x] **Modules**: `src/vx_seg_fmt.h`, `src/vx_seg.h`, `src/vx_seg.c`, `src/vx_manifest_fmt.h`, `src/vx_manifest.h`, `src/vx_manifest.c`, `src/vx_wal.h`, `src/vx_wal.c`, `src/vx_rhmap.h`, `src/vx_rhmap.c`, `src/vx_db.h`, `src/vx_db.c`
- [x] **Deliverables**:
  - [x] Immutable `.vx` (`VXSEG02`) segment reader/writer, embedded split-block Bloom filter + Robin Hood PK index, full-file CRC32.
  - [x] Atomic `MANIFEST` protocol (`MANIFEST.tmp` -> `fdatasync` -> `rename` -> dir `fsync`) and versioned `.del` sidecars (`seg_<id>_g<gen>.del`).
  - [x] Dedicated `<dir>/LOCK`, numbered `VXW2` WAL segment rotation (`wal_000001.log`, ...) with torn-tail healing (`src/vx_wal.c`), and central EBR-protected catalog coordinator with `vx_db_open_ex()` and tiered Hot+Cold PK lookups (`src/vx_db.c`, `src/vx_rhmap.c`).

---

### Milestone M14: Two-Tier Hot/Cold Eviction, `max_memory_bytes` & Background Leveled Compaction
- [x] **Modules**: `src/vx_bg.h`, `src/vx_flusher.c`, `src/vx_compact.c`, `src/vx_mmap_guard.h`, `src/vx_mmap_guard.c`, `src/vx_db.c`, `src/vx_ebr.h`, `src/vx_ebr.c`
- [x] **Deliverables**:
  - [x] Real-time Hot RAM accounting, `max_memory_bytes` backpressure (`VX_ERR_MEMLIM`), background `.vx` segment flusher, leveled compaction with concurrent delete catch-up and deferred `munmap` + `unlink` via `vx_owner_t`.
  - [x] Thread-local `sigsetjmp` / Win32 SEH fault guard around `mmap` page reads (`src/vx_mmap_guard.h`, `src/vx_mmap_guard.c`).

---

### Milestone M15: Columnar Encodings & Out-of-Core Spilling Operators
- [x] **Modules**: `src/vx_enc.h`, `src/vx_enc.c`, `src/vx_grace_join.h`, `src/vx_grace_join.c`, `src/vx_hash_agg.h`, `src/vx_sink_hash_agg.c`, `src/vx_src_hash_agg.c`, `src/vx_sink_topk.c`, `src/vx_sink_sort.c`
- [x] **Deliverables**:
  - [x] Cold page encodings: Dictionary (`VX_ENC_DICT` with filter predicate pushdown), Frame-of-Reference + Bitpacking (`VX_ENC_FOR_BP`), and Run-Length Encoding (`VX_ENC_RLE`).
  - [x] `work_mem`-bounded spilling operators: 64-partition Grace Hash Join (`vx_grace_join.c`), spilling `HashAggSink` + `HashAggScan` (`vx_hash_agg.h`, `vx_sink_hash_agg.c`, `vx_src_hash_agg.c`), `TopK` heap (`vx_sink_topk.c`), and external k-way merge sort (`vx_sink_sort.c`).

---

### Milestone M16: Physical Secondary Indexes (Hash + ART) & Cost Optimizer
- [x] **Modules**: `src/vx_art_fmt.h`, `src/vx_art.c`, `src/vx_idx.h`, `src/vx_idx.c`, `src/vx_plan.h`, `src/vx_plan.c`, `src/vx_manifest.c`, `src/vx_db.c`
- [x] **Deliverables**:
  - [x] Immutable Robin Hood Hash `.idx` (`vx_hash_meta_t`, `vx_hash_slot_t`, shared `vx_art_leaf_t` inline/posting-list layout, `VX_ERR_UNIQUE`, full CRC32, lock-free `vx_idx_lookup_eq()`), M15-encoding-aware `vx_idx_build_from_seg()`, and SQL `NULL` / IEEE `NaN` exclusion.
  - [x] Immutable ART `.idx` (`vx_art.c`) delegating header/CRC/bounds validation to `vx_idx_open()`, companion `.idx` orphan sweeping (`vx_manifest.c`), and `unlink_on_destroy` marking on compacted cold entries (`vx_db.c`).
  - [x] Arena-owned non-destructive query optimizer (`src/vx_plan.h`, `src/vx_plan.c`): constant folding, NaN/str4/NULL-sound zone-map pruning, predicate & projection pushdown with `eager_cols` split, cost-based `PKLookup`/`HashIdxScan`/`ARTScan`/`TableScan`/`EmptyScan` selection (`disable_indexes` oracle toggle), Top-K fusion, inner join build swapping, `GraceHashJoin` detection, and box-drawing `?` explain formatter.

---

### Milestone M17: Multi-Statement ACID Transactions & Framed Atomic WAL
- [x] **Modules**: `src/vx_tx.h`, `src/vx_tx.c`, `src/vx_failpoint.h`, `src/vx_wal.h`, `src/vx_wal.c`, `src/vx_db.c`, `python/vex_py.c`
- [x] **Deliverables**:
  - [x] `begin`, `commit`, `rollback` transaction semantics, RYOW staging, Hot RAM reservation, snapshot isolation, WAL-rotation rebase, conflict detection (`VX_ERR_CONFLICT = -9`), WAL recovery replay (`vx_db.c` / `vx_tx.c`), and native Python `Transaction` + `with db.tx():` routing (`python/vex_py.c`).

---

### Milestone M18: Zero-Copy Arrow C Data Interface, Free-Threaded Python & Packaging
- [x] **Modules**: `pyproject.toml`, `setup.py`, `.github/workflows/ci.yml`, `.github/workflows/release.yml`, `vex/__init__.py`, `vex/__init__.pyi`, `vex/py.typed`, `python/vex_arrow.c`, `python/vex_py.c`, `Makefile`, `tests/test_simd_parity.c`, `tests/test_core.py`
- [x] **Packaging & Release Automation (`docs/v2/33`)**:
  - [x] Updated [pyproject.toml](../../pyproject.toml) for Python `>=3.11`, `cibuildwheel` v4 native `cp311-*`..`cp315t-*` builds (Linux `auto64`, macOS `native`, Windows `AMD64`), `PYTHON_GIL = "0"` checks, and `tests/test_core.py tests/test_v2_cli.py` wheel smoke tests.
  - [x] Updated [.github/workflows/release.yml](../../.github/workflows/release.yml) (6 release gates + `handle_sigbus=0` / `detect_leaks=1` / `setarch -R` fixes) and [.github/workflows/ci.yml](../../.github/workflows/ci.yml) (V2 C sanitizers + `check-v2` + Python 3.11–3.14 suites + wheel builds).
  - [x] Synced V2 sources in [setup.py](../../setup.py) (`-DVEX_V2_ENGINE=1`, added `vx_batch.c`, removed V1 `vx_spsc.c`/`vx_log.c`/`vx_wmesh.c`, isolated `-mavx2` / `/arch:AVX2`).
- [x] **C/Python Wiring & Build Matrix (`docs/v2/34`–`39`)**:
  - [x] Added standalone [src/vx_crc32.c](../../src/vx_crc32.c) (`docs/v2/37`) and `tests/test_crc32.c`.
  - [x] Completed V2 executor/parser (`src/vx_exec.c`, `src/vx_parser.c`), wired `python/vex_py.c` + `python/vex_arrow.c` (`-DVEX_V2_ENGINE=1`), added `tests/test_core.py`, and rebuilt `vex._vex`.
  - [x] Updated [Makefile](../../Makefile) (`docs/v2/39`) with flavor-isolated V2 builds, `check`, `check-v2`, `check-simd` (`tests/test_simd_parity.c`), `build-py`, and `check-py`.

---

## 5. Cross-Milestone CI & Verification Gates

> [!CAUTION]
> **No Multi-Gigabyte Benchmarks or Stress Tests:** All verification under this tracker is strictly governed by [docs/testing_policy.md](../testing_policy.md). Never generate or run multi-gigabyte (`>= 1 GB`) datasets, benchmarks, or soak tests to validate the system; validate out-of-core paths strictly by shrinking `max_memory_bytes`, `work_mem_bytes`, and `chunk_rows` budgets over small datasets (`<= 50 MB`).

1. **Sanitizer & Parity Matrix (`make check` & `make check-v2`)**: ASan + UBSan + LSan (`detect_leaks=1`), TSan (with `setarch $(uname -m) -R` on Linux), cross-ISA SIMD parity (`tests/test_simd_parity.c`), and `-DVEX_ENABLE_OOM_INJECT=1` exhaustive `k = 1..N` OOM sweeps.
2. **Crash Consistency**: Deterministic crash simulations around `fdatasync` / `rename` failpoints (`src/vx_failpoint.h`, `tests/test_crash_loop.py`).
3. **Python & Arrow Interop (`make check-py`)**: `tests/test_core.py`, `tests/test_arrow_interop.py` (PyArrow, Polars, DuckDB zero-copy), and `tests/test_v2_cli.py`. *(Note: `fuzz/fuzz_parser.c` and `fuzz/fuzz_wal.c` remain V1-era and `tests/test_tsan_313t_torture.py` hits table-level OCC starvation under 4-thread same-table churn; see [aidocs/current_status.md](../../aidocs/current_status.md).)*
4. **In-Memory V2 Benchmarks ([vex_v2_showdown_and_v1_comparison.md](../benchmarks/vex_v2_showdown_and_v1_comparison.md))**: Bounded `<= 50–60 MB` head-to-head runs across [benchmarks/](../../benchmarks/) (`showdown_in_memory.py`, `bench_single_core.py`, `bench_vs_sqlite.py`, `bench_vs_surrealdb.py`, `run_benchmarks.py`, `bench_c_engine.c`), recording up to `27x–56x` faster general queries over V1.

---

## 6. Implementation Changelog

| Date | Milestone / Component | Author | Description |
| :--- | :--- | :--- | :--- |
| 2026-11-21 | M11–M17 Foundations | Antigravity | Implemented initial V2 C11 ABI, SIMD kernels, streaming pipeline operators, `.vx` segment & `MANIFEST` storage, flusher/compactor, encodings, ART/Hash indexes, and ACID transactions (`docs/v2/2`–`docs/v2/19`). |
| 2026-11-27 | M12–M15 Spilling HashAgg & Core Refactors (`docs/v2/24`–`29`) | Antigravity | Consolidated canonical V2 files in `src/` (`vx_arena.c`, `vx_str.c`, `vx_delmap.c`, `vx_simd.c`, `vx_ebr.c`, `vx_rhmap.c`, `vx_wal.c`), added `vx_mmap_guard.c`, `vx_grace_join.c`, `vx_op_slice.c`, and implemented spilling `HashAggSink` + `HashAggScan` (`vx_hash_agg.h`, `vx_sink_hash_agg.c`, `vx_src_hash_agg.c`). |
| 2026-11-27 | M13/M14/M17 Central Engine Glue (`docs/v2/30`) | Antigravity | Implemented `src/vx_db.h` & `src/vx_db.c` uniting `<dir>/LOCK`, `MANIFEST` recovery, WAL replay, EBR-protected COW catalog, background flusher/compactor catalog swaps, TX RYOW/rebase, and tiered PK lookup. Verified via `tests/test_v2_db.c` under ASan+UBSan+LSan + 100-site OOM sweep and TSan. |
| 2026-11-27 | M16 Immutable Hash/ART Indexes (`docs/v2/31`) | Antigravity | Updated `src/vx_idx.h`, `src/vx_idx.c`, `src/vx_art.c` (`vx_art_open` delegating to `vx_idx_open`), `src/vx_manifest.c` (`.idx` orphan sweep), and `src/vx_db.c` (companion `.idx` `unlink_on_destroy` retirement). Verified via `tests/test_v2_idx.c` (7/7 ASan+OOM, 6/6 TSan), `test_v2_art`, `test_v2_idx_plan`, `test_oom_sweep`, and `test_v2_db`. |
| 2026-11-27 | M16 Optimizer & Explain Planner (`docs/v2/32`) | Antigravity | Replaced `src/vx_plan.h` & `src/vx_plan.c` with non-destructive `plan_arena` IR rewrites, NaN/`str4`/NULL-sound zone-map pruning, projection `eager_cols` split, empirical access-path selection (`disable_indexes` oracle toggle), Top-K fusion, Inner Join build swap, `GraceHashJoin` detection, and box-drawing explain formatter. Verified via `tests/test_v2_plan.c` (6/6 ASan+OOM, 5/6 TSan) & updated `tests/test_v2_idx_plan.c` (5/5). |
| 2026-11-27 | M18 Packaging & Release Workflow (`docs/v2/33`) | Antigravity | Updated root `pyproject.toml` (`>=3.11`, `cp311`–`cp315t`, `cibuildwheel` v4, native multi-arch, Windows AMD64), created `.github/workflows/release.yml` (6 gates + OIDC PEP 740), and added `vx_op_slice.c`, `vx_grace_join.c`, `vx_mmap_guard.c` to `setup.py`. Verified TOML/YAML/AST syntax, isolated `sdist`, and standalone C11 compilation of added units. |
| 2026-12-01 | M11–M18 Build, Executor/Parser Completion & Python Wiring (`docs/v2/34`–`39`) | Antigravity | Completed V2 `vx_exec.c`/`vx_parser.c` lowering, deferred scan materialization in `vx_sink_result.c`, and root `required_cols` propagation; updated `Makefile` (`docs/v2/39` + `build-py`/`check-py`), added `tests/test_simd_parity.c` & `tests/test_core.py`, wired `setup.py` & `python/vex_py.c` (`-DVEX_V2_ENGINE=1`), updated `.github/workflows/ci.yml` / `.github/workflows/release.yml` / `pyproject.toml`, and verified `make check`, `make check-v2` (24 suites), and `make check-py` (33/33 Python tests). |
