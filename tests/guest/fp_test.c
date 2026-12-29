#include "guest_common.h"
uint64_t guest_main(uint8_t *scratch, uint64_t n) {
    (void)scratch; (void)n;
    double acc = 0.0;
    for (int i = 1; i <= 2000; i++) {
        double x = i * 0.001;
        acc += x * x - x / 3.0 + __builtin_sqrt(x + 1.0);
        acc = acc * 1.0000001 - 0.0001;
    }
    float facc = 0.0f;
    for (int i = 1; i <= 2000; i++) {
        float x = i * 0.01f;
        facc += x * x / (x + 1.0f);
    }
    uint64_t dbits, fbits;
    __builtin_memcpy(&dbits, &acc, 8);
    uint32_t fb; __builtin_memcpy(&fb, &facc, 4); fbits = fb;
    /* conversions */
    int64_t iv = (int64_t)(acc * 1000.0);
    uint64_t h = mix(mix(0, dbits), fbits);
    return mix(h, (uint64_t)iv);
}
