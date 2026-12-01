#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <pthread.h>
#include <sched.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "vx_ebr.h"
#include "vx_alloc.h"

#define VX_EBR_CACHELINE  64u
#define VX_EBR_INACTIVE   UINT64_MAX
#define VX_EBR_MAX_SLOTS  1024u
#define VX_EBR_EM_NODES   256u

typedef struct vx_ebr_slot {
    alignas(VX_EBR_CACHELINE) atomic_uint_fast64_t pinned_epoch;
    atomic_int in_use;
    uint8_t    _pad[VX_EBR_CACHELINE - sizeof(atomic_uint_fast64_t) - sizeof(atomic_int)];
} vx_ebr_slot_t;

typedef struct vx_ebr_node {
    void               *ptr;
    void              (*reclaim_fn)(void *);
    uint64_t            retire_epoch;
    bool                from_pool;
    struct vx_ebr_node *next;
} vx_ebr_node_t;

typedef struct vx_ebr_global {
    pthread_once_t        init_once;
    pthread_key_t         tls_key;

    alignas(VX_EBR_CACHELINE) atomic_uint_fast64_t epoch;
    alignas(VX_EBR_CACHELINE) atomic_size_t        max_slot_used;

    vx_ebr_slot_t         slots[VX_EBR_MAX_SLOTS];

    pthread_mutex_t       ret_mu;
    vx_ebr_node_t        *ret_head;
    vx_ebr_node_t        *ret_tail;

    vx_ebr_node_t         em_pool[VX_EBR_EM_NODES];
    bool                  em_used[VX_EBR_EM_NODES];
} vx_ebr_global_t;

static vx_ebr_global_t g_ebr = {
    .init_once     = PTHREAD_ONCE_INIT,
    .epoch         = 1ULL,
    .max_slot_used = 0u,
    .ret_mu        = PTHREAD_MUTEX_INITIALIZER
};

static _Thread_local vx_ebr_slot_t *tls_ebr_slot  = NULL;
static _Thread_local uint32_t       tls_ebr_depth = 0u;

static void vx_ebr_thread_exit_cb(void *arg) {
    vx_ebr_slot_t *slot = (vx_ebr_slot_t *)arg;
    if (!slot) return;
    atomic_store_explicit(&slot->pinned_epoch, VX_EBR_INACTIVE, memory_order_release);
    atomic_store_explicit(&slot->in_use, 0, memory_order_release);
}

static void vx_ebr_init_once_cb(void) {
    for (size_t i = 0; i < VX_EBR_MAX_SLOTS; ++i) {
        atomic_init(&g_ebr.slots[i].pinned_epoch, VX_EBR_INACTIVE);
        atomic_init(&g_ebr.slots[i].in_use, 0);
    }
    (void)pthread_key_create(&g_ebr.tls_key, vx_ebr_thread_exit_cb);
}

static vx_ebr_slot_t *vx_ebr_acquire_slot(void) {
    (void)pthread_once(&g_ebr.init_once, vx_ebr_init_once_cb);
    vx_ebr_slot_t *slot = tls_ebr_slot;
    if (slot) return slot;

    for (size_t pass = 0; pass < 4u; ++pass) {
        for (size_t i = 0; i < VX_EBR_MAX_SLOTS; ++i) {
            int expected = 0;
            if (atomic_compare_exchange_strong_explicit(&g_ebr.slots[i].in_use,
                                                        &expected, 1,
                                                        memory_order_acq_rel,
                                                        memory_order_relaxed)) {
                atomic_store_explicit(&g_ebr.slots[i].pinned_epoch, VX_EBR_INACTIVE,
                                      memory_order_release);
                size_t cur_max = atomic_load_explicit(&g_ebr.max_slot_used, memory_order_relaxed);
                while (i + 1u > cur_max) {
                    if (atomic_compare_exchange_weak_explicit(&g_ebr.max_slot_used,
                                                              &cur_max, i + 1u,
                                                              memory_order_release,
                                                              memory_order_relaxed)) {
                        break;
                    }
                }
                tls_ebr_slot = &g_ebr.slots[i];
                (void)pthread_setspecific(g_ebr.tls_key, tls_ebr_slot);
                return tls_ebr_slot;
            }
        }
    }
    return NULL;
}

static uint64_t vx_ebr_min_pinned_epoch(void) {
    (void)pthread_once(&g_ebr.init_once, vx_ebr_init_once_cb);
    size_t   n          = atomic_load_explicit(&g_ebr.max_slot_used, memory_order_acquire);
    uint64_t min_pinned = VX_EBR_INACTIVE;

    for (size_t i = 0; i < n; ++i) {
        uint64_t pe = atomic_load_explicit(&g_ebr.slots[i].pinned_epoch, memory_order_acquire);
        if (pe < min_pinned) min_pinned = pe;
    }
    return min_pinned;
}

static vx_ebr_node_t *vx_ebr_alloc_node_locked(void) {
    vx_ebr_node_t *node = (vx_ebr_node_t *)malloc(sizeof(*node));
    if (node) {
        memset(node, 0, sizeof(*node));
        return node;
    }
    for (size_t i = 0; i < VX_EBR_EM_NODES; ++i) {
        if (!g_ebr.em_used[i]) {
            g_ebr.em_used[i] = true;
            memset(&g_ebr.em_pool[i], 0, sizeof(g_ebr.em_pool[i]));
            g_ebr.em_pool[i].from_pool = true;
            return &g_ebr.em_pool[i];
        }
    }
    return NULL;
}

static void vx_ebr_free_reclaim_list(vx_ebr_node_t *list) {
    while (list) {
        vx_ebr_node_t *next = list->next;
        void (*fn)(void *)  = list->reclaim_fn;
        void *ptr           = list->ptr;
        bool from_pool      = list->from_pool;

        if (!from_pool) {
            free(list);
        } else {
            size_t idx = (size_t)(list - g_ebr.em_pool);
            pthread_mutex_lock(&g_ebr.ret_mu);
            g_ebr.em_used[idx] = false;
            pthread_mutex_unlock(&g_ebr.ret_mu);
        }
        if (fn && ptr) fn(ptr);
        list = next;
    }
}

void vx_ebr_enter(void) {
    vx_ebr_slot_t *slot = vx_ebr_acquire_slot();
    if (!slot) return;
    if (tls_ebr_depth++ > 0u) return;

    uint64_t e = atomic_load_explicit(&g_ebr.epoch, memory_order_acquire);
    /* seq_cst RMW guarantees pinned_epoch visibility before caller loads published_cat */
    (void)atomic_exchange_explicit(&slot->pinned_epoch, e, memory_order_seq_cst);
}

void vx_ebr_leave(void) {
    if (!tls_ebr_slot || tls_ebr_depth == 0u) return;
    if (--tls_ebr_depth > 0u) return;

    atomic_store_explicit(&tls_ebr_slot->pinned_epoch, VX_EBR_INACTIVE, memory_order_release);
}

void vx_ebr_retire(void *ptr, void (*reclaim_fn)(void *)) {
    if (!ptr || !reclaim_fn) return;
    (void)pthread_once(&g_ebr.init_once, vx_ebr_init_once_cb);

    /* Advance global epoch with seq_cst so all readers entering later observe new root */
    uint64_t prev_ep   = atomic_fetch_add_explicit(&g_ebr.epoch, 1ULL, memory_order_seq_cst);
    uint64_t min_pin   = vx_ebr_min_pinned_epoch();

    vx_ebr_node_t *ready_head = NULL;
    vx_ebr_node_t *ready_tail = NULL;
    const bool     fast_safe  = (prev_ep < min_pin);
    bool           reclaim_now = fast_safe;

    pthread_mutex_lock(&g_ebr.ret_mu);

    vx_ebr_node_t *prev = NULL;
    vx_ebr_node_t *cur  = g_ebr.ret_head;
    while (cur) {
        vx_ebr_node_t *nxt = cur->next;
        if (cur->retire_epoch < min_pin) {
            if (prev) prev->next = nxt;
            else      g_ebr.ret_head = nxt;
            if (cur == g_ebr.ret_tail) g_ebr.ret_tail = prev;

            cur->next = NULL;
            if (!ready_tail) { ready_head = ready_tail = cur; }
            else             { ready_tail->next = cur; ready_tail = cur; }
        } else {
            prev = cur;
        }
        cur = nxt;
    }

    if (!reclaim_now) {
        vx_ebr_node_t *node = vx_ebr_alloc_node_locked();
        if (node) {
            node->ptr          = ptr;
            node->reclaim_fn   = reclaim_fn;
            node->retire_epoch = prev_ep;
            node->next         = NULL;
            if (!g_ebr.ret_tail) { g_ebr.ret_head = g_ebr.ret_tail = node; }
            else                 { g_ebr.ret_tail->next = node; g_ebr.ret_tail = node; }
        } else {
            /* Emergency fallback if both malloc and static pool are exhausted */
            reclaim_now = true;
        }
    }

    pthread_mutex_unlock(&g_ebr.ret_mu);

    vx_ebr_free_reclaim_list(ready_head);

    if (reclaim_now) {
        if (!fast_safe) {
            while (prev_ep >= vx_ebr_min_pinned_epoch()) {
                sched_yield();
            }
        }
        reclaim_fn(ptr);
    }
}

void vx_ebr_quiesce(void) {
    (void)pthread_once(&g_ebr.init_once, vx_ebr_init_once_cb);
    (void)atomic_fetch_add_explicit(&g_ebr.epoch, 1ULL, memory_order_seq_cst);
    uint64_t min_pin = vx_ebr_min_pinned_epoch();

    vx_ebr_node_t *ready_head = NULL;
    vx_ebr_node_t *ready_tail = NULL;

    pthread_mutex_lock(&g_ebr.ret_mu);
    vx_ebr_node_t *prev = NULL;
    vx_ebr_node_t *cur  = g_ebr.ret_head;
    while (cur) {
        vx_ebr_node_t *nxt = cur->next;
        if (cur->retire_epoch < min_pin) {
            if (prev) prev->next = nxt;
            else      g_ebr.ret_head = nxt;
            if (cur == g_ebr.ret_tail) g_ebr.ret_tail = prev;

            cur->next = NULL;
            if (!ready_tail) { ready_head = ready_tail = cur; }
            else             { ready_tail->next = cur; ready_tail = cur; }
        } else {
            prev = cur;
        }
        cur = nxt;
    }
    pthread_mutex_unlock(&g_ebr.ret_mu);

    vx_ebr_free_reclaim_list(ready_head);
}
