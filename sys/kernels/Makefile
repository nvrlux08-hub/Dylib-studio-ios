# Bare-metal kernels: clang --target=aarch64-none-elf -nostdlib, linked 0x40000000.
#   make            build ELF+bin for all kernels
#   make qemu       run each under qemu-system-aarch64 -machine virt,gic-version=2
#                   (semihosting exit; 10s timeout each; PASS grep)
CLANG ?= clang
CFLAGS = --target=aarch64-none-elf -ffreestanding -nostdlib -mgeneral-regs-only \
         -fno-stack-protector -fno-pie -O2 -Wall -Wextra -march=armv8-a
KERNELS = a_hello b_mmu c_svc d_timer e_wfi f_remap g_el0abort h_daif i_zva j_at k_cpacr l_smp m_virtio n_excl o_sysreg
all: $(addsuffix .elf,$(KERNELS)) $(addsuffix .bin,$(KERNELS))
%.elf: %.c boot.S common.c common.h kernel.ld
	$(CLANG) $(CFLAGS) -fuse-ld=lld -T kernel.ld boot.S common.c $< -o $@
l_smp.elf: l_smp.c boot.S common.c common.h kernel.ld
	$(CLANG) $(CFLAGS) -march=armv8-a+lse -fuse-ld=lld -T kernel.ld boot.S common.c $< -o $@
%.bin: %.elf
	python3 mkbin.py $< $@
qemu: all
	@for k in $(KERNELS); do echo "== $$k"; \
	  extra=""; cpu=cortex-a72; \
	  if [ $$k = l_smp ]; then extra="-smp 2"; cpu=max; fi; \
	  if [ $$k = m_virtio ]; then \
	    dd if=/dev/zero of=/tmp/lazydbt-blk.img bs=1M count=16 2>/dev/null; \
	    mke2fs -t ext2 -F -q /tmp/lazydbt-blk.img; \
	    extra="-global virtio-mmio.force-legacy=false -drive file=/tmp/lazydbt-blk.img,format=raw,if=none,id=hd -device virtio-blk-device,drive=hd,bus=virtio-mmio-bus.0"; \
	  fi; \
	  timeout 15 qemu-system-aarch64 -machine virt,gic-version=2 -cpu $$cpu \
	    -m 128M -nographic -semihosting-config enable=on,target=native \
	    $$extra -kernel $$k.elf 2>&1 | tee ./.qemu-$$k.log; \
	  grep -q PASS ./.qemu-$$k.log && echo "$$k: PASS" || echo "$$k: FAIL"; done
clean:
	rm -f *.elf *.bin
