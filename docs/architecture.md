# Vex V2.0 Engine Architecture

This document details the internal systems architecture of the unified **Vex V2.0** out-of-core columnar database engine implemented in `src/`.

---

## 1. Dual-Tier Columnar Storage & Memory Layout

Vex splits table storage into two immutable-snapshot tiers behind `vx_table_state_t`: **Hot RAM chunks (`VX_TIER_HOT_RAM`)** for incoming mutations and **Cold `mmap` segments (`VX_TIER_COLD_MMAP`)** for evicted and compacted data on disk.

### 1.1 Hot Chunks (`vx_chunk_t`) & Arrow-Native Nulls

Tables partition hot rows into sequential `vx_chunk_t` blocks of up to `VX_BATCH_CAP` (`4,096`) rows (`VX_HOT_CHUNK_TAIL_CAP = 1024`):

```text
+---------------------------------------------------------------------------------+
|                             vx_chunk_t (Hot RAM Tier)                           |
+---------------------------------------------------------------------------------+
| hdr (vx_owner_t refcnt) | chunk_id | nrows <= 4096 | tier = VX_TIER_HOT_RAM     |
+---------------------------------------------------------------------------------+
| Col 0: u64 (id)     | [ 1, 2, 3, ... ]               (64B aligned VX_ALIGN)     |
| Col 1: str (name)   | [ vx_strview_t x nrows ]       (16B Arrow StringView)     |
| Col 2: f64 (price)  | [ 19.5, 22.0, ... ]            (64B aligned VX_ALIGN)     |
| Col 3: bool (paid)  | [ 1, 0, ... ]                  (byte-packed, 64B aligned) |
+---------------------------------------------------------------------------------+
| Per-Column Metadata:                                                            |
|   - validity bitmaps: 64B-aligned uint64_t[] (1 = valid, 0 = NULL; NULL if none)|
|   - vx_zone_t: min_val, max_val (i64/u64/f64/str4[4]), null_count, has_bounds   |
+---------------------------------------------------------------------------------+
```

* **64-Byte Alignment (`VX_ALIGN = 64`):** Typed numeric data and null-validity bitmaps are 64-byte aligned, preventing split-cacheline stalls and enabling contiguous SIMD vector loads and zero-copy NumPy/Arrow exports.
* **Arrow-Native Validity Polarity:** Bit `1` denotes valid and bit `0` denotes SQL `NULL` (or `validity == NULL` when `has_nulls == 0`), matching Apache Arrow C Data ABI directly with zero bit inversion at export time.

### 1.2 Sound Zone Maps ($O(1)$ Block Pruning)

Each column chunk and cold segment stores `vx_zone_t` (`min_val`, `max_val`, `null_count`, `has_bounds`):
* Numeric comparisons (`<`, `<=`, `==`, `>=`, `>`) skip entire 4,096-row chunks or whole `.vx` segments when the predicate range is disjoint from `[min_val, max_val]`.
* In `src/vx_plan.c`, pruning explicitly accounts for **SQL `NULL` semantics** (`null_count > 0` for `is null` / `!= null`), **IEEE 754 `NaN` values** (avoiding unsound float pruning when `NaN` may be present), and **4-byte UTF-8 `str4` prefixes** (`vx_zone_t.min_val.str4` / `max_val.str4`).

### 1.3 16-Byte Arrow StringView (`vx_strview_t`) & Variadic `vx_strpool_t`

In [src/vx_str.h](../src/vx_str.h), strings match the 16-byte Arrow StringView layout (`_Static_assert(sizeof(vx_strview_t) == 16)`):

```c
typedef union vx_strview {
    struct {
        int32_t len;                    /* 0..12 (trailing unused bytes zeroed) */
        uint8_t data[12];
    } inl;
    struct {
        int32_t len;                    /* > 12 */
        uint8_t prefix[4];              /* first 4 UTF-8 bytes */
        int32_t buf_idx;                /* index into vx_strpool_t.ptrs[] */
        int32_t offset;                 /* byte offset within buffer */
    } out;
    struct { uint64_t lo, hi; } raw;    /* 128-bit inline equality */
} vx_strview_t;
```

* **Inline Strings ($\le 12$ bytes):** Zero out-of-line buffer lookup; short equality checks reduce to a 128-bit compare (`raw.lo` + `raw.hi`).
* **Out-of-Line Strings ($> 12$ bytes):** Compares the inline 4-byte `prefix` and `len` first (`vx_simd_ops_t.filter_str_eq`), touching variadic `vx_strpool_t` buffers (backed either by hot slabs or zero-copy `mmap` slices in cold `.vx` files via `vx_owner_t`) only on prefix matches.

### 1.4 Cold `mmap` Segments (`VXSEG02` `.vx`) & M15 Encodings

Flushed and compacted table tiers live in immutable `.vx` files ([src/vx_seg_fmt.h](../src/vx_seg_fmt.h)) opened via `vx_seg_open()` without row deserialization:
* **Layout:** 64B `vx_seg_hdr_t` (`"VXSEG02\0"`) $\to$ 64B-aligned column data/validity pages & variadic `vx_strbuf_desc_t` string blocks $\to$ per-column `vx_seg_col_desc_t` & per-chunk `vx_seg_chunk_meta_t` $\to$ optional `vx_seg_pk_hdr_t` (split-block Bloom filter + immutable 16B `vx_seg_pk_slot_t` Robin Hood PK table) $\to$ 64B `vx_seg_footer_t` (`meta_crc32` & `file_crc32`).
* **M15 Cold Column Encodings (`src/vx_enc.c`):** Supports plain storage (`VX_ENC_PLAIN`), low-cardinality string dictionary encoding (`VX_ENC_DICT` with dictionary code pushdown in pipelines), Frame-of-Reference + bitpacking (`VX_ENC_FOR_BP`), and Run-Length Encoding (`VX_ENC_RLE`).

---

## 2. Lock-Free EBR MVCC & ACID OCC Transactions

### 2.1 Epoch-Based Reclamation (`vx_ebr_t`) & `vx_owner_t`

`vx_db_t` publishes the active schema and hot/cold storage tree atomically through `_Atomic(vx_catalog_t *) published_cat`:

```mermaid
sequenceDiagram
    participant Writer as Writer (write_mu / Flusher)
    participant Cat as _Atomic published_cat
    participant Reader as Query Reader Thread
    participant EBR as vx_ebr.c (1,024 TLS Slots)

    Reader->>EBR: vx_ebr_enter() (pin slot->pinned_epoch)
    Reader->>Cat: Load published_cat -> vx_owner_retain(&cat->hdr)
    Reader->>EBR: vx_ebr_leave() (reader holds refcounted owner safely)

    Writer->>Writer: COW clone affected table / catalog state
    Writer->>Cat: Atomic store next_cat
    Writer->>EBR: vx_ebr_retire(old_cat, reclaim_fn)

    Note over Reader,EBR: Reader runs streaming scan/join lock-free across Hot chunks + Cold mmaps
    Reader->>Reader: vx_owner_release(&cat->hdr) when Result/ColumnView drops
```

* Because `vx_ebr_enter()` / `vx_ebr_leave()` only pin the `published_cat` pointer load long enough to bump `vx_owner_t.refcnt` via `vx_owner_retain()`, long-running queries and Python `Result`/`ColumnView`/Arrow Stream consumers never stall epoch advancement or writer reclamation.
* [src/vx_ebr.c](../src/vx_ebr.c) uses `VX_EBR_MAX_SLOTS = 1024` cacheline-aligned slots with `pthread_key_create` cleanup (`vx_ebr_thread_exit_cb`) and a 256-node static emergency pool (`VX_EBR_EM_NODES`) so retirements remain OOM-safe.

### 2.2 Optimistic Multi-Statement Transactions (`vx_tx.c`)

* `vx_db_tx_begin()` captures a snapshot (`commit_seq`, COW catalog reference, and private overlay state).
* Reads inside `with db.tx():` observe **Snapshot Isolation + Read-Your-Own-Writes (RYOW)** over uncommitted inserts, updates, deletes, and DDL.
* Writes (`tx.q(...)`, `tx.put(...)`) stage a bitmask of touched tables (`write_mask`).
* On `commit()`, [src/vx_tx.c](../src/vx_tx.c) checks `db->commit_hist[VX_COMMIT_HIST_CAP]` under `write_mu`: if a concurrent commit touched an intersecting table bit since snapshot begin, commit returns `VX_ERR_CONFLICT` (`VexConflictError`); otherwise it appends an atomic `VX_WAL_OP_TX_BATCH` frame to the WAL and publishes the rebased catalog. Note that background flushes and compactions do **not** increment `commit_seq`, preventing false OCC conflicts during background tier eviction.

---

## 3. Tiered Indexes & Deletion Overlays

### 3.1 Primary Key Resolution (Hot + Cold)

1. **Hot Tier (`vx_rhmap.c`):** A 128-way sharded COW Robin Hood hash map (`psl == 0` empty, `psl >= 1` occupied, backward-shift deletion) maps any 64-bit key (including `0` and `UINT64_MAX`) to packed `(chunk_idx, row_idx)`.
2. **Cold Tier (`vx_seg.c`, `vx_db_pk_lookup`):** Searches cold `.vx` segments newest-to-oldest, probing each segment's 32B-block split-block Bloom filter before touching its embedded `vx_seg_pk_slot_t` Robin Hood table (`row_idx == UINT32_MAX` empty).

### 3.2 Secondary Indexes (`vx_idx.c`, `vx_art.c`)

* `index tbl(col)` / `index(tbl.col)` and `unique ...` build companion `.idx` files paired with cold segments:
  * **Robin Hood Hash `.idx`:** $O(1)$ equality probes and uniqueness enforcement across `i64`/`u64`/`f64`/`bool`/`str`.
  * **Adaptive Radix Tree `.idx` (`src/vx_art.c`, [src/vx_art_fmt.h](../src/vx_art_fmt.h)):** Ordered range scans (`<`, `<=`, `>`, `>=`, between) excluding `NULL` and `NaN` keys cleanly.
* Secondary index files participate in atomic `MANIFEST` publishing, background compaction rebuilds, and orphan sweeps (`vx_manifest.c`).

### 3.3 COW Deletion Maps & Versioned `.del` Sidecars

Logical deletions never rewrite immutable hot chunks or `mmap`d `.vx` files in place:
* Hot deletes clone only the affected chunk's 512B `vx_delmap_t` (`1 = deleted`).
* Cold deletes mark per-segment sparse `chunk_delmaps` overlays in memory (`dirty_lsn > 0`) and flush versioned CRC32-verified `seg_<id>_g<gen>.del` sidecars (`"VXDEL02\0"`).

---

## 4. Cost Optimizer & Streaming Vectorized Pipeline

```text
VQL Query -> vx_lexer.c -> vx_parser.c (Bound AST + Logical Plan)
          -> vx_plan.c (plan_arena Cost Optimizer)
               - Predicate / Projection eager_cols pushdown
               - NaN / str4 / NULL-sound Zone-Map pruning
               - Access-path choice: PK Point / Hash .idx / ART .idx / Full Scan
               - Inner-join build-side swap + Sort+Slice -> TopK fusion
          -> vx_pipeline.c (4,096-row Push Pipeline + vx_sel_t Selection Vectors)
               - Deferred column loading (VX_VEC_DEFERRED -> late materialization)
               - Spilling sinks bounded by work_mem_bytes:
                   * ExternalSort (vx_sink_sort.c)
                   * Bounded Top-K (vx_sink_topk.c)
                   * 64-Partition HashAgg (vx_sink_hash_agg.c / vx_src_hash_agg.c)
                   * Spilling GraceHashJoin with skew fallback (vx_grace_join.c)
               - Multi-batch vx_result_t sink (vx_sink_result.c)
```

* `? <query>` runs planning without execution and formats the optimized physical plan tree into `res.explain`.

---

## 5. Runtime SIMD Dispatch (`vx_simd.c`)

* On startup (`pthread_once`), `vx_simd_detect()` populates `const vx_simd_ops_t *`:
  * **`x86_64`:** Checks CPUID leaf `7` (`EBX` bit `5`, AVX2) **and** `XGETBV` XCR0 state (`OSXSAVE` YMM state enabled) before selecting `VX_SIMD_AVX2`. `src/vx_simd_avx2.c` is compiled separately with `-mavx2` (MSVC `/arch:AVX2`), keeping AVX2 instructions out of all other object files.
  * **`aarch64`:** Dispatches `VX_SIMD_NEON` ([src/vx_simd_neon.c](../src/vx_simd_neon.c)).
  * **Fallback & Parity Override:** `VEX_SIMD_FORCE=scalar|avx2|neon` overrides selection for cross-ISA bit-exact verification (`tests/test_simd_parity.c`).

---

## 6. WAL Durability, Background Tiering & `mmap` Fault Guards

### 6.1 Directory Layout, Exclusive Lock & Rotating WAL (`vx_wal.c`)

Opening a directory initializes and protects files under strict lock order (`manifest_mu -> write_mu`):
* `<dir>/LOCK` — Permanent non-blocking exclusive OS lock (`flock(LOCK_EX | LOCK_NB)` on POSIX, `LockFileEx` on Windows).
* `wal_NNNNNN.log` — Numbered append-only WAL segments with 32B `VXWL02` header (`hdr_crc32`) and CRC32-framed `VXW2` records (`QUERY`, `PUT_ROW`, `QUERY_PARAMS`, `TX_BATCH`). Auto-rotates at `VX_WAL_DEFAULT_MAX_BYTES` (`64 MiB`), auto-heals truncated tail frames on crash recovery, and prunes segments whose `max_lsn <= manifest.checkpoint_lsn`.

### 6.2 Atomic `MANIFEST` (`VXMAN02`), Background Flusher & Compactor

* `MANIFEST` records schema definitions, index metadata, `checkpoint_lsn`, monotonic `next_seg_id`, and live segment/generation tuples inside a CRC32-protected binary payload written with the 4-step durability sequence (`tmp -> fdatasync -> rename -> fsync(dir_fd)`).
* **Background Tiering (`vx_flusher.c`, `vx_compact.c`):** When `hot_bytes` approaches `max_memory_bytes` (or on `db.checkpoint()`), sealed hot chunks flush to L0 `.vx` segments + companion `.idx` files while concurrent post-flush writes rotate into a fresh WAL segment (`vx_wal_mgr_rotate_for_checkpoint()`). Compaction merges overlapping/high-tombstone segments and marks retired `.vx`/`.del`/`.idx` files with `unlink_on_destroy` so files are unlinked only once the last pinned reader/Arrow view calls `vx_owner_release()`.

### 6.3 `SIGBUS` / Win32 SEH `mmap` Guards (`vx_mmap_guard.c`)

Because cold segments and `.idx` files are accessed via `mmap`, external truncation or I/O faults during cold reads are bracketed by TLS `sigsetjmp`/`siglongjmp` POSIX `SIGBUS` handlers (or Win32 SEH `__try`/`__except`) in `src/vx_mmap_guard.c`, surfacing a structured `VX_ERR_IO` / `VexError` cleanly instead of crashing the Python host process.
