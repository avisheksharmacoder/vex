# Current Codebase Status, Known Issues & Roadmap Gaps

This document tracks the verified state of the repository as of **2026-12-01** across V2 C11 engine modules, CPython (`vex._vex`) bindings, build/CI workflows, observed test results, VQL syntax status, and remaining caveats.

---

## 1. Completed V2 Milestones (`docs/v2/34`–`39` & Python/Executor Wiring)

* **V2 Parser, Optimizer & Streaming Executor ([src/vx_exec.h](../src/vx_exec.h), [src/vx_exec.c](../src/vx_exec.c), [src/vx_parser.c](../src/vx_parser.c), [src/vx_plan.c](../src/vx_plan.c)):**
  * Completed V2 `vx_parser_parse_and_bind()`, `vx_db_query()`, `vx_db_put_row()`, COW mutation replay (`vx_exec_apply_cow_mutation()`), and `vx_db_open_ex()` ([src/vx_db.c](../src/vx_db.c)).
  * Lowered logical/physical plans onto the 4,096-row streaming pipeline (`vx_pipeline_execute()`), covering PK point lookups, Robin Hood Hash / ART secondary index scans, Grace Hash Join, HashAgg, Top-K, External Sort, and `?` box-drawing explain (`"plan"` 1-row `vx_result_t`).
  * Added optional `table_col_ids` mapping on `vx_result_cfg_t` ([src/vx_result.h](../src/vx_result.h)) and deferred-column materialization (`vx_batch_materialize_col()`) in `vx_res_sink_consume()` ([src/vx_sink_result.c](../src/vx_sink_result.c)) so bare scans materialize payload columns without errors.
  * Propagated implicit `SELECT *` `required_cols` through `vx_parser.c` (`bind_pipeline`) and `vx_plan.c` (`vx_plan_optimize()`), and unified unpiped/piped single-stage filter & aggregate disambiguation via `pipe_push_disambiguated_stage()`.
* **V2 CPython Bindings & Packaging ([setup.py](../setup.py), [python/vex_py.c](../python/vex_py.c), [python/vex_arrow.c](../python/vex_arrow.c)):**
  * Switched [setup.py](../setup.py) to `-DVEX_V2_ENGINE=1`, dropped V1 `src/vx_spsc.c` / `src/vx_log.c` / `src/vx_wmesh.c`, added `src/vx_batch.c`, and rebuilt `vex._vex` in-place for CPython 3.14.
  * Wired [python/vex_py.c](../python/vex_py.c) to V2 APIs (`vx_db_open_ex`, `vx_db_query`, `vx_db_put_row`, `vx_tx_*`, `vx_result_get_contiguous_col`, `vx_simd_detect()->isa_name`), removing V1 `vx_normalize_query()` and `vx_substitute_params()`.
  * Enabled zero-copy `Result` (`vx_owner_t` refcounting, row-tuple indexing `res[int]`, `to_dicts()`, batch iterator, `__arrow_c_schema__`/`__arrow_c_stream__`) and `ColumnView` (V2 `1 = valid` polarity `has_nulls`, PEP 3118 `np()`/`memoryview()` including empty views, `__arrow_c_array__` with `&res->hdr` aux-owner pinning), plus native `vx_tx_t` transactions with TLS `with db.tx():` routing and closed-DB safety.
  * Updated [vex/studio_core.py](../vex/studio_core.py) to read `last_res.dtypes` instead of `last_res[i].dtype`.
* **Build System, SIMD Parity & CI Targets (`docs/v2/39`):**
  * Updated [Makefile](../Makefile) with flavor-isolated object trees (`release`, `asan`, `asan_plain`, `tsan`), isolated `-mavx2` on `src/vx_simd_avx2.c`, CI `CFLAGS` override support, release-gate targets (`lib`, `check`, `check-v2`, `test_oom_sweep`, `test_sigbus_guard`, `test_simd_parity`, `test_crc32`, `test_tsan_c_core`), and Python targets (`build-py`, `check-py`).
  * Added cross-ISA SIMD parity suite [tests/test_simd_parity.c](../tests/test_simd_parity.c) and V2 Python unit suite [tests/test_core.py](../tests/test_core.py).
  * Updated [.github/workflows/ci.yml](../.github/workflows/ci.yml), [.github/workflows/release.yml](../.github/workflows/release.yml), and [pyproject.toml](../pyproject.toml) (`cibuildwheel` test command set to `tests/test_core.py tests/test_v2_cli.py`).
* **CLI, Storage, Indexes, CRC32 (`docs/v2/34`–`37`):**
  * [vex/cli.py](../vex/cli.py), [src/vx_crc32.c](../src/vx_crc32.c), [src/vx_platform_win32.h](../src/vx_platform_win32.h), companion `.idx` retirement, `<dir>/LOCK` acquisition before `MANIFEST` load/sweep, and `vx_db_verify_all_segments_crc()` remain in place and active.

---

## 2. Observed Verification Baseline (2026-12-01)

* **Release Build & AVX2/Symbol Isolation:**
  * `make clean && make -j4 lib`: passed; `objdump -d` across `build/obj/release/` confirmed zero AVX2 instructions outside `vx_simd_avx2.o`.
  * `python setup.py build_ext --inplace` (CPython `3.14.7`): compiled cleanly with zero warnings, `vex.simd_backend() == "avx2"`, zero AVX2 leaks outside `vx_simd_avx2.o`, and zero V1 symbols (`vx_spsc`/`vx_log`/`vx_wmesh`/`vx_snap`) in `vex._vex`.
* **C11 Sanitizer & V2 Suites (`make -j4 check && make -j4 check-v2`):**
  * **Release-gate C suites (`make check`):** `check-crc32`, `check-sigbus` (`ASAN_OPTIONS=...:handle_sigbus=0:allow_user_segv_handler=1`), `check-simd` (`tests/test_simd_parity.c`), `check-asan` (`tests/test_oom_sweep.c`), and `check-tsan` (`tests/test_tsan_c_core.c` under `setarch x86_64 -R`) all passed.
  * **All 24 V2 module suites (`make check-v2`):** Passed under ASan + UBSan + LSan (`detect_leaks=1`), including exhaustive `-DVEX_ENABLE_OOM_INJECT=1` sweeps on `test_v2_db`, `test_v2_exec`, `test_v2_idx`, `test_v2_m12_ops`, and `test_v2_plan`.
* **V2 Python Suites (CPython `3.14.7`, `gil_disabled=0`):**
  * **33/33 passed** across [tests/test_core.py](../tests/test_core.py) (`4/4`, incl. 5,000-row multi-batch stitching and closed-DB `Transaction` safety), [tests/test_arrow_interop.py](../tests/test_arrow_interop.py) (`3/3`, PyArrow `25.0.1` + Polars `2.1.0` + DuckDB `2.0.0` + NumPy `2.5.2`), [tests/test_v2_cli.py](../tests/test_v2_cli.py) (`6/6` against real V2 engine), and [tests/test_crash_loop.py](../tests/test_crash_loop.py) (`20/20` deterministic failpoint crash loops).

---

## 3. Known Caveats & Remaining Follow-Ups

1. **Free-Threaded & Table-Level OCC Stress (`tests/test_tsan_313t_torture.py`):**
   * On CPython `3.14.7` (`gil_disabled=0`), `test_tsan_313t_torture.py` ran without thread/data errors (`errors == []`) but failed `assert stats["tx_commits"] > 0` (`0 == tx_commits`) because V2 `vx_db_tx_has_write_conflict()` checks OCC conflicts at **table granularity** while `churn_worker` continuously mutates the same `acct` table across 4 tight threads.
   * Free-threaded (`3.14t`/`3.15t`) interpreter testing, `mypy --strict`, `pyright`, macOS ARM64/x64, and Windows MSVC SEH builds are not present on the local Linux host and remain gated by CI runners.
2. **V1-Era Fuzzers & Legacy Python Suites:**
   * [fuzz/fuzz_parser.c](../fuzz/fuzz_parser.c) and [fuzz/fuzz_wal.c](../fuzz/fuzz_wal.c) still reference removed V1 C symbols (`vx_parse`, `vx_wal_rec_t`) and have not been ported to `vx_parser_parse_and_bind()` / `vx_wal_read_next_frame()`.
   * Legacy V1 Python test suites ([tests/test_cli.py](../tests/test_cli.py), [tests/test_gui.py](../tests/test_gui.py), [tests/test_m6_python.py](../tests/test_m6_python.py), [tests/test_m7_p0.py](../tests/test_m7_p0.py), [tests/test_m9_release.py](../tests/test_m9_release.py), [tests/test_m10_audit.py](../tests/test_m10_audit.py)) still assert V1-only formats/metrics (`app.wal.snap`, `PLAN:`, `logs_emitted`, `dead_rows`, bounded `seq[1:3] = ...` slice mutations) rather than V2 behavior.
3. **Priority 2 Backlog ([docs/vql_simplification.md](../docs/vql_simplification.md)):**
   * Optional VQL syntax cleanup (consolidating overloaded punctuation `&`/`+`/`++`, `[...]`, `{...}`, `:`, `|=`, `-=`) remains deferred backlog.

---

## 4. Future V3 Drafts (`docs/v3/`)

`docs/v3/` contains early design documents for a planned v3.0 roadmap. **No v3 code exists in the repository.**
