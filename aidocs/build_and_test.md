# Build, Sanitize & Test Commands (`V2.0` Unified)

> [!CAUTION]
> Always respect [docs/testing_policy.md](../docs/testing_policy.md): keep test/benchmark datasets `<= 50 MB` and use tight `max_memory_bytes` / `work_mem_bytes` knobs to trigger eviction and spilling.

## 1. Quick Verification Commands ([Makefile](../Makefile))

Run `make help` to print all supported targets. Object files are isolated per sanitizer flavor under `build/obj/{release,asan,asan_plain,tsan}` (or `build/obj/cli` if `CFLAGS` is overridden on the command line).

```bash
# Default C11 static/shared artifacts + full core/sanitizer/V2 checks
make lib
make -j4 check
make -j4 check-v2

# Build CPython vex._vex extension (-DVEX_V2_ENGINE=1) & run V2 Python test suites
make build-py
make check-py
```

### Individual `check` Sub-Targets

```bash
make check-crc32   # IEEE 802.3 CRC32 unit check (tests/test_crc32.c)
make check-sigbus  # SIGBUS / mmap truncation guard test (tests/test_sigbus_guard.c under ASan handle_sigbus=0)
make check-simd    # Cross-ISA SIMD parity check: avx2 vs scalar (tests/test_simd_parity.c)
make check-asan    # ASan + UBSan + LSan suites (test_oom_sweep with -DVEX_ENABLE_OOM_INJECT=1, test_v2_db, test_v2_exec)
make check-tsan    # ThreadSanitizer multi-thread C core test (tests/test_tsan_c_core.c under setarch -R)
make -j4 check-v2  # Compiles and executes all 24 tests/test_v2_*.c binaries
```

---

## 2. Compiler Flag & Sanitizer Caveats

* **AVX2 Isolation Rule:** [Makefile](../Makefile) and [setup.py](../setup.py) compile `src/vx_simd_avx2.c` separately with `-mavx2` (MSVC `/arch:AVX2`). Do not inject `-mavx2` or `-march=native` globally into non-AVX2 translation units.
* **Linux TSan ASLR Mapping:** On Linux `x86_64`, TSan can abort with `FATAL: ThreadSanitizer: unexpected memory mapping` when high-entropy PIE ASLR is active. [Makefile](../Makefile) wraps TSan execution automatically with `setarch $(uname -m) -R`.
* **SIGBUS Handler under ASan:** `tests/test_sigbus_guard.c` installs a `SIGBUS` `sigaction` handler, so `check-sigbus` runs with `ASAN_OPTIONS=allow_user_segv_handler=1:handle_sigbus=0` (and `LSAN_OPTIONS` leak suppression where `siglongjmp` skips teardown).
* **Custom `CFLAGS` Override:** Passing `CFLAGS=...` on the `make` CLI changes `OBJ_SUBDIR` to `cli` and overrides `Makefile` base flags—use default `make` targets unless intentionally testing custom flags.

---

## 3. Python Extension & Tooling Tests

* **In-place build & package tests (pass `PYTHON=/path/to/python` to override default `python3`):**
  ```bash
  make build-py
  make check-py
  ```
  `make check-py` runs pytest across [test_core.py](../tests/test_core.py), [test_arrow_interop.py](../tests/test_arrow_interop.py), [test_v2_cli.py](../tests/test_v2_cli.py), and [test_crash_loop.py](../tests/test_crash_loop.py). *(Expect `test_crash_loop.py` to take several minutes because it performs repeated crash/restart cycles.)*
* **Build sdist / wheel:**
  ```bash
  make wheel
  ```
* **CLI REPL & Studios:**
  ```bash
  make repl     # Opens python3 -m vex.cli repl
  make gui-web  # Builds extension and launches vex.web_studio
  make gui      # Builds extension and launches python/vex_gui.py (requires tkinter)
  ```
* **Verify SIMD isolation in compiled `.so`:**
  ```bash
  objdump -d src/vx_exec.o | grep -E "ymm|zmm|vp|vmask"   # Expect no output; AVX2 belongs only in vx_simd_avx2.o
  ```

---

## 4. Legacy / Unwired Artifacts Warning

* **Do NOT run legacy V1 Makefile/fuzz expectations:** Legacy `include/` headers, removed V1 Makefile targets (`test-mem`, `test-m*-mem`, `test-m*-race`, `fuzz-parser`, `fuzz-wal`), and old V1-era Python tests ([test_m6_python.py](../tests/test_m6_python.py)–[test_m10_audit.py](../tests/test_m10_audit.py), [test_cli.py](../tests/test_cli.py), [test_gui.py](../tests/test_gui.py), `fuzz/fuzz_*.c`) have not been ported to V2 `src/` APIs (`fuzz/fuzz_*.c` still uses removed V1 symbols like `vx_parse()` and `vx_wal_rec_t`). See [aidocs/current_status.md](current_status.md) for current verification details and open caveats.
