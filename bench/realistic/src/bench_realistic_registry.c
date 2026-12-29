/* Realistic-workload registry. Expected checksums pinned from the
 * x86_64 host harness (realistic/build/host/host_harness --pin);
 * deterministic inputs + exact FP construction make them
 * architecture-independent. NOT part of bench_registry: separate suite with its own
 * geomean in the IPA since build 14 (see README.md). */
#include "realistic_common.h"

const bench_desc realistic_registry[] = {
    { "json",   "JSON parse (validating recursive descent)",
      "512 KiB doc x 32 parses",
      bench_run_json, 0xaadedcf0e5c1dc40ull },
    { "sha256", "SHA-256 (software, FIPS 180-4)",
      "1 MiB x 8 hashes",
      bench_run_sha256, 0x4abe31badd55e415ull },
    { "lz4",    "LZ4-style compress + decompress + verify",
      "1 MiB x 8 round-trips",
      bench_run_lz4, 0x0a5c9e074c489a7cull },
    { "regex",  "Regex-ish scan (email/date/hex + Horspool)",
      "2 MiB log text x 8 scans",
      bench_run_regex, 0x7cebbc16d51e641dull },
    { "graph",  "Graph BFS + pointer chase",
      "131072 nodes deg-4, 32 BFS + full chase",
      bench_run_graph, 0x96a1dd4d83aca835ull },
    { "matvec", "FP32 matrix-vector product",
      "1024x1024 x 128 products",
      bench_run_matvec, 0xf31a215507989e55ull },
};
const int realistic_count =
    (int)(sizeof(realistic_registry) / sizeof(realistic_registry[0]));
