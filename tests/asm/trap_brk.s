// Exit via brk: harness expects DBT_TRAP_BRK, x0=0x5678.
    .text
    .globl _start
_start:
    mov x19, x0
    mov x0, #0x5678
    str x0, [x19]
    brk #3
    ret
