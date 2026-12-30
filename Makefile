CC ?= clang
OBJCOPY ?= llvm-objcopy

RV64_CORE = \
	src/rv64/rv64_plic.c \
	src/rv64/rv64_uart.c \
	src/rv64/rv64_virtio_blk.c \
	src/rv64/rv64_virtio_net.c \
	src/rv64/rv64_virtio_input.c \
	src/rv64/rv64_virtio_gpu.c \
	src/rv64/rv64_bus.c \
	src/rv64/rv64_mmu.c \
	src/rv64/rv64_sbi.c \
	src/rv64/rv64_fp.c \
	src/rv64/rv64_cpu.c

.PHONY: all test cli relay wasm demo clean

all: test wasm demo

build:
	mkdir -p build

test: build
	$(CC) -std=c11 -O2 -Wall -Wextra -Isrc src/rv32emu.c tests/test_rv32.c -o build/test_rv32
	./build/test_rv32
	$(CC) -std=c11 -O2 -Wall -Wextra -Isrc/rv64 $(RV64_CORE) tests/test_rv64.c -o build/test_rv64 -lm
	./build/test_rv64

cli: build
	$(CC) -std=c11 -O2 -Wall -Wextra -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -Isrc src/rv32emu.c src/main_cli.c -o build/rv32emu
	$(CC) -std=c11 -O3 -Wall -Wextra -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -Isrc/rv64 $(RV64_CORE) src/rv64/main_cli.c -o build/rv64emu -lm

relay: build
	$(CC) -std=c11 -Os -Wall -Wextra -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L tools/net_relay.c -o build/rvemu-net-relay

wasm:
	$(CC) --target=wasm32 -std=c11 -O3 -Wall -Wextra -ffreestanding -nostdlib \
		-Wl,--no-entry -Wl,--export-dynamic -Wl,--initial-memory=262144 \
		-Isrc src/rv32emu.c src/main_wasm.c -o web/rv32emu.wasm
	$(CC) --target=wasm32 -std=c11 -O3 -flto -Wall -Wextra -ffreestanding -nostdlib \
		-Wl,--no-entry -Wl,--export-dynamic -Wl,--initial-memory=1048576 \
		-Isrc/rv64 $(RV64_CORE) src/rv64/main_wasm.c -o web/rv64emu.wasm

demo: build
	$(CC) --target=riscv32-unknown-elf -march=rv32ima_zicsr -mabi=ilp32 \
		-O2 -Wall -Wextra -ffreestanding -nostdlib -fno-builtin -fuse-ld=lld \
		-T guest/link.ld guest/start.S guest/demo.c -o build/demo.elf
	$(OBJCOPY) -O binary build/demo.elf web/demo.bin

clean:
	rm -rf build
