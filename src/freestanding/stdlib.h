/* Minimal declarations for cross-compiling libdbt.a without an AArch64
 * libc sysroot. The embedder's libc provides these at link time; the
 * signatures match the standard ABI. Only used with -nostdinc. */
#ifndef LAZYDBT_FREESTANDING_STDLIB_H
#define LAZYDBT_FREESTANDING_STDLIB_H
#include <stddef.h>
void *malloc(size_t);
void *calloc(size_t, size_t);
void free(void *);
#endif
