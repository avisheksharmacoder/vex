#pragma once

#if !defined(_WIN32)
/* ============================================================================
 * POSIX Fast Path (Linux / macOS): Zero Overhead Wrappers
 * ============================================================================ */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct stat vx_stat_t;
#define vx_fstat64(fd, sb)        fstat((fd), (sb))
#define vx_lseek64(fd, off, wh)   lseek((fd), (off), (wh))
#define vx_ftruncate64(fd, len)   ftruncate((fd), (len))
#define vx_rename_atomic(src,dst) rename((src), (dst))
#define vx_open_bin(path, fl, md) open((path), (fl), (md))
#define vx_unlink(path)           unlink((path))

static inline int vx_aligned_alloc_posix(void **out, size_t align, size_t sz) {
    return posix_memalign(out, align, sz);
}
static inline void vx_aligned_free(void *ptr) {
    free(ptr);
}

#else
/* ============================================================================
 * Win32 Portability Layer (Windows x64 / ARM64)
 * ============================================================================ */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <direct.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <limits.h>
#include <malloc.h>
#include <process.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

/* --- 1. Base Types, Limits & Bit Intrinsics --- */
#ifndef PATH_MAX
#define PATH_MAX 1024
#endif

#if defined(_MSC_VER)
typedef intptr_t ssize_t;
#ifndef _Thread_local
#define _Thread_local __declspec(thread)
#endif

static inline uint32_t __builtin_ctz(uint32_t x) {
    unsigned long idx = 0;
    _BitScanForward(&idx, x);
    return (uint32_t)idx;
}
static inline uint32_t __builtin_ctzll(uint64_t x) {
    unsigned long idx = 0;
    _BitScanForward64(&idx, x);
    return (uint32_t)idx;
}
static inline uint32_t __builtin_clzll(uint64_t x) {
    unsigned long idx = 0;
    _BitScanReverse64(&idx, x);
    return 63u - (uint32_t)idx;
}
static inline uint32_t __builtin_popcount(uint32_t x) {
    return (uint32_t)__popcnt(x);
}
static inline uint32_t __builtin_popcountll(uint64_t x) {
    return (uint32_t)__popcnt64(x);
}
static inline uint64_t __builtin_bswap64(uint64_t x) {
    return _byteswap_uint64(x);
}
#endif /* _MSC_VER */

/* --- 2. UTF-8 Path Conversion Helper (Heap-Free Fast Path for <= 512 chars) --- */
static inline int vx_win32_utf8_to_wide(const char *utf8, wchar_t *stack_buf,
                                        size_t stack_cap, wchar_t **out_buf) {
    if (!utf8) return EINVAL;
    int need = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    if (need <= 0) return EINVAL;
    if ((size_t)need <= stack_cap) {
        if (MultiByteToWideChar(CP_UTF8, 0, utf8, -1, stack_buf, need) <= 0) return EINVAL;
        *out_buf = stack_buf;
        return 0;
    }
    wchar_t *heap = (wchar_t *)malloc((size_t)need * sizeof(wchar_t));
    if (!heap) return ENOMEM;
    if (MultiByteToWideChar(CP_UTF8, 0, utf8, -1, heap, need) <= 0) {
        free(heap);
        return EINVAL;
    }
    *out_buf = heap;
    return 0;
}

static inline void vx_win32_free_wide(wchar_t *buf, wchar_t *stack_buf) {
    if (buf && buf != stack_buf) free(buf);
}

/* --- 3. Aligned Memory (posix_memalign -> _aligned_malloc; pair with vx_aligned_free) --- */
static inline int posix_memalign(void **memptr, size_t alignment, size_t size) {
    if (!memptr || alignment < sizeof(void *) || (alignment & (alignment - 1u)) != 0) {
        return EINVAL;
    }
    if (size == 0) {
        *memptr = NULL;
        return 0;
    }
    void *p = _aligned_malloc(size, alignment);
    if (!p) return ENOMEM;
    *memptr = p;
    return 0;
}

static inline int vx_aligned_alloc_posix(void **out, size_t align, size_t sz) {
    return posix_memalign(out, align, sz);
}

static inline void vx_aligned_free(void *ptr) {
    _aligned_free(ptr);
}

/* --- 4. clock_gettime(CLOCK_REALTIME) --- */
#ifndef CLOCK_REALTIME
#define CLOCK_REALTIME 0
#endif

static inline int clock_gettime(int clk_id, struct timespec *ts) {
    (void)clk_id;
    if (!ts) { errno = EINVAL; return -1; }
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart  = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    /* 100-ns intervals between 1601-01-01 and 1970-01-01 */
    const uint64_t k_epoch_diff = 116444736000000000ULL;
    uint64_t       ticks        = (u.QuadPart >= k_epoch_diff) ? (u.QuadPart - k_epoch_diff) : 0ULL;
    ts->tv_sec  = (time_t)(ticks / 10000000ULL);
    ts->tv_nsec = (long)((ticks % 10000000ULL) * 100ULL);
    return 0;
}

/* --- 5. pthread Shims (SRWLOCK / CONDITION_VARIABLE / INIT_ONCE / _beginthreadex) --- */
typedef SRWLOCK            pthread_mutex_t;
typedef int                pthread_mutexattr_t;
typedef CONDITION_VARIABLE pthread_cond_t;
typedef int                pthread_condattr_t;
typedef INIT_ONCE          pthread_once_t;
typedef HANDLE             pthread_t;
typedef int                pthread_attr_t;

#define PTHREAD_MUTEX_INITIALIZER SRWLOCK_INIT
#define PTHREAD_COND_INITIALIZER  CONDITION_VARIABLE_INIT
#define PTHREAD_ONCE_INIT         INIT_ONCE_STATIC_INIT

static inline int pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *attr) {
    (void)attr;
    InitializeSRWLock(m);
    return 0;
}
static inline int pthread_mutex_destroy(pthread_mutex_t *m) {
    (void)m; /* SRWLOCK has no kernel resource to release */
    return 0;
}
static inline int pthread_mutex_lock(pthread_mutex_t *m) {
    AcquireSRWLockExclusive(m);
    return 0;
}
static inline int pthread_mutex_trylock(pthread_mutex_t *m) {
    return TryAcquireSRWLockExclusive(m) ? 0 : EBUSY;
}
static inline int pthread_mutex_unlock(pthread_mutex_t *m) {
    ReleaseSRWLockExclusive(m);
    return 0;
}

static inline int pthread_cond_init(pthread_cond_t *cv, const pthread_condattr_t *attr) {
    (void)attr;
    InitializeConditionVariable(cv);
    return 0;
}
static inline int pthread_cond_destroy(pthread_cond_t *cv) {
    (void)cv;
    return 0;
}
static inline int pthread_cond_signal(pthread_cond_t *cv) {
    WakeConditionVariable(cv);
    return 0;
}
static inline int pthread_cond_broadcast(pthread_cond_t *cv) {
    WakeAllConditionVariable(cv);
    return 0;
}
static inline int pthread_cond_wait(pthread_cond_t *cv, pthread_mutex_t *m) {
    return SleepConditionVariableSRW(cv, m, INFINITE, 0) ? 0 : EINVAL;
}
static inline int pthread_cond_timedwait(pthread_cond_t *cv, pthread_mutex_t *m,
                                         const struct timespec *abstime) {
    if (!abstime) return EINVAL;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);

    int64_t diff_ns = ((int64_t)abstime->tv_sec - (int64_t)now.tv_sec) * 1000000000LL +
                      ((int64_t)abstime->tv_nsec - (int64_t)now.tv_nsec);
    DWORD wait_ms = 0;
    if (diff_ns > 0) {
        int64_t ms = (diff_ns + 999999LL) / 1000000LL;
        wait_ms = (ms >= (int64_t)INFINITE) ? (INFINITE - 1u) : (DWORD)ms;
    }

    if (SleepConditionVariableSRW(cv, m, wait_ms, 0)) return 0;
    return (GetLastError() == ERROR_TIMEOUT) ? ETIMEDOUT : EINVAL;
}

typedef struct vx_once_thunk {
    void (*fn)(void);
} vx_once_thunk_t;

static BOOL CALLBACK vx_win32_once_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)ctx;
    ((vx_once_thunk_t *)param)->fn();
    return TRUE;
}

static inline int pthread_once(pthread_once_t *once, void (*init_routine)(void)) {
    vx_once_thunk_t thunk = { .fn = init_routine };
    return InitOnceExecuteOnce(once, vx_win32_once_cb, &thunk, NULL) ? 0 : EINVAL;
}

typedef struct vx_thread_thunk {
    void *(*start_routine)(void *);
    void   *arg;
} vx_thread_thunk_t;

static unsigned __stdcall vx_win32_thread_trampoline(void *raw) {
    vx_thread_thunk_t *t  = (vx_thread_thunk_t *)raw;
    void *(*fn)(void *)   = t->start_routine;
    void *arg             = t->arg;
    free(t);
    (void)fn(arg);
    return 0u;
}

static inline int pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                                 void *(*start_routine)(void *), void *arg) {
    (void)attr;
    vx_thread_thunk_t *t = (vx_thread_thunk_t *)malloc(sizeof(*t));
    if (!t) return ENOMEM;
    t->start_routine = start_routine;
    t->arg           = arg;
    uintptr_t h = _beginthreadex(NULL, 0, vx_win32_thread_trampoline, t, 0, NULL);
    if (h == 0) {
        free(t);
        return EAGAIN;
    }
    *thread = (HANDLE)h;
    return 0;
}

static inline int pthread_join(pthread_t thread, void **retval) {
    if (retval) *retval = NULL;
    if (!thread) return EINVAL;
    DWORD rc = WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
    return (rc == WAIT_OBJECT_0) ? 0 : EINVAL;
}

/* --- 6. flock (LockFileEx / UnlockFileEx over full 64-bit range) --- */
#ifndef LOCK_SH
#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8
#endif

static inline int flock(int fd, int op) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }

    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));

    if (op & LOCK_UN) {
        if (!UnlockFileEx(h, 0, MAXDWORD, MAXDWORD, &ov)) {
            errno = EACCES;
            return -1;
        }
        return 0;
    }

    DWORD flags = 0;
    if (op & LOCK_EX) flags |= LOCKFILE_EXCLUSIVE_LOCK;
    if (op & LOCK_NB) flags |= LOCKFILE_FAIL_IMMEDIATELY;

    if (!LockFileEx(h, flags, 0, MAXDWORD, MAXDWORD, &ov)) {
        DWORD err = GetLastError();
        errno = (err == ERROR_LOCK_VIOLATION) ? EWOULDBLOCK : EACCES;
        return -1;
    }
    return 0;
}

/* --- 7. mmap / munmap / madvise (CreateFileMapping + MapViewOfFile) --- */
#ifndef PROT_READ
#define PROT_READ   0x1
#define PROT_WRITE  0x2
#define MAP_SHARED  0x01
#define MAP_PRIVATE 0x02
#define MAP_FAILED  ((void *)-1)
#endif

#ifndef MADV_RANDOM
#define MADV_NORMAL     0
#define MADV_RANDOM     1
#define MADV_SEQUENTIAL 2
#define MADV_WILLNEED   3
#endif

static inline void *mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t offset) {
    (void)addr;
    if (len == 0 || fd < 0) { errno = EINVAL; return MAP_FAILED; }

    HANDLE hfile = (HANDLE)_get_osfhandle(fd);
    if (hfile == INVALID_HANDLE_VALUE) { errno = EBADF; return MAP_FAILED; }

    DWORD fl_protect = PAGE_READONLY;
    DWORD dw_access  = FILE_MAP_READ;
    if (prot & PROT_WRITE) {
        if (flags & MAP_PRIVATE) {
            fl_protect = PAGE_WRITECOPY;
            dw_access  = FILE_MAP_COPY;
        } else {
            fl_protect = PAGE_READWRITE;
            dw_access  = FILE_MAP_WRITE;
        }
    }

    HANDLE hmap = CreateFileMappingW(hfile, NULL, fl_protect, 0, 0, NULL);
    if (!hmap) { errno = EIO; return MAP_FAILED; }

    DWORD off_hi = (DWORD)((uint64_t)offset >> 32);
    DWORD off_lo = (DWORD)((uint64_t)offset & 0xFFFFFFFFULL);
    void *view   = MapViewOfFile(hmap, dw_access, off_hi, off_lo, len);
    /* Safe to close mapping handle immediately; OS keeps section alive until UnmapViewOfFile */
    CloseHandle(hmap);

    if (!view) { errno = ENOMEM; return MAP_FAILED; }
    return view;
}

static inline int munmap(void *addr, size_t len) {
    (void)len;
    if (!addr || addr == MAP_FAILED) { errno = EINVAL; return -1; }
    if (!UnmapViewOfFile(addr)) { errno = EINVAL; return -1; }
    return 0;
}

static inline int madvise(void *addr, size_t len, int advice) {
#if defined(_WIN32_WINNT) && _WIN32_WINNT >= 0x0602
    if (advice == MADV_WILLNEED && addr && len > 0) {
        WIN32_MEMORY_RANGE_ENTRY entry = { .VirtualAddress = addr, .NumberOfBytes = len };
        (void)PrefetchVirtualMemory(GetCurrentProcess(), 1u, &entry, 0);
    }
#else
    (void)addr; (void)len; (void)advice;
#endif
    return 0;
}

#ifndef _SC_PAGESIZE
#define _SC_PAGESIZE 1
#endif

static inline long sysconf(int name) {
    if (name == _SC_PAGESIZE) {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        return (long)si.dwPageSize;
    }
    return -1;
}

/* --- 8. Binary 64-Bit File I/O, pread, writev, fsync & Atomic UTF-8 Rename --- */
typedef struct __stat64 vx_stat_t;
#define vx_fstat64(fd, sb)        _fstat64((fd), (sb))
#define vx_lseek64(fd, off, wh)   _lseeki64((fd), (off), (wh))
#define vx_ftruncate64(fd, len)   (_chsize_s((fd), (int64_t)(len)) == 0 ? 0 : -1)

#ifndef O_DIRECTORY
#define O_DIRECTORY 0
#endif

/* Forces _O_BINARY on every open() so CRLF translation never corrupts .vx / .del / WAL */
static inline int vx_win32_open(const char *path, int oflag, int pmode) {
    wchar_t  wstack[512];
    wchar_t *wpath = NULL;
    if (vx_win32_utf8_to_wide(path, wstack, 512u, &wpath) != 0) {
        errno = EINVAL;
        return -1;
    }
    int fd = _wopen(wpath, oflag | _O_BINARY, pmode);
    vx_win32_free_wide(wpath, wstack);
    return fd;
}

#define vx_open_bin(path, flags, mode) vx_win32_open((path), (flags), (mode))

static inline int vx_unlink(const char *path_utf8) {
    wchar_t  wstack[512];
    wchar_t *wpath = NULL;
    if (vx_win32_utf8_to_wide(path_utf8, wstack, 512u, &wpath) != 0) {
        errno = EINVAL;
        return -1;
    }
    int rc = _wunlink(wpath);
    vx_win32_free_wide(wpath, wstack);
    return rc;
}

static inline int fsync(int fd) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    if (!FlushFileBuffers(h)) { errno = EIO; return -1; }
    return 0;
}

static inline int fdatasync(int fd) {
    return fsync(fd);
}

/* Saves & restores file pointer so single-threaded WAL recovery matches POSIX pread() */
static inline ssize_t pread(int fd, void *buf, size_t count, int64_t offset) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }

    LARGE_INTEGER zero = { .QuadPart = 0 };
    LARGE_INTEGER saved;
    if (!SetFilePointerEx(h, zero, &saved, FILE_CURRENT)) { errno = EIO; return -1; }

    LARGE_INTEGER target = { .QuadPart = offset };
    if (!SetFilePointerEx(h, target, NULL, FILE_BEGIN)) { errno = EIO; return -1; }

    DWORD to_read = (count > (size_t)0x7FFFFFFFu) ? (DWORD)0x7FFFFFFFu : (DWORD)count;
    DWORD got     = 0;
    BOOL  ok      = ReadFile(h, buf, to_read, &got, NULL);
    DWORD err     = ok ? 0u : GetLastError();

    (void)SetFilePointerEx(h, saved, NULL, FILE_BEGIN);
    if (!ok) { errno = (err == ERROR_HANDLE_EOF) ? 0 : EIO; return (err == ERROR_HANDLE_EOF) ? 0 : -1; }
    return (ssize_t)got;
}

struct iovec {
    void  *iov_base;
    size_t iov_len;
};

static inline ssize_t writev(int fd, const struct iovec *iov, int iovcnt) {
    ssize_t total = 0;
    for (int i = 0; i < iovcnt; ++i) {
        if (iov[i].iov_len == 0) continue;
        const uint8_t *p   = (const uint8_t *)iov[i].iov_base;
        size_t         rem = iov[i].iov_len;
        while (rem > 0) {
            unsigned int chunk = (rem > (size_t)INT_MAX) ? (unsigned int)INT_MAX : (unsigned int)rem;
            int          n     = _write(fd, p, chunk);
            if (n < 0) return (total > 0) ? total : -1;
            total += n;
            p     += n;
            rem   -= (size_t)n;
        }
    }
    return total;
}

/* Atomic crash-safe replacement matching POSIX rename() + dir fsync semantics on NTFS/ReFS */
static inline int vx_rename_atomic(const char *src_utf8, const char *dst_utf8) {
    wchar_t  s_stack[512], d_stack[512];
    wchar_t *wsrc = NULL, *wdst = NULL;
    if (vx_win32_utf8_to_wide(src_utf8, s_stack, 512u, &wsrc) != 0 ||
        vx_win32_utf8_to_wide(dst_utf8, d_stack, 512u, &wdst) != 0) {
        vx_win32_free_wide(wsrc, s_stack);
        vx_win32_free_wide(wdst, d_stack);
        errno = EINVAL;
        return -1;
    }

    BOOL ok = MoveFileExW(wsrc, wdst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    DWORD err = ok ? 0u : GetLastError();
    vx_win32_free_wide(wsrc, s_stack);
    vx_win32_free_wide(wdst, d_stack);

    if (!ok) {
        errno = (err == ERROR_ACCESS_DENIED || err == ERROR_SHARING_VIOLATION) ? EACCES : EIO;
        return -1;
    }
    return 0;
}

/* --- 9. Minimal opendir / readdir / closedir for vx_manifest_sweep_orphans() --- */
struct dirent {
    char d_name[PATH_MAX];
};

typedef struct vx_win32_dir {
    HANDLE          hfind;
    WIN32_FIND_DATAW fdata;
    bool            has_first;
    struct dirent   ent;
} DIR;

static inline DIR *opendir(const char *dir_utf8) {
    if (!dir_utf8) { errno = EINVAL; return NULL; }
    char pattern[PATH_MAX];
    int  n = snprintf(pattern, sizeof(pattern), "%s\\*", dir_utf8);
    if (n <= 0 || (size_t)n >= sizeof(pattern)) { errno = ENAMETOOLONG; return NULL; }

    wchar_t  wstack[512];
    wchar_t *wpat = NULL;
    if (vx_win32_utf8_to_wide(pattern, wstack, 512u, &wpat) != 0) { errno = EINVAL; return NULL; }

    DIR *d = (DIR *)calloc(1u, sizeof(*d));
    if (!d) { vx_win32_free_wide(wpat, wstack); errno = ENOMEM; return NULL; }

    d->hfind = FindFirstFileW(wpat, &d->fdata);
    vx_win32_free_wide(wpat, wstack);
    if (d->hfind == INVALID_HANDLE_VALUE) {
        free(d);
        errno = ENOENT;
        return NULL;
    }
    d->has_first = true;
    return d;
}

static inline struct dirent *readdir(DIR *d) {
    if (!d || d->hfind == INVALID_HANDLE_VALUE) return NULL;
    if (d->has_first) {
        d->has_first = false;
    } else if (!FindNextFileW(d->hfind, &d->fdata)) {
        return NULL;
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, d->fdata.cFileName, -1,
                                d->ent.d_name, (int)sizeof(d->ent.d_name), NULL, NULL);
    return (n > 0) ? &d->ent : NULL;
}

static inline int closedir(DIR *d) {
    if (!d) { errno = EBADF; return -1; }
    if (d->hfind != INVALID_HANDLE_VALUE) FindClose(d->hfind);
    free(d);
    return 0;
}

#endif /* _WIN32 */
