#pragma once
#include <stddef.h>

/* ============================================================================
 * V2 Process-Wide Epoch-Based Reclamation (EBR)
 *
 * Lock-free reader critical section (`vx_ebr_enter` / `vx_ebr_leave`) protects
 * short-lived pointer loads (e.g., `db->published_cat` -> `vx_owner_retain`)
 * without heap allocations on the read path.
 * ============================================================================ */
void vx_ebr_enter(void);
void vx_ebr_leave(void);
void vx_ebr_retire(void *ptr, void (*reclaim_fn)(void *));

/* Best-effort reclamation sweep of retired objects past all active reader
 * epochs (safe to invoke during vx_db_close()). */
void vx_ebr_quiesce(void);

