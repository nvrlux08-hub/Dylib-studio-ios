// Exclusives + ordered + LSE atomics + CAS/CASP (march armv8.2-a+lse).
    .text
    .globl _start
_start:
    mov x19, x0
    mov x21, #1
    add x1, x19, #64
    mov x0, #41
    str x0, [x1]
    ldxr x2, [x1]
    cmp x2, #41
    b.ne fail
    mov x3, #42
    stxr w4, x3, [x1]
    cmp w4, #0
    b.ne fail
    ldr x2, [x1]
    cmp x2, #42
    b.ne fail
    mov x21, #2
    // stxr without ldxr must fail (monitor cleared by previous stxr)
    mov x3, #99
    stxr w4, x3, [x1]
    cmp w4, #0
    b.eq fail
    ldr x2, [x1]
    cmp x2, #42
    b.ne fail
    mov x21, #3
    // clrex clears monitor
    ldxr x2, [x1]
    clrex
    stxr w4, x3, [x1]
    cmp w4, #0
    b.eq fail
    mov x21, #4
    // ldaxr/stlxr loop: atomic increment x10 times
    mov x5, #0
1:  ldaxr x2, [x1]
    add x2, x2, #1
    stlxr w4, x2, [x1]
    cbnz w4, 1b
    add x5, x5, #1
    cmp x5, #10
    b.lt 1b
    ldr x2, [x1]
    cmp x2, #52
    b.ne fail
    mov x21, #5
    // byte exclusive
    add x1, x19, #72
    mov w0, #0x7f
    strb w0, [x1]
    ldxrb w2, [x1]
    cmp w2, #0x7f
    b.ne fail
    mov w3, #0x01
    stxrb w4, w3, [x1]
    cmp w4, #0
    b.ne fail
    mov x21, #6
    // pair exclusive
    add x1, x19, #80
    mov x0, #111
    mov x2, #222
    stp x0, x2, [x1]
    ldxp x3, x4, [x1]
    cmp x3, #111
    b.ne fail
    cmp x4, #222
    b.ne fail
    mov x3, #333
    mov x4, #444
    stxp w5, x3, x4, [x1]
    cmp w5, #0
    b.ne fail
    ldp x3, x4, [x1]
    cmp x3, #333
    b.ne fail
    cmp x4, #444
    b.ne fail
    mov x21, #7
    // ldar/stlr
    add x1, x19, #96
    mov x0, #0x55aa
    stlr x0, [x1]
    ldar x2, [x1]
    cmp x2, x0
    b.ne fail
    mov x21, #8
    // LSE: ldadd / stadd / ldset / ldclr / ldeor / swp / ldumax
    add x1, x19, #104
    mov x0, #100
    str x0, [x1]
    mov x0, #23
    ldadd x0, x2, [x1]          // old=100, mem=123
    cmp x2, #100
    b.ne fail
    ldr x2, [x1]
    cmp x2, #123
    b.ne fail
    mov x0, #7
    stadd x0, [x1]              // mem=130
    ldr x2, [x1]
    cmp x2, #130
    b.ne fail
    mov x0, #0x100
    ldset x0, x2, [x1]          // old=130, mem=130|256=386
    cmp x2, #130
    b.ne fail
    mov x0, #0x100
    ldclr x0, x2, [x1]          // old=386, mem=130
    cmp x2, #386
    b.ne fail
    mov x0, #0xff
    ldeor x0, x2, [x1]          // old=130, mem=130^255=125
    cmp x2, #130
    b.ne fail
    ldr x2, [x1]
    cmp x2, #125
    b.ne fail
    mov x0, #999
    swp x0, x2, [x1]            // old=125, mem=999
    cmp x2, #125
    b.ne fail
    mov x0, #5
    ldumax x0, x2, [x1]         // old=999, mem=max=999
    cmp x2, #999
    b.ne fail
    mov x0, #2000
    ldumax x0, x2, [x1]
    ldr x2, [x1]
    cmp x2, #2000
    b.ne fail
    mov x21, #9
    // CAS success + failure
    mov x0, #2000
    mov x3, #3000
    cas x0, x3, [x1]            // matches: mem=3000, x0=2000
    cmp x0, #2000
    b.ne fail
    ldr x2, [x1]
    cmp x2, #3000
    b.ne fail
    mov x0, #2000
    mov x3, #4000
    cas x0, x3, [x1]            // mismatch: x0=3000, mem stays
    cmp x0, #3000
    b.ne fail
    ldr x2, [x1]
    cmp x2, #3000
    b.ne fail
    mov x21, #10
    // CASP
    add x1, x19, #112
    mov x0, #10
    mov x2, #20
    stp x0, x2, [x1]
    mov x0, #10
    mov x1, #20
    mov x2, #30
    mov x3, #40
    add x4, x19, #112
    casp x0, x1, x2, x3, [x4]
    cmp x0, #10
    b.ne fail
    ldp x5, x6, [x4]
    cmp x5, #30
    b.ne fail
    cmp x6, #40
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
