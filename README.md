# LIT SoC

**简体中文** | [English docs](docs/en/)

> 离散迭代系统 `S = (X, F)`、`T = (S, d)`、`A(t+1) = F(A(t))`。
> **LIT SoC = n 个 LIT vCPU；LIT vCPU = 32 个计算簇；计算簇 = 32 个
> 64 位寄存器槽。** 广播只在 vCPU 内的 32 个计算簇上做；vCPU 之间不广播。

```text
S = (X, F),   T = (S, d),   A(t+1) = F(A(t))
```

## 2026-11-24 方向

- **商品 ISA = x86-64**，宿主是 x86 R9；QEMU for x86 提供 `CPUX86State`、
  QOM CPU 类型和商品指令执行。
- **LIT 原创层与 ISA 无关**：`LitOriginal` 只管 32 个计算簇、一个共享 PC、
  组停机、V/F 图、每周期全局提交和加权汉明距离；它不含任何手写指令表。
- **A64 已彻底删除**：A64 商品层、flat table、A64 文档和 A64 备份都不在
  工作树；只有 git 历史里还能查到（不改写历史就删不掉）。
- QEMU x86 源码克隆在 `build/qemu-x86/`（v10.2.4，gitignored，不 vendor）。

## 构建

```sh
./sw/build.sh          # lib/liblit.a、lib/liblit.so（只含 src/lit_original.c）
./sw/clean.sh          # 只删 build/sw 和 lib/
./vm/qemu-x86/build.sh # 外部 QEMU v10.2.4 + LIT x86 胶水（单补丁）
./vm/ubuntu-vnc.sh     # LIT q35 Ubuntu 桌面 VM（实验性），VNC :1 + 查看器
```

**已观察（2026-11-24）**：`-cpu lit` 下 32 个计算簇执行同一个 multiboot
guest；200 拍后 cluster `%eax` 从 `0x1043` 到 `0x1062`，`d=2`，含 RAM
store。**这不是 Linux**；Linux 由用户决定，当前未尝试。产生这些输出的
`dev/` 测试 guest 和 `LIT_X86_DEBUG` 探针已按"只留产品"的要求删除；
观察记录保存在 [`memory/status.md`](memory/status.md)，不是现在的可复现
测试命令。

## Ubuntu 桌面 VM（LIT q35，实验性）

`vm/ubuntu-vnc.sh` 用**本仓库构建的 LIT QEMU** 起 q35：

```sh
qemu-system-x86_64 -M q35 -accel tcg \
    -cpu lit,linux-mode=on,group-exec=off,cluster-count=32 -smp 12 -m 8192 ...
```

Linux 模式用 `group-exec=off`：32 个簇仍然存在、vCPU 仍然整体监督，但标量
Linux 代码只让 leader 执行；原生 LIT guest 默认 `group-exec=on`，全簇
广播。原因：Linux 内核/用户态共用栈和内存，32 个簇同时执行会写坏
lane0 的栈/内核数据，导致三连故障复位（实测 GRUB 循环）。`group-exec=off`
后用户已观察到 **Ubuntu 图形安装器**。

即默认 12 个 LIT vCPU × 32 个计算簇（`VM_CPUS` 可调，4 是轻载档）、
8 GiB、256 GB qcow2。安装阶段用 **QEMU 默认 SeaBIOS + direct kernel**：
`-kernel img/ubuntu-26.04.1-vmlinuz -initrd img/ubuntu-26.04.1-initrd
-append "console=ttyS0 console=tty0" -cdrom ISO`，安装盘是
`-drive if=virtio`；显示用 `-device virtio-vga-gl,blob=on` +
`-display egl-headless`（virtio-gpu + virgl 3D + blob/host-visible，
宿主 GPU 渲染，VNC 不会像 bochs/stdvga 那样黑屏）。默认起 VNC
`127.0.0.1:1`（端口 5901）并在有显示器时打开本地 `vncviewer` 窗口；
`DISPLAY_MODE=vnc|none` 可关窗口。`QUIET=1` 关掉脚本说明行。

默认还接上现代机器服务：xHCI + USB tablet 绝对指针、virtio-net
（`127.0.0.1:2222` 转发 guest 22）、virtio-rng、virtio-balloon、
Intel HDA 音频（宿主 PulseAudio/PipeWire）、TPM 2.0（swtpm）、
virtiofs 共享目录（tag `hostshare`）、SPICE（5930，含 clipboard/agent
通道）、QMP（`img/qmp.sock`）、i6300esb watchdog。`UEFI=1` 可切 OVMF +
pflash，`SECURE_BOOT=1` 再加 SMM/Secure Boot；默认仍走 SeaBIOS + direct
kernel，避免固件慢路径。guest 里装 `qemu-guest-agent`、`spice-vdagent`
后，关机/IP/剪贴板/动态分辨率才会真正生效；共享目录用
`sudo mount -t virtiofs hostshare /mnt` 挂载。`IOMMU=1` 已接线，但在
LIT 短测里触发 initramfs unpack write error + panic，默认关闭。
`TPM=0`、`VIRTIOFS=0`、`SPICE=0`、`AUDIO=none`、`SSH_PORT=0` 可逐项关闭。

内核日志写在 `img/kernel-serial.log`。装完 `-no-reboot` 让 QEMU 退出；
下一次运行按 virtio 磁盘启动。

要**最啰唆的内核日志**：

```sh
./vm/ubuntu-vnc.sh install              # 默认写 img/kernel-serial.log
QUIET=1 ./vm/ubuntu-vnc.sh install      # 安静
```

这是 **TCG**：原生 LIT guest 每个 TB 广播到全部计算簇；Linux 用
`group-exec=off`，只有 leader 执行。UEFI/GRUB 的固件/guest PC 门仍保留
在产品里，但 Ubuntu 脚本走 SeaBIOS + direct kernel，不经过它。

## 嵌套结构

```text
LIT SoC
└─ n × LIT vCPU（产品 4，硅目标 128）
   └─ 32 × 计算簇
      └─ 32 × 64 位寄存器槽
```

- 一个计算簇就是一组寄存器，不是一个小核：没有独立 PC、调度或异常上下文。
- `cluster_count` 个计算簇共享 vCPU 的 PC 和指令流；每周期收到同一条
  x86-64 指令。默认 32，可配置。
- vCPU 之间各有自己的 PC，不广播、不锁步；通过共享 UMA 和 SoC 设备协作。
- **UMA 以 8 GiB die 为颗粒**：产品基线 1 颗 = 8 GiB；更大系统叠 N 颗 =
  N × 8 GiB。不把单颗 die 做成可变大小。
- 默认 4 vCPU（128 计算簇，硅目标 128 vCPU/4,096 计算簇）；`vcpu_count`
  和 `cluster_count` 都是运行时可配置的。

## 本机最优配置（2026-11-24）

物理机：AMD Ryzen AI 9 HX 370（Zen 5），12 核/24 线程，最大 5.158 GHz，
AVX-512，2×16 GB DDR5-5600（理论 89.6 GB/s），1 TB NVMe。

| 项 | 最优值 |
|---|---|
| `cluster_count` | **32 / vCPU** |
| `vcpu_count` | **12** |
| 总计算簇 | **384** |
| UMA | **8 GiB** |
| 磁盘 | **256 GB** |
| LIT 虚拟主频 | **2.4 GHz** |

- 32 簇 = 4 个 512-bit ZMM/guest 寄存器；8 KiB/vCPU 放得进 48 KiB L1d；
  32 槽正好是图和 Hamming 的槽数。
- 12 vCPU = 12 物理核，一个重 vCPU 一核；另外 12 个 SMT 兄弟留给 VMM/IO。
- 带宽诚实口径：2^8 B/cycle × 2.4 GHz = 614.4 GB/s 理论，但物理
  DDR5-5600 双通道只有 89.6 GB/s（实际约 70–80），差 6.86×；2.4 GHz 下
  物理 DRAM 只够约 37.3 B/cycle。2^8 是硅片/虚拟峰值，不是本机实测承诺。
- 裸机/寄生入口在 `vm/baremetal/`：
  - **GRUB `LIT SoC`（当前安装的入口）**：GRUB 加载宿主 kernel +
    自定义 dracut initramfs，`pre-pivot` hook 在切进 Fedora 之前直接
    exec LIT QEMU；没有 Fedora 用户态，宿主内核供硬件/总线。VNC
    `0.0.0.0:1`，串口走机器 console；guest RAM 默认 host `MemTotal` 减
    1 GiB（本机 26633 MiB），QEMU 起不来会回退到 Fedora。
  - **真 multiboot2 stub**：`lit.elf` 直接由 GRUB 加载，进 long mode、
    串口/VGA、内存图、裸机 32 簇 V/F 图；没有商品 x86 后端，不是可用 SoC。

```sh
./vm/baremetal/initramfs/build.sh
sudo ./vm/baremetal/install-grub.sh   # 备份 grub.cfg，保留 Fedora 回退
./vm/baremetal/build.sh               # 真裸金属 stub
```

详见 [`docs/cn/x86-soc.md`](docs/cn/x86-soc.md) 第 9 节。

## 三主张

### VF 动态图

簇寄存器 `r[0..3]` 就是图槽：

```text
r[0] = V        r[1] = src        r[2] = gain        r[3] = weight
V_next[i] = oldV[src[i]] * gain[i]
```

每周期全局提交全部簇；`d = sum weight[i] * popcount(oldV[i] xor V_next[i])`。
写 `r[1]`/`r[2]` 下一周期自动重连。没有模式位、图 MMIO 页或宿主 commit 调用。
Linux 模式把图移入 `g_*` 影子槽，`r[0..3]` 让给 x86 ABI。

### 广播

一个共享 PC，每周期把同一条 x86-64 指令发给全部计算簇，每个簇用自己的
寄存器执行；组停机原子。**广播只在 vCPU 内做，vCPU 之间没有广播。**

### 汉明规约

`distance_hamming()` 是精确的整数加权汉明；`d=0` 是固定点，收敛证书在
机器外。机器只提供有限状态、精确距离和有序周期。

## 原创层 API

用户只调一个循环；广播、VF 动态计算、汉明规约三步写死在里面：

```c
#define N 32

LitCluster clusters[N];
uint64_t g_v[N], g_src[N], g_gain[N], g_weight[N];
uint64_t old_v[N], next_v[N];
uint32_t old_w[N];

LitOriginalConfig cfg = {
    .cluster_count = N,
    .cluster = clusters,
    .g_v = g_v, .g_src = g_src, .g_gain = g_gain, .g_weight = g_weight,
    .old_v = old_v, .next_v = next_v, .old_w = old_w,
};

LitOriginal o;

lit_original_init(&o, &cfg, &ops, qemu_ctx);  /* ops 可接 QEMU CPUX86State */
lit_original_graph_init(&o);

/* SoC 层：vcpu_count 也是运行时配置 */
LitSoc soc;
lit_soc_init(&soc, vcpu_array, vcpu_count, ram, ram_size, 0);

/* 用户不用手动 begin/commit；run 内部就是
 * 广播 -> VF 过渡 -> 提交 -> 汉明，一环扣一环。 */
lit_original_run(&o, lit_x86_broadcast_issue, qemu_ctx, UINT64_MAX);
```

- `lit_original_step()` 跑一整拍，返回该拍汉明距离；正常宿主用
  `lit_original_run()` 即可。
- `cycle_begin()` / `cycle_commit()` 是内部三阶段，QEMU 胶水需要精细
  调度时才直接使用；普通用户不碰。
- `cluster_count` 和 SoC 的 `vcpu_count` 都是运行时配置，不是编译期常量。
- `sizeof(LitOriginal) = 128` 字节，`sizeof(LitSoc) = 40` 字节；寄存器簇、
  影子图和周期快照都由宿主提供。默认 32 簇时每 vCPU 约 9,984 字节存储。
- `LitClusterOps` 是商品寄存器接缝；为 `NULL` 时使用 `cluster[]` 数组。

## 已观察的 QEMU x86 闭环

```text
X86CPU (QOM)
└─ LITX86CPU（-cpu lit）
   ├─ parent_obj           cluster 0
   ├─ cluster[31]          隐藏簇，完整 X86CPU 布局 + 各自 TLB
   └─ LitOriginal           全部计算簇、共享 PC、组停机、图、汉明
```

QEMU TCG 在精确原型里用 `one-insn-per-tb=on` 翻译一条 x86-64 指令；LIT
钩子把它在 lane 0 和 31 个隐藏簇上各执行一次，然后提交 VF 图和汉明。
Ubuntu VM 脚本按吞吐关掉了这个开关，图改为每 TB 提交。`CPUClass::
lit_exec_tb` 是唯一的 QEMU 通用钩子；每个隐藏簇是完整 `X86CPU`，所以
`env_cpu()`/`env_archcpu()` 和 softmmu helper 有效。

`lit` 是 **CPU 型号**，不是只能配 `lit-soc`：

```sh
qemu-system-x86_64 -M q35 -cpu lit,cluster-count=32 -m 8G ...
qemu-system-x86_64 -M q35 -cpu lit,linux-mode=on -smp 4 -m 4G ...
qemu-system-x86_64 -M lit-soc                # 默认 4 vCPU/8 GiB
```

`-M q35 -cpu lit` 已观察：`model=lit`、`cluster-count=8`、`-smp 2` 都正常。

已观察输出（探针现已移除，下面是当时的记录）：

```text
lit: cpu0 200 cycles, clusters=32, d=2, pc=100019, hidden_exc=0
lit: cpu0 cluster  0 rax=1043 rbx=9500
lit: cpu0 cluster  1 rax=1044 rbx=9500
...
lit: cpu0 cluster 31 rax=1062 rbx=9500
```

另外已观察：

- `-cpu lit,cluster-count=8`：只有 8 个簇，`%eax` 为 `0x1043..0x104a`。
- `-M lit-soc`：默认 4 个 `model=lit` vCPU、8 GiB UMA；`-smp 2` 的
  `info cpus` 显示 2 个 LIT vCPU。
- 组 port I/O：32 簇执行同一条 `outb $0xE9`，debugcon 每组只收到 1 字节
  （67 字节），不是 32 倍。
- 组 MMIO（APIC/IPI 与设备）：cluster 0 做一次读/写，隐藏簇重放读值、
  跳过写。trace 中 APIC ID 读 1 次、guest ICR 写 1 次、IOAPIC IOREGSEL/
  IOWIN 各 1 次，全部 `cpu 0`，没有隐藏簇的重复事务。
- 隐藏簇除零：32 簇里 31 个隐藏簇各触发 `#DE`，共 1240 次被
  `sigsetjmp` 捕获，lane 0 继续跑完 200 拍，QEMU 不崩。
- `linux-mode=on` 仍执行整个 vCPU；vCPU 是监督粒度。

仍未实现：Linux 启动（APIC MMIO/IPI 组语义和 MMIO 设备组过滤已完成）。
**不声称 Linux。**

## 文档

| 入口 | 内容 |
|---|---|
| [`docs/cn/x86-soc.md`](docs/cn/x86-soc.md) | LIT SoC 嵌套架构、三主张、QEMU x86 注册 |
| [`docs/en/x86-soc.md`](docs/en/x86-soc.md) | English mirror |
| [`vm/qemu-x86/README.md`](vm/qemu-x86/README.md) | QEMU x86 胶水、构建脚本与已观察闭环 |

## 边界

- **不 vendor QEMU。** 外部 checkout 在 `build/qemu-x86/`，胶水/补丁放
  `vm/qemu-x86/`；不要把上游 QEMU 复制进 git。
- **不手写商品指令。** 缺指令就补 QEMU 侧或走 QEMU 回退，不加私有 opcode、
  不做 flat table。
- **不恢复 A64。** A64 商品层、flat table 和 A64 文档不在工作树；git 历史
  里的旧记录不算产品路径。
- **不加测试/探针/演示树。** 产品树只留源码和构建脚本；验证在仓库外做，
  结果记录在 [`memory/status.md`](memory/status.md)。
- **不把未观测的启动阶段写成已通过。** 观察到过 dev-only multiboot 闭环
  （探针已删），它不是 Linux；Linux 由用户决定，未尝试。
- **2.4 GHz / 614.4 GB/s 是硅片目标**，不是 C 模型或 QEMU 的实测承诺。
