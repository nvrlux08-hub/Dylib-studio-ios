// Store above guest window: DBT_TRAP_MEM_FAULT.
// scratch size in x1; window top = scratch + 12MiB + ... harness layout:
// guest_size 16MiB, scratch at +64KiB size 12MiB, so top = scratch +
// 0xC00000 + 0x3F0000. Store at scratch + 0xFF0000 (past top).
    .text
    .globl _start
_start:
    mov x19, x0
    mov x0, #0x4444
    str x0, [x19]
    ldr x2, =0xff0000
    add x2, x19, x2
    str x0, [x2]
    ret
