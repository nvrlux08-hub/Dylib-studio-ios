/* CoreMark-style realistic workload (original implementation, not
 * EEMBC CoreMark code): linked-list insert/find/delete, matrix
 * multiply-accumulate with data-dependent branches, and a byte
 * state machine over generated text. Mixed call/branch/memory
 * shape, unlike the single-kernel micro-benches. */
#include "bench_common.h"

#define CM_NODES 512
#define CM_REPS 600
#define CM_MAT 24
#define CM_TEXT 8192

typedef struct node {
    uint32_t key;
    uint32_t val;
    int32_t next; /* index into nodes[], -1 = end */
} cm_node;

static uint32_t cm_crc(uint32_t crc, uint32_t v) {
    crc ^= v;
    for (int k = 0; k < 8; k++)
        crc = (crc & 1) ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
    return crc;
}

uint64_t bench_run_coremark(uint8_t *scratch, uint64_t scratch_size) {
    if (scratch_size < 1024 * 1024) return 0xBAD5ull;
    cm_node *nodes = (cm_node *)scratch;
    int32_t *mat_a = (int32_t *)(scratch + 64 * 1024);
    int32_t *mat_b = mat_a + CM_MAT * CM_MAT;
    int32_t *mat_c = mat_b + CM_MAT * CM_MAT;
    uint8_t *text = scratch + 128 * 1024;
    uint32_t s = 0xC0FFEE11u;
    uint64_t acc = 0;

    for (int i = 0; i < CM_MAT * CM_MAT; i++) {
        mat_a[i] = (int32_t)(bench_lcg(&s) % 17) - 8;
        mat_b[i] = (int32_t)(bench_lcg(&s) % 13) - 6;
    }
    for (int i = 0; i < CM_TEXT; i++)
        text[i] = (uint8_t)('a' + bench_lcg(&s) % 28);

    for (int rep = 0; rep < CM_REPS; rep++) {
        /* Build a sorted linked list by insertion. */
        int32_t head = -1;
        for (int i = 0; i < CM_NODES; i++) {
            uint32_t key = bench_lcg(&s) % 4096;
            nodes[i].key = key;
            nodes[i].val = key * 2654435761u >> 8;
            int32_t prev = -1, cur = head;
            while (cur >= 0 && nodes[cur].key < key) {
                prev = cur;
                cur = nodes[cur].next;
            }
            nodes[i].next = cur;
            if (prev < 0) head = i;
            else nodes[prev].next = i;
        }
        /* Find + delete every third node, checksum survivors. */
        uint32_t crc = 0xFFFFFFFFu ^ (uint32_t)rep;
        int32_t prev = -1, cur = head, idx = 0;
        while (cur >= 0) {
            int32_t next = nodes[cur].next;
            if (idx % 3 == 2) {
                if (prev < 0) head = next;
                else nodes[prev].next = next;
            } else {
                crc = cm_crc(crc, nodes[cur].key ^ nodes[cur].val);
                prev = cur;
            }
            cur = next;
            idx++;
        }
        /* Matrix multiply-accumulate, perturb input each rep. */
        mat_a[rep % (CM_MAT * CM_MAT)] += 1;
        for (int i = 0; i < CM_MAT; i++)
            for (int j = 0; j < CM_MAT; j++) {
                int32_t sum = 0;
                for (int k = 0; k < CM_MAT; k++)
                    sum += mat_a[i * CM_MAT + k] * mat_b[k * CM_MAT + j];
                mat_c[i * CM_MAT + j] = sum;
            }
        crc = cm_crc(crc, (uint32_t)mat_c[(rep * 7) % (CM_MAT * CM_MAT)]);
        /* State machine over text: count word-ish transitions. */
        int state = 0;
        uint32_t words = 0;
        for (int i = 0; i < CM_TEXT; i++) {
            uint8_t c = text[i];
            switch (state) {
            case 0: state = (c >= 'a' && c <= 'z') ? 1 : 0; break;
            case 1:
                if (c < 'a' || c > 'z') { words++; state = 2; }
                break;
            default: state = (c == '{' || c == '}') ? 0 : 2; break;
            }
        }
        text[rep % CM_TEXT] ^= (uint8_t)rep;
        acc = bench_mix(acc, ((uint64_t)crc << 32) | words);
    }
    return acc;
}
