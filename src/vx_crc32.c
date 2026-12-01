#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>
#include "vx_crc32.h"
#include "vx_platform_win32.h"

#if !defined(_WIN32)
#include <pthread.h>
#endif

#define VX_CRC32_POLY 0xEDB88320u

static pthread_once_t g_crc32_once  = PTHREAD_ONCE_INIT;
static _Atomic bool   g_crc32_ready = false;
static uint32_t       g_crc32_tbl[8][256];

static void vx_crc32_init_tables(void) {
    /* Slice 0: standard reflected IEEE 802.3 byte lookup table */
    for (uint32_t i = 0u; i < 256u; ++i) {
        uint32_t c = i;
        for (int b = 0; b < 8; ++b) {
            c = (c & 1u) ? (VX_CRC32_POLY ^ (c >> 1)) : (c >> 1);
        }
        g_crc32_tbl[0][i] = c;
    }

    /* Slices 1..7: T[t][i] = CRC contribution of byte `i` followed by `t` zero bytes */
    for (uint32_t t = 1u; t < 8u; ++t) {
        for (uint32_t i = 0u; i < 256u; ++i) {
            uint32_t prev     = g_crc32_tbl[t - 1u][i];
            g_crc32_tbl[t][i] = (prev >> 8) ^ g_crc32_tbl[0][prev & 0xFFu];
        }
    }

    atomic_store_explicit(&g_crc32_ready, true, memory_order_release);
}

static inline void vx_crc32_ensure_init(void) {
    if (!atomic_load_explicit(&g_crc32_ready, memory_order_acquire)) {
        pthread_once(&g_crc32_once, vx_crc32_init_tables);
    }
}

static inline uint32_t vx_load_le32(const uint8_t *p) {
#if defined(_WIN32) || (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
#else
    return ((uint32_t)p[0])       |
           ((uint32_t)p[1] << 8)  |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
#endif
}

uint32_t vx_crc32_update(uint32_t crc, const void *buf, size_t len) {
    if (!buf || len == 0u) return crc;
    vx_crc32_ensure_init();

    const uint8_t *p = (const uint8_t *)buf;
    uint32_t       c = ~crc;

    /* Slice-by-8 hot loop (align to 8B first when len >= 16 to avoid split cache-line loads) */
    if (len >= 16u) {
        while (((uintptr_t)p & 7u) != 0u) {
            c = g_crc32_tbl[0][(c ^ *p++) & 0xFFu] ^ (c >> 8);
            len--;
        }
        while (len >= 8u) {
            uint32_t lo = c ^ vx_load_le32(p);
            uint32_t hi = vx_load_le32(p + 4u);
            c = g_crc32_tbl[7][lo & 0xFFu]         ^
                g_crc32_tbl[6][(lo >> 8) & 0xFFu]  ^
                g_crc32_tbl[5][(lo >> 16) & 0xFFu] ^
                g_crc32_tbl[4][(lo >> 24) & 0xFFu] ^
                g_crc32_tbl[3][hi & 0xFFu]         ^
                g_crc32_tbl[2][(hi >> 8) & 0xFFu]  ^
                g_crc32_tbl[1][(hi >> 16) & 0xFFu] ^
                g_crc32_tbl[0][(hi >> 24) & 0xFFu];
            p   += 8u;
            len -= 8u;
        }
    }

    /* Scalar epilogue (0..15 trailing bytes) */
    while (len > 0u) {
        c = g_crc32_tbl[0][(c ^ *p++) & 0xFFu] ^ (c >> 8);
        len--;
    }
    return ~c;
}

