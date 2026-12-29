# Build 13: build-12 memcpy/coremark checksum failure

## Device symptom (build 12, v1.8)

memcpy and coremark DBT FAILED every rep, checksums
`406366b7301fb06e` / `4a8240a8f098d085`, trap=2 (SVC) at
pc=0x10000020 (guest `_start` exit svc after bench return — the
guests ran to completion with wrong results; not a budget/exit
trap). Interp OK. fib_rec leaf_blocks=1 OK, vm/qsort/crc OK.
Ingested with FAILED note; geomean-8 invalid (null in
history.json; HISTORY.md table 1.18x is all-9 incomplete, never
quote as geomean-8).

## Reproduction

`tests/app_sequence.c` replicates the app harness (native warmup,
5x native + DBT cold/warm session + fresh headline session,
shared guest/16MiB cache/scratch). It reproduced both checksums
exactly, cold+headline FAILED, warm OK. Minimized further:
memcpy alone, 1 rep, no native, still FAILED — and
`bench/metrics.py memcpy` itself FAILED with the same checksum.
So this was not device-only and not app-sequence-only; the
build-12 "metrics 9/9" gate claim was stale/false for the shipped
sources. Lesson: gate numbers must come from the exact shipped
tree, rerun after the last edit.

## Root cause

Build-12 Tier-1 scratch-alias forwarding: `src_reg` returned
host x9/x10 holding a guest value without reserving that scratch
for the instruction being emitted. `next_scratch` still pointed
at x9, so a later operand/dest allocation in the same guest
instruction (quad/combine store data, pair operands, DP rm/dst)
reused x9/x10 and clobbered the forwarded operand before the
host instruction read it. Ablation: disabling scratch-alias
forwarding alone restored both checksums (spill_ld memcpy
45->110 = build-11 level); disabling addr CSE or extract-alias
did not.

## Fix

- `src_reg`: alias hit reserves the host reg
  (`next_scratch = max(next_scratch, host+1)`).
- CASP snapshot hard-codes x9/x10: clear scratch/pending aliases
  there (apply_writes only notes Rs/Rs+1).
- Addr CSE audit: K_LDAPUR forms address in x13 but was in the
  x13-preserving list in emit_insn — removed; apply_writes also
  clears addr for DC_ZVA/LDAPUR/EXCLUSIVE/LSE/CAS/CASP/
  SIMD_LDST (x13-forming, non-recording kinds).
- Idiom scalar copy: clear live tables before emission (vector
  body clobbered x9-x13), install pending live values per insn
  and clear addr after peepholes, matching the main loop.

Cost: coremark spill_ld 414->415, memcpy host emitted
4100->~4100 (reserve only bites when a second scratch is needed
in the same insn). Forwarding retained.

## Regression

`tests/run_app_sequence.sh` (memcpy+coremark 1 rep default,
`full` = 9 benches x 5 reps) — PASS after fix, both checksums
correct cold/warm/headline. Full gate + metrics 9/9 rerun on
the shipped tree before build 13 IPA.
