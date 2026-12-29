# LazyDBT translator core build.
#
#   make            host lib + unit test + aarch64 lib + smoke binary
#   make test       x86_64 unit tests + qemu-aarch64-static smoke test
#   make coverage   regenerate COVERAGE.md from the decoder table
#
# The aarch64 build is freestanding (no libc sysroot needed): it uses
# the minimal declarations in freestanding/ and the embedder's libc
# provides malloc/calloc/free/memcpy/memset/__clear_cache at link time.
# Set SYSROOT=/path/to/aarch64-sysroot to build against a real sysroot.

CLANG ?= clang
AR ?= llvm-ar
QEMU ?= qemu-aarch64-static
BUILD := build
CFLAGS := -std=c11 -Wall -Wextra -O2
CORE_SRC := dbt_decode.c dbt_emit.c dbt_runtime.c dbt_sys.c
CORE_HDR := dbt.h dbt_internal.h dbt_sys.h

CLANG_RESOURCE := $(shell $(CLANG) -print-resource-dir)/include
ifdef SYSROOT
A64_FLAGS := --target=aarch64-linux-gnu --sysroot=$(SYSROOT)
else
A64_FLAGS := --target=aarch64-linux-gnu -nostdinc \
	-I$(CLANG_RESOURCE) -Ifreestanding -DNDEBUG
endif
A64_CFLAGS := $(A64_FLAGS) -march=armv8.6-a+lse+crc $(CFLAGS)

HOST_OBJ := $(patsubst %.c,$(BUILD)/host/%.o,$(CORE_SRC))
A64_OBJ := $(patsubst %.c,$(BUILD)/a64/%.o,$(CORE_SRC)) \
	$(BUILD)/a64/dbt_trampoline.o

all: $(BUILD)/libdbt_host.a $(BUILD)/dbt_unit_test \
	$(BUILD)/libdbt.a $(BUILD)/dbt_smoke

$(BUILD)/host/%.o: %.c $(CORE_HDR)
	@mkdir -p $(dir $@)
	$(CLANG) $(CFLAGS) -c $< -o $@

$(BUILD)/a64/%.o: %.c $(CORE_HDR)
	@mkdir -p $(dir $@)
	$(CLANG) $(A64_CFLAGS) -c $< -o $@

$(BUILD)/a64/dbt_trampoline.o: dbt_trampoline.S
	@mkdir -p $(dir $@)
	$(CLANG) --target=aarch64-linux-gnu -c $< -o $@

$(BUILD)/libdbt_host.a: $(HOST_OBJ)
	$(AR) rcs $@ $^

$(BUILD)/libdbt.a: $(A64_OBJ)
	$(AR) rcs $@ $^

# Unit test links the interpreter: conservative bounds-check emission
# (cmp-form tests) only exists when the mem-slow replay is linked.
$(BUILD)/dbt_unit_test: dbt_unit_test.c dbt_interp.c $(BUILD)/libdbt_host.a
	$(CLANG) $(CFLAGS) -o $@ dbt_unit_test.c dbt_interp.c \
		$(BUILD)/libdbt_host.a -lm

$(BUILD)/dbt_smoke: dbt_smoke.c $(BUILD)/libdbt.a
	$(CLANG) $(A64_CFLAGS) -nostdlib -static -fuse-ld=lld \
		-o $@ dbt_smoke.c $(BUILD)/libdbt.a

test: $(BUILD)/dbt_unit_test $(BUILD)/dbt_smoke
	./$(BUILD)/dbt_unit_test
	timeout 60 $(QEMU) ./$(BUILD)/dbt_smoke

coverage: $(BUILD)/dbt_unit_test
	{ echo '# LazyDBT instruction coverage'; echo; \
	  echo 'Generated from the decoder table in dbt_decode.c by'; \
	  echo '`make coverage`. Everything not listed as implemented'; \
	  echo 'traps precisely (DBT_TRAP_UNIMPLEMENTED / DBT_TRAP_SYSTEM)'; \
	  echo 'with guest pc + raw encoding; nothing is silently'; \
	  echo 'misexecuted and no reserved encoding is emitted to the host.'; \
	  echo; \
	  ./$(BUILD)/dbt_unit_test --coverage; echo; \
	  echo '## Runtime notes'; echo; \
	  echo '- Host baseline: ARMv8.2 + LSE + CRC32 (iPhone, qemu max).'; \
	  echo '  Guest LSE/CRC32/LDAPR encodings are re-emitted to the host;'; \
	  echo '  a host without those extensions would fault on them.'; \
	  echo '- Trap pc is the faulting instruction (SVC/BRK/HLT included);'; \
	  echo '  the embedder advances pc if it handles the trap.'; \
	  echo '- stats.chain_hits is not counted in v1 (counting would tax'; \
	  echo '  the chained fast path); chain_patches is exact.'; \
	  echo '- Stores pay a 3-insn SMC span check (build 14 absolute end); loads pay bounds check'; \
	  echo '  only. wrap_mask_memory removes the bounds check (faults'; \
	  echo '  wrap instead of trapping; opt-in, power-of-two size only).'; \
	  echo '- Budget counts direct back-edges and every indirect branch'; \
	  echo '  in translated code (termination bound, precise pc).'; \
	  echo '- Indirect branches check a 4096-entry direct-mapped inline'; \
	  echo '  PC->host cache (tag=pc|1, flag-free); dispatcher refills on'; \
	  echo '  miss, SMC invalidation clears the entry, flush clears all.'; \
	  echo '  stats.indirect_exits counts cache misses only.'; \
	  } > COVERAGE.md

clean:
	rm -rf $(BUILD)

.PHONY: all test coverage clean
