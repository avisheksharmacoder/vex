# Vex Documentation

Welcome to the technical documentation for **Vex**, a zero-dependency C11 out-of-core columnar database engine featuring dual-tier Hot RAM + Cold `mmap` storage, numbered CRC32 WAL durability, atomic `MANIFEST` + `.del` persistence, companion Hash/ART secondary indexes, cost-based query optimization, streaming vectorized execution with out-of-core spilling, runtime SIMD dispatch, and GIL-free CPython bindings with zero-copy PEP 3118 and Arrow C Data/Stream interop.

---

## Documentation Sections

| Document | Description |
| :--- | :--- |
| **[Architecture & Engine Internals](architecture.md)** | Deep architectural dive into dual-tier Hot RAM + Cold `VXSEG02` `mmap` storage, Arrow-compatible `vx_strview_t` strings, sound zone maps, EBR MVCC + OCC transactions, Robin Hood + ART indexes, streaming spilling pipeline, SIMD dispatch, and `VXWL02`/`VXMAN02` persistence. |
| **[Vex Query Language (VQL) Reference](query_language.md)** | Complete guide to VQL syntax: `[...]` filters/slicing and `|` pipe stages, joins, aggregations, secondary indexes, scalar built-ins, safety guards, mutations, meta commands, and `?` physical plans. |
| **[Python Nativeness & Zero-Copy Interop](python_nativeness.md)** | Breakdown of the V2 `vex._vex` C-extension (`-DVEX_V2_ENGINE=1`), PEP 489/573 free-threading (`Py_MOD_GIL_NOT_USED`), GIL-free boundaries, PEP 3118 `ColumnView`, Arrow C Data/Stream interop, and `vx_owner_t` lifetime pinning. |
| **[Technical Nuances & Engineering Decisions](technical_nuances.md)** | Low-level systems decisions: Robin Hood backward-shift deletion & zero sentinels, cacheline-aligned EBR reader slots, 4-step crash-proof `MANIFEST`/`.vx`/`.del` commits & WAL torn-tail healing, `SIGBUS`/SEH `mmap` guards, and TSan ASLR wrapping. |
| **[Testing & Verification Policy (No Multi-GB Runs)](testing_policy.md)** | Strict engineering mandate prohibiting multi-gigabyte benchmarks/stress tests and defining small-budget (`<= 50 MB`) validation rules. |
| **[V2.0 Completion Benchmarks & V1 Comparison](benchmarks/vex_v2_showdown_and_v1_comparison.md)** | Verified **Vex V2.0** head-to-head results against DuckDB, Polars, SQLite3, and SurrealDB plus direct V1 vs V2 comparison tables. |
| **[In-Memory 5-Engine Showdown (Pre-V2 Historical Baseline)](benchmarks/vex_in_memory_5engine_showdown.md)** | Historical in-memory benchmark suite (`<= 50–60 MB`) recorded on the pre-V2 `vex._vex` baseline against DuckDB, Polars, SQLite3, and SurrealDB, plus V2 architectural context. |
| **[Vex vs SurrealDB Benchmark & Nuances (Pre-V2 Historical Baseline)](benchmarks/vex_vs_surrealdb.md)** | Historical small-scale RAM & disk comparison against SurrealDB Embedded recorded on the pre-V2 baseline, with WAL `fsync` notes. |
| **[AI Agent Codebase Guide](../aidocs/README.md)** | Fast-orientation docs for developers and agents: unified V2 `src/` layout, module map, `Makefile` build/sanitizer/Python commands, and current status. |
| **[V2 Engine Architecture & Implementation Tracker](v2-engine/README.md)** | Central tracker, critical-path specs, verification gates, and completion changelog for V2 Engine milestones (M11–M18). |

---

## High-Level System Architecture

The following diagram illustrates the unified V2 lifecycle across query planning, lock-free EBR MVCC reads, out-of-core Hot/Cold execution, and ACID WAL + `MANIFEST` durability:

```mermaid
flowchart TD
    subgraph ClientLayer ["Client & Language Layer"]
        PyApp["Python Application / CLI / Studio"]
        PyBinding["python/vex_py.c + vex_arrow.c (GIL Released)"]
        FrontEnd["vx_lexer.c -> vx_parser.c -> vx_plan.c"]
    end

    subgraph ReadPath ["Lock-Free EBR Read & Vectorized Pipeline"]
        EBR["Epoch-Based Reclamation (vx_ebr.c)"]
        Catalog["Published COW Catalog (published_cat)"]
        Pipeline["4,096-Row Streaming Push Pipeline + Spilling Sinks"]
        SIMDKernels["Runtime SIMD (AVX2 / NEON / Scalar)"]
        ZeroCopy["PEP 3118 ColumnView & Arrow C Stream"]
    end

    subgraph StorageTier ["Dual-Tier Storage & Indexes"]
        HotTier["Hot RAM Chunks + 128-Way COW RH PK"]
        ColdTier["Cold mmap Segments (VXSEG02 .vx) + .del + .idx (RH/ART)"]
        Flusher["Background Flusher & Compactor (vx_flusher.c / vx_compact.c)"]
    end

    subgraph DurabilityLayer ["Durability, Transactions & Protection"]
        TX["OCC + RYOW Transactions (vx_tx.c)"]
        WAL["Numbered CRC32 WAL (VXWL02 / VXW2)"]
        Manifest["Atomic MANIFEST (VXMAN02) & <dir>/LOCK"]
        Guard["SIGBUS / Win32 SEH mmap Guard"]
    end

    PyApp --> PyBinding
    PyBinding --> FrontEnd
    PyBinding -->|Zero-Copy View / Capsule| ZeroCopy

    FrontEnd -->|db.q| EBR
    EBR --> Catalog
    Catalog --> Pipeline
    HotTier --> Pipeline
    ColdTier --> Pipeline
    Pipeline --> SIMDKernels
    SIMDKernels --> ZeroCopy
    ZeroCopy -.->|vx_owner_t Pin| Catalog
    Guard -.->|Protects Reads| ColdTier

    PyBinding -->|db.put / DML| TX
    TX -->|write_mu + OCC Rebase| WAL
    WAL -->|COW Catalog Publish| Catalog
    HotTier -->|max_memory_bytes / checkpoint| Flusher
    Flusher -->|4-Step Atomic Write| ColdTier
    Flusher -->|Commit Generation & Prune WAL| Manifest
```

---

## Key Performance & Design Tenets

1. **Zero-Copy Where It Matters**: Columnar chunks and segments use 64-byte alignment (`VX_ALIGN`). Single-batch numeric/bool `ColumnView`s (`col.np()`, `memoryview(col)`) and multi-batch Arrow C Streams (`__arrow_c_stream__()`) hand column buffers directly to NumPy, Polars, PyArrow, and DuckDB while retaining `vx_owner_t` lifetimes.
2. **Never Block Readers**: Thread-local Epoch-Based Reclamation (`vx_ebr.c`) paired with immutable COW `vx_catalog_t` snapshots, per-chunk `vx_delmap_t` bitmaps, and `VXDEL02` overlays lets analytical readers run completely lock-free concurrently with writes and background compaction.
3. **No Sentinel Restrictions**: Both the 128-way sharded hot Robin Hood PK index (`psl == 0` empty) and immutable cold `.vx` Robin Hood slots (`row_idx == UINT32_MAX` empty) support every 64-bit unsigned integer key (including `0` and `UINT64_MAX`).
4. **Resilient Portability**: `vx_simd_detect()` uses CPUID + XGETBV OSXSAVE checks on `x86_64` (isolating `-mavx2` strictly in `src/vx_simd_avx2.c`) and NEON on `aarch64`, falling back cleanly to portable scalar kernels.
