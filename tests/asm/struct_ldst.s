// AdvSIMD structure load/store variants: multi LD1-LD4/ST1-ST4
// (1-4 regs, B/H/S/D arrangements, post-index imm/reg), single-lane
// LD1-LD4/ST1-ST4 (B/H/S/D lanes), replicate LD1R-LD4R.
// simd.s only had LD1 2-reg, LD2 16b, LD1R 4s, LD1/ST1 B-lane.
// Pattern: byte i at scratch+0x1000+i. march armv8-a.
    .text
    .globl _start
_start:
    mov x19, x0
    add x20, x19, #0x1000       // src pattern
    add x22, x19, #0x800        // dst buffer
    mov x0, #0
1:  strb w0, [x20, x0]
    add x0, x0, #1
    cmp x0, #256
    b.lt 1b
    mov x0, #0
    mov w1, #0xee
2:  strb w1, [x22, x0]
    add x0, x0, #1
    cmp x0, #256
    b.lt 2b
    // ---- multi LD1 arrangements ----
    mov x21, #1
    ld1 {v0.16b}, [x20]
    umov w0, v0.b[15]
    cmp w0, #15
    b.ne fail
    movi v0.16b, #0xff
    ld1 {v0.8b}, [x20]          // upper half zeroed
    umov w0, v0.b[7]
    cmp w0, #7
    b.ne fail
    umov w0, v0.b[8]
    cmp w0, #0
    b.ne fail
    ld1 {v0.4s}, [x20]
    umov w0, v0.s[1]
    ldr w1, =0x07060504
    cmp w0, w1
    b.ne fail
    ld1 {v0.2d}, [x20]
    umov x0, v0.d[1]
    ldr x1, =0x0f0e0d0c0b0a0908
    cmp x0, x1
    b.ne fail
    movi v0.16b, #0xff
    ld1 {v0.1d}, [x20]
    umov x0, v0.d[0]
    ldr x1, =0x0706050403020100
    cmp x0, x1
    b.ne fail
    umov x0, v0.d[1]
    cmp x0, #0
    b.ne fail
    mov x21, #2
    // LD1 2/3/4 regs + ST1 roundtrip
    ld1 {v0.16b, v1.16b}, [x20]
    umov w0, v1.b[0]
    cmp w0, #16
    b.ne fail
    ld1 {v0.16b, v1.16b, v2.16b}, [x20]
    umov w0, v2.b[15]
    cmp w0, #47
    b.ne fail
    ld1 {v0.16b, v1.16b, v2.16b, v3.16b}, [x20]
    umov w0, v3.b[0]
    cmp w0, #48
    b.ne fail
    st1 {v0.16b, v1.16b, v2.16b, v3.16b}, [x22]
    ldr x0, [x22, #56]
    ldr x1, [x20, #56]
    cmp x0, x1
    b.ne fail
    ldrb w0, [x22, #64]         // untouched dst byte
    cmp w0, #0xee
    b.ne fail
    mov x21, #3
    // post-index imm + reg, multi
    mov x1, x20
    ld1 {v0.8b, v1.8b}, [x1], #16
    sub x0, x1, x20
    cmp x0, #16
    b.ne fail
    umov w0, v1.b[7]
    cmp w0, #15
    b.ne fail
    mov x1, x20
    mov x2, #48
    ld1 {v0.16b, v1.16b, v2.16b}, [x1], x2
    sub x0, x1, x20
    cmp x0, #48
    b.ne fail
    mov x1, x22
    st1 {v0.16b, v1.16b}, [x1], #32
    sub x0, x1, x22
    cmp x0, #32
    b.ne fail
    mov x21, #4
    // ---- LD2/ST2 deinterleave/interleave ----
    ld2 {v0.16b, v1.16b}, [x20] // v0 even bytes, v1 odd
    umov w0, v0.b[0]
    cmp w0, #0
    b.ne fail
    umov w0, v0.b[1]
    cmp w0, #2
    b.ne fail
    umov w0, v1.b[0]
    cmp w0, #1
    b.ne fail
    umov w0, v1.b[15]
    cmp w0, #31
    b.ne fail
    st2 {v0.16b, v1.16b}, [x22]
    ldr x0, [x22]
    ldr x1, [x20]
    cmp x0, x1
    b.ne fail
    ldr x0, [x22, #24]
    ldr x1, [x20, #24]
    cmp x0, x1
    b.ne fail
    mov x21, #5
    ld2 {v0.8h, v1.8h}, [x20]   // h lanes alternate
    umov w0, v0.h[1]
    mov w1, #0x0504
    cmp w0, w1
    b.ne fail
    umov w0, v1.h[0]
    mov w1, #0x0302
    cmp w0, w1
    b.ne fail
    ld2 {v0.4s, v1.4s}, [x20]
    umov w0, v0.s[1]
    ldr w1, =0x0b0a0908
    cmp w0, w1
    b.ne fail
    umov w0, v1.s[0]
    ldr w1, =0x07060504
    cmp w0, w1
    b.ne fail
    ld2 {v0.2d, v1.2d}, [x20]
    umov x0, v1.d[1]
    ldr x1, =0x1f1e1d1c1b1a1918
    cmp x0, x1
    b.ne fail
    mov x1, x20
    ld2 {v0.16b, v1.16b}, [x1], #32
    sub x0, x1, x20
    cmp x0, #32
    b.ne fail
    mov x21, #6
    // ---- LD3/ST3, LD4/ST4 ----
    ld3 {v0.16b, v1.16b, v2.16b}, [x20]
    umov w0, v0.b[1]            // byte 3
    cmp w0, #3
    b.ne fail
    umov w0, v1.b[1]            // byte 4
    cmp w0, #4
    b.ne fail
    umov w0, v2.b[0]            // byte 2
    cmp w0, #2
    b.ne fail
    umov w0, v2.b[15]           // byte 47
    cmp w0, #47
    b.ne fail
    st3 {v0.16b, v1.16b, v2.16b}, [x22]
    ldr x0, [x22, #40]
    ldr x1, [x20, #40]
    cmp x0, x1
    b.ne fail
    mov x1, x20
    ld3 {v0.4s, v1.4s, v2.4s}, [x1], #48
    sub x0, x1, x20
    cmp x0, #48
    b.ne fail
    umov w0, v1.s[0]            // bytes 4..7
    ldr w1, =0x07060504
    cmp w0, w1
    b.ne fail
    mov x21, #7
    ld4 {v0.8h, v1.8h, v2.8h, v3.8h}, [x20]
    umov w0, v0.h[1]            // bytes 8,9
    mov w1, #0x0908
    cmp w0, w1
    b.ne fail
    umov w0, v3.h[0]            // bytes 6,7
    mov w1, #0x0706
    cmp w0, w1
    b.ne fail
    st4 {v0.8h, v1.8h, v2.8h, v3.8h}, [x22]
    ldr x0, [x22, #56]
    ldr x1, [x20, #56]
    cmp x0, x1
    b.ne fail
    mov x1, x22
    mov x2, #64
    st4 {v0.16b, v1.16b, v2.16b, v3.16b}, [x1], x2
    sub x0, x1, x22
    cmp x0, #64
    b.ne fail
    ld4 {v0.2d, v1.2d, v2.2d, v3.2d}, [x20]
    umov x0, v2.d[0]            // bytes 16..23
    ldr x1, =0x1716151413121110
    cmp x0, x1
    b.ne fail
    mov x21, #8
    // ---- single-lane LD1 B/H/S/D, other lanes preserved ----
    movi v0.16b, #0xaa
    add x1, x20, #5
    ld1 {v0.b}[5], [x1]         // byte 5 into lane 5
    umov w0, v0.b[5]
    cmp w0, #5
    b.ne fail
    umov w0, v0.b[4]
    cmp w0, #0xaa
    b.ne fail
    movi v0.16b, #0xaa
    add x1, x20, #6
    ld1 {v0.h}[3], [x1]         // bytes 6,7 into h lane 3
    umov w0, v0.h[3]
    mov w1, #0x0706
    cmp w0, w1
    b.ne fail
    umov w0, v0.b[0]
    cmp w0, #0xaa
    b.ne fail
    movi v0.16b, #0xaa
    add x1, x20, #8
    ld1 {v0.s}[2], [x1]
    umov w0, v0.s[2]
    ldr w1, =0x0b0a0908
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[0]
    ldr w1, =0xaaaaaaaa
    cmp w0, w1
    b.ne fail
    movi v0.16b, #0xaa
    add x1, x20, #16
    ld1 {v0.d}[1], [x1]
    umov x0, v0.d[1]
    ldr x1, =0x1716151413121110
    cmp x0, x1
    b.ne fail
    umov x0, v0.d[0]
    ldr x1, =0xaaaaaaaaaaaaaaaa
    cmp x0, x1
    b.ne fail
    mov x21, #9
    // ---- single-lane LD2/LD3/LD4 ----
    movi v0.16b, #0xaa
    movi v1.16b, #0xbb
    add x1, x20, #10
    ld2 {v0.b, v1.b}[5], [x1]   // bytes 10,11
    umov w0, v0.b[5]
    cmp w0, #10
    b.ne fail
    umov w0, v1.b[5]
    cmp w0, #11
    b.ne fail
    umov w0, v0.b[6]
    cmp w0, #0xaa
    b.ne fail
    umov w0, v1.b[4]
    cmp w0, #0xbb
    b.ne fail
    movi v0.16b, #0
    movi v1.16b, #0
    movi v2.16b, #0
    add x1, x20, #20
    ld3 {v0.h, v1.h, v2.h}[3], [x1] // h at 20,22,24
    umov w0, v0.h[3]
    mov w1, #0x1514
    cmp w0, w1
    b.ne fail
    umov w0, v1.h[3]
    mov w1, #0x1716
    cmp w0, w1
    b.ne fail
    umov w0, v2.h[3]
    mov w1, #0x1918
    cmp w0, w1
    b.ne fail
    movi v0.16b, #0
    movi v1.16b, #0
    movi v2.16b, #0
    movi v3.16b, #0
    add x1, x20, #32
    ld4 {v0.s, v1.s, v2.s, v3.s}[2], [x1] // s at 32,36,40,44
    umov w0, v0.s[2]
    ldr w1, =0x23222120
    cmp w0, w1
    b.ne fail
    umov w0, v3.s[2]
    ldr w1, =0x2f2e2d2c
    cmp w0, w1
    b.ne fail
    movi v0.16b, #0
    movi v1.16b, #0
    add x1, x20, #64
    ld2 {v0.d, v1.d}[1], [x1]   // d at 64,72
    umov x0, v0.d[1]
    ldr x1, =0x4746454443424140
    cmp x0, x1
    b.ne fail
    umov x0, v1.d[1]
    ldr x1, =0x4f4e4d4c4b4a4948
    cmp x0, x1
    b.ne fail
    mov x21, #10
    // single-lane post-index imm/reg
    mov x1, x20
    ld2 {v0.b, v1.b}[0], [x1], #2
    sub x0, x1, x20
    cmp x0, #2
    b.ne fail
    mov x1, x20
    mov x2, #12
    ld3 {v0.h, v1.h, v2.h}[1], [x1], x2
    sub x0, x1, x20
    cmp x0, #12
    b.ne fail
    mov x1, x20
    ld4 {v0.s, v1.s, v2.s, v3.s}[0], [x1], #16
    sub x0, x1, x20
    cmp x0, #16
    b.ne fail
    mov x21, #11
    // ---- single-lane ST1-ST4 ----
    ld1 {v0.16b}, [x20]         // bytes 0..15
    add x1, x22, #128
    st1 {v0.b}[9], [x1]
    ldrb w0, [x1]
    cmp w0, #9
    b.ne fail
    ld2 {v0.16b, v1.16b}, [x20] // v0 even, v1 odd
    add x1, x22, #132
    st2 {v0.b, v1.b}[3], [x1]   // v0.b3=6, v1.b3=7
    ldrb w0, [x1]
    cmp w0, #6
    b.ne fail
    ldrb w0, [x1, #1]
    cmp w0, #7
    b.ne fail
    ld3 {v0.16b, v1.16b, v2.16b}, [x20]
    add x1, x22, #136
    st3 {v0.h, v1.h, v2.h}[2], [x1]
    // v0.h2 = bytes 12,15; v1.h2 = 13,16; v2.h2 = 14,17
    ldrh w0, [x1]
    mov w2, #0x0f0c
    cmp w0, w2
    b.ne fail
    ldrh w0, [x1, #2]
    mov w2, #0x100d
    cmp w0, w2
    b.ne fail
    ldrh w0, [x1, #4]
    mov w2, #0x110e
    cmp w0, w2
    b.ne fail
    ld4 {v0.16b, v1.16b, v2.16b, v3.16b}, [x20]
    add x1, x22, #144
    st4 {v0.s, v1.s, v2.s, v3.s}[1], [x1], #16
    sub x0, x1, x22
    cmp x0, #160
    b.ne fail
    add x1, x22, #144
    ldr w0, [x1]                // v0.s1 = bytes 16,20,24,28
    ldr w2, =0x1c181410
    cmp w0, w2
    b.ne fail
    ldr w0, [x1, #12]           // v3.s1 = bytes 19,23,27,31
    ldr w2, =0x1f1b1713
    cmp w0, w2
    b.ne fail
    mov x21, #12
    // ---- replicate LD1R-LD4R ----
    add x1, x20, #4
    ld1r {v0.4s}, [x1]          // s bytes 4..7 everywhere
    umov w0, v0.s[3]
    ldr w1, =0x07060504
    cmp w0, w1
    b.ne fail
    ld1r {v0.16b}, [x20]        // byte 0
    umov w0, v0.b[15]
    cmp w0, #0
    b.ne fail
    add x1, x20, #2
    ld1r {v0.8h}, [x1]          // h bytes 2,3
    umov w0, v0.h[7]
    mov w1, #0x0302
    cmp w0, w1
    b.ne fail
    ld1r {v0.2d}, [x20]
    umov x0, v0.d[1]
    ldr x1, =0x0706050403020100
    cmp x0, x1
    b.ne fail
    mov x21, #13
    mov x1, x20
    ld2r {v0.4s, v1.4s}, [x1], #8 // s0 -> v0, s1 -> v1, ptr += 8
    sub x0, x1, x20
    cmp x0, #8
    b.ne fail
    umov w0, v0.s[2]
    ldr w1, =0x03020100
    cmp w0, w1
    b.ne fail
    umov w0, v1.s[2]
    ldr w1, =0x07060504
    cmp w0, w1
    b.ne fail
    mov x1, x20
    ld3r {v0.8h, v1.8h, v2.8h}, [x1], #6
    sub x0, x1, x20
    cmp x0, #6
    b.ne fail
    umov w0, v0.h[5]
    mov w1, #0x0100
    cmp w0, w1
    b.ne fail
    umov w0, v1.h[5]
    mov w1, #0x0302
    cmp w0, w1
    b.ne fail
    umov w0, v2.h[5]
    mov w1, #0x0504
    cmp w0, w1
    b.ne fail
    mov x1, x20
    mov x2, #40
    ld4r {v0.16b, v1.16b, v2.16b, v3.16b}, [x1], x2
    sub x0, x1, x20
    cmp x0, #40
    b.ne fail
    umov w0, v0.b[9]
    cmp w0, #0
    b.ne fail
    umov w0, v1.b[9]
    cmp w0, #1
    b.ne fail
    umov w0, v2.b[9]
    cmp w0, #2
    b.ne fail
    umov w0, v3.b[9]
    cmp w0, #3
    b.ne fail
    mov x1, x20
    ld4r {v0.2d, v1.2d, v2.2d, v3.2d}, [x1], #32
    sub x0, x1, x20
    cmp x0, #32
    b.ne fail
    umov x0, v3.d[1]            // d bytes 24..31
    ldr x1, =0x1f1e1d1c1b1a1918
    cmp x0, x1
    b.ne fail
    umov x0, v0.d[0]
    ldr x1, =0x0706050403020100
    cmp x0, x1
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
