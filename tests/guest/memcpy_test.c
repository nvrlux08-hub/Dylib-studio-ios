#include "guest_common.h"
void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);
uint64_t guest_main(uint8_t *scratch, uint64_t n) {
    (void)n;
    uint8_t *src = scratch, *dst = scratch + 0x100000;
    uint32_t s = 0xdeadbeef;
    for (int i = 0; i < 0x100000; i++) src[i] = (uint8_t)lcg(&s);
    uint64_t h = 0;
    for (int rep = 0; rep < 4; rep++) {
        memcpy(dst, src, 0x100000);
        /* unaligned copies */
        memcpy(dst + 3, src + 5, 0x80000);
        memset(dst + 0x80000, 0xa5, 0x40000);
        for (int i = 0; i < 0x100000; i += 4093) h = mix(h, dst[i]);
        src[rep * 12345] ^= 0x5a;
    }
    return h;
}
