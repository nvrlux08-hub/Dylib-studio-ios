// Coverage gap guest (2026-12-23 audit): scalar FCVT FP->int in
// FP register (FCVTZS/ZU + NS/NU/PS/PU/MS/MU/AS/AU siblings),
// S/D/H. Dest upper bits zeroed; saturation and NaN->0 (+IOC).
    .text
    .globl _start
_start:
    mov x19, x0
    msr fpsr, xzr
    adr x1, dvals
    // check 1: fcvtzs/fcvtzu d, 3.75 -> 3; upper half zeroed
    mov x21, #1
    ldr d1, [x1]              // 3.75
    movi v0.16b, #0xff
    fcvtzs d0, d1
    umov x0, v0.d[0]
    cmp x0, #3
    b.ne fail
    umov x0, v0.d[1]
    cbnz x0, fail
    fcvtzu d0, d1
    umov x0, v0.d[0]
    cmp x0, #3
    b.ne fail
    // check 2: fcvtzs s -3.75 -> -3; fcvtzu s -3.75 -> 0 (sat)
    mov x21, #2
    ldr s1, [x1, #16]         // -3.75f
    movi v0.16b, #0xff
    fcvtzs s0, s1
    umov w0, v0.s[0]
    cmn w0, #3
    b.ne fail
    umov x0, v0.d[1]
    cbnz x0, fail
    fcvtzu s0, s1
    umov w0, v0.s[0]
    cbnz w0, fail
    // check 3: rounding siblings on 2.5 / -2.5 (d)
    mov x21, #3
    ldr d1, [x1, #24]         // 2.5
    ldr d2, [x1, #32]         // -2.5
    fcvtns d0, d1             // ties-even -> 2
    umov x0, v0.d[0]
    cmp x0, #2
    b.ne fail
    fcvtps d0, d1             // ceil -> 3
    umov x0, v0.d[0]
    cmp x0, #3
    b.ne fail
    fcvtms d0, d2             // floor(-2.5) -> -3
    umov x0, v0.d[0]
    cmn x0, #3
    b.ne fail
    fcvtmu d0, d1             // floor -> 2
    umov x0, v0.d[0]
    cmp x0, #2
    b.ne fail
    fcvtas d0, d1             // ties-away -> 3
    umov x0, v0.d[0]
    cmp x0, #3
    b.ne fail
    fcvtas d0, d2             // ties-away -> -3
    umov x0, v0.d[0]
    cmn x0, #3
    b.ne fail
    fcvtau d0, d2             // -3 unsigned -> 0 (sat)
    umov x0, v0.d[0]
    cbnz x0, fail
    fcvtnu d0, d1             // ties-even -> 2
    umov x0, v0.d[0]
    cmp x0, #2
    b.ne fail
    fcvtpu d0, d2             // ceil(-2.5)=-2 unsigned -> 0
    umov x0, v0.d[0]
    cbnz x0, fail
    // check 4: H forms: fcvtzs h 3.75 -> 3, fcvtau h 2.5 -> 3
    mov x21, #4
    adr x1, hvals
    ldr h1, [x1]              // 3.75h
    movi v0.16b, #0xff
    fcvtzs h0, h1
    umov w0, v0.h[0]
    cmp w0, #3
    b.ne fail
    umov x0, v0.d[1]
    cbnz x0, fail
    ldr h1, [x1, #2]          // 2.5h
    fcvtau h0, h1
    umov w0, v0.h[0]
    cmp w0, #3
    b.ne fail
    // check 5: saturation: fcvtzs d 1e30 -> INT64_MAX
    mov x21, #5
    adr x1, dvals
    ldr d1, [x1, #40]         // 1e30
    fcvtzs d0, d1
    umov x0, v0.d[0]
    ldr x2, =0x7fffffffffffffff
    cmp x0, x2
    b.ne fail
    // check 6: NaN -> 0 + IOC (then clear fpsr)
    mov x21, #6
    ldr x0, =0x7ff8000000000000
    fmov d1, x0
    msr fpsr, xzr
    fcvtzs d0, d1
    umov x0, v0.d[0]
    cbnz x0, fail
    mrs x0, fpsr
    tst x0, #1
    b.eq fail
    msr fpsr, xzr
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
dvals: .double 3.75, -3.75
       .float -3.75, 0.0
       .double 2.5, -2.5, 1e30
hvals: .hword 0x4380, 0x4100
