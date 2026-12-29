// Exit via svc with imm != 0: harness expects DBT_TRAP_SVC, x0=0x1234.
    .text
    .globl _start
_start:
    mov x19, x0
    mov x0, #0x1234
    str x0, [x19]
    mov x8, #9999
    svc #7
    ret
