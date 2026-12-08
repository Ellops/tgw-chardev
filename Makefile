.PHONY: all kernel cli cli-static rust rust-test clean

all: kernel cli rust

kernel:
	$(MAKE) -C kernel

cli:
	$(MAKE) -C userspace/c all

cli-static:
	$(MAKE) -C userspace/c static

rust:
	cd userspace/rust/tgw-bridge && cargo build --release

rust-test:
	cd userspace/rust/tgw-bridge && cargo test

clean:
	$(MAKE) -C kernel clean
	$(MAKE) -C userspace/c clean
	cd userspace/rust/tgw-bridge && cargo clean
