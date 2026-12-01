#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if defined(_WIN32)
#include <fcntl.h>
#else
#include <dirent.h>
#include <pthread.h>
#include <unistd.h>
#endif

#include "vx_db.h"
#include "vx_exec.h"
#include "vx_result.h"
#include "vx_simd.h"
#include "vx_str.h"
#include "vx_tx.h"
#include "vex_arrow.h"

#ifndef VEX_V2_ENGINE
#error "python/vex_py.c requires -DVEX_V2_ENGINE=1"
#endif

/* ============================================================================
 * 1. CPython 3.11..3.15t Portability Shims
 * ============================================================================ */
#ifndef Py_BEGIN_CRITICAL_SECTION
#define Py_BEGIN_CRITICAL_SECTION(op) {
#define Py_END_CRITICAL_SECTION()     }
#endif

#if PY_VERSION_HEX < 0x030B0000
static inline PyObject *Py_NewRef_compat(PyObject *o) { Py_INCREF(o); return o; }
#undef  Py_NewRef
#define Py_NewRef(o) Py_NewRef_compat((PyObject *)(o))
#endif

#if PY_VERSION_HEX < 0x03090000
static inline PyObject *Py_XNewRef_compat(PyObject *o) { Py_XINCREF(o); return o; }
#undef  Py_XNewRef
#define Py_XNewRef(o) Py_XNewRef_compat((PyObject *)(o))
#elif !defined(Py_XNewRef)
#define Py_XNewRef(o) Py_XNewRef((PyObject *)(o))
#endif

#define VX_PY_MAX_COLS    64U
#define VX_PY_STACK_PARAM 32U

/* ============================================================================
 * 2. Per-Module State (Zero Process-Global Mutable State - PEP 489 + PEP 573)
 * ============================================================================ */
typedef struct VexModState {
    PyTypeObject *db_type;
    PyTypeObject *tx_type;
    PyTypeObject *result_type;
    PyTypeObject *result_iter_type;
    PyTypeObject *colview_type;
    PyObject     *vex_error;
    PyObject     *vex_conflict_error;
} VexModState;

static inline VexModState *vex_state_from_type(PyTypeObject *tp) {
    PyObject *mod = PyType_GetModule(tp);
    return mod ? (VexModState *)PyModule_GetState(mod) : NULL;
}

static inline VexModState *vex_state_from_obj(PyObject *obj) {
    return vex_state_from_type(Py_TYPE(obj));
}

static const char *vx_status_default_msg(vx_status_t code) {
    switch (code) {
    case VX_ERR_OOM:      return "out of memory";
    case VX_ERR_MEMLIM:   return "memory limit exceeded";
    case VX_ERR_IO:       return "storage I/O error";
    case VX_ERR_CORRUPT:  return "corrupt database or WAL frame";
    case VX_ERR_SCHEMA:   return "schema or table mismatch";
    case VX_ERR_UNIQUE:   return "unique constraint violation";
    case VX_ERR_CANCEL:   return "operation cancelled";
    case VX_ERR_INVALID:  return "invalid argument or query";
    case VX_ERR_CONFLICT: return "transaction write conflict";
    default:              return "vex engine error";
    }
}

static void vex_set_py_error(VexModState *st, vx_status_t code, const char *detail) {
    const char *msg = (detail && detail[0]) ? detail : vx_status_default_msg(code);
    if (code == VX_ERR_MEMLIM) {
        PyErr_SetString(st->vex_error, "memory limit exceeded");
    } else if (code == VX_ERR_CONFLICT) {
        PyErr_SetString(st->vex_conflict_error, msg);
    } else {
        PyErr_SetString(st->vex_error, msg);
    }
}

/* ============================================================================
 * 3. Cross-Platform Path & Ephemeral Temp-Dir Helpers (vex.open(None))
 * ============================================================================ */
static bool vex_path_is_existing_non_dir(const char *path) {
#if defined(_WIN32)
    wchar_t  stack_w[512];
    wchar_t *wp = NULL;
    if (vx_win32_utf8_to_wide(path, stack_w, 512u, &wp) != 0) return false;
    DWORD attrs = GetFileAttributesW(wp);
    if (wp != stack_w) free(wp);
    return (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u);
#else
    struct stat sb;
    if (stat(path, &sb) != 0) return false;
    return !S_ISDIR(sb.st_mode);
#endif
}

static bool vex_ensure_dir_exists(const char *path) {
    if (!path || !path[0]) return false;
    size_t len = strlen(path);
    char  *buf = (char *)malloc(len + 1u);
    if (!buf) return false;
    memcpy(buf, path, len + 1u);

    for (size_t i = 1; i <= len; ++i) {
        if (buf[i] == '/' || buf[i] == '\\' || buf[i] == '\0') {
            char saved = buf[i];
            if (i == 0) continue;
#if defined(_WIN32)
            /* Preserve drive root like "C:" */
            if (i == 2 && buf[1] == ':') { buf[i] = saved; continue; }
#endif
            buf[i] = '\0';
#if defined(_WIN32)
            wchar_t  stack_w[512];
            wchar_t *wp = NULL;
            bool ok = true;
            if (vx_win32_utf8_to_wide(buf, stack_w, 512u, &wp) == 0) {
                DWORD attrs = GetFileAttributesW(wp);
                if (attrs == INVALID_FILE_ATTRIBUTES) {
                    ok = CreateDirectoryW(wp, NULL) != 0 || GetLastError() == ERROR_ALREADY_EXISTS;
                } else {
                    ok = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
                }
                if (wp != stack_w) free(wp);
            } else {
                ok = false;
            }
            if (!ok) { free(buf); return false; }
#else
            struct stat sb;
            if (stat(buf, &sb) != 0) {
                if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
                    free(buf);
                    return false;
                }
            } else if (!S_ISDIR(sb.st_mode)) {
                free(buf);
                return false;
            }
#endif
            buf[i] = saved;
        }
    }
    free(buf);
    return true;
}

static bool vex_make_temp_dir(char *out_buf, size_t out_cap) {
#if defined(_WIN32)
    static _Atomic uint64_t tmp_seq = 0ULL;
    wchar_t base_w[MAX_PATH];
    DWORD   base_len = GetTempPathW(MAX_PATH, base_w);
    if (base_len == 0 || base_len >= MAX_PATH - 32) return false;

    DWORD pid = GetCurrentProcessId();
    for (int attempt = 0; attempt < 64; ++attempt) {
        uint64_t seq = atomic_fetch_add_explicit(&tmp_seq, 1ULL, memory_order_relaxed);
        wchar_t  dir_w[MAX_PATH];
        swprintf(dir_w, MAX_PATH, L"%ls\\vex_tmp_%lu_%llu",
                 base_w, (unsigned long)pid, (unsigned long long)seq);
        if (CreateDirectoryW(dir_w, NULL)) {
            int n = WideCharToMultiByte(CP_UTF8, 0, dir_w, -1, out_buf, (int)out_cap, NULL, NULL);
            return n > 0;
        }
        if (GetLastError() != ERROR_ALREADY_EXISTS) return false;
    }
    return false;
#else
    const char *base = getenv("TMPDIR");
    if (!base || !base[0]) base = "/tmp";
    size_t blen = strlen(base);
    while (blen > 1u && base[blen - 1u] == '/') blen--;

    int n = snprintf(out_buf, out_cap, "%.*s/vex_tmp_XXXXXX", (int)blen, base);
    if (n < 0 || (size_t)n >= out_cap) return false;
    return mkdtemp(out_buf) != NULL;
#endif
}

static void vex_remove_dir_recursive(const char *path) {
    if (!path || !path[0]) return;
#if defined(_WIN32)
    size_t plen = strlen(path);
    char  *pat  = (char *)malloc(plen + 8u);
    if (!pat) return;
    snprintf(pat, plen + 8u, "%s\\*", path);

    wchar_t  stack_pw[512];
    wchar_t *pw = NULL;
    if (vx_win32_utf8_to_wide(pat, stack_pw, 512u, &pw) == 0) {
        WIN32_FIND_DATAW ffd;
        HANDLE hFind = FindFirstFileW(pw, &ffd);
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                if (wcscmp(ffd.cFileName, L".") == 0 || wcscmp(ffd.cFileName, L"..") == 0) {
                    continue;
                }
                int need_u = WideCharToMultiByte(CP_UTF8, 0, ffd.cFileName, -1, NULL, 0, NULL, NULL);
                if (need_u <= 0) continue;
                char *cname = (char *)malloc((size_t)need_u);
                if (!cname) continue;
                WideCharToMultiByte(CP_UTF8, 0, ffd.cFileName, -1, cname, need_u, NULL, NULL);
                size_t clen = plen + strlen(cname) + 4u;
                char  *sub  = (char *)malloc(clen);
                if (sub) {
                    snprintf(sub, clen, "%s\\%s", path, cname);
                    if (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                        vex_remove_dir_recursive(sub);
                    } else {
                        vx_unlink(sub);
                    }
                    free(sub);
                }
                free(cname);
            } while (FindNextFileW(hFind, &ffd));
            FindClose(hFind);
        }
        if (pw != stack_pw) free(pw);
    }
    free(pat);

    wchar_t  stack_dw[512];
    wchar_t *dw = NULL;
    if (vx_win32_utf8_to_wide(path, stack_dw, 512u, &dw) == 0) {
        RemoveDirectoryW(dw);
        if (dw != stack_dw) free(dw);
    }
#else
    DIR *dir = opendir(path);
    if (!dir) return;
    struct dirent *ent;
    size_t plen = strlen(path);
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        size_t nlen = strlen(ent->d_name);
        size_t clen = plen + nlen + 2u;
        char  *sub  = (char *)malloc(clen);
        if (!sub) continue;
        snprintf(sub, clen, "%s/%s", path, ent->d_name);
        struct stat sb;
        if (lstat(sub, &sb) == 0 && S_ISDIR(sb.st_mode)) {
            vex_remove_dir_recursive(sub);
        } else {
            unlink(sub);
        }
        free(sub);
    }
    closedir(dir);
    (void)rmdir(path);
#endif
}

/* ============================================================================
 * 4. Struct Definitions & Forward Declarations
 * ============================================================================ */
#define VX_PYDB_CLOSED_BIT (1ULL << 63)
#define VX_PYDB_COUNT_MASK (~VX_PYDB_CLOSED_BIT)

typedef struct VexDBObject {
    PyObject_HEAD
    vx_db_t         *db;         /* valid while (op_state & COUNT_MASK) > 0 */
    _Atomic uint64_t op_state;   /* bit 63 = CLOSED, bits 0..62 = active C operations */
    pthread_mutex_t  close_mu;   /* serializes close() teardown & drain condvar */
    pthread_cond_t   close_cv;
    char            *temp_dir;   /* non-NULL when opened via vex.open(None) */
} VexDBObject;

typedef struct VexTxObject {
    PyObject_HEAD
    VexDBObject        *db_obj;       /* strong Python ref to parent Database */
    vx_tx_t            *tx;           /* native V2 COW/OCC tx; NULL once finished */
    bool                in_use;       /* prevents concurrent C calls on same Transaction */
    struct VexTxObject *prev_tls_tx;  /* saved enclosing TLS transaction for nested with */
} VexTxObject;

typedef struct VexResultObject {
    PyObject_HEAD
    vx_result_t *res;        /* owned V2 vx_owner_t refcounted result */
    PyObject    *col_map;    /* lazily populated dict[str, int] guarded by critical section */
    bool         is_explain; /* true when original query started with '?' */
} VexResultObject;

typedef struct VexResultIterObject {
    PyObject_HEAD
    VexResultObject *res_obj;
    uint32_t         batch_idx;
    uint32_t         local_row;
} VexResultIterObject;

typedef struct VexColumnViewObject {
    PyObject_HEAD
    VexResultObject *res_obj;   /* strong ref pinning res (& stitched strpool backing) */
    uint32_t         col_idx;
    const char      *name;      /* points into res->col_names[col_idx] */
    vx_vec_t         vec;       /* contiguous column vector pinned by vec.owner */
    Py_ssize_t       shape[1];  /* initialized once at creation -> race-free getbuffer */
    Py_ssize_t       strides[1];
    Py_ssize_t       itemsize;
    const char      *format;
} VexColumnViewObject;

static PyObject *vex_result_wrap(VexModState *st, vx_result_t *res, bool is_explain);
static PyObject *vex_colview_create(VexModState *st, VexResultObject *res_obj, uint32_t col_idx);
static PyObject *vex_tx_new_for_db(VexModState *st, VexDBObject *db_obj);

/* Thread-local active transaction for `with db.tx():` */
static _Thread_local VexTxObject *g_tls_active_tx = NULL;

/* ============================================================================
 * 5. Type Conversion Helpers (V2 Polarity: 1 = Valid, 0 = Null)
 * ============================================================================ */
static const char *vx_type_name_str(vx_type_t t) {
    switch (t) {
    case VX_TYPE_I64:  return "i64";
    case VX_TYPE_U64:  return "u64";
    case VX_TYPE_F64:  return "f64";
    case VX_TYPE_BOOL: return "bool";
    case VX_TYPE_STR:  return "str";
    default:           return "unknown";
    }
}

static inline bool vx_vec_row_is_null(const vx_vec_t *vec, uint32_t phys_row) {
    return vec->has_nulls && vec->validity &&
           (((vec->validity[phys_row >> 6] >> (phys_row & 63u)) & 1ULL) == 0ULL);
}

static PyObject *vx_vec_cell_to_py(const vx_vec_t *vec, uint32_t row) {
    uint32_t phys_row = (vec->kind == VX_VEC_CONST) ? 0u : row;
    if (vx_vec_row_is_null(vec, phys_row)) {
        Py_RETURN_NONE;
    }

    switch (vec->type) {
    case VX_TYPE_I64:
        return PyLong_FromLongLong((long long)((const int64_t *)vec->data)[phys_row]);
    case VX_TYPE_U64:
        return PyLong_FromUnsignedLongLong((unsigned long long)((const uint64_t *)vec->data)[phys_row]);
    case VX_TYPE_F64:
        return PyFloat_FromDouble(((const double *)vec->data)[phys_row]);
    case VX_TYPE_BOOL:
        return PyBool_FromLong(((const uint8_t *)vec->data)[phys_row] ? 1 : 0);
    case VX_TYPE_STR: {
        const vx_strview_t *sv  = &((const vx_strview_t *)vec->data)[phys_row];
        const uint8_t      *ptr = vx_strview_ptr(sv, vec->strpool);
        return PyUnicode_FromStringAndSize((const char *)ptr, (Py_ssize_t)sv->inl.len);
    }
    default:
        Py_RETURN_NONE;
    }
}

static bool py_obj_to_vx_val(PyObject *obj, vx_val_t *out) {
    memset(out, 0, sizeof(*out));
    if (obj == Py_None) {
        out->is_null = true;
        out->type    = VX_TYPE_I64;
        return true;
    }
    if (PyBool_Check(obj)) {
        out->type    = VX_TYPE_BOOL;
        out->is_null = false;
        out->v.b     = (obj == Py_True);
        return true;
    }
    if (PyLong_Check(obj)) {
        long long v = PyLong_AsLongLong(obj);
        if (!PyErr_Occurred()) {
            out->type    = VX_TYPE_I64;
            out->is_null = false;
            out->v.i64   = (int64_t)v;
            return true;
        }
        if (!PyErr_ExceptionMatches(PyExc_OverflowError)) {
            return false;
        }
        PyErr_Clear();
        unsigned long long uv = PyLong_AsUnsignedLongLong(obj);
        if (uv == (unsigned long long)-1 && PyErr_Occurred()) {
            return false;
        }
        out->type    = VX_TYPE_U64;
        out->is_null = false;
        out->v.u64   = (uint64_t)uv;
        return true;
    }
    if (PyFloat_Check(obj)) {
        double d = PyFloat_AsDouble(obj);
        if (d == -1.0 && PyErr_Occurred()) return false;
        out->type    = VX_TYPE_F64;
        out->is_null = false;
        out->v.f64   = d;
        return true;
    }
    if (PyUnicode_Check(obj)) {
        Py_ssize_t  len = 0;
        const char *utf = PyUnicode_AsUTF8AndSize(obj, &len);
        if (!utf) return false;
        if (len > (Py_ssize_t)INT32_MAX) {
            PyErr_SetString(PyExc_OverflowError, "string exceeds INT32_MAX bytes");
            return false;
        }
        out->type      = VX_TYPE_STR;
        out->is_null   = false;
        out->v.str.ptr = utf;
        out->v.str.len = (int32_t)len;
        return true;
    }
    PyErr_SetString(PyExc_TypeError, "unsupported scalar value type");
    return false;
}

static bool vex_query_is_explain(const char *q) {
    if (!q) return false;
    while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
    return *q == '?';
}

/* ============================================================================
 * 6. Safe Close Gate (Atomic Refcount Drain) & Tx In-Flight Guard
 * ============================================================================ */
static vx_db_t *vex_db_enter(VexDBObject *self, VexModState *st) {
    uint64_t cur = atomic_load_explicit(&self->op_state, memory_order_acquire);
    for (;;) {
        if (cur & VX_PYDB_CLOSED_BIT) {
            PyErr_SetString(st->vex_error, "database is closed");
            return NULL;
        }
        if (atomic_compare_exchange_weak_explicit(&self->op_state, &cur, cur + 1ULL,
                                                  memory_order_acquire, memory_order_relaxed)) {
            return self->db;
        }
    }
}

static void vex_db_leave(VexDBObject *self) {
    uint64_t prev = atomic_fetch_sub_explicit(&self->op_state, 1ULL, memory_order_acq_rel);
    if ((prev & VX_PYDB_CLOSED_BIT) && ((prev & VX_PYDB_COUNT_MASK) == 1ULL)) {
        pthread_mutex_lock(&self->close_mu);
        pthread_cond_broadcast(&self->close_cv);
        pthread_mutex_unlock(&self->close_mu);
    }
}

static vx_status_t vex_db_close_internal(VexDBObject *self) {
    atomic_fetch_or_explicit(&self->op_state, VX_PYDB_CLOSED_BIT, memory_order_acq_rel);

    vx_status_t rc = VX_OK;
    Py_BEGIN_ALLOW_THREADS
    pthread_mutex_lock(&self->close_mu);
    while ((atomic_load_explicit(&self->op_state, memory_order_acquire) & VX_PYDB_COUNT_MASK) > 0) {
        pthread_cond_wait(&self->close_cv, &self->close_mu);
    }
    if (self->db) {
        rc = vx_db_close(self->db);
        self->db = NULL;
    }
    if (self->temp_dir) {
        vex_remove_dir_recursive(self->temp_dir);
        free(self->temp_dir);
        self->temp_dir = NULL;
    }
    pthread_mutex_unlock(&self->close_mu);
    Py_END_ALLOW_THREADS
    return rc;
}

static bool vex_tx_begin_use(VexTxObject *tx_obj, VexModState *st, vx_tx_t **out_tx) {
    bool     busy   = false;
    vx_tx_t *raw_tx = NULL;

    Py_BEGIN_CRITICAL_SECTION((PyObject *)tx_obj)
    if (tx_obj->in_use) {
        busy = true;
    } else if (tx_obj->tx) {
        tx_obj->in_use = true;
        raw_tx         = tx_obj->tx;
    }
    Py_END_CRITICAL_SECTION()

    if (busy) {
        PyErr_SetString(st->vex_error, "concurrent operation on same Transaction");
        return false;
    }
    if (!raw_tx) {
        PyErr_SetString(st->vex_error, "transaction is already finished");
        return false;
    }
    *out_tx = raw_tx;
    return true;
}

static void vex_tx_end_use(VexTxObject *tx_obj) {
    if (!tx_obj) return;
    Py_BEGIN_CRITICAL_SECTION((PyObject *)tx_obj)
    tx_obj->in_use = false;
    Py_END_CRITICAL_SECTION()
}

/* ============================================================================
 * 7. Shared Query & Structured Row Insert Execution (DB & Transaction)
 * ============================================================================ */
static PyObject *vex_exec_query(VexDBObject *db_obj, VexTxObject *opt_tx_obj,
                                VexModState *st, PyObject *args, PyObject *kwargs) {
    Py_ssize_t nargs = PyTuple_GET_SIZE(args);
    if (nargs < 1 || nargs > 2) {
        PyErr_SetString(PyExc_TypeError, "q() expects (query[, sync], **params)");
        return NULL;
    }

    PyObject *q_obj = PyTuple_GET_ITEM(args, 0);
    if (!PyUnicode_Check(q_obj)) {
        PyErr_SetString(PyExc_TypeError, "query must be a str");
        return NULL;
    }
    const char *q_str = PyUnicode_AsUTF8(q_obj);
    if (!q_str) return NULL;
    bool is_explain = vex_query_is_explain(q_str);

    bool sync = false;
    if (nargs == 2) {
        int s = PyObject_IsTrue(PyTuple_GET_ITEM(args, 1));
        if (s < 0) return NULL;
        sync = (s != 0);
    }

    vx_param_t  stack_params[VX_PY_STACK_PARAM];
    vx_param_t *params  = stack_params;
    size_t      nparams = 0;

    if (kwargs && PyDict_Check(kwargs)) {
        Py_ssize_t klen = PyDict_Size(kwargs);
        if ((size_t)klen > VX_PY_STACK_PARAM) {
            params = (vx_param_t *)PyMem_Malloc((size_t)klen * sizeof(vx_param_t));
            if (!params) return PyErr_NoMemory();
        }

        Py_ssize_t pos = 0;
        PyObject  *k   = NULL, *v = NULL;
        while (PyDict_Next(kwargs, &pos, &k, &v)) {
            if (!PyUnicode_Check(k)) {
                if (params != stack_params) PyMem_Free(params);
                PyErr_SetString(PyExc_TypeError, "parameter names must be str");
                return NULL;
            }
            const char *kname = PyUnicode_AsUTF8(k);
            if (!kname) {
                if (params != stack_params) PyMem_Free(params);
                return NULL;
            }
            if (strcmp(kname, "sync") == 0) {
                int s = PyObject_IsTrue(v);
                if (s < 0) {
                    if (params != stack_params) PyMem_Free(params);
                    return NULL;
                }
                sync = (s != 0);
                continue;
            }
            if (strcmp(kname, "_disable_indexes") == 0) {
                continue;
            }
            params[nparams].name = kname;
            if (!py_obj_to_vx_val(v, &params[nparams].val)) {
                if (params != stack_params) PyMem_Free(params);
                return NULL;
            }
            nparams++;
        }
    }

    VexTxObject *tx_obj = opt_tx_obj;
    if (!tx_obj && g_tls_active_tx && g_tls_active_tx->db_obj == db_obj) {
        tx_obj = g_tls_active_tx;
    }

    vx_tx_t *raw_tx = NULL;
    if (tx_obj && !vex_tx_begin_use(tx_obj, st, &raw_tx)) {
        if (params != stack_params) PyMem_Free(params);
        return NULL;
    }

    vx_db_t *db = vex_db_enter(db_obj, st);
    if (!db) {
        vex_tx_end_use(tx_obj);
        if (params != stack_params) PyMem_Free(params);
        return NULL;
    }

    vx_result_t *res          = NULL;
    char         err_buf[512] = { 0 };
    vx_status_t  rc;

    Py_BEGIN_ALLOW_THREADS
    rc = vx_db_query(db, raw_tx, q_str, nparams ? params : NULL, (uint32_t)nparams,
                     sync, &res, err_buf, sizeof(err_buf));
    Py_END_ALLOW_THREADS

    vex_db_leave(db_obj);
    vex_tx_end_use(tx_obj);
    if (params != stack_params) PyMem_Free(params);

    if (rc != VX_OK) {
        if (res) vx_owner_release(&res->hdr);
        vex_set_py_error(st, rc, err_buf);
        return NULL;
    }
    if (!res) {
        res = vx_result_create_empty();
        if (!res) {
            vex_set_py_error(st, VX_ERR_OOM, "failed to allocate empty result");
            return NULL;
        }
    }

    return vex_result_wrap(st, res, is_explain);
}

static PyObject *vex_exec_put(VexDBObject *db_obj, VexTxObject *opt_tx_obj,
                              VexModState *st, PyObject *args, PyObject *kwargs) {
    const char *table       = NULL;
    PyObject   *row_obj     = NULL;
    int         upsert_flag = 1;
    int         sync_flag   = 0;

    static char *kwlist[] = { "table", "row", "upsert", "sync", NULL };
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "sO|pp:put", kwlist,
                                     &table, &row_obj, &upsert_flag, &sync_flag)) {
        return NULL;
    }
    if (!PyMapping_Check(row_obj)) {
        PyErr_SetString(PyExc_TypeError, "row must be a mapping");
        return NULL;
    }

    Py_ssize_t ncols = PyMapping_Size(row_obj);
    if (ncols < 0) return NULL;
    if (ncols == 0) {
        PyErr_SetString(st->vex_error, "put requires a non-empty row mapping");
        return NULL;
    }
    if ((size_t)ncols > VX_PY_MAX_COLS) {
        PyErr_SetString(st->vex_error, "too many columns in row mapping (max 64)");
        return NULL;
    }

    const char *col_names[VX_PY_MAX_COLS];
    vx_val_t    vals[VX_PY_MAX_COLS];
    PyObject   *pinned[VX_PY_MAX_COLS * 2u];
    uint32_t    n_pinned = 0;
    uint32_t    idx      = 0;

    if (PyDict_Check(row_obj)) {
        Py_ssize_t pos = 0;
        PyObject  *k   = NULL, *v = NULL;
        while (PyDict_Next(row_obj, &pos, &k, &v)) {
            if (!PyUnicode_Check(k)) {
                for (uint32_t p = 0; p < n_pinned; ++p) Py_DECREF(pinned[p]);
                PyErr_SetString(PyExc_TypeError, "row dictionary keys must be strings");
                return NULL;
            }
            pinned[n_pinned++] = Py_NewRef(k);
            pinned[n_pinned++] = Py_NewRef(v);

            const char *cname = PyUnicode_AsUTF8(k);
            if (!cname || !py_obj_to_vx_val(v, &vals[idx])) {
                for (uint32_t p = 0; p < n_pinned; ++p) Py_DECREF(pinned[p]);
                return NULL;
            }
            col_names[idx++] = cname;
        }
    } else {
        PyObject *items = PyMapping_Items(row_obj);
        if (!items) return NULL;
        Py_ssize_t nitems = PyList_Size(items);
        for (Py_ssize_t i = 0; i < nitems && idx < VX_PY_MAX_COLS; ++i) {
            PyObject *pair = PyList_GET_ITEM(items, i);
            if (!PyTuple_Check(pair) || PyTuple_GET_SIZE(pair) != 2) {
                Py_DECREF(items);
                for (uint32_t p = 0; p < n_pinned; ++p) Py_DECREF(pinned[p]);
                PyErr_SetString(PyExc_TypeError, "mapping items() must yield 2-tuples");
                return NULL;
            }
            PyObject *k = PyTuple_GET_ITEM(pair, 0);
            PyObject *v = PyTuple_GET_ITEM(pair, 1);
            if (!PyUnicode_Check(k)) {
                Py_DECREF(items);
                for (uint32_t p = 0; p < n_pinned; ++p) Py_DECREF(pinned[p]);
                PyErr_SetString(PyExc_TypeError, "row mapping keys must be strings");
                return NULL;
            }
            pinned[n_pinned++] = Py_NewRef(k);
            pinned[n_pinned++] = Py_NewRef(v);

            const char *cname = PyUnicode_AsUTF8(k);
            if (!cname || !py_obj_to_vx_val(v, &vals[idx])) {
                Py_DECREF(items);
                for (uint32_t p = 0; p < n_pinned; ++p) Py_DECREF(pinned[p]);
                return NULL;
            }
            col_names[idx++] = cname;
        }
        Py_DECREF(items);
    }

    VexTxObject *tx_obj = opt_tx_obj;
    if (!tx_obj && g_tls_active_tx && g_tls_active_tx->db_obj == db_obj) {
        tx_obj = g_tls_active_tx;
    }

    vx_tx_t *raw_tx = NULL;
    if (tx_obj && !vex_tx_begin_use(tx_obj, st, &raw_tx)) {
        for (uint32_t p = 0; p < n_pinned; ++p) Py_DECREF(pinned[p]);
        return NULL;
    }

    vx_db_t *db = vex_db_enter(db_obj, st);
    if (!db) {
        vex_tx_end_use(tx_obj);
        for (uint32_t p = 0; p < n_pinned; ++p) Py_DECREF(pinned[p]);
        return NULL;
    }

    char        err_buf[512] = { 0 };
    vx_status_t rc;
    Py_BEGIN_ALLOW_THREADS
    rc = vx_db_put_row(db, raw_tx, table, col_names, vals, idx,
                       upsert_flag != 0, sync_flag != 0, err_buf, sizeof(err_buf));
    Py_END_ALLOW_THREADS

    vex_db_leave(db_obj);
    vex_tx_end_use(tx_obj);
    for (uint32_t p = 0; p < n_pinned; ++p) Py_DECREF(pinned[p]);

    if (rc != VX_OK) {
        vex_set_py_error(st, rc, err_buf);
        return NULL;
    }
    Py_RETURN_NONE;
}

/* ============================================================================
 * 8. VexDBObject Methods & Slots
 * ============================================================================ */
static int vex_db_traverse(PyObject *obj, visitproc visit, void *arg) {
    Py_VISIT(Py_TYPE(obj));
    return 0;
}

static void vex_db_dealloc(PyObject *obj) {
    VexDBObject  *self = (VexDBObject *)obj;
    PyTypeObject *tp   = Py_TYPE(obj);
    PyObject_GC_UnTrack(obj);

    (void)vex_db_close_internal(self);
    pthread_cond_destroy(&self->close_cv);
    pthread_mutex_destroy(&self->close_mu);

    tp->tp_free(obj);
    Py_DECREF(tp);
}

static PyObject *vex_db_q(PyObject *obj, PyObject *args, PyObject *kwargs) {
    return vex_exec_query((VexDBObject *)obj, NULL, vex_state_from_obj(obj), args, kwargs);
}

static PyObject *py_db_put(PyObject *obj, PyObject *args, PyObject *kwargs) {
    return vex_exec_put((VexDBObject *)obj, NULL, vex_state_from_obj(obj), args, kwargs);
}

static PyObject *vex_db_checkpoint_py(PyObject *obj, PyObject *Py_UNUSED(ignored)) {
    VexDBObject *self = (VexDBObject *)obj;
    VexModState *st   = vex_state_from_obj(obj);
    vx_db_t     *db   = vex_db_enter(self, st);
    if (!db) return NULL;

    vx_status_t rc;
    Py_BEGIN_ALLOW_THREADS
    rc = vx_db_checkpoint(db);
    Py_END_ALLOW_THREADS

    vex_db_leave(self);

    if (rc != VX_OK) {
        vex_set_py_error(st, rc, "checkpoint() failed");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *vex_db_flush(PyObject *obj, PyObject *Py_UNUSED(ignored)) {
    VexDBObject *self = (VexDBObject *)obj;
    VexModState *st   = vex_state_from_obj(obj);
    vx_db_t     *db   = vex_db_enter(self, st);
    if (!db) return NULL;
    vex_db_leave(self);
    /* V2 writes publish synchronously via COW + EBR; background flusher drains cold segments. */
    Py_RETURN_NONE;
}

static int vex_dict_set_u64(PyObject *d, const char *k, uint64_t v) {
    PyObject *o = PyLong_FromUnsignedLongLong((unsigned long long)v);
    if (!o) return -1;
    int rc = PyDict_SetItemString(d, k, o);
    Py_DECREF(o);
    return rc;
}

static int vex_dict_set_i64(PyObject *d, const char *k, int64_t v) {
    PyObject *o = PyLong_FromLongLong((long long)v);
    if (!o) return -1;
    int rc = PyDict_SetItemString(d, k, o);
    Py_DECREF(o);
    return rc;
}

static int vex_dict_set_f64(PyObject *d, const char *k, double v) {
    PyObject *o = PyFloat_FromDouble(v);
    if (!o) return -1;
    int rc = PyDict_SetItemString(d, k, o);
    Py_DECREF(o);
    return rc;
}

static PyObject *vex_db_stats_py(PyObject *obj, PyObject *Py_UNUSED(ignored)) {
    VexDBObject *self = (VexDBObject *)obj;
    VexModState *st   = vex_state_from_obj(obj);
    vx_db_t     *db   = vex_db_enter(self, st);
    if (!db) return NULL;

    vx_db_stats_t s;
    Py_BEGIN_ALLOW_THREADS
    vx_db_stats(db, &s);
    Py_END_ALLOW_THREADS
    vex_db_leave(self);

    PyObject *d = PyDict_New();
    if (!d) return NULL;

    if (vex_dict_set_u64(d, "hot_bytes",           (uint64_t)s.hot_bytes) < 0 ||
        vex_dict_set_u64(d, "max_memory_bytes",    (uint64_t)s.max_memory_bytes) < 0 ||
        vex_dict_set_u64(d, "lsn",                 s.lsn) < 0 ||
        vex_dict_set_u64(d, "checkpoint_lsn",      s.checkpoint_lsn) < 0 ||
        vex_dict_set_u64(d, "manifest_gen",        s.manifest_gen) < 0 ||
        vex_dict_set_u64(d, "n_tables",            s.n_tables) < 0 ||
        vex_dict_set_u64(d, "n_hot_chunks",        s.n_hot_chunks) < 0 ||
        vex_dict_set_u64(d, "n_cold_segments",     s.n_cold_segments) < 0 ||
        vex_dict_set_u64(d, "n_l0_segments",       s.n_l0_segments) < 0 ||
        vex_dict_set_u64(d, "n_sealed_wals",       s.n_sealed_wals) < 0 ||
        vex_dict_set_f64(d, "avg_tombstone_ratio", s.avg_tombstone_ratio) < 0 ||
        vex_dict_set_i64(d, "flusher_last_err",    (int64_t)s.flusher_last_err) < 0 ||
        vex_dict_set_i64(d, "compactor_last_err",  (int64_t)s.compactor_last_err) < 0) {
        Py_DECREF(d);
        return NULL;
    }
    return d;
}

static PyObject *vex_db_close_py(PyObject *obj, PyObject *Py_UNUSED(ignored)) {
    VexDBObject *self = (VexDBObject *)obj;
    VexModState *st   = vex_state_from_obj(obj);
    vx_status_t  rc   = vex_db_close_internal(self);
    if (rc != VX_OK) {
        vex_set_py_error(st, rc, "failed to close database");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *vex_db_tx_py(PyObject *obj, PyObject *Py_UNUSED(ignored)) {
    VexDBObject *self = (VexDBObject *)obj;
    VexModState *st   = vex_state_from_obj(obj);
    return vex_tx_new_for_db(st, self);
}

static PyObject *vex_db_enter_ctx(PyObject *obj, PyObject *Py_UNUSED(ignored)) {
    return Py_NewRef(obj);
}

static PyObject *vex_db_exit_ctx(PyObject *obj, PyObject *Py_UNUSED(args)) {
    VexDBObject *self = (VexDBObject *)obj;
    (void)vex_db_close_internal(self);
    Py_RETURN_FALSE;
}

static PyObject *vex_db_verify_crc(PyObject *obj, PyObject *Py_UNUSED(ignored)) {
    VexDBObject *self = (VexDBObject *)obj;
    VexModState *st   = vex_state_from_obj(obj);
    vx_db_t     *db   = vex_db_enter(self, st);
    if (!db) return NULL;

    char        err_buf[256] = { 0 };
    vx_status_t rc;
    Py_BEGIN_ALLOW_THREADS
    rc = vx_db_verify_all_segments_crc(db, err_buf, sizeof(err_buf));
    Py_END_ALLOW_THREADS
    vex_db_leave(self);

    if (rc != VX_OK) {
        vex_set_py_error(st, rc, err_buf[0] ? err_buf : "segment CRC32 verification failed");
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyMethodDef vex_db_methods[] = {
    { "q",                        (PyCFunction)(void (*)(void))vex_db_q,     METH_VARARGS | METH_KEYWORDS, "Execute query or mutation" },
    { "put",                      (PyCFunction)(void (*)(void))py_db_put,    METH_VARARGS | METH_KEYWORDS, "Structured row dict insert/upsert" },
    { "flush",                    (PyCFunction)vex_db_flush,                 METH_NOARGS,                  "No-op under V2 COW/EBR engine" },
    { "checkpoint",               (PyCFunction)vex_db_checkpoint_py,         METH_NOARGS,                  "Flush hot RAM to immutable cold segments and MANIFEST" },
    { "stats",                    (PyCFunction)vex_db_stats_py,              METH_NOARGS,                  "Return engine runtime statistics" },
    { "tx",                       (PyCFunction)vex_db_tx_py,                 METH_NOARGS,                  "Begin ACID transaction" },
    { "close",                    (PyCFunction)vex_db_close_py,              METH_NOARGS,                  "Close database" },
    { "_verify_all_segments_crc", (PyCFunction)vex_db_verify_crc,            METH_NOARGS,                  "Verify segment CRC32 checksums" },
    { "__enter__",                (PyCFunction)vex_db_enter_ctx,             METH_NOARGS,                  "Enter context manager" },
    { "__exit__",                 (PyCFunction)vex_db_exit_ctx,              METH_VARARGS,                 "Exit context manager and close" },
    { NULL, NULL, 0, NULL }
};

static PyType_Slot vex_db_slots[] = {
    { Py_tp_traverse, (void *)vex_db_traverse },
    { Py_tp_dealloc,  (void *)vex_db_dealloc  },
    { Py_tp_methods,  vex_db_methods          },
    { 0, NULL }
};

static PyType_Spec vex_db_spec = {
    .name      = "vex._vex.Database",
    .basicsize = sizeof(VexDBObject),
    .flags     = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC | Py_TPFLAGS_DISALLOW_INSTANTIATION,
    .slots     = vex_db_slots
};

/* ============================================================================
 * 9. VexTxObject (Native V2 COW + OCC Snapshot Isolation Transaction)
 * ============================================================================ */
static PyObject *vex_tx_new_for_db(VexModState *st, VexDBObject *db_obj) {
    vx_db_t *db = vex_db_enter(db_obj, st);
    if (!db) return NULL;

    vx_tx_t     *tx = NULL;
    vx_status_t  rc;
    Py_BEGIN_ALLOW_THREADS
    rc = vx_db_tx_begin(db, &tx);
    Py_END_ALLOW_THREADS

    vex_db_leave(db_obj);

    if (rc != VX_OK || !tx) {
        vex_set_py_error(st, rc != VX_OK ? rc : VX_ERR_OOM, "failed to begin transaction");
        return NULL;
    }

    VexTxObject *obj = PyObject_GC_New(VexTxObject, st->tx_type);
    if (!obj) {
        vx_tx_destroy(tx);
        return NULL;
    }

    obj->db_obj      = (VexDBObject *)Py_NewRef((PyObject *)db_obj);
    obj->tx          = tx;
    obj->in_use      = false;
    obj->prev_tls_tx = NULL;

    PyObject_GC_Track((PyObject *)obj);
    return (PyObject *)obj;
}

static int vex_tx_traverse(PyObject *obj, visitproc visit, void *arg) {
    VexTxObject *self = (VexTxObject *)obj;
    Py_VISIT(Py_TYPE(obj));
    Py_VISIT(self->db_obj);
    return 0;
}

static int vex_tx_clear(PyObject *obj) {
    VexTxObject *self = (VexTxObject *)obj;
    vx_tx_t     *tx   = NULL;

    Py_BEGIN_CRITICAL_SECTION(obj)
    tx       = self->tx;
    self->tx = NULL;
    Py_END_CRITICAL_SECTION()

    if (g_tls_active_tx == self) {
        g_tls_active_tx   = self->prev_tls_tx;
        self->prev_tls_tx = NULL;
    }
    if (tx) {
        vx_tx_destroy(tx);
    }
    Py_CLEAR(self->db_obj);
    return 0;
}

static void vex_tx_dealloc(PyObject *obj) {
    PyTypeObject *tp = Py_TYPE(obj);
    PyObject_GC_UnTrack(obj);
    (void)vex_tx_clear(obj);
    tp->tp_free(obj);
    Py_DECREF(tp);
}

static PyObject *vex_tx_finish(VexTxObject *self, VexModState *st,
                               bool do_commit, bool from_exit) {
    bool         busy   = false;
    vx_tx_t     *tx     = NULL;
    VexDBObject *db_obj = NULL;

    Py_BEGIN_CRITICAL_SECTION((PyObject *)self)
    if (self->in_use) {
        busy = true;
    } else if (self->tx) {
        tx       = self->tx;
        self->tx = NULL;
        db_obj   = self->db_obj ? (VexDBObject *)Py_NewRef((PyObject *)self->db_obj) : NULL;
    }
    Py_END_CRITICAL_SECTION()

    if (g_tls_active_tx == self) {
        g_tls_active_tx   = self->prev_tls_tx;
        self->prev_tls_tx = NULL;
    }

    if (busy) {
        Py_XDECREF(db_obj);
        PyErr_SetString(st->vex_error, "cannot finish transaction while another call is in flight");
        return NULL;
    }
    if (!tx) {
        if (!do_commit || from_exit) Py_RETURN_NONE;
        PyErr_SetString(st->vex_error, "transaction is already finished");
        return NULL;
    }

    if (!do_commit) {
        Py_BEGIN_ALLOW_THREADS
        vx_tx_destroy(tx);
        Py_END_ALLOW_THREADS
        Py_XDECREF(db_obj);
        Py_RETURN_NONE;
    }

    if (!db_obj) {
        Py_BEGIN_ALLOW_THREADS
        vx_tx_destroy(tx);
        Py_END_ALLOW_THREADS
        PyErr_SetString(st->vex_error, "transaction is detached from database");
        return NULL;
    }

    vx_db_t *db = vex_db_enter(db_obj, st);
    if (!db) {
        Py_BEGIN_ALLOW_THREADS
        vx_tx_destroy(tx);
        Py_END_ALLOW_THREADS
        Py_DECREF(db_obj);
        return NULL;
    }

    uint64_t    commit_lsn = 0;
    vx_status_t rc;
    Py_BEGIN_ALLOW_THREADS
    rc = vx_tx_commit(tx, &commit_lsn);
    vx_tx_destroy(tx);
    Py_END_ALLOW_THREADS

    vex_db_leave(db_obj);
    Py_DECREF(db_obj);

    if (rc != VX_OK) {
        vex_set_py_error(st, rc, NULL);
        return NULL;
    }
    Py_RETURN_NONE;
}

static PyObject *vex_tx_enter(PyObject *obj, PyObject *Py_UNUSED(ignored)) {
    VexTxObject *self    = (VexTxObject *)obj;
    VexModState *st      = vex_state_from_obj(obj);
    bool         active  = false;
    bool         in_use  = false;

    Py_BEGIN_CRITICAL_SECTION(obj)
    in_use = self->in_use;
    active = (self->tx != NULL);
    Py_END_CRITICAL_SECTION()

    if (in_use || !active) {
        PyErr_SetString(st->vex_error, "cannot enter finished or busy transaction");
        return NULL;
    }
    self->prev_tls_tx = g_tls_active_tx;
    g_tls_active_tx   = self;
    return Py_NewRef(obj);
}

static PyObject *vex_tx_exit(PyObject *obj, PyObject *args) {
    VexTxObject *self = (VexTxObject *)obj;
    VexModState *st   = vex_state_from_obj(obj);

    if (g_tls_active_tx == self) {
        g_tls_active_tx   = self->prev_tls_tx;
        self->prev_tls_tx = NULL;
    }

    PyObject *exc_type = NULL, *exc_val = NULL, *exc_tb = NULL;
    if (!PyArg_ParseTuple(args, "|OOO", &exc_type, &exc_val, &exc_tb)) {
        return NULL;
    }

    bool      has_ex = (exc_type && exc_type != Py_None);
    PyObject *r      = vex_tx_finish(self, st, !has_ex, true);
    if (!r) return NULL;
    Py_DECREF(r);
    Py_RETURN_FALSE;
}

static PyObject *vex_tx_commit_py(PyObject *obj, PyObject *Py_UNUSED(ignored)) {
    return vex_tx_finish((VexTxObject *)obj, vex_state_from_obj(obj), true, false);
}

static PyObject *vex_tx_rollback_py(PyObject *obj, PyObject *Py_UNUSED(ignored)) {
    return vex_tx_finish((VexTxObject *)obj, vex_state_from_obj(obj), false, false);
}

static PyObject *vex_tx_q(PyObject *obj, PyObject *args, PyObject *kwargs) {
    VexTxObject *self = (VexTxObject *)obj;
    VexModState *st   = vex_state_from_obj(obj);
    if (!self->db_obj) {
        PyErr_SetString(st->vex_error, "transaction is no longer active");
        return NULL;
    }
    return vex_exec_query(self->db_obj, self, st, args, kwargs);
}

static PyObject *vex_tx_put(PyObject *obj, PyObject *args, PyObject *kwargs) {
    VexTxObject *self = (VexTxObject *)obj;
    VexModState *st   = vex_state_from_obj(obj);
    if (!self->db_obj) {
        PyErr_SetString(st->vex_error, "transaction is no longer active");
        return NULL;
    }
    return vex_exec_put(self->db_obj, self, st, args, kwargs);
}

static PyMethodDef vex_tx_methods[] = {
    { "q",         (PyCFunction)(void (*)(void))vex_tx_q,   METH_VARARGS | METH_KEYWORDS, "Execute query or mutation in transaction" },
    { "put",       (PyCFunction)(void (*)(void))vex_tx_put, METH_VARARGS | METH_KEYWORDS, "Stage structured row dict in transaction" },
    { "commit",    (PyCFunction)vex_tx_commit_py,           METH_NOARGS,                  "Commit transaction" },
    { "rollback",  (PyCFunction)vex_tx_rollback_py,         METH_NOARGS,                  "Rollback transaction" },
    { "__enter__", (PyCFunction)vex_tx_enter,               METH_NOARGS,                  "Enter context manager" },
    { "__exit__",  (PyCFunction)vex_tx_exit,                METH_VARARGS,                 "Exit context manager" },
    { NULL, NULL, 0, NULL }
};

static PyType_Slot vex_tx_slots[] = {
    { Py_tp_traverse, (void *)vex_tx_traverse },
    { Py_tp_clear,    (void *)vex_tx_clear    },
    { Py_tp_dealloc,  (void *)vex_tx_dealloc  },
    { Py_tp_methods,  vex_tx_methods          },
    { 0, NULL }
};

static PyType_Spec vex_tx_spec = {
    .name      = "vex._vex.Transaction",
    .basicsize = sizeof(VexTxObject),
    .flags     = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC | Py_TPFLAGS_DISALLOW_INSTANTIATION,
    .slots     = vex_tx_slots
};

/* ============================================================================
 * 10. VexColumnViewObject (Contiguous V2 Vector + PEP 3118 + Arrow C Array)
 * ============================================================================ */
static PyObject *vex_colview_create(VexModState *st, VexResultObject *res_obj, uint32_t col_idx) {
    vx_result_t *res = res_obj->res;
    if (!res || col_idx >= res->ncols) {
        PyErr_SetString(PyExc_IndexError, "column index out of range");
        return NULL;
    }

    vx_vec_t    vec;
    memset(&vec, 0, sizeof(vec));
    vx_status_t rc = vx_result_get_contiguous_col(res, col_idx, &vec);
    if (rc != VX_OK) {
        vex_set_py_error(st, rc, "failed to materialize contiguous column");
        return NULL;
    }

    VexColumnViewObject *cv = PyObject_GC_New(VexColumnViewObject, st->colview_type);
    if (!cv) {
        vx_owner_release(vec.owner);
        return NULL;
    }

    cv->res_obj = (VexResultObject *)Py_NewRef((PyObject *)res_obj);
    cv->col_idx = col_idx;
    cv->name    = res->col_names[col_idx];
    cv->vec     = vec;

    switch (vec.type) {
    case VX_TYPE_I64:  cv->format = "q"; cv->itemsize = 8; break;
    case VX_TYPE_U64:  cv->format = "Q"; cv->itemsize = 8; break;
    case VX_TYPE_F64:  cv->format = "d"; cv->itemsize = 8; break;
    case VX_TYPE_BOOL: cv->format = "?"; cv->itemsize = 1; break;
    default:           cv->format = NULL; cv->itemsize = 0; break;
    }
    cv->shape[0]   = (Py_ssize_t)vec.phys_len;
    cv->strides[0] = cv->itemsize;

    PyObject_GC_Track((PyObject *)cv);
    return (PyObject *)cv;
}

static int vex_colview_getbuffer(PyObject *obj, Py_buffer *view, int flags) {
    VexColumnViewObject *self = (VexColumnViewObject *)obj;
    if ((flags & PyBUF_WRITABLE) != 0) {
        PyErr_SetString(PyExc_BufferError, "Vex ColumnView is read-only");
        return -1;
    }
    if (!self->format) {
        PyErr_SetString(PyExc_TypeError, "PEP 3118 buffer protocol supports numeric/bool columns");
        return -1;
    }

    static const uint8_t k_empty_buf[8] = { 0 };
    view->internal   = NULL;
    view->obj        = Py_NewRef(obj);
    view->buf        = (self->vec.phys_len > 0u && self->vec.data)
                           ? (void *)self->vec.data
                           : (void *)k_empty_buf;
    view->len        = self->shape[0] * self->itemsize;
    view->readonly   = 1;
    view->itemsize   = self->itemsize;
    view->format     = (flags & PyBUF_FORMAT) ? (char *)self->format : NULL;
    view->ndim       = 1;
    view->shape      = (flags & PyBUF_ND)      ? self->shape   : NULL;
    view->strides    = (flags & PyBUF_STRIDES) ? self->strides : NULL;
    view->suboffsets = NULL;
    return 0;
}

static void vex_colview_releasebuffer(PyObject *obj, Py_buffer *view) {
    (void)obj;
    (void)view;
}

static int vex_colview_traverse(PyObject *obj, visitproc visit, void *arg) {
    VexColumnViewObject *self = (VexColumnViewObject *)obj;
    Py_VISIT(Py_TYPE(obj));
    Py_VISIT(self->res_obj);
    return 0;
}

static int vex_colview_clear(PyObject *obj) {
    VexColumnViewObject *self = (VexColumnViewObject *)obj;
    if (self->vec.owner) {
        vx_owner_release(self->vec.owner);
        self->vec.owner = NULL;
    }
    self->vec.data     = NULL;
    self->vec.validity = NULL;
    self->vec.strpool  = NULL;
    self->name         = NULL;
    Py_CLEAR(self->res_obj);
    return 0;
}

static void vex_colview_dealloc(PyObject *obj) {
    PyTypeObject *tp = Py_TYPE(obj);
    PyObject_GC_UnTrack(obj);
    (void)vex_colview_clear(obj);
    tp->tp_free(obj);
    Py_DECREF(tp);
}

static Py_ssize_t vex_colview_len(PyObject *obj) {
    VexColumnViewObject *self = (VexColumnViewObject *)obj;
    return (Py_ssize_t)self->vec.phys_len;
}

static PyObject *vex_colview_item(PyObject *obj, Py_ssize_t idx) {
    VexColumnViewObject *self = (VexColumnViewObject *)obj;
    if (idx < 0 || idx >= (Py_ssize_t)self->vec.phys_len) {
        PyErr_SetString(PyExc_IndexError, "index out of range");
        return NULL;
    }
    return vx_vec_cell_to_py(&self->vec, (uint32_t)idx);
}

static PyObject *vex_colview_subscript(PyObject *obj, PyObject *key) {
    VexColumnViewObject *self = (VexColumnViewObject *)obj;
    Py_ssize_t           len  = (Py_ssize_t)self->vec.phys_len;

    if (PyIndex_Check(key)) {
        Py_ssize_t idx = PyNumber_AsSsize_t(key, PyExc_IndexError);
        if (idx == -1 && PyErr_Occurred()) return NULL;
        if (idx < 0) idx += len;
        if (idx < 0 || idx >= len) {
            PyErr_SetString(PyExc_IndexError, "index out of range");
            return NULL;
        }
        return vx_vec_cell_to_py(&self->vec, (uint32_t)idx);
    }

    if (PySlice_Check(key)) {
        Py_ssize_t start = 0, stop = 0, step = 0, slicelen = 0;
        if (PySlice_GetIndicesEx(key, len, &start, &stop, &step, &slicelen) < 0) {
            return NULL;
        }
        PyObject *lst = PyList_New(slicelen);
        if (!lst) return NULL;
        for (Py_ssize_t i = 0, r = start; i < slicelen; i++, r += step) {
            PyObject *cell = vx_vec_cell_to_py(&self->vec, (uint32_t)r);
            if (!cell) { Py_DECREF(lst); return NULL; }
            PyList_SET_ITEM(lst, i, cell);
        }
        return lst;
    }

    PyErr_SetString(PyExc_TypeError, "column indices must be integers or slices");
    return NULL;
}

static PyObject *vex_colview_to_list(PyObject *obj, PyObject *Py_UNUSED(ignored)) {
    VexColumnViewObject *self = (VexColumnViewObject *)obj;
    uint32_t             n    = self->vec.phys_len;

    PyObject *lst = PyList_New((Py_ssize_t)n);
    if (!lst) return NULL;
    for (uint32_t r = 0; r < n; r++) {
        PyObject *cell = vx_vec_cell_to_py(&self->vec, r);
        if (!cell) { Py_DECREF(lst); return NULL; }
        PyList_SET_ITEM(lst, (Py_ssize_t)r, cell);
    }
    return lst;
}

static PyObject *vex_colview_np(PyObject *obj, PyObject *Py_UNUSED(ignored)) {
    PyObject *np_mod = PyImport_ImportModule("numpy");
    if (np_mod) {
        PyObject *arr = PyObject_CallMethod(np_mod, "asarray", "O", obj);
        Py_DECREF(np_mod);
        if (arr) return arr;
        if (!PyErr_ExceptionMatches(PyExc_ImportError) &&
            !PyErr_ExceptionMatches(PyExc_BufferError) &&
            !PyErr_ExceptionMatches(PyExc_TypeError)) {
            return NULL;
        }
        PyErr_Clear();
    }
    return PyMemoryView_FromObject(obj);
}

static PyObject *vex_colview_arrow_array_py(PyObject *obj, PyObject *args, PyObject *kwargs) {
    VexColumnViewObject *self = (VexColumnViewObject *)obj;
    PyObject            *req  = Py_None;
    static char *kwlist[] = { "requested_schema", NULL };
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|O:__arrow_c_array__", kwlist, &req)) {
        return NULL;
    }
    vx_owner_t *aux_owner = (self->res_obj && self->res_obj->res)
                                ? &self->res_obj->res->hdr
                                : NULL;
    return vex_colview_arrow_c_array(&self->vec, self->name, aux_owner, req);
}

static PyObject *vex_colview_name_getter(PyObject *obj, void *Py_UNUSED(closure)) {
    VexColumnViewObject *self = (VexColumnViewObject *)obj;
    return PyUnicode_FromString(self->name ? self->name : "");
}

static PyObject *vex_colview_dtype_getter(PyObject *obj, void *Py_UNUSED(closure)) {
    VexColumnViewObject *self = (VexColumnViewObject *)obj;
    return PyUnicode_FromString(vx_type_name_str(self->vec.type));
}

static PyObject *vex_colview_has_nulls_getter(PyObject *obj, void *Py_UNUSED(closure)) {
    VexColumnViewObject *self = (VexColumnViewObject *)obj;
    uint32_t             n    = self->vec.phys_len;
    if (!self->vec.has_nulls || !self->vec.validity || n == 0u) {
        Py_RETURN_FALSE;
    }

    const uint64_t *val  = self->vec.validity;
    uint32_t        full = n >> 6;
    uint32_t        rem  = n & 63u;
    for (uint32_t w = 0; w < full; w++) {
        if (val[w] != UINT64_MAX) Py_RETURN_TRUE;
    }
    if (rem > 0u) {
        uint64_t mask = (1ULL << rem) - 1ULL;
        if ((val[full] & mask) != mask) Py_RETURN_TRUE;
    }
    Py_RETURN_FALSE;
}

static PyGetSetDef vex_colview_getset[] = {
    { "name",      vex_colview_name_getter,      NULL, "Column name", NULL },
    { "dtype",     vex_colview_dtype_getter,     NULL, "Column data type", NULL },
    { "has_nulls", vex_colview_has_nulls_getter, NULL, "Whether column contains NULL values", NULL },
    { NULL, NULL, NULL, NULL, NULL }
};

static PyMethodDef vex_colview_methods[] = {
    { "to_list",           (PyCFunction)vex_colview_to_list,                        METH_NOARGS,                  "Materialize column as list" },
    { "np",                (PyCFunction)vex_colview_np,                             METH_NOARGS,                  "NumPy ndarray / memoryview view" },
    { "__arrow_c_array__", (PyCFunction)(void (*)(void))vex_colview_arrow_array_py, METH_VARARGS | METH_KEYWORDS, "Export Arrow C Data Interface capsules" },
    { NULL, NULL, 0, NULL }
};

static PyType_Slot vex_colview_slots[] = {
    { Py_tp_traverse,      (void *)vex_colview_traverse      },
    { Py_tp_clear,         (void *)vex_colview_clear         },
    { Py_tp_dealloc,       (void *)vex_colview_dealloc       },
    { Py_sq_length,        (void *)vex_colview_len           },
    { Py_sq_item,          (void *)vex_colview_item          },
    { Py_mp_length,        (void *)vex_colview_len           },
    { Py_mp_subscript,     (void *)vex_colview_subscript     },
    { Py_bf_getbuffer,     (void *)vex_colview_getbuffer     },
    { Py_bf_releasebuffer, (void *)vex_colview_releasebuffer },
    { Py_tp_getset,        vex_colview_getset                },
    { Py_tp_methods,       vex_colview_methods               },
    { 0, NULL }
};

static PyType_Spec vex_colview_spec = {
    .name      = "vex._vex.ColumnView",
    .basicsize = sizeof(VexColumnViewObject),
    .flags     = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC | Py_TPFLAGS_DISALLOW_INSTANTIATION,
    .slots     = vex_colview_slots
};

/* ============================================================================
 * 11. VexResultObject & VexResultIterObject (V2 Owner-Refcounted Result)
 * ============================================================================ */
static PyObject *vx_result_build_row_tuple(const vx_result_t *res,
                                           uint32_t batch_idx,
                                           uint32_t local_row) {
    uint32_t  ncols = res->ncols;
    PyObject *tup   = PyTuple_New((Py_ssize_t)ncols);
    if (!tup) return NULL;
    const vx_res_batch_t *rb = &res->batches[batch_idx];
    for (uint32_t c = 0; c < ncols; c++) {
        PyObject *cell = vx_vec_cell_to_py(&rb->cols[c], local_row);
        if (!cell) {
            Py_DECREF(tup);
            return NULL;
        }
        PyTuple_SET_ITEM(tup, (Py_ssize_t)c, cell);
    }
    return tup;
}

static bool vx_result_locate_row(const vx_result_t *res, Py_ssize_t row_idx,
                                 uint32_t *out_batch, uint32_t *out_local) {
    if (!res || res->total_rows == 0ULL) return false;
    if (row_idx < 0) {
        if (res->total_rows > (uint64_t)PY_SSIZE_T_MAX) return false;
        row_idx += (Py_ssize_t)res->total_rows;
    }
    if (row_idx < 0 || (uint64_t)row_idx >= res->total_rows) return false;

    uint64_t rem = (uint64_t)row_idx;
    for (uint32_t b = 0; b < res->nbatches; b++) {
        uint32_t bn = res->batches[b].nrows;
        if (rem < (uint64_t)bn) {
            *out_batch = b;
            *out_local = (uint32_t)rem;
            return true;
        }
        rem -= (uint64_t)bn;
    }
    return false;
}

static int vex_result_iter_traverse(PyObject *obj, visitproc visit, void *arg) {
    VexResultIterObject *self = (VexResultIterObject *)obj;
    Py_VISIT(Py_TYPE(obj));
    Py_VISIT(self->res_obj);
    return 0;
}

static int vex_result_iter_clear(PyObject *obj) {
    VexResultIterObject *self = (VexResultIterObject *)obj;
    Py_CLEAR(self->res_obj);
    return 0;
}

static void vex_result_iter_dealloc(PyObject *obj) {
    PyTypeObject *tp = Py_TYPE(obj);
    PyObject_GC_UnTrack(obj);
    (void)vex_result_iter_clear(obj);
    tp->tp_free(obj);
    Py_DECREF(tp);
}

static PyObject *vex_result_iter_next(PyObject *obj) {
    VexResultIterObject *self    = (VexResultIterObject *)obj;
    VexResultObject     *res_ref = NULL;
    VexResultObject     *drop    = NULL;
    uint32_t             b       = 0;
    uint32_t             r       = 0;

    Py_BEGIN_CRITICAL_SECTION(obj)
    vx_result_t *res = self->res_obj ? self->res_obj->res : NULL;
    if (res) {
        while (self->batch_idx < res->nbatches &&
               self->local_row >= res->batches[self->batch_idx].nrows) {
            self->batch_idx++;
            self->local_row = 0;
        }
        if (self->batch_idx < res->nbatches) {
            b = self->batch_idx;
            r = self->local_row++;
            res_ref = (VexResultObject *)Py_NewRef((PyObject *)self->res_obj);
        } else {
            drop          = self->res_obj;
            self->res_obj = NULL;
        }
    }
    Py_END_CRITICAL_SECTION()

    Py_XDECREF(drop);
    if (!res_ref) return NULL;
    PyObject *tup = vx_result_build_row_tuple(res_ref->res, b, r);
    Py_DECREF(res_ref);
    return tup;
}

static PyType_Slot vex_result_iter_slots[] = {
    { Py_tp_traverse, (void *)vex_result_iter_traverse },
    { Py_tp_clear,    (void *)vex_result_iter_clear    },
    { Py_tp_dealloc,  (void *)vex_result_iter_dealloc  },
    { Py_tp_iter,     (void *)PyObject_SelfIter        },
    { Py_tp_iternext, (void *)vex_result_iter_next     },
    { 0, NULL }
};

static PyType_Spec vex_result_iter_spec = {
    .name      = "vex._vex._ResultIter",
    .basicsize = sizeof(VexResultIterObject),
    .flags     = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC | Py_TPFLAGS_DISALLOW_INSTANTIATION,
    .slots     = vex_result_iter_slots
};

static PyObject *vex_result_wrap(VexModState *st, vx_result_t *res, bool is_explain) {
    VexResultObject *obj = PyObject_GC_New(VexResultObject, st->result_type);
    if (!obj) {
        vx_owner_release(&res->hdr);
        return NULL;
    }
    obj->res        = res;
    obj->col_map    = NULL;
    obj->is_explain = is_explain;
    PyObject_GC_Track((PyObject *)obj);
    return (PyObject *)obj;
}

static Py_ssize_t vex_result_len(PyObject *obj) {
    VexResultObject *self = (VexResultObject *)obj;
    return (Py_ssize_t)self->res->total_rows;
}

static PyObject *vex_result_ensure_col_map(VexResultObject *self) {
    PyObject *map = NULL;

    Py_BEGIN_CRITICAL_SECTION((PyObject *)self)
    if (self->col_map) map = Py_NewRef(self->col_map);
    Py_END_CRITICAL_SECTION()
    if (map) return map;

    PyObject *built = PyDict_New();
    if (!built) return NULL;
    for (uint32_t c = 0; c < self->res->ncols; c++) {
        PyObject *k = PyUnicode_FromString(self->res->col_names[c]);
        PyObject *v = PyLong_FromUnsignedLong(c);
        int rc = (k && v) ? PyDict_SetItem(built, k, v) : -1;
        Py_XDECREF(k);
        Py_XDECREF(v);
        if (rc != 0) {
            Py_DECREF(built);
            return NULL;
        }
    }

    Py_BEGIN_CRITICAL_SECTION((PyObject *)self)
    if (!self->col_map) self->col_map = Py_NewRef(built);
    map = Py_NewRef(self->col_map);
    Py_END_CRITICAL_SECTION()

    Py_DECREF(built);
    return map;
}

static PyObject *vex_result_subscript(PyObject *obj, PyObject *key) {
    VexResultObject *self = (VexResultObject *)obj;
    VexModState     *st   = vex_state_from_obj(obj);

    if (PyUnicode_Check(key)) {
        PyObject *cmap = vex_result_ensure_col_map(self);
        if (!cmap) return NULL;
        PyObject *idx_obj = PyDict_GetItemWithError(cmap, key);
        if (!idx_obj) {
            Py_DECREF(cmap);
            if (!PyErr_Occurred()) PyErr_SetObject(PyExc_KeyError, key);
            return NULL;
        }
        uint32_t col_idx = (uint32_t)PyLong_AsUnsignedLong(idx_obj);
        Py_DECREF(cmap);
        return vex_colview_create(st, self, col_idx);
    }

    if (PyIndex_Check(key)) {
        Py_ssize_t idx = PyNumber_AsSsize_t(key, PyExc_IndexError);
        if (idx == -1 && PyErr_Occurred()) return NULL;
        uint32_t b = 0, r = 0;
        if (!vx_result_locate_row(self->res, idx, &b, &r)) {
            PyErr_SetString(PyExc_IndexError, "row index out of range");
            return NULL;
        }
        return vx_result_build_row_tuple(self->res, b, r);
    }

    if (PySlice_Check(key)) {
        if (self->res->total_rows > (uint64_t)PY_SSIZE_T_MAX) {
            return PyErr_NoMemory();
        }
        Py_ssize_t start = 0, stop = 0, step = 0, slicelen = 0;
        if (PySlice_GetIndicesEx(key, (Py_ssize_t)self->res->total_rows,
                                 &start, &stop, &step, &slicelen) < 0) {
            return NULL;
        }
        PyObject *lst = PyList_New(slicelen);
        if (!lst) return NULL;
        for (Py_ssize_t i = 0, idx = start; i < slicelen; i++, idx += step) {
            uint32_t b = 0, r = 0;
            if (!vx_result_locate_row(self->res, idx, &b, &r)) {
                Py_DECREF(lst);
                PyErr_SetString(PyExc_IndexError, "row index out of range");
                return NULL;
            }
            PyObject *tup = vx_result_build_row_tuple(self->res, b, r);
            if (!tup) { Py_DECREF(lst); return NULL; }
            PyList_SET_ITEM(lst, i, tup);
        }
        return lst;
    }

    PyErr_SetString(PyExc_TypeError, "Result index must be column name str, row int, or slice");
    return NULL;
}

static PyObject *vex_result_iter(PyObject *obj) {
    VexModState         *st = vex_state_from_obj(obj);
    VexResultIterObject *it = PyObject_GC_New(VexResultIterObject, st->result_iter_type);
    if (!it) return NULL;
    it->res_obj   = (VexResultObject *)Py_NewRef(obj);
    it->batch_idx = 0;
    it->local_row = 0;
    PyObject_GC_Track((PyObject *)it);
    return (PyObject *)it;
}

static PyObject *vex_result_rows(PyObject *obj, PyObject *Py_UNUSED(ignored)) {
    VexResultObject   *self = (VexResultObject *)obj;
    const vx_result_t *res  = self->res;

    if (res->total_rows > (uint64_t)PY_SSIZE_T_MAX) return PyErr_NoMemory();
    PyObject *lst = PyList_New((Py_ssize_t)res->total_rows);
    if (!lst) return NULL;

    Py_ssize_t out_i = 0;
    for (uint32_t b = 0; b < res->nbatches; b++) {
        uint32_t bn = res->batches[b].nrows;
        for (uint32_t r = 0; r < bn; r++) {
            PyObject *tup = vx_result_build_row_tuple(res, b, r);
            if (!tup) { Py_DECREF(lst); return NULL; }
            PyList_SET_ITEM(lst, out_i++, tup);
        }
    }
    return lst;
}

static PyObject *vex_result_to_dicts(PyObject *obj, PyObject *Py_UNUSED(ignored)) {
    VexResultObject   *self = (VexResultObject *)obj;
    const vx_result_t *res  = self->res;

    if (res->total_rows > (uint64_t)PY_SSIZE_T_MAX) return PyErr_NoMemory();
    PyObject *lst = PyList_New((Py_ssize_t)res->total_rows);
    if (!lst) return NULL;

    PyObject  *stack_keys[VX_PY_MAX_COLS];
    PyObject **keys = stack_keys;
    if (res->ncols > VX_PY_MAX_COLS) {
        keys = (PyObject **)PyMem_Malloc((size_t)res->ncols * sizeof(PyObject *));
        if (!keys) { Py_DECREF(lst); return PyErr_NoMemory(); }
    }

    for (uint32_t c = 0; c < res->ncols; c++) {
        keys[c] = PyUnicode_FromString(res->col_names[c]);
        if (!keys[c]) {
            for (uint32_t j = 0; j < c; j++) Py_DECREF(keys[j]);
            if (keys != stack_keys) PyMem_Free(keys);
            Py_DECREF(lst);
            return NULL;
        }
    }

    Py_ssize_t out_i = 0;
    for (uint32_t b = 0; b < res->nbatches; b++) {
        const vx_res_batch_t *rb = &res->batches[b];
        for (uint32_t r = 0; r < rb->nrows; r++) {
            PyObject *d = PyDict_New();
            if (!d) goto fail;
            for (uint32_t c = 0; c < res->ncols; c++) {
                PyObject *cell = vx_vec_cell_to_py(&rb->cols[c], r);
                if (!cell || PyDict_SetItem(d, keys[c], cell) < 0) {
                    Py_XDECREF(cell);
                    Py_DECREF(d);
                    goto fail;
                }
                Py_DECREF(cell);
            }
            PyList_SET_ITEM(lst, out_i++, d);
        }
    }

    for (uint32_t c = 0; c < res->ncols; c++) Py_DECREF(keys[c]);
    if (keys != stack_keys) PyMem_Free(keys);
    return lst;

fail:
    for (uint32_t c = 0; c < res->ncols; c++) Py_DECREF(keys[c]);
    if (keys != stack_keys) PyMem_Free(keys);
    Py_DECREF(lst);
    return NULL;
}

static PyObject *vex_result_nrows_getter(PyObject *obj, void *Py_UNUSED(closure)) {
    VexResultObject *self = (VexResultObject *)obj;
    return PyLong_FromUnsignedLongLong((unsigned long long)self->res->total_rows);
}

static PyObject *vex_result_ncols_getter(PyObject *obj, void *Py_UNUSED(closure)) {
    VexResultObject *self = (VexResultObject *)obj;
    return PyLong_FromUnsignedLong(self->res->ncols);
}

static PyObject *vex_result_nbatches_getter(PyObject *obj, void *Py_UNUSED(closure)) {
    VexResultObject *self = (VexResultObject *)obj;
    return PyLong_FromUnsignedLong(self->res->nbatches);
}

static PyObject *vex_result_rows_affected_getter(PyObject *obj, void *Py_UNUSED(closure)) {
    (void)obj;
    return PyLong_FromLong(0);
}

static PyObject *vex_result_columns_getter(PyObject *obj, void *Py_UNUSED(closure)) {
    VexResultObject *self = (VexResultObject *)obj;
    PyObject *tup = PyTuple_New((Py_ssize_t)self->res->ncols);
    if (!tup) return NULL;
    for (uint32_t c = 0; c < self->res->ncols; c++) {
        PyObject *s = PyUnicode_FromString(self->res->col_names[c]);
        if (!s) { Py_DECREF(tup); return NULL; }
        PyTuple_SET_ITEM(tup, (Py_ssize_t)c, s);
    }
    return tup;
}

static PyObject *vex_result_dtypes_getter(PyObject *obj, void *Py_UNUSED(closure)) {
    VexResultObject *self = (VexResultObject *)obj;
    PyObject *tup = PyTuple_New((Py_ssize_t)self->res->ncols);
    if (!tup) return NULL;
    for (uint32_t c = 0; c < self->res->ncols; c++) {
        PyObject *s = PyUnicode_FromString(vx_type_name_str(self->res->col_types[c]));
        if (!s) { Py_DECREF(tup); return NULL; }
        PyTuple_SET_ITEM(tup, (Py_ssize_t)c, s);
    }
    return tup;
}

static PyObject *vex_result_explain_getter(PyObject *obj, void *Py_UNUSED(closure)) {
    VexResultObject   *self = (VexResultObject *)obj;
    const vx_result_t *res  = self->res;
    if (self->is_explain && res->ncols == 1u && res->nbatches == 1u &&
        res->batches[0].nrows == 1u && res->col_types[0] == VX_TYPE_STR &&
        strcmp(res->col_names[0], "plan") == 0) {
        return vx_vec_cell_to_py(&res->batches[0].cols[0], 0);
    }
    Py_RETURN_NONE;
}

static PyObject *vex_result_arrow_schema_py(PyObject *obj, PyObject *Py_UNUSED(ignored)) {
    VexResultObject *self = (VexResultObject *)obj;
    return vex_result_arrow_c_schema(self->res);
}

static PyObject *vex_result_arrow_stream_py(PyObject *obj, PyObject *args, PyObject *kwargs) {
    VexResultObject *self = (VexResultObject *)obj;
    PyObject        *req  = Py_None;
    static char *kwlist[] = { "requested_schema", NULL };
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|O:__arrow_c_stream__", kwlist, &req)) {
        return NULL;
    }
    return vex_result_arrow_c_stream(self->res, req);
}

static PyGetSetDef vex_result_getset[] = {
    { "columns",       vex_result_columns_getter,       NULL, "Column names tuple", NULL },
    { "dtypes",        vex_result_dtypes_getter,        NULL, "Column dtypes tuple", NULL },
    { "nbatches",      vex_result_nbatches_getter,      NULL, "Number of batches in result", NULL },
    { "nrows",         vex_result_nrows_getter,         NULL, "Number of rows in result", NULL },
    { "ncols",         vex_result_ncols_getter,         NULL, "Number of columns in result", NULL },
    { "rows_affected", vex_result_rows_affected_getter, NULL, "Rows affected (V1 compat; 0 in V2)", NULL },
    { "explain",       vex_result_explain_getter,       NULL, "Query explain text when issued with '?'", NULL },
    { NULL, NULL, NULL, NULL, NULL }
};

static PyMethodDef vex_result_methods[] = {
    { "to_dicts",           (PyCFunction)vex_result_to_dicts,                             METH_NOARGS,                  "Materialize rows as list of dicts" },
    { "rows",               (PyCFunction)vex_result_rows,                                 METH_NOARGS,                  "Materialize rows as list of tuples" },
    { "dicts",              (PyCFunction)vex_result_to_dicts,                             METH_NOARGS,                  "Materialize rows as list of dicts (alias for to_dicts)" },
    { "__arrow_c_schema__", (PyCFunction)vex_result_arrow_schema_py,                      METH_NOARGS,                  "Export ArrowSchema capsule" },
    { "__arrow_c_stream__", (PyCFunction)(void (*)(void))vex_result_arrow_stream_py,      METH_VARARGS | METH_KEYWORDS, "Export Arrow C Stream capsule" },
    { NULL, NULL, 0, NULL }
};

static int vex_result_traverse(PyObject *obj, visitproc visit, void *arg) {
    VexResultObject *self = (VexResultObject *)obj;
    Py_VISIT(Py_TYPE(obj));
    Py_VISIT(self->col_map);
    return 0;
}

static int vex_result_clear(PyObject *obj) {
    VexResultObject *self = (VexResultObject *)obj;
    Py_CLEAR(self->col_map);
    return 0;
}

static void vex_result_dealloc(PyObject *obj) {
    VexResultObject *self = (VexResultObject *)obj;
    PyTypeObject    *tp   = Py_TYPE(obj);
    PyObject_GC_UnTrack(obj);

    Py_CLEAR(self->col_map);
    if (self->res) {
        vx_owner_release(&self->res->hdr);
        self->res = NULL;
    }
    tp->tp_free(obj);
    Py_DECREF(tp);
}

static PyType_Slot vex_result_slots[] = {
    { Py_tp_traverse,  (void *)vex_result_traverse  },
    { Py_tp_clear,     (void *)vex_result_clear     },
    { Py_tp_dealloc,   (void *)vex_result_dealloc   },
    { Py_tp_iter,      (void *)vex_result_iter      },
    { Py_sq_length,    (void *)vex_result_len       },
    { Py_mp_length,    (void *)vex_result_len       },
    { Py_mp_subscript, (void *)vex_result_subscript },
    { Py_tp_getset,    vex_result_getset            },
    { Py_tp_methods,   vex_result_methods           },
    { 0, NULL }
};

static PyType_Spec vex_result_spec = {
    .name      = "vex._vex.Result",
    .basicsize = sizeof(VexResultObject),
    .flags     = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC | Py_TPFLAGS_DISALLOW_INSTANTIATION,
    .slots     = vex_result_slots
};

/* ============================================================================
 * 12. Module Entry Points & Multi-Phase Init (Py_MOD_GIL_NOT_USED)
 * ============================================================================ */
static PyObject *py_vex_open(PyObject *mod, PyObject *args, PyObject *kwargs) {
    VexModState       *st                = (VexModState *)PyModule_GetState(mod);
    PyObject          *path_obj          = Py_None;
    unsigned long long max_memory_bytes  = 0;
    unsigned long long work_mem_bytes    = 0;
    int                wal_sync_flag     = -1;
    /* Legacy V1 kwargs accepted cleanly for backwards compatibility */
    unsigned int       workers           = 0;
    unsigned int       chunk_rows        = 0;
    unsigned long long max_readers       = 0;
    unsigned int       flush_interval_us = 0;
    int                fsync_flag        = -1;

    static char *kwlist[] = {
        "path", "max_memory_bytes", "work_mem_bytes", "wal_sync",
        "workers", "chunk_rows", "max_readers", "flush_interval_us", "fsync",
        NULL
    };
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|OKKpIIKIp:open", kwlist,
                                     &path_obj, &max_memory_bytes, &work_mem_bytes, &wal_sync_flag,
                                     &workers, &chunk_rows, &max_readers, &flush_interval_us, &fsync_flag)) {
        return NULL;
    }
    (void)workers;
    (void)chunk_rows;
    (void)max_readers;
    (void)flush_interval_us;

    bool wal_sync = true;
    if (wal_sync_flag != -1) {
        wal_sync = (wal_sync_flag != 0);
    } else if (fsync_flag != -1) {
        wal_sync = (fsync_flag != 0);
    }

    PyObject   *fs_bytes = NULL;
    char        tmp_dir_buf[PATH_MAX];
    char       *owned_temp_dir = NULL;
    const char *dir_path       = NULL;

    if (path_obj == Py_None) {
        if (!vex_make_temp_dir(tmp_dir_buf, sizeof(tmp_dir_buf))) {
            PyErr_SetFromErrno(st->vex_error);
            return NULL;
        }
        size_t tlen = strlen(tmp_dir_buf);
        owned_temp_dir = (char *)malloc(tlen + 1u);
        if (!owned_temp_dir) {
            vex_remove_dir_recursive(tmp_dir_buf);
            return PyErr_NoMemory();
        }
        memcpy(owned_temp_dir, tmp_dir_buf, tlen + 1u);
        dir_path = owned_temp_dir;
    } else {
        if (!PyUnicode_FSConverter(path_obj, &fs_bytes)) {
            return NULL;
        }
        dir_path = PyBytes_AS_STRING(fs_bytes);
        if (vex_path_is_existing_non_dir(dir_path)) {
            Py_DECREF(fs_bytes);
            PyErr_SetString(st->vex_error,
                            "Vex v2 requires a directory path (found existing file; use 'vex migrate-v1' for V1 WAL files)");
            return NULL;
        }
        if (!vex_ensure_dir_exists(dir_path)) {
            Py_DECREF(fs_bytes);
            PyErr_SetFromErrno(st->vex_error);
            return NULL;
        }
    }

    vx_db_t     *db = NULL;
    vx_status_t  rc;
    Py_BEGIN_ALLOW_THREADS
    rc = vx_db_open_ex(dir_path, (size_t)max_memory_bytes, (size_t)work_mem_bytes, wal_sync, &db);
    Py_END_ALLOW_THREADS

    Py_XDECREF(fs_bytes);

    if (rc != VX_OK || !db) {
        if (owned_temp_dir) {
            vex_remove_dir_recursive(owned_temp_dir);
            free(owned_temp_dir);
        }
        vex_set_py_error(st, rc != VX_OK ? rc : VX_ERR_IO, "failed to open vex database");
        return NULL;
    }

    VexDBObject *obj = PyObject_GC_New(VexDBObject, st->db_type);
    if (!obj) {
        vx_db_close(db);
        if (owned_temp_dir) {
            vex_remove_dir_recursive(owned_temp_dir);
            free(owned_temp_dir);
        }
        return NULL;
    }
    if (pthread_mutex_init(&obj->close_mu, NULL) != 0) {
        PyObject_GC_Del(obj);
        vx_db_close(db);
        if (owned_temp_dir) {
            vex_remove_dir_recursive(owned_temp_dir);
            free(owned_temp_dir);
        }
        return PyErr_NoMemory();
    }
    if (pthread_cond_init(&obj->close_cv, NULL) != 0) {
        pthread_mutex_destroy(&obj->close_mu);
        PyObject_GC_Del(obj);
        vx_db_close(db);
        if (owned_temp_dir) {
            vex_remove_dir_recursive(owned_temp_dir);
            free(owned_temp_dir);
        }
        return PyErr_NoMemory();
    }

    obj->db       = db;
    obj->temp_dir = owned_temp_dir;
    atomic_init(&obj->op_state, 0ULL);
    PyObject_GC_Track((PyObject *)obj);
    return (PyObject *)obj;
}

static PyObject *py_vex_simd_backend(PyObject *Py_UNUSED(mod), PyObject *Py_UNUSED(ignored)) {
    const vx_simd_ops_t *ops = vx_simd_detect();
    return PyUnicode_FromString((ops && ops->isa_name) ? ops->isa_name : "scalar");
}

static PyMethodDef vex_mod_methods[] = {
    { "open",         (PyCFunction)(void (*)(void))py_vex_open, METH_VARARGS | METH_KEYWORDS, "Open or create a Vex v2.0 database directory" },
    { "simd_backend", (PyCFunction)py_vex_simd_backend,         METH_NOARGS,                  "Active hardware SIMD instruction set" },
    { NULL, NULL, 0, NULL }
};

static int vex_mod_exec(PyObject *mod) {
    VexModState *st = (VexModState *)PyModule_GetState(mod);
    if (!st) return -1;

    st->vex_error = PyErr_NewException("vex.VexError", PyExc_RuntimeError, NULL);
    if (!st->vex_error) return -1;
    if (PyModule_AddObjectRef(mod, "VexError", st->vex_error) < 0) return -1;

    st->vex_conflict_error = PyErr_NewException("vex.VexConflictError", st->vex_error, NULL);
    if (!st->vex_conflict_error) return -1;
    if (PyModule_AddObjectRef(mod, "VexConflictError", st->vex_conflict_error) < 0) return -1;

    st->db_type          = (PyTypeObject *)PyType_FromModuleAndSpec(mod, &vex_db_spec, NULL);
    st->tx_type          = (PyTypeObject *)PyType_FromModuleAndSpec(mod, &vex_tx_spec, NULL);
    st->result_type      = (PyTypeObject *)PyType_FromModuleAndSpec(mod, &vex_result_spec, NULL);
    st->result_iter_type = (PyTypeObject *)PyType_FromModuleAndSpec(mod, &vex_result_iter_spec, NULL);
    st->colview_type     = (PyTypeObject *)PyType_FromModuleAndSpec(mod, &vex_colview_spec, NULL);
    if (!st->db_type || !st->tx_type || !st->result_type ||
        !st->result_iter_type || !st->colview_type) {
        return -1;
    }

    if (PyModule_AddType(mod, st->db_type) < 0 ||
        PyModule_AddType(mod, st->tx_type) < 0 ||
        PyModule_AddType(mod, st->result_type) < 0 ||
        PyModule_AddType(mod, st->colview_type) < 0) {
        return -1;
    }
    return 0;
}

static int vex_mod_traverse(PyObject *mod, visitproc visit, void *arg) {
    VexModState *st = (VexModState *)PyModule_GetState(mod);
    Py_VISIT(st->db_type);
    Py_VISIT(st->tx_type);
    Py_VISIT(st->result_type);
    Py_VISIT(st->result_iter_type);
    Py_VISIT(st->colview_type);
    Py_VISIT(st->vex_error);
    Py_VISIT(st->vex_conflict_error);
    return 0;
}

static int vex_mod_clear(PyObject *mod) {
    VexModState *st = (VexModState *)PyModule_GetState(mod);
    Py_CLEAR(st->db_type);
    Py_CLEAR(st->tx_type);
    Py_CLEAR(st->result_type);
    Py_CLEAR(st->result_iter_type);
    Py_CLEAR(st->colview_type);
    Py_CLEAR(st->vex_error);
    Py_CLEAR(st->vex_conflict_error);
    return 0;
}

static PyModuleDef_Slot vex_mod_slots[] = {
    { Py_mod_exec, (void *)vex_mod_exec },
#ifdef Py_mod_multiple_interpreters
    { Py_mod_multiple_interpreters, Py_MOD_PER_INTERPRETER_GIL_SUPPORTED },
#endif
#ifdef Py_mod_gil
    { Py_mod_gil, Py_MOD_GIL_NOT_USED },
#endif
    { 0, NULL }
};

static PyModuleDef vex_module_def = {
    PyModuleDef_HEAD_INIT,
    .m_name     = "vex._vex",
    .m_doc      = "Vex v2.0 out-of-core columnar database engine",
    .m_size     = sizeof(VexModState),
    .m_methods  = vex_mod_methods,
    .m_slots    = vex_mod_slots,
    .m_traverse = vex_mod_traverse,
    .m_clear    = vex_mod_clear,
    .m_free     = NULL
};

PyMODINIT_FUNC PyInit__vex(void) {
#if defined(_WIN32)
    (void)_set_fmode(_O_BINARY);
#endif
    return PyModuleDef_Init(&vex_module_def);
}

/* Also export PyInit_vex so module can be imported directly as `vex` or as `vex._vex` */
PyMODINIT_FUNC PyInit_vex(void) {
#if defined(_WIN32)
    (void)_set_fmode(_O_BINARY);
#endif
    return PyModuleDef_Init(&vex_module_def);
}
