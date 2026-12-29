// Scalar SIMD completion (Phase 3): saturating B/H/S three-same,
// SQDMULH/SQRDMULH scalar, SUQADD/SQABS/SQNEG scalar, scalar FP
// two-misc + FABD/FRECPS/FRSQRTS + FP16 scalar three-same.
    .text
    .globl _start
_start:
    mov x19, x0
    // check 1: SQADD/UQADD/SQSUB/UQSUB scalar saturation
    mov x21, #1
    mov w1, #100
    dup v1.16b, w1
    mov w1, #50
    dup v2.16b, w1
    sqadd b0, b1, b2          // 127 saturate
    umov w0, v0.b[0]
    cmp w0, #127
    b.ne fail
    uqadd b0, b1, b2          // 150
    umov w0, v0.b[0]
    cmp w0, #150
    b.ne fail
    sqsub b0, b2, b1          // -50
    smov w0, v0.b[0]
    cmp w0, #-50
    b.ne fail
    uqsub b0, b2, b1          // 0 saturate
    umov w0, v0.b[0]
    cbnz w0, fail
    ldr w1, =30000
    dup v1.8h, w1
    dup v2.8h, w1
    sqadd h0, h1, h2          // 32767
    umov w0, v0.h[0]
    ldr w2, =32767
    cmp w0, w2
    b.ne fail
    // check 2: SQSHL/UQSHL/SQRSHL scalar
    mov x21, #2
    mov w1, #16
    dup v1.4s, w1
    mov w1, #2
    dup v2.4s, w1
    sqshl s0, s1, s2          // 64
    umov w0, v0.s[0]
    cmp w0, #64
    b.ne fail
    mov w1, #-1
    dup v2.4s, w1
    sqrshl s0, s1, s2         // (16+1)>>1 = 8
    umov w0, v0.s[0]
    cmp w0, #8
    b.ne fail
    ldr w1, =0x40000000
    dup v1.4s, w1
    mov w1, #2
    dup v2.4s, w1
    uqshl s0, s1, s2          // saturate 0xffffffff
    umov w0, v0.s[0]
    cmn w0, #1
    b.ne fail
    // check 3: SQDMULH/SQRDMULH scalar H/S
    mov x21, #3
    ldr w1, =16384
    dup v1.8h, w1
    dup v2.8h, w1
    sqdmulh h0, h1, h2        // 2*16384^2>>16 = 8192
    umov w0, v0.h[0]
    ldr w2, =8192
    cmp w0, w2
    b.ne fail
    dup v1.4s, w1
    dup v2.4s, w1
    sqrdmulh s0, s1, s2       // (2*16384^2 + 2^31)>>32 = 0
    umov w0, v0.s[0]
    cbnz w0, fail
    // check 4: SUQADD/USQADD/SQABS/SQNEG scalar
    mov x21, #4
    mov w1, #-100
    dup v0.16b, w1
    mov w1, #50
    dup v1.16b, w1
    suqadd b0, b1             // -100 + 50u = -50
    smov w0, v0.b[0]
    cmp w0, #-50
    b.ne fail
    mov w1, #200
    dup v0.16b, w1
    mov w1, #-128
    dup v1.16b, w1
    usqadd b0, b1             // 200 + (-128) unsigned-sat = 72
    umov w0, v0.b[0]
    cmp w0, #72
    b.ne fail
    sqabs b0, b1              // |-128| saturate 127
    umov w0, v0.b[0]
    cmp w0, #127
    b.ne fail
    mov w1, #5
    dup v1.16b, w1
    sqneg b0, b1              // -5
    smov w0, v0.b[0]
    cmp w0, #-5
    b.ne fail
    // check 5: scalar FP two-misc + fabd/frecps
    mov x21, #5
    adr x1, fvals
    ldr s1, [x1]              // -1.5f
    fabs s0, s1
    umov w0, v0.s[0]
    ldr w2, =0x3fc00000
    cmp w0, w2
    b.ne fail
    fcmgt s0, s1, #0
    umov w0, v0.s[0]
    cbnz w0, fail
    fcmeq s0, s1, #0
    umov w0, v0.s[0]
    cbnz w0, fail
    ldr s1, [x1, #4]          // 2.5f
    fcvtns s0, s1             // 2 (ties to even)
    umov w0, v0.s[0]
    cmp w0, #2
    b.ne fail
    ldr s1, [x1, #8]          // 1.0f
    ldr s2, [x1, #12]         // 4.0f
    fabd s0, s1, s2           // 3.0
    umov w0, v0.s[0]
    ldr w2, =0x40400000
    cmp w0, w2
    b.ne fail
    frecps s0, s1, s2         // 2 - 1*4 = -2
    umov w0, v0.s[0]
    ldr w2, =0xc0000000
    cmp w0, w2
    b.ne fail
    frsqrts s0, s1, s2        // (3 - 4)/2 = -0.5
    umov w0, v0.s[0]
    ldr w2, =0xbf000000
    cmp w0, w2
    b.ne fail
    // check 6: FP16 scalar three-same
    mov x21, #6
    adr x1, hvals
    ldr h1, [x1]              // 1.5
    ldr h2, [x1, #2]          // 4.0
    fabd h0, h1, h2           // 2.5
    umov w0, v0.h[0]
    ldr w2, =0x4100
    cmp w0, w2
    b.ne fail
    fmulx h0, h1, h2          // 6.0
    umov w0, v0.h[0]
    ldr w2, =0x4600
    cmp w0, w2
    b.ne fail
    fcmeq h0, h1, h2
    umov w0, v0.h[0]
    cbnz w0, fail
    facge h0, h2, h1
    umov w0, v0.h[0]
    ldr w2, =0xffff
    cmp w0, w2
    b.ne fail
    frecps h0, h1, h2         // 2 - 6 = -4
    umov w0, v0.h[0]
    ldr w2, =0xc400
    cmp w0, w2
    b.ne fail
    add x1, x19, #0x800
    st1 {v0.16b, v1.16b, v2.16b}, [x1]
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
    .align 4
fvals: .float -1.5, 2.5, 1.0, 4.0
hvals: .hword 0x3e00, 0x4400
