// Coverage gap guest (2026-12-23 audit): MVNI modified-immediate
// MSL forms (cmode=1100/1101, op=1) -- valid base ARMv8, was
// wrongly trapped as reserved in decoder + interpreter.
// MVNI lane = ~(imm<<shift | mask(shift)) for MSL.
    .text
    .globl _start
_start:
    mov x19, x0
    add x20, x19, #0x800
    // check 1: mvni 2s #0xf msl #8 -> ~(0xf00|0xff) = 0xfffff000,
    // Q=0 upper half zeroed, dest overwritten (preset 0xff..)
    mov x21, #1
    movi v3.16b, #0xff
    mvni v3.2s, #0xf, msl #8
    str q3, [x20]
    ldp x0, x1, [x20]
    ldr x2, =0xfffff000fffff000
    cmp x0, x2
    b.ne fail
    cbnz x1, fail
    // check 2: mvni 4s #0xf msl #16 -> ~(0xf0000|0xffff)=0xfff00000
    mov x21, #2
    mvni v3.4s, #0xf, msl #16
    str q3, [x20]
    ldp x0, x1, [x20]
    ldr x2, =0xfff00000fff00000
    cmp x0, x2
    b.ne fail
    cmp x1, x2
    b.ne fail
    // check 3: mvni 2s #0xab lsl #8 -> ~0xab00 = 0xffff54ff
    mov x21, #3
    mvni v3.2s, #0xab, lsl #8
    umov w0, v3.s[0]
    ldr w2, =0xffff54ff
    cmp w0, w2
    b.ne fail
    // check 4: movi 2s #0xf msl #8 -> 0x00000fff (MSL sanity)
    mov x21, #4
    movi v3.2s, #0xf, msl #8
    umov w0, v3.s[1]
    ldr w2, =0x00000fff
    cmp w0, w2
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
