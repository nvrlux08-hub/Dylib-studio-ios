#ifndef GUEST_COMMON_H
#define GUEST_COMMON_H
#include <stdint.h>
#include <stddef.h>
static inline uint64_t mix(uint64_t h, uint64_t v) {
    uint64_t z = (h ^ v) + 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
static inline uint32_t lcg(uint32_t *s) { *s = *s * 1664525u + 1013904223u; return *s; }
#endif
