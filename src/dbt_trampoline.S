/* LazyDBT dispatcher trampoline (AArch64 only).
 *
 * dbt_enter(state, mem_base, mem_size, guest_base, block_code):
 *   saves host callee-saved regs, installs the translated-code register
 *   assignment (x19=state, x20=host-guest delta (EL0) / RAM base (sys),
 *   x21=bounds limit (EL0) / TLB base (sys), x22=guest_base / TLB class,
 *   pinned guest regs per pin_host() in dbt_emit.c: x0-x5->x23-x28,
 *   x6-x13->x0-x7, x29/x30->x29/x30, budget counter -> x8, guest
 *   v0-v7 -> host v0-v7, build 15), restores
 *   guest NZCV/FPCR/FPSR, jumps to the block. Translated code never
 *   returns here directly; every exit stub branches to
 *   dbt_exit_trampoline with the frame below still live. Host
 *   caller-saved regs (x0-x17) are free for translated code: the only
 *   way out is the exit trampoline, which spills every pinned guest
 *   reg (and the x8 budget) to state before restoring the host frame.
 *   Guest x29/x30 in host x29/x30 are safe because the host frame
 *   pointer/link are saved on the stack first and restored from there;
 *   nothing in translated code or the exit path reads host x29/x30
 *   as frame/link values.
 *
 * dbt_exit_trampoline:
 *   spills pinned guest regs + budget, syncs NZCV/FPCR/FPSR into
 *   state, restores host callee-saved regs, returns state.trap_kind.
 *
 * State offsets (pinned by _Static_assert in dbt_runtime.c):
 *   x[0]=0 x[6]=48 x[8]=64 x[10]=80 x[12]=96 x[29]=232
 *   nzcv=264 fpcr=272 fpsr=280 v[0]=288 budget=800 trap_kind=824
 * Host v0-v7 are caller-saved: no host save needed, guest values
 * fill on entry and spill on every exit, so state is coherent at
 * every dispatcher/interpreter/sys boundary. Host v8-v15 are
 * never touched by translated code (scratches are v16-v21).
 */
	.text
	.globl	dbt_enter
	.type	dbt_enter, %function
	.p2align 2
dbt_enter:
	stp	x29, x30, [sp, #-96]!
	mov	x29, sp
	stp	x19, x20, [sp, #16]
	stp	x21, x22, [sp, #32]
	stp	x23, x24, [sp, #48]
	stp	x25, x26, [sp, #64]
	stp	x27, x28, [sp, #80]
	mov	x19, x0		/* state */
	mov	x20, x1		/* delta / RAM base */
	mov	x21, x2		/* bounds limit / TLB base */
	mov	x22, x3		/* guest base VA */
	mov	x16, x4		/* block code */
	ldp	x23, x24, [x19, #0]	/* guest x0, x1 */
	ldp	x25, x26, [x19, #16]	/* guest x2, x3 */
	ldp	x27, x28, [x19, #32]	/* guest x4, x5 */
	ldp	x0, x1, [x19, #48]	/* guest x6, x7 */
	ldp	x2, x3, [x19, #64]	/* guest x8, x9 */
	ldp	x4, x5, [x19, #80]	/* guest x10, x11 */
	ldp	x6, x7, [x19, #96]	/* guest x12, x13 */
	ldp	x29, x30, [x19, #232]	/* guest x29, x30 */
	ldp	q0, q1, [x19, #288]	/* guest v0, v1 */
	ldp	q2, q3, [x19, #320]	/* guest v2, v3 */
	ldp	q4, q5, [x19, #352]	/* guest v4, v5 */
	ldp	q6, q7, [x19, #384]	/* guest v6, v7 */
	ldr	x8, [x19, #800]		/* budget counter */
	ldr	x17, [x19, #264]	/* nzcv */
	msr	nzcv, x17
	ldr	x17, [x19, #272]	/* fpcr */
	msr	fpcr, x17
	ldr	x17, [x19, #280]	/* fpsr */
	msr	fpsr, x17
	br	x16
	.size	dbt_enter, .-dbt_enter

	.globl	dbt_exit_trampoline
	.type	dbt_exit_trampoline, %function
	.p2align 2
dbt_exit_trampoline:
	stp	x23, x24, [x19, #0]	/* guest x0, x1 */
	stp	x25, x26, [x19, #16]	/* guest x2, x3 */
	stp	x27, x28, [x19, #32]	/* guest x4, x5 */
	stp	x0, x1, [x19, #48]	/* guest x6, x7 */
	stp	x2, x3, [x19, #64]	/* guest x8, x9 */
	stp	x4, x5, [x19, #80]	/* guest x10, x11 */
	stp	x6, x7, [x19, #96]	/* guest x12, x13 */
	stp	x29, x30, [x19, #232]	/* guest x29, x30 */
	stp	q0, q1, [x19, #288]	/* guest v0, v1 */
	stp	q2, q3, [x19, #320]	/* guest v2, v3 */
	stp	q4, q5, [x19, #352]	/* guest v4, v5 */
	stp	q6, q7, [x19, #384]	/* guest v6, v7 */
	str	x8, [x19, #800]		/* budget counter */
	mrs	x16, nzcv
	str	x16, [x19, #264]
	mrs	x16, fpcr
	str	x16, [x19, #272]
	mrs	x16, fpsr
	str	x16, [x19, #280]
	ldr	w0, [x19, #824]		/* trap_kind */
	ldp	x19, x20, [sp, #16]
	ldp	x21, x22, [sp, #32]
	ldp	x23, x24, [sp, #48]
	ldp	x25, x26, [sp, #64]
	ldp	x27, x28, [sp, #80]
	ldp	x29, x30, [sp], #96
	ret
	.size	dbt_exit_trampoline, .-dbt_exit_trampoline

	.globl	dbt_icache_empty_miss
	.type	dbt_icache_empty_miss, %function
	.p2align 2
dbt_icache_empty_miss:
	/* Empty indirect-cache entry target (tag 0 matched only by
	 * guest target 0): precise indirect miss, fault_addr = ~0
	 * sentinel so the dispatcher installs no PIC. */
	str	xzr, [x19, #808]	/* exit_pc = 0 */
	mov	x16, #-1
	str	x16, [x19, #816]	/* fault_addr = ~0 */
	mov	w16, #257		/* DBT_KIND_INDIRECT (0x101) */
	str	w16, [x19, #824]	/* trap_kind */
	b	dbt_exit_trampoline
	.size	dbt_icache_empty_miss, .-dbt_icache_empty_miss

	.section .note.GNU-stack,"",%progbits
