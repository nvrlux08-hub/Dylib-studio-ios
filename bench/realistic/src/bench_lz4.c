/* LZ4-style block compression (own implementation of the classic
 * hash-table greedy match + token/literal/match block format shape),
 * plus decompression and byte-exact round-trip verification, over a
 * 1 MiB semi-compressible generated input, LZ4_REPS times.
 * Stresses: hash-table random access, match-extension byte compares,
 * overlapping copies, variable-length encoding branches.
 * Scratch: input 1 MiB, compressed 1 MiB + slack, output 1 MiB,
 * hash table 4096 x int32. */
#include "realistic_common.h"

#define LZ4_HASH_BITS 12
#define LZ4_HASH_SIZE (1u << LZ4_HASH_BITS)
#define LZ4_MIN_MATCH 4u
#define LZ4_MAX_OFFSET 65535u

static uint32_t hash4(const uint8_t *p) {
    uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                 ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    return (v * 2654435761u) >> (32 - LZ4_HASH_BITS);
}

/* Compress src[0..n) into dst (cap >= n + n/255 + 16). Returns size. */
static uint32_t lz4_compress(const uint8_t *src, uint32_t n,
                             uint8_t *dst, int32_t *table) {
    for (uint32_t i = 0; i < LZ4_HASH_SIZE; i++) table[i] = -1;
    uint32_t ip = 0, anchor = 0, op = 0;
    if (n >= LZ4_MIN_MATCH + 1) {
        while (ip + LZ4_MIN_MATCH <= n) {
            uint32_t h = hash4(src + ip);
            int32_t ref = table[h];
            table[h] = (int32_t)ip;
            if (ref < 0 || ip - (uint32_t)ref > LZ4_MAX_OFFSET ||
                src[ref] != src[ip] || src[ref+1] != src[ip+1] ||
                src[ref+2] != src[ip+2] || src[ref+3] != src[ip+3]) {
                ip++;
                continue;
            }
            /* match found: extend */
            uint32_t match_len = LZ4_MIN_MATCH;
            while (ip + match_len < n &&
                   src[(uint32_t)ref + match_len] == src[ip + match_len])
                match_len++;
            uint32_t lit_len = ip - anchor;
            uint32_t ml_code = match_len - LZ4_MIN_MATCH;
            dst[op++] = (uint8_t)(((lit_len < 15 ? lit_len : 15) << 4) |
                                  (ml_code < 15 ? ml_code : 15));
            if (lit_len >= 15) {
                uint32_t r = lit_len - 15;
                while (r >= 255) { dst[op++] = 255; r -= 255; }
                dst[op++] = (uint8_t)r;
            }
            for (uint32_t i = 0; i < lit_len; i++) dst[op++] = src[anchor + i];
            uint32_t offset = ip - (uint32_t)ref;
            dst[op++] = (uint8_t)offset;
            dst[op++] = (uint8_t)(offset >> 8);
            if (ml_code >= 15) {
                uint32_t r = ml_code - 15;
                while (r >= 255) { dst[op++] = 255; r -= 255; }
                dst[op++] = (uint8_t)r;
            }
            ip += match_len;
            anchor = ip;
            /* seed table at ip-2 like real encoders do for ratio */
            if (ip >= 2 && ip + LZ4_MIN_MATCH <= n)
                table[hash4(src + ip - 2)] = (int32_t)(ip - 2);
        }
    }
    /* final literals-only sequence */
    uint32_t lit_len = n - anchor;
    dst[op++] = (uint8_t)((lit_len < 15 ? lit_len : 15) << 4);
    if (lit_len >= 15) {
        uint32_t r = lit_len - 15;
        while (r >= 255) { dst[op++] = 255; r -= 255; }
        dst[op++] = (uint8_t)r;
    }
    for (uint32_t i = 0; i < lit_len; i++) dst[op++] = src[anchor + i];
    return op;
}

/* Decompress; returns bytes written, or 0xFFFFFFFF on corruption. */
static uint32_t lz4_decompress(const uint8_t *src, uint32_t n,
                               uint8_t *dst, uint32_t dst_cap) {
    uint32_t ip = 0, op = 0;
    while (ip < n) {
        uint32_t token = src[ip++];
        uint32_t lit_len = token >> 4;
        if (lit_len == 15) {
            uint32_t b;
            do { if (ip >= n) return 0xFFFFFFFFu; b = src[ip++]; lit_len += b; }
            while (b == 255);
        }
        if (ip + lit_len > n || op + lit_len > dst_cap) return 0xFFFFFFFFu;
        for (uint32_t i = 0; i < lit_len; i++) dst[op++] = src[ip++];
        if (ip >= n) break; /* final literals */
        if (ip + 2 > n) return 0xFFFFFFFFu;
        uint32_t offset = (uint32_t)src[ip] | ((uint32_t)src[ip+1] << 8);
        ip += 2;
        if (!offset || offset > op) return 0xFFFFFFFFu;
        uint32_t match_len = token & 15;
        if (match_len == 15) {
            uint32_t b;
            do { if (ip >= n) return 0xFFFFFFFFu; b = src[ip++]; match_len += b; }
            while (b == 255);
        }
        match_len += LZ4_MIN_MATCH;
        if (op + match_len > dst_cap) return 0xFFFFFFFFu;
        uint32_t ref = op - offset;
        for (uint32_t i = 0; i < match_len; i++) dst[op++] = dst[ref + i];
    }
    return op;
}

static void gen_input(uint8_t *buf, uint32_t n) {
    static const char words[][10] = {
        "the ", "quick ", "brown ", "fox ", "jumps ", "over ",
        "lazy ", "dog ", "pack ", "my ", "box ", "with ",
        "five ", "dozen ", "liquor ", "jugs ", "hello ", "world ",
        "buffer ", "stream ", "packet ", "window ", "offset ", "match "
    };
    uint32_t s = 0x1BADB002u, pos = 0;
    while (pos < n) {
        uint32_t r = bench_lcg(&s);
        if ((r & 7) == 0 && pos > 4096) {
            /* copy an earlier chunk: long-range repeats */
            uint32_t from = (r >> 8) % (pos - 2048);
            uint32_t len = 32 + (r >> 20) % 480;
            if (len > n - pos) len = n - pos;
            for (uint32_t i = 0; i < len; i++) buf[pos + i] = buf[from + i];
            pos += len;
        } else if ((r & 15) == 1) {
            /* run of one byte */
            uint32_t len = 8 + (r >> 8) % 120;
            if (len > n - pos) len = n - pos;
            for (uint32_t i = 0; i < len; i++) buf[pos + i] = (uint8_t)('a' + (r >> 16) % 26);
            pos += len;
        } else {
            const char *w = words[r % 24];
            while (*w && pos < n) buf[pos++] = (uint8_t)*w++;
            if ((r & 31) == 2 && pos < n) buf[pos++] = '\n';
        }
    }
}

uint64_t bench_run_lz4(uint8_t *scratch, uint64_t scratch_size) {
    uint32_t need = LZ4_BYTES * 3 + LZ4_BYTES / 64 + LZ4_HASH_SIZE * 4 + 4096;
    if (scratch_size < need) return 0xBAD1ull;
    uint8_t *input = scratch;
    uint8_t *comp = input + LZ4_BYTES;
    uint8_t *output = comp + LZ4_BYTES + LZ4_BYTES / 64 + 64;
    int32_t *table = (int32_t *)(output + LZ4_BYTES);
    gen_input(input, LZ4_BYTES);
    uint64_t acc = 0;
    for (int rep = 0; rep < LZ4_REPS; rep++) {
        uint32_t csize = lz4_compress(input, LZ4_BYTES, comp, table);
        uint32_t dsize = lz4_decompress(comp, csize, output, LZ4_BYTES);
        if (dsize != LZ4_BYTES) return 0xBAD2ull;
        uint64_t fnv = 0xcbf29ce484222325ull;
        for (uint32_t i = 0; i < LZ4_BYTES; i++) {
            if (output[i] != input[i]) return 0xBAD3ull;
            fnv = (fnv ^ output[i]) * 0x100000001b3ull;
        }
        uint64_t cfnv = 0xcbf29ce484222325ull;
        for (uint32_t i = 0; i < csize; i++)
            cfnv = (cfnv ^ comp[i]) * 0x100000001b3ull;
        acc = bench_mix(acc, csize);
        acc = bench_mix(acc, fnv ^ cfnv);
        input[rep * 977] ^= (uint8_t)(rep + 1); /* perturb next rep */
    }
    return acc;
}
