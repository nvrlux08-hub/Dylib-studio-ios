// NEON three-different (long/narrow, incl. "2" upper-half forms),
// by-element (S/D element forms the core implements), across-lanes.
// Thinly covered before: simd.s had one uaddl/umull/sqxtn + addv/umaxv
// + fmla/mul by-element. march armv8.2-a+aes (pmull).
    .text
    .globl _start
_start:
    mov x19, x0
    // ---- three-different long ----
    mov x21, #1
    movi v0.16b, #246          // -10 signed byte
    movi v1.16b, #3
    saddl v2.8h, v0.8b, v1.8b  // -7
    smov w0, v2.h[0]
    cmp w0, #-7
    b.ne fail
    smov w0, v2.h[7]
    cmp w0, #-7
    b.ne fail
    mov x21, #2
    movi v0.16b, #200
    movi v1.16b, #100
    uaddl2 v2.8h, v0.16b, v1.16b // upper bytes: 300
    umov w0, v2.h[3]
    cmp w0, #300
    b.ne fail
    mov x21, #3
    movi v0.8h, #5
    movi v1.8h, #9
    ssubl v2.4s, v0.4h, v1.4h  // -4
    umov w0, v2.s[2]
    cmp w0, #-4
    b.ne fail
    usubl2 v2.4s, v0.8h, v1.8h // 5-9 unsigned 32-bit
    umov w0, v2.s[0]
    ldr w1, =0xfffffffc
    cmp w0, w1
    b.ne fail
    mov x21, #4
    // smlal/umlal2 accumulate (dest preload)
    movi v2.8h, #100
    movi v0.16b, #6
    movi v1.16b, #7
    smlal v2.8h, v0.8b, v1.8b  // 100+42
    umov w0, v2.h[5]
    cmp w0, #142
    b.ne fail
    movi v2.4s, #100
    movi v0.8h, #6
    movi v1.8h, #7
    umlal2 v2.4s, v0.8h, v1.8h // upper h lanes
    umov w0, v2.s[3]
    cmp w0, #142
    b.ne fail
    mov x21, #5
    mov x0, #100
    dup v2.2d, x0
    movi v0.4s, #6
    movi v1.4s, #7
    smlsl v2.2d, v0.2s, v1.2s  // 100-42
    umov x0, v2.d[1]
    cmp x0, #58
    b.ne fail
    movi v2.8h, #100
    movi v0.16b, #6
    movi v1.16b, #7
    umlsl2 v2.8h, v0.16b, v1.16b
    umov w0, v2.h[0]
    cmp w0, #58
    b.ne fail
    mov x21, #6
    movi v0.8h, #6
    neg v0.8h, v0.8h           // -6
    movi v1.8h, #7
    smull v2.4s, v0.4h, v1.4h  // -42
    umov w0, v2.s[1]
    cmp w0, #-42
    b.ne fail
    movi v0.8h, #200
    movi v1.8h, #3
    umull2 v2.4s, v0.8h, v1.8h // 600
    umov w0, v2.s[2]
    cmp w0, #600
    b.ne fail
    mov w0, #1000
    dup v0.4s, w0
    movi v1.4s, #3
    umull v2.2d, v0.2s, v1.2s  // 3000 (low s lanes)
    umov x0, v2.d[0]
    cmp x0, #3000
    b.ne fail
    mov x21, #7
    // ---- three-different narrow ----
    mov w0, #0x1200
    dup v0.8h, w0
    mov w0, #0x3400
    dup v1.8h, w0
    addhn v2.8b, v0.8h, v1.8h // (0x4600)>>8 = 0x46
    umov w0, v2.b[4]
    cmp w0, #0x46
    b.ne fail
    movi v2.16b, #0x5a
    addhn2 v2.16b, v0.8h, v1.8h // upper half written, lower kept
    umov w0, v2.b[8]
    cmp w0, #0x46
    b.ne fail
    umov w0, v2.b[0]
    cmp w0, #0x5a
    b.ne fail
    mov x21, #8
    mov w0, #0x3480
    dup v1.8h, w0
    raddhn v2.8b, v0.8h, v1.8h // (0x4680+0x80)>>8 = 0x47
    umov w0, v2.b[0]
    cmp w0, #0x47
    b.ne fail
    mov w0, #0x120000
    dup v0.4s, w0
    mov w0, #0x340000
    dup v1.4s, w0
    subhn v2.4h, v0.4s, v1.4s  // (0x120000-0x340000)>>16 = 0xffe...e2? low16 of -0x22 = 0xffde
    umov w0, v2.h[1]
    mov w1, #0xffde
    cmp w0, w1
    b.ne fail
    mov x21, #9
    // rsubhn2: dest upper s lanes from d lanes, rounding
    mov x0, #0x100000000
    dup v0.2d, x0              // 1<<32
    mov x0, #0x80000000
    dup v1.2d, x0              // 1<<31
    movi v2.4s, #0x77
    rsubhn2 v2.4s, v0.2d, v1.2d // ((1<<32)-(1<<31)+(1<<31))>>32 = 1
    umov w0, v2.s[3]
    cmp w0, #1
    b.ne fail
    umov w0, v2.s[0]           // lower half preserved
    cmp w0, #0x77
    b.ne fail
    mov x21, #10
    // ---- pmull / pmull2 (polynomial) ----
    mov x0, #0xb               // x^3+x+1
    fmov d0, x0
    mov x0, #0x5               // x^2+1
    fmov d1, x0
    pmull v2.1q, v0.1d, v1.1d  // x^5+x^2+x+1 = 0x27
    umov x0, v2.d[0]
    cmp x0, #0x27
    b.ne fail
    umov x0, v2.d[1]
    cmp x0, #0
    b.ne fail
    // upper d lanes distinct: v0.d[1]=0xb, v1.d[1]=0x5 via ins
    mov x0, #0xb
    ins v0.d[1], x0
    mov x0, #0x5
    ins v1.d[1], x0
    mov x0, #0x3
    fmov d0, x0                // low lane now x+1 (clears upper? no:
                               // fmov d zeroes bits 127:64 of v0)
    mov x0, #0xb
    ins v0.d[1], x0
    pmull2 v2.1q, v0.2d, v1.2d // upper: 0x27 again
    umov x0, v2.d[0]
    cmp x0, #0x27
    b.ne fail
    mov x21, #11
    // ---- sqdmlal/sqdmlsl/sqdmull (+2 forms) ----
    movi v2.4s, #10
    movi v0.8h, #3
    movi v1.8h, #4
    sqdmlal v2.4s, v0.4h, v1.4h // 10 + 2*12
    umov w0, v2.s[2]
    cmp w0, #34
    b.ne fail
    mov x0, #10
    dup v2.2d, x0
    movi v0.4s, #3
    movi v1.4s, #4
    sqdmlal2 v2.2d, v0.4s, v1.4s
    umov x0, v2.d[1]
    cmp x0, #34
    b.ne fail
    movi v2.4s, #10
    movi v0.8h, #3
    movi v1.8h, #4
    sqdmlsl v2.4s, v0.4h, v1.4h // 10 - 24
    umov w0, v2.s[0]
    cmp w0, #-14
    b.ne fail
    sqdmull v2.4s, v0.4h, v1.4h // 24
    umov w0, v2.s[3]
    cmp w0, #24
    b.ne fail
    movi v0.4s, #3
    movi v1.4s, #4
    sqdmull2 v2.2d, v0.4s, v1.4s
    umov x0, v2.d[0]
    cmp x0, #24
    b.ne fail
    mov x21, #12
    // sqdmull saturating: (-32768)*(-32768)*2 = 2^31 -> clamp, QC set
    mov w0, #-32768
    dup v0.8h, w0
    dup v1.8h, w0
    sqdmull v2.4s, v0.4h, v1.4h
    umov w0, v2.s[0]
    ldr w1, =0x7fffffff
    cmp w0, w1
    b.ne fail
    // ---- by-element S/D ----
    mov x21, #13
    movi v2.4s, #100
    movi v0.4s, #6
    movi v1.4s, #9
    mov w0, #7
    ins v1.s[1], w0            // element 1 = 7, others 9
    mla v2.4s, v0.4s, v1.s[1]  // 100+42 all lanes
    umov w0, v2.s[3]
    cmp w0, #142
    b.ne fail
    mls v2.4s, v0.4s, v1.s[1]  // 142-42=100 (by-elem opcode 4, B3)
    umov w0, v2.s[0]
    cmp w0, #100
    b.ne fail
    mul v2.4s, v0.4s, v1.s[2]  // 6*9 (element 2)
    umov w0, v2.s[1]
    cmp w0, #54
    b.ne fail
    mov x21, #14
    fmov v0.4s, #2.0
    fmov v1.4s, #9.0
    fmov s3, #3.0
    ins v1.s[1], v3.s[0]
    fmov v2.4s, #0.5
    fmla v2.4s, v0.4s, v1.s[1] // 0.5+6 = 6.5
    umov w0, v2.s[2]
    ldr w1, =0x40d00000
    cmp w0, w1
    b.ne fail
    fmov v2.2d, #8.0
    fmov v0.2d, #2.0
    fmov v1.2d, #9.0
    fmov d3, #3.0
    ins v1.d[1], v3.d[0]
    fmls v2.2d, v0.2d, v1.d[1] // 8-6 = 2
    umov x0, v2.d[0]
    ldr x1, =0x4000000000000000
    cmp x0, x1
    b.ne fail
    fmov v0.4s, #2.0
    fmov v1.4s, #3.0
    fmul v2.4s, v0.4s, v1.s[0] // 6
    umov w0, v2.s[3]
    ldr w1, =0x40c00000
    cmp w0, w1
    b.ne fail
    mov x21, #15
    // fmulx by-element: inf * 0 -> 2.0 (special), normal lane 2*3=6
    // B6 regression: INS (element) src lane 0 must not corrupt the
    // other dest lane (decoder used to classify it as DUP element).
    fmov v0.2d, #1.5
    fmov d3, #2.25
    ins v0.d[1], v3.d[0]
    umov x0, v0.d[0]
    ldr x1, =0x3ff8000000000000 // 1.5 preserved
    cmp x0, x1
    b.ne fail
    umov x0, v0.d[1]
    ldr x1, =0x4002000000000000 // 2.25 inserted
    cmp x0, x1
    b.ne fail
    movi v0.4s, #9
    fmov s3, #3.0
    ins v0.s[2], v3.s[0]
    umov w0, v0.s[0]
    cmp w0, #9
    b.ne fail
    umov w0, v0.s[2]
    ldr w1, =0x40400000
    cmp w0, w1
    b.ne fail
    // vectors for fmulx loaded from memory (inf/zero lanes)
    add x1, x19, #512
    ldr x0, =0x7ff0000000000000
    str x0, [x1]
    ldr x0, =0x4000000000000000
    str x0, [x1, #8]
    str xzr, [x1, #16]
    ldr x0, =0x4008000000000000
    str x0, [x1, #24]
    ld1 {v0.2d}, [x1]
    add x1, x1, #16
    ld1 {v1.2d}, [x1]
    fmulx v2.2d, v0.2d, v1.d[0]
    mov x21, #151
    umov x0, v2.d[0]
    ldr x1, =0x4000000000000000 // 2.0
    cmp x0, x1
    b.ne fail
    mov x21, #152
    umov x0, v2.d[1]           // 2.0 * 0.0 = 0.0
    cmp x0, #0
    b.ne fail
    mov x21, #16
    // smlal/smlsl by-element S -> D (opcodes 2/6).
    mov x0, #10
    dup v2.2d, x0
    movi v0.4s, #3
    movi v1.4s, #9
    mov w0, #4
    ins v1.s[1], w0
    smlal v2.2d, v0.2s, v1.s[1] // 10+3*4
    umov x0, v2.d[1]
    cmp x0, #22
    b.ne fail
    mov x0, #10
    dup v2.2d, x0
    smlsl v2.2d, v0.2s, v1.s[1] // 10-12
    umov x0, v2.d[0]
    cmp x0, #-2
    b.ne fail
    // sqdmlal/sqdmlsl/sqdmull/smull by-element (opcodes 3/7/11/10, B3)
    mov x0, #10
    dup v2.2d, x0
    sqdmlal v2.2d, v0.2s, v1.s[1] // 10+2*3*4=34
    umov x0, v2.d[0]
    cmp x0, #34
    b.ne fail
    mov x0, #10
    dup v2.2d, x0
    sqdmlsl v2.2d, v0.2s, v1.s[1] // 10-24=-14
    umov x0, v2.d[1]
    cmp x0, #-14
    b.ne fail
    sqdmull v2.2d, v0.2s, v1.s[1] // 2*3*4=24
    umov x0, v2.d[0]
    cmp x0, #24
    b.ne fail
    smull v2.2d, v0.2s, v1.s[1]   // 12
    umov x0, v2.d[1]
    cmp x0, #12
    b.ne fail
    umull v2.2d, v0.2s, v1.s[1]
    umov x0, v2.d[0]
    cmp x0, #12
    b.ne fail
    mov x21, #17
    // sqdmulh / sqrdmulh by-element S
    ldr w0, =0x40000000
    dup v0.4s, w0
    dup v1.4s, w0
    sqdmulh v2.4s, v0.4s, v1.s[2] // (2*2^60)>>32 = 2^29
    umov w0, v2.s[0]
    ldr w1, =0x20000000
    cmp w0, w1
    b.ne fail
    sqrdmulh v2.4s, v0.4s, v1.s[2] // rounding bit 2^31: same here
    umov w0, v2.s[3]
    cmp w0, w1
    b.ne fail
    // ---- across lanes ----
    mov x21, #18
    // bytes 1..16 in scratch+0x1000
    add x1, x19, #0x1000
    ldr x0, =0x0807060504030201
    str x0, [x1]
    ldr x0, =0x100f0e0d0c0b0a09
    str x0, [x1, #8]
    ld1 {v0.16b}, [x1]
    addv b2, v0.16b            // 136
    umov w0, v2.b[0]
    cmp w0, #136
    b.ne fail
    umov w0, v2.b[1]           // rest of dest zeroed
    cmp w0, #0
    b.ne fail
    addv h2, v0.8h             // pairs: 0x0201+0x0403+... = 0x2a08? sum
                               // computed: (513+1027+1541+2055)+(2569+3083
                               // +3597+4111)=5136+13360=18496
    umov w0, v2.h[0]
    mov w1, #18496
    cmp w0, w1
    b.ne fail
    movi v0.4s, #10
    mov w0, #1
    ins v0.s[0], w0
    mov w0, #2
    ins v0.s[1], w0
    mov w0, #3
    ins v0.s[2], w0
    mov w0, #4
    ins v0.s[3], w0
    addv s2, v0.4s             // 10
    umov w0, v2.s[0]
    cmp w0, #10
    b.ne fail
    mov x21, #19
    movi v0.16b, #5
    mov w0, #-9
    ins v0.b[3], w0
    mov w0, #200
    ins v0.b[7], w0            // -56 signed, 200 unsigned
    smaxv b2, v0.16b           // 5
    umov w0, v2.b[0]
    cmp w0, #5
    b.ne fail
    sminv b2, v0.16b           // -56 (0xc8) signed min (B1)
    umov w0, v2.b[0]
    cmp w0, #200
    b.ne fail
    uminv b2, v0.16b           // 5 unsigned min
    umov w0, v2.b[0]
    cmp w0, #5
    b.ne fail
    umaxv b2, v0.16b           // 247 (-9 unsigned)
    umov w0, v2.b[0]
    cmp w0, #247
    b.ne fail
    mov x21, #20
    movi v0.8h, #100
    mov w0, #-500
    ins v0.h[2], w0
    smaxv h2, v0.8h
    umov w0, v2.h[0]
    cmp w0, #100
    b.ne fail
    movi v0.4s, #7
    ldr w0, =123456
    ins v0.s[1], w0
    umaxv s2, v0.4s
    umov w0, v2.s[0]
    ldr w1, =123456
    cmp w0, w1
    b.ne fail
    mov x21, #21
    // saddlv/uaddlv widening sums
    movi v0.16b, #10
    mov w0, #-30
    ins v0.b[0], w0            // 15*10-30 = 120
    saddlv h2, v0.16b
    umov w0, v2.h[0]
    cmp w0, #120
    b.ne fail
    mov w0, #1000
    dup v0.8h, w0
    uaddlv s2, v0.8h           // 8000
    umov w0, v2.s[0]
    mov w1, #8000
    cmp w0, w1
    b.ne fail
    ldr w0, =100000
    dup v0.4s, w0
    saddlv d2, v0.4s           // 400000
    umov x0, v2.d[0]
    ldr x1, =400000
    cmp x0, x1
    b.ne fail
    mov x21, #22
    // fmaxv/fminv + scalar pairwise
    // vector from memory (exact lane values)
    add x1, x19, #512
    ldr w0, =0x3fc00000
    str w0, [x1]
    ldr w0, =0xc0200000
    str w0, [x1, #4]
    ldr w0, =0x40e00000
    str w0, [x1, #8]
    ldr w0, =0x3fc00000
    str w0, [x1, #12]
    ld1 {v0.4s}, [x1]
    fmaxv s2, v0.4s            // 7
    umov w0, v2.s[0]
    ldr w1, =0x40e00000
    cmp w0, w1
    b.ne fail
    fminv s2, v0.4s            // -2.5 (B1)
    umov w0, v2.s[0]
    ldr w1, =0xc0200000
    cmp w0, w1
    b.ne fail
    fmaxnmv s2, v0.4s          // 7
    umov w0, v2.s[0]
    ldr w1, =0x40e00000
    cmp w0, w1
    b.ne fail
    fminnmv s2, v0.4s          // -2.5
    umov w0, v2.s[0]
    ldr w1, =0xc0200000
    cmp w0, w1
    b.ne fail
    add x1, x19, #512
    mov x0, #30
    str x0, [x1]
    mov x0, #12
    str x0, [x1, #8]
    ld1 {v0.2d}, [x1]
    addp d2, v0.2d             // 42
    umov x0, v2.d[0]
    cmp x0, #42
    b.ne fail
    // faddp/fmaxp/fminp D forms + fminp S below (B1)
    add x1, x19, #512
    ldr x0, =0x3ff8000000000000
    str x0, [x1]
    ldr x0, =0x4004000000000000
    str x0, [x1, #8]
    ld1 {v0.2d}, [x1]
    faddp d2, v0.2d            // 4.0
    umov x0, v2.d[0]
    ldr x1, =0x4010000000000000
    cmp x0, x1
    b.ne fail
    fmaxp d2, v0.2d            // 2.5
    umov x0, v2.d[0]
    ldr x1, =0x4004000000000000
    cmp x0, x1
    b.ne fail
    fminp d2, v0.2d            // 1.5
    umov x0, v2.d[0]
    ldr x1, =0x3ff8000000000000
    cmp x0, x1
    b.ne fail
    add x1, x19, #512
    ldr w0, =0x3fc00000
    str w0, [x1]
    ldr w0, =0x40200000
    str w0, [x1, #4]
    ld1 {v0.2s}, [x1]
    faddp s2, v0.2s            // 4.0
    umov w0, v2.s[0]
    ldr w1, =0x40800000
    cmp w0, w1
    b.ne fail
    fmaxp s2, v0.2s            // 2.5
    umov w0, v2.s[0]
    ldr w1, =0x40200000
    cmp w0, w1
    b.ne fail
    fminp s2, v0.2s            // 1.5
    umov w0, v2.s[0]
    ldr w1, =0x3fc00000
    cmp w0, w1
    b.ne fail
    mov x21, #23
    // ORR/BIC modified-imm Q=0: upper half zeroed, low lanes RMW
    movi v0.16b, #0xff
    orr v0.2s, #0x0f
    umov w0, v0.s[0]
    ldr w1, =0xffffffff
    cmp w0, w1
    b.ne fail
    umov x0, v0.d[1]
    cmp x0, #0
    b.ne fail
    movi v0.16b, #0xff
    bic v0.2s, #0x0f
    umov w0, v0.s[1]
    ldr w1, =0xfffffff0
    cmp w0, w1
    b.ne fail
    umov x0, v0.d[1]
    cmp x0, #0
    b.ne fail
    mov x21, #24
    // ADDW/SUBW/ABDL/ABAL three-different (B4)
    movi v0.4s, #100
    movi v1.8h, #7
    saddw v2.4s, v0.4s, v1.4h  // 107
    umov w0, v2.s[2]
    cmp w0, #107
    b.ne fail
    uaddw2 v2.4s, v0.4s, v1.8h // 107 (upper h)
    umov w0, v2.s[0]
    cmp w0, #107
    b.ne fail
    ssubw v2.4s, v0.4s, v1.4h  // 93
    umov w0, v2.s[1]
    cmp w0, #93
    b.ne fail
    usubw2 v2.4s, v0.4s, v1.8h
    umov w0, v2.s[3]
    cmp w0, #93
    b.ne fail
    movi v0.16b, #246          // -10
    movi v1.16b, #3
    sabdl v2.8h, v0.8b, v1.8b  // |-10-3|=13
    umov w0, v2.h[4]
    cmp w0, #13
    b.ne fail
    uabdl2 v2.8h, v0.16b, v1.16b // |246-3|=243
    umov w0, v2.h[0]
    cmp w0, #243
    b.ne fail
    movi v2.8h, #100
    sabal v2.8h, v0.8b, v1.8b  // 100+13
    umov w0, v2.h[7]
    cmp w0, #113
    b.ne fail
    movi v2.8h, #100
    uabal2 v2.8h, v0.16b, v1.16b // 100+243
    umov w0, v2.h[1]
    cmp w0, #343
    b.ne fail
    // dump final vectors to scratch for memory comparison
    add x1, x19, #0x800
    st1 {v0.16b, v1.16b, v2.16b, v3.16b}, [x1]
    mov x0, #0
    b exit
fail:
    mov x0, x21
exit:
    str x0, [x19]
    str xzr, [x19, #8]
    mov x8, #9999
    svc #0
    ldr x0, [x19]
    ret
