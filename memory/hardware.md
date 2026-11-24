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
| 磁盘 | **256 GB** |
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

## 4. GRUB 直启（计划，未实现）

- 用户 2026-11-24 定的下一步：Ubuntu 装好后，改这台电脑的 GRUB，
  直接 boot 到 QEMU/LIT SoC，不先启动 Fedora。GRUB 保持默认外观，
  菜单项名 **LIT SoC**。
- 最小路径：GRUB 加载最小 kernel/initramfs，由它 exec LIT QEMU
  （`-cpu lit`，q35，12 vCPU × 32 簇），Fedora root 不参与。
- 必须保留 Fedora 回退菜单项；改 `grub.cfg`/`grubenv` 前备份配置和
  ESP，确认 `grub2-mkconfig` 的目标盘。这是影响开机的破坏性操作，
  执行前要用户明确确认。
- 旧的 multiboot2 `lit.elf` 裸金属 VMM 方案是历史，不是当前路径。
- 当前只是规划；Linux/Ubuntu 安装仍由用户手工观察。

## 5. Ubuntu 桌面 VM（LIT q35，实验性）

宿主性能挡：用户先要“猛兽出笼”（`hpc-compute`/EPP performance/5.158 GHz），
2026-11-24 晚又要求 **tuned 回默认**；当前 `tuned-adm profile balanced`，
governor `powersave`、EPP `balance_performance`、`scaling_max_freq` 仍为
cpuinfo_max（Zen 5 5.158 GHz，Zen 5c 3.289 GHz）。QEMU 仍放开到 12 vCPU。

宿主上用 `vm/ubuntu-vnc.sh`：本仓库构建的 QEMU，
`-M q35 -cpu lit,linux-mode=on,group-exec=off,cluster-count=32`，默认
12 vCPU × 32 簇（`VM_CPUS` 可调，4 是轻载档）、8 GiB、256 GB，TCG，**SeaBIOS + direct kernel**
（`-kernel/-initrd -append console=ttyS0 -cdrom ISO`），安装盘
`-drive if=virtio`，显示 `-device virtio-vga-gl,blob=on -display
egl-headless`（virgl 3D，宿主 GPU 渲染）+ VNC :1 + 本地 `vncviewer` 窗口。
默认现代服务：xHCI/USB tablet、virtio-net、rng、balloon、HDA 音频、
TPM 2.0、virtiofs（`img/share`）、SPICE、QMP、watchdog。`UEFI=1`/
`SECURE_BOOT=1` 可选；`IOMMU=1` 在 LIT 短测中导致 initramfs unpack
write error + panic，默认关闭。Linux 启动由用户手工观察，当前不声称
已启动；这不是商品 KVM 虚拟机。
