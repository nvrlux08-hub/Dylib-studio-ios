// Integer DP: imm/reg/shifted/extended, logical, mov-wide, bitfield,
// extr, mul/div, crc, csel/ccmp/adc/sbc, clz/cls/rbit/rev, NZCV.
// Convention: x21 = current check id; fail returns it in x0.
    .text
    .globl _start
_start:
    mov x19, x0                 // scratch
    mov x21, #1
    mov x0, #40
    add x0, x0, #2
    cmp x0, #42
    b.ne fail
    mov x21, #2
    mov x0, #0x1234
    movk x0, #0x5678, lsl #16
    movk x0, #0x9abc, lsl #32
    movk x0, #0xdef0, lsl #48
    ldr x1, =0x56781234
    movk x1, #0xdef0, lsl #48
    movk x1, #0x9abc, lsl #32
    cmp x0, x1
    b.ne fail
    mov x21, #3
    movn x0, #0                 // -1
    cmn x0, #1                  // -1 + 1 = 0, C=1, Z=1
    b.ne fail
    b.cc fail
    mov x21, #4
    mov x0, #-5
    mov x1, #3
    adds x2, x0, x1             // -2, N=1, C=1, V=0
    b.pl fail
    b.vs fail
    cmp x2, #-2
    b.ne fail
    mov x21, #5
    ldr x0, =0x7fffffffffffffff
    adds x0, x0, #1             // overflow: N=1,V=1,C=0
    b.vc fail
    b.cs fail
    b.pl fail
    mov x21, #6
    mov w0, #-1
    adds w0, w0, #1             // 32-bit wrap to 0, Z=1,C=1; x0 zero-ext
    b.ne fail
    cmp x0, #0
    b.ne fail
    mov x21, #7
    ldr x0, =0xff00ff00ff00ff00
    and x1, x0, #0x0f0f0f0f0f0f0f0f
    ldr x2, =0x0f000f000f000f00
    cmp x1, x2
    b.ne fail
    mov x21, #8
    mov x0, #1
    orr x0, x0, #0x8000000000000000
    eor x0, x0, x0
    cmp x0, #0
    b.ne fail
    mov x21, #9
    ldr x0, =0x123456789abcdef0
    lsr x1, x0, #8
    ldr x2, =0x00123456789abcde
    cmp x1, x2
    b.ne fail
    mov x21, #10
    mov x0, #-256
    asr x1, x0, #4
    cmp x1, #-16
    b.ne fail
    mov x21, #11
    ldr x0, =0x8000000000000001
    ror x1, x0, #1
    ldr x2, =0xc000000000000000
    cmp x1, x2
    b.ne fail
    mov x21, #12
    ldr x0, =0x123456789abcdef0
    ubfx x1, x0, #8, #16        // 0xdef0? bits[23:8] = 0xbcde... check below
    mov x2, #0xbcde
    cmp x1, x2
    b.ne fail
    mov x21, #13
    mov x0, #0x80
    sxtb x1, w0
    cmp x1, #-128
    b.ne fail
    mov x21, #14
    mov x0, #0
    mov x1, #0xab
    bfi x0, x1, #8, #8          // 0xab00
    mov x1, #0xab00
    cmp x0, x1
    b.ne fail
    mov x21, #15
    ldr x0, =0x123456789abcdef0
    ldr x1, =0xfedcba9876543210
    extr x2, x0, x1, #16        // (x0 << 48) | (x1 >> 16)
    ldr x3, =0xdef0fedcba987654
    cmp x2, x3
    b.ne fail
    mov x21, #16
    ldr x0, =1234567
    ldr x1, =7654321
    mul x2, x0, x1
    ldr x3, =0x898324f6057     // 1234567*7654321
    cmp x2, x3
    b.ne fail
    mov x21, #17
    mov x0, #-100
    mov x1, #7
    sdiv x2, x0, x1             // -14
    cmp x2, #-14
    b.ne fail
    mov x21, #18
    mov x0, #100
    udiv x2, x0, xzr           // div by zero -> 0
    cmp x2, #0
    b.ne fail
    mov x21, #19
    ldr x0, =0x8000000000000000
    mov x1, #-1
    sdiv x2, x0, x1             // INT64_MIN / -1 -> INT64_MIN
    cmp x2, x0
    b.ne fail
    mov x21, #20
    mov w0, #0
    mov w1, #0x31               // '1'
    crc32b w0, w0, w1
    ldr w2, =0x51de003a         // crc32b init 0 of "1"
    cmp w0, w2
    b.ne fail
    mov x21, #21
    mov x0, #5
    mov x1, #9
    cmp x0, x1                  // 5-9: N=1,C=0
    csel x2, x0, x1, lt
    cmp x2, #5
    b.ne fail
    cmp x0, x1
    csinc x2, x0, x1, ge        // false -> x1+1 = 10
    cmp x2, #10
    b.ne fail
    cmp x0, x1
    csinv x2, x0, x1, ge        // false -> ~x1
    cmn x2, #10                 // ~9 + 10 = 0
    b.ne fail
    cmp x0, x1
    csneg x2, x0, x1, lt        // true -> x0
    cmp x2, #5
    b.ne fail
    mov x21, #22
    // ccmp: flags from cmp 5,9 (lt). ccmp x0,x1,#0,lt taken: 5-9 flags.
    // then ccmp with false cond sets nzcv = imm.
    mov x0, #5
    mov x1, #9
    cmp x0, x1
    ccmp x0, x1, #0, lt
    b.ge fail                   // still lt
    ccmp x0, x1, #0xa, ge       // not taken: NZCV = 1010 (N=1,Z=0,C=1,V=0)
    mrs x2, nzcv
    ldr x3, =0xa0000000
    cmp x2, x3
    b.ne fail
    mov x21, #23
    // adc/sbc: 128-bit add 0xffff...ff + 1
    mov x0, #-1
    mov x1, #0
    adds x2, x0, #1             // x2=0, C=1
    adc x3, x1, xzr             // x3=1
    cmp x2, #0
    b.ne fail
    cmp x3, #1
    b.ne fail
    mov x21, #24
    mov x0, #0
    subs x2, x0, #1             // -1, C=0
    sbc x3, x0, xzr             // 0 - 0 - (1-C) = -1
    cmp x3, #-1
    b.ne fail
    mov x21, #25
    ldr x0, =0x0000f00000000000
    clz x1, x0
    cmp x1, #16
    b.ne fail
    mov x0, #-16                // ...11110000: 60 leading ones
    cls x1, x0
    cmp x1, #59
    b.ne fail
    mov x21, #26
    ldr x0, =0x8000000000000001
    rbit x1, x0
    cmp x1, x0
    b.ne fail
    ldr x0, =0x0123456789abcdef
    rev x1, x0
    ldr x2, =0xefcdab8967452301
    cmp x1, x2
    b.ne fail
    rev16 x1, x0
    ldr x2, =0x23016745ab89efcd
    cmp x1, x2
    b.ne fail
    mov x21, #27
    // extended register add: x0 + sxtb(w1)
    mov x0, #100
    mov w1, #0x80               // -128 as byte
    add x2, x0, w1, sxtb
    cmp x2, #-28
    b.ne fail
    add x2, x0, w1, uxtb        // 100+128
    cmp x2, #228
    b.ne fail
    mov x21, #28
    // shifted register sub with asr
    mov x0, #1000
    mov x1, #-64
    sub x2, x0, x1, asr #2      // 1000 - (-16)
    cmp x2, #1016
    b.ne fail
    mov x21, #29
    // madd/msub, smaddl, umulh/smulh
    mov x0, #6
    mov x1, #7
    mov x2, #100
    madd x3, x0, x1, x2
    cmp x3, #142
    b.ne fail
    msub x3, x0, x1, x2
    cmp x3, #58
    b.ne fail
    mov w0, #-3
    mov w1, #4
    smaddl x3, w0, w1, x2       // 100 - 12
    cmp x3, #88
    b.ne fail
    mov x0, #-1
    mov x1, #-1
    umulh x3, x0, x1            // (2^64-1)^2 >> 64 = 2^64-2
    cmp x3, #-2
    b.ne fail
    smulh x3, x0, x1            // (-1 * -1) >> 64 = 0
    cmp x3, #0
    b.ne fail
    mov x21, #30
    // tst / ands flags: C=V=0
    mov x0, #0xf0
    tst x0, #0x0f
    b.ne fail                   // Z=1
    b.cs fail
    b.vs fail
    mov x21, #31
    // msr nzcv roundtrip
    ldr x0, =0x60000000         // Z=1,C=1
    msr nzcv, x0
    b.ne fail
    b.cc fail
    mrs x1, nzcv
    cmp x1, x0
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
