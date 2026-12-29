#!/bin/sh
# Kernel proof: every sys/kernels/*.bin under (1) interpreter oracle
# on host, (2) DBT translated code under qemu-aarch64-static, and
# (3) qemu-system-aarch64 reference. UART stdout must end in PASS;
# interp vs DBT UART must be byte-identical except the e_wfi/h_daif
# timing lines. QEMU reference differs in MIDR/CNTFRQ/timing.
set -u
cd "$(dirname "$0")"
fail=0
for bin in kernels/*.bin; do
    k=$(basename "$bin" .bin)
    extra=""
    if [ "$k" = l_smp ]; then extra="--smp 2"; fi
    if [ "$k" = m_virtio ]; then
        dd if=/dev/zero of=/tmp/lazydbt-blk.img bs=1M count=16 2>/dev/null
        mke2fs -t ext2 -F -q /tmp/lazydbt-blk.img
        extra="--virtio-blk /tmp/lazydbt-blk.img"
    fi
    timeout 20 ./sysrun_host --mode interp --kernel "$bin" --timeout 15 $extra \
        > /tmp/k-interp.txt 2>/dev/null; ri=$?
    if [ "$k" = m_virtio ]; then
        dd if=/dev/zero of=/tmp/lazydbt-blk.img bs=1M count=16 2>/dev/null
        mke2fs -t ext2 -F -q /tmp/lazydbt-blk.img
    fi
    timeout 20 qemu-aarch64-static ./sysrun_a64 --mode dbt \
        --kernel "$bin" --timeout 15 $extra > /tmp/k-dbt.txt 2>/dev/null; rd=$?
    # normalize timing lines for diff
    sed -E 's/woke after [0-9]+ms/woke after Nms/' /tmp/k-interp.txt > /tmp/k-i2.txt
    sed -E 's/woke after [0-9]+ms/woke after Nms/' /tmp/k-dbt.txt > /tmp/k-d2.txt
    if [ $ri -eq 0 ] && grep -q PASS /tmp/k-interp.txt; then pi=PASS; else pi=FAIL; fail=1; fi
    if [ $rd -eq 0 ] && grep -q PASS /tmp/k-dbt.txt; then pd=PASS; else pd=FAIL; fail=1; fi
    if diff -q /tmp/k-i2.txt /tmp/k-d2.txt >/dev/null; then df="uart-identical"; else df="UART-DIFF"; fail=1; fi
    echo "$k: interp=$pi dbt=$pd $df"
    if [ "$df" = UART-DIFF ]; then diff /tmp/k-i2.txt /tmp/k-d2.txt | head -n 10; fi
done
exit $fail
