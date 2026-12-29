#!/usr/bin/env python3
"""Randomized ALU differential vectors: interpreter vs Python model.

Generates build/random_vectors.h with single-instruction test cases
(Rd=x3, Rn=x4, Rm=x5, Ra=x6) and expected Rd + NZCV computed by an
independent Python model of ARM semantics. Seeded: reproducible.
Usage: gen_random.py [count] [seed]
"""
import random
import struct
import sys
import os

COUNT = int(sys.argv[1]) if len(sys.argv) > 1 else 24000
SEED = int(sys.argv[2]) if len(sys.argv) > 2 else 0x1A2B3C4D
rng = random.Random(SEED)

M64 = (1 << 64) - 1

def mask(w):
    return (1 << w) - 1

def sext(v, w):
    v &= mask(w)
    return v - (1 << w) if v >> (w - 1) else v

def add_carry(x, y, carry, w):
    m = mask(w)
    x &= m; y &= m
    usum = x + y + carry
    r = usum & m
    n = (r >> (w - 1)) & 1
    z = 1 if r == 0 else 0
    c = 1 if usum >> w else 0
    ssum = sext(x, w) + sext(y, w) + carry
    v = 1 if ssum != sext(r, w) else 0
    return r, (n << 31) | (z << 30) | (c << 29) | (v << 28)

def shift_reg(v, typ, amt, w):
    v &= mask(w)
    amt &= w - 1
    if typ == 0:
        return (v << amt) & mask(w)
    if typ == 1:
        return v >> amt
    if typ == 2:
        return (sext(v, w) >> amt) & mask(w)
    return ((v >> amt) | (v << (w - amt))) & mask(w) if amt else v

def cond_holds(nzcv, cond):
    n = (nzcv >> 31) & 1; z = (nzcv >> 30) & 1
    c = (nzcv >> 29) & 1; v = (nzcv >> 28) & 1
    table = [z, c, n, v, c and not z, n == v, (n == v) and not z, True]
    r = table[cond >> 1]
    if cond & 1 and cond != 0xF:
        r = not r
    return bool(r)

def crc32(crc, data, nbytes, castagnoli):
    poly = 0x82F63B78 if castagnoli else 0xEDB88320
    for i in range(nbytes):
        crc ^= (data >> (8 * i)) & 0xFF
        for _ in range(8):
            crc = (crc >> 1) ^ (poly & (-(crc & 1) & 0xFFFFFFFF))
            crc &= 0xFFFFFFFF
    return crc

INTERESTING = [0, 1, 2, 0x7FFFFFFFFFFFFFFF, 0x8000000000000000, M64,
               0xFFFFFFFF, 0x80000000, 0x7FFFFFFF, 0x123456789ABCDEF0,
               0xAAAAAAAAAAAAAAAA, 0x5555555555555555, 63, 64, 31, 32]

def rand_val():
    if rng.random() < 0.35:
        return rng.choice(INTERESTING)
    return rng.getrandbits(rng.choice([8, 16, 32, 64]))

RD, RN, RM, RA = 3, 4, 5, 6
vectors = []

def emit(insn, rn_val, rm_val, ra_val, rd_init, nzcv_in, rd_expect, nzcv_expect):
    vectors.append((insn, rn_val & M64, rm_val & M64, ra_val & M64,
                    rd_init & M64, nzcv_in, rd_expect & M64, nzcv_expect))

def gen_one():
    kind = rng.randrange(14)
    sf = rng.randrange(2)
    w = 64 if sf else 32
    a, b, acc, rd_init = rand_val(), rand_val(), rand_val(), rand_val()
    nzcv_in = rng.randrange(16) << 28
    if kind == 0:  # add/sub shifted reg
        sub, setf = rng.randrange(2), rng.randrange(2)
        shift, amt = rng.randrange(3), rng.randrange(w)
        insn = (sf << 31) | (sub << 30) | (setf << 29) | (0x0B << 24) | \
               (shift << 22) | (RM << 16) | (amt << 10) | (RN << 5) | RD
        bv = shift_reg(b, shift, amt, w)
        r, nz = add_carry(a & mask(w), (~bv) & mask(w) if sub else bv,
                          1 if sub else 0, w)
        emit(insn, a, b, acc, rd_init, nzcv_in, r, nz if setf else nzcv_in)
    elif kind == 1:  # logical shifted reg
        opc, n = rng.randrange(4), rng.randrange(2)
        shift, amt = rng.randrange(4), rng.randrange(w)
        insn = (sf << 31) | (opc << 29) | (0x0A << 24) | (shift << 22) | \
               (n << 21) | (RM << 16) | (amt << 10) | (RN << 5) | RD
        bv = shift_reg(b, shift, amt, w)
        if n:
            bv = (~bv) & mask(w)
        av = a & mask(w)
        r = [av & bv, av | bv, av ^ bv, av & bv][opc] & mask(w)
        nz = nzcv_in
        if opc == 3:
            nz = (((r >> (w - 1)) & 1) << 31) | ((1 if r == 0 else 0) << 30)
        emit(insn, a, b, acc, rd_init, nzcv_in, r, nz)
    elif kind == 2:  # add/sub imm
        sub, setf, sh = rng.randrange(2), rng.randrange(2), rng.randrange(2)
        imm12 = rng.randrange(4096)
        insn = (sf << 31) | (sub << 30) | (setf << 29) | (0x22 << 23) | \
               (sh << 22) | (imm12 << 10) | (RN << 5) | RD
        imm = imm12 << (sh * 12)
        r, nz = add_carry(a & mask(w), (~imm) & mask(w) if sub else imm,
                          1 if sub else 0, w)
        emit(insn, a, b, acc, rd_init, nzcv_in, r, nz if setf else nzcv_in)
    elif kind == 3:  # logical imm (construct valid bitmask)
        opc = rng.randrange(4)
        esize = rng.choice([e for e in (2, 4, 8, 16, 32, 64) if sf or e <= 32])
        ones = rng.randrange(1, esize)
        rot = rng.randrange(esize)
        elem = ((1 << ones) - 1)
        elem = ((elem >> rot) | (elem << (esize - rot))) & mask(esize) if rot else elem
        imm = 0
        for i in range(0, 64, esize):
            imm |= elem << i
        imm &= mask(w)
        # encode N/immr/imms
        if esize == 64:
            n, immr, imms = 1, rot, ones - 1
        else:
            n = 0
            # imms = (ones-1) with bits above log2(esize) set per encoding:
            # imms<5:len> = ones pattern: imms = ((0x3F << (log2(esize)+1)) & 0x3F) | (ones-1) ... standard:
            import math
            ln = int(math.log2(esize))
            imms = (((1 << (6 - ln)) - 1) << (ln + 1) & 0x3F) | (ones - 1)
            # the above sets imms bits [5:ln+1]=1, bit ln=0
            immr = rot
        insn = (sf << 31) | (opc << 29) | (0x24 << 23) | (n << 22) | \
               (immr << 16) | (imms << 10) | (RN << 5) | RD
        av = a & mask(w)
        r = [av & imm, av | imm, av ^ imm, av & imm][opc] & mask(w)
        nz = nzcv_in
        if opc == 3:
            nz = (((r >> (w - 1)) & 1) << 31) | ((1 if r == 0 else 0) << 30)
        emit(insn, a, b, acc, rd_init, nzcv_in, r, nz)
    elif kind == 4:  # move wide
        opc = rng.choice([0, 2, 3])
        hw = rng.randrange(4 if sf else 2)
        imm16 = rng.randrange(65536)
        insn = (sf << 31) | (opc << 29) | (0x25 << 23) | (hw << 21) | \
               (imm16 << 5) | RD
        if opc == 0:
            r = (~(imm16 << (hw * 16))) & mask(w)
        elif opc == 2:
            r = (imm16 << (hw * 16)) & mask(w)
        else:
            r = (rd_init & mask(w) & ~(0xFFFF << (hw * 16))) | (imm16 << (hw * 16))
            r &= mask(w)
        emit(insn, a, b, acc, rd_init, nzcv_in, r, nzcv_in)
    elif kind == 5:  # bitfield
        opc = rng.randrange(3)
        immr, imms = rng.randrange(w), rng.randrange(w)
        insn = (sf << 31) | (opc << 29) | (0x26 << 23) | (sf << 22) | \
               (immr << 16) | (imms << 10) | (RN << 5) | RD
        # model via wmask/tmask
        esize = w
        s, r_ = imms, immr
        welem = mask(s + 1)
        wmask = ((welem >> r_) | (welem << (esize - r_))) & mask(esize) if r_ else welem
        tmask = mask(((s - r_) % esize) + 1)
        src = a & mask(w)
        dst = rd_init & mask(w)
        rot = shift_reg(src, 3, immr, w)
        bot = (rot & wmask) | (dst & ~wmask if opc == 1 else 0)
        if opc == 1:
            top = dst
        elif opc == 0 and (src >> s) & 1:
            top = mask(w)
        else:
            top = 0
        r = ((top & ~tmask) | (bot & tmask)) & mask(w)
        emit(insn, a, b, acc, rd_init, nzcv_in, r, nzcv_in)
    elif kind == 6:  # extr
        imms = rng.randrange(w)
        insn = (sf << 31) | (0x27 << 23) | (sf << 22) | (RM << 16) | \
               (imms << 10) | (RN << 5) | RD
        av, bv = a & mask(w), b & mask(w)
        r = av if imms == 0 else ((av << (w - imms)) | (bv >> imms)) & mask(w)
        emit(insn, a, b, acc, rd_init, nzcv_in, r, nzcv_in)
    elif kind == 7:  # dp3
        form = rng.randrange(6)
        o0 = rng.randrange(2)
        if form == 0:
            insn = (sf << 31) | (0x1B << 24) | (RM << 16) | (o0 << 15) | \
                   (RA << 10) | (RN << 5) | RD
            r = (acc + (-(a * b) if o0 else a * b)) & mask(w)
            emit(insn, a, b, acc, rd_init, nzcv_in, r, nzcv_in)
        elif form in (1, 2):
            op31 = 1 if form == 1 else 5  # smaddl / umaddl
            insn = (1 << 31) | (0x1B << 24) | (op31 << 21) | (RM << 16) | \
                   (o0 << 15) | (RA << 10) | (RN << 5) | RD
            if form == 1:
                prod = sext(a, 32) * sext(b, 32)
            else:
                prod = (a & 0xFFFFFFFF) * (b & 0xFFFFFFFF)
            r = (acc + (-prod if o0 else prod)) & M64
            emit(insn, a, b, acc, rd_init, nzcv_in, r, nzcv_in)
        elif form in (3, 4):
            op31 = 2 if form == 3 else 6  # smulh / umulh
            insn = (1 << 31) | (0x1B << 24) | (op31 << 21) | (RM << 16) | \
                   (31 << 10) | (RN << 5) | RD
            if form == 3:
                r = (sext(a, 64) * sext(b, 64) >> 64) & M64
            else:
                r = ((a & M64) * (b & M64) >> 64) & M64
            emit(insn, a, b, acc, rd_init, nzcv_in, r, nzcv_in)
        else:
            gen_one()
    elif kind == 8:  # adc/sbc
        sub, setf = rng.randrange(2), rng.randrange(2)
        insn = (sf << 31) | (sub << 30) | (setf << 29) | (0xD0 << 21) | \
               (RM << 16) | (RN << 5) | RD
        carry = (nzcv_in >> 29) & 1
        bv = b & mask(w)
        r, nz = add_carry(a & mask(w), (~bv) & mask(w) if sub else bv, carry, w)
        emit(insn, a, b, acc, rd_init, nzcv_in, r, nz if setf else nzcv_in)
    elif kind == 9:  # csel family
        op, op2 = rng.randrange(2), rng.randrange(2)
        cond = rng.randrange(16)
        insn = (sf << 31) | (op << 30) | (0xD4 << 21) | (RM << 16) | \
               (cond << 12) | (op2 << 10) | (RN << 5) | RD
        av, bv = a & mask(w), b & mask(w)
        alt = [bv, (bv + 1) & mask(w), (~bv) & mask(w), (-bv) & mask(w)][op * 2 + op2]
        r = av if cond_holds(nzcv_in, cond) else alt
        emit(insn, a, b, acc, rd_init, nzcv_in, r, nzcv_in)
    elif kind == 10:  # ccmp/ccmn
        sub = rng.randrange(2)
        cond = rng.randrange(16)
        imm_form = rng.randrange(2)
        nzcv_imm = rng.randrange(16)
        rm_field = rng.randrange(32) if imm_form else RM
        insn = (sf << 31) | (sub << 30) | (1 << 29) | (0xD2 << 21) | \
               (rm_field << 16) | (cond << 12) | (imm_form << 11) | \
               (RN << 5) | nzcv_imm
        if cond_holds(nzcv_in, cond):
            bv = rm_field if imm_form else b & mask(w)
            _, nz = add_carry(a & mask(w), (~bv) & mask(w) if sub else bv,
                              1 if sub else 0, w)
        else:
            nz = nzcv_imm << 28
        emit(insn, a, b, acc, rd_init, nzcv_in, rd_init & M64, nz)
        # rd unchanged: harness compares x3 == rd_init (full 64-bit)
    elif kind == 11:  # dp2 div/shift-var/crc
        form = rng.randrange(8)
        if form < 6:
            opcode = [0x02, 0x03, 0x08, 0x09, 0x0A, 0x0B][form]
            insn = (sf << 31) | (0xD6 << 21) | (RM << 16) | (opcode << 10) | \
                   (RN << 5) | RD
            av, bv = a & mask(w), b & mask(w)
            if form == 0:
                r = av // bv if bv else 0
            elif form == 1:
                sa, sb = sext(av, w), sext(bv, w)
                if sb == 0:
                    r = 0
                elif sa == -(1 << (w - 1)) and sb == -1:
                    r = 1 << (w - 1)
                else:
                    q = abs(sa) // abs(sb)
                    r = (-q if (sa < 0) != (sb < 0) else q) & mask(w)
            else:
                r = shift_reg(av, form - 2, bv & (w - 1), w)
            emit(insn, a, b, acc, rd_init, nzcv_in, r & mask(w), nzcv_in)
        else:
            sz = rng.randrange(4)
            cast = rng.randrange(2)
            sf_crc = 1 if sz == 3 else 0
            opcode = 0x10 + sz + (4 if cast else 0)
            insn = (sf_crc << 31) | (0xD6 << 21) | (RM << 16) | \
                   (opcode << 10) | (RN << 5) | RD
            r = crc32(a & 0xFFFFFFFF, b, 1 << sz, cast)
            emit(insn, a, b, acc, rd_init, nzcv_in, r, nzcv_in)
    elif kind == 12:  # dp1
        form = rng.randrange(6)
        if form == 3 and not sf:
            form = 2
        opcode = form
        insn = (sf << 31) | (1 << 30) | (0xD6 << 21) | (opcode << 10) | \
               (RN << 5) | RD
        av = a & mask(w)
        if form == 0:  # rbit
            r = int(format(av, f"0{w}b")[::-1], 2)
        elif form == 1:  # rev16
            r = 0
            for i in range(0, w, 16):
                h = (av >> i) & 0xFFFF
                r |= (((h >> 8) | (h << 8)) & 0xFFFF) << i
        elif form == 2:  # rev32/rev
            if sf:
                r = (struct.unpack("<I", struct.pack(">I", av & 0xFFFFFFFF))[0] << 32) | \
                    struct.unpack("<I", struct.pack(">I", av >> 32))[0]
            else:
                r = struct.unpack("<I", struct.pack(">I", av))[0]
        elif form == 3:  # rev64
            r = struct.unpack("<Q", struct.pack(">Q", av))[0]
        elif form == 4:  # clz
            r = w - av.bit_length() if av else w
        else:  # cls
            if av == 0 or av == mask(w):
                r = w - 1
            else:
                sign = (av >> (w - 1)) & 1
                v = (~av) & mask(w) if sign else av
                r = (w - v.bit_length()) - 1
        emit(insn, a, b, acc, rd_init, nzcv_in, r & mask(w), nzcv_in)
    else:  # add/sub extended reg
        sub, setf = rng.randrange(2), rng.randrange(2)
        option = rng.randrange(8)
        imm3 = rng.randrange(5)
        insn = (sf << 31) | (sub << 30) | (setf << 29) | (0x0B << 24) | \
               (1 << 21) | (RM << 16) | (option << 13) | (imm3 << 10) | \
               (RN << 5) | RD
        bits = 8 << (option & 3)
        bv = sext(b, bits) & M64 if option & 4 else b & mask(bits)
        bv = (bv << imm3) & mask(w)
        r, nz = add_carry(a & mask(w), (~bv) & mask(w) if sub else bv,
                          1 if sub else 0, w)
        emit(insn, a, b, acc, rd_init, nzcv_in, r, nz if setf else nzcv_in)

while len(vectors) < COUNT:
    gen_one()
vectors = vectors[:COUNT]

os.makedirs(os.path.join(os.path.dirname(os.path.abspath(__file__)), "build"),
            exist_ok=True)
out_path = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                        "build/random_vectors.h")
with open(out_path, "w") as f:
    f.write(f"/* GENERATED by gen_random.py seed={SEED:#x} count={COUNT}. */\n")
    f.write("#ifndef RANDOM_VECTORS_H\n#define RANDOM_VECTORS_H\n")
    f.write("#include <stdint.h>\n")
    f.write("typedef struct { uint32_t insn; uint64_t rn_val, rm_val, ra_val,"
            " rd_init, nzcv_in, rd_expect, nzcv_expect; } random_vector;\n")
    f.write("static const random_vector random_vectors[] = {\n")
    for v in vectors:
        f.write("  { 0x%08xu, 0x%016xull, 0x%016xull, 0x%016xull, 0x%016xull,"
                " 0x%08xull, 0x%016xull, 0x%08xull },\n" % v)
    f.write("};\n")
    f.write(f"static const int random_vector_count = {len(vectors)};\n")
    f.write("#endif\n")
print(f"wrote {out_path}: {len(vectors)} vectors seed={SEED:#x}")
