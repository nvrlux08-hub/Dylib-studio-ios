// FP converts + FRINT, deep: scalar S/D/H FRINT variants (incl.
// FRINTX/FRINTI under changed FPCR.RMode + FPSR.IXC behaviour),
// FCVT int all rounding modes W/X from S/D/H, SCVTF/UCVTF,
// fixed-point scalar + vector, FCVT S<->D<->H, FZ/FZ16 flush
// + IDC/UFC, RMode half narrowing, FPCR unadvertised-bit mask, vector
// FCVTN/FCVTN2/FCVTXN/FCVTL/FCVTL2, vector FCVT-int/FRINT,
// scalar FP16 arithmetic. march armv8.2-a+fp16.
    .text
    .globl _start
_start:
    mov x19, x0
    // ---- scalar FRINT D, all variants ----
    mov x21, #1
    fmov d0, #2.5
    frintn d1, d0
    fcvtzs x0, d1
    cmp x0, #2
    b.ne fail
    frintp d1, d0
    fcvtzs x0, d1
    cmp x0, #3
    b.ne fail
    frintm d1, d0
    fcvtzs x0, d1
    cmp x0, #2
    b.ne fail
    frintz d1, d0
    fcvtzs x0, d1
    cmp x0, #2
    b.ne fail
    frinta d1, d0
    fcvtzs x0, d1
    cmp x0, #3
    b.ne fail
    mov x21, #2
    fmov d0, #-2.5
    frintn d1, d0
    fcvtzs x0, d1
    cmp x0, #-2
    b.ne fail
    frintp d1, d0
    fcvtzs x0, d1
    cmp x0, #-2
    b.ne fail
    frintm d1, d0
    fcvtzs x0, d1
    cmp x0, #-3
    b.ne fail
    frintz d1, d0
    fcvtzs x0, d1
    cmp x0, #-2
    b.ne fail
    frinta d1, d0
    fcvtzs x0, d1
    cmp x0, #-3
    b.ne fail
    mov x21, #3
    // FRINT S variants
    fmov s0, #3.5
    frintn s1, s0               // 4 (ties to even)
    fcvtzs w0, s1
    cmp w0, #4
    b.ne fail
    fmov s0, #-3.5
    frinta s1, s0               // -4
    fcvtzs w0, s1
    cmp w0, #-4
    b.ne fail
    frintz s1, s0               // -3
    fcvtzs w0, s1
    cmp w0, #-3
    b.ne fail
    mov x21, #4
    // FRINTX sets FPSR.IXC when inexact; FRINTI does not.
    // Both use FPCR.RMode (0 = nearest here).
    msr fpsr, xzr
    fmov d0, #2.5
    frinti d1, d0
    fcvtzs x0, d1
    cmp x0, #2
    b.ne fail
    mrs x0, fpsr
    tst x0, #0x10               // IXC must be clear after FRINTI
    b.ne fail
    frintx d1, d0
    mrs x0, fpsr
    tst x0, #0x10               // IXC must be set after FRINTX
    b.eq fail
    mov x21, #5
    // FPCR.RMode = 01 (+inf): FRINTI/FRINTX follow it, FRINTN does not
    mov x0, #(1 << 22)
    msr fpcr, x0
    fmov d0, #2.5
    frinti d1, d0               // 3
    fcvtzs x0, d1
    cmp x0, #3
    b.ne fail
    frintx d1, d0               // 3
    fcvtzs x0, d1
    cmp x0, #3
    b.ne fail
    frintn d1, d0               // 2 regardless of RMode
    fcvtzs x0, d1
    cmp x0, #2
    b.ne fail
    msr fpcr, xzr
    msr fpsr, xzr
    mov x21, #6
    // ---- FCVT to int: all rounding modes, W and X, S/D ----
    fmov d0, #2.5
    fcvtns x0, d0
    cmp x0, #2
    b.ne fail
    fcvtps x0, d0
    cmp x0, #3
    b.ne fail
    fcvtms x0, d0
    cmp x0, #2
    b.ne fail
    fcvtzs x0, d0
    cmp x0, #2
    b.ne fail
    fcvtas x0, d0
    cmp x0, #3
    b.ne fail
    fmov d0, #-2.5
    fcvtns w0, d0
    cmp w0, #-2
    b.ne fail
    fcvtps w0, d0
    cmp w0, #-2
    b.ne fail
    fcvtms w0, d0
    cmp w0, #-3
    b.ne fail
    fcvtzs w0, d0
    cmp w0, #-2
    b.ne fail
    fcvtas w0, d0
    cmp w0, #-3
    b.ne fail
    mov x21, #7
    fmov s0, #2.5
    fcvtnu w0, s0
    cmp w0, #2
    b.ne fail
    fcvtpu w0, s0
    cmp w0, #3
    b.ne fail
    fcvtmu w0, s0
    cmp w0, #2
    b.ne fail
    fcvtzu w0, s0
    cmp w0, #2
    b.ne fail
    fcvtau w0, s0
    cmp w0, #3
    b.ne fail
    fmov s0, #-1.5
    fcvtzu x0, s0               // saturate low -> 0
    cmp x0, #0
    b.ne fail
    fcvtmu x0, s0               // floor(-1.5) = -2 -> saturate 0
    cmp x0, #0
    b.ne fail
    mov x21, #8
    // saturation + NaN (IOC set)
    msr fpsr, xzr
    ldr x0, =0x7ff8000000000000 // qNaN
    fmov d0, x0
    fcvtzs x0, d0
    cmp x0, #0
    b.ne fail
    mrs x0, fpsr
    tst x0, #1                  // IOC
    b.eq fail
    ldr x0, =0xfff0000000000000 // -inf
    fmov d0, x0
    fcvtzs x0, d0
    ldr x1, =0x8000000000000000
    cmp x0, x1
    b.ne fail
    fcvtzu w0, d0
    cmp w0, #0
    b.ne fail
    msr fpsr, xzr
    mov x21, #9
    // ---- SCVTF/UCVTF scalar ----
    mov x0, #-42
    scvtf d0, x0
    fcvtzs x0, d0
    cmp x0, #-42
    b.ne fail
    mov w0, #-7
    scvtf s0, w0
    fcvtzs w0, s0
    cmp w0, #-7
    b.ne fail
    mov x0, #-1
    ucvtf d0, x0                // 2^64 rounded
    fcvtzu x0, d0               // saturates to 2^64-1
    cmp x0, #-1
    b.ne fail
    mov w0, #-1
    ucvtf s0, w0                // 2^32 rounded
    fcvtzu w0, s0
    cmp w0, #-1
    b.ne fail
    mov x21, #10
    // ---- fixed-point scalar ----
    mov x0, #24
    scvtf d0, x0, #4            // 1.5
    fmov d1, #1.5
    fcmp d0, d1
    b.ne fail
    // fixed-point fbits%4 != 0 (B2: scale is full 6-bit field)
    mov w0, #48
    ucvtf s0, w0, #5           // 1.5
    fmov s1, #1.5
    fcmp s0, s1
    b.ne fail
    fmov d0, #1.5
    fcvtzs x0, d0, #3          // 12
    cmp x0, #12
    b.ne fail
    mov x0, #192
    scvtf d0, x0, #7           // 1.5
    fmov d1, #1.5
    fcmp d0, d1
    b.ne fail
    mov w0, #48
    ucvtf s0, w0, #4            // 3.0
    fmov s1, #3.0
    fcmp s0, s1
    b.ne fail
    fmov d0, #1.5
    fcvtzs x0, d0, #4           // 24
    cmp x0, #24
    b.ne fail
    fmov s0, #2.75
    fcvtzu w0, s0, #4           // 44
    cmp w0, #44
    b.ne fail
    fmov d0, #-1.25
    fcvtzs x0, d0, #4           // trunc(-20.0) = -20
    cmp x0, #-20
    b.ne fail
    ldr x0, =0x3ff0800000000000 // 1.03125
    fmov d0, x0
    fcvtzs x0, d0, #4           // trunc(16.5) = 16
    cmp x0, #16
    b.ne fail
    mov x21, #11
    // ---- FCVT S<->D<->H ----
    fmov s0, #1.5
    fcvt d0, s0
    fmov x0, d0
    ldr x1, =0x3ff8000000000000
    cmp x0, x1
    b.ne fail
    fmov d0, #2.25
    fcvt s0, d0
    fmov w0, s0
    ldr w1, =0x40100000
    cmp w0, w1
    b.ne fail
    fmov s0, #1.5
    fcvt h2, s0
    umov w0, v2.h[0]
    mov w1, #0x3e00
    cmp w0, w1
    b.ne fail
    fcvt s1, h2
    fcmp s1, s0
    b.ne fail
    fmov d0, #-2.5
    fcvt h2, d0                 // half -2.5 = 0xc100
    umov w0, v2.h[0]
    mov w1, #0xc100
    cmp w0, w1
    b.ne fail
    fcvt d1, h2
    fcmp d1, d0
    b.ne fail
    // rounding S->H: 1.1f -> half 0x3c66
    ldr w0, =0x3f8ccccd         // 1.1f
    fmov s0, w0
    fcvt h0, s0
    umov w0, v0.h[0]
    mov w1, #0x3c66
    cmp w0, w1
    b.ne fail
    mov x21, #12
    // ---- scalar FP16 arithmetic ----
    fmov h0, #1.5
    fmov h1, #2.25
    fadd h2, h0, h1             // 3.75 = 0x4380
    umov w0, v2.h[0]
    mov w1, #0x4380
    cmp w0, w1
    b.ne fail
    fmul h2, h0, h1             // 3.375 = 0x42c0
    umov w0, v2.h[0]
    mov w1, #0x42c0
    cmp w0, w1
    b.ne fail
    fsub h2, h1, h0             // 0.75 = 0x3a00
    umov w0, v2.h[0]
    mov w1, #0x3a00
    cmp w0, w1
    b.ne fail
    fmov h0, #3.0
    fmov h1, #2.0
    fdiv h2, h0, h1             // 1.5
    umov w0, v2.h[0]
    mov w1, #0x3e00
    cmp w0, w1
    b.ne fail
    mov x21, #13
    fmov h0, #1.5
    fmov h1, #2.0
    fmov h3, #0.5
    fmadd h2, h0, h1, h3        // 3.5 = 0x4300
    umov w0, v2.h[0]
    mov w1, #0x4300
    cmp w0, w1
    b.ne fail
    fmsub h2, h0, h1, h3        // -(3)+0.5 = -2.5 = 0xc100
    umov w0, v2.h[0]
    mov w1, #0xc100
    cmp w0, w1
    b.ne fail
    fnmadd h2, h0, h1, h3       // -3.5 = 0xc300
    umov w0, v2.h[0]
    mov w1, #0xc300
    cmp w0, w1
    b.ne fail
    fnmsub h2, h0, h1, h3       // 3-0.5 = 2.5 = 0x4100
    umov w0, v2.h[0]
    mov w1, #0x4100
    cmp w0, w1
    b.ne fail
    mov x21, #14
    fmov h0, #-3.5
    fabs h2, h0                 // 3.5
    umov w0, v2.h[0]
    mov w1, #0x4300
    cmp w0, w1
    b.ne fail
    fneg h2, h2                 // -3.5 = 0xc300
    umov w0, v2.h[0]
    mov w1, #0xc300
    cmp w0, w1
    b.ne fail
    fmov h0, #4.0
    fsqrt h2, h0                // 2.0 = 0x4000
    umov w0, v2.h[0]
    mov w1, #0x4000
    cmp w0, w1
    b.ne fail
    fmov h0, #1.5
    fmov h1, #2.5
    fmax h2, h0, h1
    umov w0, v2.h[0]
    mov w1, #0x4100
    cmp w0, w1
    b.ne fail
    fminnm h2, h0, h1
    umov w0, v2.h[0]
    mov w1, #0x3e00
    cmp w0, w1
    b.ne fail
    fcmp h0, h1
    b.ge fail
    cmp xzr, xzr
    fcsel h2, h0, h1, eq        // 1.5
    umov w0, v2.h[0]
    mov w1, #0x3e00
    cmp w0, w1
    b.ne fail
    mov x21, #15
    // FP16 converts + FRINT H
    mov x0, #-42
    scvtf h0, x0
    fcvtzs x0, h0
    cmp x0, #-42
    b.ne fail
    mov w0, #100
    ucvtf h0, w0
    fcvtzu w0, h0
    cmp w0, #100
    b.ne fail
    fmov h0, #2.5
    frintn h1, h0
    fcvtzs x0, h1
    cmp x0, #2
    b.ne fail
    frinta h1, h0
    fcvtzs x0, h1
    cmp x0, #3
    b.ne fail
    fmov w0, h0                 // bits 0x4100
    mov w1, #0x4100
    cmp w0, w1
    b.ne fail
    mov w0, #0x3e00
    fmov h1, w0                 // 1.5
    fcvtzs x0, h1
    cmp x0, #1
    b.ne fail
    mov x21, #16
    // ---- vector FRINT ----
    fmov v0.4s, #2.5
    mov x21, #161
    frintn v1.4s, v0.4s
    umov w0, v1.s[3]
    ldr w1, =0x40000000         // 2.0f
    cmp w0, w1
    b.ne fail
    mov x21, #162
    frintp v1.4s, v0.4s
    umov w0, v1.s[0]
    ldr w1, =0x40400000         // 3.0f
    cmp w0, w1
    b.ne fail
    mov x21, #163
    frinta v1.4s, v0.4s
    umov w0, v1.s[1]
    cmp w0, w1
    b.ne fail
    fmov v0.2d, #-2.5
    mov x21, #164
    frintm v1.2d, v0.2d
    umov x0, v1.d[1]
    ldr x1, =0xc008000000000000 // -3.0
    cmp x0, x1
    b.ne fail
    mov x21, #165
    frintz v1.2d, v0.2d
    umov x0, v1.d[0]
    ldr x1, =0xc000000000000000 // -2.0
    cmp x0, x1
    b.ne fail
    msr fpsr, xzr
    fmov v0.4s, #2.5
    mov x21, #166
    frinti v1.4s, v0.4s
    mrs x0, fpsr
    tst x0, #0x10
    b.ne fail                   // vector FRINTI: no IXC
    mov x21, #167
    frintx v1.4s, v0.4s
    mrs x0, fpsr
    tst x0, #0x10
    b.eq fail                   // vector FRINTX: IXC set
    msr fpsr, xzr
    mov x21, #17
    // ---- vector FCVTN/L/XN ----
    // vectors from memory (exact lane values)
    add x1, x19, #512
    ldr x0, =0x3ff8000000000000
    str x0, [x1]
    ldr x0, =0x4002000000000000
    str x0, [x1, #8]
    ld1 {v0.2d}, [x1]
    mov x21, #171
    fcvtn v1.2s, v0.2d          // low 2 s lanes, upper zeroed
    umov w0, v1.s[0]
    ldr w1, =0x3fc00000
    cmp w0, w1
    b.ne fail
    umov w0, v1.s[1]
    ldr w1, =0x40100000
    cmp w0, w1
    b.ne fail
    umov w0, v1.s[2]
    cmp w0, #0
    b.ne fail
    fmov v1.4s, #7.0
    mov x21, #172
    fcvtn2 v1.4s, v0.2d         // upper 2 s lanes, lower preserved
    umov w0, v1.s[0]
    ldr w1, =0x40e00000
    cmp w0, w1
    b.ne fail
    umov w0, v1.s[2]
    ldr w1, =0x3fc00000
    cmp w0, w1
    b.ne fail
    umov w0, v1.s[3]
    ldr w1, =0x40100000
    cmp w0, w1
    b.ne fail
    mov x21, #18
    // fcvtxn: round to odd. 1.0 + tiny -> odd s mantissa
    ldr x0, =0x3ff0000000000001 // 1.0 + 2^-52
    fmov d0, x0
    dup v0.2d, x0
    fcvtxn v1.2s, v0.2d         // 0x3f800001 (odd), not 0x3f800000
    umov w0, v1.s[0]
    ldr w1, =0x3f800001
    cmp w0, w1
    b.ne fail
    fcvtn v1.2s, v0.2d          // plain: 0x3f800000
    umov w0, v1.s[0]
    ldr w1, =0x3f800000
    cmp w0, w1
    b.ne fail
    mov x21, #19
    // vector from memory (exact lane values)
    add x1, x19, #512
    ldr w0, =0x3fc00000
    str w0, [x1]
    ldr w0, =0x40100000
    str w0, [x1, #4]
    ldr w0, =0x40600000
    str w0, [x1, #8]
    ldr w0, =0x40900000
    str w0, [x1, #12]
    ld1 {v0.4s}, [x1]
    fcvtl v1.2d, v0.2s          // low s lanes -> d
    umov x0, v1.d[0]
    ldr x1, =0x3ff8000000000000
    cmp x0, x1
    b.ne fail
    umov x0, v1.d[1]
    ldr x1, =0x4002000000000000 // 2.25
    cmp x0, x1
    b.ne fail
    fcvtl2 v1.2d, v0.4s         // upper s lanes -> d
    umov x0, v1.d[0]
    ldr x1, =0x400c000000000000 // 3.5
    cmp x0, x1
    b.ne fail
    umov x0, v1.d[1]
    ldr x1, =0x4012000000000000 // 4.5
    cmp x0, x1
    b.ne fail
    mov x21, #20
    // ---- vector FCVT int / SCVTF, all rmodes ----
    fmov v0.4s, #2.5
    fcvtns v1.4s, v0.4s
    umov w0, v1.s[0]
    cmp w0, #2
    b.ne fail
    fcvtps v1.4s, v0.4s
    umov w0, v1.s[3]
    cmp w0, #3
    b.ne fail
    fcvtms v1.4s, v0.4s
    umov w0, v1.s[0]
    cmp w0, #2
    b.ne fail
    fcvtzs v1.4s, v0.4s
    umov w0, v1.s[0]
    cmp w0, #2
    b.ne fail
    fcvtnu v1.4s, v0.4s
    umov w0, v1.s[0]
    cmp w0, #2
    b.ne fail
    fcvtpu v1.4s, v0.4s
    umov w0, v1.s[0]
    cmp w0, #3
    b.ne fail
    fcvtmu v1.4s, v0.4s        // floor unsigned (B5)
    umov w0, v1.s[0]
    cmp w0, #2
    b.ne fail
    fcvtzu v1.4s, v0.4s
    umov w0, v1.s[0]
    cmp w0, #2
    b.ne fail
    fmov v0.2d, #-2.5
    fcvtns v1.2d, v0.2d
    umov x0, v1.d[1]
    cmp x0, #-2
    b.ne fail
    fcvtms v1.2d, v0.2d
    umov x0, v1.d[0]
    cmp x0, #-3
    b.ne fail
    mov x21, #21
    movi v0.4s, #3
    scvtf v1.4s, v0.4s
    umov w0, v1.s[2]
    ldr w1, =0x40400000
    cmp w0, w1
    b.ne fail
    movi v0.4s, #5
    ucvtf v1.4s, v0.4s
    umov w0, v1.s[0]
    ldr w1, =0x40a00000
    cmp w0, w1
    b.ne fail
    mov x0, #-3
    dup v0.2d, x0
    scvtf v1.2d, v0.2d
    umov x0, v1.d[1]
    ldr x1, =0xc008000000000000
    cmp x0, x1
    b.ne fail
    mov x21, #22
    // ---- vector fixed-point converts ----
    movi v0.4s, #24
    scvtf v1.4s, v0.4s, #4      // 1.5
    umov w0, v1.s[3]
    ldr w1, =0x3fc00000
    cmp w0, w1
    b.ne fail
    movi v0.4s, #48
    ucvtf v1.4s, v0.4s, #5      // 1.5
    umov w0, v1.s[0]
    cmp w0, w1
    b.ne fail
    fmov v0.4s, #1.5
    fcvtzs v1.4s, v0.4s, #4     // 24
    umov w0, v1.s[1]
    cmp w0, #24
    b.ne fail
    fmov v0.2d, #2.75
    fcvtzu v1.2d, v0.2d, #2     // 11
    umov x0, v1.d[1]
    cmp x0, #11
    b.ne fail
    // ---- FZ/FZ16 flush, RMode half narrowing, FPCR mask ----
    // FPCR: FZ=1<<24, FZ16=1<<19, RMode RP=1<<22 RM=2<<22 RZ=3<<22.
    // FPSR low byte: IOC=01 DZC=02 OFC=04 UFC=08 IXC=10 IDC=80.
    .macro SET_FPCR val
    ldr x0, =\val
    msr fpcr, x0
    msr fpsr, xzr
    .endm
    .macro CHK_FPSR exp
    mrs x0, fpsr
    and x0, x0, #0xff
    cmp x0, #\exp
    b.ne fail
    .endm
    mov x21, #23
    // FZ: denormal single input flushed, IDC set, no IXC
    SET_FPCR 0x1000000
    ldr w0, =0x00400000         // denormal 2^-127
    fmov s0, w0
    fmov s1, #0.0
    fadd s2, s0, s1
    fmov w0, s2
    cmp w0, #0
    b.ne fail
    CHK_FPSR 0x80
    SET_FPCR 0x1000000
    fcmp s0, #0.0
    b.ne fail
    CHK_FPSR 0x80
    SET_FPCR 0x1000000
    fcvtzs x0, s0
    cmp x0, #0
    b.ne fail
    CHK_FPSR 0x80
    SET_FPCR 0x1000000
    frintx s2, s0
    fmov w0, s2
    cmp w0, #0
    b.ne fail
    CHK_FPSR 0x80
    SET_FPCR 0x1000000
    fmax s2, s0, s1
    fmov w0, s2
    cmp w0, #0
    b.ne fail
    CHK_FPSR 0x80
    mov x21, #24
    // FZ: denormal single output flushed, UFC only (exact+inexact)
    SET_FPCR 0x1000000
    ldr w0, =0x0d800000         // 2^-100
    fmov s0, w0
    ldr w0, =0x2b800000         // 2^-40
    fmov s1, w0
    fmul s2, s0, s1             // exact denormal 2^-140
    fmov w0, s2
    cmp w0, #0
    b.ne fail
    CHK_FPSR 0x08
    SET_FPCR 0x1000000
    ldr w0, =0x0d800001         // inexact denormal product
    fmov s0, w0
    fmul s2, s0, s1
    fmov w0, s2
    cmp w0, #0
    b.ne fail
    CHK_FPSR 0x08
    SET_FPCR 0x1000000
    ldr w0, =0x8d800000         // -2^-100 -> -0
    fmov s0, w0
    fmul s2, s0, s1
    fmov w0, s2
    ldr w1, =0x80000000
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0x08
    SET_FPCR 0
    ldr w0, =0x0d800000
    fmov s0, w0
    fmul s2, s0, s1             // exact denormal kept, no flags
    fmov w0, s2
    cmp w0, #0x200
    b.ne fail
    CHK_FPSR 0
    mov x21, #25
    // FZ conversions: S->D input flushes, D->S output flushes
    SET_FPCR 0x1000000
    ldr w0, =0x00400000
    fmov s0, w0
    fcvt d2, s0
    fmov x0, d2
    cmp x0, #0
    b.ne fail
    CHK_FPSR 0x80
    SET_FPCR 0x1000000
    ldr x0, =0x3730000000000000 // 2^-140
    fmov d0, x0
    fcvt s2, d0
    fmov w0, s2
    cmp w0, #0
    b.ne fail
    CHK_FPSR 0x08
    SET_FPCR 0x1000000
    ldr x0, =0x0008000000000000 // denormal double
    fmov d0, x0
    fcvt s2, d0
    fmov w0, s2
    cmp w0, #0
    b.ne fail
    CHK_FPSR 0x80
    SET_FPCR 0
    ldr w0, =0x00400000
    fmov s0, w0
    fcvt d2, s0
    fmov x0, d2
    ldr x1, =0x3800000000000000
    cmp x0, x1
    b.ne fail
    CHK_FPSR 0
    mov x21, #26
    // FZ16: half denormal in/out flushed, no IDC; FZ alone does not
    SET_FPCR 0x80000
    mov w0, #0x0200             // denormal half 2^-15
    fmov h0, w0
    fmov h1, #0.0
    fadd h2, h0, h1
    umov w0, v2.h[0]
    cmp w0, #0
    b.ne fail
    CHK_FPSR 0
    SET_FPCR 0x1000000          // FZ only: half untouched
    fadd h2, h0, h1
    umov w0, v2.h[0]
    cmp w0, #0x0200
    b.ne fail
    CHK_FPSR 0
    SET_FPCR 0x80000
    mov w0, #0x1400             // 2^-10
    fmov h0, w0
    fmov h1, w0
    fmul h2, h0, h1             // exact denormal half 2^-20
    umov w0, v2.h[0]
    cmp w0, #0
    b.ne fail
    CHK_FPSR 0x08
    SET_FPCR 0x80000
    mov w0, #0x8200
    fmov h0, w0
    fabs h2, h0                 // sign-bit op: denormal preserved
    umov w0, v2.h[0]
    cmp w0, #0x0200
    b.ne fail
    fneg h2, h2
    umov w0, v2.h[0]
    mov w1, #0x8200
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0
    SET_FPCR 0x1000000
    ldr w0, =0x80400000
    fmov s0, w0
    fabs s2, s0
    fmov w0, s2
    ldr w1, =0x00400000
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0
    SET_FPCR 0x1000000
    ldr x0, =0x0008000000000000
    fmov d0, x0
    fmov d1, #0.0
    fadd d2, d0, d1
    fmov x0, d2
    cmp x0, #0
    b.ne fail
    CHK_FPSR 0x80
    SET_FPCR 0x80000            // FZ16 only: double untouched
    fadd d2, d0, d1
    fmov x0, d2
    ldr x1, =0x0008000000000000
    cmp x0, x1
    b.ne fail
    CHK_FPSR 0
    mov x21, #27
    // FCVT to/from half exempt from FZ16; S input still FZ-flushed
    SET_FPCR 0x80000
    mov w0, #0x0200
    fmov h0, w0
    fcvt s2, h0
    fmov w0, s2
    ldr w1, =0x38000000
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0
    SET_FPCR 0x80000
    ldr w0, =0x35800000         // 2^-20 exact denormal half
    fmov s0, w0
    fcvt h2, s0
    umov w0, v2.h[0]
    cmp w0, #0x0010
    b.ne fail
    CHK_FPSR 0
    SET_FPCR 0x1000000
    ldr w0, =0x00400000
    fmov s0, w0
    fcvt h2, s0
    umov w0, v2.h[0]
    cmp w0, #0
    b.ne fail
    CHK_FPSR 0x80
    SET_FPCR 0x80000
    mov w0, #0x0200
    fmov h0, w0
    fcvtzs x0, h0
    cmp x0, #0
    b.ne fail
    CHK_FPSR 0
    SET_FPCR 0x80000
    mov w0, #1
    scvtf h2, w0, #20           // 2^-20 denormal half output flushed
    umov w0, v2.h[0]
    cmp w0, #0
    b.ne fail
    CHK_FPSR 0x08
    SET_FPCR 0
    mov w0, #1
    scvtf h2, w0, #20
    umov w0, v2.h[0]
    cmp w0, #0x0010
    b.ne fail
    CHK_FPSR 0
    mov x21, #28
    // RMode-aware half narrowing: halfway, overflow, underflow
    SET_FPCR 0                  // RN: 1+2^-11 ties to even 1.0
    ldr w0, =0x3f801000
    fmov s0, w0
    fcvt h2, s0
    umov w0, v2.h[0]
    mov w1, #0x3c00
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0x10
    SET_FPCR 0x400000           // RP
    fcvt h2, s0
    umov w0, v2.h[0]
    mov w1, #0x3c01
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0x10
    SET_FPCR 0x800000           // RM
    fcvt h2, s0
    umov w0, v2.h[0]
    mov w1, #0x3c00
    cmp w0, w1
    b.ne fail
    SET_FPCR 0xc00000           // RZ
    fcvt h2, s0
    umov w0, v2.h[0]
    mov w1, #0x3c00
    cmp w0, w1
    b.ne fail
    ldr w0, =0xbf801000         // -(1+2^-11)
    fmov s0, w0
    SET_FPCR 0x400000           // RP: toward +inf keeps -1.0
    fcvt h2, s0
    umov w0, v2.h[0]
    mov w1, #0xbc00
    cmp w0, w1
    b.ne fail
    SET_FPCR 0x800000           // RM: rounds away from zero
    fcvt h2, s0
    umov w0, v2.h[0]
    mov w1, #0xbc01
    cmp w0, w1
    b.ne fail
    SET_FPCR 0                  // RN overflow halfway 65520 -> inf
    ldr w0, =0x477ff000
    fmov s0, w0
    fcvt h2, s0
    umov w0, v2.h[0]
    mov w1, #0x7c00
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0x14
    SET_FPCR 0x800000           // RM 65520 -> max finite, IXC only
    fcvt h2, s0
    umov w0, v2.h[0]
    mov w1, #0x7bff
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0x10
    SET_FPCR 0xc00000           // RZ 70000 -> max finite, OFC+IXC
    ldr w0, =0x4788b800
    fmov s0, w0
    fcvt h2, s0
    umov w0, v2.h[0]
    mov w1, #0x7bff
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0x14
    SET_FPCR 0x400000           // RP -70000 -> -max finite, OFC+IXC
    ldr w0, =0xc788b800
    fmov s0, w0
    fcvt h2, s0
    umov w0, v2.h[0]
    mov w1, #0xfbff
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0x14
    SET_FPCR 0x800000           // RM -65520 -> -inf, OFC+IXC
    ldr w0, =0xc77ff000
    fmov s0, w0
    fcvt h2, s0
    umov w0, v2.h[0]
    mov w1, #0xfc00
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0x14
    SET_FPCR 0                  // RN underflow halfway 2^-25 -> 0
    ldr w0, =0x33000000
    fmov s0, w0
    fcvt h2, s0
    umov w0, v2.h[0]
    cmp w0, #0
    b.ne fail
    CHK_FPSR 0x18
    SET_FPCR 0x400000           // RP 2^-25 -> min denormal
    fcvt h2, s0
    umov w0, v2.h[0]
    cmp w0, #1
    b.ne fail
    CHK_FPSR 0x18
    ldr w0, =0xb3000000         // -2^-25
    fmov s0, w0
    SET_FPCR 0x400000           // RP -> -0
    fcvt h2, s0
    umov w0, v2.h[0]
    mov w1, #0x8000
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0x18
    SET_FPCR 0x800000           // RM -> -min denormal
    fcvt h2, s0
    umov w0, v2.h[0]
    mov w1, #0x8001
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0x18
    SET_FPCR 0x400000           // D->H RP halfway
    ldr x0, =0x3ff0020000000000 // 1+2^-11
    fmov d0, x0
    fcvt h2, d0
    umov w0, v2.h[0]
    mov w1, #0x3c01
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0x10
    mov x21, #29
    // RMode half arithmetic
    SET_FPCR 0x400000
    mov w0, #0x3c00             // 1.0
    fmov h0, w0
    mov w0, #0x1000             // 2^-11
    fmov h1, w0
    fadd h2, h0, h1
    umov w0, v2.h[0]
    mov w1, #0x3c01
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0x10
    SET_FPCR 0xc00000
    fadd h2, h0, h1
    umov w0, v2.h[0]
    mov w1, #0x3c00
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0x10
    SET_FPCR 0xc00000
    mov w0, #0x6000             // 256
    fmov h0, w0
    fmov h1, w0
    fmul h2, h0, h1             // 65536 overflow RZ -> max finite
    umov w0, v2.h[0]
    mov w1, #0x7bff
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0x14
    SET_FPCR 0x400000
    mov w0, #0xe000             // -256
    fmov h0, w0
    fmul h2, h0, h1             // RP -> -max finite
    umov w0, v2.h[0]
    mov w1, #0xfbff
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0x14
    mov x21, #30
    // Vector flush / conversion exemption / RMode
    SET_FPCR 0x1000000
    ldr w0, =0x00400000
    dup v0.4s, w0
    movi v1.16b, #0
    fadd v2.4s, v0.4s, v1.4s
    umov w0, v2.s[3]
    cmp w0, #0
    b.ne fail
    CHK_FPSR 0x80
    SET_FPCR 0x80000
    mov w0, #0x0200
    dup v0.8h, w0
    fadd v2.8h, v0.8h, v1.8h
    umov w0, v2.h[7]
    cmp w0, #0
    b.ne fail
    CHK_FPSR 0
    SET_FPCR 0x1000000          // FZ only: half lanes untouched
    fadd v2.8h, v0.8h, v1.8h
    umov w0, v2.h[0]
    cmp w0, #0x0200
    b.ne fail
    CHK_FPSR 0
    SET_FPCR 0x1000000
    ldr w0, =0x80400000
    dup v0.4s, w0
    fabs v2.4s, v0.4s
    umov w0, v2.s[0]
    ldr w1, =0x00400000
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0
    SET_FPCR 0x1000000
    ldr w0, =0x00400000
    dup v0.4s, w0
    frintx v2.4s, v0.4s
    umov w0, v2.s[0]
    cmp w0, #0
    b.ne fail
    CHK_FPSR 0x80
    SET_FPCR 0x1000000
    fcvtzs v2.4s, v0.4s
    umov w0, v2.s[0]
    cmp w0, #0
    b.ne fail
    CHK_FPSR 0x80
    SET_FPCR 0x400000           // FCVTN S->H RP
    ldr w0, =0x3f801000
    dup v0.4s, w0
    fcvtn v2.4h, v0.4s
    umov w0, v2.h[3]
    mov w1, #0x3c01
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0x10
    SET_FPCR 0x80000            // FCVTN denormal half out exempt
    ldr w0, =0x35800000
    dup v0.4s, w0
    fcvtn v2.4h, v0.4s
    umov w0, v2.h[0]
    cmp w0, #0x0010
    b.ne fail
    CHK_FPSR 0
    SET_FPCR 0x80000            // FCVTL H->S denormal in exempt
    mov w0, #0x0200
    dup v0.8h, w0
    fcvtl v2.4s, v0.4h
    umov w0, v2.s[3]
    ldr w1, =0x38000000
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0
    SET_FPCR 0x1000000          // FCVTN D->S denormal out flushed
    ldr x0, =0x3730000000000000
    dup v0.2d, x0
    fcvtn v2.2s, v0.2d
    umov w0, v2.s[1]
    cmp w0, #0
    b.ne fail
    CHK_FPSR 0x08
    SET_FPCR 0x1000000          // FCVTL S->D denormal in flushed
    ldr w0, =0x00400000
    dup v0.4s, w0
    fcvtl v2.2d, v0.2s
    umov x0, v2.d[1]
    cmp x0, #0
    b.ne fail
    CHK_FPSR 0x80
    mov x21, #31
    // Estimate of flushed denormal is estimate of zero: inf + DZC
    SET_FPCR 0x1000000
    ldr w0, =0x00400000
    dup v0.4s, w0
    frecpe v2.4s, v0.4s
    umov w0, v2.s[0]
    ldr w1, =0x7f800000
    cmp w0, w1
    b.ne fail
    CHK_FPSR 0x82
    mov x21, #32
    // Mixed lanes: legit IXC must survive a flushed lane (both orders)
    add x1, x19, #512
    ldr w0, =0x3f800001
    str w0, [x1]
    ldr w0, =0x0d800000
    str w0, [x1, #4]
    str wzr, [x1, #8]
    str wzr, [x1, #12]
    ld1 {v0.4s}, [x1]
    ldr w0, =0x3f800001
    str w0, [x1]
    ldr w0, =0x2b800000
    str w0, [x1, #4]
    ld1 {v1.4s}, [x1]
    SET_FPCR 0x1000000
    fmul v2.4s, v0.4s, v1.4s    // lane0 inexact, lane1 flushed
    umov w0, v2.s[1]
    cmp w0, #0
    b.ne fail
    CHK_FPSR 0x18
    add x1, x19, #512
    ldr w0, =0x0d800000
    str w0, [x1]
    ldr w0, =0x3f800001
    str w0, [x1, #4]
    ld1 {v0.4s}, [x1]
    ldr w0, =0x2b800000
    str w0, [x1]
    ldr w0, =0x3f800001
    str w0, [x1, #4]
    ld1 {v1.4s}, [x1]
    SET_FPCR 0x1000000
    fmul v2.4s, v0.4s, v1.4s    // lane0 flushed, lane1 inexact
    umov w0, v2.s[0]
    cmp w0, #0
    b.ne fail
    CHK_FPSR 0x18
    mov x21, #33
    // Unadvertised FPCR bits (AH/NEP/FIZ, EBF, trap enables, RES0)
    // read as zero; modelled FZ bit sticks.
    ldr x0, =0x10900bf07
    msr fpcr, x0
    mrs x0, fpcr
    ldr x1, =0x1000000
    cmp x0, x1
    b.ne fail
    msr fpcr, xzr
    msr fpsr, xzr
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
