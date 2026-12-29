#ifndef SHIM_MATH_H
#define SHIM_MATH_H
double sqrt(double);
float sqrtf(float);
double fabs(double);
float fabsf(float);
double fma(double, double, double);
float fmaf(float, float, float);
double nearbyint(double);
float nearbyintf(float);
double rint(double);
float rintf(float);
#endif
#define isnan(x) __builtin_isnan(x)
#define isinf(x) __builtin_isinf(x)
#define signbit(x) __builtin_signbit(x)
double ceil(double); float ceilf(float);
double floor(double); float floorf(float);
double trunc(double); float truncf(float);
long double ldexpl(long double, int);
long double ceill(long double);
long double floorl(long double);
long double truncl(long double);
long double nearbyintl(long double);
long double fabsl(long double);
double copysign(double, double);
float copysignf(float, float);
