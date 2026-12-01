# Vex Codebase Navigation (`aidocs/`)

Vex is a zero-dependency C11 out-of-core columnar database engine (`src/`) with WAL persistence (`VXWL02`/`VXW2`), atomic `MANIFEST` + immutable `VXSEG02` `.vx` cold segments, companion `.idx` Hash/ART secondary indexes, cost-based query optimization (`vx_plan.c`), streaming vectorized execution (`VX_BATCH_CAP = 4096`), OCC multi-statement transactions (`vx_tx.c`), and free-threaded-ready CPython bindings (`vex._vex`) with zero-copy PEP 3118 and Arrow C Data/Stream export.

> [!NOTE]
> **V2 Unified Architecture Complete:** Both the C library ([Makefile](../Makefile)) and `vex._vex` ([setup.py](../setup.py) with `-DVEX_V2_ENGINE=1`) compile directly from the unified V2 `src/` tree (legacy `include/` headers on disk are no longer used by V2 builds).

## Quick Links

* **[current_status.md](current_status.md)** — Verified build, test, sanitizer, and Python suite baseline plus remaining legacy caveats.
* **[architecture.md](architecture.md)** — Unified V2 C11 storage, WAL, transaction, planner, pipeline, SIMD, and Python extension layers.
* **[module_map.md](module_map.md)** — Module index across `src/`, `python/`, `vex/`, tests, and CI workflows (plus uncompiled legacy V1 files on disk).
* **[build_and_test.md](build_and_test.md)** — Exact `Makefile` C/sanitizer/V2/Python targets, `PYTHON=` overrides, TSan ASLR rules, and SIMD verification.
* **[docs/v2-engine/README.md](../docs/v2-engine/README.md)** — V2 milestones (`M11`–`M18` Completed), critical-path specs, and changelog.
* **[docs/benchmarks/vex_v2_showdown_and_v1_comparison.md](../docs/benchmarks/vex_v2_showdown_and_v1_comparison.md)** — V2 head-to-head benchmarks vs DuckDB, Polars, SQLite3, SurrealDB, and V1 baseline ([benchmarks/](../benchmarks/)).
* **[docs/testing_policy.md](../docs/testing_policy.md)** — Mandatory testing policy prohibiting multi-gigabyte (`>= 1 GB`) runs (`<= 50 MB` datasets; small `max_memory_bytes` / `work_mem_bytes`).

## Key Rules for Agents

1. **V2 Single Source Tree (`src/`):** Compile V2 `CORE_SRCS` (39 portable `.c` files) plus `src/vx_simd_avx2.c` (`-mavx2` on `x86_64`) or `src/vx_simd_neon.c` (`aarch64`). Never compile uncompiled legacy V1 units still sitting on disk (`src/vx_spsc.c`, `src/vx_log.c`, `src/vx_wmesh.c`, `src/vx_snap.c`).
2. **Isolate AVX2 Object Compilation:** Keep `-mavx2` / `/arch:AVX2` strictly scoped to `src/vx_simd_avx2.c` so non-AVX2 hosts do not fault before runtime `vx_simd_detect()`.
3. **Preserve Header/Struct ABI:** `vx_strview_t` (16B Arrow StringView), `VXSEG02`, `VXMAN02`, `VXDEL02`, `VXWL02`, and companion `.idx` layouts have `_Static_assert` checks—verify `make check` and `make check-v2` after any structural edits.
4. **Ignore `docs/v3/` Unless Requested:** Leave `docs/v3/` untouched when working on V2 documentation or maintenance.
