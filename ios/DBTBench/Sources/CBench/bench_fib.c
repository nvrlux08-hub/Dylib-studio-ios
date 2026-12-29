/* Fibonacci: iterative dependency chain + naive recursion.
 * fib_iter stresses register pinning / NZCV / loop chaining (the add
 * chain is latency-bound; overhead shows immediately).
 * fib_rec stresses call/return: bl/ret, stack frames, indirect-ish
 * return exits to the dispatcher in the DBT.
 */
#include "bench_common.h"

uint64_t bench_run_fib_iter(uint8_t *scratch, uint64_t scratch_size) {
    (void)scratch; (void)scratch_size;
    uint64_t a = 0, b = 1, acc = 0;
    for (uint64_t i = 0; i < FIB_ITER_ITERS; i++) {
        uint64_t t = a + b;
        a = b;
        b = t;
        if ((i & 0xFFFFFFull) == 0) acc ^= a + i; /* keep acc live, rare */
    }
    return bench_mix(a, b ^ acc);
}

__attribute__((noinline))
static uint64_t fib_rec(uint64_t n) {
    if (n < 2) return n;
    return fib_rec(n - 1) + fib_rec(n - 2);
}

uint64_t bench_run_fib_rec(uint8_t *scratch, uint64_t scratch_size) {
    (void)scratch; (void)scratch_size;
    /* volatile: fib(30) is a pure constant call — without this the
     * compiler folds the whole benchmark away (verified: 3.7ms). */
    volatile uint64_t vn = FIB_REC_N;
    uint64_t acc = 0;
    for (int r = 0; r < FIB_REC_REPS; r++)
        acc = bench_mix(acc, fib_rec(vn) + (uint64_t)r);
    return acc;
}
