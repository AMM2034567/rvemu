# rvemu

一个从零用纯 **C11** 写的轻量浏览器端 **RISC-V（RV32IMA / RV64GC）** 虚拟机 —— 零 Emscripten、零 Rust、零第三方运行时依赖，直接部署在 GitHub Pages 上就能跑完整的 Linux / BSD 发行版和图形桌面。

- **在线体验**：https://amm2034567.github.io/rvemu/
- **`web/rv32emu.wasm`**：**~8.7 KB**（RV32IMA + Zicsr + 内置裸机交互式 Demo Shell）
- **`web/rv64emu.wasm`**：**70.9 KB**（RV64GC / IMAFDC + Sv39 + 2048-entry TLB（`perm` 位掩码免 `SUM`/`MXR` 刷新）+ 64K 预解码 `dcache`（内核态 `S` 常驻、`rd==0` 折 NOP、批结算 `instret`）+ PLIC + 内置 SBI + `goldfish-rtc` + 双 `virtio-blk` + `virtio-net` + `simple-framebuffer` + `virtio-gpu` 2D（含 `cursorq` 硬件光标叠加层）+ 双 `virtio-input` + 可选实验性纯 JS **Wasm Code Arena DBT** `web/jit_arena.js`（Stage 4B `$hub` + `call_indirect`，默认 OFF，浏览器实测峰值 **`194.6 MIPS`**））

## 已实测跑通的系统

| 系统 | 架构 / 内核 | 启动方式 | 实测结果 |
| --- | --- | --- | --- |
| **Alpine Linux 3.25.1** | `riscv64` / `Linux 7.3.9-0-lts` | `Boot ISO…`（88.9 MiB，懒加载） | ✅ 完整 OpenRC 登录、HTTPS `apk update`/`add`、**Xorg + JWM + `xterm` 图形桌面 + 键鼠交互** |
| **Debian GNU/Linux 13 (trixie)** | `riscv64` / `mini.iso` | `Boot ISO…`（77.3 MiB，懒加载） | ✅ 回退 `Sv39`，完整进入 `d-i`（含 DEC 制表符边框，峰值 **155+ MIPS**）；选完键盘后的蓝屏系两次静默 `depmod -a` 解压 578 个 `.ko.xz`，实测 **346.0s** 后自动恢复至 `Detecting network hardware` |
| **Ubuntu 24.04 LTS (noble)** | `riscv64` / `Linux 7.0.0-31-generic` | `Load Image…` + `Load Initrd…`（免手动 DTB） | ✅ 自动 `1024 MiB RAM` + `auto-virt.dtb`，直达 `casper` 提示符；配 DNS 后 `wget`（不加 `-T`）正常下载（`-T` 崩溃系上游 BusyBox 空指针） |
| **FreeBSD 15.2-RELEASE** | `riscv64` / `GENERIC` (ELF64) | `Boot ISO…`（581 MiB，懒加载 + ELF64 扁平化） | ✅ 浏览器端实测通过：惰性 FPU、`goldfish_rtc0`、`vtblk0/1`、`vtnet0`（DHCP + HTTPS `fetch` + `drill`），`Welcome to FreeBSD!`（峰值 **166.3 MIPS**） |
| **Arch Linux RISC-V** | `riscv64` / `Linux 7.0.13-arch1-1` | `Boot ISO…`（1.3 GiB，懒加载） | ✅ 纯 UI `Extra bootargs` 填 `init=/bin/bash` 后 **~87–110s** 直达 `[root@archlinux /]#`（峰值 **165.9 MIPS**，`vdb`、`dhcpcd`、HTTPS `curl`、`Reset` 参数保留均通过）；默认 `systemd` 已进 `Basic System`（单核下重服务超时未达 getty） |
| **Chimera Linux** | `riscv64` / `Linux 7.3.1-0-generic` | `Boot ISO…`（1.07 GiB，懒加载） | ✅ `dinit` + `musl` + `erofs` + `systemd-udevd` + `dbus` + `networkmanager` + `polkitd` + `elogind` 全 `[ OK ]`，**~205s** 双屏（`ttyS0` + `tty1`）直达 `chimera login:`（峰值 **127.8 MIPS**，零 C/Wasm 改动） |
| **Ubuntu 26.04 LTS (resolute)** | `riscv64` / `Linux 7.0.0-30-generic` | `Load Image…` + `Load Initrd…`（`EFI zboot-zstd`） | ⚠️ 内核完整启动至 `Run /init`（`SBI_EXT_IPI` 已修 `earlycon` `__synchronize_srcu` 死锁，**52.3s**）；用户态 `ld.so` 强制要求 **RVA23**（`Zba`/`Zbb`/`Zbs`/`Zicond`/`RVV 1.0`），超出 RV64GC 范围 |
| **Built-in Demo ROM** | `RV32IMA` bare-metal | 默认自动启动 | ✅ `help`/`uname`/`info`/`fib`/`bench`（手机端亦可跑 **43.3 MIPS**） |

> 注：以上均在本地 `rv64emu.wasm` / `rv64emu.exe` 实测；Wasm 微基准 **110+ MIPS**，实机 Alpine 启动冷引导约 **56s**。

## 目录结构

```text
src/
  rv32emu.h / rv32emu.c    # 纯 C11 RV32IMA + Zicsr 核心
  main_cli.c / main_wasm.c # RV32 原生 CLI 与 freestanding Wasm 导出层
  rv64/
    rv64.h                 # RV64GC 内存映射、状态结构与 API
    rv64_cpu.c             # RV64IMAFDC 解释器 + 预解码 dcache + CSR/SATP WARL
    rv64_fp.c              # RV64F / RV64D 浮点指令
    rv64_mmu.c             # Sv39 MMU + 2048-entry TLB（tlb_gen O(1) 刷新）
    rv64_sbi.c             # 内置最小 SBI v1.0（BASE/TIME/IPI/RFENCE/HSM/SRST + legacy）
    rv64_plic.c            # SiFive PLIC 双上下文中断控制器
    rv64_uart.c            # 中断驱动 8250/16550 UART
    rv64_bus.c             # 物理总线、CLINT、Syscon、goldfish-rtc、Framebuffer
    rv64_virtio_blk.c      # 双槽位 virtio-mmio v2 块设备（/dev/vda, /dev/vdb）
    rv64_virtio_net.c      # virtio-mmio v2 网卡
    rv64_virtio_input.c    # 双槽位 virtio-mmio v2 输入设备（键盘 + 绝对坐标鼠标）
    rv64_virtio_gpu.c      # virtio-mmio v2 2D GPU（共享 4 MiB scanout + cursorq 硬件光标叠加层，无 malloc backing 池）
    main_cli.c / main_wasm.c
tools/
  net_relay.c              # 零依赖独立 C11 WebSocket 网络中继（WinSock2 / POSIX）
scripts/
  net_relay.mjs            # 零依赖 Node.js WebSocket 网络中继
  build.ps1                # Windows 一键构建脚本
tests/
  test_rv32.c / test_rv64.c
guest/
  start.S / link.ld / demo.c
web/
  index.html / style.css / app.js
  worker.js                # Web Worker（MessageChannel 零延迟调度 + FileReaderSync 懒加载）
  dtb.js                   # 纯 JS Flattened Device Tree (FDT/DTB) 生成器（含 riscv,isa-extensions）
  extfs.js                 # 纯 JS ext2 读写+格式化 / ext3-ext4 只读驱动（驱动 Files… 文件浏览器）
  fzstd.js                 # 零依赖纯 JS zstd 解压器（MIT，8.4 KB，用于 EFI zboot-zstd）
  jit.js                   # 阶段 3B 单循环 Wasm JIT（暂留作对照）
  jit_arena.js             # 零依赖纯 JS Superblock Code Arena + 纯 Wasm $hub DBT（Stage 4B，默认 OFF，峰值 194.6 MIPS）
  iso.js                   # ISO 9660 + Rock Ridge 解析 + gzip / zstd / EFI zboot / ELF64 扁平化
  input.js                 # DOM 键鼠 → Linux evdev 事件映射（105 键 + 绝对坐标）
  net.js                   # 纯 JS L2/L3/L4 虚拟路由器（ARP/IPv4/ICMP/DHCP/TCP/UDP，预留 Wisp 接口）
  rv32emu.wasm / rv64emu.wasm / demo.bin
TODO.md                    # 后续计划清单
```

## RV64GC 内存映射（兼容 QEMU `virt`）

| 设备 | 起始地址 | PLIC IRQ | 说明 |
| --- | --- | --- | --- |
| Syscon | `0x00100000` | — | 写入 `0x5555` 关机，`0x7777` 重启 |
| `goldfish-rtc` | `0x00101000` | `11` | 实时 UTC 时钟（消除 `clock skew`，支持 HTTPS/TLS） |
| CLINT | `0x02000000` | Local | `msip` / `mtimecmp` / `mtime` (10 MHz) |
| PLIC | `0x0C000000` | — | M/S 双上下文中断控制器 |
| 8250 UART | `0x10000000` | `10` | 中断驱动串口（`/dev/ttyS0`） |
| `virtio-blk` #0 | `0x10001000` | `1` | `/dev/vda`：只读懒加载 ISO 或 CoW 可写磁盘（IndexedDB） |
| `virtio-blk` #1 | `0x10002000` | `2` | `/dev/vdb`：稀疏持久化虚拟磁盘（IndexedDB，未写扇区 0 占用） |
| `virtio-net` | `0x10003000` | `3` | `eth0`（`10.0.2.15/24`，网关 `10.0.2.2`，DNS `10.0.2.3`） |
| `virtio-input` #0 | `0x10004000` | `4` | `rv64emu Keyboard`（`EV_KEY` `1..127`） |
| `virtio-input` #1 | `0x10005000` | `5` | `rv64emu Tablet`（`ABS_X/Y` `0..32767` + 按键 + 滚轮） |
| `virtio-gpu` (2D) | `0x10006000` | `6` | `virtio_gpu` DRM 2D（共用 4 MiB 显存 + `cursorq` 独立硬件光标叠加层，实测免 `xf86-video-fbdev` 跑通 Xorg `modesetting` + JWM） |
| `simple-framebuffer` | `0x40000000` | — | `640×480` / `800×600` / `1024×768` / `1280×720` `a8r8g8b8` 独立 4 MiB 显存（支持全屏） |
| RAM | `0x80000000` | — | 支持 `16` ~ `1024 MiB`（按镜像自动扩容） |

## 快速上手（浏览器端）

### 1. 直接引导 `.iso`
切到 **`RV64GC`**，点击 **`Boot ISO…`**（或直接把 `.iso` 拖进页面）：
- **Alpine / Debian / Arch / Chimera**：自动识别 `/boot`、`/install`、`/arch`、`/live` 下的内核（含 `vmlinux`）、initrd 与 `grub.cfg` / `extlinux.conf`，使用原生 `DecompressionStream("gzip")` 预解压，并按扇区懒加载 ISO 到 `/dev/vda`。
- **FreeBSD 15.2**：自动识别 `/boot/kernel/kernel` 并扁平化 ELF64 `PT_LOAD` 段（62.4 MiB → 11.4 MiB）；到达 `mountroot>` 后输入：
  ```sh
  cd9660:/dev/vtbd0
  ```
- **自定义内核参数**：在 `RV64GC` 工具栏的 **`Extra bootargs`** 输入框中填写额外参数（如 Arch 快速进 shell 填 `init=/bin/bash`，或调试填 `loglevel=8`），会在下次 `Boot ISO…` / `Boot Custom`（自动 DTB）时追加到默认 `bootargs` 末尾，留空即保持默认。
  - *(注：在 Arch `init=/bin/bash` 或 Ubuntu initramfs 下绕过了 `systemd-resolved`，DHCP 后如需按域名 `curl`/`wget`，先执行 `rm -f /etc/resolv.conf && echo 'nameserver 10.0.2.3' > /etc/resolv.conf`。)*

### 2. 通用 `Image` + `Initrd` 启动（免手动 DTB）
切到 **`RV64GC`**，分别加载内核（`Load Image…`）和 initrd（`Load Initrd…`，支持 `.cpio` / `.cpio.gz` / `initrd*`），直接点 **`Boot Custom`** 即可：
- 未手动提供 `.dtb` 时自动生成完整的 `auto-virt.dtb`（含 `blk`/`net`/`fb`/`input`/`rtc` 与 `linux,initrd-start/end`）；
- 自动按内核与 initrd 大小扩容至 `512` / `1024 MiB RAM`；
- 支持自动解压 `gzip`、`zstd`、`EFI zboot (gzip/zstd)` 与扁平化 `ELF64 riscv64` 内核；
- 仅挂主磁盘无 initrd 时自动附加 `root=/dev/vda rw`。

### 3. 持久化存储
- **`/dev/vdb`（默认启用）**：工具栏下拉可选 `64 / 128 / 256 / 512 MiB / 1 GiB`（记忆上次选择），写入的 512B 扇区异步刷入浏览器 IndexedDB（`rvemu-cow-v1`），刷新页面和重启浏览器均保留；写全零自动回收。支持 **`Export`**（稀疏 `Blob` 导出 `.img` 备份，1 GiB 不爆内存）、**`Files…`**（纯 JS 文件浏览器：`ext2` 支持一键格式化、拖拽上传、新建目录、删除、预览与下载；`ext3`/`ext4` 安全只读浏览与下载）、**`Import…`**（流式导入并跳过全零扇区，自动匹配档位）与 **`Wipe vdb`**。
  - *(注：在 `Boot Custom` 且未挂载自定义磁盘 `/dev/vda` 时，Linux 内核会按探测顺序将 `/dev/vdb` 命名为 `/dev/vda`。)*
- **`/dev/vda` CoW 覆盖层**：在 `Load Disk…` 模式下所有修改均写入 IndexedDB，可点击 **`Clear CoW`** 清空。

### 4. 联网与 HTTPS
启动本地中继（任选其一，默认监听 `ws://127.0.0.1:8787`）：
```powershell
# 独立 C 版（零依赖，默认 DNS 223.5.5.5）
.\build\rvemu-net-relay.exe

# 或 Node.js 版
node scripts/net_relay.mjs --dns 223.5.5.5
```
网页工具栏点击 **`Net`** 变成绿色 **`Net ON`** 后，在 Alpine 里执行：
```sh
ip link set eth0 up && udhcpc -i eth0
```
配合 `goldfish-rtc` 实时 UTC 时钟，可直接走 **`https://`** 访问 `wget` 与 `apk update`。

### 5. 在 Alpine 里点亮 Xorg + JWM + `xterm` 图形桌面（支持持久化秒启）

工具栏选 **`vdb 256 MiB`** 或 **`512 MiB`** 后启动 Alpine，首次联网运行一键持久化脚本（自动格式化 `/dev/vdb`、缓存 `.apk` + 签名密钥 + `xorg.conf` + `.xinitrc` 到 `/mnt/vdb`）：
```sh
ip link set eth0 up && udhcpc -i eth0
wget -qO- https://amm2034567.github.io/rvemu/alpine-desktop.sh | sh
```
脚本也会同步保存离线启动器到 `/mnt/vdb/start-desktop.sh`；**以后刷新页面重启后无需联网、无需中继，直接 1 行命令离线恢复桌面**（因每次重启需从 `/mnt/vdb/apk-cache` 将 96 个包重装到 tmpfs，实测约 **3.5 分钟**进入 JWM）：
```sh
mkdir -p /mnt/vdb && mount /dev/vdb /mnt/vdb && sh /mnt/vdb/start-desktop.sh
```
*(完整脚本源码见 [web/alpine-desktop.sh](web/alpine-desktop.sh)，支持 `--no-start` 与 `--reinstall` 参数。)*

<details>
<summary>手动分步命令（仅供参考）</summary>

```sh
modprobe virtio_input evdev
ip link set eth0 up && udhcpc -i eth0
echo "https://dl-cdn.alpinelinux.org/alpine/edge/main" >> /etc/apk/repositories
echo "https://dl-cdn.alpinelinux.org/alpine/edge/community" >> /etc/apk/repositories
apk update

# 1. 先单独装 eudev，再启动 udevd 给 event0/event1 打标（不要跑 udevadm settle）
apk add --no-cache eudev
/sbin/udevd --daemon
udevadm trigger --action=add --subsystem-match=input

# 2. 扩容 tmpfs 并安装桌面（JWM 默认主题需要 font-dejavu）
mount -o remount,size=380M /
apk add --no-cache xorg-server xinit xf86-video-fbdev xf86-input-libinput jwm xterm font-dejavu
fc-cache -f

# 3. 强制走 fbdev（无需 libLLVM），启动桌面
echo "exec jwm" > ~/.xinitrc
cat > /etc/X11/xorg.conf <<'EOF'
Section "Module"
  Disable "glx"
  Disable "glamoregl"
EndSection
Section "Device"
  Identifier "FB"
  Driver "fbdev"
  Option "fbdev" "/dev/fb0"
EndSection
Section "Screen"
  Identifier "Screen0"
  Device "FB"
  DefaultDepth 24
EndSection
EOF
startx -- -keeptty
```

</details>
切换到 **`Split`** 或 **`FB`** 视图，点击画面即可直接用键盘和 1:1 绝对坐标鼠标操作桌面！

## 终端特性
- 完整 VT100 / ANSI 转义（清屏/擦除/光标定位/增删行列/OSC 吞并）
- 16 色 / 256 色 / 24-bit Truecolor（含 ISO-8613-6 冒号语法）；串口默认 `TERM=vt100`，如需让 `htop` 等程序输出彩色请先执行 `export TERM=xterm-256color`
- **DEC Special Graphics** 制表符映射（`ESC ( 0` / `ESC ) 0` + `SO`/`SI`），`d-i` / `htop` / `menuconfig` 边框清晰渲染
- **`Wrap` / `80×24` / `120×36` 终端模式切换**（`localStorage` 记忆）：支持 VT100 末列延迟换行（`xenl`）、`DECAWM`（`?7h/l`）与窄屏横向滚动，Debian `d-i` 等全屏 TUI 边框像素级对齐
- 手机软键盘与中文 IME 适配

## 构建与测试

前置依赖：支持 `wasm32` 与 `riscv32` 目标的 LLVM/Clang（无需 Emscripten / Rust）。

```bash
# Linux / macOS / CI
make CC=clang test cli relay wasm demo
```

```powershell
# Windows PowerShell
powershell -ExecutionPolicy Bypass -File scripts/build.ps1
```

原生 CLI 运行示例：
```powershell
# RV64GC（不传 --bios 使用内置 SBI；传 --bios fw_jump.bin 走 OpenSBI）
.\build\rv64emu.exe linux --initrd initrd --initrd-addr 0x84000000 --dtb virt.dtb --ram-mb 1024

# RV32IMA
.\build\rv32emu.exe Image --dtb sixtyfourmb.dtb --ram-mb 64
```
*(按 `Ctrl-]` 强制退出原始终端模式。)*

## 本地启动网页版

```powershell
python -m http.server 8080 -d web
```

打开 `http://localhost:8080` 即可。

## GitHub Pages 自动部署

仓库已配置 [.github/workflows/pages.yml](.github/workflows/pages.yml)，推送到 `main` 会自动编译并运行 RV32 + RV64 单元测试、构建原生 CLI 与 Wasm/Demo、执行 JS 语法与 Wasm 冒烟测试，并发布 `web/` 到 GitHub Pages。

## 后续路线图

完整的待办清单与想法见 [TODO.md](TODO.md)。
