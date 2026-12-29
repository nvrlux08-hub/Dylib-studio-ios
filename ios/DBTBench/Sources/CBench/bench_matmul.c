/* Dense int32 matmul, ikj order: multiply-accumulate inner loop,
 * strided B/C access. Values kept small so int32 accumulation is exact
 * and identical everywhere. */
#include "bench_common.h"

uint64_t bench_run_matmul(uint8_t *scratch, uint64_t scratch_size) {
    const uint32_t n = MATMUL_N;
    if (scratch_size < 3ull * n * n * 4 + 64) return 0xBAD2ull;
    int32_t *A = (int32_t *)(scratch);
    int32_t *B = A + n * n;
    int32_t *C = B + n * n;

    uint32_t s = 0xC0FFEE11u;
    for (uint32_t i = 0; i < n * n; i++) A[i] = (int32_t)(bench_lcg(&s) & 7u);
    for (uint32_t i = 0; i < n * n; i++) B[i] = (int32_t)(bench_lcg(&s) & 7u);

    uint64_t acc = 0;
    for (int rep = 0; rep < MATMUL_REPS; rep++) {
        for (uint32_t i = 0; i < n * n; i++) C[i] = 0;
        for (uint32_t i = 0; i < n; i++) {
            for (uint32_t k = 0; k < n; k++) {
                int32_t aik = A[i * n + k];
                const int32_t *brow = B + k * n;
                int32_t *crow = C + i * n;
                for (uint32_t j = 0; j < n; j++)
                    crow[j] += aik * brow[j];
            }
        }
        uint64_t sum = 0;
        for (uint32_t i = 0; i < n * n; i += 97) sum += (uint64_t)(uint32_t)C[i] * (i + 1);
        acc = bench_mix(acc, sum ^ (uint64_t)rep);
        /* perturb A slightly so reps differ but stay deterministic */
        A[rep] += 1;
    }
    return acc;
}
