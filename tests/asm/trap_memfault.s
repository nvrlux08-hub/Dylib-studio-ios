// Load below guest window: DBT_TRAP_MEM_FAULT, fault = guest_base-8.
// scratch = guest_base + 0x10000, so addr = scratch - 0x10008.
// x0 must survive (destination is x1); harness checks trap + fault.
    .text
    .globl _start
_start:
    mov x19, x0
    mov x0, #0x3333
    str x0, [x19]
    ldr x2, =0x10008
    sub x2, x19, x2
    ldr x1, [x2]
    ret
