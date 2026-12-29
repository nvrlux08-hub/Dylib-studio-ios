// FP16 SIMD + dot-product + FCMA + RDM + BF16/I8MM differential
// guest (Phase 3). Exact values only (no estimate lanes, no
// double-rounding-sensitive results). march armv8.6-a+fp16+bf16+
// i8mm+dotprod+fcma+rdm.
    .text
    .globl _start
_start:
    mov x19, x0
    // check 1: FP16 arith 4h: (1.5+2.25)=3.75, mul, fmla, fdiv
    mov x21, #1
    adr x1, h_a
    ldr q0, [x1]              // 1.5, 2.0, -1.0, 0.5
    ldr q1, [x1, #16]         // 2.25, 3.0, 4.0, 0.25
    fadd v2.4h, v0.4h, v1.4h  // 3.75, 5, 3, 0.75
    umov w0, v2.h[0]
    ldr w1, =0x4380           // 3.75
    cmp w0, w1
    b.ne fail
    umov w0, v2.h[3]
    ldr w1, =0x3a00           // 0.75
    cmp w0, w1
    b.ne fail
    fmul v2.4h, v0.4h, v1.4h  // 3.375, 6, -4, 0.125
    umov w0, v2.h[1]
    ldr w1, =0x4600           // 6.0
    cmp w0, w1
    b.ne fail
    fmla v2.4h, v0.4h, v1.4h  // += a*b: 6.75, 12, -8, 0.25
    umov w0, v2.h[2]
    ldr w1, =0xc800           // -8.0
    cmp w0, w1
    b.ne fail
    fdiv v2.4h, v1.4h, v0.4h  // 1.5, 1.5, -4, 0.5
    umov w0, v2.h[0]
    ldr w1, =0x3e00           // 1.5
    cmp w0, w1
    b.ne fail
    fmax v2.4h, v0.4h, v1.4h
    umov w0, v2.h[2]
    ldr w1, =0x4400           // 4.0
    cmp w0, w1
    b.ne fail
    fcmeq v2.4h, v0.4h, v0.4h
    umov w0, v2.h[0]
    ldr w1, =0xffff
    cmp w0, w1
    b.ne fail
    // check 2: FP16 two-misc: fabs/fsqrt/frintn/fcvtns/scvtf/fcmeq0
    mov x21, #2
    adr x1, h_a
    ldr q0, [x1]
    fabs v2.4h, v0.4h
    umov w0, v2.h[2]
    ldr w1, =0x3c00           // 1.0
    cmp w0, w1
    b.ne fail
    fsqrt v2.4h, v1.4h        // v1 = 2.25.. sqrt lane0 = 1.5
    adr x1, h_b
    ldr q1, [x1]
    fsqrt v2.4h, v1.4h
    umov w0, v2.h[0]
    ldr w1, =0x3e00
    cmp w0, w1
    b.ne fail
    frintn v2.4h, v0.4h       // 1.5->2, 2->2, -1->-1, 0.5->0
    umov w0, v2.h[0]
    ldr w1, =0x4000           // 2.0
    cmp w0, w1
    b.ne fail
    umov w0, v2.h[3]
    cbnz w0, fail
    fcvtns v2.4h, v0.4h       // 2,2,-1,0
    smov w0, v2.h[2]
    cmp w0, #-1
    b.ne fail
    movi v2.4h, #3
    scvtf v2.4h, v2.4h
    umov w0, v2.h[0]
    ldr w1, =0x4200           // 3.0
    cmp w0, w1
    b.ne fail
    fcmeq v2.4h, v0.4h, #0.0
    umov w0, v2.h[0]
    cbnz w0, fail
    // check 3: FCVTN/FCVTL/BFCVTN + fixed-point H
    mov x21, #3
    adr x1, s_a
    ldr q0, [x1]              // 1.5f, 2.5f, -0.5f, 100f
    fcvtn v2.4h, v0.4s
    umov w0, v2.h[1]
    ldr w1, =0x4100           // 2.5
    cmp w0, w1
    b.ne fail
    fcvtl v3.4s, v2.4h
    umov w0, v3.s[3]
    ldr w1, =0x42c80000       // 100f
    cmp w0, w1
    b.ne fail
    bfcvtn v2.4h, v0.4s
    umov w0, v2.h[0]
    ldr w1, =0x3fc0           // bf16 1.5
    cmp w0, w1
    b.ne fail
    movi v2.4h, #24
    scvtf v2.4h, v2.4h, #3    // 24/8 = 3.0
    umov w0, v2.h[0]
    ldr w1, =0x4200
    cmp w0, w1
    b.ne fail
    adr x1, h_a
    ldr q0, [x1]
    fcvtzs v2.4h, v0.4h, #1   // 1.5*2=3, 2*2=4, -2, 1
    smov w0, v2.h[0]
    cmp w0, #3
    b.ne fail
    smov w0, v2.h[2]
    cmp w0, #-2
    b.ne fail
    // check 4: FP16 across + scalar pair
    mov x21, #4
    adr x1, h_8
    ldr q0, [x1]              // 1..8 as half
    fmaxv h0, v0.8h
    umov w0, v0.h[0]
    ldr w1, =0x4800           // 8.0
    cmp w0, w1
    b.ne fail
    adr x1, h_8
    ldr q0, [x1]
    fminnmv h0, v0.8h
    umov w0, v0.h[0]
    ldr w1, =0x3c00           // 1.0
    cmp w0, w1
    b.ne fail
    adr x1, h_8
    ldr q0, [x1]
    faddp h0, v0.2h           // 1+2=3
    umov w0, v0.h[0]
    ldr w1, =0x4200
    cmp w0, w1
    b.ne fail
    // check 5: SDOT/UDOT/USDOT + by-element
    mov x21, #5
    adr x1, b_a
    ldr q1, [x1]              // bytes 1..16
    ldr q2, [x1, #16]         // bytes 16..1
    movi v0.4s, #100
    sdot v0.4s, v1.16b, v2.16b
    // lane0: 1*16+2*15+3*14+4*13=140 -> 240
    umov w0, v0.s[0]
    cmp w0, #240
    b.ne fail
    movi v0.4s, #0
    udot v0.4s, v1.16b, v2.16b
    umov w0, v0.s[3]
    // lane3: 13*4+14*3+15*2+16*1=140
    cmp w0, #140
    b.ne fail
    movi v0.4s, #0
    sdot v0.4s, v1.16b, v2.4b[1]
    umov w0, v0.s[0]
    // v2 group1 bytes 12,11,10,9: 1*12+2*11+3*10+4*9=100
    cmp w0, #100
    b.ne fail
    movi v1.16b, #255         // -1 signed / 255 unsigned
    movi v2.16b, #2
    movi v0.4s, #0
    usdot v0.4s, v1.16b, v2.16b  // 255*2*4=2040
    umov w0, v0.s[0]
    ldr w1, =2040
    cmp w0, w1
    b.ne fail
    movi v0.4s, #0
    sudot v0.4s, v1.16b, v2.4b[0] // -1*2*4=-8
    umov w0, v0.s[0]
    cmp w0, #-8
    b.ne fail
    // check 6: SMMLA/UMMLA/USMMLA
    mov x21, #6
    movi v1.16b, #1
    movi v2.16b, #2
    movi v0.4s, #10
    smmla v0.4s, v1.16b, v2.16b  // 10 + 8*2 = 26 each
    umov w0, v0.s[3]
    cmp w0, #26
    b.ne fail
    movi v1.16b, #255
    movi v0.4s, #0
    ummla v0.4s, v1.16b, v2.16b  // 255*2*8=4080
    umov w0, v0.s[0]
    ldr w1, =4080
    cmp w0, w1
    b.ne fail
    movi v0.4s, #0
    usmmla v0.4s, v1.16b, v2.16b // 255 * 2 * 8 (vm signed +2)
    umov w0, v0.s[0]
    cmp w0, w1
    b.ne fail
    // check 7: FCMLA/FCADD (S and H, vector + element)
    mov x21, #7
    adr x1, c_a
    ldr q1, [x1]              // (1,2),(3,4) S
    ldr q2, [x1, #16]         // (5,6),(7,8) S
    movi v0.4s, #0
    fcmla v0.4s, v1.4s, v2.4s, #0
    // partial product: (1*5, 1*6), (3*7, 3*8) = 5,6,21,24
    umov w0, v0.s[0]
    ldr w1, =0x40a00000       // 5f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    ldr w1, =0x41c00000       // 24f
    cmp w0, w1
    b.ne fail
    fcmla v0.4s, v1.4s, v2.4s, #90
    // += (-2*6, 2*5), (-4*8, 4*7) -> -7,16,-11,52 (full product)
    umov w0, v0.s[0]
    ldr w1, =0xc0e00000       // -7f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    ldr w1, =0x42500000       // 52f
    cmp w0, w1
    b.ne fail
    movi v0.4s, #0
    fcmla v0.4s, v1.4s, v2.s[1], #90
    // elem pair (7,8): (-2*8, 2*7) = -16,14
    umov w0, v0.s[0]
    ldr w1, =0xc1800000       // -16f
    cmp w0, w1
    b.ne fail
    fcadd v0.4s, v1.4s, v2.4s, #90
    // (1-6, 2+5) = (-5,7)
    umov w0, v0.s[0]
    ldr w1, =0xc0a00000       // -5f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[1]
    ldr w1, =0x40e00000       // 7f
    cmp w0, w1
    b.ne fail
    adr x1, c_h
    ldr q1, [x1]              // (1,2),(3,4) H
    ldr q2, [x1, #16]
    movi v0.4h, #0
    fcmla v0.4h, v1.4h, v2.4h, #180
    // partial: (-1*5, -1*6) = -5,-6
    umov w0, v0.h[0]
    ldr w1, =0xc500           // -5.0
    cmp w0, w1
    b.ne fail
    umov w0, v0.h[1]
    ldr w1, =0xc600           // -6.0
    cmp w0, w1
    b.ne fail
    // check 8: SQRDMLAH/SH vector, element, scalar
    mov x21, #8
    movi v1.4h, #64
    movi v2.4h, #32
    movi v0.4h, #100
    sqrdmlah v0.4h, v1.4h, v2.4h
    // prod = (2*64*32 + 32768)>>16 = 0 (36864>>16) -> 100
    smov w0, v0.h[0]
    cmp w0, #100
    b.ne fail
    ldr w1, =16384
    dup v1.4h, w1
    dup v2.4h, w1
    movi v0.4h, #0
    sqrdmlah v0.4h, v1.4h, v2.4h
    // (2*16384^2 + 32768)>>16 = 8192
    smov w0, v0.h[0]
    ldr w1, =8192
    cmp w0, w1
    b.ne fail
    sqrdmlsh v0.4h, v1.4h, v2.h[1]
    smov w0, v0.h[0]
    cbnz w0, fail
    sqrdmlah h0, h1, v2.h[0]
    smov w0, v0.h[0]
    cmp w0, w1
    b.ne fail
    // check 9: BFDOT/BFMMLA + element
    mov x21, #9
    adr x1, bf_a
    ldr q1, [x1]              // bf16 1,2,3,4,5,6,7,8
    ldr q2, [x1, #16]         // bf16 8,7,6,5,4,3,2,1
    movi v0.4s, #0
    bfdot v0.4s, v1.8h, v2.8h
    // lane0: 1*8+2*7=22 ; lane3: 7*2+8*1=22
    umov w0, v0.s[0]
    ldr w1, =0x41b00000       // 22f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    cmp w0, w1
    b.ne fail
    movi v0.4s, #0
    bfdot v0.4s, v1.8h, v2.2h[1]
    // elem pair (6,5): lane0 1*6+2*5=16
    umov w0, v0.s[0]
    ldr w1, =0x41800000       // 16f
    cmp w0, w1
    b.ne fail
    movi v0.4s, #0
    bfmmla v0.4s, v1.8h, v2.8h
    // acc[0] = 1*8+2*7+3*6+4*5=60 ; acc[3]=5*4+6*3+7*2+8*1=60
    umov w0, v0.s[0]
    ldr w1, =0x42700000       // 60f
    cmp w0, w1
    b.ne fail
    umov w0, v0.s[3]
    cmp w0, w1
    b.ne fail
    // check 10: FMLAL/FMLSL/FMLAL2/FMLSL2 + element
    mov x21, #10
    adr x1, h_8
    ldr q1, [x1]              // 1..8 H
    ldr q2, [x1]
    movi v0.4s, #0
    fmlal v0.4s, v1.4h, v2.4h   // 1,4,9,16
    umov w0, v0.s[3]
    ldr w1, =0x41800000       // 16f
    cmp w0, w1
    b.ne fail
    movi v0.4s, #0
    fmlal2 v0.4s, v1.4h, v2.4h  // 25,36,49,64
    umov w0, v0.s[0]
    ldr w1, =0x41c80000       // 25f
    cmp w0, w1
    b.ne fail
    fmlsl v0.4s, v1.4h, v2.4h   // 25-1=24,...
    umov w0, v0.s[0]
    ldr w1, =0x41c00000       // 24f
    cmp w0, w1
    b.ne fail
    fmlsl2 v0.4s, v1.4h, v2.4h  // 24-25=-1
    umov w0, v0.s[0]
    ldr w1, =0xbf800000       // -1f
    cmp w0, w1
    b.ne fail
    movi v0.4s, #0
    fmlal v0.4s, v1.4h, v2.h[2]
    // elem 3: 1*3,2*3,3*3,4*3 = 3,6,9,12
    umov w0, v0.s[3]
    ldr w1, =0x41400000       // 12f
    cmp w0, w1
    b.ne fail
    // check 11: H int by-element + scalar widening
    mov x21, #11
    movi v1.8h, #6
    movi v2.8h, #7
    movi v0.8h, #100
    mla v0.8h, v1.8h, v2.h[3]   // 100+42
    umov w0, v0.h[5]
    cmp w0, #142
    b.ne fail
    movi v0.4s, #100
    smlal v0.4s, v1.4h, v2.h[1] // 100+42
    umov w0, v0.s[2]
    cmp w0, #142
    b.ne fail
    mov w1, #100
    dup v0.2d, x1
    movi v1.4s, #6
    movi v2.4s, #7
    sqdmlal d0, s1, v2.s[1]     // 100 + 2*6*7 = 184
    umov x0, v0.d[0]
    cmp x0, #184
    b.ne fail
    // check 12: FP16 by-element + scalar
    mov x21, #12
    adr x1, h_a
    ldr q1, [x1]              // 1.5,2,-1,0.5
    ldr q2, [x1, #16]         // 2.25,3,4,0.25
    movi v0.4h, #0
    fmla v0.4h, v1.4h, v2.h[1]
    // elem 3: 4.5, 6, -3, 1.5
    umov w0, v0.h[0]
    ldr w1, =0x4480           // 4.5
    cmp w0, w1
    b.ne fail
    fmla h0, h1, v2.h[1]      // 4.5 + 1.5*3 = 9
    umov w0, v0.h[0]
    ldr w1, =0x4880           // 9.0
    cmp w0, w1
    b.ne fail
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
h_a: .hword 0x3e00, 0x4000, 0xbc00, 0x3800, 0,0,0,0
h_b: .hword 0x4080, 0x4200, 0x4400, 0x3400, 0,0,0,0
h_8: .hword 0x3c00, 0x4000, 0x4200, 0x4400, 0x4500, 0x4600, 0x4700, 0x4800
s_a: .word 0x3fc00000, 0x40200000, 0xbf000000, 0x42c80000
b_a: .byte 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16
     .byte 16,15,14,13,12,11,10,9,8,7,6,5,4,3,2,1
c_a: .word 0x3f800000, 0x40000000, 0x40400000, 0x40800000
     .word 0x40a00000, 0x40c00000, 0x40e00000, 0x41000000
c_h: .hword 0x3c00, 0x4000, 0x4200, 0x4400, 0,0,0,0
     .hword 0x4500, 0x4600, 0x4700, 0x4800, 0,0,0,0
bf_a: .hword 0x3f80, 0x4000, 0x4040, 0x4080, 0x40a0, 0x40c0, 0x40e0, 0x4100
      .hword 0x4100, 0x40e0, 0x40c0, 0x40a0, 0x4080, 0x4040, 0x4000, 0x3f80
