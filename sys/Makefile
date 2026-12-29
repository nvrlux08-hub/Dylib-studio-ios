# Phase 4 system-mode prototype: machine model, DTB, boot harness,
# bare-metal kernels.
#   make test      host unit tests (machine + boot harness)
#   make dtb       compile virt.dts -> virt.dtb (needs dtc)
#   make boot      build boot_main loader CLI
#   make kernels   build sys/kernels/*.elf|bin
#   make qemu      run kernels under qemu-system-aarch64 (if installed)
#   make qemu-dtb  boot Alpine artifacts with OUR virt.dtb under QEMU
#                  (needs artifacts/; see fetch_artifacts.sh, LINUX.md)
CC ?= cc
CFLAGS ?= -std=c11 -Wall -Wextra -O2
DTC ?= dtc
test: tests/test_machine tests/test_boot_harness tests/test_dbt_sys
	./tests/test_machine
	./tests/test_boot_harness
	./tests/test_dbt_sys
tests/test_dbt_sys: tests/test_dbt_sys.c ../src/dbt_sys.c ../src/dbt_sys.h ../src/dbt.h
	$(CC) $(CFLAGS) -o $@ tests/test_dbt_sys.c ../src/dbt_sys.c
tests/test_machine: machine.c machine.h tests/test_machine.c
	$(CC) $(CFLAGS) -o $@ machine.c tests/test_machine.c -pthread
tests/test_boot_harness: machine.c machine.h boot_harness.c boot_harness.h tests/test_boot_harness.c
	$(CC) $(CFLAGS) -o $@ machine.c boot_harness.c tests/test_boot_harness.c -pthread
dtb: virt.dtb virt-smp.dtb
virt.dtb: virt.dts
	$(DTC) -I dts -O dtb -o $@ $<
virt-smp.dtb: virt-smp.dts
	$(DTC) -I dts -O dtb -o $@ $<
boot: boot_main
boot_main: machine.c machine.h boot_harness.c boot_harness.h boot_main.c
	$(CC) $(CFLAGS) -o $@ machine.c boot_harness.c boot_main.c -pthread
kernels:
	$(MAKE) -C kernels
qemu:
	$(MAKE) -C kernels qemu
# Initrd via generic loader (not -initrd) and no -append, so the
# kernel's only source for initrd location + bootargs is virt.dts
# chosen. Timeout kill at the emergency shell is the expected end.
qemu-dtb: virt.dtb
	timeout 60 qemu-system-aarch64 -machine virt,gic-version=2 \
	  -cpu cortex-a72 -m 256M -kernel artifacts/Image -dtb virt.dtb \
	  -device loader,file=artifacts/initramfs-virt,addr=0x49000000,force-raw=on \
	  -display none -monitor none -serial stdio < /dev/null; \
	test $$? -eq 124
clean:
	rm -f tests/test_machine tests/test_boot_harness boot_main
	$(MAKE) -C kernels clean
.PHONY: test dtb boot kernels qemu qemu-dtb clean

# Phase 4: sysrun (kernels/Linux under interp oracle or DBT)
CORE = ../src/dbt_decode.c ../src/dbt_emit.c ../src/dbt_runtime.c \
       ../src/dbt_sys.c ../src/dbt_interp.c
sysrun_host: sysrun.c machine.c boot_harness.c $(CORE)
	clang -std=c11 -Wall -Wextra -O2 -I../src -o $@ $^ -lm -pthread
sysrun_a64: sysrun.c machine.c boot_harness.c $(CORE) ../src/dbt_trampoline.S
	aarch64-linux-gnu-gcc -std=c11 -Wall -Wextra -O2 -static -I../src -o $@ $^ -lm -pthread
kernels-proof: sysrun_host sysrun_a64 kernels
	./run_kernels.sh
linux-dbt: sysrun_a64
	mkdir -p logs
	timeout 130 qemu-aarch64-static ./sysrun_a64 --mode dbt \
	  --linux artifacts/Image virt.dtb artifacts/initramfs-virt \
	  --log logs/dbt-linux-boot.log --timeout 115; \
	test $$? -eq 124
linux-interp: sysrun_host
	mkdir -p logs
	timeout 115 ./sysrun_host --mode interp \
	  --linux artifacts/Image virt.dtb artifacts/initramfs-virt \
	  --log logs/interp-linux-boot.log --timeout 105; \
	test $$? -eq 124
