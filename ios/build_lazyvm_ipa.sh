#!/bin/bash
# Build LazyVM.ipa (v0.2): sync DBT core + sys machine/boot harness
# into the SwiftPM C target, prepare guest resources, xtool release
# build, bundle-sign + verify, deliver to your_files.
#
# Analogous to build_ipa.sh (DBTBench) but separate: DBTBench sources
# and packaging are not touched. Synced files in LazyVM/Sources/CVM
# (dbt_*, machine.*, boot_harness.*) are copies — edit src/ and sys/,
# never the copies; this script overwrites them every build. The
# hand-written CVM files are vm_jit.c, vm_runner.c, vm_internal.h and
# include/cvm.h.
set -euo pipefail
cd "$(dirname "$0")"
ROOT=..
APP=LazyVM
CVM=$APP/Sources/CVM
export PATH="$HOME/workspace/ipa-builder/xtool/swift-6.4.0-RELEASE-ubuntu24.04/usr/bin:$PATH"

# Swift SDK home: ~/.swiftpm symlinks to ios/.swiftpm-home (the
# user-approved build17 method). xtool resolves the passwd home
# (/root here), not $HOME, so restore both. Only if missing and the
# parent is writable; never download an SDK.
for sdk_home in "$HOME" /root; do
  if [ -d "$sdk_home" ] && [ -w "$sdk_home" ] && [ ! -e "$sdk_home/.swiftpm" ] \
     && [ -d "$PWD/.swiftpm-home" ]; then
    ln -s "$PWD/.swiftpm-home" "$sdk_home/.swiftpm"
    echo "restored $sdk_home/.swiftpm -> $PWD/.swiftpm-home"
  fi
done

echo "== sync core + machine sources into $CVM =="
# remove previously synced files (keep vm_*.c, vm_internal.h, include/)
find $CVM -maxdepth 1 \( -name 'dbt_*.c' -o -name 'dbt_*.S' -o -name 'dbt_*.h' \
  -o -name 'guest_blob.h' -o -name 'machine.*' -o -name 'boot_harness.*' \) -delete
cp $ROOT/src/dbt_decode.c $ROOT/src/dbt_emit.c $ROOT/src/dbt_runtime.c \
   $ROOT/src/dbt_sys.c $ROOT/src/dbt_interp.c $ROOT/src/dbt_trampoline.S $CVM/
cp $ROOT/src/*.h $CVM/
cp $ROOT/sys/machine.c $ROOT/sys/machine.h \
   $ROOT/sys/boot_harness.c $ROOT/sys/boot_harness.h $CVM/
# Mach-O adaption of ELF assembly (trampoline): strip ELF-only
# directives, underscore-prefix exported symbols. (Same as build_ipa.sh.)
for f in $CVM/*.S; do
  [ -f "$f" ] || continue
  python3 - "$f" <<'PYEOF'
import re, sys
p = sys.argv[1]
s = open(p).read()
s = re.sub(r'^\s*\.(type|size|section)\b.*$', '', s, flags=re.M)
s = re.sub(r'\b(dbt_enter|dbt_exit_trampoline|dbt_icache_empty_miss)\b', r'_\1', s)
open(p, 'w').write(s)
print(f"Mach-O adapted {p}")
PYEOF
done
ls $CVM

echo "== guest resources (v0.2) =="
# Bundle resources (exact names for Swift/runner lanes):
#   Image.gz            kernel, gzip; vm_runner inflates via zlib
#   initramfs-lazyvm    gzip'd cpio, /init supervisor (LAZYVM_READY),
#                       lazyvm-test, ext4 modules injected
#   virt-lazyvm.dtb     1 CPU,  rdinit=/init
#   virt-lazyvm-smp.dtb 2 CPUs, rdinit=/init
#   rootdisk.ext4.gz    64 MiB ext4 label LAZYVM seed; inflate to a
#                       writable copy before attaching as virtio-blk
# Both DTBs' chosen initrd range is sized for exactly this
# initramfs-lazyvm (boot_harness refuses a mismatched pair), so the
# guest artifacts are regenerated/verified as a set by make_guest.py
# (sys/lazyvm/manifest.json pins sizes+sha256). v0.1 resources
# (initramfs-virt, virt-sh.dtb) are removed, not kept.
if ! python3 $ROOT/sys/lazyvm/make_guest.py --verify; then
  echo "guest artifacts missing/stale; rebuilding via make_guest.py"
  python3 $ROOT/sys/lazyvm/make_guest.py
fi
RES=$APP/xtool/resources
mkdir -p "$RES"
rm -f "$RES/initramfs-virt" "$RES/virt-sh.dtb"
gzip -9 -n -c $ROOT/sys/artifacts/Image > "$RES/Image.gz"
cp $ROOT/sys/lazyvm/initramfs-lazyvm "$RES/initramfs-lazyvm"
cp $ROOT/sys/virt-lazyvm.dtb "$RES/virt-lazyvm.dtb"
cp $ROOT/sys/virt-lazyvm-smp.dtb "$RES/virt-lazyvm-smp.dtb"
cp $ROOT/sys/lazyvm/rootdisk.ext4.gz "$RES/rootdisk.ext4.gz"
# Hash proof: Image.gz/rootdisk.ext4.gz round-trip to their sources;
# staged guest files hash-identical to source AND to manifest.json;
# both DTBs' chosen initrd range == staged initramfs size exactly.
python3 - "$ROOT" "$RES" <<'PYEOF'
import gzip, hashlib, json, os, sys
sys.dont_write_bytecode = True
root, res = sys.argv[1], sys.argv[2]
sys.path.insert(0, os.path.join(root, "sys/lazyvm"))
from make_guest import parse_fdt_chosen, INITRD_ADDR
def sha(b): return hashlib.sha256(b).hexdigest()
def read(*p): return open(os.path.join(*p), "rb").read()
img = read(root, "sys/artifacts/Image")
gz = read(res, "Image.gz")
assert sha(gzip.decompress(gz)) == sha(img), "Image.gz round-trip mismatch"
print(f"Image {len(img)} -> Image.gz {len(gz)} bytes, "
      f"round-trip sha256={sha(img)} OK")
disk = read(root, "sys/lazyvm/rootdisk.ext4")
dgz = read(res, "rootdisk.ext4.gz")
assert sha(gzip.decompress(dgz)) == sha(disk), "rootdisk.ext4.gz round-trip mismatch"
print(f"rootdisk.ext4 {len(disk)} -> rootdisk.ext4.gz {len(dgz)} bytes, "
      f"round-trip sha256={sha(disk)} OK")
manifest = json.load(open(os.path.join(root, "sys/lazyvm/manifest.json")))
initrd_len = None
for name, src in [("initramfs-lazyvm", "sys/lazyvm/initramfs-lazyvm"),
                  ("virt-lazyvm.dtb", "sys/virt-lazyvm.dtb"),
                  ("virt-lazyvm-smp.dtb", "sys/virt-lazyvm-smp.dtb"),
                  ("rootdisk.ext4.gz", "sys/lazyvm/rootdisk.ext4.gz")]:
    a, b = read(root, src), read(res, name)
    assert sha(a) == sha(b), f"{name} copy mismatch"
    m = manifest[name]
    assert m["size"] == len(b) and m["sha256"] == sha(b), f"{name} manifest mismatch"
    print(f"{name} {len(b)} bytes sha256={sha(b)} OK")
    if name == "initramfs-lazyvm":
        initrd_len = len(b)
    if name.endswith(".dtb"):
        info = parse_fdt_chosen(b)
        assert info["initrd_start"] == INITRD_ADDR, (name, info)
        assert info["initrd_end"] == INITRD_ADDR + initrd_len, (name, info)
        assert "rdinit=/init" in info["bootargs"], (name, info)
        print(f"{name} chosen initrd 0x{info['initrd_start']:08x}.."
              f"0x{info['initrd_end']:08x} == initramfs-lazyvm size OK")
PYEOF
ls -la "$RES"

echo "== icon =="
[ -f $APP/icon.png ] || python3 tools/make_icon.py $APP/icon.png

echo "== xtool build (app) =="
cd $APP
$HOME/workspace/ipa-builder/xtool/xtool.AppImage --appimage-extract-and-run \
  dev build --ipa -c release </dev/null
cd ..
ls -la $APP/xtool/*.ipa

echo "== xtool build (JIT helper appex, shared with DBTBench) =="
cd DBTJITHelper
$HOME/workspace/ipa-builder/xtool/xtool.AppImage --appimage-extract-and-run \
  dev build --ipa -c release </dev/null
cd ..
mkdir -p DBTJITHelper/xtool/extracted
python3 -c "import zipfile; zipfile.ZipFile('DBTJITHelper/xtool/DBTJITHelper.ipa').extract('Payload/DBTJITHelper.app/DBTJITHelper','DBTJITHelper/xtool/extracted')"
HELPER_BIN=DBTJITHelper/xtool/extracted/Payload/DBTJITHelper.app/DBTJITHelper
ls -la $HELPER_BIN

echo "== package: sign + verify =="
mkdir -p $HOME/workspace/your_files/arm64-dbt
python3 tools/package_lazyvm_ipa.py $APP/xtool/$APP.ipa \
  $HOME/workspace/your_files/arm64-dbt/LazyVM.ipa \
  entitlements.plist com.lazy.arm64dbt.vm $HELPER_BIN $RES
