// Coverage hardening 2026-12-23 fix 1: BFMLALB/BFMLALT by-element
// (Rm 4-bit, BF16 index M/L/H 0..7, Q = even/odd Vn lanes, dest 4S).
// Regression for the emit rm4 bug (docs/hardening-emit-patch.md,
// applied 2026-12-23): pre-fix emit treated bit20/M as Rm bit4 and
// corrupted odd indices / unpinned Rm (DBT leg failed check 1).
// march armv8.6-a+bf16. Expected values verified on qemu -cpu max.
    .text
    .globl _start
_start:
    mov x19, x0
    // check 1: BFMLALB by-element, index sweep 0..7
    // Vn even lanes 1,3,5,7; Vm[idx] = 8-idx
    mov x21, #1
    adr x1, bf_a
    ldr q1, [x1]              // bf16 1..8
    ldr q2, [x1, #16]         // bf16 8..1
    movi v0.4s, #0
    bfmlalb v0.4s, v1.8h, v2.h[0]   // 8,24,40,56
    umov w0, v0.s[0]
    ldr w1, =0x41000000       // 8f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    ldr w1, =0x42600000       // 56f
    cmp w0, w1
    b.ne fail
    movi v0.4s, #0
    bfmlalb v0.4s, v1.8h, v2.h[1]   // 7,21,35,49
    umov w0, v0.s[0]
    ldr w1, =0x40e00000       // 7f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    ldr w1, =0x42440000       // 49f
    cmp w0, w1
    b.ne fail
    movi v0.4s, #0
    bfmlalb v0.4s, v1.8h, v2.h[2]   // 6,18,30,42
    umov w0, v0.s[0]
    ldr w1, =0x40c00000       // 6f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    ldr w1, =0x42280000       // 42f
    cmp w0, w1
    b.ne fail
    movi v0.4s, #0
    bfmlalb v0.4s, v1.8h, v2.h[3]   // 5,15,25,35
    umov w0, v0.s[0]
    ldr w1, =0x40a00000       // 5f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    ldr w1, =0x420c0000       // 35f
    cmp w0, w1
    b.ne fail
    movi v0.4s, #0
    bfmlalb v0.4s, v1.8h, v2.h[4]   // 4,12,20,28
    umov w0, v0.s[0]
    ldr w1, =0x40800000       // 4f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    ldr w1, =0x41e00000       // 28f
    cmp w0, w1
    b.ne fail
    movi v0.4s, #0
    bfmlalb v0.4s, v1.8h, v2.h[5]   // 3,9,15,21
    umov w0, v0.s[0]
    ldr w1, =0x40400000       // 3f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    ldr w1, =0x41a80000       // 21f
    cmp w0, w1
    b.ne fail
    movi v0.4s, #0
    bfmlalb v0.4s, v1.8h, v2.h[6]   // 2,6,10,14
    umov w0, v0.s[0]
    ldr w1, =0x40000000       // 2f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    ldr w1, =0x41600000       // 14f
    cmp w0, w1
    b.ne fail
    movi v0.4s, #0
    bfmlalb v0.4s, v1.8h, v2.h[7]   // 1,3,5,7
    umov w0, v0.s[0]
    ldr w1, =0x3f800000       // 1f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    ldr w1, =0x40e00000       // 7f
    cmp w0, w1
    b.ne fail
    // check 2: BFMLALT by-element (odd Vn lanes 2,4,6,8)
    mov x21, #2
    movi v0.4s, #0
    bfmlalt v0.4s, v1.8h, v2.h[1]   // Vm=7: 14,28,42,56
    umov w0, v0.s[0]
    ldr w1, =0x41600000       // 14f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    ldr w1, =0x42600000       // 56f
    cmp w0, w1
    b.ne fail
    movi v0.4s, #0
    bfmlalt v0.4s, v1.8h, v2.h[6]   // Vm=2: 4,8,12,16
    umov w0, v0.s[0]
    ldr w1, =0x40800000       // 4f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    ldr w1, =0x41800000       // 16f
    cmp w0, w1
    b.ne fail
    movi v0.4s, #0
    bfmlalt v0.4s, v1.8h, v2.h[0]   // Vm=8: 16,32,48,64
    umov w0, v0.s[3]
    ldr w1, =0x42800000       // 64f
    cmp w0, w1
    b.ne fail
    // check 3: accumulator preload
    mov x21, #3
    adr x1, s_acc
    ldr q0, [x1]              // 1f,2f,3f,4f
    adr x1, bf_a
    ldr q1, [x1]
    ldr q2, [x1, #16]
    bfmlalb v0.4s, v1.8h, v2.h[0]   // 9,26,43,60
    umov w0, v0.s[0]
    ldr w1, =0x41100000       // 9f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    ldr w1, =0x42700000       // 60f
    cmp w0, w1
    b.ne fail
    // check 4: unpinned Rm (v10, borrow path) + unpinned rd/rn
    mov x21, #4
    adr x1, bf_a
    ldr q1, [x1]
    ldr q10, [x1, #16]
    movi v0.4s, #0
    bfmlalb v0.4s, v1.8h, v10.h[5]  // Vm=3: 3,9,15,21
    umov w0, v0.s[0]
    ldr w1, =0x40400000       // 3f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    ldr w1, =0x41a80000       // 21f
    cmp w0, w1
    b.ne fail
    adr x1, bf_a
    ldr q21, [x1]
    ldr q10, [x1, #16]
    movi v20.4s, #0
    bfmlalt v20.4s, v21.8h, v10.h[7] // Vm=1: 2,4,6,8
    umov w0, v20.s[0]
    ldr w1, =0x40000000       // 2f
    cmp w0, w1
    b.ne fail
    umov w0, v20.s[3]
    ldr w1, =0x41000000       // 8f
    cmp w0, w1
    b.ne fail
    // check 5: inf element broadcast + FPSR.IOC
    // Vn even inf,0,denorm,qNaN; Vm.h[2] = inf
    mov x21, #5
    adr x1, bf_nan_a
    ldr q1, [x1]
    ldr q2, [x1, #16]
    movi v0.4s, #0
    msr fpsr, xzr
    bfmlalb v0.4s, v1.8h, v2.h[2]
    umov w0, v0.s[0]
    ldr w1, =0x7f800000       // inf*inf
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[1]
    ldr w1, =0x7fffffff       // 0*inf qNaN; sign host-defined in
    and w0, w0, w1            // x86 oracle vs ARM default NaN
    ldr w1, =0x7fc00000
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[2]
    ldr w1, =0x7f800000       // denorm*inf
    cmp w0, w1
    b.ne fail
    mrs x0, fpsr
    tst x0, #1                // IOC
    b.eq fail
    movi v0.4s, #0            // clear NaN-sign host difference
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
