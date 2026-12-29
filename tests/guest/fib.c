#include "guest_common.h"
static uint64_t fib_rec(unsigned n) {
    return n < 2 ? n : fib_rec(n - 1) + fib_rec(n - 2);
}
uint64_t guest_main(uint8_t *scratch, uint64_t n) {
    (void)scratch; (void)n;
    uint64_t a = 0, b = 1;
    for (int i = 0; i < 90; i++) { uint64_t t = a + b; a = b; b = t; }
    uint64_t h = mix(0, a);
    h = mix(h, fib_rec(24));
    /* dependency chain */
    uint64_t x = 0x123456789abcdef0ull;
    for (int i = 0; i < 100000; i++) x = (x ^ (x << 13)) * 0x2545F4914F6CDD1Dull >> 7 ^ x;
    return mix(h, x);
}
