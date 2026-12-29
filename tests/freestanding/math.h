/* Minimal freestanding math.h for aarch64 qemu harness build.
 * Everything maps to compiler builtins / FP instructions. */
#ifndef FREESTANDING_MATH_H
#define FREESTANDING_MATH_H
#define fabs(x) __builtin_fabs(x)
#define fabsf(x) __builtin_fabsf(x)
#define sqrt(x) __builtin_sqrt(x)
#define sqrtf(x) __builtin_sqrtf(x)
#define floor(x) __builtin_floor(x)
#define ceil(x) __builtin_ceil(x)
#define trunc(x) __builtin_trunc(x)
#define nearbyint(x) __builtin_nearbyint(x)
#define nearbyintf(x) __builtin_nearbyintf(x)
#define fma(a,b,c) __builtin_fma(a,b,c)
#define fmaf(a,b,c) __builtin_fmaf(a,b,c)
#define copysign(a,b) __builtin_copysign(a,b)
#define isnan(x) __builtin_isnan(x)
#define isinf(x) __builtin_isinf(x)
#define isnormal(x) __builtin_isnormal(x)
#define signbit(x) __builtin_signbit(x)
#endif
