#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "vx_mmap_guard.h"

#if defined(__SANITIZE_THREAD__)
#define VX_TSAN_ENABLED 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define VX_TSAN_ENABLED 1
#endif
#endif
#ifndef VX_TSAN_ENABLED
#define VX_TSAN_ENABLED 0
#endif

#define CHECK(cond) do {                                                 \
    if (!(cond)) {                                                       \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
        abort();                                                         \
    }                                                                    \
} while (0)

static vx_status_t return_custom_status(void *raw) {
    return *(const vx_status_t *)raw;
}

#if !defined(_WIN32)
#if !VX_TSAN_ENABLED
typedef struct fault_touch_ctx {
    const void *base;
    size_t      off;
} fault_touch_ctx_t;

static vx_status_t touch_offset_page(void *raw) {
    const fault_touch_ctx_t *tc = (const fault_touch_ctx_t *)raw;
    const volatile uint8_t  *p  = (const volatile uint8_t *)tc->base;
    uint8_t sink = p[tc->off]; /* triggers kernel SIGBUS when beyond truncated EOF */
    (void)sink;
    return VX_OK;
}

typedef struct nested_ctx {
    const void           *inner_base;
    size_t                inner_len;
    const void           *fault_base;
    size_t                fault_off;
    vx_mmap_fault_info_t  inner_fault;
    vx_status_t           inner_rc;
} nested_ctx_t;

static vx_status_t run_nested_guard(void *raw) {
    nested_ctx_t      *nc = (nested_ctx_t *)raw;
    fault_touch_ctx_t  tc = { .base = nc->fault_base, .off = nc->fault_off };
    nc->inner_rc = vx_mmap_guarded_call(touch_offset_page, &tc,
                                        nc->inner_base, nc->inner_len,
                                        &nc->inner_fault);
    return nc->inner_rc;
}
#endif /* !VX_TSAN_ENABLED */

static void *create_truncated_mmap(size_t *out_map_sz, size_t *out_fault_off,
                                   uint8_t fill_byte, int *out_fd) {
    long ps_raw = sysconf(_SC_PAGESIZE);
    size_t ps   = (ps_raw > 0) ? (size_t)ps_raw : 4096u;
    size_t map_sz   = 4u * ps;
    size_t trunc_sz = ps;
    size_t fault_off = 2u * ps;

    char tmpl[] = "/tmp/vex_sigbus_test_XXXXXX";
    int  fd     = mkstemp(tmpl);
    CHECK(fd >= 0);
    (void)unlink(tmpl);

    CHECK(ftruncate(fd, (off_t)map_sz) == 0);
    /* Populate page 0 so valid-page safe_memcpy verifies real contents */
    uint8_t page0[64];
    memset(page0, fill_byte, sizeof(page0));
    ssize_t wr = pwrite(fd, page0, sizeof(page0), 0);
    CHECK(wr == (ssize_t)sizeof(page0));

    void *map = mmap(NULL, map_sz, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(map != MAP_FAILED);

    /* Externally truncate backing file underneath active mmap */
    CHECK(ftruncate(fd, (off_t)trunc_sz) == 0);

    *out_map_sz    = map_sz;
    *out_fault_off = fault_off;
    *out_fd        = fd;
    return map;
}

#if !VX_TSAN_ENABLED
static void test_repeated_sigbus_and_safe_memcpy(void) {
    size_t map_sz = 0, fault_off = 0;
    int    fd     = -1;
    void  *map    = create_truncated_mmap(&map_sz, &fault_off, 0x5Au, &fd);

    /* Valid page 0 safe memcpy succeeds */
    uint8_t dst[64];
    vx_mmap_fault_info_t fault;
    memset(&fault, 0xFF, sizeof(fault));
    CHECK(vx_mmap_safe_memcpy(dst, map, sizeof(dst), map, map_sz, &fault) == VX_OK);
    CHECK(!fault.faulted);
    for (size_t i = 0; i < sizeof(dst); ++i) {
        CHECK(dst[i] == 0x5Au);
    }

    /* Repeat TWICE on the same thread to prove sigsetjmp(buf, 1) unblocked SIGBUS! */
    fault_touch_ctx_t tc = { .base = map, .off = fault_off };
    for (int iter = 0; iter < 2; ++iter) {
        memset(&fault, 0, sizeof(fault));
        vx_status_t st = vx_mmap_guarded_call(touch_offset_page, &tc, map, map_sz, &fault);
        CHECK(st == VX_ERR_IO);
        CHECK(fault.faulted);
        CHECK(fault.fault_addr == (uintptr_t)map + fault_off);
        CHECK(fault.os_code == BUS_ADRERR || fault.os_code == BUS_OBJERR);
    }

    /* Wildcard guard (opt_map_base == NULL) via vx_mmap_safe_memcpy on truncated page */
    memset(&fault, 0, sizeof(fault));
    vx_status_t cpy_st = vx_mmap_safe_memcpy(dst, (const uint8_t *)map + fault_off, 16u,
                                             NULL, 0u, &fault);
    CHECK(cpy_st == VX_ERR_IO);
    CHECK(fault.faulted);
    CHECK(fault.fault_addr == (uintptr_t)map + fault_off);

    CHECK(munmap(map, map_sz) == 0);
    CHECK(close(fd) == 0);
}

static void test_nested_guards_and_range_isolation(void) {
    size_t sz1 = 0, off1 = 0, sz2 = 0, off2 = 0;
    int    fd1 = -1, fd2 = -1;
    void  *map1 = create_truncated_mmap(&sz1, &off1, 0x11u, &fd1);
    void  *map2 = create_truncated_mmap(&sz2, &off2, 0x22u, &fd2);

    /* Case 1: Inner guard matches map2; outer guard on map1 remains unaffected */
    nested_ctx_t nc = {
        .inner_base = map2,
        .inner_len  = sz2,
        .fault_base = map2,
        .fault_off  = off2,
        .inner_rc   = VX_OK
    };
    vx_mmap_fault_info_t outer_fault;
    vx_status_t outer_rc = vx_mmap_guarded_call(run_nested_guard, &nc, map1, sz1, &outer_fault);
    CHECK(outer_rc == VX_ERR_IO);
    CHECK(!outer_fault.faulted); /* caught by inner, returned cleanly as VX_ERR_IO */
    CHECK(nc.inner_rc == VX_ERR_IO);
    CHECK(nc.inner_fault.faulted);
    CHECK(nc.inner_fault.fault_addr == (uintptr_t)map2 + off2);

    /* Case 2: Inner guard scoped to map2 skips fault on map1 -> caught by outer guard on map1
     * without leaking g_active_guards */
    nested_ctx_t nc_skip = {
        .inner_base = map2,
        .inner_len  = sz2,
        .fault_base = map1,
        .fault_off  = off1,
        .inner_rc   = VX_OK
    };
    memset(&outer_fault, 0, sizeof(outer_fault));
    outer_rc = vx_mmap_guarded_call(run_nested_guard, &nc_skip, map1, sz1, &outer_fault);
    CHECK(outer_rc == VX_ERR_IO);
    CHECK(outer_fault.faulted);
    CHECK(outer_fault.fault_addr == (uintptr_t)map1 + off1);

    /* Case 3: Out-of-range fault does NOT get swallowed by guard; chains to default SIGBUS */
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        fault_touch_ctx_t tc = { .base = map2, .off = off2 };
        vx_mmap_fault_info_t f;
        (void)vx_mmap_guarded_call(touch_offset_page, &tc, map1, sz1, &f);
        _exit(0); /* should not reach */
    }
    int wstatus = 0;
    CHECK(waitpid(pid, &wstatus, 0) == pid);
    CHECK(WIFSIGNALED(wstatus) && WTERMSIG(wstatus) == SIGBUS);

    CHECK(munmap(map1, sz1) == 0);
    CHECK(close(fd1) == 0);
    CHECK(munmap(map2, sz2) == 0);
    CHECK(close(fd2) == 0);
}
#endif /* !VX_TSAN_ENABLED */

typedef struct mt_arg {
    uint32_t tid;
} mt_arg_t;

static void *mt_worker(void *raw) {
    const mt_arg_t *arg = (const mt_arg_t *)raw;
    size_t          sz  = 0, off = 0;
    int             fd  = -1;
    void           *map = create_truncated_mmap(&sz, &off, (uint8_t)(0x40u + arg->tid), &fd);

    uint8_t dst[64];
    vx_mmap_fault_info_t fault;

    for (int i = 0; i < 4; ++i) {
        CHECK(vx_mmap_safe_memcpy(dst, map, sizeof(dst), map, sz, &fault) == VX_OK);
        CHECK(!fault.faulted);
        CHECK(dst[0] == (uint8_t)(0x40u + arg->tid));

#if !VX_TSAN_ENABLED
        fault_touch_ctx_t tc = { .base = map, .off = off };
        CHECK(vx_mmap_guarded_call(touch_offset_page, &tc, map, sz, &fault) == VX_ERR_IO);
        CHECK(fault.faulted);
        CHECK(fault.fault_addr == (uintptr_t)map + off);
#else
        (void)off;
#endif
    }

    CHECK(munmap(map, sz) == 0);
    CHECK(close(fd) == 0);
    return NULL;
}

static void test_multithreaded_isolation(void) {
    enum { NTHREADS = 4 };
    pthread_t th[NTHREADS];
    mt_arg_t  args[NTHREADS];
    for (uint32_t i = 0; i < NTHREADS; ++i) {
        args[i].tid = i;
        CHECK(pthread_create(&th[i], NULL, mt_worker, &args[i]) == 0);
    }
    for (uint32_t i = 0; i < NTHREADS; ++i) {
        CHECK(pthread_join(th[i], NULL) == 0);
    }
}
#endif /* !_WIN32 */

static void test_api_edge_cases(void) {
    CHECK(vx_mmap_guard_init() == VX_OK);
    CHECK(vx_mmap_guard_init() == VX_OK); /* idempotent */

    vx_mmap_fault_info_t fault;
    memset(&fault, 0xAA, sizeof(fault));
    CHECK(vx_mmap_guarded_call(NULL, NULL, NULL, 0u, &fault) == VX_ERR_INVALID);
    CHECK(!fault.faulted);

    vx_status_t expected = VX_ERR_CORRUPT;
    memset(&fault, 0xAA, sizeof(fault));
    CHECK(vx_mmap_guarded_call(return_custom_status, &expected, NULL, 0u, &fault) == VX_ERR_CORRUPT);
    CHECK(!fault.faulted);

    uint8_t src[16] = { 1, 2, 3, 4 };
    uint8_t dst[16] = { 0 };
    memset(&fault, 0xAA, sizeof(fault));
    CHECK(vx_mmap_safe_memcpy(dst, src, 0u, NULL, 0u, &fault) == VX_OK);
    CHECK(!fault.faulted);
    CHECK(vx_mmap_safe_memcpy(NULL, src, 4u, NULL, 0u, &fault) == VX_ERR_INVALID);
    CHECK(!fault.faulted);
    CHECK(vx_mmap_safe_memcpy(dst, NULL, 4u, NULL, 0u, &fault) == VX_ERR_INVALID);
    CHECK(!fault.faulted);
    CHECK(vx_mmap_safe_memcpy(dst, src, sizeof(src), src, sizeof(src), &fault) == VX_OK);
    CHECK(!fault.faulted);
    CHECK(memcmp(dst, src, sizeof(src)) == 0);
}

int main(void) {
    test_api_edge_cases();
#if !defined(_WIN32)
#if !VX_TSAN_ENABLED
    test_repeated_sigbus_and_safe_memcpy();
    test_nested_guards_and_range_isolation();
#endif
    test_multithreaded_isolation();
#endif
#if VX_TSAN_ENABLED
    printf("[PASS] mmap fault guard non-faulting TSan race checks passed (SIGBUS siglongjmp skipped under TSan)\n");
#else
    printf("[PASS] SIGBUS mmap fault guard recovered cleanly across repeated faults\n");
#endif
    return 0;
}
