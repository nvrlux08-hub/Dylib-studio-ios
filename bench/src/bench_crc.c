/* CRC32 (software, table-driven) + FNV-1a over a 1 MiB buffer.
 * Table lookups + byte loads + dependent xor/shift chain.
 * Software CRC deliberately: hardware crc32 instructions would also
 * test DBT CRC coverage, but a trap there would sink the whole bench;
 * coverage is proven by the correctness suite, speed here. */
#include "bench_common.h"

uint64_t bench_run_crc32(uint8_t *scratch, uint64_t scratch_size) {
    if (scratch_size < CRC_BYTES + 4096) return 0xBAD4ull;
    uint32_t *table = (uint32_t *)(scratch);
    uint8_t *buf = scratch + 4096;

    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        table[i] = c;
    }
    uint32_t s = 0xDEADBEEFu;
    for (uint32_t i = 0; i < CRC_BYTES; i += 4) {
        uint32_t v = bench_lcg(&s);
        buf[i] = (uint8_t)v; buf[i + 1] = (uint8_t)(v >> 8);
        buf[i + 2] = (uint8_t)(v >> 16); buf[i + 3] = (uint8_t)(v >> 24);
    }

    uint64_t acc = 0;
    for (int rep = 0; rep < CRC_REPS; rep++) {
        uint32_t crc = 0xFFFFFFFFu ^ (uint32_t)rep;
        uint64_t fnv = 0xcbf29ce484222325ull;
        for (uint32_t i = 0; i < CRC_BYTES; i++) {
            uint8_t byte = buf[i];
            crc = table[(crc ^ byte) & 0xFF] ^ (crc >> 8);
            fnv = (fnv ^ byte) * 0x100000001b3ull;
        }
        acc = bench_mix(acc, ((uint64_t)crc << 32) | (uint32_t)fnv);
        buf[rep] ^= (uint8_t)rep; /* perturb deterministically */
    }
    return acc;
}
