# =============================================================================
# Vex v2.0 — Production C11 Build & Sanitizer Verification Makefile
# =============================================================================
CC        ?= cc
AR        ?= ar
PYTHON    ?= python3
BUILD_DIR ?= build

UNAME_S := $(shell uname -s)
UNAME_M := $(shell uname -m)

ifeq ($(filter x86_64 amd64 AMD64,$(UNAME_M)),$(UNAME_M))
  ARCH := x86_64
else ifeq ($(filter aarch64 arm64 ARM64,$(UNAME_M)),$(UNAME_M))
  ARCH := arm64
else
  ARCH := generic
endif

# --- Mandatory Portable Flags (preserved even when CI overrides CFLAGS) ---
BASE_CPPFLAGS := -Isrc -I. -MMD -MP
ifeq ($(UNAME_S),Linux)
  BASE_CPPFLAGS += -D_GNU_SOURCE
  ASAN_LEAK_OPT := detect_leaks=1:
  SETARCH       := $(shell setarch $(UNAME_M) -R true >/dev/null 2>&1 && echo "setarch $(UNAME_M) -R")
else
  ASAN_LEAK_OPT := detect_leaks=0:
  SETARCH       :=
endif

BASE_CFLAGS := -std=c11 -fno-fast-math -pthread
WARN_CFLAGS := -Wall -Wextra -Wshadow -Wstrict-prototypes -Werror=implicit-function-declaration
LDLIBS      := -pthread -lm

# --- Core Engine Sources (M11–M18 V2 C11 Engine) ---
CORE_SRCS := \
	src/vx_arena.c \
	src/vx_art.c \
	src/vx_batch.c \
	src/vx_batch_compact.c \
	src/vx_builtin.c \
	src/vx_chunk.c \
	src/vx_compact.c \
	src/vx_crc32.c \
	src/vx_db.c \
	src/vx_delmap.c \
	src/vx_ebr.c \
	src/vx_enc.c \
	src/vx_exec.c \
	src/vx_flusher.c \
	src/vx_grace_join.c \
	src/vx_idx.c \
	src/vx_lexer.c \
	src/vx_manifest.c \
	src/vx_mmap_guard.c \
	src/vx_op_filter.c \
	src/vx_op_hj_probe.c \
	src/vx_op_project.c \
	src/vx_op_scan.c \
	src/vx_op_slice.c \
	src/vx_parser.c \
	src/vx_pipeline.c \
	src/vx_plan.c \
	src/vx_rhmap.c \
	src/vx_seg.c \
	src/vx_simd.c \
	src/vx_sink_hash_agg.c \
	src/vx_sink_hj_build.c \
	src/vx_sink_result.c \
	src/vx_sink_sort.c \
	src/vx_sink_topk.c \
	src/vx_src_hash_agg.c \
	src/vx_str.c \
	src/vx_tx.c \
	src/vx_wal.c

SIMD_ARCH_SRC :=
ifeq ($(ARCH),x86_64)
  SIMD_ARCH_SRC := src/vx_simd_avx2.c
else ifeq ($(ARCH),arm64)
  SIMD_ARCH_SRC := src/vx_simd_neon.c
endif
CORE_SRCS += $(SIMD_ARCH_SRC)

# --- Build Flavors (isolated object trees unless CFLAGS overridden on CLI) ---
CLI_CFLAGS_SET := $(filter command line,$(origin CFLAGS))

ifeq ($(CLI_CFLAGS_SET),)
  REL_OBJ        := $(BUILD_DIR)/obj/release
  ASAN_OBJ       := $(BUILD_DIR)/obj/asan
  ASAN_PLAIN_OBJ := $(BUILD_DIR)/obj/asan_plain
  TSAN_OBJ       := $(BUILD_DIR)/obj/tsan

  REL_FLAGS        := -O3 -fvisibility=hidden $(WARN_CFLAGS)
  ASAN_FLAGS       := -O1 -g -fno-omit-frame-pointer \
                      -fsanitize=address,undefined -fno-sanitize-recover=all \
                      -DVEX_ENABLE_OOM_INJECT=1 -DVEX_ENABLE_FAILPOINTS=1 $(WARN_CFLAGS)
  ASAN_PLAIN_FLAGS := -O1 -g -fno-omit-frame-pointer \
                      -fsanitize=address,undefined -fno-sanitize-recover=all \
                      -DVEX_ENABLE_FAILPOINTS=1 $(WARN_CFLAGS)
  TSAN_FLAGS       := -O1 -g -fno-omit-frame-pointer \
                      -fsanitize=thread $(WARN_CFLAGS)
else
  REL_OBJ        := $(BUILD_DIR)/obj/cli
  ASAN_OBJ       := $(BUILD_DIR)/obj/cli
  ASAN_PLAIN_OBJ := $(BUILD_DIR)/obj/cli
  TSAN_OBJ       := $(BUILD_DIR)/obj/cli

  REL_FLAGS        := $(CFLAGS)
  ASAN_FLAGS       := $(CFLAGS)
  ASAN_PLAIN_FLAGS := $(CFLAGS)
  TSAN_FLAGS       := $(CFLAGS)
endif

# --- Isolated AVX2 Rule (NEVER leaks -mavx2 into non-dispatched TUs) ---
SIMD_EXTRA :=
ifeq ($(ARCH),x86_64)
$(BUILD_DIR)/obj/%/src/vx_simd_avx2.o: SIMD_EXTRA := -mavx2
endif

# --- Object Lists ---
REL_CORE_OBJS        := $(patsubst %.c,$(REL_OBJ)/%.o,$(CORE_SRCS))
ASAN_CORE_OBJS       := $(patsubst %.c,$(ASAN_OBJ)/%.o,$(CORE_SRCS))
ASAN_PLAIN_CORE_OBJS := $(patsubst %.c,$(ASAN_PLAIN_OBJ)/%.o,$(CORE_SRCS))
TSAN_CORE_OBJS       := $(patsubst %.c,$(TSAN_OBJ)/%.o,$(CORE_SRCS))

SIMD_LEAF_SRCS := src/vx_simd.c $(SIMD_ARCH_SRC)
ASAN_SIMD_OBJS := $(patsubst %.c,$(ASAN_OBJ)/%.o,$(SIMD_LEAF_SRCS))

ASAN_SIGBUS_OBJS := $(ASAN_OBJ)/src/vx_mmap_guard.o
ASAN_CRC_OBJS    := $(ASAN_OBJ)/src/vx_crc32.o

# --- Static Library & Release-Gate Binaries ---
LIBVEX            := $(BUILD_DIR)/libvex.a
LIBVEX_ASAN       := $(BUILD_DIR)/libvex_asan.a
LIBVEX_ASAN_PLAIN := $(BUILD_DIR)/libvex_asan_plain.a
BIN_OOM_SWEEP   := $(BUILD_DIR)/test_oom_sweep
BIN_TSAN_CORE   := $(BUILD_DIR)/test_tsan_c_core
BIN_SIGBUS      := $(BUILD_DIR)/test_sigbus_guard
BIN_SIMD_PARITY := $(BUILD_DIR)/test_simd_parity
BIN_CRC32       := $(BUILD_DIR)/test_crc32

# --- Full V2 Module Test Suites ---
V2_OOM_TESTS := \
	test_v2_db \
	test_v2_exec \
	test_v2_idx \
	test_v2_m12_ops \
	test_v2_plan

V2_PLAIN_TESTS := \
	test_v2_abi \
	test_v2_art \
	test_v2_bg \
	test_v2_enc \
	test_v2_filter_project \
	test_v2_grace_join \
	test_v2_hash_agg_builtin \
	test_v2_hash_join \
	test_v2_idx_plan \
	test_v2_m11 \
	test_v2_manifest \
	test_v2_num_simd \
	test_v2_pipeline \
	test_v2_seg \
	test_v2_seg_man_fmt \
	test_v2_sort \
	test_v2_str_simd \
	test_v2_tx \
	test_v2_wal

V2_OOM_BINS   := $(addprefix $(BUILD_DIR)/,$(V2_OOM_TESTS))
V2_PLAIN_BINS := $(addprefix $(BUILD_DIR)/,$(V2_PLAIN_TESTS))

.PHONY: all lib clean help \
        test_oom_sweep test_tsan_c_core test_sigbus_guard test_simd_parity test_crc32 \
        check check-asan check-tsan check-sigbus check-simd check-crc32 check-v2 \
        $(V2_OOM_TESTS) $(V2_PLAIN_TESTS) \
        build-py check-py wheel repl gui gui-web

all: lib

lib: $(LIBVEX)

$(LIBVEX): $(REL_CORE_OBJS)
	@mkdir -p $(dir $@)
	rm -f $@ && $(AR) rcs $@ $^

$(LIBVEX_ASAN): $(ASAN_CORE_OBJS)
	@mkdir -p $(dir $@)
	rm -f $@ && $(AR) rcs $@ $^

$(LIBVEX_ASAN_PLAIN): $(ASAN_PLAIN_CORE_OBJS)
	@mkdir -p $(dir $@)
	rm -f $@ && $(AR) rcs $@ $^

# --- Build-Only Targets (matched directly by .github/workflows/release.yml) ---
test_oom_sweep:    $(BIN_OOM_SWEEP)
test_tsan_c_core:  $(BIN_TSAN_CORE)
test_sigbus_guard: $(BIN_SIGBUS)
test_simd_parity:  $(BIN_SIMD_PARITY)
test_crc32:        $(BIN_CRC32)

$(BIN_OOM_SWEEP): $(ASAN_CORE_OBJS) $(ASAN_OBJ)/tests/test_oom_sweep.o
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(ASAN_FLAGS) $^ $(LDFLAGS) $(LDLIBS) -o $@

$(BIN_TSAN_CORE): $(TSAN_CORE_OBJS) $(TSAN_OBJ)/tests/test_tsan_c_core.o
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(TSAN_FLAGS) $^ $(LDFLAGS) $(LDLIBS) -o $@

$(BIN_SIGBUS): $(ASAN_SIGBUS_OBJS) $(ASAN_OBJ)/tests/test_sigbus_guard.o
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(ASAN_FLAGS) $^ $(LDFLAGS) $(LDLIBS) -o $@

$(BIN_SIMD_PARITY): $(ASAN_SIMD_OBJS) $(ASAN_OBJ)/tests/test_simd_parity.o
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(ASAN_FLAGS) $^ $(LDFLAGS) $(LDLIBS) -o $@

$(BIN_CRC32): $(ASAN_CRC_OBJS) $(ASAN_OBJ)/tests/test_crc32.o
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(ASAN_FLAGS) $^ $(LDFLAGS) $(LDLIBS) -o $@

# --- Additional V2 Module Test Targets ---
$(V2_OOM_TESTS): %: $(BUILD_DIR)/%
$(V2_PLAIN_TESTS): %: $(BUILD_DIR)/%

$(V2_OOM_BINS): $(BUILD_DIR)/%: $(ASAN_OBJ)/tests/%.o $(LIBVEX_ASAN)
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(ASAN_FLAGS) $^ $(LDFLAGS) $(LDLIBS) -o $@

$(V2_PLAIN_BINS): $(BUILD_DIR)/%: $(ASAN_PLAIN_OBJ)/tests/%.o $(LIBVEX_ASAN_PLAIN)
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CFLAGS) $(ASAN_PLAIN_FLAGS) $^ $(LDFLAGS) $(LDLIBS) -o $@

# --- Flavor Pattern Compilation Rules ---
ifeq ($(CLI_CFLAGS_SET),)
$(REL_OBJ)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CPPFLAGS) $(BASE_CFLAGS) $(REL_FLAGS) $(SIMD_EXTRA) -c $< -o $@

$(ASAN_OBJ)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CPPFLAGS) $(BASE_CFLAGS) $(ASAN_FLAGS) $(SIMD_EXTRA) -c $< -o $@

$(ASAN_PLAIN_OBJ)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CPPFLAGS) $(BASE_CFLAGS) $(ASAN_PLAIN_FLAGS) $(SIMD_EXTRA) -c $< -o $@

$(TSAN_OBJ)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CPPFLAGS) $(BASE_CFLAGS) $(TSAN_FLAGS) $(SIMD_EXTRA) -c $< -o $@
else
$(BUILD_DIR)/obj/cli/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(BASE_CPPFLAGS) $(BASE_CFLAGS) $(CFLAGS) $(SIMD_EXTRA) -c $< -o $@
endif

# --- Executable Verification Suites ---
check-crc32: $(BIN_CRC32)
	ASAN_OPTIONS="$(ASAN_LEAK_OPT)abort_on_error=1" ./$(BIN_CRC32)

check-sigbus: $(BIN_SIGBUS)
	ASAN_OPTIONS="$(ASAN_LEAK_OPT)abort_on_error=1:handle_sigbus=0:allow_user_segv_handler=1" ./$(BIN_SIGBUS)

check-simd: $(BIN_SIMD_PARITY)
	ASAN_OPTIONS="$(ASAN_LEAK_OPT)abort_on_error=1" ./$(BIN_SIMD_PARITY)

check-asan: $(BIN_OOM_SWEEP)
	ASAN_OPTIONS="$(ASAN_LEAK_OPT)abort_on_error=1:strict_string_checks=1" \
	UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
	./$(BIN_OOM_SWEEP)

check-tsan: $(BIN_TSAN_CORE)
	TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1" \
	$(SETARCH) ./$(BIN_TSAN_CORE)

check-v2: $(V2_OOM_BINS) $(V2_PLAIN_BINS)
	@for bin in $(V2_OOM_BINS) $(V2_PLAIN_BINS); do \
		echo "=== Running $$bin ==="; \
		ASAN_OPTIONS="$(ASAN_LEAK_OPT)abort_on_error=1:handle_sigbus=0:allow_user_segv_handler=1" \
		UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
		VEX_RUN_OOM_SWEEP=1 \
		./$$bin || exit 1; \
	done

check: check-crc32 check-sigbus check-simd check-asan check-tsan

# --- Python Extension Build, Tests & Studio Entry Points ---
build-py:
	$(PYTHON) setup.py build_ext --inplace

check-py: build-py
	PYTHONPATH=. $(PYTHON) -m pytest -v tests/test_core.py tests/test_arrow_interop.py tests/test_v2_cli.py tests/test_crash_loop.py

wheel:
	uv build --wheel --out-dir dist

repl:
	PYTHONPATH=.:python $(PYTHON) -m vex.cli $(WAL)

gui:
	PYTHONPATH=.:python $(PYTHON) python/vex_gui.py

gui-web:
	PYTHONPATH=. $(PYTHON) -m vex.web_studio

clean:
	rm -rf $(BUILD_DIR)

help:
	@echo "Vex v2.0 Targets (detected OS=$(UNAME_S), ARCH=$(ARCH)):"
	@echo "  make lib           Build release static library build/libvex.a (isolated -mavx2)"
	@echo "  make check-crc32   Build & run slice-by-8 IEEE CRC32 parity test (ASan+UBSan)"
	@echo "  make check-sigbus  Build & run SIGBUS mmap truncation recovery test (ASan+UBSan)"
	@echo "  make check-simd    Build & run AVX2/NEON vs scalar SIMD parity harness (ASan+UBSan)"
	@echo "  make check-asan    Build & run exhaustive OOM injection sweep (ASan+UBSan+LSan)"
	@echo "  make check-tsan    Build & run pure-C ThreadSanitizer core torture"
	@echo "  make check         Run release-gate C verification suites"
	@echo "  make check-v2      Build & run all 24 V2 C11 unit/integration suites (ASan+UBSan+LSan+OOM)"
	@echo "  make build-py      Build vex._vex CPython extension in-place (-DVEX_V2_ENGINE=1)"
	@echo "  make check-py      Build & run V2 Python unit, Arrow, CLI & crash-loop tests"
	@echo "  make wheel         Build Python wheel via uv"
	@echo "  make clean         Remove build/ directory"

# Automatic header dependency tracking
ALL_DEPS := $(wildcard $(BUILD_DIR)/obj/*/*/*.d $(BUILD_DIR)/obj/*/*/*/*.d)
-include $(ALL_DEPS)
