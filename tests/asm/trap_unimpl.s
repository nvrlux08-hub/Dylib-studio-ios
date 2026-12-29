// Permanently undefined encoding: DBT_TRAP_UNIMPLEMENTED, x0=0x1111,
// pc at the .word.
    .text
    .globl _start
_start:
    mov x19, x0
    mov x0, #0x1111
    str x0, [x19]
    .word 0x00000000
    ret
