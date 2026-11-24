# LIT 记忆：因果

> 先读这一页。这里只记“为什么这样做”和“现在做到哪”；细节在
> [设计](design.md)、[状态](status.md)、[硬件](hardware.md)、
> [历史](history.md)。

## 当前机器（2026-11-24 晚）

- **LIT SoC = `vcpu_count` 个 LIT vCPU**；**LIT vCPU = `cluster_count`
  个计算簇**；**计算簇 = 32 × 64 位寄存器槽**。
- 默认 4 vCPU × 32 簇；硅目标 128 vCPU × 32 = 4,096 簇；本机规划
  12 vCPU × 32 = 384 簇。`cluster_count` 和 `vcpu_count` 都是运行时配置，
  层里没有硬编码定长数组。
- **广播只在 vCPU 内**，跨它的计算簇；vCPU 之间不广播，只共享 UMA 和
  SoC 设备。
- **原创层**：`src/lit_original.c` + `include/lit_original.h`。共享 PC、
  组停机、V/F 图、每周期全局提交、加权汉明。`sizeof(LitOriginal)=128`，
  所有存储由宿主提供；无 `malloc`、无宿主 I/O、无商品指令表。
- **商品 ISA = x86-64**。QEMU x86 外部树在 `build/qemu-x86/`
  （v10.2.4，gitignored，不 vendor），胶水在 `vm/qemu-x86/`。
  不手写商品指令解码器。
- **UMA = 8 GiB die 颗粒**；产品基线 8 GiB，更大系统叠 N 颗。
- 本机规划：8 GiB UMA、256 GB 盘、虚拟 2.4 GHz。

## 因果链

| 因 | 决定 | 果 |
|---|---|---|
| 宿主是 x86 R9；商品指令无穷多 | 商品 ISA 用 x86-64，QEMU x86 提供 `CPUX86State`/QOM/TCG | 原创层保持 ISA-agnostic，只做三大主张 |
| 一组一 PC，计算簇只是 32 个寄存器槽 | 每 vCPU 32 个计算簇，广播硬连线 | 组停机和汉明提交天然是原子的，不需要时间锁 |
| AVX-512 = 8 × 64-bit lane；32 簇 = 4 ZMM/寄存器 | `cluster_count = 32` | 每 vCPU 寄存器文件 8 KiB，装得进 48 KiB L1d |
| 12 个物理核；SMT 兄弟留给 VMM/IO | `vcpu_count = 12`，共 384 簇 | 一个重 vCPU 占一个核，不抢 AVX-512 单元 |
| UMA 要能按固定颗粒堆叠 | 8 GiB die，N 颗 = N × 8 GiB | MMIO 放在已填充 RAM 之外，不把单 die 做成可变大小 |
| Linux 要用 r[0..3] 做普通寄存器 | Linux 模式把图搬到 `g_*` 影子槽 | 商品 ABI 不被周期提交覆写，图仍每拍推进 |
| 用户要求监督整个 vCPU | 原生和 Linux 都执行全部计算簇 | vCPU 是监督粒度，不是 lane 0 |
| 收敛证书不属于机器 | 机器只给有限状态、精确 `d`、有序周期 | 没有证明器、模式位、MMIO 页或宿主提交调用 |
| 2^8 B/cycle 是硅/虚拟峰值 | 物理 DDR5 只有 89.6 GB/s | 内存密集负载受 DRAM 限制，614.4 GB/s 不能当实测 |

## 阅读顺序

1. [设计](design.md) — `S=(X,F)`、`T=(S,d)`、图、广播、汉明、三步循环。
2. [状态](status.md) — 当前树、已观察证据、未完成项、Ubuntu VNC VM。
3. [硬件](hardware.md) — 物理机、32/12 规划、带宽诚实口径。
4. [历史](history.md) — A64/QEMU-A64/自研 JIT 的因果；为什么只剩今天这套。

## 边界

- **不是 Linux。** Linux 启动没有实现、没有观察、没有声称；由用户决定。
- APIC MMIO/IPI 组语义和 MMIO 设备组过滤已实现；剩余工作是 Linux 启动。
- 调试探针和 dev-only 测试已从产品树删除；它们产生的观察记录在
  [状态](status.md)，不把“曾经观察到”写成“现在可复现”。
- 产品只留源码和构建脚本；不 vendor QEMU，不加 RTL/HDL、测试台、demo 树。
