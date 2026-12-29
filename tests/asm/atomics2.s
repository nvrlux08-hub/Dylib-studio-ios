// Atomics deep: LSE LD*/ST* all ops + sizes + acquire/release,
// SWP sizes, CAS sizes + a/l/al success/fail, CASP W/X pairs,
// LDAPR b/h/w/x, LDAR/STLR sizes, exclusives b/h/w/x + pairs.
// exclusives.s had ldadd/stadd/ldset/ldclr/ldeor/swp/ldumax x-only,
// cas x, casp x. march armv8.2-a+lse+rcpc.
    .text
    .globl _start
_start:
    mov x19, x0
    add x20, x19, #256         // atomic cell (8-byte aligned)
    // ---- LDADD sizes ----
    mov x21, #1
    mov x0, #100
    str x0, [x20]
    mov w0, #23
    ldaddb w0, w2, [x20]        // old byte 100, mem byte 123
    cmp w2, #100
    b.ne fail
    ldrb w2, [x20]
    cmp w2, #123
    b.ne fail
    mov x0, #1000
    str x0, [x20]
    mov w0, #24
    ldaddh w0, w2, [x20]
    cmp w2, #1000
    b.ne fail
    ldrh w2, [x20]
    mov w1, #1024
    cmp w2, w1
    b.ne fail
    ldr x0, =100000
    str x0, [x20]
    mov w0, #1
    ldadd w0, w2, [x20]
    ldr w1, =100000
    cmp w2, w1
    b.ne fail
    ldr w2, [x20]
    ldr w1, =100001
    cmp w2, w1
    b.ne fail
    mov x21, #2
    // acquire/release variants + STADD forms
    mov x0, #10
    str x0, [x20]
    mov x0, #1
    ldadda x0, x2, [x20]
    cmp x2, #10
    b.ne fail
    mov x0, #2
    ldaddl x0, x2, [x20]
    cmp x2, #11
    b.ne fail
    mov x0, #3
    ldaddal x0, x2, [x20]
    cmp x2, #13
    b.ne fail
    ldr x2, [x20]
    cmp x2, #16
    b.ne fail
    mov w0, #4
    staddb w0, [x20]            // byte 16+4
    ldrb w2, [x20]
    cmp w2, #20
    b.ne fail
    mov w0, #4
    staddh w0, [x20]
    ldrh w2, [x20]
    cmp w2, #24
    b.ne fail
    mov w0, #4
    stadd w0, [x20]
    ldr w2, [x20]
    cmp w2, #28
    b.ne fail
    mov x0, #4
    staddl x0, [x20]
    ldr x2, [x20]
    cmp x2, #32
    b.ne fail
    mov x21, #3
    // ---- LDCLR/LDEOR/LDSET + ST forms, sizes ----
    mov x0, #0xff
    str x0, [x20]
    mov w0, #0x0f
    ldclrb w0, w2, [x20]        // old 0xff, mem 0xf0
    cmp w2, #0xff
    b.ne fail
    ldrb w2, [x20]
    cmp w2, #0xf0
    b.ne fail
    mov x0, #0xffff
    str x0, [x20]
    mov w0, #0xff00
    ldclrh w0, w2, [x20]
    mov w1, #0xffff
    cmp w2, w1
    b.ne fail
    ldrh w2, [x20]
    cmp w2, #0xff
    b.ne fail
    mov x0, #0xff
    stclr x0, [x20]             // mem 0
    ldr x2, [x20]
    cmp x2, #0
    b.ne fail
    mov x21, #4
    mov x0, #0xaa
    str x0, [x20]
    mov w0, #0xff
    ldeorb w0, w2, [x20]        // old 0xaa, mem 0x55
    cmp w2, #0xaa
    b.ne fail
    ldrb w2, [x20]
    cmp w2, #0x55
    b.ne fail
    mov x0, #0xff00
    steor x0, [x20]             // mem 0xff55
    ldr x2, [x20]
    mov x1, #0xff55
    cmp x2, x1
    b.ne fail
    mov w0, #0x0f
    ldsetb w0, w2, [x20]        // old byte 0x55, mem byte 0x5f
    cmp w2, #0x55
    b.ne fail
    ldrb w2, [x20]
    cmp w2, #0x5f
    b.ne fail
    mov x0, #0x10000
    stset x0, [x20]
    ldr x2, [x20]
    ldr x1, =0x1ff5f
    cmp x2, x1
    b.ne fail
    mov x21, #5
    // ---- SMAX/SMIN/UMAX/UMIN ----
    mov x0, #-5
    str x0, [x20]
    mov x0, #3
    ldsmax x0, x2, [x20]        // old -5, mem 3
    cmp x2, #-5
    b.ne fail
    ldr x2, [x20]
    cmp x2, #3
    b.ne fail
    mov w0, #-10
    ldsmaxb w0, w2, [x20]       // old byte 3, mem stays 3
    cmp w2, #3
    b.ne fail
    ldrb w2, [x20]
    cmp w2, #3
    b.ne fail
    mov x0, #-7
    stsmax x0, [x20]            // max(3,-7)=3
    ldr x2, [x20]
    cmp x2, #3
    b.ne fail
    mov x0, #100
    str x0, [x20]
    mov x0, #50
    ldsmin x0, x2, [x20]
    cmp x2, #100
    b.ne fail
    ldr x2, [x20]
    cmp x2, #50
    b.ne fail
    mov w0, #200
    ldsminh w0, w2, [x20]       // min(50,200)=50
    cmp w2, #50
    b.ne fail
    mov x0, #10
    stsmin x0, [x20]
    ldr x2, [x20]
    cmp x2, #10
    b.ne fail
    mov x21, #6
    mov x0, #200
    str x0, [x20]
    mov w0, #100
    ldumaxb w0, w2, [x20]       // old 200, stays 200
    cmp w2, #200
    b.ne fail
    mov x0, #300
    stumax x0, [x20]
    ldr x2, [x20]
    cmp x2, #300
    b.ne fail
    mov w0, #50
    lduminh w0, w2, [x20]       // old 300, mem 50
    mov w1, #300
    cmp w2, w1
    b.ne fail
    ldrh w2, [x20]
    cmp w2, #50
    b.ne fail
    mov x0, #60
    ldumin x0, x2, [x20]        // old 50, stays 50
    cmp x2, #50
    b.ne fail
    mov x0, #40
    stumin x0, [x20]
    ldr x2, [x20]
    cmp x2, #40
    b.ne fail
    mov x21, #7
    // ---- SWP sizes + a/l/al ----
    ldr x0, =0x1122334455667788
    str x0, [x20]
    mov w0, #0x99
    swpb w0, w2, [x20]
    cmp w2, #0x88
    b.ne fail
    ldrb w2, [x20]
    cmp w2, #0x99
    b.ne fail
    mov w0, #0xabcd
    swph w0, w2, [x20]
    mov w1, #0x7799
    cmp w2, w1
    b.ne fail
    ldr w0, =0x12345678
    swp w0, w2, [x20]
    ldr w1, =0x5566abcd
    cmp w2, w1
    b.ne fail
    mov x0, #111
    swpa x0, x2, [x20]
    ldr x1, =0x1122334412345678
    cmp x2, x1
    b.ne fail
    mov x0, #222
    swpl x0, x2, [x20]
    cmp x2, #111
    b.ne fail
    mov x0, #333
    swpal x0, x2, [x20]
    cmp x2, #222
    b.ne fail
    ldr x2, [x20]
    cmp x2, #333
    b.ne fail
    mov x21, #8
    // ---- CAS sizes + a/l/al, success and fail ----
    mov x0, #0x42
    str x0, [x20]
    mov w0, #0x42
    mov w2, #0x43
    casb w0, w2, [x20]
    cmp w0, #0x42
    b.ne fail
    ldrb w2, [x20]
    cmp w2, #0x43
    b.ne fail
    mov w0, #0x42              // stale expected: fails, w0 = current
    mov w2, #0x44
    casb w0, w2, [x20]
    cmp w0, #0x43
    b.ne fail
    ldrb w2, [x20]
    cmp w2, #0x43
    b.ne fail
    mov x0, #0x1234
    str x0, [x20]
    mov w0, #0x1234
    mov w2, #0x5678
    cash w0, w2, [x20]
    mov w1, #0x1234
    cmp w0, w1
    b.ne fail
    ldrh w2, [x20]
    mov w1, #0x5678
    cmp w2, w1
    b.ne fail
    mov x0, #777
    str x0, [x20]
    mov w0, #777
    mov w2, #888
    cas w0, w2, [x20]
    cmp w0, #777
    b.ne fail
    ldr w2, [x20]
    mov w1, #888
    cmp w2, w1
    b.ne fail
    mov x0, #888
    mov x2, #999
    casa x0, x2, [x20]
    cmp x0, #888
    b.ne fail
    mov x0, #999
    mov x2, #1111
    casl x0, x2, [x20]
    cmp x0, #999
    b.ne fail
    mov x0, #1111
    mov x2, #2222
    casal x0, x2, [x20]
    cmp x0, #1111
    b.ne fail
    ldr x2, [x20]
    mov x1, #2222
    cmp x2, x1
    b.ne fail
    mov x21, #9
    // ---- CASP W pair + a/l/al, success and fail ----
    add x4, x19, #272
    mov w0, #10
    mov w1, #20
    stp w0, w1, [x4]
    mov w0, #10
    mov w1, #20
    mov w2, #30
    mov w3, #40
    casp w0, w1, w2, w3, [x4]
    cmp w0, #10
    b.ne fail
    ldp w5, w6, [x4]
    cmp w5, #30
    b.ne fail
    cmp w6, #40
    b.ne fail
    mov w0, #10                // stale: fails, pair loaded into w0,w1
    mov w1, #20
    mov w2, #50
    mov w3, #60
    casp w0, w1, w2, w3, [x4]
    cmp w0, #30
    b.ne fail
    cmp w1, #40
    b.ne fail
    ldp w5, w6, [x4]
    cmp w5, #30
    b.ne fail
    mov w0, #30
    mov w1, #40
    mov w2, #50
    mov w3, #60
    caspl w0, w1, w2, w3, [x4]
    ldp w5, w6, [x4]
    cmp w5, #50
    b.ne fail
    mov x21, #10
    add x4, x19, #288
    mov x0, #100
    mov x1, #200
    stp x0, x1, [x4]
    mov x0, #100
    mov x1, #200
    mov x2, #300
    mov x3, #400
    caspa x0, x1, x2, x3, [x4]
    cmp x0, #100
    b.ne fail
    ldp x5, x6, [x4]
    cmp x5, #300
    b.ne fail
    mov x0, #300
    mov x1, #400
    mov x2, #500
    mov x3, #600
    caspal x0, x1, x2, x3, [x4]
    ldp x5, x6, [x4]
    cmp x5, #500
    b.ne fail
    cmp x6, #600
    b.ne fail
    mov x21, #11
    // ---- LDAPR / LDAR / STLR sizes ----
    ldr x0, =0x1122334455667788
    str x0, [x20]
    ldaprb w2, [x20]
    cmp w2, #0x88
    b.ne fail
    ldaprh w2, [x20]
    mov w1, #0x7788
    cmp w2, w1
    b.ne fail
    ldapr w2, [x20]
    ldr w1, =0x55667788
    cmp w2, w1
    b.ne fail
    ldapr x2, [x20]
    cmp x2, x0
    b.ne fail
    mov w0, #0x5a
    stlrb w0, [x20]
    ldarb w2, [x20]
    cmp w2, #0x5a
    b.ne fail
    mov w0, #0xbeef
    stlrh w0, [x20]
    ldarh w2, [x20]
    mov w1, #0xbeef
    cmp w2, w1
    b.ne fail
    ldr w0, =0x12345678
    stlr w0, [x20]
    ldar w2, [x20]
    ldr w1, =0x12345678
    cmp w2, w1
    b.ne fail
    ldr x0, =0x0102030405060708
    stlr x0, [x20]
    ldar x2, [x20]
    cmp x2, x0
    b.ne fail
    mov x21, #12
    // ---- exclusives b/h/w + acquire/release ----
    mov x0, #0x7f
    str x0, [x20]
    ldaxrb w2, [x20]
    cmp w2, #0x7f
    b.ne fail
    mov w3, #0x01
    stlxrb w4, w3, [x20]
    cmp w4, #0
    b.ne fail
    ldxrh w2, [x20]
    cmp w2, #1
    b.ne fail
    mov w3, #0x0203
    stxrh w4, w3, [x20]
    cmp w4, #0
    b.ne fail
    ldaxrh w2, [x20]
    mov w1, #0x0203
    cmp w2, w1
    b.ne fail
    clrex
    stlxrh w4, w3, [x20]        // monitor cleared: must fail
    cmp w4, #0
    b.eq fail
    mov x0, #12345
    str x0, [x20]
    ldxr w2, [x20]
    mov w1, #12345
    cmp w2, w1
    b.ne fail
    mov w3, #54321
    stxr w4, w3, [x20]
    cmp w4, #0
    b.ne fail
    ldaxr w2, [x20]
    mov w1, #54321
    cmp w2, w1
    b.ne fail
    mov w3, #999
    stlxr w4, w3, [x20]
    cmp w4, #0
    b.ne fail
    mov x21, #13
    // exclusive pairs W and X, acquire/release
    add x1, x19, #304
    mov w0, #11
    mov w2, #22
    stp w0, w2, [x1]
    ldaxp w3, w4, [x1]
    cmp w3, #11
    b.ne fail
    cmp w4, #22
    b.ne fail
    mov w3, #33
    mov w4, #44
    stlxp w5, w3, w4, [x1]
    cmp w5, #0
    b.ne fail
    ldxp w3, w4, [x1]
    cmp w3, #33
    b.ne fail
    mov w3, #55
    mov w4, #66
    stxp w5, w3, w4, [x1]
    cmp w5, #0
    b.ne fail
    add x1, x19, #320
    mov x0, #111
    mov x2, #222
    stp x0, x2, [x1]
    ldaxp x3, x4, [x1]
    cmp x3, #111
    b.ne fail
    mov x3, #333
    mov x4, #444
    stlxp w5, x3, x4, [x1]
    cmp w5, #0
    b.ne fail
    ldp x3, x4, [x1]
    cmp x3, #333
    b.ne fail
    cmp x4, #444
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
