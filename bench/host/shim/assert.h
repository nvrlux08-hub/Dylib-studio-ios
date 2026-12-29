#ifndef SHIM_ASSERT_H
#define SHIM_ASSERT_H
void abort(void) __attribute__((noreturn));
#ifdef NDEBUG
#define assert(x) ((void)0)
#else
#define assert(x) do { if (!(x)) abort(); } while (0)
#endif
#endif
