# Rust evaluation prototype — does not touch ../src.
export PATH := $(HOME)/.cargo/bin:$(PATH)

# Extract enc_* constructors verbatim from the C core (read-only).
# Range: set_field .. enc_msr_nzcv. If dbt_emit.c moves, update here;
# the parity test fails loudly if extraction breaks.
enc_extract.inc: ../src/dbt_emit.c
	sed -n '/^static uint32_t set_field/,/^static uint32_t enc_msr_nzcv/p' $< > $@
	grep -q enc_msr_nzcv $@ || { echo "extraction failed"; exit 1; }

c_ref: c_ref.c enc_extract.inc
	cc -O2 -o $@ c_ref.c

vectors: c_ref
	./c_ref vectors > tests/vectors.txt
	wc -l tests/vectors.txt

test: vectors
	cargo test --release

bench: c_ref
	cargo build --release
	./c_ref bench
	./c_ref bench
	./target/release/emit-bench
	./target/release/emit-bench

sizes:
	cargo build --release
	ls -la target/release/emit-bench target/release/liblazydbt_emit.a
	cc -O2 -o c_ref c_ref.c && ls -la c_ref

ios-lib:
	cargo build --release --lib --target aarch64-apple-ios
	ls -la target/aarch64-apple-ios/release/liblazydbt_emit.a

linux-aarch64-lib:
	cargo build --release --lib --target aarch64-unknown-linux-gnu
	ls -la target/aarch64-unknown-linux-gnu/release/liblazydbt_emit.a

clean:
	rm -f c_ref enc_extract.inc
	cargo clean
