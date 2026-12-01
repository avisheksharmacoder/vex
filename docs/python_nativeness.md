# Python Nativeness & Zero-Copy Interop

**Vex** is engineered from the ground up as an in-process CPython C-API extension (`vex._vex`) compiled directly against the unified V2.0 C11 engine (`src/` with `-DVEX_V2_ENGINE=1`)—zero external daemons, zero TCP sockets, and zero IPC serialization.

---

## 1. Unified In-Process C-Extension Architecture

```text
+-------------------------------------------------------------------+
|                      CPython Process (3.11–3.15 / 3.14t)          |
+-------------------------------------------------------------------+
|  import vex                                                       |
|  db = vex.open("./data", max_memory_bytes=64*1024*1024)           |
|                                                                   |
|  +-----------------------+      +------------------------------+  |
|  | Python Types (vex_py.c)| ---> | CPython C-API & Arrow Layer  |  |
|  | - Database / tx()      |      | - Py_BEGIN_ALLOW_THREADS     |  |
|  | - Transaction (RYOW)   |      | - PEP 3118 Py_buffer         |  |
|  | - Result               |      | - Arrow C Schema/Stream/Array|  |
|  | - ColumnView           |      | - PEP 489/573 & Critical Sec.|  |
|  +-----------------------+      +------------------------------+  |
|                                                |                  |
|                                                v                  |
|                                 +------------------------------+  |
|                                 | Vex V2.0 C11 Core (src/)     |  |
|                                 | - Hot RAM + Cold mmap (.vx)  |  |
|                                 | - EBR COW Catalog + OCC TX   |  |
|                                 | - Streaming Vector Pipeline  |  |
|                                 +------------------------------+  |
+-------------------------------------------------------------------+
```

---

## 2. GIL-Free Execution & Free-Threaded Python Support

Every database engine boundary drops the Python GIL via `Py_BEGIN_ALLOW_THREADS` / `Py_END_ALLOW_THREADS`:
* `vex.open()` (directory lock acquisition, `MANIFEST`/`.vx` `mmap` mount, WAL recovery)
* `db.q()` / `tx.q()` (lexing, binding, planning, streaming/spilling execution, WAL commit)
* `db.put()` / `tx.put()` (structured row writes into Hot RAM + WAL or active transaction RYOW buffer)
* `db.checkpoint()`, `db.stats()`, `db._verify_all_segments_crc()`, `tx.commit()`, `tx.rollback()`, and `db.close()`

### Free-Threaded (`3.14t`/`3.15t`) & Subinterpreter Safety
* **PEP 489 & PEP 573:** Uses multi-phase module initialization (`Py_mod_exec`) and per-module state (`VexModState`) with zero mutable global Python state.
* **`Py_MOD_GIL_NOT_USED` & `Py_MOD_PER_INTERPRETER_GIL_SUPPORTED`:** Declares native no-GIL compatibility; per-transaction lifetimes use `Py_BEGIN_CRITICAL_SECTION` guards, `Result` lazily stitches multi-batch columns under `flat_mu` (`vx_result_t`), and `Database` uses an atomic `op_state` close gate (`vex_db_enter()` / `vex_db_leave()`) so `db.close()` waits cleanly for in-flight threads before teardown.

---

## 3. Zero-Copy Exports: PEP 3118 & Arrow C Interfaces

### 3.1 PEP 3118 Buffer Protocol (`ColumnView`)

For numeric (`i64` `"q"`, `u64` `"Q"`, `f64` `"d"`) and boolean (`"?"`) columns, `ColumnView` implements `__buffer__` (`vex_colview_getbuffer` in [python/vex_py.c](../python/vex_py.c)) and `.np()`:

```python
res = db.q("orders price, quantity")

# Read-only 1D NumPy ndarray view over 64B-aligned C memory
prices_np = res["price"].np()

# Standard Python memoryview
qty_mv = memoryview(res["quantity"])
```

* Under the hood, `vex_colview_create()` acquires a contiguous `vx_vec_t` via `vx_result_get_contiguous_col()`:
  * When `res.nbatches <= 1`, this returns the underlying batch buffer **zero-copy**.
  * When `res.nbatches > 1`, `flat_arena` lazily stitches multi-batch chunks into a contiguous 1D array on first `ColumnView` access (thread-safe via `flat_mu`).
* `ColumnView` exposes immutable `shape`/`strides` pointers on `Py_buffer`, refuses `PyBUF_WRITABLE` cleanly with `BufferError`, and rejects buffer export on `str` columns cleanly (`TypeError` — use `.to_list()` or Arrow StringView).

### 3.2 Zero-Copy Arrow C Data & C Stream ([python/vex_arrow.c](../python/vex_arrow.c))

For multi-batch results and string columns without intermediate stitching or Python object boxing, `Result` and `ColumnView` implement standard Arrow C PyCapsules directly in C (with zero `pyarrow` build/runtime dependency):

* `res.__arrow_c_schema__()` $\to$ `ArrowSchema` capsule
* `res.__arrow_c_stream__()` $\to$ `ArrowArrayStream` capsule (yields each `vx_res_batch_t` directly chunk-by-chunk, zero-copy)
* `col.__arrow_c_array__()` $\to$ `(ArrowSchema, ArrowArray)` tuple

`VX_TYPE_STR` exports natively as 16-byte **Arrow StringView (`"vz"`)**, exposing `vx_strview_t` values and `vx_strpool_t` variadic buffers directly to Polars, PyArrow, and DuckDB, while numeric/bool null validity bitmaps (`1 = valid, 0 = null`) match Arrow's validity buffer polarity bit-for-bit.

---

## 4. Lifetime Pinning Across Python, NumPy & Arrow

Exporting raw C buffers introduces UAF risk if the caller drops `Result` or closes `db` while a NumPy array or Arrow table still references the memory. Vex prevents UAF through atomic `vx_owner_t` reference counting:

```mermaid
graph TD
    Consumer["NumPy ndarray / memoryview / Arrow consumer"] -->|Py_buffer.obj or Capsule release| Holder["PyVexColumnView or Arrow private_data"]
    Holder -->|Py_INCREF res_obj + vx_owner_retain| VecOwner["vx_vec_t.owner / vx_result_t.hdr (vx_owner_t)"]
    VecOwner -->|Retains backing storage| Backing["Hot vx_chunk_t / flat_arena / Cold mmap .vx"]
```

Even if the caller executes:
```python
res = db.q("orders price")
arr = res["price"].np()
del res
db.close()
```
the C buffers stay alive until the last Python `memoryview`, `numpy.ndarray`, or Arrow capsule consumer releases its reference, triggering `vx_owner_release()`.

---

## 5. Fast-Path Structured Ingestion (`db.put`)

To avoid VQL string formatting and parsing overhead during structured ingestion, `db.put()` inspects Python dict entries directly via `PyDict_Next`, converts Python `None`, `bool`, `int`, `float`, and UTF-8 `str` into `vx_val_t` structs, and calls `vx_db_put_row()` with the GIL released:

```python
db.put("orders", {"id": 101, "user_id": 42, "amount": 99.5, "paid": True})
```

---

## 6. Parameterized Bindings & Optimistic Transactions

### Parameterized Queries (`$param`)
```python
res = db.q(
    "users[age >= $min, country == $country] name, age",
    min=50.0,
    country="IN",
)
```
Keyword arguments bind directly into `vx_param_t` values with zero string interpolation.

### Optimistic ACID Transactions (`with db.tx():`)
```python
with vex.open("./bank_db") as db:
    with db.tx() as tx:
        tx.put("accounts", {"id": 1, "balance": 900})
        # Concurrent db.q(...) on the same thread automatically shares this TLS transaction
```
Uncommitted writes stay visible inside the transaction (RYOW). Exiting cleanly commits atomically (`VX_WAL_OP_TX_BATCH`); raising an exception rolls back cleanly; write-set conflicts raise `vex.VexConflictError`.

---

## 7. Directory-Based Context Management & PEP 561 Typing

* `vex.open(path=None, *, max_memory_bytes=0, work_mem_bytes=..., wal_sync=True)` opens or creates a V2 database directory (`os.PathLike` supported; `path=None` creates an isolated temporary directory removed on `close()`). Legacy V1 kwargs (`workers`, `chunk_rows`, `max_readers`, `flush_interval_us`, `fsync`) remain accepted for backward compatibility.
* Vex ships [vex/py.typed](../vex/py.typed) and [vex/\_\_init\_\_.pyi](../vex/__init__.pyi) for `mypy`, `pyright`, and IDE type checking:
  ```python
  import vex

  with vex.open("./analytics_db") as db:
      stats = db.stats()
      print(f"LSN: {stats['lsn']}, Checkpointed: {stats['checkpoint_lsn']}, Segments: {stats['n_cold_segments']}")
  ```
