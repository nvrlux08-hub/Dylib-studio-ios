/* LazyDBT realistic-workload benchmarks — shared definitions.
 *
 * Companion to bench/include/bench_common.h: same one-source-three-ways
 * model (guest blob / native / interpreter+DBT), same guest ABI, same
 * scratch contract (>= BENCH_SCRATCH_SIZE), same checksum rule (must
 * match across native / interpreter / DBT). These workloads are
 * deliberately NOT in bench_registry: separate suite in the IPA
 * since build 14 (own registry + geomean) so the frozen baselines
 * and the original eight-bench geomean are never silently re-based.
 *
 * All code original. Deterministic LCG-generated inputs, no syscalls,
 * no uninitialized reads, no signed-overflow UB. matvec is the only FP
 * bench: inputs are dyadic rationals and every partial sum is exact in
 * binary32, and builds use -ffp-contract=off, so checksums are
 * bit-identical across x86 native, aarch64 guest, interpreter and DBT.
 */
#ifndef REALISTIC_COMMON_H
#define REALISTIC_COMMON_H

#include "bench_common.h"

/* ---- fixed work amounts (single source of truth) ---- */
#define JSON_BYTES     (512u*1024u)  /* generated JSON document      */
#define JSON_REPS      32            /* full parses per run          */
#define SHA256_BYTES   (1u*1024u*1024u)
#define SHA256_REPS    8             /* hashes of the 1 MiB buffer   */
#define LZ4_BYTES      (1u*1024u*1024u) /* semi-compressible input   */
#define LZ4_REPS       8             /* compress+decompress+verify   */
#define REGEX_BYTES    (2u*1024u*1024u) /* generated log text        */
#define REGEX_REPS     8             /* full scans per run           */
#define GRAPH_NODES    131072u       /* CSR graph, out-degree 4      */
#define GRAPH_DEGREE   4u
#define GRAPH_SOURCES  32            /* BFS traversals per run       */
#define MATVEC_N       1024          /* 1024x1024 float32 matrix     */
#define MATVEC_REPS    128            /* matrix-vector products       */

uint64_t bench_run_json  (uint8_t *scratch, uint64_t scratch_size);
uint64_t bench_run_sha256(uint8_t *scratch, uint64_t scratch_size);
uint64_t bench_run_lz4   (uint8_t *scratch, uint64_t scratch_size);
uint64_t bench_run_regex (uint8_t *scratch, uint64_t scratch_size);
uint64_t bench_run_graph (uint8_t *scratch, uint64_t scratch_size);
uint64_t bench_run_matvec(uint8_t *scratch, uint64_t scratch_size);

extern const bench_desc realistic_registry[];
extern const int realistic_count;

#endif
