#!/usr/bin/env python3
"""Fuzz the decoder against objdump validity in structured spaces.

Generates random instruction words biased to the AdvSIMD / FP /
data-processing spaces (where whitelist gaps hide), disassembles them
with aarch64-linux-gnu-objdump, and reports words objdump accepts as
a real mnemonic but dbt_decode traps (K_UNIMPL/K_SYSTEM). Candidates
need assembler verification -- objdump accepts some reserved forms
(e.g. UMULH with Ra!=31).

Usage: coverage_fuzz.py [count] [seed]
"""
import collections
import os
import random
import re
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LINE = re.compile(r"^\s*[0-9a-f]+:\s+([0-9a-f]{8})\s+(\S+)")


def gen(rng, n):
    words = []
    for _ in range(n):
        r = rng.random()
        if r < 0.55:      # AdvSIMD vector/scalar: 0 Q U 01110 ...
            w = (rng.getrandbits(1) << 30) | (rng.getrandbits(1) << 29) \
                | (0b01110 << 24) | rng.getrandbits(24)
            if rng.random() < 0.3:
                w |= 1 << 28  # scalar forms
        elif r < 0.75:    # FP data-processing: 00011110 / 00011111
            w = (0b0001111 << 25) | (rng.getrandbits(1) << 24) \
                | rng.getrandbits(24)
        elif r < 0.9:     # DP reg / DP imm / load-store top bits
            w = rng.getrandbits(32) & 0x7FFFFFFF
        else:             # anything
            w = rng.getrandbits(32)
        words.append(w)
    return words


def main():
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 200000
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 42
    rng = random.Random(seed)
    words = gen(rng, n)
    helper = os.path.join(ROOT, "tests", "build", "coverage_scan")
    if not os.path.exists(helper):
        subprocess.run([sys.executable,
                        os.path.join(ROOT, "tests", "coverage_scan.py"),
                        "/dev/null"], capture_output=True)
    with tempfile.NamedTemporaryFile(suffix=".bin", delete=False) as f:
        f.write(struct.pack("<%dI" % len(words), *words))
        blob = f.name
    dis = subprocess.run(
        ["aarch64-linux-gnu-objdump", "-D", "-b", "binary",
         "-m", "aarch64", blob], capture_output=True, text=True).stdout
    os.unlink(blob)
    mnem = {}
    for line in dis.splitlines():
        m = LINE.match(line)
        if m:
            mnem[int(m.group(1), 16)] = m.group(2)
    uniq = sorted(set(words))
    kinds = subprocess.run([helper],
                           input="\n".join("%08x" % w for w in uniq),
                           capture_output=True, text=True).stdout.splitlines()
    gaps = collections.Counter()
    examples = {}
    for w, kline in zip(uniq, kinds):
        kind = int(kline.split()[1])
        m = mnem.get(w, ".inst")
        if kind in (0, 1) and m not in (".inst", "udf"):
            gaps[(kind, m)] += 1
            examples.setdefault((kind, m), w)
    print(f"{n} words ({len(uniq)} unique), seed={seed}: "
          f"{sum(gaps.values())} objdump-valid but decoder-traps")
    for (kind, m), c in gaps.most_common(40):
        print(f"  {'UNIMPL' if kind==0 else 'SYSTEM'} {m:12s} x{c:<6d} "
              f"e.g. {examples[(kind,m)]:08x}")


if __name__ == "__main__":
    main()
