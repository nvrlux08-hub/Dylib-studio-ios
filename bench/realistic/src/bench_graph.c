/* Graph traversal: CSR graph with GRAPH_NODES nodes, out-degree 4,
 * edges generated with locality (mostly near targets, some far),
 * BFS from GRAPH_SOURCES deterministic sources; plus a shuffled
 * linked-list pointer chase over all nodes. Stresses: irregular
 * dependent loads, queue/visited memory traffic, cache-unfriendly
 * access — the shape of graph/pointer-heavy application code.
 * Scratch: edges 2 MiB, dist 512 KiB, queue 512 KiB, next 512 KiB. */
#include "realistic_common.h"

uint64_t bench_run_graph(uint8_t *scratch, uint64_t scratch_size) {
    uint32_t n = GRAPH_NODES, deg = GRAPH_DEGREE;
    uint32_t *edges = (uint32_t *)scratch;
    int32_t *dist = (int32_t *)(edges + n * deg);
    uint32_t *queue = (uint32_t *)(dist + n);
    uint32_t *next = queue + n;
    if (scratch_size < (uint64_t)(next + n - (uint32_t *)scratch) * 4 + 4096)
        return 0xBAD1ull;

    uint32_t s = 0x6A09E667u;
    for (uint32_t i = 0; i < n; i++) {
        for (uint32_t d = 0; d < deg; d++) {
            uint32_t r = bench_lcg(&s);
            uint32_t target;
            if ((r & 3) != 0) {
                /* local edge: within +-1024 nodes (wrapping) */
                int32_t delta = (int32_t)((r >> 8) % 2048) - 1024;
                target = (uint32_t)((int32_t)i + delta) & (n - 1);
            } else {
                target = (r >> 8) & (n - 1); /* far edge */
            }
            edges[i * deg + d] = target;
        }
    }
    /* shuffled linked list: Fisher-Yates permutation as next pointers */
    for (uint32_t i = 0; i < n; i++) next[i] = i;
    for (uint32_t i = n - 1; i > 0; i--) {
        uint32_t j = bench_lcg(&s) % (i + 1);
        uint32_t tmp = next[i]; next[i] = next[j]; next[j] = tmp;
    }
    /* turn permutation into a single cycle: node perm[k] -> perm[k+1] */
    {
        uint32_t *perm = queue; /* reuse queue buffer as perm storage */
        for (uint32_t i = 0; i < n; i++) perm[i] = next[i];
        for (uint32_t i = 0; i < n; i++) next[perm[i]] = perm[(i + 1) & (n - 1)];
    }

    uint64_t acc = 0;
    for (int src_i = 0; src_i < GRAPH_SOURCES; src_i++) {
        uint32_t source = (uint32_t)(src_i * 4099 + 17) & (n - 1);
        for (uint32_t i = 0; i < n; i++) dist[i] = -1;
        uint32_t qh = 0, qt = 0;
        dist[source] = 0;
        queue[qt++] = source;
        uint64_t visited = 0, dist_sum = 0;
        while (qh < qt) {
            uint32_t u = queue[qh++];
            visited++;
            dist_sum += (uint64_t)dist[u];
            const uint32_t *e = edges + u * deg;
            for (uint32_t d = 0; d < deg; d++) {
                uint32_t v = e[d];
                if (dist[v] < 0) {
                    dist[v] = dist[u] + 1;
                    queue[qt++] = v;
                }
            }
        }
        acc = bench_mix(acc, visited);
        acc = bench_mix(acc, dist_sum);
        acc = bench_mix(acc, dist[(source + 65537) & (n - 1)] + 2);
    }
    /* pointer chase: full cycle, checksum every 1024th node */
    {
        uint32_t u = 0;
        uint64_t h = 0;
        for (uint32_t i = 0; i < n; i++) {
            u = next[u];
            if ((i & 1023) == 0) h = bench_mix(h, u);
        }
        if (u != 0) return 0xBAD2ull; /* cycle must close */
        acc = bench_mix(acc, h);
    }
    return acc;
}
