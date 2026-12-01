# Vex Module Map (`V2.0`)

## 1. Core Foundation, Memory & Vectorized Primitives (`src/`)
* [vx_platform_win32.h](../src/vx_platform_win32.h) — Cross-platform POSIX/Win32 atomics, threads, locks, and file I/O shims.
* [vx_types.h](../src/vx_types.h) — Core types (`vx_type_t`, `vx_encoding_t`, `vx_zone_t`, `vx_val_t`, `vx_status_t`, `VX_BATCH_CAP = 4096`, `VX_ALIGN = 64`).
* [vx_alloc.h](../src/vx_alloc.h), [vx_arena.h](../src/vx_arena.h)/[vx_arena.c](../src/vx_arena.c) — Chained-slab arena allocator + deterministic OOM injection (`-DVEX_ENABLE_OOM_INJECT=1`).
* [vx_owner.h](../src/vx_owner.h) — Atomic refcounted memory ownership (`vx_owner_t`) for chunks, cold segments, delmaps, batches, and results.
* [vx_batch.h](../src/vx_batch.h)/[vx_batch.c](../src/vx_batch.c), [vx_batch_compact.c](../src/vx_batch_compact.c) — 4,096-row vectorized execution batches, selection vectors, late materialization, and sparse-to-dense compaction.
* [vx_str.h](../src/vx_str.h)/[vx_str.c](../src/vx_str.c) — 16-byte Arrow StringView-compatible `vx_strview_t` (<=12B inline; >12B 4B prefix + variadic `vx_strpool_t`).
* [vx_chunk.h](../src/vx_chunk.h)/[vx_chunk.c](../src/vx_chunk.c), [vx_delmap.c](../src/vx_delmap.c) — COW 64B-aligned hot chunks (`VX_TIER_HOT_RAM`), zone maps, and COW 512B deletion bitmaps.
* [vx_ebr.h](../src/vx_ebr.h)/[vx_ebr.c](../src/vx_ebr.c) — 1,024-slot cacheline-aligned thread-local Epoch-Based Reclamation + OOM-safe emergency retire pool.
* [vx_rhmap.h](../src/vx_rhmap.h)/[vx_rhmap.c](../src/vx_rhmap.c) — Robin Hood hash table (1-based PSL, zero sentinels, backward-shift delete) + 128-way COW hot PK index.
* [vx_crc32.h](../src/vx_crc32.h)/[vx_crc32.c](../src/vx_crc32.c) — Shared IEEE 802.3 CRC32 helper across WAL, segments, delmaps, secondary indexes, and `MANIFEST`.
* [vx_simd.h](../src/vx_simd.h)/[vx_simd.c](../src/vx_simd.c), [vx_simd_avx2.c](../src/vx_simd_avx2.c), [vx_simd_neon.c](../src/vx_simd_neon.c), [vx_simd_num_common.h](../src/vx_simd_num_common.h), [vx_simd_str_common.h](../src/vx_simd_str_common.h) — CPUID+OSXSAVE AVX2 / NEON / scalar dispatch.

## 2. Out-of-Core Storage, Durability & Transactions (`src/`)
* [vx_db.h](../src/vx_db.h)/[vx_db.c](../src/vx_db.c) — Database lifecycle, COW catalog publishing (`published_cat`), `manifest_mu -> write_mu` locking, tiered PK lookup, telemetry (`vx_db_stats`).
* [vx_seg_fmt.h](../src/vx_seg_fmt.h), [vx_seg.h](../src/vx_seg.h)/[vx_seg.c](../src/vx_seg.c) — Zero-deserialization `mmap` `VXSEG02` `.vx` segments with split-block Bloom filters & embedded Robin Hood PK index.
* [vx_manifest_fmt.h](../src/vx_manifest_fmt.h), [vx_manifest.h](../src/vx_manifest.h)/[vx_manifest.c](../src/vx_manifest.c) — Atomic `VXMAN02` `MANIFEST`, `VXDEL02` `.del` tombstone overlays, startup recovery, and orphan sweep.
* [vx_wal.h](../src/vx_wal.h)/[vx_wal.c](../src/vx_wal.c) — Exclusive `<dir>/LOCK` (`flock`), numbered `VXWL02` `wal_*.log` segments (`VXW2` frames), 64 MiB auto-rotation, torn-tail heal, checkpoint pruning.
* [vx_bg.h](../src/vx_bg.h), [vx_flusher.c](../src/vx_flusher.c), [vx_compact.c](../src/vx_compact.c) — Background hot->L0 eviction (`max_memory_bytes`) & leveled compaction + deferred segment/delmap unlink.
* [vx_mmap_guard.h](../src/vx_mmap_guard.h)/[vx_mmap_guard.c](../src/vx_mmap_guard.c), [vx_failpoint.h](../src/vx_failpoint.h) — POSIX `SIGBUS` / Win32 SEH fault guards and deterministic crash/failpoint hooks.
* [vx_tx.h](../src/vx_tx.h)/[vx_tx.c](../src/vx_tx.c) — Multi-statement ACID OCC transactions (`VX_WAL_OP_TX_BATCH`, RYOW staging, commit rebase, conflict detection).
* [vx_enc.h](../src/vx_enc.h)/[vx_enc.c](../src/vx_enc.c) — Cold segment encodings: `VX_ENC_DICT`, `VX_ENC_FOR_BP`, `VX_ENC_RLE`.
* [vx_idx.h](../src/vx_idx.h)/[vx_idx.c](../src/vx_idx.c), [vx_art_fmt.h](../src/vx_art_fmt.h), [vx_art.c](../src/vx_art.c) — Companion `.idx` Robin Hood hash (equality/unique) and ART ordered range indexes.

## 3. Query Front-End, Optimizer & Vectorized Pipeline (`src/`)
* [vx_lexer.h](../src/vx_lexer.h)/[vx_lexer.c](../src/vx_lexer.c), [vx_parser.h](../src/vx_parser.h)/[vx_parser.c](../src/vx_parser.c) — Unified VQL lexer, parser, and schema binder.
* [vx_plan.h](../src/vx_plan.h)/[vx_plan.c](../src/vx_plan.c) — Cost optimizer, sound zone-map pruning, index path selection, `TopK` fusion, `?` explain formatting.
* [vx_op.h](../src/vx_op.h), [vx_pipeline.c](../src/vx_pipeline.c), [vx_builtin.c](../src/vx_builtin.c) — Streaming operator interfaces, pipeline runner, and 8 scalar built-ins.
* [vx_op_scan.h](../src/vx_op_scan.h)/[vx_op_scan.c](../src/vx_op_scan.c), [vx_op_filter.h](../src/vx_op_filter.h)/[vx_op_filter.c](../src/vx_op_filter.c), [vx_op_project.h](../src/vx_op_project.h)/[vx_op_project.c](../src/vx_op_project.c), [vx_op_slice.c](../src/vx_op_slice.c) — Streaming scan (Hot + Cold `VX_VEC_DEFERRED`), SIMD filter, projection, and slice operators.
* [vx_hash_join.h](../src/vx_hash_join.h), [vx_sink_hj_build.c](../src/vx_sink_hj_build.c), [vx_op_hj_probe.c](../src/vx_op_hj_probe.c), [vx_grace_join.h](../src/vx_grace_join.h)/[vx_grace_join.c](../src/vx_grace_join.c) — In-memory hash join and spilling Grace hash join (`work_mem_bytes`).
* [vx_sort.h](../src/vx_sort.h), [vx_sink_sort.c](../src/vx_sink_sort.c), [vx_sink_topk.c](../src/vx_sink_topk.c) — Bounded external merge sort and $O(N \log K)$ Top-K heap sink.
* [vx_hash_agg.h](../src/vx_hash_agg.h), [vx_sink_hash_agg.c](../src/vx_sink_hash_agg.c), [vx_src_hash_agg.c](../src/vx_src_hash_agg.c) — 64-partition spilling hash aggregation.
* [vx_result.h](../src/vx_result.h), [vx_sink_result.c](../src/vx_sink_result.c), [vx_exec.h](../src/vx_exec.h)/[vx_exec.c](../src/vx_exec.c) — Multi-batch `vx_result_t`, zero-copy/compacted column view accessor, query/DML/DDL execution coordinator.

## 4. Python Bindings, Arrow Interop, Package & Studio
* [python/vex_py.c](../python/vex_py.c) — V2-wired (`-DVEX_V2_ENGINE=1`) CPython C extension (`Database`, `Transaction`, `Result`, `ColumnView`, PEP 3118 buffers, PEP 489/573, `Py_MOD_GIL_NOT_USED`, GIL release + close gate).
* [python/vex_arrow.h](../python/vex_arrow.h)/[python/vex_arrow.c](../python/vex_arrow.c) — Standalone Arrow C Data & C Stream exporters (`__arrow_c_schema__`, `__arrow_c_stream__`, `__arrow_c_array__`).
* [vex/\_\_init\_\_.py](../vex/__init__.py), [vex/\_\_init\_\_.pyi](../vex/__init__.pyi), [vex/py.typed](../vex/py.typed) — Package exports, PEP 561 type stubs.
* [vex/cli.py](../vex/cli.py), [vex/studio_core.py](../vex/studio_core.py), [vex/web_studio.py](../vex/web_studio.py), [python/vex_gui.py](../python/vex_gui.py) — CLI/REPL (`repl`, `stats`, `check`, `migrate`), Browser Studio, Tkinter desktop UI.
* [setup.py](../setup.py), [pyproject.toml](../pyproject.toml), [Makefile](../Makefile), [.github/workflows/ci.yml](../.github/workflows/ci.yml), [.github/workflows/release.yml](../.github/workflows/release.yml) — Unified V2 C/Python build, CI sanitizer + cross-Python matrix (`3.11`–`3.14`), and `cibuildwheel` v4 release pipeline.

## 5. Tests & Legacy Uncompiled Artifacts
* **V2 C Core & Sanitizer Suites:** `tests/test_crc32.c`, `tests/test_oom_sweep.c`, `tests/test_sigbus_guard.c`, `tests/test_simd_parity.c`, `tests/test_tsan_c_core.c`, plus 24 `tests/test_v2_*.c` unit/integration suites run via `make check` and `make check-v2`.
* **V2 Python Suites:** [test_core.py](../tests/test_core.py), [test_arrow_interop.py](../tests/test_arrow_interop.py), [test_v2_cli.py](../tests/test_v2_cli.py), [test_crash_loop.py](../tests/test_crash_loop.py) run via `make check-py`.
* **Deferred Legacy Items on Disk:** [fuzz/fuzz_parser.c](../fuzz/fuzz_parser.c), [fuzz/fuzz_wal.c](../fuzz/fuzz_wal.c), [tests/test_gui.py](../tests/test_gui.py), and `migrate_v1_to_v2()` in [vex/cli.py](../vex/cli.py) (dead V1 C headers/modules `include/`, `src/vx_{spsc,log,wmesh,snap}.c`, `src/vx_internal.h`, and `tests/test_m*` / `tests/test_cli.py` have been removed).
