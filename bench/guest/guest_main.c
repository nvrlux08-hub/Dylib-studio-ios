/* Guest entry wrapper. ABI (see bench/METHODOLOGY.md):
 *   entry PC = guest_base (blob offset 0, _start)
 *   x0 = scratch guest address, x1 = scratch size
 *   SP = guest_base + guest_size - 16 (16-byte aligned)
 *   exit: checksum -> [x0] and x0, status 0 -> [x0+8], x8=9999,
 *         then `svc #0` (host sees DBT_TRAP_SVC, state synced).
 *         Full convention: tests/GUEST_ABI.md.
 * BENCH_ENTRY is defined at build time to the bench_run_<name> symbol.
 */
#include "bench_common.h"

#ifndef BENCH_ENTRY
#error "define BENCH_ENTRY=bench_run_<name>"
#endif

/* Per tests/GUEST_ABI.md: result in x0 AND [scratch]/[scratch+8];
 * x8=9999 before svc so the blob also runs natively under
 * qemu-aarch64 Linux (svc returns -ENOSYS, falls through to ret).
 * Under DBT/interpreter the svc traps; fallthrough never reached. */
__attribute__((section(".text.start"), used))
uint64_t _start(uint8_t *scratch, uint64_t scratch_size) {
    uint64_t checksum = BENCH_ENTRY(scratch, scratch_size);
    ((uint64_t *)scratch)[0] = checksum;
    ((uint64_t *)scratch)[1] = 0; /* status: ok */
    register uint64_t x0 __asm__("x0") = checksum;
    register uint64_t x8 __asm__("x8") = 9999;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return checksum;
}

/* Minimal runtime: compiler may emit calls to these even freestanding.
 * Word-at-a-time where alignment allows; correct for any alignment. */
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
