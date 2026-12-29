// MRS of an unmodelled system register: DBT_TRAP_SYSTEM, x0=0x2222.
    .text
    .globl _start
_start:
    mov x19, x0
    mov x0, #0x2222
    str x0, [x19]
    mrs x1, cntvct_el0
    ret
