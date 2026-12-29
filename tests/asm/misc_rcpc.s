// Phase 3 misc: FJCVTZS, BFCVT, LDAPUR/STLUR, LDLAR/STLLR,
// DC ZVA, emulated EL0 sysreg constants. Native qemu has
// different CTR/DCZID/CNTFRQ values and a 512B DC ZVA block,
// so guest asserts only the common subset; DBT-vs-interp
// full-state compare checks exact emulated behavior.
    .text
    .globl _start
_start:
    mov x19, x0
    // check 1: FJCVTZS (JS ToInt32: modulo 2^32, NaN/inf -> 0)
    mov x21, #1
    adr x1, dvals
    ldr d0, [x1]
    .inst 0x1e7e0000          // fjcvtzs w0, d0 ; 1.9 -> 1
    cmp w0, #1
    b.ne fail
    ldr d0, [x1, #8]
    .inst 0x1e7e0000          // 3.0e9 -> -1294967296
    ldr w2, =-1294967296
    cmp w0, w2
    b.ne fail
    ldr d0, [x1, #16]
    .inst 0x1e7e0000          // NaN -> 0
    cbnz w0, fail
    ldr d0, [x1, #24]
    .inst 0x1e7e0000          // +inf -> 0
    cbnz w0, fail
    ldr d0, [x1, #32]
    .inst 0x1e7e0000          // -1.9 -> -1
    cmp w0, #-1
    b.ne fail
    // check 2: BFCVT
    mov x21, #2
    adr x1, fvals
    ldr s1, [x1]
    bfcvt h0, s1              // 1.5f -> bf16 0x3fc0
    umov w0, v0.h[0]
    ldr w2, =0x3fc0
    cmp w0, w2
    b.ne fail
    ldr s1, [x1, #4]
    bfcvt h0, s1              // -2.25f -> 0xc010
    umov w0, v0.h[0]
    ldr w2, =0xc010
    cmp w0, w2
    b.ne fail
    // check 3: STLUR/LDAPUR all sizes + sign-extending
    mov x21, #3
    add x1, x19, #0x400
    ldr x2, =0x1122334455667788
    stlur x2, [x1, #8]
    ldapur x0, [x1, #8]
    cmp x0, x2
    b.ne fail
    mov w2, #0xabcd
    stlurh w2, [x1, #-2]
    ldapurh w0, [x1, #-2]
    cmp w0, w2
    b.ne fail
    mov w2, #0x80
    stlurb w2, [x1, #3]
    ldapursb x0, [x1, #3]
    cmp x0, #-128
    b.ne fail
    ldr w2, =0x80000001
    stlur w2, [x1, #16]
    ldapursw x0, [x1, #16]
    ldr x2, =0xffffffff80000001
    cmp x0, x2
    b.ne fail
    ldapur w0, [x1, #16]
    ldr w2, =0x80000001
    cmp w0, w2
    b.ne fail
    mov w2, #0xff01
    stlurh w2, [x1, #20]
    ldapursh x0, [x1, #20]
    cmp x0, #-255
    b.ne fail
    // check 4: STLLR/LDLAR
    mov x21, #4
    add x1, x19, #0x400
    ldr x2, =0xdeadbeefcafef00d
    add x1, x1, #32
    stllr x2, [x1]
    ldlar x0, [x1]
    cmp x0, x2
    b.ne fail
    mov w2, #0x5a
    add x1, x1, #8
    stllrb w2, [x1]
    ldlarb w0, [x1]
    cmp w0, w2
    b.ne fail
    mov w2, #0x1234
    add x1, x1, #2
    stllrh w2, [x1]
    ldlarh w0, [x1]
    cmp w0, w2
    b.ne fail
    ldr w2, =0x89abcdef
    add x1, x1, #2
    stllr w2, [x1]
    ldlar w0, [x1]
    cmp w0, w2
    b.ne fail
    // check 5: DC ZVA zeroes its block (64B emulated, up to 512B
    // native qemu; align buffer to 512 so both cover +256/+312
    // and neither reaches +1023 regardless of scratch alignment)
    mov x21, #5
    add x1, x19, #0x400
    add x1, x1, #511
    and x1, x1, #-512
    mov x4, x1
    mov x2, #1024
    mov w3, #0xa5
1:  strb w3, [x1], #1
    subs x2, x2, #1
    b.ne 1b
    mov x1, x4
    add x2, x1, #264
    dc zva, x2
    ldr x0, [x1, #256]
    cbnz x0, fail
    ldr x0, [x1, #312]
    cbnz x0, fail
    ldrb w0, [x1, #1023]
    cmp w0, #0xa5
    b.ne fail
    // check 6: MRS constants (stored; exact values checked by
    // DBT-vs-interp compare, native values differ)
    mov x21, #6
    add x1, x19, #0x800
    mrs x0, ctr_el0
    str x0, [x1]
    cbz x0, fail
    mrs x0, dczid_el0
    str x0, [x1, #8]
    tst x0, #16               // DZP must be 0
    b.ne fail
    mrs x0, cntfrq_el0
    str x0, [x1, #16]
    cbz x0, fail
    // check 7: FRINT32Z/X, FRINT64Z/X (FEAT_FRINTTS, .inst)
    mov x21, #7
    adr x1, dvals2
    ldr d1, [x1]              // 1.9
    .inst 0x1e684020          // frint32z d0, d1 = 1.0
    fmov x0, d0
    ldr x2, =0x3ff0000000000000
    cmp x0, x2
    b.ne fail
    .inst 0x1e68c020          // frint32x d0, d1 = 2.0
    fmov x0, d0
    ldr x2, =0x4000000000000000
    cmp x0, x2
    b.ne fail
    ldr d1, [x1, #8]          // 2147483648.0
    .inst 0x1e684020          // frint32z overflow -> INT32_MIN
    fmov x0, d0
    ldr x2, =0xc1e0000000000000
    cmp x0, x2
    b.ne fail
    .inst 0x1e694020          // frint64z = 2147483648.0
    fmov x0, d0
    ldr x2, =0x41e0000000000000
    cmp x0, x2
    b.ne fail
    ldr d1, [x1, #16]         // -2.5
    .inst 0x1e69c020          // frint64x = -2.0 (ties even)
    fmov x0, d0
    ldr x2, =0xc000000000000000
    cmp x0, x2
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
dvals: .double 1.9, 3.0e9
    .quad 0x7ff8000000000000, 0x7ff0000000000000
    .double -1.9
fvals: .float 1.5, -2.25
dvals2: .double 1.9, 2147483648.0, -2.5
