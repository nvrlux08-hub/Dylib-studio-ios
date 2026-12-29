# Rust evaluation — LazyDBT emitter prototype

Date: 2026-12-22. Scope: evaluation/prototype only, in `rust-eval/`.
No C core files were edited. No IPA was rebuilt.

## Toolchain

- Pre-installed in `~/.cargo/bin` (not on PATH): rustup, rustc
  **1.100.1** (20ddd0171, 2026-11-25), cargo 1.100.1.
- Targets installed: `x86_64-unknown-linux-gnu` (host),
  `aarch64-apple-ios` (already present), `aarch64-unknown-linux-gnu`
  (added during this evaluation via `rustup target add`).
- `cargo build --release --lib` succeeds for both aarch64 targets.
  The bench *binary* does not cross-link on this VM (no aarch64
  linker/sysroot configured) — library builds are the relevant
  artifact for iOS integration anyway.

## Prototype

`src/lib.rs` mirrors, bit-for-bit, the bounded emitter component of
`src/dbt_emit.c`:

- All 19 `enc_*` host-instruction constructors + `set_field`
- `emit_mov_imm64` (movz/movn/movk chunk selection)
- `emit_add_imm64` (imm12 / shifted / x15-temp paths)
- `pin_host` guest→host register map
- `Emitter` word buffer (mirror of C `emit` + `ew()`)
- `extern "C"` shims showing the FFI surface (`lazydbt_rs_*`),
  including a batch entry point (`lazydbt_rs_emit_mov_imm64`)

Interface: pure `enc_* -> u32` functions, append-only emitter,
no allocation in constructors, invalid input masked exactly as C
masks it (parity first; a real port should add debug assertions /
newtype register wrappers — see Risks).

## Correctness evidence

`c_ref.c` extracts the `enc_*` constructors **verbatim from
`../src/dbt_emit.c`** at build time (sed range `set_field`..
`enc_msr_nzcv`, Makefile fails loudly if extraction breaks) and
generates shared test vectors sweeping registers, immediates,
offsets (incl. negative/unscaled/pair), branch offsets (incl.
range extremes ±33,554,431/-33,554,432), tbz bits, NZCV, pin map,
set_field, and full word sequences for mov_imm64/add_imm64
(11 constants × registers, 12 add values incl. all three paths).

Result: **975/975 vectors match** (`make test`, cargo test
--release). Bench checksums also identical C vs Rust
(477923772558233918), proving the emitted streams match on the
bench workload too.

Reproduce: `cd rust-eval && make test && make bench`

## Measurements (host x86_64, shared VM — noisy, best-of runs)

Workload (identical C and Rust): 20M iterations of a synthetic
block stream — mov_imm64 + add_imm + ldr_x + str_x + bcond emitted
into a ring buffer, checksum-verified.

| | best | typical range |
|---|---|---|
| C (`cc -O2`) | 33.3 Mblock/s | 22–33 |
| Rust (`opt-level=3`, fat LTO) | 38.1 Mblock/s | 19–38 |

Interpretation: **emission throughput is at parity within noise.**
The VM is shared with other agents; run-to-run variance (±40%)
exceeds any C-vs-Rust delta. There is no evidence Rust translates
faster, and no evidence it translates slower. Translation time is
not currently the bottleneck anyway (on-device warmup ≈ steady
state in build 4 results); generated-code quality is.

FFI granularity: per-word `extern "C"` call measured 0.42 ns/call
in-process (inlined by LTO in the same binary — a lower bound).
Across a real staticlib boundary without LTO it will be a plain
function call, still small vs emission work, but the design rule
stands: **batch at block granularity** (translate a whole block in
Rust, return word buffer), never per-instruction FFI from C.

## Binary size impact

- Rust bench binary (stripped, fat LTO): 322,600 B vs C bench
  20,472 B. The delta is the Rust std runtime, not emitter code.
- `liblazydbt_emit.a`: 23.6 MB host / 18.6 MB iOS / 24.7 MB
  linux-aarch64 — archives bundle std; **do not read these as
  linked size.**
- Linked test: tiny C program + Rust staticlib, stripped:
  **1,016,960 B** total. So std-based Rust costs ~1 MB in the
  final binary. DBTBench.ipa is ~2.05 MB today; +1 MB is material
  but not fatal.
- Mitigation: `no_std` + `alloc` (emitter needs only `Vec`) or
  `panic=abort` + `-Z build-std` with `panic_immediate_abort`
  typically cuts this to tens of KB. Not prototyped here; listed
  as a migration step with size budget to verify.

## Recommendation

**Do not port for speed. Port selectively for optimizer
complexity/safety, in this order:**

1. **Block cache + indirect cache + chain bookkeeping** (first):
   hash maps, incoming-chain lists, SMC page refcounts,
   invalidation — the most pointer/ownership-heavy C in the
   runtime, where Rust's borrow checker pays for itself and
   where bugs are silent corruption. Batch FFI: lookup/insert/
   invalidate whole blocks.
2. **Optimizer passes** (adaptive hot-block re-optimization,
   regalloc, superblock formation): graph/dataflow code that
   will grow; Rust enums + pattern matching over decoded IR are
   a genuine productivity/correctness win vs C switch tables.
3. **Decoder**: table-driven, exhaustiveness checking catches
   unhandled families at compile time — valuable as coverage
   grows toward SVE/crypto corners.
4. **Emitter last**: it is already simple, verified, and at
   parity; port only when the optimizer needs to emit directly
   without FFI round-trips. This prototype proves it *can* be
   done bit-exactly when that day comes.
5. **Never port**: trampoline assembly, generated-code execution
   path, interpreter oracle (keep it independent — its value is
   being a second implementation).

Expected benefit, honestly: generated-code speed unchanged
(codegen-bound); translation speed unchanged (parity measured);
fewer memory-safety bugs in bookkeeping; faster/safer iteration
on optimizer complexity. Cost: ~1 MB std runtime unless no_std,
build pipeline complexity (cargo + xtool staticlib linking,
aarch64-apple-ios target), FFI boundary discipline.

## Risks

- **Parity masking**: prototype masks invalid regs/offsets like
  C. A port should use newtypes (`HostReg(u8)` with checked
  constructors in debug) — but then vectors must be regenerated
  to assert rejection, not masking.
- **panic=abort across FFI**: a Rust panic in translator code
  aborts the app. Acceptable only if translator input is
  validated; guest-controlled input (SMC, malformed blocks)
  must never reach an unwrap.
- **Build reproducibility**: cargo registry access on this VM,
  SDK wipes, xtool linking a Rust staticlib (needs `-lpthread`
  equivalents / Security framework on iOS for std) — all must be
  proven in the IPA pipeline before committing.
- **Two-language drift**: every C emitter change needs vector
  regeneration; Makefile extraction makes drift fail loudly,
  but only if `make test` runs in CI/regression.

## Migration plan (preserving correctness suite)

1. Land `rust-eval` as-is; add `make -C rust-eval test` to
   regression runs so parity is continuously checked.
2. no_std+alloc conversion of the prototype; verify linked size
   budget (<100 KB) and parity still 975/975.
3. Prove iOS pipeline: link Rust staticlib into a throwaway
   DBTBench variant, verify IPA structure/signing/entitlements,
   phone launch + JIT + bench checksums unchanged.
4. Port block-cache/indirect-cache behind batch FFI; full suite
   (unit/harness/fuzz/kernels) green + on-device bench history
   compared vs build 4 baseline before/after.
5. Optimizer passes in Rust as adaptive tier lands; decoder
   next; emitter only if FFI round-trips show in profiles.
6. At each step: C implementation remains until Rust passes the
   identical suite; rollback = relink C object.
