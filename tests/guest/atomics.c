#include "guest_common.h"
uint64_t guest_main(uint8_t *scratch, uint64_t n) {
    (void)n;
    uint64_t *counter = (uint64_t *)scratch;
    *counter = 0;
    for (int i = 0; i < 10000; i++)
        __atomic_fetch_add(counter, 3, __ATOMIC_SEQ_CST);
    uint64_t old = __atomic_exchange_n(counter, 777, __ATOMIC_SEQ_CST);
    uint64_t expect = 777;
    int ok = __atomic_compare_exchange_n(counter, &expect, 888, 0,
                                         __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    uint32_t *c32 = (uint32_t *)(scratch + 64);
    *c32 = 0xf0f0f0f0u;
    __atomic_fetch_or(c32, 0x0f0f0f0fu, __ATOMIC_SEQ_CST);
    __atomic_fetch_and(c32, 0x12345678u, __ATOMIC_SEQ_CST);
    uint64_t h = mix(mix(0, old), ok);
    h = mix(h, *counter);
    return mix(h, *c32);
}
