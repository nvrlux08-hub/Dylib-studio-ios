#!/usr/bin/env python3
"""Audit real aarch64 binaries for encodings LazyDBT traps on.

Disassembles each binary with aarch64-linux-gnu-objdump, feeds every
instruction word through the real decoder (coverage_scan helper built
from src/dbt_decode.c), and aggregates K_UNIMPL / K_SYSTEM hits by
mnemonic. Static presence only: an ifunc variant behind a hwcap check
counts even if the guest kernel would never select it -- cross-check
against advertised ID registers before ranking.

Usage: coverage_scan.py [binary ...]   (defaults: Arch guest set)
"""
import collections
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULTS = [
    "sys/arch/initramfs-root/bin/busybox",
    "sys/arch/initramfs-root/lib/ld-musl-aarch64.so.1",
    "sys/arch/artifacts/rootfs/usr/lib/systemd/systemd",
    "sys/arch/artifacts/rootfs/usr/lib/libc.so.6",
    "sys/arch/artifacts/rootfs/usr/lib/libsystemd.so.0.44.0",
    "sys/arch/artifacts/rootfs/usr/lib/libcrypto.so.3",
]
LINE = re.compile(r"^\s*[0-9a-f]+:\s+([0-9a-f]{8})\s+(\S+)\s*(.*)$")


def build_helper():
    out = os.path.join(ROOT, "tests", "build", "coverage_scan")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    subprocess.run(
        ["clang", "-O2", "-I", os.path.join(ROOT, "src"),
         os.path.join(ROOT, "tests", "coverage_scan.c"),
         os.path.join(ROOT, "src", "dbt_decode.c"), "-o", out],
        check=True)
    return out


def scan(helper, path):
    dis = subprocess.run(
        ["aarch64-linux-gnu-objdump", "-d", path],
        capture_output=True, text=True).stdout
    insns = []
    for line in dis.splitlines():
        m = LINE.match(line)
        if m:
            insns.append((m.group(1), m.group(2), m.group(3).strip()))
    words = "\n".join(w for w, _, _ in insns)
    kinds = subprocess.run([helper], input=words, capture_output=True,
                           text=True).stdout.splitlines()
    assert len(kinds) == len(insns), (len(kinds), len(insns))
    traps = collections.Counter()
    examples = {}
    for (w, mnem, ops), kline in zip(insns, kinds):
        kind = int(kline.split()[1])
        if kind in (0, 1):  # K_UNIMPL / K_SYSTEM
            key = (kind, mnem)
            traps[key] += 1
            examples.setdefault(key, (w, ops))
    return len(insns), traps, examples


def main():
    helper = build_helper()
    paths = sys.argv[1:] or [os.path.join(ROOT, p) for p in DEFAULTS]
    for path in paths:
        if not os.path.exists(path):
            print(f"== {path}: MISSING")
            continue
        total, traps, examples = scan(helper, path)
        n_trap = sum(traps.values())
        print(f"== {os.path.relpath(path, ROOT)}: {total} insns, "
              f"{n_trap} trapping sites ({100.0*n_trap/max(total,1):.3f}%)")
        for (kind, mnem), count in traps.most_common():
            w, ops = examples[(kind, mnem)]
            label = "UNIMPL" if kind == 0 else "SYSTEM"
            print(f"   {label} {mnem:12s} x{count:<6d} e.g. {w} {mnem} {ops}")


if __name__ == "__main__":
    main()
