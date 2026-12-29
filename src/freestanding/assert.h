#ifndef LAZYDBT_FREESTANDING_ASSERT_H
#define LAZYDBT_FREESTANDING_ASSERT_H
#ifdef NDEBUG
#define assert(x) ((void)0)
#else
#define assert(x) do { if (!(x)) __builtin_trap(); } while (0)
#endif
#endif
