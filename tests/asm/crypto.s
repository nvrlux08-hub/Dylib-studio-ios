// Crypto differential guest (Phase 3): AES-128 FIPS-197 encrypt,
// AESMC/AESIMC round-trip, SHA1/SHA256/SHA512/SHA3 oracle vectors
// (expected values captured from qemu -cpu max, 2026-12-22).
// march armv8.2-a+crypto+sha3.
    .text
    .globl _start
_start:
    mov x19, x0
    // ---- check 1: AES-128 encrypt FIPS-197 ----
    mov x21, #1
    adr x1, pt
    ldr q0, [x1]
    adr x1, rks
    ldr q1, [x1, #0]
    aese v0.16b, v1.16b
    aesmc v0.16b, v0.16b
    ldr q1, [x1, #16]
    aese v0.16b, v1.16b
    aesmc v0.16b, v0.16b
    ldr q1, [x1, #32]
    aese v0.16b, v1.16b
    aesmc v0.16b, v0.16b
    ldr q1, [x1, #48]
    aese v0.16b, v1.16b
    aesmc v0.16b, v0.16b
    ldr q1, [x1, #64]
    aese v0.16b, v1.16b
    aesmc v0.16b, v0.16b
    ldr q1, [x1, #80]
    aese v0.16b, v1.16b
    aesmc v0.16b, v0.16b
    ldr q1, [x1, #96]
    aese v0.16b, v1.16b
    aesmc v0.16b, v0.16b
    ldr q1, [x1, #112]
    aese v0.16b, v1.16b
    aesmc v0.16b, v0.16b
    ldr q1, [x1, #128]
    aese v0.16b, v1.16b
    aesmc v0.16b, v0.16b
    ldr q1, [x1, #144]
    aese v0.16b, v1.16b
    ldr q1, [x1, #160]
    eor v0.16b, v0.16b, v1.16b
    adr x1, ct
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 2: AESMC/AESIMC inverse + AESD undoes AESE ----
    mov x21, #2
    adr x1, in0
    ldr q0, [x1]
    aesmc v1.16b, v0.16b
    aesimc v1.16b, v1.16b
    eor v1.16b, v1.16b, v0.16b
    umov x0, v1.d[0]
    cbnz x0, fail
    umov x0, v1.d[1]
    cbnz x0, fail
    movi v1.16b, #0
    aese v0.16b, v1.16b
    aesd v0.16b, v1.16b
    adr x1, in0
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 3: SHA1H rol30 ----
    mov x21, #3
    ldr w0, =0x12345678
    fmov s1, w0
    sha1h s0, s1
    umov w0, v0.s[0]
    ldr w1, =0x048d159e
    cmp w0, w1
    b.ne fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 4: aese v0.16b, v1.16b ----
    mov x21, #4
    adr x1, in0
    ldr q0, [x1]
    ldr q1, [x1, #16]
    ldr q2, [x1, #32]
    ldr q3, [x1, #48]
    aese v0.16b, v1.16b
    adr x1, exp4
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 5: aesd v0.16b, v1.16b ----
    mov x21, #5
    adr x1, in0
    ldr q0, [x1]
    ldr q1, [x1, #16]
    ldr q2, [x1, #32]
    ldr q3, [x1, #48]
    aesd v0.16b, v1.16b
    adr x1, exp5
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 6: sha1su1 v0.4s, v1.4s ----
    mov x21, #6
    adr x1, in0
    ldr q0, [x1]
    ldr q1, [x1, #16]
    ldr q2, [x1, #32]
    ldr q3, [x1, #48]
    sha1su1 v0.4s, v1.4s
    adr x1, exp6
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 7: sha256su0 v0.4s, v1.4s ----
    mov x21, #7
    adr x1, in0
    ldr q0, [x1]
    ldr q1, [x1, #16]
    ldr q2, [x1, #32]
    ldr q3, [x1, #48]
    sha256su0 v0.4s, v1.4s
    adr x1, exp7
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 8: sha1c q0, s1, v2.4s ----
    mov x21, #8
    adr x1, in0
    ldr q0, [x1]
    ldr q1, [x1, #16]
    ldr q2, [x1, #32]
    ldr q3, [x1, #48]
    sha1c q0, s1, v2.4s
    adr x1, exp8
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 9: sha1m q0, s1, v2.4s ----
    mov x21, #9
    adr x1, in0
    ldr q0, [x1]
    ldr q1, [x1, #16]
    ldr q2, [x1, #32]
    ldr q3, [x1, #48]
    sha1m q0, s1, v2.4s
    adr x1, exp9
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 10: sha1p q0, s1, v2.4s ----
    mov x21, #10
    adr x1, in0
    ldr q0, [x1]
    ldr q1, [x1, #16]
    ldr q2, [x1, #32]
    ldr q3, [x1, #48]
    sha1p q0, s1, v2.4s
    adr x1, exp10
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 11: sha1su0 v0.4s, v1.4s, v2.4s ----
    mov x21, #11
    adr x1, in0
    ldr q0, [x1]
    ldr q1, [x1, #16]
    ldr q2, [x1, #32]
    ldr q3, [x1, #48]
    sha1su0 v0.4s, v1.4s, v2.4s
    adr x1, exp11
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 12: sha256h q0, q1, v2.4s ----
    mov x21, #12
    adr x1, in0
    ldr q0, [x1]
    ldr q1, [x1, #16]
    ldr q2, [x1, #32]
    ldr q3, [x1, #48]
    sha256h q0, q1, v2.4s
    adr x1, exp12
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 13: sha256h2 q0, q1, v2.4s ----
    mov x21, #13
    adr x1, in0
    ldr q0, [x1]
    ldr q1, [x1, #16]
    ldr q2, [x1, #32]
    ldr q3, [x1, #48]
    sha256h2 q0, q1, v2.4s
    adr x1, exp13
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 14: sha256su1 v0.4s, v1.4s, v2.4s ----
    mov x21, #14
    adr x1, in0
    ldr q0, [x1]
    ldr q1, [x1, #16]
    ldr q2, [x1, #32]
    ldr q3, [x1, #48]
    sha256su1 v0.4s, v1.4s, v2.4s
    adr x1, exp14
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 15: sha512h q0, q1, v2.2d ----
    mov x21, #15
    adr x1, in0
    ldr q0, [x1]
    ldr q1, [x1, #16]
    ldr q2, [x1, #32]
    ldr q3, [x1, #48]
    sha512h q0, q1, v2.2d
    adr x1, exp15
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 16: sha512h2 q0, q1, v2.2d ----
    mov x21, #16
    adr x1, in0
    ldr q0, [x1]
    ldr q1, [x1, #16]
    ldr q2, [x1, #32]
    ldr q3, [x1, #48]
    sha512h2 q0, q1, v2.2d
    adr x1, exp16
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 17: sha512su0 v0.2d, v1.2d ----
    mov x21, #17
    adr x1, in0
    ldr q0, [x1]
    ldr q1, [x1, #16]
    ldr q2, [x1, #32]
    ldr q3, [x1, #48]
    sha512su0 v0.2d, v1.2d
    adr x1, exp17
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 18: sha512su1 v0.2d, v1.2d, v2.2d ----
    mov x21, #18
    adr x1, in0
    ldr q0, [x1]
    ldr q1, [x1, #16]
    ldr q2, [x1, #32]
    ldr q3, [x1, #48]
    sha512su1 v0.2d, v1.2d, v2.2d
    adr x1, exp18
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 19: eor3 v0.16b, v1.16b, v2.16b, v3.16b ----
    mov x21, #19
    adr x1, in0
    ldr q0, [x1]
    ldr q1, [x1, #16]
    ldr q2, [x1, #32]
    ldr q3, [x1, #48]
    eor3 v0.16b, v1.16b, v2.16b, v3.16b
    adr x1, exp19
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 20: bcax v0.16b, v1.16b, v2.16b, v3.16b ----
    mov x21, #20
    adr x1, in0
    ldr q0, [x1]
    ldr q1, [x1, #16]
    ldr q2, [x1, #32]
    ldr q3, [x1, #48]
    bcax v0.16b, v1.16b, v2.16b, v3.16b
    adr x1, exp20
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 21: rax1 v0.2d, v1.2d, v2.2d ----
    mov x21, #21
    adr x1, in0
    ldr q0, [x1]
    ldr q1, [x1, #16]
    ldr q2, [x1, #32]
    ldr q3, [x1, #48]
    rax1 v0.2d, v1.2d, v2.2d
    adr x1, exp21
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
    // ---- check 22: xar v0.2d, v1.2d, v2.2d, #7 ----
    mov x21, #22
    adr x1, in0
    ldr q0, [x1]
    ldr q1, [x1, #16]
    ldr q2, [x1, #32]
    ldr q3, [x1, #48]
    xar v0.2d, v1.2d, v2.2d, #7
    adr x1, exp22
    ldr q1, [x1]
    eor v0.16b, v0.16b, v1.16b
    umov x0, v0.d[0]
    cbnz x0, fail
    umov x0, v0.d[1]
    cbnz x0, fail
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
pt:  .byte 0,17,34,51,68,85,102,119,136,153,170,187,204,221,238,255
ct:  .byte 105,196,224,216,106,123,4,48,216,205,183,128,112,180,197,90
rks:
    .byte 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    .byte 214,170,116,253,210,175,114,250,218,166,120,241,214,171,118,254
    .byte 182,146,207,11,100,61,189,241,190,155,197,0,104,48,179,254
    .byte 182,255,116,78,210,194,201,191,108,89,12,191,4,105,191,65
    .byte 71,247,247,188,149,53,62,3,249,108,50,188,253,5,141,253
    .byte 60,170,163,232,169,159,157,235,80,243,175,87,173,246,34,170
    .byte 94,57,15,125,247,166,146,150,167,85,61,193,10,163,31,107
    .byte 20,249,112,26,227,95,226,140,68,10,223,77,78,169,192,38
    .byte 71,67,135,53,164,28,101,185,224,22,186,244,174,191,122,210
    .byte 84,153,50,209,240,133,87,104,16,147,237,156,190,44,151,78
    .byte 19,17,29,127,227,148,74,23,243,7,167,139,77,43,48,197
in0: .byte 103,69,35,1,239,205,171,137,60,45,30,15,120,105,90,75
in1: .byte 17,17,17,17,34,34,34,34,51,51,51,51,68,68,68,68
in2: .byte 85,85,85,85,102,102,102,102,119,119,119,119,120,86,52,18
in3: .byte 240,222,188,154,169,203,237,15,223,155,87,19,224,172,104,36
exp4: .byte 56,223,216,118,189,114,114,202,118,216,35,98,235,32,167,235
exp5: .byte 15,250,250,14,128,253,233,109,251,97,161,251,109,233,242,124
exp6: .byte 138,206,2,70,185,253,49,117,240,210,180,150,228,79,177,26
exp7: .byte 179,17,129,62,41,200,94,124,103,24,194,114,188,173,158,175
exp8: .byte 220,237,35,51,156,206,201,11,108,210,73,225,32,80,138,181
exp9: .byte 189,10,255,33,252,43,104,138,107,211,134,220,48,96,122,165
exp10: .byte 214,224,155,238,188,136,179,190,74,2,123,109,60,167,47,86
exp11: .byte 14,61,104,91,241,194,151,164,90,75,120,105,34,29,76,123
exp12: .byte 12,161,123,9,30,20,4,176,186,63,220,124,95,60,59,26
exp13: .byte 98,148,175,177,4,130,15,35,17,156,125,173,141,139,121,149
exp14: .byte 17,240,141,120,107,135,214,94,171,33,119,153,221,47,255,51
exp15: .byte 243,189,223,121,35,18,77,53,120,24,38,24,132,163,244,205
exp16: .byte 38,219,99,245,93,0,196,95,193,181,166,249,131,122,43,122
exp17: .byte 80,122,193,144,246,167,28,163,247,232,217,125,239,224,209,203
exp18: .byte 171,41,1,155,49,242,205,35,227,119,115,136,168,27,228,162
exp19: .byte 180,154,248,222,237,143,169,75,155,223,19,87,220,190,24,114
exp20: .byte 20,16,80,84,100,6,32,66,19,87,19,87,92,22,80,86
exp21: .byte 187,187,187,187,238,238,238,238,221,221,221,221,180,232,44,96
exp22: .byte 136,136,136,136,136,136,136,136,136,136,136,120,36,224,172,136
