/* Minimal freestanding fenv.h: rounding mode + exception flags via
 * FPCR/FPSR on aarch64. FE_* values match glibc aarch64 where handy;
 * only self-consistency matters here. */
#ifndef FREESTANDING_FENV_H
#define FREESTANDING_FENV_H
#define FE_TONEAREST 0
#define FE_UPWARD 1
#define FE_DOWNWARD 2
#define FE_TOWARDZERO 3
#define FE_INVALID 1
#define FE_DIVBYZERO 2
#define FE_OVERFLOW 4
#define FE_UNDERFLOW 8
#define FE_INEXACT 16
#define FE_ALL_EXCEPT 31
static inline int fegetround(void) {
    unsigned long fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    return (int)((fpcr >> 22) & 3);
}
static inline int fesetround(int mode) {
    unsigned long fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    fpcr = (fpcr & ~(3ul << 22)) | ((unsigned long)(mode & 3) << 22);
    __asm__ volatile("msr fpcr, %0" :: "r"(fpcr));
    return 0;
}
static inline int feclearexcept(int mask) {
    (void)mask;
    unsigned long fpsr;
    __asm__ volatile("mrs %0, fpsr" : "=r"(fpsr));
    fpsr &= ~0x1ful;
    __asm__ volatile("msr fpsr, %0" :: "r"(fpsr));
    return 0;
}
static inline int fetestexcept(int mask) {
    unsigned long fpsr;
    __asm__ volatile("mrs %0, fpsr" : "=r"(fpsr));
    int ex = 0;
    if (fpsr & (1ul << 0)) ex |= FE_INVALID;
    if (fpsr & (1ul << 1)) ex |= FE_DIVBYZERO;
    if (fpsr & (1ul << 2)) ex |= FE_OVERFLOW;
    if (fpsr & (1ul << 3)) ex |= FE_UNDERFLOW;
    if (fpsr & (1ul << 4)) ex |= FE_INEXACT;
    return ex & mask;
}
#endif
