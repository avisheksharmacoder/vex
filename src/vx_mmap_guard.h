#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "vx_types.h"

typedef struct vx_mmap_fault_info {
    bool      faulted;     /* true iff a hardware/truncation mmap fault was caught */
    uintptr_t fault_addr;  /* faulting virtual address (si_addr / ExceptionInformation[1]) */
    int32_t   os_code;     /* POSIX si_code (BUS_ADRERR/BUS_OBJERR) or Win32 NTSTATUS */
} vx_mmap_fault_info_t;

/* Guarded callback contract:
 *   - MUST NOT acquire locks that won't be released, allocate untracked heap memory,
 *     or invoke Python C-API functions while executing.
 *   - Safe operations: reading/scanning mmap'd .vx / .idx pages, copying values into
 *     caller-owned buffers or rewound scratch arenas, SIMD filtering/reductions. */
typedef vx_status_t (*vx_mmap_guarded_fn)(void *ctx);

/* Installs the process-wide SIGBUS / VEH handler once (idempotent; also called lazily). */
vx_status_t vx_mmap_guard_init(void);

/* Executes `fn(ctx)` inside a thread-local, nestable mmap I/O fault guard.
 *   - If `opt_map_base != NULL && opt_map_len > 0`, catches only faults whose address
 *     lies within [opt_map_base, opt_map_base + opt_map_len).
 *   - If `opt_map_base == NULL`, catches any mmap I/O/truncation fault on this thread.
 * Returns VX_ERR_IO on caught mmap fault (populating *out_fault if non-NULL),
 * otherwise returns the exact vx_status_t returned by fn(ctx). */
vx_status_t vx_mmap_guarded_call(vx_mmap_guarded_fn fn, void *ctx,
                                 const void *opt_map_base, size_t opt_map_len,
                                 vx_mmap_fault_info_t *out_fault);

/* Convenience helper: safely copies `len` bytes from an mmap'd source into `dst`. */
vx_status_t vx_mmap_safe_memcpy(void *dst, const void *src, size_t len,
                                const void *opt_map_base, size_t opt_map_len,
                                vx_mmap_fault_info_t *out_fault);

