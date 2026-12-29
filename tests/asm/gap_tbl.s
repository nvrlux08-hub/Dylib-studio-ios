// Coverage gap guest (2026-12-23 audit): TBL/TBX AdvSIMD table
// lookup, 1-4 table regs, Q=0/Q=1, TBX dest preload, out-of-range
// index (TBL->0, TBX->keep), table-reg wrap mod 32. Base ARMv8.
    .text
    .globl _start
_start:
    mov x19, x0
    add x20, x19, #0x800
    // check 1: tbl 16b, 2 table regs (v4=0x00..0f, v5=0x10..1f),
    // index 31..16 -> result bytes 31..16
    mov x21, #1
    adr x1, tab0
    ld1 {v4.16b, v5.16b}, [x1]
    adr x1, idx1
    ldr q1, [x1]
    tbl v0.16b, {v4.16b-v5.16b}, v1.16b
    str q0, [x20]
    ldp x0, x1, [x20]
    ldr x2, =0x18191a1b1c1d1e1f
    cmp x0, x2
    b.ne fail
    ldr x2, =0x1011121314151617
    cmp x1, x2
    b.ne fail
    // check 2: tbl 8b, 1 table reg; index >=16 -> 0; upper zeroed
    mov x21, #2
    movi v0.16b, #0xaa
    adr x1, idx2
    ldr q1, [x1]
    tbl v0.8b, {v4.16b}, v1.8b
    str q0, [x20]
    ldp x0, x1, [x20]
    ldr x2, =0x0403020100000f00
    cmp x0, x2
    b.ne fail
    cbnz x1, fail
    // check 3: tbx 16b, 3 table regs (0..47); dest preset 0xaa,
    // out-of-range indices keep dest byte
    mov x21, #3
    adr x1, tab0
    ld1 {v4.16b, v5.16b, v6.16b}, [x1]
    movi v0.16b, #0xaa
    adr x1, idx3
    ldr q1, [x1]
    tbx v0.16b, {v4.16b-v6.16b}, v1.16b
    str q0, [x20]
    ldp x0, x1, [x20]
    ldr x2, =0x020120aa102f00aa
    cmp x0, x2
    b.ne fail
    ldr x2, =0x0a09080706050403
    cmp x1, x2
    b.ne fail
    // check 4: tbl 16b, 4 table regs wrapping v30,v31,v0,v1
    // (dest v0 is also a table reg; index v2)
    mov x21, #4
    adr x1, tab4
    ld1 {v30.16b, v31.16b}, [x1]
    add x1, x1, #32
    ld1 {v0.16b, v1.16b}, [x1]
    adr x1, idx4
    ldr q2, [x1]
    tbl v0.16b, {v30.16b-v1.16b}, v2.16b
    str q0, [x20]
    ldp x0, x1, [x20]
    ldr x2, =0x5f4f3f6f60504030
    cmp x0, x2
    b.ne fail
    ldr x2, =0x3e6e615141310000
    cmp x1, x2
    b.ne fail
    // check 5: tbx 8b, 4 table regs; upper half zeroed, keep dest
    mov x21, #5
    adr x1, tab0
    ld1 {v4.16b, v5.16b, v6.16b, v7.16b}, [x1]
    movi v0.16b, #0xaa
    adr x1, idx5
    ldr q1, [x1]
    tbx v0.8b, {v4.16b-v7.16b}, v1.8b
    str q0, [x20]
    ldp x0, x1, [x20]
    ldr x2, =0x0201aa203f10aa00
    cmp x0, x2
    b.ne fail
    cbnz x1, fail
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
tab0: .byte 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
      .byte 16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
      .byte 32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47
      .byte 48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63
idx1: .byte 31,30,29,28,27,26,25,24,23,22,21,20,19,18,17,16
idx2: .byte 0,15,16,255,1,2,3,4, 0,0,0,0,0,0,0,0
idx3: .byte 48,0,47,16,255,32,1,2,3,4,5,6,7,8,9,10
tab4: .byte 0x30,0x31,0x32,0x33,0x34,0x35,0x36,0x37
      .byte 0x38,0x39,0x3a,0x3b,0x3c,0x3d,0x3e,0x3f
      .byte 0x40,0x41,0x42,0x43,0x44,0x45,0x46,0x47
      .byte 0x48,0x49,0x4a,0x4b,0x4c,0x4d,0x4e,0x4f
      .byte 0x50,0x51,0x52,0x53,0x54,0x55,0x56,0x57
      .byte 0x58,0x59,0x5a,0x5b,0x5c,0x5d,0x5e,0x5f
      .byte 0x60,0x61,0x62,0x63,0x64,0x65,0x66,0x67
      .byte 0x68,0x69,0x6a,0x6b,0x6c,0x6d,0x6e,0x6f
idx4: .byte 0,16,32,48,63,15,31,47,64,255,1,17,33,49,62,14
idx5: .byte 0,64,16,63,32,255,1,2, 0,0,0,0,0,0,0,0
