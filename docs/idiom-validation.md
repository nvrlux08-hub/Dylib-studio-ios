# NEON idiom validation (build 8 lane)

Suite: `tests/idiom_diff.c`, runner `tests/run_idiom_tests.sh`
(aarch64 static under qemu-aarch64-static). Each case runs one
idiom-shaped guest loop under LazyDBT and under the reference
interpreter on an identical 4 MiB memory image and compares trap
kind, pc, fault_addr, x0–x30, sp, NZCV, v0–v31 and the full
memory image. A warmup run of the same code forces tier-2
re-optimization first, so idiom entry guards are exercised
directly (not only via the tier-1 → reopt path).

Result after fixes: **210 cases, 209 passed, 0 failed,
1 skipped-known** (scalar bug below). Before fixes: 201 passed,
9 failed — all register-aliasing matcher holes.

## Matrix coverage

Per template (fill-byte/zero k1, copy k2, fill-stp k3, matmul
MAC k4, crc32+FNV k5):

- Trip counts: 0/1, chunk−1/chunk/chunk+1, 2·chunk±1,
  non-multiple tails, counter starting non-zero, limit<counter
  one-iteration forms (k3), huge (64 KiB–1 MiB).
- Alignment: dst/src offsets 0–15 (k1/k3 all, k2 pairs,
  k4 brow/crow 0/4/8/12).
- Overlap: copy shifts −128…+512 incl. dst==src, dst=src+1,
  dst=src+total; matmul crow−brow −64…+256 incl. identical;
  crc buf overlapping table.
- Bounds: range ending exactly at window top, straddling by
  1/chunk, base below window, base+total wrap, table straddle
  (k5), non-multiple limit faulting at window end (k4).
  Fault pc/addr and partial effects compared exactly.
- SMC: dst in code page (guard-fail scalar replay), adjacent
  before/after code page (fast path), straddle into code page,
  fill-stp overwriting its own loop head with NOPs.
- Budget: finite budget after warmup for every template —
  BUDGET trap at loop head, counter advanced only by scalar
  iterations (idiom did not engage).
- NZCV: live-in combos (k1), fault before first flag def
  (k2 src fault), live-out via tail compare in every case.
- CRC: canonical table, corrupted first/middle/last entry
  (fallback, scalar result), table at window end/straddle,
  crc/fnv init variants incl. high bits, prime 0/1.
- Invalidation: host code change + `dbt_invalidate_range`,
  rerun tracks new code, `idiom_blocks` increases.
- Guard-fail repeat: overlap copy ×20, dispatcher entries
  bounded (fallback copy does not re-guard per iteration).
- Register aliasing: written reg aliasing an invariant
  (k1 P==C/P==Ptr, k3 T==B/T==P, k4 A==B/A==D/D==E/A==wzr,
  k2 A==D/T==S, k5 T==Buf/U==Crc/Crc==Fn) and SP roles
  (k1 Ptr==sp, k3 B==sp, k2 S==sp, k5 Buf==sp).

## Bug found and fixed: matcher aliasing holes

`idiom_match_loop` (src/dbt_emit.c) did not reject written
registers aliasing loop invariants, so the fast loop used entry
values where scalar semantics change the invariant per
iteration. Examples: fill-byte with pattern == counter filled a
constant byte instead of the decrementing counter's low byte;
matmul A==D computed crow+brow·aik instead of crow+crow·aik;
copy A==D clobbered the dst base. SP in base/counter roles was
also accepted (`idiom_load_guest(31)` yields 0, not SP).

Fix: each template now requires written regs pairwise distinct,
distinct from invariants, and not 31 — except pattern/scalar
roles where 31 is wzr/xzr and exact (k1/k3 pattern, k4 madd
scalar, k5 mul prime; unit-tested allowed). Matcher-only
change; no guard/fast-loop code touched, bench shapes
unaffected (all roles already distinct there).

Unit regression checks added in `src/dbt_unit_test.c`
(test_build7): k1 P==C, k1 P==Ptr, k3 T==B, k4 A==D,
k5 U==Crc rejected; k4 S==wzr allowed.

## Known scalar bug (not idiom, handed to scalar lane)

`strb w17,[x17],#1` (post-index store, Rt==Rn): DBT scalar
codegen applies writeback before reading the store value, so
the stored byte is the incremented pointer's low byte;
interpreter (and architecture pseudocode: data read before
writeback) stores the old value. Matcher now rejects this
shape for the idiom (unit-proven), so the remaining divergence
is purely scalar `emit_insn` writeback ordering. Suite case
`alias k1 P==Ptr` is marked `known_scalar_bug` (skipped,
printed) — remove the flag when scalar lane fixes it.

## Gate

Run 2026-12-22 late evening, tree shared with scalar/PIC lanes
(their in-flight changes included; idiom matcher fix on top).
Note: `qemu-compare/.qemu-extract-scratch/usr/bin/qemu-aarch64-static`
is a silent-exit-0 stub — do not use it for gates; real qemu
8.2.2 extracted from the apt-cache .deb was used here.

- idiom_diff: 210 cases, 209 pass, 0 fail, 1 skipped-known.
- src `make test`: unit 592 pass, smoke 36 pass.
- tests/run_tests.sh: host unit 20/20, guests-interp 32/32,
  random 24000/24000, native 25/25, fuzz 1000/1000. DBT suite
  crashes (SIGTRAP assert) in memcpy_test guest — **proven not
  idiom-related**: rebuilt harness with `idiom_match_loop`
  forced to return false crashes identically. Cause is the
  scalar lane's in-flight intra-block register caching
  (`alloc_scratch` assert in dbt_emit.c); theirs to fix.
- sys kernels: 15/15 interp PASS + DBT PASS; d_timer UART
  differs only by extra timer ticks under DBT (timing).
