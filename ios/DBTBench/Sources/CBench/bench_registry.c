/* Native registry. Expected checksums pinned from the x86_64 host
 * harness run (bench/host/host_harness.c); identical C, integer-only,
 * so checksums are architecture-independent. Regenerate with
 * `host_harness --pin` after changing any work amount. */
#include "bench_common.h"

const bench_desc bench_registry[] = {
    { "fib_iter", "Fibonacci (iterative chain)", "100M iterations",
      bench_run_fib_iter, 0x31c0f1e2450bd120ull },
    { "fib_rec",  "Fibonacci (recursive)",       "fib(30) x 24",
      bench_run_fib_rec, 0xce25e4f455faa66full },
    { "sieve",    "Sieve of Eratosthenes",       "N=4,000,000 x 6",
      bench_run_sieve, 0x0f00b8da590d5c63ull },
    { "memcpy",   "Memcpy + memset (streaming)", "4 MiB x (100 copy + 100 fill)",
      bench_run_memcpy, 0x26a529eb66a964dbull },
    { "matmul",   "Matrix multiply (int32)",     "192x192 x 8",
      bench_run_matmul, 0xea6c210b035ef620ull },
    { "vm",       "Bytecode VM loop (branchy)",  "2M iters x ~33 ops",
      bench_run_vm, 0xe985d8087246fabdull },
    { "crc32",    "CRC32 + FNV-1a (software)",   "1 MiB x 32",
      bench_run_crc32, 0xe20dcec58db3a3dcull },
    { "qsort",    "Quicksort",                   "200k keys x 6",
      bench_run_qsort, 0x6600a4daa82fe688ull },
    { "coremark", "CoreMark-style (list+matrix+state machine)",
      "512-node list + 24x24 matmul + 8KiB text x 600",
      bench_run_coremark, 0xd729d731d9d271cdull },
};
const int bench_count = (int)(sizeof(bench_registry) / sizeof(bench_registry[0]));
