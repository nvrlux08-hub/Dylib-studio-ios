/* Shared guest runtime for C test programs. See tests/GUEST_ABI.md.
 * Each C guest defines: uint64_t guest_main(uint8_t *scratch, uint64_t n);
 * Result goes to x0 and [scratch]/[scratch+8], exit via svc #0 with
 * x8=9999 so the blob also runs natively under qemu Linux (svc returns
 * -ENOSYS, fallthrough ret). */
#include <stdint.h>
#include <stddef.h>

uint64_t guest_main(uint8_t *scratch, uint64_t scratch_size);

__attribute__((section(".text.start"), used))
uint64_t _start(uint8_t *scratch, uint64_t scratch_size) {
    uint64_t result = guest_main(scratch, scratch_size);
    ((uint64_t *)scratch)[0] = result;
    ((uint64_t *)scratch)[1] = 0;
    register uint64_t x0 __asm__("x0") = result;
    register uint64_t x8 __asm__("x8") = 9999;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    /* Native fallthrough only (DBT/interp trap on svc). */
    return result;
}

void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((((uintptr_t)d | (uintptr_t)s) & 7) == 0) {
        uint64_t *dw = (uint64_t *)d;
        const uint64_t *sw = (const uint64_t *)s;
        while (n >= 32) {
            dw[0] = sw[0]; dw[1] = sw[1]; dw[2] = sw[2]; dw[3] = sw[3];
            dw += 4; sw += 4; n -= 32;
        }
        while (n >= 8) { *dw++ = *sw++; n -= 8; }
        d = (uint8_t *)dw; s = (const uint8_t *)sw;
    }
    while (n--) *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) return memcpy(dst, src, n);
    while (n--) d[n] = s[n];
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    if (((uintptr_t)d & 7) == 0) {
        uint64_t pat = (uint8_t)c;
        pat |= pat << 8; pat |= pat << 16; pat |= pat << 32;
        uint64_t *dw = (uint64_t *)d;
        while (n >= 32) {
            dw[0] = pat; dw[1] = pat; dw[2] = pat; dw[3] = pat;
            dw += 4; n -= 32;
        }
        while (n >= 8) { *dw++ = pat; n -= 8; }
        d = (uint8_t *)dw;
    }
    while (n--) *d++ = (uint8_t)c;
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
    while (n--) {
        if (*x != *y) return *x < *y ? -1 : 1;
        x++; y++;
    }
    return 0;
}
