# rvemu TODO

> 纯手搓浏览器端 RISC-V（RV32IMA / RV64GC）虚拟机后续计划清单。

## 已完成里程碑

- [x] RV32IMA + bare-metal `demo.bin`
- [x] RV64GC（IMAFDC）+ Sv39 MMU + PLIC + CLINT + 16550 UART + 内置 SBI
- [x] 解释器性能爆改（`dcache` + 2048-entry TLB + `tlb_gen` + `MessageChannel` 调度 + `-O3 -flto`），实机 Alpine 冷启动 ~56s
- [x] Alpine Linux 3.25.1 ISO 直启 + `FileReaderSync` 按扇区懒加载 + 启动缓冲释放
- [x] 双 `virtio-blk`（`/dev/vda` CoW 或只读 ISO、`/dev/vdb` 稀疏持久化盘）+ IndexedDB 持久化
- [x] 终端增强：VT100/ANSI、256 色 & 24-bit 真彩色、手机软键盘与中文 IME
- [x] `virtio-net` + 纯 JS TCP/IP 协议栈 + Node.js / 独立 C 版 WebSocket Relay（`rvemu-net-relay.exe`）
- [x] 图形界面 Phase 1：`simple-framebuffer`（800×600 `a8r8g8b8`）+ `Term / FB / Split` 视图
- [x] 图形界面 Phase 2：双 `virtio-input`（键盘 + 绝对坐标数位板/鼠标），浏览器实测跑通 **Xorg + JWM + `xterm`**
- [x] `goldfish-rtc` 实时时钟（`0x00101000`，IRQ 11），消除 `clock skew detected!` 并打通 **HTTPS / TLS**（`wget`、`apk update`）
- [x] **Debian GNU/Linux 13 (trixie) `riscv64`** `mini.iso` 直启至安装器 TUI（修复 `CSR_SATP` WARL 过滤 `Sv57`/`Sv48` 回退 `Sv39`，并适配 `/linux` 与 `/install*` ISO 布局）
  - [x] 已查明键盘选择后“蓝屏忙等”真相：非死循环 / 非模拟器 Bug！`ethdetect` 与 `hw-detect` 连续执行了 **2 次静默 `depmod -a >/dev/null 2>&1`**，使用 `liblzma` 扫描解压全部 **578 个 `.ko.xz`** 内核模块（首轮 ~20B 指令，次轮继续跑）
- [x] 终端支持 **DEC Special Graphics** 制表符映射（`ESC ( 0` / `ESC ) 0` + `SO`/`SI` + `ESC c` 复位），Debian 安装器 / `htop` / `menuconfig` 边框线正常显示为 `┌─┐│└─┘`
- [x] **Ubuntu 24.04 LTS (`noble`, `Linux 7.0.0-31-generic riscv64`)** 浏览器内无手动 DTB 直启实测通过（`Load Initrd…` + 自动 `1024 MiB RAM` + `auto-virt.dtb`，`simpledrm` + `goldfish_rtc` + `virtio_blk` + `Sv39` 全认，`14.10B` insn 到达 `casper` 交互式 netboot 提示符）
- [x] 通用镜像启动 UI：`Load Initrd…`、`1024 MiB RAM`、自动 `auto-virt.dtb` 生成、自动解压 `gzip`/`EFI zboot-gzip` 内核与 initrd
- [x] **FreeBSD 15.2-RELEASE `riscv64`**（非 Linux BSD 内核！）直启实测通过（修复 `medeleg = 0x0000B1FF` 支持惰性 FPU，`web/iso.js` 新增 ELF64 `PT_LOAD` 扁平化加载，`rv64emu.wasm` 零膨胀保持 **50.4 KB**；识别 `goldfish_rtc0`、`vtblk0` 581MB ISO，进入 `Welcome to FreeBSD!` 安装器）
- [x] **Ubuntu 26.04 LTS (`resolute`, `Linux 7.0.0-30-generic riscv64`) 兼容性验证 + `zstd` 支持**：
  - 引入零依赖 `web/fzstd.js`（MIT，8.4 KB），打通 `EFI zboot (zstd)`、`.zst` 内核与 `.zst` initrd 离线纯 JS 解压（12.8 MiB → 45.9 MiB，~9.5s）
  - `web/dtb.js` 补全 Linux 7.x 必需的 `riscv,isa-base` 与 `riscv,isa-extensions`（保留 `riscv,isa` 兼容旧内核 / FreeBSD）
  - 修复 `src/rv64/rv64_cpu.c` `OP`/`OP-32` 未校验 `funct7` 导致 `sh3add` 静默当成 `OR` 执行的 Bug（现如实触发 `ILLEGAL_INSTR` / `SIGILL`）
  - 实测结论：内核完整跑通至 `Freeing initrd memory` 与 `Run /init`；但官方 `resolute` 用户态（`ld-linux-riscv64-lp64d.so.1`）强制要求 **RVA23**（含 `Zba`/`Zbb`/`Zbs`/`Zicond`/`RVV 1.0`），超出轻量 RV64GC 核心目标

---

## 待办事项

### 1. 存储与持久化
- [x] **Alpine 持久化桌面 / 一键脚本**（方案 A，`web/alpine-desktop.sh` 已随 GitHub Pages 部署）
  - [x] 首次联网自动格式化 `/dev/vdb`（ext4，含 `sync` 防 `EINVAL`），将 `.apk` 包缓存、`APKINDEX`、签名密钥、`xorg.conf`、`.xinitrc` 存入 `/mnt/vdb` 并生成 `/mnt/vdb/start-desktop.sh`
  - [x] 后续刷新页面重启后，无需联网/中继，挂载 `/dev/vdb` 运行 `sh /mnt/vdb/start-desktop.sh` 即可离线恢复 Xorg + JWM + `xterm`（实测约 **3.5 min** 重装 96 个包到 tmpfs；非“秒起”）
  - [ ] 后续可选：方案 B（直接安装到 `/dev/vdb` ext4 根盘，或制作现成桌面镜像通过 `Import…` 导入）
- [x] **虚拟盘 UI 增强**
  - [x] `vdisk-select` 增加 `512 MiB` / `1 GiB` 选项（并记住上次选择）
  - [x] 增加 `Wipe vdb` 按钮（带确认弹窗，支持未启动时按当前档位直接清理 IndexedDB）
  - [x] 支持导出 / 导入虚拟盘镜像（稀疏 `Blob` 导出 `1 GiB` 不爆内存，流式导入跳过全零扇区并自动匹配容量档位）
- [x] **极简浏览器文件管理器**（`web/extfs.js` 纯 JS 零依赖、零 Wasm 膨胀）：顶部 `Files…` 弹窗抽屉支持 **`ext2` 完整读写**（一键格式化、拖拽/选择上传、新建目录、删除、文本/二进制预览、下载）及 **`ext3/ext4` 安全只读浏览与下载**；已实测与真实 Alpine Linux 双向 `mount -t ext2 /dev/vdb` 互操作通过（含 `96 KiB` 单级间接块，`MOUNT_RC=0`，`store.getAll` 批量读防 `MessageChannel` 饥饿）

### 2. 图形界面与交互
- [x] **一键桌面脚本 & 文档整理**（已固化到 [web/alpine-desktop.sh](web/alpine-desktop.sh) 与 README）
  - 先单独装 `eudev`，避免先装 `xorg-server` 后卡在 `llvm23-libs` 依赖循环
  - **不要**在串口里跑 `udevadm settle`（可能卡在内核等待），用 `udevadm trigger --action=add --subsystem-match=input` 即可
  - 必装 **`font-dejavu`**（JWM 默认主题依赖 `Sans-12:bold`）
  - ISO 模式下先 `mount -o remount,size=380M /` 再装大包；`xorg.conf` 禁用 `glx` / `glamoregl` 并走 `fbdev`
- [x] **Framebuffer 体验优化**：支持分辨率切换（`640×480` / `800×600` / `1024×768` / `1280×720`，`localStorage` 记忆，显存扩至 4 MiB，`emu_fb_set_mode` 边界校验）与全屏按钮（`⛶`，`#fb-wrap:fullscreen` 保持等比与 1:1 绝对坐标鼠标映射）；实测 Alpine `1024×768` (`stride=4096`) + 全屏进出均通过，`web/rv64emu.wasm` **50.8 KB**
- [x] **GUI Phase 3：`virtio-gpu` 2D**（`src/rv64/rv64_virtio_gpu.c`，`0x10006000`，IRQ `6`，Device ID `16`，零 `malloc` 4096 项 `backing_pool` + 共用 4 MiB `g_fb` + `cursorq` 独立硬件光标叠加层；已修复 Virtio 1.2 `SHM_LEN_LOW/HIGH=0xFFFFFFFF`；内置浏览器实测裸机彩条 DEMO、`cursorq` 半透明硬件光标（`UPDATE_CURSOR` / `MOVE_CURSOR` 零 `fb_dirty`）+ Alpine 3.25.1 `virtio_gpu` DRM `card1`/`renderD128`/`fb1` + 禁用 `simpledrm` 独立驱动 `tty1` + **免 `xf86-video-fbdev` 跑通 Xorg `modesetting` + `ShadowFB` + JWM 桌面与键鼠交互（零 `(EE)`）**，`web/rv64emu.wasm` **63.7 KB**）
  - [ ] **验证 Linux 内核 → `cursorq` 链路**：Alpine edge Xorg `modesetting`（无 `glamor` / 无 `atomic`）实测三组配置（默认 `ShadowFB "true"`、`ShadowFB "false" + SWcursor "false"`、加 `Atomic "true"`）均报 `Atomic modesetting not supported` 且 `plane[36]: plane-1` 保持 `crtc=(null), fb=0`（仍画软光标进 `plane-0`）；后续用 `modetest` 直接向 DRM cursor plane 提交或测支持 universal planes 的 Wayland compositor（如 `weston`/`cage`）
- [x] 修复 `#terminal-wrap` 在自动化 `keyboard.type()` 下双打字符的问题（为 `keydown` → 同窗口 `input` 增加 50ms 精确去重，兼容手机软键盘/IME/连击与 `Enter`/`Backspace`）
- [x] 修复从 `FB` 点击 `Term`（`#view-term`）切回终端后丢焦点导致打字无响应的问题（点击后调用 `focusTerminal()`，已实测 `activeElement.id === "term-input"`）
- [ ] Canvas 输入增强：检查 `Shift`/组合键与手机触摸拖拽体验

### 3. 网络体验
- [ ] **优化联网方案**：评估无本地 relay 方案（`web/net.js` 已预留 `createWispTransport` 扩展口，可接 Wisp / 公共中继或内网说明）
- [ ] **Relay 打包分发**：通过 GitHub Actions Release 自动产出 Windows / Linux / macOS 版 `rvemu-net-relay`
- [x] **消除开机 CRNG 熵饥饿导致的 HTTPS/TLS 与 `fontconfig` 阻塞**：在 `web/dtb.js` `/chosen` 节点注入 64 字节真随机 `rng-seed`（`crypto.getRandomValues`），实测 Alpine `random: crng init done` 从 **`260.8s`** 降至 **`0.000000s`**，`wget https://...` 开机即下 **`4.29s`**（`rv64emu.wasm` 零膨胀）；顺带验证 `web/alpine-desktop.sh` 离线重启（`96/96` 包零报错）

### 4. 更多发行版 & 系统特性
- [x] **Arch Linux RISC-V (`2026.08.27`, 1.3 GiB ISO) 实测进 `[root@archlinux /]#`**：
  - 修复 `web/iso.js` 递归扫 `/arch` 目录及 `bootIsoFile` 1024 MiB 自动扩容
  - 修复 `src/rv64/rv64_sbi.c` `SBI_EXT_IPI` / `SBI_EXT_SEND_IPI_LEGACY` 单核 self-IPI（`RV64_MIP_SSIP`），消除 Linux 7.0 `__synchronize_srcu` 死锁
  - 已通过纯 UI `#bootargs-input`（`init=/bin/bash`）验证：**110.2s** 直达 `[root@archlinux /]#`（峰值 **165.9 MIPS**，`vdb` `512 MiB` = `1,048,576` 扇区，`dhcpcd -4 -1 -t 30 eth0` 拿 `10.0.2.15`，写入 `nameserver 10.0.2.3` 后 HTTPS `curl` 正常，`Reset` 保留参数并在 `107.3s` 再次进 root）
  - 默认 `systemd` 路径已通过 `Basic System` / `D-Bus` / `logind`（峰值 **162.7 MIPS**）；核实 `/sys/class/tty/ttyS0/iomem_base = 0x10000000`（未被 `99-systemd.rules:14` 过滤），超时系单核解释器下 `Coldplug` + `ldconfig`/`pacman-init`/`sshdgenkeys`/`polkit`/`iwd`/`time-wait-sync` 等重服务抢占耗时所致
- [x] **Ubuntu 26.04 `earlycon` 复测**：Round 2 已确认 `SBI_EXT_IPI` 修复同样解开了 `unregister_console_locked → __synchronize_srcu` 死锁（零 `blocked for more than 120s`，`52.26s` 达 `Run /init`，干净命中预期 RVA23 `ld.so` `sh3add` `SIGILL` `cause=2`）
- [x] **Alpine `htop` 配色排查**：非 rvemu Bug；串口默认 `TERM=vt100` 无彩色能力，ANSI 16/256/truecolor 直出正常，运行 `TERM=xterm-256color htop` 即可显示完整配色
- [ ] **带界面 Chrome 人工确认大导出**：Alpine `1 GiB` `vdb` `mkfs.ext4` + `sync` + `mount` + `Reset` 已零 `EINVAL` 通过；headless 中已确认 Worker Blob 与 `60s` URL 定时器生效，但 Chromium 无头原生下载会在 ~93–95 MiB 处 cancel，需带界面 Chrome 手动确认完整落盘
- [x] **Debian 13 (trixie) `d-i` 键盘选择后蓝屏排查完成**（已确认系 `ethdetect` + `hw-detect` 连续两次静默 `depmod -a` 解压 578 个 `.ko.xz` 耗时所致，非死循环或 Bug；Round 2 实测 **346.0s** 后自动恢复进 `Detecting network hardware 0%`，切 `Ctrl+A 2` 可进 BusyBox shell）
- [ ] **Ubuntu 24.04 initramfs**：Round 2 已确认配置 `/etc/resolv.conf` 后不传 `-T 20` 的 `wget` 正常通过（`WGET_RC=0`，`1.016s`，`577 B`），彻底坐实 `-T 20` 崩溃为上游 BusyBox `OPTION_INT` 空指针 Bug；`Boot Custom` 仅挂 `vdb` 时 guest 内显示为 `/dev/vda`
- [x] **Chimera Linux `riscv64`（`LIVE-20261103-base.iso`, `1099.4 MiB`, `Linux 7.3.1-0-generic`）**：零 C/Wasm 改动，确认 `/live/vmlinux` 为带 `CONFIG_EFI_STUB=y` 的标准 raw RISC-V `Image`；在 `web/iso.js` 补上 `/live` 递归与 `/vmlinux` 匹配后，真实 Chromium 内 **~204–206s**（17.18B 指令，峰值 **127.8 MIPS**）挂载 `filesystem.erofs` 并完成 `dinit` + `udevd` + `dbus` + `networkmanager` + `polkitd` + `elogind` 启动，双屏（`ttyS0` + `tty1`）直达 `chimera login:`（零 console 报错）
- [ ] 尝试 **LFS (Linux From Scratch) riscv64**
- [ ] 尝试 **OpenWrt**（官方无 `riscv64/generic`，需源码/ImageBuilder 构建；用户态已确认 RV64GC）/ **Fedora**（F45 仅 `.raw.xz`，需预解压 + 提取内核/initrd）；*Void 官方 `live/current` 暂无 `riscv64` 镜像*
- [x] 终端支持固定行列 / 自动换行模式（工具栏 `Wrap` / `80×24` / `120×36`，`localStorage` 记忆；含 VT100 `xenl` 末列延迟换行、`DECAWM ?7h/l`、窄屏横向滚动、紧致行高与实心背景缝隙修复）
- [ ] 完善独立 **OpenSBI** BIOS 引导链路与回归测试

### 5. 性能与工程质量
- [ ] **RV64GC 性能优化路线图**（痛点：重负载如 Alpine 装 `llvm23-libs`、Debian `depmod -a`、Arch `systemd` 冷启动仍较慢）
  - [x] **阶段 1 — Profiling 与低风险止血**：已加 `-DRV64_PROFILE` 编译期零开销统计开关（[main_cli.c](src/rv64/main_cli.c) / [rv64_cpu.c](src/rv64/rv64_cpu.c) / [rv64_mmu.c](src/rv64/rv64_mmu.c)）；定位真凶为 `sstatus.SUM` 翻转导致 97.6% 全量刷 TLB+`dcache`（`235,939 → 5,634`），复用 `rv64_tlb_entry_t.perm` 存 `(eff_priv, SUM, MXR)` 掩码实现零刷新（顺带堵上 U/S TLB 隔离漏洞）、单页 `SFENCE.VMA vaddr` 改为仅失效目标页 `dcache`、新增 `u_icache_gen` 在 `satp` 切换时常驻内核 `S` 态 `dcache`、`UOP_MUL`/`UOP_MULW` 提进快路径、`RV64_DCACHE_SIZE` 扩至 `64K`（2 MiB BSS，`--initial-memory=2621440`）；原生 Alpine 3B 指令 A/B 实测 **`97.49 → 121.24 MIPS`（峰值 `123.07`，`+24.4%`）**、`dcache` 命中率 **`85.31% → 95.35%`**、Sv39 页表遍历 **`-46.3%`**、`UOP_SLOW` **`-36.4%`**；内置浏览器实测 Alpine 冷启 **`58.23s`**（峰值 **`147.3 MIPS`**，`root` + `uname -a` 零报错），`web/rv64emu.wasm` **`65.8 KB`**
  - [x] **阶段 2 — 解释器提速**：实测 `musttail`（`return_call_indirect`）在**原生 x86-64 快 `+14.6%`**（`120.89 → 138.59 MIPS`，保留于 `#ifdef RV64_TAILCALL` + [rv64_tc.inc](src/rv64/rv64_tc.inc)），但在 **V8 Wasm 慢 `-26.7%`**（`101.30 → 74.23 MIPS`，表越界+签名校验+重读线性内存）；改走 V8 友好的单函数 `switch` 瘦身（`rd==0` 纯 ALU 折 `UOP_FENCE_NOP` 删 29 处分支、批结算 `instret`、仅分支/miss 轮询 IRQ/256、XOR 单分支 `dcache` 与 TLB 查表、`res_valid` 寄存器缓存）；Node.js V8 3B 指令 A/B **`95.55 → 120.29 MIPS`（峰值 `123.58`，`+25.9%`）**，内置浏览器实测 Alpine 3.25.1 峰值冲至 **`172.2 MIPS`**（`46.52s` 达 `localhost login:`，`root` + `uname -a` 零报错），`web/rv64emu.wasm` 仅 **`66.2 KB`**（`+0.4 KB`）
  - [x] **阶段 3A — 零依赖纯 JS 微型 Wasm JIT MVP**（[web/jit.js](web/jit.js) + `offsetof` 自描述 ABI，默认 `JIT OFF` 可一键切 **`JIT ON`**）：支持 RV64I + C + `MUL`/`MULW` 热点自循环编译为共享内存的 Wasm 模块（`i64` 寄存器本地化 + 内联 Sv39 TLB 快路径 + `reservation_valid` 守卫 + 慢路径无损退回 C）；[tests/test_jit.mjs](tests/test_jit.mjs) 比特级一致并跑出计算循环 **`2,217–2,657 MIPS`（`11×`）**、访存循环 **`702–985 MIPS`（`4.9×`）**；内置浏览器实测 Alpine 3.25.1 **`JIT ON`** 完整冷启 **`51.56s`**（峰值 **`174.6 MIPS`**，`root` + `uname -a` 零报错，`web/rv64emu.wasm` **`69.1 KB`**）
  - [x] **阶段 3B — `jit_tab` + Trace+Side-Exits + 选择性失效（默认仍保持 `OFF`）**：新增 512 项 `jit_tab` 瞬间重入与黑名单、`rv64_tlb_flush_asid()` 分离 ASID 刷新、`FENCE.I` 逐字 `rawSig` 校验免全量重编译、零分配缓存 `DataView`/`Uint8Array`、自适应收益门控（`64` 次 / `< 160 insns/run` 降级）、最多 4 个前向 side-exit 的 Trace 循环编译；[tests/test_jit.mjs](tests/test_jit.mjs) **5/5 PASS**（计算循环 **`2,364–2,541 MIPS` / `10–11.4×`**，访存循环 **`423–626 MIPS` / `2.45–3.1×`**），`web/rv64emu.wasm` **`70.9 KB`**（`72,597 B`）；内置浏览器 Alpine 3.25.1 **`JIT ON`** 冷启 **`56.5s`**（峰值 `86.5 MIPS`，`6.03B` insn，`root` + `uname -a` 零报错）。
    - **A/B 实测结论（Alpine 3.25.1 · 3B insns）**：`JIT=OFF` 从 `122.4` 升至 **`132.31 MIPS`**（`22.69s`），`SW_BACK_EDGE` 探针本身耗时 **`1.30s`（`-5.6%`，`124.96 MIPS`）**，`S-only 64/200` 达 `121.19 MIPS`、`S+U` 达 `111.79 MIPS`；仅加速自循环/4-exit Trace 在 Linux 启动中最高仅覆盖 **`~1–10%` 指令**（受限于阿姆达尔定律），故按约定**保持默认 `JIT OFF`**
    - [x] **阶段 4A — Superblock / Code Arena Wasm DBT 实验原型（[web/jit_arena.js](web/jit_arena.js)，暂与 `web/jit.js` 共存，未切换默认）**：实现 64–256 块 `br_table` 链式 Code Arena、全寄存器 Wasm `i64` 本地化、精确无陷阱 `DIV`/`DIVU`/`REM`/`REMU`/`DIVW`/`DIVUW`/`REMW`/`REMUW`、1-slot `ra` 返回预测缓存、零 `BigInt` 16K 直接映射表、分离 `needPaddrReval`/`needCodeReval` 与零 `SW_BACK_EDGE` 探针税；[tests/test_jit_arena.mjs](tests/test_jit_arena.mjs) **4/4 PASS**（菱形 CFG **`470–541 MIPS` / `2.56–2.95×` / `100%` 覆盖**、嵌套 `JAL/JALR`、`DIV/REM` 边界、`FENCE.I` 自修改代码）。
      - **Alpine 3.25.1 实测突破与瓶颈定位**：`A256x32` 在 `0.5B` 内核解压段 **纯 Wasm Arena 执行速度已达 `252.8 MIPS`**（**`2×` 于 C 解释器 `127 MIPS`**！），覆盖率最高达 **`52.5%`**；但 JS 往返跨 Arena 跳转（`2.5–7.7M` 次）+ `emu_run(64)` 边界开销仍占 `~2.5–4.0s`（端到端 `88–112.7 MIPS` vs `OFF 158.7 MIPS`）
    - [x] **阶段 4B — 纯 Wasm `$hub` 调度器 + 共享 `WebAssembly.Table` `call_indirect` + 64K 线性内存派发表**（[web/jit_arena.js](web/jit_arena.js) 已接入 `worker.js` 的 `JIT` 开关，默认仍保持 **`OFF`**，`web/jit.js` 暂留对照）：`g_arena_ht[65536]` 放 BSS（`.wasm` 仅 `+48 B` → **`72,645 B` / `70.9 KB`**），跨 Arena 跳转与冷未命中 `emu_run` 回退全程留在 Wasm 内（零 JS 往返）；修复 `Math.imul(hi, 2654435761)` 内核高位哈希精度 Bug 与 `revalidateArena` 缺页卡死问题；[tests/test_jit_arena.mjs](tests/test_jit_arena.mjs) **5/5 PASS**（含跨 Arena `call_indirect` 乒乓测试）；Node.js V8 **`0.5B`** 升至 **`145.90 MIPS`**（扣除 `351ms` 编译已追平 `OFF`）、**`3.0B`** 升至 **`119.23 MIPS`**（距 `OFF 123.65` 仅 **`3.6%`**）；**内置浏览器实测 Alpine 3.25.1 `JIT ON` 冷启 `51.2s`，HUD 峰值冲上项目新高 `194.6 MIPS`（`5.83B` insn，`48 arenas / 4927 blocks`，`560ms` 编译，零 console 错误）**
    - [ ] **阶段 4C — 突破 `200–350+ MIPS` 并切默认 `ON`**：改为 31 个共享 `WebAssembly.Global` `i64` 寄存器组（消除每 ~50 条指令跨 Arena 存取）、直接 `Arena → Arena` `call_indirect` 链接、按页写时代替代全局 `FENCE.I` 重验、`satp`-keyed `U`-mode Arena
- [ ] **手机端性能优化**：进一步降低每指令开销，提升冷启动速度
- [x] 清理 Windows MSVC 编译 `tests/test_rv64.c`、`src/rv64/main_cli.c` 时的 `strcpy` / `fopen` 弃用警告（`memcpy` + `_MSC_VER` `fopen_s` 封装）
- [ ] 升级 `.github/workflows/pages.yml` 中的 Actions，消除 `Node.js 20 is deprecated` 提示
