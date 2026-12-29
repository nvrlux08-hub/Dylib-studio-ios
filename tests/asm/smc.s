// Self-modifying code: execute a nop slot (so DBT translates it), patch
// it to `mov x0, #0x5a`, execute again. DBT must invalidate; the
// interpreter trivially sees the new instruction. Native leg needs the
// harness's RWX mapping.
    .text
    .globl _start
_start:
    mov x19, x0
    mov x21, #1
    mov x22, #0                 // phase
    mov x0, #0
slot:
    nop                         // patched to mov x0, #0x5a in phase 1
    cmp x22, #0
    b.eq phase1
    cmp x0, #0x5a
    b.ne fail
    mov x0, #0
    b exit
phase1:
    cmp x0, #0                  // nop left x0 alone
    b.ne fail
    mov x21, #2
    mov x22, #1
    adr x1, slot
    adr x2, patch
    ldr w3, [x2]
    str w3, [x1]
    dsb ish
    isb
    b slot
patch:
    mov x0, #0x5a               // data: instruction word to copy
fail:
    mov x0, x21
exit:
    str x0, [x19]
    str xzr, [x19, #8]
    mov x8, #9999
    svc #0
    ldr x0, [x19]
    ret
