// Conservative bounds-check slow path: valid accesses in the last
// 64B of the guest window (pair, single, byte, combined pair) must
// execute precisely via interpreter step, not fault. Harness layout:
// guest 16MiB, scratch at +64KiB, so window top = scratch + 0xFF0000.
    .text
    .globl _start
_start:
    mov x19, x0
    mov x21, #1
    ldr x20, =0xff0000
    add x20, x19, x20           // x20 = window top
    ldr x0, =0x1122334455667788
    ldr x1, =0x99aabbccddeeff00
    stp x0, x1, [x20, #-16]     // pair ending exactly at top
    ldp x2, x3, [x20, #-16]
    cmp x0, x2
    b.ne fail
    cmp x1, x3
    b.ne fail
    mov x21, #2
    sub x22, x20, #16
    ldr x4, [x22]               // combined pair at top-16
    ldr x5, [x22, #8]
    cmp x0, x4
    b.ne fail
    cmp x1, x5
    b.ne fail
    mov x21, #3
    str x0, [x20, #-8]          // single ending at top
    ldr x2, [x20, #-8]
    cmp x0, x2
    b.ne fail
    mov x21, #4
    mov w0, #0x5a
    strb w0, [x20, #-1]         // last byte of window
    ldrb w1, [x20, #-1]
    cmp w0, w1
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
