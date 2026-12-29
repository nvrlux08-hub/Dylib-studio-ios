/* Entry: drop EL2->EL1 if needed, set stack/VBAR, zero BSS, call kmain.
 * Exception vectors save x0-x30+ELR+SPSR and call exc_handler(vec, frame).
 * Frame layout must match frame_t in common.h (33*8 = 264, padded 272). */
    .section .text.boot, "ax"
    .global _start
_start:
    mrs     x0, CurrentEL
    cmp     x0, #(2 << 2)
    b.ne    el1_entry
    /* EL2: enable EL1 AArch64, drop to EL1h with DAIF masked */
    mov     x0, #(1 << 31)          /* HCR_EL2.RW */
    msr     HCR_EL2, x0
    mov     x0, #0x3c5              /* SPSR: EL1h, DAIF=1111 */
    msr     SPSR_EL2, x0
    adr     x0, el1_entry
    msr     ELR_EL2, x0
    eret
el1_entry:
    ldr     x0, =0x40100000         /* stack top (1 MiB into RAM) */
    mov     sp, x0
    /* SCTLR_EL1 known state: MMU/caches off, RES1 bits set */
    ldr     x0, =0x30d00800
    msr     SCTLR_EL1, x0
    mov     x0, #(3 << 20)          /* CPACR_EL1.FPEN: no FP trap */
    msr     CPACR_EL1, x0
    adr     x0, vectors
    msr     VBAR_EL1, x0
    isb
    /* zero BSS */
    ldr     x0, =__bss_start
    ldr     x1, =__bss_end
1:  cmp     x0, x1
    b.hs    2f
    str     xzr, [x0], #8
    b       1b
2:  bl      kmain
    bl      kexit

    /* Secondary entry (Phase 5 PSCI CPU_ON): x0 = context_id.
     * Must NOT zero BSS (shared with primary). Per-CPU stack below
     * 0x40800000, 64 KiB apart. */
    .global secondary_entry
secondary_entry:
    mrs     x1, CurrentEL
    cmp     x1, #(2 << 2)
    b.ne    sec_el1
    mov     x1, #(1 << 31)          /* HCR_EL2.RW */
    msr     HCR_EL2, x1
    mov     x1, #0x3c5              /* SPSR: EL1h, DAIF=1111 */
    msr     SPSR_EL2, x1
    adr     x1, sec_el1
    msr     ELR_EL2, x1
    eret
sec_el1:
    mrs     x1, MPIDR_EL1
    and     x1, x1, #0xff           /* Aff0 */
    ldr     x2, =0x40800000
    lsl     x1, x1, #16
    sub     sp, x2, x1
    ldr     x1, =0x30d00800
    msr     SCTLR_EL1, x1
    mov     x1, #(3 << 20)          /* CPACR_EL1.FPEN */
    msr     CPACR_EL1, x1
    adr     x1, vectors
    msr     VBAR_EL1, x1
    isb
    bl      kmain_secondary
1:  wfi
    b       1b

    /* Vector stubs must fit 0x80 bytes: save x0/x1, tag vec, branch
     * to common entry which builds the full frame. */
    .macro VECTOR vec
    .balign 0x80
    stp     x0, x1, [sp, #-16]!
    mov     x0, #\vec
    b       exc_common
    .endm

    .balign 0x800
    .global vectors
vectors:
    VECTOR 0
    VECTOR 1
    VECTOR 2
    VECTOR 3
    VECTOR 4
    VECTOR 5
    VECTOR 6
    VECTOR 7
    VECTOR 8
    VECTOR 9
    VECTOR 10
    VECTOR 11
    VECTOR 12
    VECTOR 13
    VECTOR 14
    VECTOR 15

exc_common:
    /* sp -> saved x0,x1 ; x0 = vec. Build frame_t (272B) below. */
    sub     sp, sp, #272
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    stp     x6, x7, [sp, #48]
    stp     x8, x9, [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x19, [sp, #144]
    stp     x20, x21, [sp, #160]
    stp     x22, x23, [sp, #176]
    stp     x24, x25, [sp, #192]
    stp     x26, x27, [sp, #208]
    stp     x28, x29, [sp, #224]
    str     x30, [sp, #240]
    ldp     x2, x3, [sp, #272]      /* saved x0,x1 */
    stp     x2, x3, [sp, #0]
    mrs     x2, ELR_EL1
    mrs     x3, SPSR_EL1
    stp     x2, x3, [sp, #248]
    mov     x1, sp
    bl      exc_handler
    ldp     x2, x3, [sp, #248]
    msr     ELR_EL1, x2
    msr     SPSR_EL1, x3
    ldp     x2, x3, [sp, #16]
    ldp     x4, x5, [sp, #32]
    ldp     x6, x7, [sp, #48]
    ldp     x8, x9, [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x19, [sp, #144]
    ldp     x20, x21, [sp, #160]
    ldp     x22, x23, [sp, #176]
    ldp     x24, x25, [sp, #192]
    ldp     x26, x27, [sp, #208]
    ldp     x28, x29, [sp, #224]
    ldr     x30, [sp, #240]
    ldp     x0, x1, [sp, #0]        /* handler may have edited x0/x1 */
    add     sp, sp, #288            /* frame + stub push */
    eret
