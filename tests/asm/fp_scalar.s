// FP scalar: arith, compare, csel, convert, fma, min/max, sqrt, frint,
// fmov imm/reg/GP, half precision.
    .text
    .globl _start
_start:
    mov x19, x0
    mov x21, #1
    fmov d0, #1.5
    fmov d1, #2.25
    fadd d2, d0, d1             // 3.75
    fmov x0, d2
    ldr x1, =0x400e000000000000
    cmp x0, x1
    b.ne fail
    mov x21, #2
    fmul d2, d0, d1             // 3.375
    fmov x0, d2
    ldr x1, =0x400b000000000000
    cmp x0, x1
    b.ne fail
    fdiv d2, d1, d0             // 1.5
    fcmp d2, d0
    b.ne fail
    mov x21, #3
    fmov s0, #1.5
    fmov s1, #0.5
    fsub s2, s0, s1             // 1.0f
    fmov w0, s2
    ldr w1, =0x3f800000
    cmp w0, w1
    b.ne fail
    mov x21, #4
    // fcmp flags: 1.5 < 2.25 -> N=1,C=0,Z=0,V=0
    fmov d0, #1.5
    fmov d1, #2.25
    fcmp d0, d1
    b.ge fail
    b.mi 1f
    b fail
1:  fcmp d1, d0
    b.le fail
    fcmp d0, #0.0
    b.le fail
    mov x21, #5
    // NaN compare: unordered NZCV=0011
    ldr x0, =0x7ff8000000000000
    fmov d0, x0
    fmov d1, #1.0
    fcmp d0, d1
    mrs x0, nzcv
    ldr x1, =0x30000000
    cmp x0, x1
    b.ne fail
    mov x21, #6
    // fmaxnm/fminnm with NaN returns other operand; fmax propagates NaN
    fmaxnm d2, d0, d1
    fcmp d2, d1
    b.ne fail
    fminnm d2, d1, d0
    fcmp d2, d1
    b.ne fail
    fmax d2, d0, d1
    fcmp d2, d2
    b.eq fail
    mov x21, #7
    // converts
    mov x0, #-42
    scvtf d0, x0
    fcvtzs x1, d0
    cmp x1, #-42
    b.ne fail
    fmov d0, #2.75
    fcvtzs x1, d0               // 2
    cmp x1, #2
    b.ne fail
    fcvtns x1, d0               // 3
    cmp x1, #3
    b.ne fail
    fmov d0, #-2.5
    fcvtns x1, d0               // -2 (ties to even)
    cmp x1, #-2
    b.ne fail
    fcvtas x1, d0               // -3 (ties away)
    cmp x1, #-3
    b.ne fail
    mov x21, #8
    // saturation + NaN -> 0
    ldr x0, =0x7ff0000000000000 // +inf
    fmov d0, x0
    fcvtzs x1, d0
    ldr x2, =0x7fffffffffffffff
    cmp x1, x2
    b.ne fail
    ldr x0, =0x7ff8000000000000
    fmov d0, x0
    fcvtzu x1, d0
    cmp x1, #0
    b.ne fail
    mov x21, #9
    // fcvt s<->d, fsqrt, fabs, fneg
    fmov s0, #2.0
    fcvt d0, s0
    fsqrt d1, d0                // sqrt2
    fmul d1, d1, d1
    fmov d2, #2.0
    fsub d1, d1, d2
    fabs d1, d1
    fmov d2, #0.125            // tolerance
    fcmp d1, d2
    b.ge fail
    fmov d0, #-3.5
    fabs d0, d0
    fneg d0, d0
    fmov x0, d0
    ldr x1, =0xc00c000000000000
    cmp x0, x1
    b.ne fail
    mov x21, #10
    // fmadd: 1.5*2.25 + 0.5 = 3.875
    fmov d0, #1.5
    fmov d1, #2.25
    fmov d2, #0.5
    fmadd d3, d0, d1, d2
    fmov x0, d3
    ldr x1, =0x400f000000000000
    cmp x0, x1
    b.ne fail
    fmsub d3, d0, d1, d2        // -(1.5*2.25) + 0.5 = -2.875
    fmov x0, d3
    ldr x1, =0xc007000000000000
    cmp x0, x1
    b.ne fail
    fnmadd d3, d0, d1, d2       // -(1.5*2.25) - 0.5 = -3.875
    fmov x0, d3
    ldr x1, =0xc00f000000000000
    cmp x0, x1
    b.ne fail
    fnmsub d3, d0, d1, d2       // (1.5*2.25) - 0.5 = 2.875
    fmov x0, d3
    ldr x1, =0x4007000000000000
    cmp x0, x1
    b.ne fail
    mov x21, #11
    // frint
    fmov d0, #2.5
    frintn d1, d0               // 2
    fcvtzs x0, d1
    cmp x0, #2
    b.ne fail
    frinta d1, d0               // 3
    fcvtzs x0, d1
    cmp x0, #3
    b.ne fail
    fmov d0, #-2.5
    frintp d1, d0               // -2
    fcvtzs x0, d1
    cmp x0, #-2
    b.ne fail
    frintm d1, d0               // -3
    fcvtzs x0, d1
    cmp x0, #-3
    b.ne fail
    mov x21, #12
    // fcsel
    fmov d0, #1.0
    fmov d1, #2.0
    cmp xzr, xzr                // eq
    fcsel d2, d0, d1, eq
    fcmp d2, d0
    b.ne fail
    fcsel d2, d0, d1, ne
    fcmp d2, d1
    b.ne fail
    mov x21, #13
    // fixed-point convert: scvtf with fbits, fcvtzs with fbits
    mov x0, #24
    scvtf d0, x0, #4            // 24/16 = 1.5
    fmov d1, #1.5
    fcmp d0, d1
    b.ne fail
    fmov d0, #1.5
    fcvtzs x0, d0, #4           // 24
    cmp x0, #24
    b.ne fail
    mov x21, #14
    // half precision
    fmov s0, #1.5
    fcvt h1, s0
    umov w0, v1.h[0]
    mov w1, #0x3e00             // half 1.5
    cmp w0, w1
    b.ne fail
    fcvt s1, h1
    fcmp s1, s0
    b.ne fail
    mov x21, #15
    // fmov top half
    ldr x0, =0x1122334455667788
    fmov v0.d[1], x0
    fmov x1, v0.d[1]
    cmp x1, x0
    b.ne fail
    mov x21, #16
    // ucvtf large unsigned
    mov x0, #-1
    ucvtf d0, x0                // 2^64 rounded
    fcvtzu x1, d0               // saturates to 2^64-1
    cmp x1, #-1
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
