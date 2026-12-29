/* memcpy/memset: large-buffer word-at-a-time copy + fill, written as
 * explicit loops (same code native and guest — deliberately NOT libc
 * memcpy, so the guest isn't penalized by a naive runtime copy and
 * native doesn't get NEON libc; this measures DBT load/store + bounds
 * check overhead on streaming accesses). */
#include "bench_common.h"

uint64_t bench_run_memcpy(uint8_t *scratch, uint64_t scratch_size) {
    if (scratch_size < 2ull * MEM_BYTES + 64) return 0xBAD1ull;
    uint64_t *src = (uint64_t *)(scratch);
    uint64_t *dst = (uint64_t *)(scratch + MEM_BYTES);
    const uint64_t words = MEM_BYTES / 8;

    uint32_t s = 0x12345678u;
    for (uint64_t i = 0; i < words; i++)
        src[i] = ((uint64_t)bench_lcg(&s) << 32) | bench_lcg(&s);

    uint64_t acc = 0;
    for (int rep = 0; rep < MEM_REPS; rep++) {
        /* copy src -> dst, 4 words/iteration */
        for (uint64_t i = 0; i < words; i += 4) {
            dst[i]     = src[i];
            dst[i + 1] = src[i + 1];
            dst[i + 2] = src[i + 2];
            dst[i + 3] = src[i + 3];
        }
        acc ^= dst[words / 2] + dst[words - 1] + (uint64_t)rep;
        /* fill dst with a rep-dependent pattern */
        uint64_t pat = 0xA5A5A5A5A5A5A5A5ull ^ ((uint64_t)rep << 8);
        for (uint64_t i = 0; i < words; i += 4) {
            dst[i] = pat; dst[i + 1] = pat;
            dst[i + 2] = pat; dst[i + 3] = pat;
        }
        acc ^= dst[words / 3];
        /* swap roles so the next copy reads the filled buffer */
        uint64_t *tmp = src; src = dst; dst = tmp;
    }
    /* full-buffer checksum sample: every 4096th word */
    uint64_t sample = 0;
    for (uint64_t i = 0; i < words; i += 512) sample = bench_mix(sample, src[i] + i);
    return bench_mix(acc, sample);
}
