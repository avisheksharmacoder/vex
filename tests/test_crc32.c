#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "vx_crc32.h"

int main(void) {
    /* Standard IEEE 802.3 check value: CRC32("123456789") == 0xCBF43926 */
    const char *tv = "123456789";
    assert(vx_crc32(tv, 9u) == 0xCBF43926u);
    assert(vx_crc32_update(vx_crc32_update(0u, tv, 4u), tv + 4, 5u) == 0xCBF43926u);

    /* Unaligned + multi-chunk parity against 1-byte streaming reference */
    uint8_t buf[1031];
    for (size_t i = 0; i < sizeof(buf); ++i) buf[i] = (uint8_t)(i * 131u + 17u);

    for (size_t off = 0; off < 8u; ++off) {
        uint32_t fast = vx_crc32(buf + off, sizeof(buf) - off);
        uint32_t slow = 0u;
        for (size_t i = off; i < sizeof(buf); ++i) {
            slow = vx_crc32_update(slow, buf + i, 1u);
        }
        assert(fast == slow);
    }
    printf("All CRC32 slice-by-8 parity tests passed!\n");
    return 0;
}

