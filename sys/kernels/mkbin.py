#!/usr/bin/env python3
"""ELF PT_LOAD segments -> flat binary at lowest p_paddr (objcopy -O binary)."""
import struct, sys
d = open(sys.argv[1],'rb').read()
assert d[:4] == b'\x7fELF' and d[4] == 2 and d[5] == 1
phoff, = struct.unpack_from('<Q', d, 32)
phentsize, phnum = struct.unpack_from('<HH', d, 54)
segs = []
for i in range(phnum):
    p_type, _, p_off, _, p_paddr, p_filesz, _, _ = struct.unpack_from('<IIQQQQQQ', d, phoff + i*phentsize)
    if p_type == 1 and p_filesz: segs.append((p_paddr, p_off, p_filesz))
base = min(s[0] for s in segs); end = max(s[0]+s[2] for s in segs)
out = bytearray(end - base)
for paddr, off, sz in segs: out[paddr-base:paddr-base+sz] = d[off:off+sz]
open(sys.argv[2],'wb').write(out)
print(f"{sys.argv[2]}: {len(out)} bytes at {base:#x}")
