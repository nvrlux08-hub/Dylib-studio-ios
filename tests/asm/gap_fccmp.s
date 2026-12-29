// Coverage gap guest (2026-12-23 audit): FCCMP/FCCMPE S/D/H.
// Cond true -> FP compare sets NZCV; cond false -> NZCV = imm,
// no compare (no IOC even for signalling form + NaN). Signalling
// form raises IOC on NaN when cond holds; sNaN raises IOC in
// either form when cond holds. NZCV read back via mrs.
    .text
    .globl _start
_start:
    mov x19, x0
    msr fpsr, xzr
    adr x1, dvals
    ldr d1, [x1]              // 1.0
    ldr d2, [x1, #8]          // 2.0
    ldr s3, [x1, #16]         // 1.0f
    ldr s4, [x1, #20]         // 2.0f
    // check 1: cond true (mi after fcmp 1<2), compare less -> 1000
    mov x21, #1
    fcmp d1, d2               // N=1 Z=0 C=0 V=0
    fccmp d1, d2, #5, mi      // 1<2 -> NZCV=1000, not imm 0101
    mrs x0, nzcv
    lsr x0, x0, #28
    cmp x0, #8
    b.ne fail
    // check 2: cond false (pl), NZCV = imm 0101
    mov x21, #2
    fcmp d1, d2               // N=1 again (cmp above clobbered NZCV)
    fccmp d2, d1, #5, pl      // pl false (N=1) -> NZCV=0101
    mrs x0, nzcv
    lsr x0, x0, #28
    cmp x0, #5
    b.ne fail
    // check 3: S form, cond true (eq), compare greater -> 0010
    mov x21, #3
    cmp xzr, xzr              // Z=1 C=1
    fccmp s4, s3, #0, eq      // 2>1 -> NZCV=0010
    mrs x0, nzcv
    lsr x0, x0, #28
    cmp x0, #2
    b.ne fail
    // check 4: qNaN, cond true, non-signalling -> unordered 0011,
    // no IOC
    mov x21, #4
    ldr x0, =0x7ff8000000000000
    fmov d5, x0               // qNaN
    cmp xzr, xzr
    fccmp d5, d1, #0, eq
    mrs x0, nzcv
    lsr x0, x0, #28
    cmp x0, #3
    b.ne fail
    mrs x0, fpsr
    tst x0, #1
    b.ne fail
    // check 5: qNaN, cond false, signalling -> NZCV=imm, no IOC
    mov x21, #5
    mov x0, #1
    cmp x0, #0                // N=0 (pl true, mi false)
    fccmpe d5, d1, #9, mi     // mi false -> NZCV=1001, no compare
    mrs x0, nzcv
    lsr x0, x0, #28
    cmp x0, #9
    b.ne fail
    mrs x0, fpsr
    tst x0, #1
    b.ne fail
    // check 6: qNaN, cond true, signalling -> unordered + IOC
    mov x21, #6
    cmp xzr, xzr
    fccmpe d5, d1, #0, eq
    mrs x0, nzcv
    lsr x0, x0, #28
    cmp x0, #3
    b.ne fail
    mrs x0, fpsr
    tst x0, #1
    b.eq fail
    msr fpsr, xzr
    // check 7: sNaN, cond true, non-signalling -> unordered + IOC
    mov x21, #7
    ldr x0, =0x7ff0000000000001
    fmov d5, x0               // sNaN
    cmp xzr, xzr
    fccmp d5, d1, #0, eq
    mrs x0, nzcv
    lsr x0, x0, #28
    cmp x0, #3
    b.ne fail
    mrs x0, fpsr
    tst x0, #1
    b.eq fail
    msr fpsr, xzr
    // check 8: H form cond true (equal -> 0110) and false (imm)
    mov x21, #8
    adr x1, hvals
    ldr h1, [x1]              // 1.0h
    ldr h2, [x1, #2]          // 2.0h
    cmp xzr, xzr
    fccmp h1, h1, #0, eq      // equal -> NZCV=0110
    mrs x0, nzcv
    lsr x0, x0, #28
    cmp x0, #6
    b.ne fail
    cmp xzr, xzr              // Z=1 (cmp above clobbered NZCV)
    fccmpe h1, h2, #10, ne    // ne false (Z=1) -> NZCV=1010
    mrs x0, nzcv
    lsr x0, x0, #28
    cmp x0, #10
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
    .align 4
dvals: .double 1.0, 2.0
       .float 1.0, 2.0
hvals: .hword 0x3c00, 0x4000
