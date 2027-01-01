param(
    [switch]$SkipTests
)

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $PSScriptRoot
Set-Location $Root

New-Item -ItemType Directory -Force -Path "build" | Out-Null
New-Item -ItemType Directory -Force -Path "web" | Out-Null

Write-Host "==> Building native CLI (build/rv32emu.exe)" -ForegroundColor Cyan
clang -std=c11 -O2 -Wall -Wextra -D_CRT_SECURE_NO_WARNINGS -Isrc src/rv32emu.c src/main_cli.c -o build/rv32emu.exe
if ($LASTEXITCODE -ne 0) { throw "CLI build failed" }

Write-Host "==> Building unit tests (build/test_rv32.exe)" -ForegroundColor Cyan
clang -std=c11 -O2 -Wall -Wextra -D_CRT_SECURE_NO_WARNINGS -Isrc src/rv32emu.c tests/test_rv32.c -o build/test_rv32.exe
if ($LASTEXITCODE -ne 0) { throw "Test build failed" }

if (-not $SkipTests) {
    Write-Host "==> Running unit tests" -ForegroundColor Cyan
    & "$Root\build\test_rv32.exe"
    if ($LASTEXITCODE -ne 0) { throw "Unit tests failed" }
}

Write-Host "==> Building standalone Wasm module (web/rv32emu.wasm)" -ForegroundColor Cyan
clang --target=wasm32 -std=c11 -O3 -Wall -Wextra -ffreestanding -nostdlib `
    "-Wl,--no-entry" "-Wl,--export-dynamic" "-Wl,--initial-memory=262144" `
    -Isrc src/rv32emu.c src/main_wasm.c -o web/rv32emu.wasm
if ($LASTEXITCODE -ne 0) { throw "Wasm build failed" }

Write-Host "==> Building bare-metal RV32IMA demo ROM (web/demo.bin)" -ForegroundColor Cyan
clang --target=riscv32-unknown-elf -march=rv32ima_zicsr -mabi=ilp32 `
    -O2 -Wall -Wextra -ffreestanding -nostdlib -fno-builtin `
    -T guest/link.ld guest/start.S guest/demo.c -o build/demo.elf
if ($LASTEXITCODE -ne 0) { throw "Guest ELF build failed" }

llvm-objcopy -O binary build/demo.elf web/demo.bin
if ($LASTEXITCODE -ne 0) { throw "objcopy failed" }

$Rv64Core = @(
    "src/rv64/rv64_plic.c",
    "src/rv64/rv64_uart.c",
    "src/rv64/rv64_virtio_blk.c",
    "src/rv64/rv64_virtio_net.c",
    "src/rv64/rv64_virtio_input.c",
    "src/rv64/rv64_virtio_gpu.c",
    "src/rv64/rv64_bus.c",
    "src/rv64/rv64_mmu.c",
    "src/rv64/rv64_sbi.c",
    "src/rv64/rv64_fp.c",
    "src/rv64/rv64_cpu.c"
)

Write-Host "==> Building RV64IMAC native CLI (build/rv64emu.exe)" -ForegroundColor Cyan
clang -std=c11 -O2 -Wall -Wextra -D_CRT_SECURE_NO_WARNINGS -Isrc/rv64 @Rv64Core src/rv64/main_cli.c -o build/rv64emu.exe
if ($LASTEXITCODE -ne 0) { throw "RV64 CLI build failed" }

Write-Host "==> Building RV64IMAC unit tests (build/test_rv64.exe)" -ForegroundColor Cyan
clang -std=c11 -O2 -Wall -Wextra -D_CRT_SECURE_NO_WARNINGS -Isrc/rv64 @Rv64Core tests/test_rv64.c -o build/test_rv64.exe
if ($LASTEXITCODE -ne 0) { throw "RV64 test build failed" }

if (-not $SkipTests) {
    Write-Host "==> Running RV64IMAC unit tests" -ForegroundColor Cyan
    & "$Root\build\test_rv64.exe"
    if ($LASTEXITCODE -ne 0) { throw "RV64 unit tests failed" }
}

Write-Host "==> Building standalone RV64IMAC Wasm module (web/rv64emu.wasm)" -ForegroundColor Cyan
clang --target=wasm32 -std=c11 -O3 -flto -Wall -Wextra -ffreestanding -nostdlib `
    "-Wl,--no-entry" "-Wl,--export-dynamic" "-Wl,--initial-memory=2621440" `
    -Isrc/rv64 @Rv64Core src/rv64/main_wasm.c -o web/rv64emu.wasm
if ($LASTEXITCODE -ne 0) { throw "RV64 Wasm build failed" }

Write-Host ""
Write-Host "Build artifacts:" -ForegroundColor Green
Get-Item build/rv32emu.exe, build/test_rv32.exe, web/rv32emu.wasm, web/demo.bin, `
         build/rv64emu.exe, build/test_rv64.exe, web/rv64emu.wasm |
    Select-Object Name, Length, FullName | Format-Table -AutoSize
