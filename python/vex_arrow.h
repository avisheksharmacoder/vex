#pragma once
#define PY_SSIZE_T_CLEAN
#include <Python.h>

#ifdef VEX_V2_ENGINE
#include "vx_result.h"

PyObject *vex_result_arrow_c_schema(vx_result_t *res);
PyObject *vex_result_arrow_c_stream(vx_result_t *res, PyObject *requested_schema);
PyObject *vex_colview_arrow_c_array(const vx_vec_t *vec, const char *col_name,
                                    vx_owner_t *aux_owner, PyObject *requested_schema);
#else
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include "vx_db.h"

/* Thread-safe, GIL-free atomic refcounted owner around V1 vx_result_t.
 * Arrow consumers (PyArrow C++, Polars Rust, DuckDB) may invoke release()
 * from non-Python threads without holding the GIL. */
typedef struct vex_res_box {
    _Atomic uint64_t refcnt;
    vx_result_t     *res;
} vex_res_box_t;

static inline vex_res_box_t *vex_res_box_new(vx_result_t *res) {
    if (!res) return NULL;
    vex_res_box_t *b = (vex_res_box_t *)calloc(1u, sizeof(*b));
    if (!b) return NULL;
    atomic_init(&b->refcnt, 1ULL);
    b->res = res;
    return b;
}

static inline vex_res_box_t *vex_res_box_retain(vex_res_box_t *b) {
    if (b) {
        atomic_fetch_add_explicit(&b->refcnt, 1ULL, memory_order_relaxed);
    }
    return b;
}

static inline void vex_res_box_release(vex_res_box_t *b) {
    if (!b) return;
#if defined(__SANITIZE_THREAD__)
    if (atomic_fetch_sub_explicit(&b->refcnt, 1ULL, memory_order_acq_rel) == 1ULL) {
        vx_result_free(b->res);
        free(b);
    }
#else
    if (atomic_fetch_sub_explicit(&b->refcnt, 1ULL, memory_order_release) == 1ULL) {
        atomic_thread_fence(memory_order_acquire);
        vx_result_free(b->res);
        free(b);
    }
#endif
}

PyObject *vex_result_arrow_c_schema(const vx_result_t *res);
PyObject *vex_result_arrow_c_stream(vex_res_box_t *box, PyObject *requested_schema);
PyObject *vex_colview_arrow_c_array(vex_res_box_t *box, uint32_t col_idx,
                                    PyObject *requested_schema);
#endif
