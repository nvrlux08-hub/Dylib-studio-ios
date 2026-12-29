#!/usr/bin/env python3
"""Post-process the xtool IPA into the deliverable LazyVM.ipa.

Steps (order matters — hashes cover the binary):
  1. Unzip, locate Payload/<App>.app/<exe>.
  2. Stamp LC_BUILD_VERSION sdk=27.1 (assert minos<=17.0): SwiftPM
     stamps sdk==deployment target, which puts iOS 26/27 in design-
     compatibility mode. (ipa-builder/README.md)
  3. Bundle-sign with ldid -w (shallow): generates
     _CodeSignature/CodeResources + special-slot hashes, identifier =
     bundle ID, entitlements embedded. Bare-binary signing (no
     CodeResources, zero special slots) caused the SiliconShift v1
     instant launch kick — never do that. (siliconshift BUILD-NOTES v2)
  4. Rewrite the CodeDirectory to upstream shape: adhoc flag, 16 KB
     hash pages (ldid hardcodes 4 KB), empty CMS blob. Recompute page
     hashes; preserve ident + special slots + entitlements blob.
  5. Verify: page hashes, special slots vs actual Info.plist /
     CodeResources files, entitlements readback (ldid -e),
     LC_BUILD_VERSION numbers, bundle ID.
  6. Rezip with directory entries; print size + sha256.

Embeds built-in JIT: PlugIns/DBTJITHelper.appex + Frameworks/
StikJIT.framework (vendored, MPL-2.0) + dbt-jit.js + legal/ licenses,
signed inside-out (framework, appex, app).

Usage: package_lazyvm_ipa.py <in.ipa> <out.ipa> <entitlements.plist> <bundle_id> <helper_bin> <resource_dir>
resource_dir must contain Image.gz, initramfs-lazyvm, virt-lazyvm.dtb,
virt-lazyvm-smp.dtb, rootdisk.ext4.gz (sys/lazyvm/make_guest.py).
Adapted copy of package_ipa.py — DBTBench packaging is untouched.
Differences: version stamp 0.3/3, helper Info.plist re-identified
to <bundle_id>.JITHelper, guest resources embedded + hashed.
"""
import hashlib, os, plistlib, shutil, struct, subprocess, sys, tempfile, zipfile

LDID = os.path.expanduser("~/workspace/.build/ldid/ldid")
CSMAGIC_CODEDIRECTORY = 0xFADE0C02
CSMAGIC_BLOBWRAPPER = 0xFADE0B01
CS_ADHOC = 0x2
LC_CODE_SIGNATURE = 0x1D
LC_BUILD_VERSION = 0x32

def ver(v):
    p = [int(x) for x in v.split(".")] + [0, 0]
    return (p[0] << 16) | (p[1] << 8) | p[2]

def fmt(v):
    return f"{v >> 16}.{(v >> 8) & 0xFF}.{v & 0xFF}"

def macho_cmds(buf):
    assert buf[:4] == b"\xcf\xfa\xed\xfe", "not 64-bit Mach-O"
    ncmds = struct.unpack_from("<I", buf, 16)[0]
    off = 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", buf, off)
        yield off, cmd, cmdsize
        off += cmdsize

def patch_sdk(buf, sdk=ver("27.1")):
    buf = bytearray(buf)
    seen = None
    for off, cmd, _ in macho_cmds(buf):
        if cmd == LC_BUILD_VERSION:
            platform, minos, oldsdk = struct.unpack_from("<III", buf, off + 8)
            seen = (platform, minos, oldsdk)
            struct.pack_into("<I", buf, off + 16, sdk)
    assert seen, "no LC_BUILD_VERSION"
    platform, minos, oldsdk = seen
    print(f"LC_BUILD_VERSION platform={platform} minos={fmt(minos)} "
          f"sdk {fmt(oldsdk)} -> {fmt(sdk)}")
    assert minos <= ver("17.0"), f"minos {fmt(minos)} > 17.0"
    return bytes(buf), minos, sdk

def rewrite_codedirectory(buf):
    """16 KB hash pages + adhoc flag + empty CMS, preserving ident,
    special slots and the entitlements/DER blobs from ldid's output."""
    buf = bytearray(buf)
    sig_off = sig_size = None
    for off, cmd, _ in macho_cmds(buf):
        if cmd == LC_CODE_SIGNATURE:
            sig_off, sig_size = struct.unpack_from("<II", buf, off + 8)
            sig_cmd_off = off
    assert sig_off, "no LC_CODE_SIGNATURE (ldid signing failed?)"
    # Superblob: magic, length, count, then index entries (type, offset) BE
    magic, length, count = struct.unpack_from(">III", buf, sig_off)
    assert magic == 0xFADE0CC0, f"bad superblob magic {magic:#x}"
    entries = []
    for i in range(count):
        typ, eoff = struct.unpack_from(">II", buf, sig_off + 12 + i * 8)
        bmagic, blen = struct.unpack_from(">II", buf, sig_off + eoff)
        entries.append((typ, bytes(buf[sig_off + eoff:sig_off + eoff + blen])))
    cd = dict(entries).get(0)  # CSSLOT_CODEDIRECTORY
    assert cd, "no CodeDirectory in superblob"
    (cd_magic, cd_len, cd_version, cd_flags, hash_off, ident_off,
     n_special, n_code, code_limit, hash_size, hash_type, platform,
     page_size_log2) = struct.unpack_from(">IIIIIIIII BBBB", cd, 0)
    assert cd_magic == CSMAGIC_CODEDIRECTORY
    ident = cd[ident_off:cd.index(b"\x00", ident_off)]
    special = [cd[hash_off - (i + 1) * hash_size: hash_off - i * hash_size]
               for i in range(n_special)]  # slot -(i+1)
    print(f"CodeDirectory: ident={ident.decode()} version={cd_version:#x} "
          f"flags={cd_flags:#x} page=2^{page_size_log2} "
          f"special={n_special} code_slots={n_code} code_limit={code_limit}")

    # Rebuild with 16 KB pages. Hash type 2 = SHA-256.
    assert hash_type == 2 and hash_size == 32, (hash_type, hash_size)
    new_page_log2 = 14
    page = 1 << new_page_log2
    n_code_new = (code_limit + page - 1) // page
    header_len = ident_off  # ident sits right after the header ldid emitted
    ident_off_new = header_len
    hash_off_new = ident_off_new + len(ident) + 1 + n_special * hash_size
    cd_len_new = hash_off_new + n_code_new * hash_size
    new_cd = bytearray(cd_len_new)
    # copy original header fields, patch the ones that change
    new_cd[:header_len] = cd[:header_len]
    struct.pack_into(">I", new_cd, 4, cd_len_new)
    struct.pack_into(">I", new_cd, 12, cd_flags | CS_ADHOC)
    struct.pack_into(">I", new_cd, 16, hash_off_new)
    struct.pack_into(">I", new_cd, 20, ident_off_new)
    struct.pack_into(">I", new_cd, 28, n_code_new)
    new_cd[39] = new_page_log2  # pageSize byte: after 9 u32 + hashSize/hashType/platform
    new_cd[ident_off_new:ident_off_new + len(ident)] = ident
    for i, h in enumerate(special):
        start = hash_off_new - (i + 1) * hash_size
        new_cd[start:start + hash_size] = h

    # Superblob size first: LC_CODE_SIGNATURE datasize lives in page 0,
    # so it must be final BEFORE page hashes are computed.
    others = [(t, b) for t, b in entries if t != 0 and t != 0x10000]
    cms = struct.pack(">II", CSMAGIC_BLOBWRAPPER, 8)
    n_blobs = 1 + len(others) + 1
    sb_len = 12 + 8 * n_blobs + cd_len_new + sum(len(b) for _, b in others) + len(cms)
    struct.pack_into("<I", buf, sig_cmd_off + 12, sb_len)
    # __LINKEDIT filesize must end at EOF: the rewritten superblob is
    # smaller than ldid's, and splicing shrinks the file. Leaving the
    # old filesize makes LINKEDIT end past EOF (dyld rejects/kicks).
    for off, cmd, _ in macho_cmds(buf):
        if cmd == 0x19:  # LC_SEGMENT_64
            segname = bytes(buf[off + 8:off + 24]).split(b"\0")[0]
            if segname == b"__LINKEDIT":
                fileoff = struct.unpack_from("<Q", buf, off + 40)[0]
                new_filesize = sig_off + sb_len - fileoff
                struct.pack_into("<Q", buf, off + 48, new_filesize)
                struct.pack_into("<Q", buf, off + 32,
                                 (new_filesize + 16383) & ~16383)
                print(f"__LINKEDIT filesize -> {new_filesize} "
                      f"(end {fileoff + new_filesize} == file size)")

    for i in range(n_code_new):
        chunk = bytes(buf[i * page:min((i + 1) * page, code_limit)])
        h = hashlib.sha256(chunk).digest()
        new_cd[hash_off_new + i * hash_size:hash_off_new + (i + 1) * hash_size] = h

    blobs = [(0, bytes(new_cd))] + others + [(0x10000, cms)]
    sb = bytearray()
    sb += struct.pack(">III", 0xFADE0CC0, sb_len, len(blobs))
    offset = 12 + 8 * len(blobs)
    for typ, blob in blobs:
        sb += struct.pack(">II", typ, offset)
        offset += len(blob)
    for _, blob in blobs:
        sb += blob
    assert len(sb) == sb_len

    # Splice: signature is the last thing in the file (assert), so the
    # file can grow/shrink; update LC_CODE_SIGNATURE datasize.
    assert sig_off + sig_size == len(buf), \
        f"signature not at EOF ({sig_off}+{sig_size} != {len(buf)})"
    buf = buf[:sig_off] + sb
    print(f"rewrote CodeDirectory: 16KB pages, adhoc, code_slots={n_code_new}, "
          f"superblob {sig_size} -> {sb_len} bytes")
    return bytes(buf), ident.decode(), special, hash_size

def verify(buf, app_dir, bundle_id, ident, special, hash_size):  # bundle_dir
    assert ident == bundle_id, f"ident {ident} != {bundle_id}"
    # page hashes
    for off, cmd, _ in macho_cmds(bytearray(buf)):
        if cmd == LC_CODE_SIGNATURE:
            sig_off, sig_size = struct.unpack_from("<II", buf, off + 8)
    magic, length, count = struct.unpack_from(">III", buf, sig_off)
    cd = None
    for i in range(count):
        typ, eoff = struct.unpack_from(">II", buf, sig_off + 12 + i * 8)
        if typ == 0:
            blen = struct.unpack_from(">I", buf, sig_off + eoff + 4)[0]
            cd = buf[sig_off + eoff:sig_off + eoff + blen]
    (cd_magic, cd_len, cd_version, cd_flags, hash_off, ident_off,
     n_special, n_code, code_limit, hs, ht, platform,
     page_log2) = struct.unpack_from(">IIIIIIIII BBBB", cd, 0)
    assert cd_flags & CS_ADHOC, "adhoc flag missing"
    assert page_log2 == 14, f"page size 2^{page_log2} != 16KB"
    page = 1 << page_log2
    for i in range(n_code):
        chunk = buf[i * page:min((i + 1) * page, code_limit)]
        want = cd[hash_off + i * hs:hash_off + (i + 1) * hs]
        assert hashlib.sha256(chunk).digest() == want, f"page {i} hash mismatch"
    # special slots: -1 Info.plist, -3 CodeResources
    def slot(n):
        return cd[hash_off - n * hs:hash_off - (n - 1) * hs]
    info = open(os.path.join(app_dir, "Info.plist"), "rb").read()
    assert hashlib.sha256(info).digest() == slot(1), "Info.plist special slot mismatch"
    cr = open(os.path.join(app_dir, "_CodeSignature", "CodeResources"), "rb").read()
    assert hashlib.sha256(cr).digest() == slot(3), "CodeResources special slot mismatch"
    # duplicate LC_RPATH makes dyld kill the process at launch
    # (DBTBench v1.1 / SiliconShift v1+v2 instant kick). Fail hard.
    rpaths = []
    for off, cmd, cmdsize in macho_cmds(bytearray(buf)):
        if cmd == 0x8000001C:  # LC_RPATH
            noff = struct.unpack_from("<I", buf, off + 8)[0]
            rpaths.append(bytes(buf[off + noff:off + cmdsize])
                          .split(b"\0")[0].decode())
        if cmd == 0x19:
            segname = bytes(buf[off + 8:off + 24]).split(b"\0")[0]
            if segname == b"__LINKEDIT":
                fileoff, filesize = struct.unpack_from("<QQ", buf, off + 40)
                assert fileoff + filesize == len(buf), \
                    f"__LINKEDIT end {fileoff + filesize} != file size {len(buf)}"
    assert len(rpaths) == len(set(rpaths)), f"duplicate LC_RPATH: {rpaths}"
    print(f"verify OK: {n_code} page hashes, special slots -1/-3 match files, "
          f"adhoc, 16KB pages, ident={ident}, rpaths={rpaths}")

def main():
    in_ipa, out_ipa, entitlements, bundle_id = sys.argv[1:5]
    tmp = tempfile.mkdtemp(prefix="lazyvm-ipa-")
    with zipfile.ZipFile(in_ipa) as z:
        z.extractall(tmp)
        names = z.namelist()
    app = exe = None
    for n in names:
        parts = n.split("/")
        if len(parts) == 3 and parts[0] == "Payload" and parts[1].endswith(".app") \
           and parts[2] and "." not in parts[2]:
            app, exe = parts[1], n
            break
    assert exe, f"no app executable in {names[:10]}"
    app_dir = os.path.join(tmp, "Payload", app)
    exe_path = os.path.join(tmp, exe)
    print(f"app={app} exe={exe}")

    # Info.plist sanity; stamp LazyVM v0.3 build 3
    with open(os.path.join(app_dir, "Info.plist"), "rb") as f:
        info = plistlib.load(f)
    info["CFBundleVersion"] = "3"
    info["CFBundleShortVersionString"] = "0.3"
    assert info.get("CFBundleDisplayName") == "LazyVM", info.get("CFBundleDisplayName")
    with open(os.path.join(app_dir, "Info.plist"), "wb") as f:
        plistlib.dump(info, f, fmt=plistlib.FMT_BINARY)
    print("Info.plist:", {k: info.get(k) for k in
          ("CFBundleIdentifier", "CFBundleDisplayName", "CFBundleExecutable",
           "CFBundleShortVersionString", "DTSDKName")})

    # 2. stamp SDK before signing; neutralise host-toolchain rpath
    data = open(exe_path, "rb").read()
    host_rpath = (os.path.expanduser(
        "~/workspace/ipa-builder/xtool/swift-6.4.0-RELEASE-ubuntu24.04"
        "/usr/lib/swift-6.2/iphoneos")).encode()
    if host_rpath in data:
        repl = b"@loader_path/Frameworks"  # NOT @executable_path/Frameworks: xtool already emits that rpath; duplicating it makes dyld kill the app at launch
        data = data.replace(host_rpath,
                            repl + b"\0" * (len(host_rpath) - len(repl)))
        print("neutralised host rpath in main executable")
    data, minos, sdk = patch_sdk(data)
    open(exe_path, "wb").write(data)

    # 3. embed built-in JIT pieces BEFORE signing (CodeResources
    #    must cover them): helper appex, StikJIT.framework, script,
    #    license texts.
    ios_dir = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    helper_bin = sys.argv[5] if len(sys.argv) > 5 else None
    assert helper_bin and os.path.isfile(helper_bin), \
        f"helper binary missing: {helper_bin}"
    appex = os.path.join(app_dir, "PlugIns", "DBTJITHelper.appex")
    os.makedirs(appex, exist_ok=True)
    shutil.copy2(helper_bin, os.path.join(appex, "DBTJITHelper"))
    os.chmod(os.path.join(appex, "DBTJITHelper"), 0o755)
    with open(os.path.join(ios_dir, "DBTJITHelper", "Info.plist"), "rb") as f:
        hinfo = plistlib.load(f)
    # The shared helper source carries DBTBench's identifier; LazyVM's
    # appex must identify as its own or the extension lookup in
    # JITBuiltIn.swift (by installed bundle id) finds the wrong app.
    hinfo["CFBundleIdentifier"] = bundle_id + ".JITHelper"
    hinfo["CFBundleDisplayName"] = "LazyVM JIT Helper"
    hinfo["NSLocalNetworkUsageDescription"] = (
        "LazyVM's JIT helper looks up the port this device's pairing "
        "service listens on.")
    with open(os.path.join(appex, "Info.plist"), "wb") as f:
        plistlib.dump(hinfo, f, fmt=plistlib.FMT_BINARY)
    print(f"helper appex ident -> {hinfo['CFBundleIdentifier']}")

    # Guest resources at bundle root (loaded via Bundle.main paths in
    # LazyVMApp.swift): gzip kernel Image, initramfs, DTB. Embedded
    # BEFORE signing so CodeResources covers them. Hashes printed for
    # the build log / LAZYVM-NOTES; Image.gz must really be gzip.
    resource_dir = sys.argv[6] if len(sys.argv) > 6 else None
    assert resource_dir and os.path.isdir(resource_dir), \
        f"resource dir missing: {resource_dir}"
    for name in ("Image.gz", "initramfs-lazyvm", "virt-lazyvm.dtb",
                 "virt-lazyvm-smp.dtb", "rootdisk.ext4.gz"):
        src = os.path.join(resource_dir, name)
        assert os.path.isfile(src) and os.path.getsize(src) > 0, \
            f"guest resource missing/empty: {src}"
        dst = os.path.join(app_dir, name)
        shutil.copy2(src, dst)
        data = open(dst, "rb").read()
        if name == "Image.gz":
            assert data[:2] == b"\x1f\x8b", "Image.gz is not gzip"
        print(f"resource {name}: {len(data)} bytes "
              f"sha256={hashlib.sha256(data).hexdigest()}")
    fw_src = os.path.join(ios_dir, "Vendor", "StikJIT.xcframework",
                          "ios-arm64", "StikJIT.framework")
    fw = os.path.join(app_dir, "Frameworks", "StikJIT.framework")
    if os.path.exists(fw):
        shutil.rmtree(fw)
    shutil.copytree(fw_src, fw)
    for junk in ("Headers", "Modules", "_CodeSignature"):
        shutil.rmtree(os.path.join(fw, junk), ignore_errors=True)
    with open(os.path.join(fw, "Info.plist"), "wb") as f:
        plistlib.dump({
            "CFBundleIdentifier": bundle_id + ".StikJIT",
            "CFBundleExecutable": "StikJIT",
            "CFBundleName": "StikJIT",
            "CFBundlePackageType": "FMWK",
            "CFBundleInfoDictionaryVersion": "6.0",
            "CFBundleShortVersionString": "1.9.0",
            "CFBundleVersion": "1.9.0",
            "MinimumOSVersion": "17.4",
            "CFBundleSupportedPlatforms": ["iPhoneOS"],
        }, f, fmt=plistlib.FMT_BINARY)
    os.chmod(os.path.join(fw, "StikJIT"), 0o755)
    shutil.copy2(os.path.join(ios_dir, "Resources", "dbt-jit.js"),
                 os.path.join(app_dir, "dbt-jit.js"))
    legal_dst = os.path.join(app_dir, "legal")
    if os.path.exists(legal_dst):
        shutil.rmtree(legal_dst)
    shutil.copytree(os.path.join(ios_dir, "Resources", "legal"), legal_dst)
    for lic in ("LICENSE-GPL-2.0.txt", "LICENSE-StikJIT-MPL-2.0.txt",
                "LICENSE-idevice-MIT.txt"):
        assert os.path.isfile(os.path.join(legal_dst, lic)), f"missing {lic}"
    print("embedded: DBTJITHelper.appex, StikJIT.framework, dbt-jit.js, legal/")

    # strip host rpath xtool adds to helper (main exe handled by xtool)
    # 4. bundle-sign inside-out with ldid + rewrite CodeDirectory
    def sign_bundle(bundle_dir, exe_name, ident_want, ent=None):
        cmd = [LDID, "-w", f"-S{ent}" if ent else "-S",
               f"-I{ident_want}", "-Cadhoc", bundle_dir]
        print("+", " ".join(cmd))
        subprocess.run(cmd, check=True)
        assert os.path.exists(os.path.join(
            bundle_dir, "_CodeSignature", "CodeResources")), \
            f"ldid did not generate CodeResources for {bundle_dir}"
        path = os.path.join(bundle_dir, exe_name)
        d = open(path, "rb").read()
        d, ident, special, hash_size = rewrite_codedirectory(d)
        open(path, "wb").write(d)
        os.chmod(path, 0o755)
        verify(d, bundle_dir, ident_want, ident, special, hash_size)
        return d

    sign_bundle(fw, "StikJIT", bundle_id + ".StikJIT")
    sign_bundle(appex, "DBTJITHelper", bundle_id + ".JITHelper")
    data = sign_bundle(app_dir, os.path.basename(exe_path), bundle_id,
                       ent=entitlements)
    out = subprocess.run([LDID, "-e", exe_path], capture_output=True, text=True)
    print("entitlements readback:\n" + out.stdout.strip())
    assert "get-task-allow" in out.stdout and "dynamic-codesigning" in out.stdout
    # LC_BUILD_VERSION final readback
    for off, cmd, _ in macho_cmds(bytearray(data)):
        if cmd == LC_BUILD_VERSION:
            platform, minos2, sdk2 = struct.unpack_from("<III", data, off + 8)
            print(f"final LC_BUILD_VERSION minos={fmt(minos2)} sdk={fmt(sdk2)}")
            assert minos2 <= ver("17.0") and sdk2 == ver("27.1")

    # 6. rezip with directory entries
    os.makedirs(os.path.dirname(os.path.abspath(out_ipa)), exist_ok=True)
    with zipfile.ZipFile(out_ipa, "w", zipfile.ZIP_DEFLATED) as z:
        for root, dirs, files in os.walk(os.path.join(tmp, "Payload")):
            for d in sorted(dirs):
                p = os.path.join(root, d)
                z.writestr(os.path.relpath(p, tmp) + "/", "")
            for fn in sorted(files):
                p = os.path.join(root, fn)
                z.write(p, os.path.relpath(p, tmp))
    size = os.path.getsize(out_ipa)
    sha = hashlib.sha256(open(out_ipa, "rb").read()).hexdigest()
    print(f"IPA {out_ipa}: {size} bytes sha256={sha}")
    shutil.rmtree(tmp)

if __name__ == "__main__":
    main()
