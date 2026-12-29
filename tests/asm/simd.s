// AdvSIMD common: mod-imm, three-same, shifts, copy/permute, two-misc,
// three-diff, across, FP vector, structure ld/st, by-element.
    .text
    .globl _start
_start:
    mov x19, x0
    mov x21, #1
    movi v0.16b, #0x5a
    umov w0, v0.b[3]
    cmp w0, #0x5a
    b.ne fail
    umov w0, v0.b[15]
    cmp w0, #0x5a
    b.ne fail
    mov x21, #2
    movi v0.4s, #0x11
    movi v1.4s, #0x22
    add v2.4s, v0.4s, v1.4s
    umov w0, v2.s[2]
    cmp w0, #0x33
    b.ne fail
    sub v2.4s, v1.4s, v0.4s
    umov w0, v2.s[0]
    cmp w0, #0x11
    b.ne fail
    mov x21, #3
    movi v0.8h, #3
    movi v1.8h, #4
    mul v2.8h, v0.8h, v1.8h
    umov w0, v2.h[5]
    cmp w0, #12
    b.ne fail
    mla v2.8h, v0.8h, v1.8h    // 12 + 12
    umov w0, v2.h[0]
    cmp w0, #24
    b.ne fail
    mov x21, #4
    // logical + shift imm
    movi v0.4s, #0xff
    shl v0.4s, v0.4s, #8       // 0xff00
    umov w0, v0.s[1]
    mov w1, #0xff00
    cmp w0, w1
    b.ne fail
    ushr v0.4s, v0.4s, #4      // 0x0ff0
    umov w0, v0.s[0]
    mov w1, #0x0ff0
    cmp w0, w1
    b.ne fail
    mov x21, #5
    // dup/ins/umov/smov/ext
    mov w0, #0x77
    dup v0.16b, w0
    mov w0, #0x42
    ins v0.b[3], w0
    umov w1, v0.b[3]
    cmp w1, #0x42
    b.ne fail
    umov w1, v0.b[4]
    cmp w1, #0x77
    b.ne fail
    movi v1.16b, #0x80
    smov w1, v1.b[0]
    ldr w2, =0xffffff80
    cmp w1, w2
    b.ne fail
    movi v0.16b, #0x11
    movi v1.16b, #0x22
    ext v2.16b, v0.16b, v1.16b, #14
    umov w0, v2.b[0]            // v0[14]
    cmp w0, #0x11
    b.ne fail
    umov w0, v2.b[2]            // v1[0]
    cmp w0, #0x22
    b.ne fail
    mov x21, #6
    // zip/uzp/trn
    movi v0.4s, #1
    movi v1.4s, #2
    zip1 v2.4s, v0.4s, v1.4s   // 1,2,1,2
    umov w0, v2.s[1]
    cmp w0, #2
    b.ne fail
    umov w0, v2.s[2]
    cmp w0, #1
    b.ne fail
    uzp1 v2.4s, v0.4s, v1.4s   // 1,1,2,2
    umov w0, v2.s[2]
    cmp w0, #2
    b.ne fail
    trn1 v2.4s, v0.4s, v1.4s   // 1,2,1,2
    umov w0, v2.s[3]
    cmp w0, #2
    b.ne fail
    mov x21, #7
    // compare + abs/neg/cnt/clz/rev
    movi v0.16b, #5
    movi v1.16b, #3
    cmgt v2.16b, v0.16b, v1.16b
    umov w0, v2.b[0]
    cmp w0, #0xff
    b.ne fail
    cmeq v2.16b, v0.16b, v1.16b
    umov w0, v2.b[0]
    cmp w0, #0
    b.ne fail
    movi v0.4s, #0
    mov w0, #-9
    ins v0.s[0], w0
    abs v1.4s, v0.4s
    umov w0, v1.s[0]
    cmp w0, #9
    b.ne fail
    neg v1.4s, v1.4s
    umov w0, v1.s[0]
    mov w1, #-9
    cmp w0, w1
    b.ne fail
    movi v0.16b, #0x0f
    cnt v1.16b, v0.16b
    umov w0, v1.b[0]
    cmp w0, #4
    b.ne fail
    not v1.16b, v0.16b
    umov w0, v1.b[0]
    cmp w0, #0xf0
    b.ne fail
    mov x21, #8
    // widening three-diff + narrowing
    movi v0.8b, #200
    movi v1.8b, #100
    uaddl v2.8h, v0.8b, v1.8b  // 300
    umov w0, v2.h[0]
    cmp w0, #300
    b.ne fail
    umull v2.8h, v0.8b, v1.8b  // 20000
    umov w0, v2.h[7]
    mov w1, #20000
    cmp w0, w1
    b.ne fail
    movi v0.8h, #0xff
    shl v0.8h, v0.8h, #4       // 0x0ff0
    sqxtn v1.8b, v0.8h         // saturate to 127
    umov w0, v1.b[0]
    cmp w0, #127
    b.ne fail
    xtn v1.8b, v0.8h           // truncate 0xf0
    umov w0, v1.b[0]
    cmp w0, #0xf0
    b.ne fail
    mov x21, #9
    // across lanes
    movi v0.16b, #3
    addv b1, v0.16b            // 48
    umov w0, v1.b[0]
    cmp w0, #48
    b.ne fail
    movi v0.16b, #7
    mov w0, #200
    ins v0.b[5], w0
    umaxv b1, v0.16b
    umov w0, v1.b[0]
    cmp w0, #200
    b.ne fail
    mov x21, #10
    // FP vector
    fmov v0.4s, #1.5
    fmov v1.4s, #2.0
    fadd v2.4s, v0.4s, v1.4s   // 3.5
    umov w0, v2.s[3]
    ldr w1, =0x40600000
    cmp w0, w1
    b.ne fail
    fmul v2.4s, v0.4s, v1.4s   // 3.0
    umov w0, v2.s[0]
    ldr w1, =0x40400000
    cmp w0, w1
    b.ne fail
    fcmeq v2.4s, v0.4s, v0.4s
    umov w0, v2.s[0]
    mov w1, #-1
    cmp w0, w1
    b.ne fail
    mov x21, #11
    // fcvt vector + scvtf
    movi v0.4s, #3
    scvtf v1.4s, v0.4s         // 3.0f
    umov w0, v1.s[0]
    ldr w1, =0x40400000
    cmp w0, w1
    b.ne fail
    fmov v0.4s, #2.75
    fcvtzs v1.4s, v0.4s        // 2
    umov w0, v1.s[0]
    cmp w0, #2
    b.ne fail
    mov x21, #12
    // structure ld/st: st1/ld1 multi, ld2 deinterleave, ld1r, lane
    add x1, x19, #512
    movi v0.16b, #0xaa
    movi v1.16b, #0xbb
    st1 {v0.16b, v1.16b}, [x1]
    movi v2.16b, #0
    movi v3.16b, #0
    ld1 {v2.16b, v3.16b}, [x1]
    umov w0, v3.b[15]
    cmp w0, #0xbb
    b.ne fail
    // ld2: bytes alternate into v2/v3
    add x1, x19, #544
    mov w0, #0x0201
    strh w0, [x1]
    mov w0, #0x0403
    strh w0, [x1, #2]
    ld2 {v2.16b, v3.16b}, [x1]
    umov w0, v2.b[0]            // 1
    cmp w0, #1
    b.ne fail
    umov w0, v3.b[0]            // 2
    cmp w0, #2
    b.ne fail
    umov w0, v2.b[1]            // 3
    cmp w0, #3
    b.ne fail
    // ld1r replicate
    add x1, x19, #576
    ldr w0, =0x12345678
    str w0, [x1]
    ld1r {v2.4s}, [x1]
    umov w0, v2.s[3]
    ldr w2, =0x12345678
    cmp w0, w2
    b.ne fail
    // single lane ld/st
    movi v2.16b, #0
    ld1 {v2.b}[5], [x1]
    umov w0, v2.b[5]
    cmp w0, #0x78
    b.ne fail
    add x1, x1, #16
    st1 {v2.b}[5], [x1]
    sub x1, x1, #16
    ldrb w0, [x1, #16]
    cmp w0, #0x78
    b.ne fail
    mov x21, #13
    // by-element fmla + mul
    fmov v0.4s, #2.0
    fmov v1.4s, #3.0
    fmov v2.4s, #0.5
    fmla v2.4s, v0.4s, v1.s[1] // 0.5 + 2*3 = 6.5
    umov w0, v2.s[0]
    ldr w1, =0x40d00000
    cmp w0, w1
    b.ne fail
    movi v0.4s, #6
    movi v1.4s, #7
    mul v2.4s, v0.4s, v1.s[2]
    umov w0, v2.s[3]
    cmp w0, #42
    b.ne fail
    mov x21, #14
    // mod-imm orr/bic/mvni/msl
    movi v0.4s, #0x0f
    orr v0.4s, #0xf0
    umov w0, v0.s[0]
    cmp w0, #0xff
    b.ne fail
    bic v0.4s, #0x0f
    umov w0, v0.s[0]
    cmp w0, #0xf0
    b.ne fail
    mvni v0.4s, #0x0f
    umov w0, v0.s[0]
    ldr w1, =0xfffffff0
    cmp w0, w1
    b.ne fail
    movi v0.4s, #0x5a, msl #8   // 0x5aff
    umov w0, v0.s[0]
    mov w1, #0x5aff
    cmp w0, w1
    b.ne fail
    mov x21, #15
    // saturating + shift-by-register + pairwise
    movi v0.16b, #200
    movi v1.16b, #100
    uqadd v2.16b, v0.16b, v1.16b
    umov w0, v2.b[0]
    cmp w0, #255
    b.ne fail
    movi v0.4s, #1
    movi v1.4s, #3
    sshl v2.4s, v0.4s, v1.4s   // 1<<3
    umov w0, v2.s[0]
    cmp w0, #8
    b.ne fail
    movi v0.4s, #1
    movi v1.4s, #2
    addp v2.4s, v0.4s, v1.4s   // 2,2,4,4
    umov w0, v2.s[0]
    cmp w0, #2
    b.ne fail
    umov w0, v2.s[2]
    cmp w0, #4
    b.ne fail
    mov x21, #16
    // scalar SIMD
    mov x0, #-5
    fmov d0, x0
    abs d1, d0
    fmov x0, d1
    cmp x0, #5
    b.ne fail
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
