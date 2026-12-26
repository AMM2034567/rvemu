# rv32emu

一个从零用纯 **C11** 写的轻量 **RISC-V (RV32IMA + Zicsr)** 虚拟机：
- 同一份核心代码同时编译为 **Windows 原生命令行程序**（本地调试/跑测试）和 **8.7 KB、零依赖的纯净 WebAssembly 模块**（直接丢到 GitHub Pages 就能在浏览器跑！）。
- 内置一个用 Clang 编译的**真实裸机 RV32IMA 交互式 Demo Shell**（`guest/demo.c` → `web/demo.bin`），打开网页立刻就能敲命令。
- 同时支持在浏览器里直接拖入/加载真正的 **RV32IMA NOMMU Linux `Image` + `.dtb`** 启动（完全在本地 RAM 运行，不上传任何文件）。

## 目录结构

```
src/
  rv32emu.h        # 模拟器接口、内存映射与状态结构
  rv32emu.c        # 无 libc 依赖的 RV32IMA + Zicsr + CLINT + 8250 UART + Syscon 核心
  main_cli.c       # 原生 CLI 宿主（支持 Linux Image + DTB 与交互式终端）
  main_wasm.c      # 纯净 freestanding Wasm 导出层
tests/
  test_rv32.c      # RV32I / M / A / CSR / Trap / CLINT / UART 单元测试
guest/
  start.S          # 裸机 RISC-V 启动汇编
  link.ld          # 链接脚本 (0x80000000)
  demo.c           # 内置裸机 RV32IMA 交互式 Shell
web/
  index.html       # 静态网页入口（可直接部署 GitHub Pages）
  style.css        # 终端 UI 样式
  worker.js        # Web Worker（后台跑 Wasm，主线程不卡顿）
  app.js           # 极简 ANSI 终端渲染与文件加载器
  rv32emu.wasm     # 构建产物（~8.7 KB）
  demo.bin         # 构建产物（~7.1 KB）
scripts/
  build.ps1        # 一键构建脚本
```

## 内存映射（兼容 mini-rv32ima Linux DTB）

| 设备 | 起始地址 | 说明 |
| --- | --- | --- |
| 8250/16550 UART | `0x10000000` | 串口输入/输出（轮询 + LSR） |
| CLINT | `0x11000000` | `mtimecmp` (`+0x4000`), `mtime` (`+0xBFF8`) |
| Syscon | `0x11100000` | 写入 `0x5555` 关机，`0x7777` 重启 |
| RAM | `0x80000000` | 默认 64 MiB，可配置 |

启动协议符合 RISC-V Linux 约定：`pc = 0x80000000`，`a0 = 0`（hartid），`a1 = dtb_addr`（DTB 位于 RAM 顶部对齐处）。

## 构建与测试

前置依赖：带 `wasm32` 与 `riscv32` 目标的 LLVM/Clang（无需 Emscripten、无需 Rust）。

```powershell
powershell -ExecutionPolicy Bypass -File scripts/build.ps1
```

构建脚本会依次生成并验证：
1. `build/rv32emu.exe` / `build/test_rv32.exe` / `web/rv32emu.wasm`（8.7 KB）/ `web/demo.bin`（RV32IMA）
2. `build/rv64emu.exe` / `build/test_rv64.exe` / `web/rv64emu.wasm`（31.0 KB，**RV64GC / IMAFDC** + Sv39 + PLIC + 内置 SBI + `virtio-blk`）

## RV64GC 内存映射（兼容 QEMU `virt`）

| 设备 | 起始地址 | IRQ (PLIC) | 说明 |
| --- | --- | --- | --- |
| Syscon | `0x00100000` | — | 写入 `0x5555` 关机，`0x7777` 重启 |
| CLINT | `0x02000000` | Local | `msip` / `mtimecmp` / `mtime` (10 MHz) |
| PLIC | `0x0C000000` | — | M/S 双上下文中断控制器 |
| 8250 UART | `0x10000000` | `10` | 中断驱动串口 |
| `virtio-blk` | `0x10001000` | `1` | Virtio-MMIO v2 块设备（浏览器使用内存 + CoW 覆盖层） |
| RAM | `0x80000000` | — | 默认 128 MiB |

CLI 启动示例（不传 `--bios` 自动启用内置 SBI，传 `--bios fw_jump.bin` 则走 OpenSBI）：
```powershell
.\build\rv64emu.exe Image --dtb virt.dtb --disk rootfs.ext2 --ram-mb 128
```

## 直接引导官方 `.iso`（如 `alpine-standard-3.25.1-riscv64.iso`）

网页端已内置零依赖 **ISO 9660 + Rock Ridge 解析器**（`web/iso.js`）与 **JS 设备树生成器**（`web/dtb.js`）：
- 点击 **`Boot ISO…`** 或直接将 `.iso` 拖进终端窗口即可自动识别 `/boot/vmlinuz-*`、`/boot/initramfs-*` 和 `grub.cfg`/`extlinux.conf`；
- 利用浏览器原生 `DecompressionStream("gzip")` 预解压内核与 `initramfs`（跳过内核内软件 gzip 解压，启动速度提升数倍）；
- 自动将 `.iso` 以零拷贝方式挂载到 `virtio-blk`（`/dev/vda`）并生成匹配 QEMU `virt` 的 DTB 直接启动！
- 已实测从官方原版 **`alpine-standard-3.25.1-riscv64.iso`（88.9 MiB）** 启动 **`Linux 7.3.9-0-lts`**，经 `Alpine Init` → `modloop-lts` → `switch_root` → `OpenRC` 完整进入 **`Welcome to Alpine Linux 3.25 / Kernel 7.3.9-0-lts on riscv64 (/dev/ttyS0)`**。

## 本地启动网页版

```powershell
python -m http.server 8080 -d web
```

然后浏览器打开 `http://localhost:8080`，即可看到内置 RV32IMA Demo 启动并进入 `riscv:/#`。

可用命令：`help`、`uname`、`info`、`uptime`、`echo`、`fib 20`、`bench`、`clear`、`reboot`、`poweroff`。

## 启动真正的 RV32IMA Linux（CLI 或浏览器）

准备好兼容 `mini-rv32ima` 内存映射的 `Image`（NOMMU RV32IMA Linux 内核 + initramfs）和 `sixtyfourmb.dtb`（例如来自 `cnlohr/mini-rv32ima` 的发布包或 Buildroot 自编译产物）：

- **CLI 方式**：
  ```powershell
  .\build\rv32emu.exe Image --dtb sixtyfourmb.dtb --ram-mb 64
  ```
  *(按 `Ctrl-]` 强制退出原始终端模式)*
- **浏览器方式**：
  打开网页，点击工具栏 `Load Image…` 和 `Load DTB…`（或直接把两个文件拖进终端窗口），选择 `64 MiB RAM`，点 `Boot Custom`。

## 部署到 GitHub Pages（已配好 Actions）

仓库已包含 [.github/workflows/pages.yml](.github/workflows/pages.yml) 和 [Makefile](Makefile)，每次推送到 `main`/`master` 会自动：
1. 安装 `clang` / `lld` / `llvm` 并编译运行 RV32 + RV64 单元测试；
2. 重新编译 `web/rv32emu.wasm`、`web/rv64emu.wasm` 和 `web/demo.bin`；
3. 执行 JS 语法检查与 Node.js Wasm 冒烟测试；
4. 自动部署 `web/` 到 GitHub Pages。

首次启用步骤：
```powershell
git init -b main
git add .
git commit -m "feat: rv32ima and rv64imac (sv39 + virtio-blk + IndexedDB CoW) browser emulators"
git remote add origin https://github.com/<你的用户名>/<仓库名>.git
git push -u origin main
```
然后在 GitHub 仓库页面打开 **Settings → Pages → Build and deployment → Source**，选择 **`GitHub Actions`** 即可自动上线！

*(注：`images/` 与 `build/` 已加入 `.gitignore`，不会把十几 MB 的测试镜像推上仓库；本地随时可用 `scripts/make_rv64_dtb.py` 重新生成 `virt.dtb`。)*

## 后续可玩路线图

- [ ] 跑通真实 `mini-rv32ima` Linux 镜像并做回归测试
- [ ] 支持 Sv32 MMU / 升级 RV64GC + Sv39 跑完整 Alpine / Buildroot 发行版
- [ ] 增加 `virtio-blk` 虚拟块设备（IndexedDB / 分块 HTTP Range 懒加载）
- [ ] 增加简易 Framebuffer（Canvas 渲染图形界面）
- [ ] 状态快照导出 / 导入
