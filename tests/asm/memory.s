// Loads/stores: addressing modes, sizes, sign-extend, pairs, literal,
// unaligned, writeback, register offset with extend/shift.
    .text
    .globl _start
_start:
    mov x19, x0                 // scratch base
    mov x21, #1
    ldr x0, =0x1122334455667788
    str x0, [x19, #64]
    ldr x1, [x19, #64]
    cmp x0, x1
    b.ne fail
    ldrb w1, [x19, #64]
    cmp w1, #0x88
    b.ne fail
    ldrh w1, [x19, #66]
    mov w2, #0x5566
    cmp w1, w2
    b.ne fail
    ldr w1, [x19, #68]
    ldr w2, =0x11223344
    cmp w1, w2
    b.ne fail
    mov x21, #2
    mov x0, #-128
    strb w0, [x19, #80]
    ldrsb x1, [x19, #80]
    cmp x1, #-128
    b.ne fail
    ldrsb w1, [x19, #80]
    ldr w2, =0xffffff80
    cmp w1, w2
    b.ne fail
    mov x0, #-32768
    strh w0, [x19, #82]
    ldrsh x1, [x19, #82]
    cmp x1, #-32768
    b.ne fail
    ldr x0, =-2147483648
    str w0, [x19, #84]
    ldrsw x1, [x19, #84]
    cmp x1, x0
    b.ne fail
    mov x21, #3
    // unscaled + negative offsets
    add x1, x19, #128
    ldr x0, =0xdeadbeef
    stur x0, [x1, #-8]
    ldur x2, [x1, #-8]
    cmp x0, x2
    b.ne fail
    mov x21, #4
    // pre/post index writeback
    add x1, x19, #128
    mov x0, #111
    str x0, [x1, #16]!
    add x2, x19, #144
    cmp x1, x2
    b.ne fail
    ldr x3, [x1], #8
    cmp x3, #111
    b.ne fail
    add x2, x19, #152
    cmp x1, x2
    b.ne fail
    mov x21, #5
    // register offset: lsl, uxtw, sxtw, sxtx
    ldr x0, =0xabcdef
    str x0, [x19, #160]
    mov x1, #20
    ldr x2, [x19, x1, lsl #3]   // scratch+160
    cmp x2, x0
    b.ne fail
    mov w1, #160
    ldr x2, [x19, w1, uxtw]
    cmp x2, x0
    b.ne fail
    add x3, x19, #168
    mov w1, #-8
    ldr x2, [x3, w1, sxtw]
    cmp x2, x0
    b.ne fail
    mov x1, #-8
    ldr x2, [x3, x1]
    cmp x2, x0
    b.ne fail
    mov x21, #6
    // unaligned access
    ldr x0, =0x0102030405060708
    str x0, [x19, #201]
    ldr x1, [x19, #201]
    cmp x0, x1
    b.ne fail
    ldrh w1, [x19, #203]
    mov w2, #0x0506
    cmp w1, w2
    b.ne fail
    mov x21, #7
    // pairs: stp/ldp signed, pre, post; ldpsw; w pair
    mov x0, #1001
    mov x1, #2002
    stp x0, x1, [x19, #256]
    ldp x2, x3, [x19, #256]
    cmp x2, #1001
    b.ne fail
    cmp x3, #2002
    b.ne fail
    add x4, x19, #256
    stp x0, x1, [x4, #-16]!
    add x5, x19, #240
    cmp x4, x5
    b.ne fail
    ldp x2, x3, [x4], #16
    cmp x2, #1001
    b.ne fail
    add x5, x19, #256
    cmp x4, x5
    b.ne fail
    mov w0, #-5
    mov w1, #7
    stp w0, w1, [x19, #240]
    ldpsw x2, x3, [x19, #240]
    cmp x2, #-5
    b.ne fail
    cmp x3, #7
    b.ne fail
    mov x21, #8
    // literal loads
    ldr x0, lit1
    ldr x1, =0x99aabbccddeeff00
    cmp x0, x1
    b.ne fail
    ldr w0, lit2
    ldr w1, =0x12345678
    cmp w0, w1
    b.ne fail
    ldrsw x0, lit3
    mov x1, #-12345
    cmp x0, x1
    b.ne fail
    mov x21, #9
    // FP/SIMD scalar + pair loads/stores
    ldr x0, =0x3ff8000000000000 // 1.5 double bits
    str x0, [x19, #288]
    ldr d0, [x19, #288]
    fmov x1, d0
    cmp x1, x0
    b.ne fail
    ldr x0, =0x1122334455667788
    ldr x1, =0x99aabbccddeeff00
    stp x0, x1, [x19, #304]
    ldp q0, q1, [x19, #304]
    umov x2, v0.d[0]
    cmp x2, x0
    b.ne fail
    umov x2, v0.d[1]
    cmp x2, x1
    b.ne fail
    stp q0, q1, [x19, #336]
    ldr x2, [x19, #344]
    cmp x2, x1
    b.ne fail
    mov x21, #10
    // byte/half/word stores don't disturb neighbours
    mov x0, #-1
    str x0, [x19, #400]
    strb wzr, [x19, #403]
    ldr x1, [x19, #400]
    ldr x2, =0xffffffff00ffffff
    cmp x1, x2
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
    .align 3
lit1: .quad 0x99aabbccddeeff00
lit2: .word 0x12345678
lit3: .word -12345
