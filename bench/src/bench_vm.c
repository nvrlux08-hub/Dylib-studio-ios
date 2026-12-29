/* Branchy bytecode-interpreter loop: a small register VM executing a
 * fixed program in a hot loop. The switch dispatch compiles to a jump
 * table (indirect branch) in guest code — the classic worst case for a
 * DBT without an inline indirect-branch cache, and representative of
 * running interpreters/emulators as guests. Honest stress test.
 *
 * Program: ~33 ops per iteration, VM_ITERS iterations. Ops mix ALU,
 * shifts, load/store to a VM data window, and a conditional jump back.
 */
#include "bench_common.h"

enum {
    OP_MOVI = 0, OP_ADD, OP_MUL, OP_XOR, OP_SUB, OP_SHL, OP_AND, OP_OR,
    OP_LOAD, OP_STORE, OP_DECJNZ, OP_HALT
};
/* insn encoding: op[7:0] rd[15:8] rs[23:16] imm[31:24] (imm sign-extended byte) */
#define ENC(op, rd, rs, imm) \
    ((uint32_t)(op) | ((uint32_t)(rd) << 8) | ((uint32_t)(rs) << 16) | \
     ((uint32_t)(uint8_t)(imm) << 24))

uint64_t bench_run_vm(uint8_t *scratch, uint64_t scratch_size) {
    if (scratch_size < 65536) return 0xBAD3ull;
    uint32_t *prog = (uint32_t *)(scratch);
    uint64_t *data = (uint64_t *)(scratch + 4096); /* 1024 qwords */
    for (int i = 0; i < 1024; i++) data[i] = (uint64_t)i * 2654435761ull;

    /* r0 = counter, r1..r7 = working regs, r8 = data index */
    int p = 0;
    prog[p++] = ENC(OP_MOVI, 0, 0, 0);            /* placeholder, patched below */
    int loop_start = p;
    prog[p++] = ENC(OP_ADD,  1, 2, 0);
    prog[p++] = ENC(OP_MUL,  2, 3, 0);
    prog[p++] = ENC(OP_XOR,  3, 1, 0);
    prog[p++] = ENC(OP_SHL,  4, 1, 3);
    prog[p++] = ENC(OP_SUB,  5, 4, 0);
    prog[p++] = ENC(OP_AND,  6, 5, 0);
    prog[p++] = ENC(OP_OR,   7, 6, 0);
    prog[p++] = ENC(OP_ADD,  8, 1, 0);
    prog[p++] = ENC(OP_AND,  8, 9, 0);           /* r9 = 1023 mask */
    prog[p++] = ENC(OP_LOAD, 10, 8, 0);
    prog[p++] = ENC(OP_XOR,  10, 7, 0);
    prog[p++] = ENC(OP_STORE, 8, 10, 0);
    prog[p++] = ENC(OP_ADD,  1, 10, 0);
    prog[p++] = ENC(OP_MUL,  3, 3, 0);
    prog[p++] = ENC(OP_XOR,  2, 5, 0);
    prog[p++] = ENC(OP_SHL,  5, 2, 5);
    prog[p++] = ENC(OP_SUB,  6, 7, 0);
    prog[p++] = ENC(OP_AND,  4, 6, 0);
    prog[p++] = ENC(OP_OR,   1, 4, 0);
    prog[p++] = ENC(OP_ADD,  7, 3, 0);
    prog[p++] = ENC(OP_MUL,  5, 1, 0);
    prog[p++] = ENC(OP_XOR,  6, 2, 0);
    prog[p++] = ENC(OP_LOAD, 11, 8, 0);
    prog[p++] = ENC(OP_ADD,  11, 6, 0);
    prog[p++] = ENC(OP_STORE, 8, 11, 0);
    prog[p++] = ENC(OP_SUB,  2, 11, 0);
    prog[p++] = ENC(OP_AND,  3, 9, 0);
    prog[p++] = ENC(OP_OR,   4, 3, 0);
    prog[p++] = ENC(OP_ADD,  5, 4, 0);
    prog[p++] = ENC(OP_XOR,  7, 5, 0);
    /* pc is already past this insn when it executes; jump back to loop_start */
    prog[p] = ENC(OP_DECJNZ, 0, 0, loop_start - (p + 1));
    p++;
    prog[p++] = ENC(OP_HALT, 0, 0, 0);
    /* counter init: MOVI only takes a byte imm, so seed r0 in host code
     * below and make prog[0] a no-op-ish MOVI r12, 7. */
    prog[0] = ENC(OP_MOVI, 12, 0, 7);

    uint64_t r[16];
    for (int i = 0; i < 16; i++) r[i] = 0; /* scalar: {0} init emits NEON movi */
    r[0] = VM_ITERS;
    r[1] = 0x123456789ull; r[2] = 0x9E3779B9ull; r[3] = 0x85EBCA6Bull;
    r[4] = 0x27D4EB2Full;  r[5] = 0x165667B1ull; r[6] = 0xD3A2646Cull;
    r[7] = 0xFD7046C5ull;  r[8] = 0;             r[9] = 1023;

    int pc = 0;
    for (;;) {
        uint32_t insn = prog[pc++];
        uint32_t op = insn & 0xFF, rd = (insn >> 8) & 0xFF, rs = (insn >> 16) & 0xFF;
        int32_t imm = (int32_t)(int8_t)(insn >> 24);
        switch (op) {
        case OP_MOVI:  r[rd] = (uint64_t)(int64_t)imm; break;
        case OP_ADD:   r[rd] += r[rs]; break;
        case OP_MUL:   r[rd] *= r[rs] | 1; break;
        case OP_XOR:   r[rd] ^= r[rs]; break;
        case OP_SUB:   r[rd] -= r[rs]; break;
        case OP_SHL:   r[rd] <<= (imm & 63); break;
        case OP_AND:   r[rd] &= r[rs]; break;
        case OP_OR:    r[rd] |= r[rs]; break;
        case OP_LOAD:  r[rd] = data[r[rs] & 1023]; break;
        case OP_STORE: data[r[rd] & 1023] = r[rs]; break;
        case OP_DECJNZ: if (--r[rd] != 0) pc += imm; break;
        case OP_HALT:  goto done;
        default:       goto done;
        }
    }
done:;
    uint64_t acc = 0;
    for (int i = 0; i < 16; i++) acc = bench_mix(acc, r[i] + (uint64_t)i);
    for (int i = 0; i < 1024; i += 64) acc = bench_mix(acc, data[i]);
    return acc;
}
