// Branches: b/bl/ret, b.cond, cbz/cbnz/tbz/tbnz, br/blr, adr/adrp.
    .text
    .globl _start
_start:
    stp x29, x30, [sp, #-16]!
    mov x19, x0
    mov x21, #1
    mov x0, #0
    b 1f
    mov x0, #99
1:  cmp x0, #0
    b.ne fail
    mov x21, #2
    bl func1                    // returns x0=7, preserves x19/x21
    cmp x0, #7
    b.ne fail
    mov x21, #3
    mov x0, #0
    cbz x0, 1f
    b fail
1:  mov x0, #5
    cbnz x0, 1f
    b fail
1:  cbz w0, fail
    mov w0, #0
    cbz w0, 1f
    b fail
1:
    mov x21, #4
    ldr x0, =0x8000000000000000
    tbnz x0, #63, 1f
    b fail
1:  tbz x0, #0, 1f
    b fail
1:  mov x0, #0x10
    tbz x0, #4, fail
    mov x21, #5
    // all condition codes against cmp 5,5 (Z=1,C=1,N=0,V=0)
    mov x0, #5
    cmp x0, #5
    b.eq 1f
    b fail
1:  b.ne fail
    b.cs 1f
    b fail
1:  b.cc fail
    b.hi fail                   // C=1,Z=1 -> not hi
    b.ls 1f
    b fail
1:  b.ge 1f
    b fail
1:  b.lt fail
    b.gt fail
    b.le 1f
    b fail
1:  b.mi fail
    b.pl 1f
    b fail
1:  b.vs fail
    b.vc 1f
    b fail
1:
    mov x21, #6
    // cmp -3, 5: N=1? -3-5=-8 N=1,C=1 (no borrow),V=0 -> lt, mi, cc? C=1
    mov x0, #-3
    cmp x0, #5
    b.lt 1f
    b fail
1:  b.mi 1f
    b fail
1:  b.hs 1f                     // unsigned: huge >= 5
    b fail
1:
    mov x21, #7
    adr x1, target1
    br x1
    b fail
target1:
    mov x21, #8
    adr x1, func2
    blr x1
    cmp x0, #11
    b.ne fail
    mov x21, #9
    adr x1, data1
    ldr x0, [x1]
    ldr x2, =0x1122334455667788
    cmp x0, x2
    b.ne fail
    mov x21, #10
    adrp x1, data1
    add x1, x1, :lo12:data1
    ldr x0, [x1]
    cmp x0, x2
    b.ne fail
    mov x21, #11
    // loop with back-edge: sum 1..100 = 5050
    mov x0, #0
    mov x1, #1
1:  add x0, x0, x1
    add x1, x1, #1
    cmp x1, #101
    b.lt 1b
    mov x1, #5050
    cmp x0, x1
    b.ne fail
    mov x0, #0
    b exit
func1:
    mov x0, #7
    ret
func2:
    mov x0, #11
    ret
fail:
    mov x0, x21
exit:
    str x0, [x19]
    str xzr, [x19, #8]
    mov x8, #9999
    svc #0
    ldr x0, [x19]
    ldp x29, x30, [sp], #16
    ret
    .align 3
data1:
    .quad 0x1122334455667788
