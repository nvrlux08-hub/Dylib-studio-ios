/* Host harness (x86_64 dev VM): runs native benchmarks, prints
 * checksums. This pins the expected values and proves the bench logic
 * is deterministic. Host wall-clock here is ONLY a sanity check that
 * work amounts are sane — it says nothing about DBT speed (that proof
 * is the iOS IPA on real hardware; see METHODOLOGY.md).
 *
 * Usage: host_harness [--pin]   --pin prints registry lines with checksums
 */
#include "bench_common.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

int main(int argc, char **argv) {
    int pin = argc > 1 && strcmp(argv[1], "--pin") == 0;
    uint8_t *scratch = aligned_alloc(4096, BENCH_SCRATCH_SIZE);
    if (!scratch) { fprintf(stderr, "alloc failed\n"); return 1; }
    int fail = 0;
    for (int i = 0; i < bench_count; i++) {
        const bench_desc *b = &bench_registry[i];
        memset(scratch, 0xEE, BENCH_SCRATCH_SIZE); /* poison: catch uninit reads */
        double t0 = now_ms();
        uint64_t sum = b->native_fn(scratch, BENCH_SCRATCH_SIZE);
        double dt = now_ms() - t0;
        /* run again: determinism check */
        memset(scratch, 0x11, BENCH_SCRATCH_SIZE);
        uint64_t sum2 = b->native_fn(scratch, BENCH_SCRATCH_SIZE);
        if (sum != sum2) { printf("%-10s NONDETERMINISTIC %016llx vs %016llx\n",
                                  b->name, (unsigned long long)sum,
                                  (unsigned long long)sum2); fail = 1; }
        if (b->expected && sum != b->expected) {
            printf("%-10s CHECKSUM MISMATCH got %016llx want %016llx\n",
                   b->name, (unsigned long long)sum,
                   (unsigned long long)b->expected); fail = 1;
        }
        if (pin)
            printf("    { \"%s\", \"%s\", \"%s\",\n      bench_run_%s, 0x%016llxull },\n",
                   b->name, b->title, b->work, b->name,
                   (unsigned long long)sum);
        else
            printf("%-10s checksum=%016llx  host_native=%8.1f ms (sanity only)\n",
                   b->name, (unsigned long long)sum, dt);
    }
    free(scratch);
    return fail;
}
