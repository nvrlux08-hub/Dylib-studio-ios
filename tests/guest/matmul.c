#include "guest_common.h"
#define N 48
uint64_t guest_main(uint8_t *scratch, uint64_t n) {
    (void)n;
    int32_t *a = (int32_t *)scratch;
    int32_t *b = a + N * N;
    int32_t *c = b + N * N;
    uint32_t s = 12345;
    for (int i = 0; i < N * N; i++) { a[i] = (int32_t)(lcg(&s) % 17) - 8; b[i] = (int32_t)(lcg(&s) % 13) - 6; }
    for (int i = 0; i < N; i++)
        for (int k = 0; k < N; k++) {
            int32_t aik = a[i * N + k];
            for (int j = 0; j < N; j++) c[i * N + j] += aik * b[k * N + j];
        }
    uint64_t h = 0;
    for (int i = 0; i < N * N; i++) h = mix(h, (uint64_t)(int64_t)c[i]);
    return h;
}
