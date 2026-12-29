// PIC hit-path stub, ret form (target in x30). Assemble-only check:
// clang --target=aarch64 -c pic_stub.s && aarch64-linux-gnu-objdump -d pic_stub.o
    .text
    .globl pic_ret_stub
pic_ret_stub:
    cbz  x8, .Lcheck        // infinite budget
    sub  x8, x8, #1
    cbnz x8, .Lcheck
    b    .Lbudget_exit      // cold: mov x13,x30; budget exit body
.Lcheck:                    // patchable: demote -> b icache_check_only
    ldr  x15, .Ltarget_pc
    eor  x15, x15, x30
    cbz  x15, .Lhit
    b    .Lmiss             // cold: mov x13,x30; PIC-miss dispatcher exit
.Lhit:
    b    .Ltarget_block     // patchable direct branch
    .balign 8
.Ltarget_pc:
    .quad -1                // sentinel; patched to cached guest PC
.Lbudget_exit:
    ret                     // placeholder for cold body
.Lmiss:
    ret                     // placeholder for cold body
.Ltarget_block:
    ret                     // placeholder for target block entry
