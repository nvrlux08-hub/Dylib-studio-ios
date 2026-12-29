#include "guest_common.h"
uint64_t guest_main(uint8_t *scratch, uint64_t n) {
    (void)n;
    uint32_t s = 424242;
    for (int i = 0; i < 65536; i++) scratch[i] = (uint8_t)lcg(&s);
    /* CRC32 instruction path */
    uint32_t crc = 0xffffffffu;
    for (int i = 0; i < 65536; i += 8) {
        uint64_t w;
        __builtin_memcpy(&w, scratch + i, 8);
        __asm__("crc32x %w0, %w0, %1" : "+r"(crc) : "r"(w));
    }
    uint32_t crc_c = 0xffffffffu;
    for (int i = 0; i < 65536; i++)
        __asm__("crc32cb %w0, %w0, %w1" : "+r"(crc_c) : "r"((uint32_t)scratch[i]));
    /* software table-less CRC for cross-check inside guest */
    uint32_t sw = 0xffffffffu;
    for (int i = 0; i < 65536; i++) {
        sw ^= scratch[i];
        for (int b = 0; b < 8; b++)
            sw = (sw >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(sw & 1));
    }
    if (crc != sw) return 0xc0ffeeull;
    return mix(mix(0, crc), crc_c);
}
