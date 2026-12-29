# Bare-metal proof kernels

Five EL1 kernels, `clang --target=aarch64-none-elf -nostdlib`, linked
at 0x40000000, memory map = `sys/machine.h` = QEMU
`-machine virt,gic-version=2`. They are the Phase 4 DBT proof targets:
first prove the kernels correct under qemu-system, then the DBT must
reproduce the same UART output.

| Kernel | Proves | Expected UART (PASS line last) |
|---|---|---|
| `a_hello` | entry, UART TX, MIDR/CNTFRQ reads | `hello from EL1`, `MIDR=0x… CNTFRQ=62500000`, `PASS` |
| `b_mmu` | 4K stage-1 MMU, TTBR0 identity + TTBR1 high map, data-abort ESR/FAR + resume | `mmu on`, `high alias read/write ok`, `fault vec=4 ESR=0x0000000096000005 FAR=0x0000001000000000`, `PASS` |
| `c_svc` | vectors, EL1→EL0 drop, SVC imm, return value in x0 | `dropping to EL0`, `svc imm=66 from EL0`, `svc imm=67 from EL0`, `user got 4242`, `svc imm=0 from EL0`, `PASS` |
| `d_timer` | GICv2 PPI enable/priority/ack/EOI, CNTV timer IRQ ×5 | `tick 1` … `tick 5`, `PASS` |
| `e_wfi` | WFI idle, timer IRQ wake, ~50 ms | `sleeping (wfi)`, `woke after 50ms` (±few), `PASS` |

Exact expected output is also in each `.c` header comment. Exit is ARM
semihosting (`hlt #0xf000`, SYS_EXIT) — under LazyDBT that HLT is the
exit trap; under QEMU use `-semihosting-config enable=on,target=native`.

Build: `make` (ELF + flat .bin via mkbin.py). Run: `make qemu`
(10 s timeout each, greps PASS).
