# Vex Architecture (V2.0 Out-of-Core Engine & Python Runtime)

## 1. Unified Header & Build Architecture

* **Single Canonical Tree (`src/`):** V2 builds do not include legacy `include/`. All V2 C11 runtime headers, format definitions (`*_fmt.h`), core implementations (`src/*.c`), and Python bindings (`python/vex_py.c`, `python/vex_arrow.c`) include headers solely from `src/`.
* **Native Extension Wiring (`-DVEX_V2_ENGINE=1`):** [setup.py](../setup.py) compiles `vex._vex` directly against V2 `src/` (including `vx_batch.c`, `vx_exec.c`, `vx_parser.c`, `vx_plan.c`, and all V2 storage/operator units) while excluding legacy uncompiled V1 files (`vx_spsc.c`, `vx_log.c`, `vx_wmesh.c`, `vx_snap.c`).

---

## 2. Core Architectural Layers

### A. Foundation, Memory, Strings & Runtime SIMD
* **Allocator & OOM Fault Injection:** [vx_alloc.h](../src/vx_alloc.h) + [vx_arena.c](../src/vx_arena.c) (chained-slab arena allocator supporting `-DVEX_ENABLE_OOM_INJECT=1` sweeps).
* **Atomic Ownership & EBR:** [vx_owner.h](../src/vx_owner.h) provides atomic refcounting (`vx_owner_retain` / `vx_owner_release` with custom destructors) across hot chunks, cold segments, delmaps, batches, results, and column vectors; [vx_ebr.c](../src/vx_ebr.c) implements 1,024-slot cacheline-aligned thread-local Epoch-Based Reclamation (`vx_ebr_enter` / `vx_ebr_leave` / `vx_ebr_retire` + emergency pool + `vx_ebr_quiesce`).
* **Arrow-Compatible Batches & German Strings:** [vx_batch.c](../src/vx_batch.c) + [vx_batch_compact.c](../src/vx_batch_compact.c) implement 4,096-row `vx_batch_t` selection-vector batches with late materialization (`VX_VEC_DEFERRED`, `VX_VEC_FLAT`, `VX_VEC_CONST`, `VX_VEC_DICT`) and Arrow-native `1 = valid, 0 = null` bitmaps. [vx_str.c](../src/vx_str.c) implements 16B `vx_strview_t` (<=12B inline; >12B 4B prefix + variadic `vx_strpool_t` index + offset).
* **Runtime-Dispatched SIMD:** [vx_simd.c](../src/vx_simd.c) selects AVX2 (`src/vx_simd_avx2.c`, isolated `-mavx2` via CPUID + OSXSAVE XGETBV check), ARM64 NEON (`src/vx_simd_neon.c`), or portable scalar fallbacks (`VEX_SIMD_FORCE` env override for parity testing).
* **Checksums:** [vx_crc32.c](../src/vx_crc32.c) provides shared IEEE 802.3 CRC32 verification across WAL frames, segments, `.del` sidecars, `.idx` files, and `MANIFEST`.

### B. Dual-Tier Storage, WAL Durability & Transactions
* **Coordinator (`vx_db.c`):** Directory-backed engine (`vex.open(dir_path, ...)`). Publishes immutable copy-on-write catalog snapshots via `_Atomic(vx_catalog_t *) published_cat` for lock-free EBR readers while serializing metadata/WAL commits under strict lock ordering (`manifest_mu -> write_mu`).
* **Hot RAM Tier (`vx_chunk.c`, `vx_delmap.c`, `vx_rhmap.c`):** Appends rows into COW 64B-aligned hot `vx_chunk_t` arrays (up to `VX_BATCH_CAP = 4096`), tracks deletions in COW `vx_delmap_t` bitmaps (`1 = deleted`), and maintains a 128-way sharded COW Robin Hood primary-key index (`vx_rhmap.c`, 1-based PSL, zero key sentinels).
* **Cold `mmap` Tier (`vx_seg.c`, `vx_manifest.c`, `vx_enc.c`):** Writes immutable `VXSEG02` `.vx` segments with per-chunk `vx_zone_t` metadata, variadic string buffers, split-block Bloom filters, embedded Robin Hood PK indexes, and M15 columnar encodings (`VX_ENC_DICT`, `VX_ENC_FOR_BP`, `VX_ENC_RLE`). `vx_manifest.c` commits atomic `VXMAN02` `MANIFEST` updates, versioned `VXDEL02` `.del` sidecar overlays, and sweeps unreferenced orphan files.
* **Numbered WAL (`vx_wal.c`):** Acquires non-blocking exclusive OS `flock` on `<dir>/LOCK`, opens `wal_*.log` files with 32B `VXWL02` headers and CRC32-framed `VXW2` records (`QUERY`, `PUT_ROW`, `QUERY_PARAMS`, `TX_BATCH`), auto-rotates at 64 MiB (`VX_WAL_DEFAULT_MAX_BYTES`), heals torn tails on crash recovery, and prunes sealed segments past `checkpoint_lsn`.
* **Background Eviction, Compaction & Guards (`vx_flusher.c`, `vx_compact.c`, `vx_mmap_guard.c`):** Background workers evict sealed/pressure hot chunks when `max_memory_bytes` triggers, compact L0 segments across levels, defer `munmap`/`unlink` via `vx_owner_t` + `unlink_on_destroy`, and guard `mmap` reads with POSIX `SIGBUS` / Win32 SEH recovery (`vx_mmap_guard.c`).
* **ACID OCC Transactions (`vx_tx.c`):** Provides snapshot isolation (`commit_seq`), Read-Your-Own-Writes (RYOW) staging, table-bitmask OCC conflict detection (`VEX_ERR_CONFLICT`), and atomic `VX_WAL_OP_TX_BATCH` commit + rebase.

### C. Query Front-End, Cost Optimizer & Streaming Execution
* **Lexer, Parser & Binder (`vx_lexer.c`, `vx_parser.c`):** Parses and binds VQL pipelines directly in C (inline `[...]` filters/slices/PK lookups, `|` piped stages, `skip`/`take`/`limit`/`offset`, `sort -col` / `sort col desc`, joins `&`/`+`/`++`, `by { aggs }`, DDL `table` / `index` / `unique` / `del table`, DML `+=`/`|=`/`[k]=`/`del`, meta `tables`/`schema`, `?` explain) into arena-allocated bound ASTs and logical plans.
* **Cost Optimizer (`vx_plan.c`):** Non-destructive `plan_arena` optimizer applying `eager_cols` projection/predicate pushdown, NaN/`str4`/`NULL`-sound zone-map pruning, PK/Hash/ART secondary index selection (`vx_idx.c`, `vx_art.c`), inner-join build-side swap, `Sort + Slice -> TopK` fusion, and box-drawing `?` explain plan formatting.
* **Streaming Operators & Spilling Sinks (`vx_pipeline.c`, `vx_op_*.c`, `vx_sink_*.c`, `vx_src_hash_agg.c`, `vx_grace_join.c`, `vx_builtin.c`, `vx_exec.c`):** Volcano-push 4,096-row vectorized pipeline with out-of-core disk spilling bounded by `work_mem_bytes` (`ExternalSort`, bounded `TopK`, 64-partition spilling `HashAgg`, spilling `GraceHashJoin` with skew fallback) and 8 batch-at-a-time scalar built-ins (`len`, `lower`, `upper`, `startswith`, `contains`, `coalesce`, `abs`, `round`).

### D. Python Extension (`python/vex_py.c`, `python/vex_arrow.c`)
* **PEP 489/573 & Free-Threading:** Multi-phase init (`Py_mod_exec`), per-module state (`VexModState`), `Py_MOD_GIL_NOT_USED`, and `Py_BEGIN_CRITICAL_SECTION` guards around transaction lifetimes, plus `op_state` close-gate synchronization around `db.close()`.
* **GIL Release & Zero-Copy Export:** Releases the GIL across `open`, `q`, `put`, `checkpoint`, `stats`, `tx` commit/rollback, `close`, and CRC checks. `ColumnView` exports PEP 3118 `Py_buffer` views over contiguous C column buffers (`q`/`Q`/`d`/`?`) and Arrow C Array capsules (`__arrow_c_array__`); `Result` exports Arrow C Schema and Stream capsules (`__arrow_c_schema__`, `__arrow_c_stream__`) pinning C `vx_result_t*` / `vx_owner_t` lifetimes independently of Python object disposal.
