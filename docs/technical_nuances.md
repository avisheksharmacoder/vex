# Technical Nuances & Systems Engineering Decisions

This document captures low-level systems engineering decisions, invariants, and OS/sanitizer mechanics inside **Vex V2.0**.

---

## 1. Robin Hood Hashing vs. Chained & Linear-Probing Maps

In [src/vx_rhmap.c](../src/vx_rhmap.c), hot primary-key indexes use open-addressing Robin Hood hashing with backward-shift deletion across 128 independent COW shards:

```text
Insertion (Displacing "Rich" by "Poor"):
Slot:       0     1     2     3     4
Key:       [A]   [B]   [C]   ---   ---
PSL:        1     2     1     0     0

Insert [D] (Ideal home = Slot 0):
  Slot 0 -> [A] PSL 1 vs [D] PSL 1 -> probe
  Slot 1 -> [B] PSL 2 vs [D] PSL 2 -> probe
  Slot 2 -> [C] PSL 1 vs [D] PSL 3 -> Swap [D] and [C], continue placing [C] (PSL 2) at Slot 3
```

### 1.1 Backward-Shift Deletion & Zero Sentinels
* Deletions shift subsequent displaced slots (`psl > 1`) backward by one position until hitting `psl == 0` or `psl == 1`, avoiding tombstone pollution without whole-table rehashes.
* Hot slots track occupancy via `psl == 0` empty vs `psl >= 1` occupied, while cold segment `vx_seg_pk_slot_t` records mark empty via `row_idx == VX_PK_SLOT_EMPTY` (`UINT32_MAX`, [src/vx_seg_fmt.h](../src/vx_seg_fmt.h))—so **all 64-bit unsigned keys (including `0` and `UINT64_MAX`) are valid keys** across both tiers.

---

## 2. Eliminating False Sharing in Epoch-Based Reclamation (`vx_ebr.c`)

In multi-core CPUs managing memory in 64-byte coherence cachelines, packing reader thread slots into adjacent bytes causes false sharing whenever parallel query threads enter/exit EBR read sections simultaneously.

In [src/vx_ebr.c](../src/vx_ebr.c), each reader slot is explicitly aligned to `VX_EBR_CACHELINE` (`64` bytes):

```c
typedef struct vx_ebr_slot {
    alignas(64) atomic_uint_fast64_t pinned_epoch;
    atomic_int in_use;
    uint8_t    _pad[64 - sizeof(atomic_uint_fast64_t) - sizeof(atomic_int)];
} vx_ebr_slot_t;
```

* Because `pinned_epoch` on slot `i` sits in its own cacheline separate from slot `i+1` and from global `g_ebr.epoch`, concurrent analytical threads enter `vx_ebr_enter()` / `vx_ebr_leave()` without cross-core MESI invalidations.

---

## 3. Epoch-Based Reclamation vs. Hazard Pointers & Slot Recycling

| Property | Hazard Pointers | Vex V2 EBR (`vx_ebr.c`) |
| :--- | :--- | :--- |
| **Catalog Acquisition** | Atomic RMW + fence per node/pointer dereference | Single pin (`vx_ebr_enter`), `vx_owner_retain(&cat->hdr)`, unpin (`vx_ebr_leave`) |
| **Long Query Safety** | Re-validates pointers repeatedly | `vx_owner_t` atomic refcounts keep chunks/segments pinned after leaving EBR |
| **Ephemeral Thread Reuse** | Fixed per-thread leak hazard without cleanup | 1,024 slots acquired by CAS on `in_use`, released by `pthread_key_create` destructor (`vx_ebr_thread_exit_cb`) |
| **OOM-Safe Retirement** | Heap allocation failure can leak | 256-node pre-allocated emergency pool (`VX_EBR_EM_NODES`) backs `vx_ebr_retire()` |

---

## 4. Crash-Proof V2 Persistence (`MANIFEST` / `.vx` / `.del` / `wal_*.log`)

Writing a file and calling `rename()` directly leaves a crash window where metadata points to unflushed file data blocks.

### 4.1 The 4-Step Durable Publish Protocol ([src/vx_seg.c](../src/vx_seg.c), [src/vx_manifest.c](../src/vx_manifest.c))
Every `.vx` segment, `.del` tombstone sidecar, `.idx` secondary index, and `MANIFEST` update follows the strict durability sequence:
1. Write full payload + IEEE 802.3 CRC32 footer/header checksums into a `.tmp` staging file.
2. Call `fdatasync(fd)` (Windows `_commit` / `FlushFileBuffers`) so file blocks hit storage before directory pointers change.
3. Atomically `rename()` `.tmp` over the target path (`MANIFEST` becomes live only after all referenced `.vx`, `.del`, and `.idx` files are durable).
4. `fsync(dir_fd)` the database directory so the directory entry survives sudden power loss.

On recovery, `vx_manifest_recover()` mounts only the validated `MANIFEST`, sweeps leftover `.tmp` or unreferenced orphan files, replays only frames with `lsn > manifest.checkpoint_lsn` across ascending `wal_*.log` segments, and auto-heals (truncates) any torn tail record (`VXW2`) caused by an interrupted write.

### 4.2 `SIGBUS` / Win32 SEH Fault Containment ([src/vx_mmap_guard.c](../src/vx_mmap_guard.c))
Cold `.vx` and `.idx` reads dereference `mmap` regions directly. If external storage faults or truncations occur mid-read, `vx_mmap_guard.c` traps `SIGBUS` (via thread-local `sigsetjmp`/`siglongjmp`) or Windows SEH structured exceptions and converts the fault into `VX_ERR_IO` / `VexError` without terminating the process.

---

## 5. ThreadSanitizer ASLR & ASan `SIGBUS` Handling on Linux

### 5.1 TSan High-Entropy ASLR Workaround
On Linux `x86_64`, ThreadSanitizer requires binaries and mappings inside its fixed virtual-address window. High-entropy PIE ASLR (`0x5...` / `0x7...`) can abort at startup with `FATAL: ThreadSanitizer: unexpected memory mapping`.

In [Makefile](../Makefile), `check-tsan` automatically disables ASLR per process via `setarch`:
```makefile
SETARCH := $(shell command -v setarch >/dev/null 2>&1 && echo "setarch $$(uname -m) -R")

check-tsan:
	...
	$(SETARCH) ./$(BUILD_DIR)/test_tsan_c_core
```

### 5.2 `SIGBUS` Testing Under AddressSanitizer
Because `tests/test_sigbus_guard.c` installs a real `SIGBUS` `sigaction` handler, `make check-sigbus` runs under ASan with `ASAN_OPTIONS=allow_user_segv_handler=1:handle_sigbus=0` so ASan forwards `SIGBUS` cleanly to Vex's mmap guard handler.
