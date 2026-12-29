# LazyDBT build 14 scalar lane: V5/V6 subsets, deferrals

Scope: vm V5 SMC-disjoint proof and/or V6 range/masked-index bounds
proof (`docs/vm-analysis.md`), tier-3 loop-carry phase 0 counting
(`docs/superblock-design.md` §3.1). Picked by evidence/risk;
measurement-first, no device claims. Baseline: build 13 device
all checksums OK, geomean-8 1.1318x (history.json), vm 181.06 ms,
coremark 131.92 ms / 1.17x, fib_rec 104.03 leaf_blocks=1,
qsort 88.55 ms. Local baseline metrics (qemu, code quality only):
vm host_emitted=3938 mem_checks=71 mem_proven=36 smc_checks=29
(system-clang-23 blobs; shipped swift-clang blobs differ, see Ablation).

## Why full V5/V6 do not apply to vm as documented

The vm-analysis estimates assumed proofs could be made absolute.
In the current emitter they cannot, for vm specifically:

- Handler r[] accesses are `[x11, w13/w14, uxtw #3]` where x11 is
  the guest stack frame (runtime value, ~64 B below the window
  top) and rd/rs are `ubfx #8` fields produced in the *dispatch*
  block (cross-block). A base-margin guard for index <= 255 needs
  base <= size-2048, which is false for the stack frame, so the
  guard form slow-exits every handler. A tighter speculative
  bound (rd <= 15) still needs the margin check and fails for
  rd=10..12 ops, whose fallback would be interpreter-stepping.
- The handler store is bounds-*proven* only relatively (same
  base+index as the preceding r[rd] load check). Its absolute
  address is unknown at emit time, so "proven range disjoint
  from SMC span" is not provable without a runtime guard that
  costs as much as the SMC check itself (one store per handler
  block, nothing to hoist over).
- Dispatch table `ldrb [x10, x16]`: op <= 10 is proven in-block
  (and/cmp), but x10 (adr table base) is set in the setup block,
  so the base is not const in the dispatch block. Base-margin
  guard = same cost as the access check it replaces.
- data[] LOAD/STORE: `and #0x3ff` index in-block, base x8 =
  scratch+4096 runtime value, one access per handler block.
  Same guard-cost problem.

Full V5 (span-disjoint skip) additionally needs span-growth
invalidation: a range disjoint at emit time can be translated
later, so skipping the check is only sound with a per-block
dependency freed on span expansion into the range. That
machinery is only worth building when a consumer exists; the
const-address store consumer is ~absent in the benches (stores
go to scratch/stack). Deferred with that reason, not forgotten:
dependency-hull design is sketched in vm-analysis V5.

## Shipped instead (safe subsets, ablated locally)

1. **SMC absolute-end check** (V5-adjacent slimming): the
   `DBT_RT_SMC_END` runtime slot now holds the absolute span-end
   VA (guest_base when span empty) instead of the end offset.
   EL0 pow2 epilogue is `ldur x16,[end]; sub x16,x13,x16;
   tbnz x16,#63` = 3 host for every store. Bounds-proven stores
   previously paid a 4th insn recomputing the bounds offset in
   x15. Soundness: a store inside the span always triggers
   ((addr-end) mod 2^64 sign bit set when 0 < end-addr < 2^63;
   span is far narrower); stores below smc_lo false-positive to
   the dispatcher page_refs check exactly as before. Non-pow2
   and combine-fault stub sites updated to compare x13 vs the
   absolute end. vm: host_emitted 3938 -> 3930 (8 sites),
   dynamic est. -1 host insn per handler store = -31/iter
   (~1.6% of vm host insns/iter at build-9 accounting; estimate,
   device falsifies). No stp-to-state anywhere.
2. **V6 const-base + masked-index bounds proof**: intra-block
   known-zero-bit tracking (AND-imm mask, UBFX width, unsigned
   narrow load, ldr w literal; cleared by note_write/all,
   installed after apply_writes). A reg-offset access whose base
   is a known constant and whose whole masked-index range
   (uxtw/sxtw/lsl/sxtx; signed forms need the sign bit known
   zero) fits the guest window skips the bounds check. This is
   the sound, span-independent core of V6; it fires on
   adr-table + masked-index shapes. Unit tests pin: proof fires
   (lsl + sxtw), index rewrite invalidates, too-wide mask keeps
   the check. Bench ablation below reports emitted deltas
   honestly, including zero-hit benches.

## Deferred

- **V5 full SMC-disjoint skip**: no absolute-range consumer in
  benches; needs span-growth dependency invalidation. Revisit
  with a guest profile showing const-address stores, or as part
  of trace/superblock multi-range SMC.
- **V6 cross-block ranges / base-margin guards**: vm ranges are
  cross-block and the stack base fails margin (above). The
  general form needs either cross-block range records with
  write invalidation across chained blocks (state coherence at
  every entry path) or speculative guards with a baseline-block
  fallback version — both are tier-3/trace machinery, not a
  peephole. Revisit inside superblock formation where dispatch
  + handler are one segment and rd/rs ranges are in-segment.
- **Tier-3 phase 0 counting epoch**: counting-only adds a
  counter RMW + stub hop to every tier-2 backedge for the first
  8192 iterations (whole life for short loops) with zero benefit
  until trace formation exists. Shipping that tax in a speed
  build to measure it on device would regress short-loop guests
  for information local ablation can bound: ~5 host insns per
  backedge during the epoch, then direct chaining as today.
  Deferred until phase 1 (loop-carry) is ready to land in the
  same build, so the tax buys the win. Eligibility restriction
  (only count trace-eligible heads) remains the mitigation.

## Ablation (local metrics, checksums PASS)

SMC slimming, measured on system-clang-23 guest blobs before the
guest-compiler pin below (delta is emitter-side, blob-independent
in kind): host_emitted matmul 6388->6372, vm 3938->3930,
crc32 3080->3064, qsort 8188->8176, coremark 10682->10674,
fib_iter/fib_rec/sieve/memcpy unchanged; mem_checks/mem_proven/
smc_checks unchanged everywhere. V6 proof: zero hits in both
suites (metrics identical with consumer disabled) — kept as an
emit-time-only foundation, no hot-path tax when it does not fire.

Guest-compiler pin (found during build 14 packaging): IPA guest
blobs are compiled by the swift-toolchain clang (build_ipa.sh PATH),
which produces different blobs than system clang 23 (crc32 952 vs
1824 B). Build 13 shipped swift-clang blobs; all nine synthetic
build-14 blobs are byte-identical to build 13's embedded blobs, so
geomean-8 comparability holds. build_guest.sh/build_realistic.sh
now pin the swift clang so gate blobs == shipped blobs (verified:
all 15 blobs found byte-exact in the packaged IPA). Shipped-blob
metrics: vm host_emitted=3762 mem_checks=63 mem_proven=36
smc_checks=29; realistic host/guest_live json 10.431, sha256 8.636,
lz4 9.704, regex 9.630, graph 10.168, matvec 8.063. Dynamic
savings are host-insn estimates, not time claims.
