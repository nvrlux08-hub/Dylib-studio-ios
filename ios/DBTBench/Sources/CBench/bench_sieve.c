/* Sieve of Eratosthenes: strided byte stores, inner-loop branches,
 * memory traffic over a 4 MiB array. */
#include "bench_common.h"

uint64_t bench_run_sieve(uint8_t *scratch, uint64_t scratch_size) {
    if (scratch_size < SIEVE_N + 64) return 0xBAD0ull;
    uint8_t *is_composite = scratch;
    uint64_t acc = 0;
    for (int rep = 0; rep < SIEVE_REPS; rep++) {
        for (uint32_t i = 0; i < SIEVE_N; i++) is_composite[i] = 0;
        uint64_t count = 0, weighted = 0;
        for (uint32_t i = 2; i < SIEVE_N; i++) {
            if (!is_composite[i]) {
                count++;
                weighted += (uint64_t)i * count;
                if ((uint64_t)i * i < SIEVE_N)
                    for (uint32_t j = i * i; j < SIEVE_N; j += i)
                        is_composite[j] = 1;
            }
        }
        acc = bench_mix(acc, count ^ weighted ^ (uint64_t)rep);
    }
    return acc;
}
