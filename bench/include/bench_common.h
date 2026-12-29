/* LazyDBT benchmark suite — shared definitions.
 *
 * One C source per benchmark, compiled three ways:
 *   1. Guest:  clang --target=aarch64 -O2 -nostdlib -fPIC, linked as a
 *      position-independent blob loaded at guest_base (entry _start at
 *      offset 0). See bench/guest/ and METHODOLOGY.md for the guest ABI.
 *   2. Native: same source compiled into the iOS app / host harness;
 *      bench_run_<name>() is called directly.
 *   3. Interpreter/DBT: the guest blob, run through dbt_run /
 *      dbt_interp_run from src/dbt.h.
 *
 * Every benchmark: fixed work amount (constants below), deterministic
 * input generated in-place (LCG), returns a 64-bit checksum that MUST
 * match across native / interpreter / DBT. No syscalls, no FP, no
 * uninitialized reads, no signed-overflow UB.
 */
#ifndef BENCH_COMMON_H
#define BENCH_COMMON_H

#include <stdint.h>
#include <stddef.h>

/* Scratch requirement: every bench gets >= BENCH_SCRATCH_SIZE bytes.
 * Guest RAM layout (see METHODOLOGY.md):
 *   guest_base + 0x00000  guest blob (<= 64 KiB)
 *   guest_base + 0x10000  scratch (BENCH_SCRATCH_SIZE bytes)
 *   result block = first 16 bytes of scratch: [0]=checksum [8]=status
 *   SP = guest_base + guest_size - 16
 */
#define BENCH_GUEST_BASE   0x10000000ull
#define BENCH_GUEST_SIZE   0x01000000ull /* 16 MiB */
#define BENCH_SCRATCH_OFF  0x00010000ull
#define BENCH_SCRATCH_SIZE 0x00C00000ull /* 12 MiB */

/* ---- fixed work amounts (single source of truth) ---- */
#define FIB_ITER_ITERS   100000000ull /* dependency-chain iterations   */
#define FIB_REC_N        30           /* fib(30), naive recursion      */
#define FIB_REC_REPS     24
#define SIEVE_N          4000000u     /* sieve bound                   */
#define SIEVE_REPS       6
#define MEM_BYTES        (4u*1024u*1024u) /* per buffer (src and dst)  */
#define MEM_REPS         100          /* memcpy reps + memset reps     */
#define MATMUL_N         192          /* 192x192 int32                 */
#define MATMUL_REPS      8
#define VM_ITERS         2000000ull   /* loop iterations, ~33 ops each */
#define CRC_BYTES        (1u*1024u*1024u)
#define CRC_REPS         32
#define QSORT_N          200000u      /* uint32 keys                   */
#define QSORT_REPS       6

/* Deterministic PRNG (Numerical Recipes LCG constants). */
static inline uint32_t bench_lcg(uint32_t *s) {
    *s = *s * 1664525u + 1013904223u;
    return *s;
}

/* splitmix64 finalizer: avalanche a value into the checksum. */
static inline uint64_t bench_mix(uint64_t h, uint64_t v) {
    uint64_t z = (h ^ v) + 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

typedef uint64_t (*bench_fn)(uint8_t *scratch, uint64_t scratch_size);

uint64_t bench_run_fib_iter(uint8_t *scratch, uint64_t scratch_size);
uint64_t bench_run_fib_rec (uint8_t *scratch, uint64_t scratch_size);
uint64_t bench_run_sieve   (uint8_t *scratch, uint64_t scratch_size);
uint64_t bench_run_memcpy  (uint8_t *scratch, uint64_t scratch_size);
uint64_t bench_run_matmul  (uint8_t *scratch, uint64_t scratch_size);
uint64_t bench_run_vm      (uint8_t *scratch, uint64_t scratch_size);
uint64_t bench_run_crc32   (uint8_t *scratch, uint64_t scratch_size);
uint64_t bench_run_qsort   (uint8_t *scratch, uint64_t scratch_size);
uint64_t bench_run_coremark(uint8_t *scratch, uint64_t scratch_size);

typedef struct {
    const char *name;        /* short id, also guest blob name */
    const char *title;       /* human title */
    const char *work;        /* work amount, for UI/methodology */
    bench_fn    native_fn;
    uint64_t    expected;    /* checksum; 0 = not yet pinned (host harness pins) */
} bench_desc;

extern const bench_desc bench_registry[];
extern const int bench_count;

#endif
