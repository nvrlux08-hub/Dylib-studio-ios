#!/bin/sh
# Fetch + verify the Alpine Linux artifacts into sys/artifacts/
# (gitignored: ~52 MB of kernel does not belong in the repo).
# URLs + pinned SHA-256 are recorded in sys/LINUX.md; this script
# refuses anything that does not match them. Idempotent: existing
# files with correct hashes are kept.
set -eu
cd "$(dirname "$0")"
mkdir -p artifacts
BASE=https://dl-cdn.alpinelinux.org/alpine/v3.20/releases/aarch64/netboot
VMLINUZ_SHA=573d0eb4713fc7b631e7242a95fa9d048c60365993658b24d5106a69d0a0e7f2
INITRD_SHA=90f5159c2cbf81b5d6ad7b14a314815589a7077d0e8fa4e8aa0403c3fef458ae
IMAGE_SHA=f8fbdc03e49084b03518c35f13c7a1295a8f7d5bc5ac47f8af1ee4b9f061fa1f

check() { # file sha
    [ -f "$1" ] && [ "$(sha256sum "$1" | cut -d' ' -f1)" = "$2" ]
}
fetch() { # name sha
    if check "artifacts/$1" "$2"; then
        echo "ok (cached) artifacts/$1"
    else
        echo "fetching $BASE/$1"
        curl -fSL --retry 3 -o "artifacts/$1.tmp" "$BASE/$1"
        mv "artifacts/$1.tmp" "artifacts/$1"
        check "artifacts/$1" "$2" || {
            echo "SHA-256 MISMATCH for artifacts/$1 (see LINUX.md)" >&2
            exit 1
        }
        echo "ok artifacts/$1"
    fi
}
fetch vmlinuz-virt "$VMLINUZ_SHA"
fetch initramfs-virt "$INITRD_SHA"
if check artifacts/Image "$IMAGE_SHA"; then
    echo "ok (cached) artifacts/Image"
else
    python3 extract_image.py artifacts/vmlinuz-virt artifacts/Image
    check artifacts/Image "$IMAGE_SHA" || {
        echo "SHA-256 MISMATCH for extracted artifacts/Image" >&2
        exit 1
    }
fi
ls -l artifacts/
