#include "guest_common.h"
static void qsort_u32(uint32_t *a, int lo, int hi) {
    while (lo < hi) {
        uint32_t pivot = a[(lo + hi) / 2];
        int i = lo, j = hi;
        while (i <= j) {
            while (a[i] < pivot) i++;
            while (a[j] > pivot) j--;
            if (i <= j) { uint32_t t = a[i]; a[i] = a[j]; a[j] = t; i++; j--; }
        }
        if (j - lo < hi - i) { qsort_u32(a, lo, j); lo = i; }
        else { qsort_u32(a, i, hi); hi = j; }
    }
}
uint64_t guest_main(uint8_t *scratch, uint64_t n) {
    (void)n;
    const int N = 50000;
    uint32_t *a = (uint32_t *)scratch;
    uint32_t s = 999;
    for (int i = 0; i < N; i++) a[i] = lcg(&s);
    qsort_u32(a, 0, N - 1);
    uint64_t h = 0;
    for (int i = 0; i < N; i++) {
        if (i && a[i] < a[i - 1]) return 0xbad5eEDull;
        h = mix(h, a[i]);
    }
    return h;
}
