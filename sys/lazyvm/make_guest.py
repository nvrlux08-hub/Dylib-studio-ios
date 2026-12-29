#!/usr/bin/env python3
"""LazyVM v0.3 guest builder: initramfs-lazyvm + DTBs + rootdisk.

Inputs (read-only):
  sys/artifacts/initramfs-virt   Alpine gzip'd newc cpio (busybox userland)
  sys/arch/artifacts/modloop-virt (optional) squashfs with the matching
                                  6.6.134-0-virt modules; the stock
                                  initramfs ships NO ext4, so crc16/
                                  mbcache/jbd2/ext4 .ko are lifted from
                                  here when present (unsquashfs needed).
  sys/virt-sh.dts, sys/virt-smp-sh.dts  machine DTS templates

Outputs:
  sys/lazyvm/initramfs-lazyvm      gzip'd newc cpio (bundle resource name;
                                   .gz twin written alongside, same bytes)
  sys/lazyvm/rootdisk.ext4         64 MiB ext4, label LAZYVM, README+hello
  sys/lazyvm/rootdisk.ext4.gz      gzip -9 -n equivalent (bundle resource)
  sys/virt-lazyvm.dts/.dtb         1 CPU,  rdinit=/init
  sys/virt-lazyvm-smp.dts/.dtb     2 CPUs, rdinit=/init
  sys/lazyvm/manifest.json         sizes + sha256 of every output

DTB chosen linux,initrd-start/end = 0x49000000..0x49000000+len(initramfs)
exactly, so boot_harness's DTB/initrd agreement check passes. Rerun this
script after any initramfs change; never hand-edit the generated DTS.

Guest /init (pid 1 supervisor): mounts proc/sys/devtmpfs/devpts, loads
virtio_mmio+virtio_blk (modprobe, insmod fallback) and the ext4 stack
(insmod by path: kmod's modules.dep.bin predates the injected .ko),
mounts /dev/vda ext4 on /mnt with noatime when present, prints
LAZYVM_READY, then. v0.3: every phase is echoed with a guest-uptime
timestamp (lazyvm: [<uptime>s] ...) before/after insmod and mount,
so a phone boot log splits kernel / insmod / mount time directly.
The init works unchanged against both the old (v0.2-seeded) user
disk and a fresh v0.3 seed: noatime is a mount option, not an
on-disk property, and the seed change below only affects disks
created/reset after it.
respawns a setsid shell on /dev/ttyAMA0. This busybox has NO cttyhack
applet (verified against its applet table), and `exec setsid` from pid 1
would fork+exit the parent = "Attempted to kill init", so pid 1 stays
as supervisor instead of exec'ing. Alpine's original init is kept as
/init.alpine.

Reproducible: cpio entries keep source order/mode/uid/gid/mtime, new
entries get mtime 0, gzip header mtime 0. rootdisk mkfs embeds
timestamps, so its hash may drift between runs; everything else is
byte-stable for identical inputs.

Usage: python3 sys/lazyvm/make_guest.py [--verify]
  --verify  check existing outputs (DTB initrd range == initramfs size,
            manifest hashes) without rebuilding.
"""
import gzip
import hashlib
import io
import json
import os
import re
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))          # sys/lazyvm
SYS = os.path.dirname(HERE)                                # sys
ROOT = os.path.dirname(SYS)                                # project root
SRC_INITRAMFS = os.path.join(SYS, "artifacts", "initramfs-virt")
MODLOOP = os.path.join(SYS, "arch", "artifacts", "modloop-virt")
OUT_INITRAMFS = os.path.join(HERE, "initramfs-lazyvm")
OUT_ROOTDISK = os.path.join(HERE, "rootdisk.ext4")
INITRD_ADDR = 0x49000000

# ext4 stack missing from the stock initramfs, in insmod order.
EXT4_MODULES = [
    "kernel/lib/crc16.ko",
    "kernel/fs/mbcache.ko",
    "kernel/fs/jbd2/jbd2.ko",
    "kernel/fs/ext4/ext4.ko",
]

# busybox applet symlinks to add (only those present in the binary's
# applet table; cttyhack is absent). /bin unless in SBIN.
APPLETS = (
    "mount umount setsid uname hostname ls cat free nproc mkdir echo "
    "dmesg grep sleep sync df ps env head tail tr cut sort wc id pwd "
    "whoami date uptime clear ln rm cp mv touch chmod chown kill "
    "killall ping ip vi less more ash test true false printf readlink "
    "basename dirname seq yes tty devmem"
).split()
SBIN_APPLETS = "mdev insmod lsmod rmmod depmod poweroff reboot blkid ifconfig route".split()

INIT = """#!/bin/sh
# LazyVM v0.3 guest init (pid 1 supervisor; see sys/lazyvm/make_guest.py).
# Alpine's original init is preserved as /init.alpine.
export PATH=/usr/local/bin:/bin:/sbin:/usr/bin:/usr/sbin
export HOME=/root
export TERM=linux

# Phase timestamps in guest uptime seconds (first field of
# /proc/uptime), so the host boot log splits kernel time from
# insmod time from mount time. LAZYVM_READY semantics unchanged:
# still one exact line, printed after the mount attempt.
phase() {
    read -r up _ < /proc/uptime 2>/dev/null
    echo "lazyvm: [${up:-?}s] $*"
}

mount -t proc proc /proc 2>/dev/null
phase "init start"
mount -t sysfs sysfs /sys 2>/dev/null
mount -t devtmpfs devtmpfs /dev 2>/dev/null || mdev -s 2>/dev/null
mkdir -p /dev/pts /mnt /run /tmp
mount -t devpts devpts /dev/pts 2>/dev/null
hostname lazyvm 2>/dev/null

# virtio-blk: modprobe knows these (stock modules.dep.bin); insmod
# fallback by explicit path. ext4 stack was injected from modloop-virt
# and is NOT in modules.dep.bin, so insmod it in dependency order.
KREL=$(uname -r)
MODDIR=/lib/modules/$KREL
phase "insmod virtio+ext4 stack start"
modprobe virtio_mmio 2>/dev/null || insmod $MODDIR/kernel/drivers/virtio/virtio_mmio.ko 2>/dev/null
modprobe virtio_blk 2>/dev/null || insmod $MODDIR/kernel/drivers/block/virtio_blk.ko 2>/dev/null
insmod $MODDIR/kernel/crypto/crc32c_generic.ko 2>/dev/null
insmod $MODDIR/kernel/lib/crc16.ko 2>/dev/null
insmod $MODDIR/kernel/fs/mbcache.ko 2>/dev/null
insmod $MODDIR/kernel/fs/jbd2/jbd2.ko 2>/dev/null
insmod $MODDIR/kernel/fs/ext4/ext4.ko 2>/dev/null
phase "insmod done, waiting for /dev/vda"

# devtmpfs (mounted above) creates /dev/vda automatically on driver
# bind; a full `mdev -s` sysfs scan cost ~16s of the interp boot
# segment (2026-12-24 phase split) for nothing. Only fall back to
# mdev if the node never appears.
i=0
while [ ! -b /dev/vda ] && [ $i -lt 5 ]; do sleep 1; i=$((i + 1)); done
if [ ! -b /dev/vda ]; then mdev -s 2>/dev/null; fi
if [ -b /dev/vda ]; then
    phase "/dev/vda present, mount ext4 noatime start"
    # noatime: no atime metadata writes on reads (also implies
    # nodiratime); works on the old v0.2-seeded disk and fresh
    # v0.3 seeds alike, it is not stored on disk.
    if mount -t ext4 -o noatime /dev/vda /mnt 2>/dev/null; then
        phase "/dev/vda (ext4, noatime) mounted on /mnt"
    else
        phase "/dev/vda present but ext4 mount on /mnt FAILED"
    fi
else
    phase "no /dev/vda (no virtio-blk disk attached); /mnt not mounted"
fi

phase "ready"
echo "LAZYVM_READY"
uname -a
echo "lazyvm: shell on /dev/ttyAMA0; try: lazyvm-test"

# No cttyhack in this busybox, and exec'ing setsid from pid 1 would
# fork and exit pid 1 (kernel panic). Stay as supervisor and respawn a
# setsid shell that opens the real serial tty (/dev/console does not
# become a controlling tty; /dev/ttyAMA0 does) for job control.
while true; do
    setsid /bin/sh -c 'exec /bin/sh </dev/ttyAMA0 >/dev/ttyAMA0 2>&1' \\
        || /bin/sh
    echo "lazyvm: shell exited, respawning"
    sleep 1
done
"""

LAZYVM_TEST = """#!/bin/sh
# LazyVM guest smoke test: run from the guest shell.
echo "== uname =="
uname -a
echo "hostname: $(hostname)"
echo "== cpu =="
nproc 2>/dev/null || grep -c ^processor /proc/cpuinfo
grep -c ^processor /proc/cpuinfo
head -n 12 /proc/cpuinfo
echo "== memory =="
free
echo "== mounts =="
mount
echo "== /mnt =="
ls -la /mnt
cat /mnt/README 2>/dev/null
cat /mnt/hello.txt 2>/dev/null
df -h /mnt 2>/dev/null
echo "LAZYVM_TEST_OK"
"""

README_DISK = """LazyVM root disk
================
64 MiB ext4 volume, label LAZYVM, attached as virtio-blk /dev/vda and
mounted on /mnt (noatime) by the guest /init
(sys/lazyvm/make_guest.py).
Write here from the guest shell; persistence is up to the host runner
(bundle seed is rootdisk.ext4.gz, inflated to a writable copy).
"""

HELLO_DISK = "hello from LazyVM rootdisk (/dev/vda, ext4, label LAZYVM)\n"


# ---------------------------------------------------------------- cpio
class Entry:
    __slots__ = ("name", "mode", "uid", "gid", "nlink", "mtime",
                 "devmajor", "devminor", "rdevmajor", "rdevminor", "data")

    def __init__(self, name, mode, data=b"", uid=0, gid=0, nlink=1,
                 mtime=0, devmajor=0, devminor=0, rdevmajor=0, rdevminor=0):
        self.name, self.mode, self.data = name, mode, data
        self.uid, self.gid, self.nlink, self.mtime = uid, gid, nlink, mtime
        self.devmajor, self.devminor = devmajor, devminor
        self.rdevmajor, self.rdevminor = rdevmajor, rdevminor


def parse_newc(raw):
    entries, off = [], 0
    while off + 110 <= len(raw):
        hdr = raw[off:off + 110]
        if hdr[:6] != b"070701":
            raise ValueError(f"bad newc magic at {off}: {hdr[:6]!r}")
        f = [int(hdr[6 + i * 8:14 + i * 8], 16) for i in range(13)]
        (ino, mode, uid, gid, nlink, mtime, filesize,
         dmaj, dmin, rmaj, rmin, namesize, _check) = f
        name = raw[off + 110:off + 110 + namesize - 1].decode()
        body = (off + 110 + namesize + 3) & ~3
        data = raw[body:body + filesize]
        off = (body + filesize + 3) & ~3
        if name == "TRAILER!!!":
            break
        entries.append(Entry(name, mode, data, uid, gid, nlink, mtime,
                             dmaj, dmin, rmaj, rmin))
    return entries


def write_newc(entries):
    out = io.BytesIO()
    for ino, e in enumerate(entries, start=1):
        name = e.name.encode() + b"\0"
        fields = [ino, e.mode, e.uid, e.gid, e.nlink, e.mtime,
                  len(e.data), e.devmajor, e.devminor,
                  e.rdevmajor, e.rdevminor, len(name), 0]
        out.write(b"070701" + b"".join(b"%08x" % v for v in fields))
        out.write(name)
        out.write(b"\0" * ((-(110 + len(name))) % 4))
        out.write(e.data)
        out.write(b"\0" * ((-len(e.data)) % 4))
    # trailer + pad to 512 like the source archive
    name = b"TRAILER!!!\0"
    fields = [0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, len(name), 0]
    out.write(b"070701" + b"".join(b"%08x" % v for v in fields))
    out.write(name)
    out.write(b"\0" * ((-(110 + len(name))) % 4))
    raw = out.getvalue()
    raw += b"\0" * ((-len(raw)) % 512)
    return raw


def gzip_deterministic(raw):
    buf = io.BytesIO()
    with gzip.GzipFile(filename="", mode="wb", fileobj=buf,
                       compresslevel=9, mtime=0) as gz:
        gz.write(raw)
    return buf.getvalue()


def sha256(b):
    return hashlib.sha256(b).hexdigest()


# ------------------------------------------------------------ initramfs
def extract_ext4_modules(krel):
    """Lift ext4 .ko stack from modloop-virt; {} if unavailable."""
    if not os.path.exists(MODLOOP):
        print(f"WARN: {MODLOOP} missing; ext4 mount will fail in guest")
        return {}
    want = [f"modules/{krel}/{m}" for m in EXT4_MODULES]
    with tempfile.TemporaryDirectory() as td:
        r = subprocess.run(["unsquashfs", "-d", os.path.join(td, "x"),
                            MODLOOP] + want,
                           capture_output=True, text=True)
        if r.returncode != 0:
            print(f"WARN: unsquashfs failed ({r.stderr.strip()}); "
                  "ext4 mount will fail in guest")
            return {}
        got = {}
        for m in EXT4_MODULES:
            p = os.path.join(td, "x", "modules", krel, m)
            got[m] = open(p, "rb").read()
        return got


def build_initramfs():
    src = open(SRC_INITRAMFS, "rb").read()
    entries = parse_newc(gzip.decompress(src))
    by_name = {e.name: e for e in entries}
    busybox = by_name["bin/busybox"].data
    krel = next(e.name.split("/")[2] for e in entries
                if e.name.startswith("lib/modules/")
                and e.name.count("/") == 2)
    print(f"source initramfs {len(src)} bytes, {len(entries)} entries, "
          f"kernel modules {krel}")

    # Alpine init -> /init.alpine, new /init in its place.
    assert "init" in by_name and "init.alpine" not in by_name
    by_name["init"].name = "init.alpine"
    additions = [Entry("init", 0o100755, INIT.encode())]

    # dirs the init/test scripts expect
    for d in ("mnt", "usr/local", "usr/local/bin", "root", "tmp"):
        if d not in by_name:
            additions.append(Entry(d, 0o40755, nlink=2))
    additions.append(Entry("usr/local/bin/lazyvm-test", 0o100755,
                           LAZYVM_TEST.encode()))

    # busybox applet symlinks (skip cttyhack: absent; skip modprobe:
    # stock bin/modprobe -> kmod is better than the busybox applet)
    added, skipped = [], []
    for applet, folder in ([(a, "bin") for a in APPLETS] +
                           [(a, "sbin") for a in SBIN_APPLETS]):
        path = f"{folder}/{applet}"
        if path in by_name:
            continue
        if b"\0" + applet.encode() + b"\0" not in busybox:
            skipped.append(applet)
            continue
        additions.append(Entry(path, 0o120777, b"/bin/busybox"))
        added.append(path)
    print(f"applet links added: {len(added)}; not in busybox: {skipped}")

    # ext4 modules from modloop + modules.dep lines (insmod by path in
    # /init; dep lines keep the text metadata honest)
    mods = extract_ext4_modules(krel)
    for rel, data in mods.items():
        dest = f"lib/modules/{krel}/{rel}"
        # cpio unpack does not create missing parents (kernel/lib is
        # absent from the stock archive; crc16.ko silently vanished).
        parts = dest.split("/")[:-1]
        for i in range(1, len(parts) + 1):
            parent = "/".join(parts[:i])
            if parent not in by_name and all(
                    a.name != parent for a in additions):
                additions.append(Entry(parent, 0o40755, nlink=2))
        if dest not in by_name:
            additions.append(Entry(dest, 0o100644, data))
            print(f"injected {dest} ({len(data)} bytes)")
    if mods:
        dep = by_name[f"lib/modules/{krel}/modules.dep"]
        extra = ("kernel/lib/crc16.ko:\n"
                 "kernel/fs/mbcache.ko:\n"
                 "kernel/fs/jbd2/jbd2.ko:\n"
                 "kernel/fs/ext4/ext4.ko: kernel/lib/crc16.ko "
                 "kernel/fs/mbcache.ko kernel/fs/jbd2/jbd2.ko\n")
        if b"ext4/ext4.ko" not in dep.data:
            dep.data = dep.data + extra.encode()

    entries.extend(additions)
    raw = write_newc(entries)
    gz = gzip_deterministic(raw)
    # self-check: reparse and confirm the pieces the guest relies on
    check = {e.name: e for e in parse_newc(gzip.decompress(gz))}
    for need in ("init", "init.alpine", "usr/local/bin/lazyvm-test",
                 "bin/busybox", "bin/sh", "bin/mount", "bin/setsid",
                 "bin/uname", "bin/hostname", "bin/ls", "bin/cat",
                 "bin/free", "bin/nproc", "sbin/mdev", "sbin/insmod",
                 "mnt"):
        assert need in check, f"missing {need} in rebuilt initramfs"
    assert check["init"].data.startswith(b"#!/bin/sh")
    assert b"LAZYVM_READY" in check["init"].data
    assert b"/proc/uptime" in check["init"].data
    assert b"mount -t ext4 -o noatime /dev/vda /mnt" in check["init"].data
    assert b"LAZYVM_TEST_OK" in check["usr/local/bin/lazyvm-test"].data
    with open(OUT_INITRAMFS, "wb") as f:
        f.write(gz)
    with open(OUT_INITRAMFS + ".gz", "wb") as f:
        f.write(gz)
    print(f"initramfs-lazyvm {len(gz)} bytes gz ({len(raw)} cpio, "
          f"{len(entries)} entries) sha256={sha256(gz)}")
    return gz


# ------------------------------------------------------------------ DTB
def build_dtb(template, out_base, initrd_len):
    dts = open(os.path.join(SYS, template)).read()
    end = INITRD_ADDR + initrd_len
    dts, n = re.subn(r'bootargs = "[^"]*"',
                     'bootargs = "console=ttyAMA0 '
                     'earlycon=pl011,0x09000000 rdinit=/init"', dts)
    assert n == 1, template
    dts, n = re.subn(r"linux,initrd-start = <0x[0-9a-fA-F]+>;",
                     f"linux,initrd-start = <0x{INITRD_ADDR:08x}>;", dts)
    assert n == 1, template
    dts, n = re.subn(r"linux,initrd-end = <0x[0-9a-fA-F]+>;",
                     f"linux,initrd-end = <0x{end:08x}>;", dts)
    assert n == 1, template
    header = (f"/* GENERATED by sys/lazyvm/make_guest.py from {template} "
              f"— do not hand-edit.\n"
              f" * LazyVM v0.3: rdinit=/init, initrd "
              f"0x{INITRD_ADDR:08x}..0x{end:08x} "
              f"({initrd_len} bytes, sys/lazyvm/initramfs-lazyvm). */\n")
    dts_path = os.path.join(SYS, out_base + ".dts")
    dtb_path = os.path.join(SYS, out_base + ".dtb")
    with open(dts_path, "w") as f:
        f.write(header + dts)
    subprocess.run(["dtc", "-I", "dts", "-O", "dtb", "-o", dtb_path,
                    dts_path], check=True)
    dtb = open(dtb_path, "rb").read()
    info = parse_fdt_chosen(dtb)
    assert info["initrd_start"] == INITRD_ADDR, info
    assert info["initrd_end"] == end, info
    assert "rdinit=/init" in info["bootargs"], info
    print(f"{out_base}.dtb {len(dtb)} bytes sha256={sha256(dtb)} "
          f"bootargs={info['bootargs']!r} initrd "
          f"0x{info['initrd_start']:08x}..0x{info['initrd_end']:08x}")
    return dtb


def parse_fdt_chosen(dtb):
    """Minimal FDT walker: /chosen bootargs + initrd range."""
    magic, totalsize, off_struct, off_strings = struct.unpack(
        ">IIII", dtb[:16])
    assert magic == 0xD00DFEED, hex(magic)
    assert totalsize <= len(dtb)
    strings = dtb[off_strings:]
    def prop_name(off):
        end = strings.index(b"\0", off)
        return strings[off:end].decode()
    info, path, pos = {}, [], off_struct
    while pos < len(dtb):
        token, = struct.unpack(">I", dtb[pos:pos + 4]); pos += 4
        if token == 1:      # BEGIN_NODE
            end = dtb.index(b"\0", pos)
            path.append(dtb[pos:end].decode())
            pos = (end + 4) & ~3
        elif token == 2:    # END_NODE
            path.pop()
        elif token == 3:    # PROP
            length, nameoff = struct.unpack(">II", dtb[pos:pos + 8])
            pos += 8
            value = dtb[pos:pos + length]
            pos = (pos + length + 3) & ~3
            if path == ["", "chosen"]:
                name = prop_name(nameoff)
                if name == "bootargs":
                    info["bootargs"] = value.rstrip(b"\0").decode()
                elif name in ("linux,initrd-start", "linux,initrd-end"):
                    cells = struct.unpack(">" + "I" * (length // 4), value)
                    val = 0
                    for c in cells:
                        val = (val << 32) | c
                    info[name.replace("linux,initrd-", "initrd_")] = val
        elif token == 4:    # NOP
            continue
        elif token == 9:    # END
            break
        else:
            raise ValueError(f"bad FDT token {token} at {pos - 4}")
    return info


# -------------------------------------------------------------- rootdisk
def build_rootdisk():
    size = 64 * 1024 * 1024
    with open(OUT_ROOTDISK, "wb") as f:
        f.truncate(size)
    # Seed tuning (v0.3): lazy_itable_init=0,lazy_journal_init=0
    # zero the inode tables and journal eagerly here at mkfs time
    # instead of leaving them to ext4's lazy-init kernel thread,
    # which otherwise spends the first boots writing itable blocks
    # through the (slow, translated) virtio path in competition
    # with the mount. Only fresh/reset disks get this seed; the
    # existing user disk keeps its v0.2 seed and /init mounts both
    # identically (noatime is not an on-disk property).
    # Journal KEPT (has_journal, default 4 MiB at 64 MiB): the disk
    # is the persistent user volume and the app being killed is an
    # unclean shutdown, so journal replay is what makes the next
    # mount fast and safe; dropping it (^has_journal) would trade
    # that for fsck/repair risk on exactly the common exit path.
    # No evidence the journal itself is the mount cost -- replay
    # only runs when the previous shutdown was dirty, and the
    # phase timestamps in /init will show the mount split.
    subprocess.run(["mkfs.ext4", "-q", "-F", "-L", "LAZYVM",
                    "-U", "6c617a79-766d-4000-8000-000000000002",
                    "-E", "lazy_itable_init=0,lazy_journal_init=0",
                    OUT_ROOTDISK], check=True)
    with tempfile.TemporaryDirectory() as td:
        for name, content in (("README", README_DISK),
                              ("hello.txt", HELLO_DISK)):
            p = os.path.join(td, name)
            with open(p, "w") as f:
                f.write(content)
            subprocess.run(["debugfs", "-w", "-R", f"write {p} {name}",
                            OUT_ROOTDISK], check=True,
                           capture_output=True, text=True)
    # verify label + files round-trip through debugfs
    out = subprocess.run(["debugfs", "-R", "ls -l /", OUT_ROOTDISK],
                         check=True, capture_output=True, text=True).stdout
    assert "README" in out and "hello.txt" in out, out
    hdr = subprocess.run(["debugfs", "-R", "stat <1>", OUT_ROOTDISK],
                         capture_output=True, text=True).stdout
    raw = open(OUT_ROOTDISK, "rb").read()
    assert raw[1024 + 120:1024 + 120 + 6] == b"LAZYVM", "volume label"
    gz = gzip_deterministic(raw)
    with open(OUT_ROOTDISK + ".gz", "wb") as f:
        f.write(gz)
    assert gzip.decompress(gz) == raw
    print(f"rootdisk.ext4 {len(raw)} bytes sha256={sha256(raw)}; "
          f"rootdisk.ext4.gz {len(gz)} bytes sha256={sha256(gz)}")
    return raw, gz


# ------------------------------------------------------------------ main
def outputs():
    return [
        ("initramfs-lazyvm", OUT_INITRAMFS),
        ("initramfs-lazyvm.gz", OUT_INITRAMFS + ".gz"),
        ("rootdisk.ext4", OUT_ROOTDISK),
        ("rootdisk.ext4.gz", OUT_ROOTDISK + ".gz"),
        ("virt-lazyvm.dts", os.path.join(SYS, "virt-lazyvm.dts")),
        ("virt-lazyvm.dtb", os.path.join(SYS, "virt-lazyvm.dtb")),
        ("virt-lazyvm-smp.dts", os.path.join(SYS, "virt-lazyvm-smp.dts")),
        ("virt-lazyvm-smp.dtb", os.path.join(SYS, "virt-lazyvm-smp.dtb")),
    ]


def verify():
    initrd = open(OUT_INITRAMFS, "rb").read()
    assert initrd == open(OUT_INITRAMFS + ".gz", "rb").read()
    for base in ("virt-lazyvm", "virt-lazyvm-smp"):
        dtb = open(os.path.join(SYS, base + ".dtb"), "rb").read()
        info = parse_fdt_chosen(dtb)
        assert info["initrd_start"] == INITRD_ADDR, (base, info)
        assert info["initrd_end"] == INITRD_ADDR + len(initrd), (base, info)
        assert "rdinit=/init" in info["bootargs"], (base, info)
        print(f"{base}.dtb OK: initrd range matches "
              f"{len(initrd)}-byte initramfs-lazyvm")
    manifest = json.load(open(os.path.join(HERE, "manifest.json")))
    for name, path in outputs():
        data = open(path, "rb").read()
        m = manifest[name]
        assert m["size"] == len(data) and m["sha256"] == sha256(data), name
        print(f"{name} {len(data)} bytes sha256={sha256(data)} OK")
    print("verify OK")


def main():
    if "--verify" in sys.argv:
        verify()
        return
    gz = build_initramfs()
    build_dtb("virt-sh.dts", "virt-lazyvm", len(gz))
    build_dtb("virt-smp-sh.dts", "virt-lazyvm-smp", len(gz))
    build_rootdisk()
    manifest = {}
    for name, path in outputs():
        data = open(path, "rb").read()
        manifest[name] = {"size": len(data), "sha256": sha256(data)}
    with open(os.path.join(HERE, "manifest.json"), "w") as f:
        json.dump(manifest, f, indent=2, sort_keys=True)
        f.write("\n")
    verify()


if __name__ == "__main__":
    main()
