/* C reference harness for rust-eval.
 *
 * Extracts the enc_* constructors verbatim from ../src/dbt_emit.c at
 * build time (see Makefile: sed lines for set_field..enc_msr_nzcv),
 * then:
 *   ./c_ref vectors  -> print shared test vectors (fn args... word)
 *   ./c_ref bench    -> emission throughput, same workload as Rust
 * The C core in ../src is never modified; extraction is read-only.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "enc_extract.inc"

/* emit_mov_imm64 / emit_add_imm64 need an emit buffer; minimal shim
 * matching C semantics (ew appends). Bodies copied from dbt_emit.c
 * with ew(e,w) -> ew(w) over a global buffer. */
static uint32_t g_buf[64];
static int g_n;
static void ew(uint32_t w) { g_buf[g_n++] = w; }

static void emit_mov_imm64(int rd, uint64_t val) {
    int nz = 0, no = 0;
    for (int i = 0; i < 4; i++) {
        uint16_t c = (val >> (16 * i)) & 0xFFFF;
        if (c) nz++;
        if (c != 0xFFFF) no++;
    }
    if (nz == 0) { ew(0xD2800000u | rd); return; }
    bool use_movn = no < nz;
    bool first = true;
    for (int i = 0; i < 4; i++) {
        uint16_t c = (val >> (16 * i)) & 0xFFFF;
        if (use_movn ? (c == 0xFFFF) : (c == 0)) continue;
        if (first) {
            uint16_t imm = use_movn ? (uint16_t)~c : c;
            ew((use_movn ? 0x92800000u : 0xD2800000u) | (i << 21) |
               (imm << 5) | rd);
            first = false;
        } else {
            ew(0xF2800000u | (i << 21) | (c << 5) | rd);
        }
    }
}

static void emit_add_imm64(int rd, int rn, int64_t imm) {
    if (imm == 0) {
        if (rd != rn) ew(enc_mov_reg(rd, rn));
        return;
    }
    uint64_t mag = imm > 0 ? (uint64_t)imm : (uint64_t)(-imm);
    if (mag < 4096) {
        ew(imm > 0 ? enc_add_imm(rd, rn, (int)mag, 0)
                   : enc_sub_imm(rd, rn, (int)mag, 0));
    } else if ((mag & 0xFFF) == 0 && mag < (4096ull << 12)) {
        ew(imm > 0 ? enc_add_imm(rd, rn, (int)(mag >> 12), 1)
                   : enc_sub_imm(rd, rn, (int)(mag >> 12), 1));
    } else {
        emit_mov_imm64(15, (uint64_t)imm);
        ew(enc_add_reg(rd, rn, 15));
    }
}

static int pin_host(int g) {
    static const int8_t tbl[31] = {
        23, 24, 25, 26, 27, 28, 0, 1, 2, 3, 4, 5, 6, 7,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, 29, 30,
    };
    return (g >= 0 && g < 31) ? tbl[g] : -1;
}

static void vectors(void) {
    for (int rd = 0; rd < 32; rd += 5)
        for (int rm = 0; rm < 32; rm += 7) {
            printf("mov_reg %d %d %08x\n", rd, rm, enc_mov_reg(rd, rm));
            printf("add_reg %d %d %d %08x\n", rd, rm, (rd + rm) % 32,
                   enc_add_reg(rd, rm, (rd + rm) % 32));
            printf("sub_reg %d %d %d %08x\n", rd, rm, (rd * rm) % 32,
                   enc_sub_reg(rd, rm, (rd * rm) % 32));
            printf("cmp_reg %d %d %08x\n", rd, rm, enc_cmp_reg(rd, rm));
        }
    const int imms[] = {0, 1, 17, 255, 4095};
    for (int rd = 0; rd < 32; rd += 9)
        for (int rn = 0; rn < 32; rn += 11)
            for (unsigned k = 0; k < sizeof(imms) / sizeof(*imms); k++)
                for (int sh = 0; sh < 2; sh++) {
                    printf("add_imm %d %d %d %d %08x\n", rd, rn, imms[k], sh,
                           enc_add_imm(rd, rn, imms[k], sh));
                    printf("sub_imm %d %d %d %d %08x\n", rd, rn, imms[k], sh,
                           enc_sub_imm(rd, rn, imms[k], sh));
                }
    const int offs[] = {0, 8, 16, 248, 4096, 32760};
    for (int rt = 0; rt < 32; rt += 6)
        for (unsigned k = 0; k < sizeof(offs) / sizeof(*offs); k++) {
            printf("ldr_x %d 19 %d %08x\n", rt, offs[k],
                   enc_ldr_x(rt, 19, offs[k]));
            printf("str_x %d 19 %d %08x\n", rt, offs[k],
                   enc_str_x(rt, 19, offs[k]));
            printf("ldr_q %d 19 %d %08x\n", rt, offs[k] & ~15,
                   enc_ldr_q(rt, 19, offs[k] & ~15));
            printf("str_q %d 19 %d %08x\n", rt, offs[k] & ~15,
                   enc_str_q(rt, 19, offs[k] & ~15));
        }
    const int soffs[] = {-256, -8, 0, 8, 255};
    for (int rt = 0; rt < 32; rt += 13)
        for (unsigned k = 0; k < sizeof(soffs) / sizeof(*soffs); k++) {
            printf("ldur_x %d 20 %d %08x\n", rt, soffs[k],
                   enc_ldur_x(rt, 20, soffs[k]));
            printf("stur_x %d 20 %d %08x\n", rt, soffs[k],
                   enc_stur_x(rt, 20, soffs[k]));
        }
    const int poffs[] = {-512, -16, 0, 16, 504};
    for (int rt = 0; rt < 30; rt += 10)
        for (unsigned k = 0; k < sizeof(poffs) / sizeof(*poffs); k++)
            printf("ldp_x %d %d 31 %d %08x\n", rt, rt + 1, poffs[k],
                   enc_ldp_x(rt, rt + 1, 31, poffs[k]));
    const int64_t boffs[] = {-100000, -2, -1, 0, 1, 2, 100000, 33554431, -33554432};
    for (unsigned k = 0; k < sizeof(boffs) / sizeof(*boffs); k++) {
        printf("b %lld %08x\n", (long long)boffs[k], enc_b(boffs[k]));
        for (int cond = 0; cond < 16; cond += 3)
            printf("bcond %d %lld %08x\n", cond, (long long)boffs[k],
                   enc_bcond(cond, boffs[k]));
        for (int rt = 0; rt < 32; rt += 15)
            for (int nz = 0; nz < 2; nz++)
                for (int sf = 0; sf < 2; sf++)
                    printf("cbz %d %d %d %lld %08x\n", rt, nz, sf,
                           (long long)boffs[k], enc_cbz(rt, nz, sf, boffs[k]));
        const int bits[] = {0, 5, 31, 32, 63};
        for (unsigned b = 0; b < sizeof(bits) / sizeof(*bits); b++)
            for (int nz = 0; nz < 2; nz++)
                printf("tbz 9 %d %d %lld %08x\n", bits[b], nz,
                       (long long)boffs[k], enc_tbz(9, bits[b], nz, boffs[k]));
    }
    for (int rt = 0; rt < 32; rt++) {
        printf("mrs_nzcv %d %08x\n", rt, enc_mrs_nzcv(rt));
        printf("msr_nzcv %d %08x\n", rt, enc_msr_nzcv(rt));
        printf("pin_host %d %d\n", rt, pin_host(rt));
    }
    printf("pin_host -1 %d\n", pin_host(-1));
    printf("pin_host 31 %d\n", pin_host(31));
    const uint64_t vals[] = {0, 1, 0xFFFF, 0x10000, 0x123456789ABCDEF0ull,
                             0xFFFFFFFFFFFFFFFFull, 0xFFFF0000FFFF0000ull,
                             0x0000FFFF0000FFFFull, 0x8000000000000000ull,
                             0x00000000DEADBEEFull, 0x116400000ull};
    for (unsigned k = 0; k < sizeof(vals) / sizeof(*vals); k++)
        for (int rd = 0; rd < 32; rd += 17) {
            g_n = 0;
            emit_mov_imm64(rd, vals[k]);
            printf("mov_imm64 %d %llu", rd, (unsigned long long)vals[k]);
            for (int i = 0; i < g_n; i++) printf(" %08x", g_buf[i]);
            printf("\n");
        }
    const int64_t adds[] = {0, 1, -1, 4095, -4095, 4096, -4096,
                            0x123000, -0x123000, 0x1234567, -0x1234567,
                            (int64_t)0x116400000ll};
    for (unsigned k = 0; k < sizeof(adds) / sizeof(*adds); k++) {
        g_n = 0;
        emit_add_imm64(9, 20, adds[k]);
        printf("add_imm64 9 20 %lld", (long long)adds[k]);
        for (int i = 0; i < g_n; i++) printf(" %08x", g_buf[i]);
        printf("\n");
    }
    /* set_field sweep */
    for (int hi = 4; hi < 32; hi += 7)
        for (int lo = 0; lo < hi; lo += 5)
            printf("set_field %08x %d %d %d %08x\n", 0xDEADBEEFu, hi, lo, 0x2A,
                   set_field(0xDEADBEEFu, hi, lo, 0x2A));
}

/* Bench: identical workload to Rust emit-bench. Emits a synthetic
 * block stream: per iteration one mov_imm64, add_imm, ldr_x, str_x,
 * bcond into a ring buffer; checksum prevents DCE. */
static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void bench(void) {
    const int iters = 20000000;
    static uint32_t ring[1 << 16];
    uint64_t sum = 0;
    double t0 = now_s();
    for (int i = 0; i < iters; i++) {
        g_n = 0;
        emit_mov_imm64(9, 0x116400000ull + (uint64_t)i);
        ew(enc_add_imm(10, 20, i & 0xFFF, 0));
        ew(enc_ldr_x(11, 19, (i & 0x3F) * 8));
        ew(enc_str_x(11, 19, (i & 0x3F) * 8));
        ew(enc_bcond(1, -3));
        for (int j = 0; j < g_n; j++) {
            ring[(i * 8 + j) & 0xFFFF] = g_buf[j];
            sum += g_buf[j];
        }
    }
    double dt = now_s() - t0;
    printf("c bench: %d iters, %.3f s, %.1f Mblock/s, checksum %llu ring0 %08x\n",
           iters, dt, iters / dt / 1e6, (unsigned long long)sum, ring[0]);
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "bench") == 0) bench();
    else vectors();
    return 0;
}
