/* FP matrix-vector product: 1024x1024 float32, MATVEC_REPS products.
 * The suite's only floating-point workload: stresses FP load/multiply/
 * add dependency chains and FP register handling in the DBT (the
 * synthetic suite is integer-only).
 * Exactness: matrix entries are k/16 and vector entries k/16 with
 * |k| <= 16, so every product is a multiple of 1/256 with |p| <= 1 and
 * every partial sum is a multiple of 1/256 bounded by 1024 — all
 * exactly representable in binary32, no rounding anywhere. Builds use
 * -ffp-contract=off (no FMA contraction), so results are bit-identical
 * on x86 native, aarch64 guest, interpreter and DBT.
 * Scratch: A 4 MiB, x 4 KiB, y 4 KiB. */
#include "realistic_common.h"

uint64_t bench_run_matvec(uint8_t *scratch, uint64_t scratch_size) {
    const int n = MATVEC_N;
    float *a = (float *)scratch;
    float *x = a + (uint64_t)n * n;
    float *y = x + n;
    if (scratch_size < ((uint64_t)(y + n - a)) * 4 + 4096) return 0xBAD1ull;

    uint32_t s = 0xBB67AE85u;
    for (uint64_t i = 0; i < (uint64_t)n * n; i++) {
        int k = (int)((bench_lcg(&s) >> 8) & 31) - 16;
        a[i] = (float)k * 0.0625f;
    }
    for (int i = 0; i < n; i++) {
        int k = (int)((bench_lcg(&s) >> 8) & 31) - 16;
        x[i] = (float)k * 0.0625f;
    }

    uint64_t acc = 0;
    for (int rep = 0; rep < MATVEC_REPS; rep++) {
        for (int i = 0; i < n; i++) {
            const float *row = a + (uint64_t)i * n;
            float sum = 0.0f;
            for (int j = 0; j < n; j++) sum += row[j] * x[j];
            y[i] = sum;
        }
        uint64_t h = 0xcbf29ce484222325ull;
        for (int i = 0; i < n; i++) {
            uint32_t bits;
            __builtin_memcpy(&bits, &y[i], 4);
            h = (h ^ bits) * 0x100000001b3ull;
        }
        acc = bench_mix(acc, h);
        x[rep * 37 % n] = -x[rep * 37 % n]; /* perturb next rep */
    }
    return acc;
}
