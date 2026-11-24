# LIT 当前状态（2026-11-24 晚）

## 1. 产品树

```text
include/lit_original.h     ISA-agnostic 原创层接口
src/lit_original.c         共享 PC、组停机、V/F 图、提交、汉明
sw/build.sh                lib/liblit.a + lib/liblit.so
sw/clean.sh                只删 build/sw 和 lib/
vm/qemu-x86/               QEMU x86 胶水（QOM 子类、组 I/O、异常约束）
vm/qemu-x86/lit-x86.patch  8 个 QEMU 核心文件的统一补丁
vm/qemu-x86/apply.sh       复制胶水 + 幂等应用补丁
vm/qemu-x86/build.sh       外部 QEMU + LIT 胶水构建
vm/ubuntu-vnc.sh           LIT q35 Ubuntu 桌面 VM（实验性，VNC + 本地查看器）
docs/cn|x86-soc.md         当前架构说明（中/英镜像）
memory/                    这本因果记忆
```

- QEMU 外部源在 `build/qemu-x86/`（v10.2.4），构建目录
  `build/qemu-x86-build/`；两者 gitignored，不 vendor。
- 产品树不再有 `dev/`、测试 guest、探针、`lib/` 构建产物。
- `img/` 是宿主自己的 ISO/磁盘目录，gitignored。

## 2. 构建

```sh
./sw/build.sh
./vm/qemu-x86/build.sh
```

`build.sh` 会调用 `apply.sh`：把 `include/lit_original.h`、
`src/lit_original.c` 和 `vm/qemu-x86/` 的四个文件复制进外部 QEMU 树，
再用 `git apply` 打 `lit-x86.patch`。补丁已应用时 `apply.sh` 静默通过
（幂等）；树不干净时明确报错。

QEMU 配置带 `--disable-plugins`（隐藏簇异常的必需项）；VNC 已启用，
供 LIT q35 的 Ubuntu 桌面 VM 使用（GTK/SDL 仍关闭，显示走 VNC 查看器）。

## 3. 已观察（2026-11-24，探针已移除）

以下证据是用当时的 `dev/` 探针和 `LIT_X86_DEBUG` 输出观察到的；探针
随后按用户要求从产品树删除，所以这些是**记录**，不是现在可直接复现的
测试命令。

- `-cpu lit`：32 个完整隐藏 `X86CPU` 簇执行 32 位 multiboot guest；
  200 拍后 `d=2`，`%eax` 为 `0x1043..0x1062`；guest 的 RAM store 可用
  （softmmu helper 路径）。
- `-cpu lit,cluster-count=8`：只有 8 个簇，`%eax` 为 `0x1043..0x104a`。
- `-M lit-soc`：默认 4 个 `model=lit` vCPU、8 GiB UMA；`-smp 2` 时
  `info cpus` 显示 2 个 LIT vCPU（探针移除后重新验证过）。
- 组 port I/O：32 簇执行同一条 `outb $0xE9`，debugcon 每组 1 字节
  （67 字节），不是 32 倍。
- 组 MMIO：`accel/tcg/cputlb.c` 的 MMIO 慢路径接
  `CPUClass::lit_mmio_read/read_done/write`；cluster 0 做一次事务，隐藏簇
  重放读值、跳过写。trace 证据：APIC ID 读 1 次（cpu 0），guest 的 ICR
  写 `0x44080` 1 次（cpu 0），IOAPIC IOREGSEL/IOWIN 各 1 次（cpu 0）；
  没有任何隐藏簇的 1000+ cpu_index 事件。APIC/IPI 因此按 vCPU 组语义
  只发一次。
- 隐藏除零：`LIT_X86_DEBUG_BAD=1` 下 lane0 除数 1、隐藏簇除数 0，
  1240 次隐藏 `#DE` 被 `sigsetjmp` 捕获，cluster 0 跑完 200 拍，QEMU
  不崩。
- `linux-mode=on` 也执行整个 vCPU（全部计算簇）；vCPU 是监督粒度。
- 探针删除后重新构建通过；`-M lit-soc -smp 2` 仍显示 2 个 `model=lit`；
  guest 在 `timeout` 下持续运行、无崩溃。

实现要点：`LITX86CPU` 是 QEMU `max` 的 QOM 子类；`parent_obj` 是
cluster 0，`cluster[31]` 是完整 `X86CPU` 隐藏簇，各自 `tlb_init`；
`CPUClass::lit_exec_tb` 是通用 TB 钩子；精确原型用 `one-insn-per-tb=on`
让每个 TB 只含一条指令（Ubuntu VM 脚本为吞吐关掉它，图按 TB 提交）。

## 4. 未完成

- 任何 Linux / Ubuntu / 桌面启动。**Linux 由用户决定，当前不声称。**
- APIC MMIO/IPI 组语义和 MMIO 设备组过滤已完成（见上）；剩下的是把
  这些语义放进一次真实的 Linux 启动里验证，而不是再改组过滤本身。

## 5. Ubuntu 桌面 VM（LIT q35，实验性）

`vm/ubuntu-vnc.sh` 用**本仓库构建的 LIT QEMU**：

```text
-machine q35 -accel tcg
-cpu lit,linux-mode=on,group-exec=off,cluster-count=32 -smp 4 -m 8192
```

- `group-exec=off`：簇仍存在、vCPU 整体监督，但标量 Linux 代码只跑
  leader；原生 LIT guest 默认 `group-exec=on` 全簇跑。Linux 在
  `group-exec=on` 下会因共享栈/内核内存被隐藏簇写坏而三连故障复位
  （GRUB 循环）。
- 用户已观察到 Ubuntu **图形安装器**（`group-exec=off`，4×32/8 GiB）。

- 默认 4 个 LIT vCPU × 32 个计算簇（`VM_CPUS` 可调，12 是推荐上限）、
  8 GiB、256 GB qcow2。
- 固件是**普通 UEFI（OVMF）**，不是 SeaBIOS；pflash CODE 只读，VARS
  复制到 `img/ubuntu-26.04.1-vars.fd`。
- `EFI_VERBOSE=1`（默认）写 `img/efi-serial.log`（OVMF BDS + GRUB
  控制台）、`efi-debug.log`（release OVMF 为空）、`efi-pflash.log`、
  `efi-qemu.log`；`EFI_VERBOSE=0` 关闭。
- 默认 VNC `127.0.0.1:1`（端口 5901），有显示器时自动开本地
  `vncviewer` 窗口；`DISPLAY_MODE=vnc|none` 可关窗口。
- 第一次运行创建 `img/ubuntu-26.04.1.qcow2` 并启动安装器；装完重启后
  从磁盘启动。`--install` 强制再进安装器。
- 默认 UEFI/GRUB 从 sr0 启动 ISO；`grub_platform` 是 ISO 的裸行，
  不影响 Try/Install。之前转圈是 3.4 GB trace 写盘拖的，不是 GRUB。
  `DIRECT=1` 才用 `img/ubuntu-26.04.1-vmlinuz` + `initrd` 通过 OVMF
  fw_cfg 直启，作为调试兜底；ISO 仍作 CD-ROM 给 casper。
- 固件/guest 分开：`lit_x86_firmware_pc()` 把 `<1 MiB`、OVMF DXE
  （`0x00800000..0x00c00000`）、OVMF PEI 低端 RAM
  （`0x70000000..0x80000000`）和 32 位 pflash（`0xFFC00000..0x100000000`）
  留在 cluster 0；其他地址（GRUB/Linux，含 Linux 高 canonical 内核）
  才广播到组。pflash 判断必须限制在 4 GiB 以下，否则会把
  `0xffffffff8...` 的 Linux 内核误判成固件。
- 根因记录：之前 32 簇卡死在 OVMF PEI 的 `0x7fef3xxx`，隐藏簇执行后
  触发 11 次隐藏异常并让 lane0 空转；把 PEI 窗口补进固件门后，
  1×32/2 GiB 和 2/32 簇都能到 BdsDxe + GRUB（serial ~10.9 KB）。
- `LIT_X86_TRACE_HANG=1` 把每个组 TB 的 PC 和隐藏异常写
  `img/lit-hang.log`，用于手工跑安装器时定位。
- **Linux 启动由用户手工观察，当前不声称已启动。**

LIT QEMU 现在带 VNC 后端（GTK/SDL 仍未编译）；`-L` 指向
`build/qemu-x86/pc-bios` 以找到 BIOS/keymap。
