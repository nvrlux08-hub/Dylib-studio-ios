#!/usr/bin/env python3
"""Local metrics driver.

If the DBT core sources exist (../src/*.c), builds host/metrics.c +
core as a static aarch64 binary and runs it under qemu-aarch64-static:
real dbt_get_stats code-quality numbers (host/guest insn ratio,
dispatcher entries, chain patches/hits, indirect exits) + checksum
verification. NO wall-clock claims from emulated execution.

If the core isn't there yet, falls back to static analysis of the
guest blobs (instruction count + branch/load/store mix) so the bench
shape is still documented. Labeled as static-only.

Usage: metrics.py [--interp] [bench_name]
"""
import os, re, subprocess, sys, glob

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "..", "src")
BENCHES = "fib_iter fib_rec sieve memcpy matmul vm crc32 qsort coremark".split()

def static_analysis():
    print("STATIC ANALYSIS ONLY (DBT core not present yet — no stats, no timing)")
    for b in BENCHES:
        elf = os.path.join(HERE, "build", "guest", b + ".elf")
        if not os.path.exists(elf):
            print(f"{b}: blob missing (run build_guest.sh)"); continue
        dis = subprocess.run(["llvm-objdump-23", "-d", elf],
                             capture_output=True, text=True).stdout
        mnems = re.findall(r"\t([a-z][a-z0-9.]*)", dis)
        total = len(mnems)
        branches = sum(1 for m in mnems if m.startswith("b") or m in ("cbz","cbnz","tbz","tbnz","ret"))
        loads = sum(1 for m in mnems if m.startswith(("ldr","ldp","ldur")))
        stores = sum(1 for m in mnems if m.startswith(("str","stp","stur")))
        print(f"{b:10s} static_insns={total:5d} branches={branches:4d} "
              f"loads={loads:4d} stores={stores:4d}")

def main():
    core = sorted(glob.glob(os.path.join(SRC, "*.c")) + glob.glob(os.path.join(SRC, "*.S")))
    core = [c for c in core if not any(k in os.path.basename(c) for k in ("test", "smoke"))]
    translator = [c for c in core if not c.endswith("dbt_interp.c")]
    if not core:
        static_analysis()
        return 0
    if not translator:
        # Interpreter only: link stub translator so interp checksums can
        # still be verified; DBT rows will trap UNIMPLEMENTED (labeled).
        print("NOTE: no translator core yet — stub translator linked; "
              "DBT rows will trap, interpreter rows are real.")
        stub = os.path.join(HERE, "..", "ios", "stub", "dbt_stub.c")
        # strip stub interp_* (real interpreter provides them)
        src = open(stub).read().split("/* === STUB ADAPTER")[0]
        stub_path = os.path.join(HERE, "build", "host", "dbt_stub_trimmed.c")
        os.makedirs(os.path.dirname(stub_path), exist_ok=True)
        open(stub_path, "w").write(src)
        core = core + [stub_path]
    print("core sources:", ", ".join(os.path.basename(c) for c in core))
    out = os.path.join(HERE, "build", "host", "metrics")
    cmd = ["clang", "--target=aarch64", "-O2", "-nostdlib", "-ffreestanding",
           "-static", "-fno-stack-protector", "-fno-vectorize",
           "-I", os.path.join(HERE, "host", "shim"),
           "-I", os.path.join(HERE, "include"),
           "-I", os.path.join(HERE, "build"),
           "-I", SRC,
           "-o", out,
           os.path.join(HERE, "host", "metrics.c"),
           os.path.join(HERE, "src", "bench_runner.c"),
           os.path.join(HERE, "src", "bench_registry.c"),
           os.path.join(HERE, "src", "bench_fib.c"),
           os.path.join(HERE, "src", "bench_sieve.c"),
           os.path.join(HERE, "src", "bench_mem.c"),
           os.path.join(HERE, "src", "bench_matmul.c"),
           os.path.join(HERE, "src", "bench_vm.c"),
           os.path.join(HERE, "src", "bench_crc.c"),
           os.path.join(HERE, "src", "bench_qsort.c"),
           os.path.join(HERE, "src", "bench_coremark.c"),
           ] + core + ["-fuse-ld=lld", "-Wl,-m,aarch64elf"]
    print("+", " ".join(cmd))
    r = subprocess.run(cmd)
    if r.returncode != 0:
        print("metrics build FAILED"); return r.returncode
    qemu = "qemu-aarch64-static"
    print(f"+ {qemu} {out} {' '.join(sys.argv[1:])}")
    print("(DBT under qemu: stats are real, speed is not — no timing claims)")
    return subprocess.run([qemu, out] + sys.argv[1:]).returncode

if __name__ == "__main__":
    sys.exit(main())
