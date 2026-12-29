#ifndef SHIM_FENV_H
#define SHIM_FENV_H
/* aarch64 glibc values: rounding modes are FPCR.RMode << 22 */
#define FE_TONEAREST  0x000000
#define FE_UPWARD     0x400000
#define FE_DOWNWARD   0x800000
#define FE_TOWARDZERO 0xc00000
#define FE_INVALID    0x01
#define FE_DIVBYZERO  0x02
#define FE_OVERFLOW   0x04
#define FE_UNDERFLOW  0x08
#define FE_INEXACT    0x10
#define FE_ALL_EXCEPT 0x1f
int fesetround(int);
int fegetround(void);
int feclearexcept(int);
int fetestexcept(int);
int feraiseexcept(int);
#endif
