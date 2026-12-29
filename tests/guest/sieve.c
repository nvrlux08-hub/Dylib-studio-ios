#include "guest_common.h"
uint64_t guest_main(uint8_t *scratch, uint64_t n) {
    const uint32_t N = 200000;
    uint8_t *is_composite = scratch;
    for (uint32_t i = 0; i < N; i++) is_composite[i] = 0;
    uint64_t count = 0, sum = 0;
    for (uint32_t i = 2; i < N; i++) {
        if (!is_composite[i]) {
            count++; sum += i;
            if ((uint64_t)i * i < N)
                for (uint32_t j = i * i; j < N; j += i) is_composite[j] = 1;
        }
    }
    return mix(mix(0, count), sum);
}
