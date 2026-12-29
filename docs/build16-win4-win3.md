# Build 16: win 4 (alias forwarding) + win 3 (proof lookahead, SMC hi=+inf)

2026-12-23. Build 15 device: matvec 142.33 ms (1.08x, FP pinning
confirmed), realistic geomean 1.7023x, geomean-8 1.1329x in a
thermal-drift session (regex native 52.38->68.05 across reps,
sha256 native 37.06->40.79, fib_rec 108.65 vs 101.88 build 14).
Ingested with thermal note; NOT frozen over build 14
(geomean-8 1.1269x frozen baseline remains).

## Win 4: duplicate-operand reuse + src-load alias forwarding

`src_reg()` installs the scratch alias immediately after the state
load (x9/x10, EL0, not cache_off), so a duplicate operand later in
the same insn (EXTR rn==rm, eor/add rn==rm, DP3 ra==rn) reuses it
and later insns forward until written. Build-12 reservation holds:
alloc_scratch already advanced next_scratch past the loaded scratch,
alias hits reserve too. `preload_dst()` movs from a live alias
instead of reloading state. Sys/idiom/leaf paths unchanged.

Ablation (qemu metrics, code-quality only): sha256 host_emitted
9486->9464, spill_ld 389->367; json 26908->26878, spill_ld
310->270; coremark 10226->10138, spill_ld 415->327; lz4/regex/
graph/qsort/memcpy/crc32 down; fib/vm/sieve/matmul/matvec
unchanged; no static regression anywhere.

## Win 3: proof-window lookahead + SMC hi=+infinity

SMC: proof_record takes int64 hi; SMC records INT64_MAX only when
the emitted check is one-sided (pow2 form or mem_off_valid
cmp-END form), EL0, no wrap-mask. The non-pow2 bounds-proven form
is two-sided and keeps finite width. lo never extends down;
finite+inf intervals do not merge across a gap. Pair SMC record
wrap guard aligned with single.

Lookahead: scan future imm-offset single/pair accesses with same
base in the block; widen the bounds-check window to cover them
(cap 512, rn not in {29,31}, guest_size>1024, conservative path
only). Record width stays the actually-checked mem_window.
Ablation flags DBT_PROOF_SMC_INF / DBT_PROOF_LOOKAHEAD default on;
flags-off reproduces win4 baseline exactly.

Ablation (both suites, checksums OK): coremark host_emitted
10138->7754 (mem_checks 238->115, proven 27->150 — lookahead),
sha256 9464->9210 (smc 82->72, mem 183->178), json 26878->26748
(smc 178->171), vm 3762->3672, regex/lz4 down; other benches
unchanged. Static counts only; device timing decides.

## Gate (shipped tree)

Unit 713 (13 win4 + 26 win3 checks), smoke 43 (3 SMC/cliff),
run_tests ALL PASS (host 20, guests 36, random 24000, qemu native
29, dbt-vs-interp 72, fuzz 1000/1000), idiom 210/210, leaf 13/13,
app-sequence full 15x5 (see BUILD-NOTES), kernels, ingest tests.
