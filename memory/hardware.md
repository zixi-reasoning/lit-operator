# 物理机与容量规划（2026-11-24）

## 1. 物理机

- CPU：AMD Ryzen AI 9 HX 370（Zen 5），12 核 / 24 线程，2.0 GHz 基础，
  5.158 GHz 最大；L1d 48 KiB/核、L2 1 MiB/核、L3 24 MiB。
- ISA：AVX-512 F/DQ/BW/VL/IFMA/VBMI/VBMI2/VNNI/BF16/VPOPCNTDQ，
  AVX2、AES、SHA-NI、GFNI、VAES。
- 内存：2×16 GB DDR5-5600，32 GB 物理 / 27 GiB 可见；
  双通道理论 89.6 GB/s。
- 磁盘：1 TB NVMe（953.9 GiB）。
- 系统：Fedora 44，kernel 6.19.10；KVM 可用。

## 2. 最优规划

| 项 | 值 |
|---|---|
| `cluster_count` | **32 / vCPU** |
| `vcpu_count` | **12** |
| 总计算簇 | **384** |
| UMA | **8 GiB**（8 GiB die 颗粒） |
| 磁盘 | **512 GB** |
| LIT 虚拟主频 | **2.4 GHz** |

### 32 簇

- AVX-512 = 8×64-bit lane；32 簇 = 4 个 ZMM/guest 寄存器。
- 每 vCPU 寄存器文件 = 32×32×8 B = 8 KiB；L1d 48 KiB/核，够用。
- 32 槽正好是 LIT 图和 Hamming 的槽数；`vpopcntq` 下 Hamming 是 4 条
  向量 popcount。
- 16 簇 ILP 不足；64 簇 16 KiB/vCPU，图和 Hamming 翻倍，偏离 `L=32`。

### 12 vCPU

- 12 物理核，一个重 LIT vCPU 放一个核；24 线程的另外 12 个 SMT 兄弟
  留给 VMM/IO/timer/JIT。
- 24 个 vCPU 会让两个重 vCPU 争 AVX-512 向量单元和 L1/L2，不取。
- 8 GiB / 12 = 715.83 MB（682.67 MiB）/ vCPU。

## 3. 带宽（诚实口径）

```text
LIT 2^8 B/cycle × 2.4 GHz   = 614.4 GB/s 理论
LIT 2^8 B/cycle × 5.158 GHz = 1,320.4 GB/s 理论
物理 DDR5-5600 双通道        = 89.6 GB/s 理论（实际约 70–80）
比值                          = 6.86× / 14.74×
2.4 GHz 下物理 DRAM           ≈ 37.3 B/cycle
```

结论：cluster/vCPU 按核、L1 和 AVX-512 定 32/12；2^8 B/cycle 是硅片/
虚拟峰值，不是本机持续带宽。内存密集负载受 DRAM 限制，不能把
614.4 GB/s 当实测。

## 4. GRUB 直启 / 寄生 QEMU（已安装，未实测重启）

- 用户 2026-11-24 要 GRUB 直接 boot 到 QEMU，不先套 Fedora。QEMU 是
  Linux 用户态 ELF（`/lib64/ld-linux-x86-64.so.2`、syscalls），
  multiboot2 不能直接加载；真直载需要 QEMU unikernel。
- 已安装的 `LIT SoC` GRUB 项：宿主 `vmlinuz-6.19.10-300.fc44` +
  `/boot/lit-initramfs-6.19.10-300.fc44.x86_64.img`。initramfs 的
  `pre-pivot` hook 在 pivot 前 exec LIT QEMU；宿主内核供硬件/总线，
  没有 Fedora 用户态。QEMU 2D `virtio-vga`、SDL/KMSDRM 直接画到物理
  显示器（`-display sdl,gl=off`，无 VNC 路径）、
  `-serial stdio`、12×32；guest RAM 默认 host `MemTotal` - 1 GiB
  （本机 26633 MiB，`LIT_MEM` 可覆盖）；home btrfs subvol rw 挂载，
  使用 `img/`。Fedora 仍是默认项；hook 失败会 pivot 回 Fedora。
  **未实测重启。**
- 真裸金属 `lit.elf` stub 曾实测 GRUB multiboot2、long mode、内存图和
  32 簇 V/F 图，但没有 QEMU/x86 后端，已作为中间产物删除。
- 改 GRUB 前先备份 `/boot/grub2/grub.cfg`，保留 Fedora 回退；安装器
  把旧 `/etc/grub.d/40_lit_soc` 备份到 `/root` 下，避免 grub2-mkconfig
  把备份再当菜单项。

## 5. 镜像目录与直接启动

- `img/` 只保留一个 **512 GiB** `litdisk.qcow2` 和任意 `*.iso` 安装镜像；
  不再保留 `vmlinuz`、`initrd`、EFI/pflash 日志、TPM state、virtiofs
  share 或 socket 等中间产物。
- VNC 宿主 VM 路径已删除（`vm/ubuntu-vnc.sh` 不再存在）。主线是
  `vm/baremetal/` 的 GRUB `LIT SoC`：宿主 kernel + initramfs 在 pivot
  前 exec QEMU，SDL/KMSDRM 直接显示到物理屏幕。
- guest RAM 默认 host `MemTotal` - 1 GiB（本机 26633 MiB）；home btrfs
  subvol 以 rw 挂载。GRUB 二级菜单选安装或已装盘；hook 自动找第一个
  `img/*.iso` / `img/*.qcow2`，安装模式无盘时创建 `litdisk.qcow2`（512 GiB）。
