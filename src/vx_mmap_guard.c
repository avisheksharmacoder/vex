#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <string.h>
#include "vx_mmap_guard.h"

static inline bool vx_addr_in_range(uintptr_t addr, uintptr_t base, size_t len) {
    if (base == 0u || len == 0u) return true; /* wildcard guard */
    return addr >= base && (addr - base) < (uintptr_t)len;
}

/* ============================================================================
 * Branch A: POSIX (Linux / macOS) — SA_SIGINFO SIGBUS + sigsetjmp + pthread TSD
 * ============================================================================ */
#if !defined(_WIN32)
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>

typedef struct vx_mmap_frame {
    struct vx_mmap_frame *prev;
    sigjmp_buf            jmp;
    uintptr_t             map_base;
    size_t                map_len;
    volatile sig_atomic_t active;
    volatile uint32_t     unwound;
    volatile uintptr_t    fault_addr;
    volatile int32_t      os_code;
} vx_mmap_frame_t;

static pthread_once_t   g_guard_once    = PTHREAD_ONCE_INIT;
static pthread_key_t    g_frame_key;
static int              g_guard_init_rc = 0;
static struct sigaction g_prev_sigbus;
static _Atomic uint32_t g_active_guards = 0;

static bool vx_sigbus_is_mmap_fault(int si_code) {
    if (si_code == BUS_ADRERR || si_code == BUS_OBJERR) return true;
#ifdef BUS_MCEERR_AR
    if (si_code == BUS_MCEERR_AR) return true;
#endif
    return false;
}

static void vx_sigbus_chain(int sig, siginfo_t *info, void *uctx) {
    if ((g_prev_sigbus.sa_flags & SA_SIGINFO) && g_prev_sigbus.sa_sigaction) {
        g_prev_sigbus.sa_sigaction(sig, info, uctx);
        return;
    }
    if (g_prev_sigbus.sa_handler == SIG_IGN) {
        return;
    }
    if (g_prev_sigbus.sa_handler && g_prev_sigbus.sa_handler != SIG_DFL) {
        g_prev_sigbus.sa_handler(sig);
        return;
    }
    /* Restore default disposition and re-raise so unguarded faults terminate cleanly */
    struct sigaction dfl;
    memset(&dfl, 0, sizeof(dfl));
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    (void)sigaction(SIGBUS, &dfl, NULL);
    (void)raise(SIGBUS);
}

static void vx_sigbus_handler(int sig, siginfo_t *info, void *uctx) {
    /* Fast exit with zero TSD reads if no Vex thread currently holds a guard */
    if (atomic_load_explicit(&g_active_guards, memory_order_acquire) == 0u) {
        vx_sigbus_chain(sig, info, uctx);
        return;
    }

    if (!info || !vx_sigbus_is_mmap_fault(info->si_code)) {
        vx_sigbus_chain(sig, info, uctx);
        return;
    }

    const uintptr_t  faddr   = (uintptr_t)info->si_addr;
    vx_mmap_frame_t *frame   = (vx_mmap_frame_t *)pthread_getspecific(g_frame_key);
    uint32_t         unwound = 0u;

    /* Walk nested stack frames to find the innermost matching active guard */
    while (frame) {
        if (frame->active) {
            unwound++;
            if (vx_addr_in_range(faddr, frame->map_base, frame->map_len)) {
                frame->active     = 0; /* prevent double-fault loop */
                frame->unwound    = unwound;
                frame->fault_addr = faddr;
                frame->os_code    = (int32_t)info->si_code;
                siglongjmp(frame->jmp, 1);
            }
        }
        frame = frame->prev;
    }

    vx_sigbus_chain(sig, info, uctx);
}

static void vx_mmap_guard_init_once(void) {
    if (pthread_key_create(&g_frame_key, NULL) != 0) {
        g_guard_init_rc = -1;
        return;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = vx_sigbus_handler;
    sa.sa_flags     = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);

    if (sigaction(SIGBUS, &sa, &g_prev_sigbus) != 0) {
        (void)pthread_key_delete(g_frame_key);
        g_guard_init_rc = -1;
        return;
    }
    g_guard_init_rc = 0;
}

vx_status_t vx_mmap_guard_init(void) {
    pthread_once(&g_guard_once, vx_mmap_guard_init_once);
    return (g_guard_init_rc == 0) ? VX_OK : VX_ERR_IO;
}

vx_status_t vx_mmap_guarded_call(vx_mmap_guarded_fn fn, void *ctx,
                                 const void *opt_map_base, size_t opt_map_len,
                                 vx_mmap_fault_info_t *out_fault) {
    if (out_fault) memset(out_fault, 0, sizeof(*out_fault));
    if (!fn) return VX_ERR_INVALID;

    vx_status_t init_st = vx_mmap_guard_init();
    if (init_st != VX_OK) return init_st;

    vx_mmap_frame_t frame;
    frame.prev       = (vx_mmap_frame_t *)pthread_getspecific(g_frame_key);
    frame.map_base   = (uintptr_t)opt_map_base;
    frame.map_len    = opt_map_len;
    frame.active     = 0;
    frame.unwound    = 1u;
    frame.fault_addr = 0;
    frame.os_code    = 0;

    volatile vx_status_t rc = VX_OK;

    /* savemask = 1 restores thread signal mask (unblocks SIGBUS) on siglongjmp */
    if (sigsetjmp(frame.jmp, 1) == 0) {
        frame.active = 1;
        atomic_signal_fence(memory_order_release);
        (void)pthread_setspecific(g_frame_key, &frame);
        atomic_fetch_add_explicit(&g_active_guards, 1u, memory_order_release);
        atomic_signal_fence(memory_order_seq_cst);

        rc = fn(ctx);

        atomic_signal_fence(memory_order_seq_cst);
        frame.active = 0;
        (void)pthread_setspecific(g_frame_key, frame.prev);
        atomic_fetch_sub_explicit(&g_active_guards, 1u, memory_order_acq_rel);
        return rc;
    }

    /* Landed here via siglongjmp from vx_sigbus_handler */
    frame.active = 0;
    (void)pthread_setspecific(g_frame_key, frame.prev);
    uint32_t dec = frame.unwound ? frame.unwound : 1u;
    atomic_fetch_sub_explicit(&g_active_guards, dec, memory_order_acq_rel);

    if (out_fault) {
        out_fault->faulted    = true;
        out_fault->fault_addr = frame.fault_addr;
        out_fault->os_code    = frame.os_code;
    }
    return VX_ERR_IO;
}

/* ============================================================================
 * Branch B: Windows MSVC — Native Structured Exception Handling (__try/__except)
 * ============================================================================ */
#elif defined(_MSC_VER)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

static DWORD vx_win32_seh_filter(EXCEPTION_POINTERS *ep, uintptr_t map_base, size_t map_len,
                                 vx_mmap_fault_info_t *fault_out) {
    if (!ep || !ep->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    const EXCEPTION_RECORD *er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_IN_PAGE_ERROR) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    uintptr_t faddr   = (er->NumberParameters >= 2) ? (uintptr_t)er->ExceptionInformation[1] : 0u;
    int32_t   nt_stat = (er->NumberParameters >= 3) ? (int32_t)er->ExceptionInformation[2]   : 0;

    if (!vx_addr_in_range(faddr, map_base, map_len)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    if (fault_out) {
        fault_out->faulted    = true;
        fault_out->fault_addr = faddr;
        fault_out->os_code    = nt_stat;
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

vx_status_t vx_mmap_guard_init(void) {
    return VX_OK; /* MSVC SEH requires no global handler registration */
}

vx_status_t vx_mmap_guarded_call(vx_mmap_guarded_fn fn, void *ctx,
                                 const void *opt_map_base, size_t opt_map_len,
                                 vx_mmap_fault_info_t *out_fault) {
    if (out_fault) memset(out_fault, 0, sizeof(*out_fault));
    if (!fn) return VX_ERR_INVALID;

    vx_mmap_fault_info_t local_fault;
    memset(&local_fault, 0, sizeof(local_fault));

    vx_status_t rc = VX_OK;
    __try {
        rc = fn(ctx);
    } __except (vx_win32_seh_filter(GetExceptionInformation(),
                                    (uintptr_t)opt_map_base, opt_map_len, &local_fault)) {
        if (out_fault) *out_fault = local_fault;
        return VX_ERR_IO;
    }
    return rc;
}

/* ============================================================================
 * Branch C: Windows MinGW / GCC — Vectored Exception Handler + TLS + setjmp
 * ============================================================================ */
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <setjmp.h>
#include <stdatomic.h>
#include <windows.h>

typedef struct vx_veh_frame {
    struct vx_veh_frame *prev;
    jmp_buf              jmp;
    uintptr_t            map_base;
    size_t               map_len;
    volatile LONG        active;
    volatile uint32_t    unwound;
    volatile uintptr_t   fault_addr;
    volatile int32_t     os_code;
} vx_veh_frame_t;

static INIT_ONCE        g_veh_once      = INIT_ONCE_STATIC_INIT;
static DWORD            g_veh_tls       = TLS_OUT_OF_INDEXES;
static PVOID            g_veh_handle    = NULL;
static _Atomic uint32_t g_active_guards = 0;

static LONG CALLBACK vx_win32_veh_handler(EXCEPTION_POINTERS *ep) {
    if (atomic_load_explicit(&g_active_guards, memory_order_acquire) == 0u) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (!ep || !ep->ExceptionRecord ||
        ep->ExceptionRecord->ExceptionCode != EXCEPTION_IN_PAGE_ERROR) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const EXCEPTION_RECORD *er = ep->ExceptionRecord;
    uintptr_t faddr   = (er->NumberParameters >= 2) ? (uintptr_t)er->ExceptionInformation[1] : 0u;
    int32_t   nt_stat = (er->NumberParameters >= 3) ? (int32_t)er->ExceptionInformation[2]   : 0;

    vx_veh_frame_t *frame   = (vx_veh_frame_t *)TlsGetValue(g_veh_tls);
    uint32_t        unwound = 0u;
    while (frame) {
        if (frame->active) {
            unwound++;
            if (vx_addr_in_range(faddr, frame->map_base, frame->map_len)) {
                frame->active     = 0;
                frame->unwound    = unwound;
                frame->fault_addr = faddr;
                frame->os_code    = nt_stat;
                longjmp(frame->jmp, 1);
            }
        }
        frame = frame->prev;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static BOOL CALLBACK vx_veh_init_once(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    g_veh_tls = TlsAlloc();
    if (g_veh_tls == TLS_OUT_OF_INDEXES) return FALSE;
    g_veh_handle = AddVectoredExceptionHandler(1u, vx_win32_veh_handler);
    if (!g_veh_handle) {
        TlsFree(g_veh_tls);
        g_veh_tls = TLS_OUT_OF_INDEXES;
        return FALSE;
    }
    return TRUE;
}

vx_status_t vx_mmap_guard_init(void) {
    return InitOnceExecuteOnce(&g_veh_once, vx_veh_init_once, NULL, NULL) ? VX_OK : VX_ERR_IO;
}

vx_status_t vx_mmap_guarded_call(vx_mmap_guarded_fn fn, void *ctx,
                                 const void *opt_map_base, size_t opt_map_len,
                                 vx_mmap_fault_info_t *out_fault) {
    if (out_fault) memset(out_fault, 0, sizeof(*out_fault));
    if (!fn) return VX_ERR_INVALID;

    vx_status_t init_st = vx_mmap_guard_init();
    if (init_st != VX_OK) return init_st;

    vx_veh_frame_t frame;
    frame.prev       = (vx_veh_frame_t *)TlsGetValue(g_veh_tls);
    frame.map_base   = (uintptr_t)opt_map_base;
    frame.map_len    = opt_map_len;
    frame.active     = 0;
    frame.unwound    = 1u;
    frame.fault_addr = 0;
    frame.os_code    = 0;

    volatile vx_status_t rc = VX_OK;
    if (setjmp(frame.jmp) == 0) {
        frame.active = 1;
        TlsSetValue(g_veh_tls, &frame);
        atomic_fetch_add_explicit(&g_active_guards, 1u, memory_order_release);

        rc = fn(ctx);

        frame.active = 0;
        TlsSetValue(g_veh_tls, frame.prev);
        atomic_fetch_sub_explicit(&g_active_guards, 1u, memory_order_acq_rel);
        return rc;
    }

    frame.active = 0;
    TlsSetValue(g_veh_tls, frame.prev);
    uint32_t dec = frame.unwound ? frame.unwound : 1u;
    atomic_fetch_sub_explicit(&g_active_guards, dec, memory_order_acq_rel);

    if (out_fault) {
        out_fault->faulted    = true;
        out_fault->fault_addr = frame.fault_addr;
        out_fault->os_code    = frame.os_code;
    }
    return VX_ERR_IO;
}
#endif

/* ============================================================================
 * Shared Safe-Memcpy Helper
 * ============================================================================ */
typedef struct vx_safe_copy_ctx {
    void       *dst;
    const void *src;
    size_t      len;
} vx_safe_copy_ctx_t;

static vx_status_t vx_safe_copy_fn(void *raw) {
    vx_safe_copy_ctx_t *c = (vx_safe_copy_ctx_t *)raw;
    if (c->len > 0) memcpy(c->dst, c->src, c->len);
    return VX_OK;
}

vx_status_t vx_mmap_safe_memcpy(void *dst, const void *src, size_t len,
                                const void *opt_map_base, size_t opt_map_len,
                                vx_mmap_fault_info_t *out_fault) {
    if (out_fault) memset(out_fault, 0, sizeof(*out_fault));
    if (len == 0) return VX_OK;
    if (!dst || !src) return VX_ERR_INVALID;
    vx_safe_copy_ctx_t c = { .dst = dst, .src = src, .len = len };
    return vx_mmap_guarded_call(vx_safe_copy_fn, &c, opt_map_base, opt_map_len, out_fault);
}

