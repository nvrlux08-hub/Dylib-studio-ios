# QEMU TCG comparison — feasibility (prep lane, 2026-12-22)

Goal (after build 7): fair QEMU TCG comparison, identical guest
workloads, same device (user iPhone, iOS 27.2.1) where feasible.
No IPA shipped from this lane. Nothing in `src/` or `bench/` history
was edited.

## Verdict

**Same-device QEMU TCG is feasible, but only via the UTM QEMU fork
route, not upstream QEMU, and not as a quick cross-build from this
Linux VM.** Realistic paths, ranked:

1. **UTM fork as companion app/framework (recommended).** UTM
   (utmapp/UTM, QEMU fork utmapp/qemu) already solves every iOS
   blocker below: QEMU built as a shared library/framework
   (`--enable-shared-lib`, in-process pthread, no fork/exec),
   split-WX JIT region support, libucontext coroutines, and on
   iOS 26+ a debugger-prepared RX region (same family of route as
   our brk-prepare dual-map). Full UTM.ipa (sideloaded) runs TCG JIT
   with StikDebug-class JIT enablement; UTM SE (App Store) runs
   TCTI threaded interpreter, no JIT. For a benchmark we need the
   TCG JIT variant, so sideloaded, JIT-enabled, exactly like
   DBTBench.
2. **Build UTM's QEMU fork ourselves** with their dependency
   scripts (glib, pixman, libffi, libiconv, gettext, libslirp,
   libucontext, zstd cross-compiled for aarch64-apple-ios), on a
   macOS/Xcode runner or with a restored iOS SDK + Darwin linker
   toolset here. This is a multi-hour porting/build project, not a
   configure flag.
3. **Upstream QEMU cross-build from this VM: blocked** (evidence
   below). Upstream has no iOS host support at all.
4. **Fallback (done, labeled not-same-device):** qemu-aarch64 TCG
   on x86 host vs native x86, identical bench sources. See
   `fallback/` + results in README.md. Useful as a sanity range for
   TCG overhead, not as the head-to-head proof.

## Evidence: upstream cross-build attempt (QEMU 9.2.0)

Source: qemu-9.2.0.tar.xz from download.qemu.org, sha256
`f859f0bc65e1f533d040bbe8c92bcfecee5af2c921a6687c652fb44d089bd894`
(kept in `src/`; extracted tree removed after attempt).
Logs in `logs/`.

- x86 host configure for `aarch64-linux-user` succeeds (meson 1.13.1
  + ninja 1.13.2 from wheels; glib 2.80 / pixman 0.42 present).
  So TCG itself builds here — for the wrong host.
- Cross `--cc="clang --target=aarch64-apple-ios17.0"` with
  `--target-list=aarch64-linux-user`:
  `ERROR: Unknown target name 'aarch64-linux-user'` — linux-user
  targets only exist when the host is Linux. **There is no
  qemu-aarch64 user-mode for an iOS host, upstream or UTM.**
  On-device comparison must therefore be softmmu (full-system) or a
  custom harness around TCG, not linux-user. This is the single
  most important scoping fact.
- Cross `aarch64-softmmu` fails in layers, each documented in logs:
  1. GNU ld rejects Mach-O (`unrecognised emulation mode: llvm`).
  2. Swift-toolchain ld64.lld: version-string probe breaks QEMU's
     compiler check; `-fuse-ld` unused-arg error under
     `-Werror=unused-command-line-argument`.
  3. Wrapper scripts (`bin/ios-clang`) fix flags, then:
     `ld64.lld: This version of lld does not support linking for
     platform iOS`, `library not found for -lSystem` — **no iOS SDK
     sysroot installed on this VM** (`swift sdk list`: none; SDK was
     wiped, Xcode_27.1.xip kept at ~/workspace/ipa-builder/xtool/).
     xtool's own ld64.lld is in its toolset tarball, but QEMU also
     needs cross glib/pixman/libucontext etc. before it can link.
  4. Even with SDK+deps, upstream lacks: iOS host config
     (`CONFIG_IOS`), split-WX/mirror JIT region support, shared-lib
     in-process entry, libucontext coroutine backend. All exist
     only in the UTM fork (originally proposed upstream 2020,
     never merged).

## User-mode vs softmmu for the comparison

- **linux-user**: ideal workload match (run guest blob as process),
  impossible on iOS host (above).
- **softmmu aarch64-softmmu, virt machine, 1 vCPU, TCG**: what UTM
  ships. Guest workload = bare-metal image running the same bench
  code (our sys/kernels style) or minimal Linux + static bench
  binary. Adds machine-model overhead (MMU/TLB, devices) that
  LazyDBT EL0 mode does not pay — fairness protocol must state
  this explicitly and ideally also compare LazyDBT system mode.
  See FAIRNESS.md.
- **Custom TCG harness**: link QEMU TCG libraries directly, feed
  guest blobs — closest to LazyDBT EL0, but QEMU has no supported
  embeddable TCG API; this is effectively forking QEMU internals.
  Not recommended for a first comparison.

## JIT memory on iOS 26+

Same constraint DBTBench already solved: executable memory only via
debugger-prepared region (brk protocol, dual rw/rx mapping) after
pairing + LocalDevVPN attach; MAP_JIT needs dynamic-codesigning
(stripped by SideStore). UTM fork's allocator has split-WX support
and newer iOS 26 callback-based RX preparation. Any QEMU companion
app must reuse that mechanism; TCG code buffer size configurable
(`-accel tcg,tb-size=...`).

## Licensing

- QEMU as a whole: **GPL-2.0** (LICENSE in tarball; TCG mostly
  BSD/MIT but parts GPLv2). Distributing a QEMU-containing IPA
  obliges corresponding source offer for the QEMU parts + license
  texts in bundle. UTM frontend is Apache-2.0, QEMU dynamically
  linked as framework — follow that separation: **companion app /
  separate framework, never copy QEMU/UTM code into LazyDBT core.**
- Our bench guest sources are ours; running them under QEMU does
  not infect them. Keep QEMU build scripts + source-offer note in
  the companion bundle `legal/`.
- Size: UTM-class QEMU framework + deps is tens of MB (vs
  DBTBench ~2 MB). Acceptable for a benchmark companion, note it.

## Next steps (after build 7)

1. Decide route 1 vs 2 with user: use UTM fork build scripts on a
   macOS runner (GitHub xcode runner, as other iOS QEMU projects
   do) vs restoring SDK here and cross-building deps locally.
   Note: Muse GitHub App cannot create repos/push workflows —
   user-side setup needed for CI route.
2. Minimal softmmu config: aarch64-softmmu only, TCG only, no
   display/audio/slirp/spice, virt machine, PL011 console,
   bare-metal bench image (reuse bench sources, checksum exit via
   semihosting or UART print + PSCI poweroff).
3. Implement FAIRNESS.md protocol in companion app: cold/warm,
   median/min/variance, checksum gate, same work amounts.
4. Ship QEMUBench companion IPA separately from DBTBench; ingest
   results into bench history as a distinct engine column (main
   builder owns history format change).
