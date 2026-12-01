#pragma once
#include <stddef.h>
#include <stdint.h>

/* Streaming IEEE 802.3 CRC32 (polynomial 0xEDB88320, zlib.crc32 convention).
 * Pass crc = 0u for the initial chunk, then feed the returned value into subsequent chunks. */
uint32_t vx_crc32_update(uint32_t crc, const void *buf, size_t len);

/* One-shot convenience wrapper. */
static inline uint32_t vx_crc32(const void *buf, size_t len) {
    return vx_crc32_update(0u, buf, len);
}

