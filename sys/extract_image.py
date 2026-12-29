#!/usr/bin/env python3
"""Extract the raw arm64 Image from an Alpine EFI zboot vmlinuz.

zboot header (linux/Documentation/arch/arm64/boot-image-header.rst /
drivers/firmware/efi/libstub/zboot-header.S):
  +0x00  "MZ" + padding / code
  +0x04  "zimg" magic
  +0x08  u32 payload_offset
  +0x0c  u32 payload_size
  +0x18  compression type string, NUL-terminated ("gzip", ...)
Offsets are read from the header, never hardcoded. Only gzip payloads
(the Alpine virt flavour) are supported; anything else is an error,
not a guess.

Usage: extract_image.py <vmlinuz> <Image-out>
Prints size + SHA-256 of the extracted Image and its boot header fields.
"""
import hashlib
import struct
import sys
import zlib


def extract(data: bytes) -> bytes:
    if len(data) < 0x20 or data[0:2] != b"MZ" or data[4:8] != b"zimg":
        raise SystemExit("not an EFI zboot image (MZ/zimg magic missing)")
    payload_off, payload_size = struct.unpack_from("<II", data, 8)
    comp = data[0x18:0x38].split(b"\0", 1)[0].decode("ascii", "replace")
    if comp != "gzip":
        raise SystemExit(f"unsupported zboot compression: {comp!r} (want gzip)")
    if payload_off + payload_size > len(data):
        raise SystemExit("zboot payload extends past end of file")
    payload = data[payload_off:payload_off + payload_size]
    return zlib.decompress(payload, wbits=31)  # gzip wrapper


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    with open(sys.argv[1], "rb") as f:
        image = extract(f.read())
    # arm64 Image header: code0,code1,text_offset,image_size,flags,
    # res2,res3,res4,magic "ARM\x64" at +56, res5.
    if len(image) < 64 or image[56:60] != b"ARM\x64":
        raise SystemExit("extracted payload is not an arm64 Image (magic)")
    text_offset, image_size, flags = struct.unpack_from("<QQQ", image, 8)
    with open(sys.argv[2], "wb") as f:
        f.write(image)
    print(f"Image: {len(image)} bytes sha256={hashlib.sha256(image).hexdigest()}")
    print(f"  text_offset=0x{text_offset:x} image_size=0x{image_size:x} "
          f"flags=0x{flags:x} (page-size bits={(flags >> 1) & 3}, "
          f"0=unspec 1=4K 2=16K 3=64K)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
