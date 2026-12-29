// Coverage hardening 2026-12-23 fixes 1+3: BFMLALB/BFMLALT vector
// (even/odd BF16 lanes into 4S) + scalar SQDMLAL/SQDMLSL/SQDMULL
// (H->S, S->D, saturation/QC, negative accumulator, upper zeroing).
// By-element BFMLAL is gap_bfmlal_elem.s (its DBT leg needs the
// emit rm4 patch in docs/hardening-emit-patch.md).
// march armv8.6-a+bf16. Expected values verified on qemu -cpu max.
    .text
    .globl _start
_start:
    mov x19, x0
    // check 1: BFMLALB vector, acc 0 and acc preload, unpinned regs
    mov x21, #1
    adr x1, bf_a
    ldr q1, [x1]              // bf16 1,2,3,4,5,6,7,8
    ldr q2, [x1, #16]         // bf16 8,7,6,5,4,3,2,1
    movi v0.4s, #0
    bfmlalb v0.4s, v1.8h, v2.8h
    // even lanes: 1*8, 3*6, 5*4, 7*2 = 8,18,20,14
    umov w0, v0.s[0]
    ldr w1, =0x41000000       // 8f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[1]
    ldr w1, =0x41900000       // 18f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    ldr w1, =0x41600000       // 14f
    cmp w0, w1
    b.ne fail
    adr x1, s_acc
    ldr q0, [x1]              // 1f,2f,3f,4f
    adr x1, bf_a
    ldr q1, [x1]
    ldr q2, [x1, #16]
    bfmlalb v0.4s, v1.8h, v2.8h   // 9,20,23,18
    umov w0, v0.s[0]
    ldr w1, =0x41100000       // 9f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[2]
    ldr w1, =0x41b80000       // 23f
    cmp w0, w1
    b.ne fail
    // unpinned dest/sources (rename + dest preload path)
    adr x1, bf_a
    ldr q21, [x1]
    ldr q22, [x1, #16]
    movi v20.4s, #0
    bfmlalb v20.4s, v21.8h, v22.8h
    umov w0, v20.s[2]
    ldr w1, =0x41a00000       // 20f
    cmp w0, w1
    b.ne fail
    // check 2: BFMLALT vector (odd lanes)
    mov x21, #2
    adr x1, bf_a
    ldr q1, [x1]
    ldr q2, [x1, #16]
    movi v0.4s, #0
    bfmlalt v0.4s, v1.8h, v2.8h
    // odd lanes: 2*7, 4*5, 6*3, 8*1 = 14,20,18,8
    umov w0, v0.s[0]
    ldr w1, =0x41600000       // 14f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[1]
    ldr w1, =0x41a00000       // 20f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    ldr w1, =0x41000000       // 8f
    cmp w0, w1
    b.ne fail
    adr x1, s_acc
    ldr q0, [x1]
    adr x1, bf_a
    ldr q1, [x1]
    ldr q2, [x1, #16]
    bfmlalt v0.4s, v1.8h, v2.8h   // 15,22,21,12
    umov w0, v0.s[0]
    ldr w1, =0x41700000       // 15f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    ldr w1, =0x41400000       // 12f
    cmp w0, w1
    b.ne fail
    // check 3: BFMLALB inf/0*inf/BF16-denormal/qNaN + FPSR.IOC, sNaN
    mov x21, #3
    adr x1, bf_nan_a
    ldr q1, [x1]              // even: inf, 0, denorm 2^-133, qNaN
    ldr q2, [x1, #16]         // even: 1, inf, 2, 1
    movi v0.4s, #0
    msr fpsr, xzr
    bfmlalb v0.4s, v1.8h, v2.8h
    umov w0, v0.s[0]
    ldr w1, =0x7f800000       // +inf
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[1]
    ldr w1, =0x7fffffff       // qNaN (0*inf); sign is host-defined
    and w0, w0, w1            // in the x86 oracle (ffc00000) vs
    ldr w1, =0x7fc00000       // ARM/qemu default NaN (7fc00000)
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[2]
    ldr w1, =0x00020000       // 2^-132 f32 denormal
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    ldr w1, =0x7fc00000       // qNaN propagated
    cmp w0, w1
    b.ne fail
    mrs x0, fpsr
    tst x0, #1                // IOC
    b.eq fail
    adr x1, bf_snan_a
    ldr q1, [x1]              // even: sNaN,1,1,1
    ldr q2, [x1, #16]         // even: 1,1,1,1
    movi v0.4s, #0
    msr fpsr, xzr
    bfmlalb v0.4s, v1.8h, v2.8h
    umov w0, v0.s[0]
    ldr w1, =0x7fc10000       // sNaN quieted, payload kept
    cmp w0, w1
    b.ne fail
    mrs x0, fpsr
    tst x0, #1                // IOC
    b.eq fail
    // check 4: scalar SQDMLAL/SQDMLSL/SQDMULL H->S
    mov x21, #4
    mov w1, #-100
    dup v0.4s, w1
    mov w1, #6
    dup v1.8h, w1
    mov w1, #7
    dup v2.8h, w1
    sqdmlal s0, h1, h2        // -100 + 2*6*7 = -16
    umov w0, v0.s[0]
    cmp w0, #-16
    b.ne fail
    umov x0, v0.d[1]          // upper bits zeroed
    cbnz x0, fail
    umov w0, v0.s[1]
    cbnz w0, fail
    mov w1, #100
    dup v0.4s, w1
    sqdmlsl s0, h1, h2        // 100 - 84 = 16
    umov w0, v0.s[0]
    cmp w0, #16
    b.ne fail
    mov w1, #999
    dup v0.4s, w1
    sqdmull s0, h1, h2        // 84, acc ignored
    umov w0, v0.s[0]
    cmp w0, #84
    b.ne fail
    // saturation + QC: (-32768)*(-32768)*2 -> INT32_MAX
    ldr w1, =0x8000
    dup v1.8h, w1
    dup v2.8h, w1
    movi v0.4s, #0
    msr fpsr, xzr
    sqdmull s0, h1, h2
    umov w0, v0.s[0]
    ldr w1, =0x7fffffff
    cmp w0, w1
    b.ne fail
    mrs x0, fpsr
    tst x0, #(1 << 27)        // QC
    b.eq fail
    // sqdmlal acc INT32_MAX + 2 -> saturate max
    ldr w1, =0x7fffffff
    dup v0.4s, w1
    mov w1, #1
    dup v1.8h, w1
    dup v2.8h, w1
    msr fpsr, xzr
    sqdmlal s0, h1, h2
    umov w0, v0.s[0]
    ldr w1, =0x7fffffff
    cmp w0, w1
    b.ne fail
    mrs x0, fpsr
    tst x0, #(1 << 27)
    b.eq fail
    // sqdmlsl acc INT32_MIN - 2 -> saturate min
    ldr w1, =0x80000000
    dup v0.4s, w1
    msr fpsr, xzr
    sqdmlsl s0, h1, h2
    umov w0, v0.s[0]
    ldr w1, =0x80000000
    cmp w0, w1
    b.ne fail
    mrs x0, fpsr
    tst x0, #(1 << 27)
    b.eq fail
    // check 5: scalar SQDMLAL/SQDMLSL/SQDMULL S->D
    mov x21, #5
    mov x1, #-100
    dup v0.2d, x1
    mov w1, #6
    dup v1.4s, w1
    mov w1, #7
    dup v2.4s, w1
    sqdmlal d0, s1, s2        // -16
    umov x0, v0.d[0]
    cmp x0, #-16
    b.ne fail
    umov x0, v0.d[1]
    cbnz x0, fail
    mov x1, #100
    dup v0.2d, x1
    sqdmlsl d0, s1, s2        // 16
    umov x0, v0.d[0]
    cmp x0, #16
    b.ne fail
    sqdmull d0, s1, s2        // 84
    umov x0, v0.d[0]
    cmp x0, #84
    b.ne fail
    // sqdmull INT32_MIN^2 * 2 = 2^63 -> saturate INT64_MAX + QC
    ldr w1, =0x80000000
    dup v1.4s, w1
    dup v2.4s, w1
    movi v0.2d, #0
    msr fpsr, xzr
    sqdmull d0, s1, s2
    umov x0, v0.d[0]
    ldr x1, =0x7fffffffffffffff
    cmp x0, x1
    b.ne fail
    mrs x0, fpsr
    tst x0, #(1 << 27)
    b.eq fail
    // sqdmlal acc INT64_MAX + 2 -> saturate max; sqdmlsl min - 2
    ldr x1, =0x7fffffffffffffff
    dup v0.2d, x1
    mov w1, #1
    dup v1.4s, w1
    dup v2.4s, w1
    msr fpsr, xzr
    sqdmlal d0, s1, s2
    umov x0, v0.d[0]
    ldr x1, =0x7fffffffffffffff
    cmp x0, x1
    b.ne fail
    mrs x0, fpsr
    tst x0, #(1 << 27)
    b.eq fail
    ldr x1, =0x8000000000000000
    dup v0.2d, x1
    msr fpsr, xzr
    sqdmlsl d0, s1, s2
    umov x0, v0.d[0]
    ldr x1, =0x8000000000000000
    cmp x0, x1
    b.ne fail
    mrs x0, fpsr
    tst x0, #(1 << 27)
    b.eq fail
    // check 6: vector + by-element widening SQDMLAL/SL negative acc
    // (pins oracle accumulator sign-extension; QC must stay clear)
    mov x21, #6
    mov w1, #-100
    dup v0.4s, w1
    mov w1, #6
    dup v1.8h, w1
    mov w1, #7
    dup v2.8h, w1
    msr fpsr, xzr
    sqdmlal v0.4s, v1.4h, v2.4h   // -16 per lane
    umov w0, v0.s[3]
    cmp w0, #-16
    b.ne fail
    mrs x0, fpsr
    tst x0, #(1 << 27)
    b.ne fail
    mov w1, #-100
    dup v0.4s, w1
    sqdmlsl v0.4s, v1.4h, v2.4h   // -184 per lane
    umov w0, v0.s[0]
    cmp w0, #-184
    b.ne fail
    mov w1, #-100
    dup v0.4s, w1
    sqdmlal v0.4s, v1.4h, v2.h[1] // by-element, -16 per lane
    umov w0, v0.s[2]
    cmp w0, #-16
    b.ne fail
    // check 7: scalar by-element SQDMLAL/SL/MULL H->S
    mov x21, #7
    mov w1, #-100
    dup v0.4s, w1
    mov w1, #6
    dup v1.8h, w1
    mov w1, #7
    dup v2.8h, w1
    sqdmlal s0, h1, v2.h[1]   // -16
    umov w0, v0.s[0]
    cmp w0, #-16
    b.ne fail
    umov x0, v0.d[1]
    cbnz x0, fail
    mov w1, #100
    dup v0.4s, w1
    sqdmlsl s0, h1, v2.h[3]   // 16
    umov w0, v0.s[0]
    cmp w0, #16
    b.ne fail
    sqdmull s0, h1, v2.h[7]   // 84
    umov w0, v0.s[0]
    cmp w0, #84
    b.ne fail
    ldr w1, =0x8000
    dup v1.8h, w1
    dup v2.8h, w1
    msr fpsr, xzr
    sqdmull s0, h1, v2.h[0]   // saturate INT32_MAX + QC
    umov w0, v0.s[0]
    ldr w1, =0x7fffffff
    cmp w0, w1
    b.ne fail
    mrs x0, fpsr
    tst x0, #(1 << 27)
    b.eq fail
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
    .align 4
bf_a: .hword 0x3f80, 0x4000, 0x4040, 0x4080, 0x40a0, 0x40c0, 0x40e0, 0x4100
      .hword 0x4100, 0x40e0, 0x40c0, 0x40a0, 0x4080, 0x4040, 0x4000, 0x3f80
s_acc: .word 0x3f800000, 0x40000000, 0x40400000, 0x40800000
bf_nan_a: .hword 0x7f80,0, 0x0000,0, 0x0001,0, 0x7fc0,0
          .hword 0x3f80,0, 0x7f80,0, 0x4000,0, 0x3f80,0
bf_snan_a: .hword 0x7f81,0, 0x3f80,0, 0x3f80,0, 0x3f80,0
           .hword 0x3f80,0, 0x3f80,0, 0x3f80,0, 0x3f80,0
