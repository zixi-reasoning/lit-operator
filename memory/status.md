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

- 默认 12 个 LIT vCPU × 32 个计算簇（`VM_CPUS` 可调，4 是轻载档）、
  8 GiB、256 GB qcow2。
- 安装阶段用**纯 QEMU 傻瓜调用**：默认 SeaBIOS + direct kernel
  （`-kernel img/ubuntu-26.04.1-vmlinuz -initrd ... -append
  "console=ttyS0 console=tty0" -cdrom ISO`），安装盘
  `-drive if=virtio`，显示 `-device virtio-vga-gl,blob=on -display
  egl-headless`（virgl 3D + blob/host-visible，宿主 GPU 渲染）。
- 之前 `-vga std` + 只有 `console=ttyS0` 时串口登录正常但 VNC 黑屏；
  virtio-gpu + `console=tty0` 验证到 `virtio_gpu`/`fb0`/fbcon。
- virgl 已观察：QEMU 以 `--enable-opengl --enable-virglrenderer` 重建，
  1 vCPU/4 簇短测的 guest 日志为
  `[drm] features: +virgl +edid +resource_blob +host_visible`、
  `+context_init`、cap set id 2 v2；`virtio-vga-gl` 与
  `egl-headless` + VNC 同时启动无报错。
- **现代服务已接线并在 2 vCPU/4 簇短测中到 `ubuntu login:`**：
  xHCI + USB tablet（guest 认到 QEMU USB Tablet）、virtio-net
  （`enp0s1`，hostfwd 127.0.0.1:2222→22）、virtio-rng、virtio-balloon、
  Intel HDA 音频（QEMU 侧 pa/PipeWire，guest 音频输出未单独验证）、
  TPM 2.0（ACPI TPM2 + `tpm_crb`，swtpm）、virtiofs（guest
  `discovered new tag: hostshare`，共享目录 `img/share`）、SPICE
  （5930，含 `com.redhat.spice.0`/vdagent 通道）、QMP
  `img/qmp.sock`、i6300esb watchdog。guest 侧还需装
  `qemu-guest-agent`、`spice-vdagent`；共享目录用
  `sudo mount -t virtiofs hostshare /mnt`。
- **IOMMU 默认关闭**：`IOMMU=1` 的 1 vCPU/2 簇/1 GiB 短测里 DMAR
  初始化成功，但随后 `Initramfs unpacking failed: write error` 并
  `No working init found` panic；默认 `IOMMU=0`，选项保留。
- **UEFI/GRUB 可选**：`UEFI=1` 走 OVMF pflash，`SECURE_BOOT=1` 再加
  SMM/Secure Boot；默认仍 SeaBIOS + direct kernel。UEFI/Secure Boot
  路径已接线但未做完整启动验证。
- 宿主构建依赖（Fedora）：`virglrenderer-devel`、`libepoxy-devel`、
  `pulseaudio-libs-devel`、`spice-protocol`、`spice-server-devel`、
  `libslirp-devel`；`/dev/dri/renderD128` 提供渲染节点。
- 默认 VNC `127.0.0.1:1`（端口 5901），有显示器时自动开本地
  `vncviewer` 窗口；`DISPLAY_MODE=vnc|none` 可关窗口。
- 内核日志写 `img/kernel-serial.log`。
- 第一次运行创建 `img/ubuntu-26.04.1.qcow2` 并启动安装器；`-no-reboot`
  让装完的 QEMU 退出，下一次按 virtio 磁盘启动；`--install` 强制再装。
- **Linux 启动由用户手工观察，当前不声称已启动。**

LIT QEMU 带 VNC 后端（GTK/SDL 未编译）；`-L` 指向
`build/qemu-x86/pc-bios` 以找到 SeaBIOS/keymap。

## 6. 裸机 / 寄生启动（2026-11-24）

- 用户要求 GRUB 直接 boot 到 QEMU，不先套 Fedora。事实：QEMU 是
  依赖 `/lib64/ld-linux-x86-64.so.2` 的 Linux 用户态 ELF，multiboot2
  没有 Linux ABI，不能直接加载；真“multiboot2 直接 QEMU”需要 QEMU
  unikernel 移植。
- **寄生路径（已安装 GRUB 入口）**：GRUB 加载宿主
  `vmlinuz-6.19.10-300.fc44.x86_64` + `/boot/lit-initramfs-*.img`
  （155 MiB dracut）。initramfs 的 `pre-pivot` hook 在 pivot 到 Fedora
  之前 exec LIT QEMU；宿主内核供硬件/总线，没有 Fedora 用户态。
  QEMU 用 `-vga virtio` 2D、SDL/KMSDRM 直接画到物理显示器
  （`-display sdl,gl=off`，不再默认 VNC）、`-serial stdio`、
  12 vCPU × 32 簇；guest RAM 默认 host `MemTotal` - 1 GiB（本机
  26633 MiB），`LIT_MEM` 可覆盖；home btrfs subvol 以 rw 挂载，使用 `img/` 里的
  qcow2/ISO。Fedora 仍是默认启动项；hook 失败会继续 pivot 回 Fedora。
- QEMU 已用 `--enable-sdl` 重建；SDL/KMSDRM 在 vkms 虚拟卡上能
  初始化（llvmpipe 线程起来），但物理显示器/宿主重启尚未实测。
- **宿主重启路径尚未实测**，不能声称已启动。
- **真裸金属 stub（已删除）**：曾用 multiboot2 `lit.elf` 在 GRUB ISO
  里实测到 long mode、串口/VGA、内存图和 `LIT: cycle=10000 distance=64`；
  没有商品 x86 后端，作为中间产物从产品树删除。早期 triple fault 是
  CR4 没开 OSFXSR/OSXMMEXCPT，已修。
- 旧的 `LIT SoC` stub GRUB 项和 `/boot/lit.elf` 已删除；当前 GRUB
  项是宿主 kernel + initramfs 的 QEMU 路径。入口备份在
  `/etc/grub.d` 外。
