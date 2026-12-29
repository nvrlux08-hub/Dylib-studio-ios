#include "guest_common.h"
typedef uint8_t v16b __attribute__((vector_size(16)));
typedef int32_t v4s __attribute__((vector_size(16)));
typedef float v4f __attribute__((vector_size(16)));
uint64_t guest_main(uint8_t *scratch, uint64_t n) {
    (void)n;
    for (int i = 0; i < 4096; i++) scratch[i] = (uint8_t)(i * 37 + 11);
    v16b acc = {0};
    for (int i = 0; i < 4096; i += 16) {
        v16b v;
        __builtin_memcpy(&v, scratch + i, 16);
        acc += v;
        acc ^= v << 1;
    }
    v4s a = {1, -2, 3, -4}, b = {5, 6, -7, 8};
    v4s c = a * b + a;
    v4f fa = {1.5f, 2.5f, 3.5f, 4.5f}, fb = {0.5f, 1.0f, 1.5f, 2.0f};
    v4f fc = fa * fb + fa;
    uint64_t h = 0;
    uint8_t out[16];
    __builtin_memcpy(out, &acc, 16);
    for (int i = 0; i < 16; i++) h = mix(h, out[i]);
    int32_t co[4]; __builtin_memcpy(co, &c, 16);
    for (int i = 0; i < 4; i++) h = mix(h, (uint64_t)(int64_t)co[i]);
    float fo[4]; __builtin_memcpy(fo, &fc, 16);
    for (int i = 0; i < 4; i++) { uint32_t u; __builtin_memcpy(&u, &fo[i], 4); h = mix(h, u); }
    return h;
}
