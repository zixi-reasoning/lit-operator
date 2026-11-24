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
vm/baremetal/              GRUB 直启：kernel + initramfs exec LIT QEMU（SDL/KMSDRM）
docs/cn|x86-soc.md         当前架构说明（中/英镜像）
memory/                    这本因果记忆
```

- QEMU 外部源在 `build/qemu-x86/`（v10.2.4），构建目录
  `build/qemu-x86-build/`；两者 gitignored，不 vendor。
- 产品树不再有 `dev/`、测试 guest、探针、`lib/` 构建产物。
- `img/` 只保留一个 512 GiB qcow2 + Ubuntu ISO；gitignored。

## 2. 构建

```sh
./sw/build.sh
./vm/qemu-x86/build.sh
./vm/baremetal/initramfs/build.sh
```

`build.sh` 会调用 `apply.sh`：把 `include/lit_original.h`、
`src/lit_original.c` 和 `vm/qemu-x86/` 的四个文件复制进外部 QEMU 树，
再用 `git apply` 打 `lit-x86.patch`。补丁已应用时 `apply.sh` 静默通过
（幂等）；树不干净时明确报错。

QEMU 配置带 `--disable-plugins`（隐藏簇异常的必需项）；SDL 已启用，
供直接启动的 SDL/KMSDRM 物理显示使用（GTK 关闭，不再走 VNC）。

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

## 5. VNC 宿主 VM（已删除）

- `vm/ubuntu-vnc.sh` 和 VNC/SPICE 宿主 VM 路径已删除；`img/` 不再保留
  `vmlinuz`、`initrd`、EFI/pflash 日志、TPM state、virtiofs share 或 socket。
- 现在唯一主线是第 6 节的 GRUB `LIT SoC`：宿主 kernel + initramfs 在
  pivot 前 exec QEMU，SDL/KMSDRM 直接显示到物理屏幕。

## 6. 裸机 / 寄生启动（2026-11-24）

- 用户要求 GRUB 直接 boot 到 QEMU，不先套 Fedora。事实：QEMU 是
  依赖 `/lib64/ld-linux-x86-64.so.2` 的 Linux 用户态 ELF，multiboot2
  没有 Linux ABI，不能直接加载；真“multiboot2 直接 QEMU”需要 QEMU
  unikernel 移植。
- **寄生路径（已安装 GRUB 二级菜单）**：`LIT SoC` 下有
  `Install from ISO in img/` 和 `Boot installed disk`；GRUB 加载宿主
  `vmlinuz-6.19.10-300.fc44.x86_64` + `/boot/lit-initramfs-*.img`
  （155 MiB dracut），命令行带 `lit.mode=install|disk`。initramfs 的
  `pre-pivot` hook 在 pivot 到 Fedora 之前 exec LIT QEMU；宿主内核供
  硬件/总线，没有 Fedora 用户态。QEMU 用 `-vga virtio` 2D、SDL/KMSDRM
  直接画到物理显示器（`-display sdl,gl=off`，VNC/SPICE 后端已关闭）、
  `-serial stdio`、12 vCPU × 32 簇；guest RAM 默认 host `MemTotal` - 1 GiB
  （本机 26633 MiB），`LIT_MEM` 可覆盖。
- hook 自动搜索 `img/*.iso` 和 `img/*.qcow2|*.img|*.raw`，不写死系统；
  `/usr/bin/qemu-img` 也在 initramfs 里，安装模式在无盘时创建
  `img/litdisk.qcow2`（512 GiB）。home btrfs subvol 以 rw 挂载。
  Fedora 仍是默认启动项；hook 失败会继续 pivot 回 Fedora。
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
