/* Quicksort: data-dependent branches, recursion, irregular memory
 * access. Median-of-3 pivot, insertion sort for tiny partitions. */
#include "bench_common.h"

static void isort(uint32_t *a, int lo, int hi) {
    for (int i = lo + 1; i <= hi; i++) {
        uint32_t v = a[i];
        int j = i - 1;
        while (j >= lo && a[j] > v) { a[j + 1] = a[j]; j--; }
        a[j + 1] = v;
    }
}

static void qsort_rec(uint32_t *a, int lo, int hi) {
    while (hi - lo > 16) {
        int mid = lo + (hi - lo) / 2;
        /* median of 3 into a[mid] */
        if (a[lo] > a[mid]) { uint32_t t = a[lo]; a[lo] = a[mid]; a[mid] = t; }
        if (a[mid] > a[hi]) { uint32_t t = a[mid]; a[mid] = a[hi]; a[hi] = t; }
        if (a[lo] > a[mid]) { uint32_t t = a[lo]; a[lo] = a[mid]; a[mid] = t; }
        uint32_t pivot = a[mid];
        int i = lo, j = hi;
        for (;;) {
            while (a[i] < pivot) i++;
            while (a[j] > pivot) j--;
            if (i > j) break;
            uint32_t t = a[i]; a[i] = a[j]; a[j] = t;
            i++; j--;
        }
        /* recurse on smaller side, loop on larger */
        if (j - lo < hi - i) { qsort_rec(a, lo, j); lo = i; }
        else                 { qsort_rec(a, i, hi); hi = j; }
    }
    isort(a, lo, hi);
}

uint64_t bench_run_qsort(uint8_t *scratch, uint64_t scratch_size) {
    if (scratch_size < (uint64_t)QSORT_N * 4 + 64) return 0xBAD5ull;
    uint32_t *a = (uint32_t *)(scratch);
    uint64_t acc = 0;
    for (int rep = 0; rep < QSORT_REPS; rep++) {
        uint32_t s = 0x13579BDFu + (uint32_t)rep * 7919u;
        for (uint32_t i = 0; i < QSORT_N; i++) a[i] = bench_lcg(&s);
        qsort_rec(a, 0, (int)QSORT_N - 1);
        uint64_t h = 0;
        int sorted = 1;
        for (uint32_t i = 0; i < QSORT_N; i++) {
            h = bench_mix(h, a[i] + i);
            if (i && a[i - 1] > a[i]) sorted = 0;
        }
        acc = bench_mix(acc, h ^ (uint64_t)sorted ^ (uint64_t)rep);
    }
    return acc;
}
