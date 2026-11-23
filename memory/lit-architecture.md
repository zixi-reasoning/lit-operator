---
name: lit-architecture
description: LIT 总架构说明 — 计算簇(compute cluster/lane) → 128/vCPU → 128 vCPU/SoC；vCPU 内 robot group 共享 PC/group halt；第24章定理条件性 N≤δ0+1
metadata:
  type: project
---

# LIT 总架构说明（2026-11-23）

本文是总图。细节分别见 [[lit-formal-core]]、[[lit-dynamic-graph]]、[[lit-broadcast]]、[[lit-ooo-fsm]]、[[lit-project-state]]、[[lit-vm-roadmap]]；数学原文见 `docs/en|cn/architecture.md` 与《推理王国》第24章。

## 0. 一句话

LIT 是一台**离散迭代机器**：`S=(X,F)`、`T=(S,d)`、`A(t+1)=F(A(t))`；机器把这个迭代实现为 **128-lane 的机器人小组（vCPU）**，再把 128 个这样的 vCPU 组成 **SoC**；SoC 是接入 QEMU 的硅片。收敛证书在机器外，机器只提供有限离散状态、精确加权 Hamming 距离和有序周期。

## 1. 层级

```text
SoC（硅片，接入 QEMU）
└─ 128 个 vCPU
   └─ 每 vCPU 128 个计算簇（compute cluster / lane）
      └─ 每计算簇 32 个 64 位寄存器 + 图槽 x0..x3

总计算簇数 = 128 × 128 = 16,384
```

| 层 | 名字 | 角色 |
|---|---|---|
| 最小单位 | **计算簇 / compute cluster**（微架构本名 lane） | 一个 32×64 位寄存器组 + 图槽；vCPU 里的"居民" |
| 组 | **vCPU** | 128 个计算簇；共享 PC/指令流；group halt；no per-cluster wait |
| 芯片 | **SoC** | 128 个 vCPU；接入 QEMU 的硅片；guest OS 看到 128 个 vCPU |

命名规则：中文 **计算簇**；英文艺名 **compute cluster**；`lane` 只作为微架构同义词。不要用 `hart/core` 混淆层级；说"128 核"时必须先问是 128 个计算簇、128 个 vCPU，还是别的。

## 2. 两层执行模型

### 2.1 SoC / vCPU 层：现代 CPU 的修养

- 128 个 vCPU 是**独立调度单位**；guest OS 看到 128 个 CPU。
- 每个 vCPU 有自己的 PC、内存上下文、异常/中断入口，可以独立 early halt/wait；这是这一层的正常工程模型。
- QEMU 的 128 vCPUs 对应 SoC 的 128 个 vCPU；不是 128 个计算簇。

### 2.2 vCPU 内部：机器人小组

- 128 个计算簇共享 vCPU 的 **PC/指令流**；同一拍收同一条指令、同时跑。
- 组级 halt：最后一拍 128 个计算簇同时全停，状态整齐；没有 per-cluster PC/early halt/wait/收尾。
- 前 N 步瞬态，最后一拍全局原子停机；`δ_N=0` 是精确不动点。
- `lane`/计算簇不是独立 vCPU：它没有自己的 PC/调度/异常上下文，只有寄存器、flags/mask、图槽。

## 3. LIT 定理层（与机器层分开）

形式核心：

```text
S = (X, F)
X = V_{L=32},  F = f_{L=32}
T = (S, d)
A(t+1) = F(A(t))
```

`L=32` 是**有限符号描述长度**（名字长度），推荐 32、可配置；**不是状态个数，也不是寄存器数**。原文的 `X_L=A_L^D`、`D={0,1}^L`，状态是一张表；`d_w(f,g)=Σ_{x∈D} w_x·1[f(x)≠g(x)]`。

§5.2 的条件性定理：

```text
X 有限，T:X→X，a_{n+1}=T(a_n)
δ_n = d(a_n, a_{n+1}) 取整数值，0 <= q < 1
若 δ_{n+1} <= q^n · δ_n (n >= 0)
则存在 N <= δ0 + 1：δ_N = 0
δ_N = 0 就是 a_N = a_{N+1} = ...，从此不动
```

- 证明：δ 非增；δ_n>0 时严格下降；距离只取有限多个整数值；良序性取最小 N；不取极限；最终常驻故 Cauchy；完备性确认极限。Banach 不能直接用（压缩只对相邻两步成立）。
- 单位权重全表上界：`N <= |D|+1 = 2^L+1`（L=2→5，L=3→9）；这是**信息/枚举上界，不是时间上界**。
- **尾巴一步**：一般瞬态 N≤δ0+1；`δ_N=0` 后一步确认不再动；没有格子/居民拖尾；不是近道。
- **一步坍塌**是 `δ1=0` 的特例（整个瞬态一步）；一般定理不是一步收敛。
- **NP 边界**：靠 Cook/Karp 把 NP 归到 SAT/3-SAT；3-SAT 在难侧、2-SAT 在 P 侧，共享同一空间/距离/迭代；原文明确"这一章要教的不是 P，也不是 NP"，不证明 P=NP、不给 3-SAT 多项式/一步算法；压缩条件是定理前提。
- 机器层的 128×32×64 是工程实现；原文的 `X_L`/`D` 是更大的表。**机器要实现定理，必须给出从 128×32×64 到 `X_L`/`D` 的精确编码；当前代码没有这个映射。** 不能把 128 槽 `distance_hamming` 冒充原文 `d_w`。

## 4. 图与加权 Hamming

每个计算簇的 `x0..x3` 是图：

```text
x0 V   x1 src   x2 gain   x3 weight
V_next[i] = oldV[src[i]] * gain[i]
```

- 每槽恰好一条入边；没有求和/combine/XOR/product；`src` 低 7 位掩码。
- 重连必须自动：普通 A64 写 `x1/x2`，下一周期生效；没有模式位/MMIO 图页/宿主 commit。
- 图提交是全局的：一个 vCPU 的 128 个计算簇同一步提交；`d` 覆盖全部 128 个计算簇。
- 坍塌型 F（gain 0 或全读同一源）让 128 个计算簇**一步**进入同一状态；下一步 `d=0`。
- 最后一拍组级 halt：128 个计算簇同停；没有 unfinished/partial 可见窗口；不加等待逻辑。
- 加权 Hamming 是精确测量；`d=0` 是固定点；具体 F 的收敛证书在机器外。

## 5. QEMU / SoC

- SoC 是接入 QEMU 的**硅片**；QEMU 是宿主/模拟器，不是另一个 CPU 模型。
- 目标：QEMU 机器 `lit-soc` 建模 SoC；128 个 QEMU vCPU 对应 SoC 的 128 个 vCPU；每个 vCPU 内部 128 个计算簇共享 PC/指令流；guest OS 看到 128 个 vCPU，看不到计算簇。
- 纯 VirtIO：blk/net/input/gpu/serial/rng/vsock/9p；不实现 e1000/NVMe/AHCI/VGA/QXL/USB HID 等厂商设备；M2 先 virtio-mmio + DT，只有 UEFI/ACPI 强制时才加 PCIe + virtio-pci。
- 当前 QEMU 已适配 M0c：128 个 QEMU vCPU 一一映射到 128 个 `M`，每个 QEMU vCPU 内部跑一个 128-lane 组；QEMU 自有 8 GiB 固定 UMA（M0.4）。
- M4 = 硬件/系统超市：纯 VirtIO profile + Ubuntu 镜像 + Fedora/LIT 启动菜单 + vsock/9p 大脑通道；一次性接入，不引入新设备协议。

### 5.1 固定 UMA（2026-11-23 决定）

- **8 GiB 是一颗内存 die**（市面热门颗粒）；SoC 可叠 N 颗，容量 N×8 GiB。当前构建固定 1 颗，所以 RAM 结束在 MMIO 窗口 8 GiB；N>1 必须把 MMIO 窗口随最大 die 数上移。
- **LIT SoC 时钟 5.0 GHz**（低于宿主 APU 实测 max 5.158 GHz，留约 3% 余量，不抢 turbo）；**带宽 2^7 = 128 B/cycle → 640 GB/s**。Apple 当前：M3 Ultra 819.2 GB/s、M2 Ultra 800、M5 Max 614、M4 Max 546；640 GB/s 是 Apple-class。
- **2^8 = 256 B/cycle → 1,280 GB/s** 是 M3 Ultra 的 1.56×，标 future/aspirational，不是 Apple-current。
- 带宽是硬件 spec，不是 C/QEMU 功能模型的自动保证；没有 DIMM、没有可变 `-m`，QEMU/VirtIO 共用同一块统一内存。

## 6. 当前实现状态（不糊弄）

- **M0 全过（2026-11-23）**：M0.1 64 位地址 + 8 GiB attach；M0.2 `LitSoc` 外部 RAM；M0.3 MMIO 移到 `0x2_0000_0000`；M0a 单 vCPU 128-lane 组；M0b 128 M/128 vCPU SoC（16,384 lane，128 字启停页）；M0c QEMU 128 vCPU ↔ 128 M；M0.4 QEMU 自有 8 GiB 固定 UMA。`group_check` 3530/0，`vm_check` 2437/0，`pillars_check` 1043/0，`soc_ram_probe` 198/0，`irq_check` 82/0，`timer_check` 29/0，`gic_check` 43/0，`timer_gic_check` 12/0，`virtio_check` 194/0，`virtio_mq_check` 88/0，`atomic_check` 72/0，`excl_check` 17/0；Linux 层 `el0_check` 11/0、`mmu_check` 26/0、`linux_mode_check` 15/0、`linux_compat_check` 8/0、`psci_check` 6/0、`uart16550_check` 32/0、`gic_linux_check` 24/0、`gicv3_check` 45/0、`fpsimd_check` 80/0。QEMU VirtIO/DTB/Image 路径已通。`sizeof(M)=127,800`，`sizeof(LitSoc)=17,486,000`，syscon version 7。
- **M0.4 已完成（2026-11-23）**：QEMU machine 创建 128 QEMU vCPU，绑定 QEMU 自有 8 GiB RAM 到 `LitSoc`，`-m` 固定 8 GiB；`hello` 55 B/status 13、`broadcast` 85 B/status 13、`allharts` 57 B/status 13。
- **已实现（2026-11-24）**：GICv3 distributor/redistributor/ICC、FP/SIMD 兼容子集（标量 S/D、Q/D/S、向量整数、BF16）、virtio 四队列/间接描述符/feature negotiation、EL0/MMU、PSCI、DTB 生成、16550、架构定时器、WFE/SEV、per-vCPU banked GICv2、`CAS`/`LL-SC`、QEMU VirtIO 转发。**未实现**：完整 AdvSIMD、更广的 virtio 设备族、原版 Linux 启动验证。
- **M0a 已实现（2026-11-23，工作树，未提交）**：`M` = 一个 vCPU = 128 lane 机器人小组。`M` 有一个共享 `pc`、一个组 `halted`、一个 `done`、`uint32_t id`；每 lane 有 `x[32]`、32 个 128 位 SIMD&FP 寄存器、`sp`、`nzcv`、`daif`、`spsr`、`lane_id`（TPIDRRO_EL0）；`vbar/elr/esr/far` 是 vCPU 标量；`LitCycle` 周期快照嵌在 M 内。组发射：一次取 PC/取指/解码，128 lane 顺序执行；`B.cond/CBZ/CBNZ` 要求全 lane 一致，`BR/BLR/RET` 要求目标一致，混合即 EC `0x00` 控制分叉（ELR=分支字）；数据中止取最低故障 lane，FAR/ESR 描述该 lane。`m_vcpu_reset/start/stop/running`、`m_set/get_vcpu_id`、`m_cycle_step(M*)`。`sizeof(M)=127,800`，`sizeof(LitSoc)=17,486,000`；`group_check` 3530/0 `M0a status: MET`，`vm_check` 2437/0，`pillars_check` 1043/0，`soc_ram_probe` 198/0。`lit_ooo` 退出 M 周期，保留为独立二级模块，`ooo_check` 不变。QEMU 128 vCPU 已映射为 128 个 M；`hello`/`broadcast`/`allharts` 在 native 和 QEMU 都通过。guest ABI 已用 `TPIDRRO_EL0` lane id、per-lane `lit_graph_v[LIT_N]`、lane-0 UART 和 per-vCPU stack 重基。
- **当前 SoC 是 128 M**：`LIT_SOC_VCPUS=128`，syscon HARTS=128，128 个启停字全活；`LitSoc` 含 128 个 M。
- **A 已确认（用户 2026-11-23）**：`M` = 一个 vCPU 的 128 计算簇；`LitSoc` 的 `M cpu` 是 vCPU 状态，RAM/UART/timer/hart_entry 是板级；SoC = 128 个 `M`/vCPU；QEMU 128 vCPUs = 128 个 `M`/vCPU（每个 QEMU vCPU 内部执行 128-lane 组），不是 128 个 lane。当前 `LitSoc` 是单 vCPU 板模板；扩成 SoC 只需把 `M cpu` 变成 128 个 `M`/数组，RAM/设备代码复用。`hart_entry[128]` 语义改为每 vCPU 一个入口（lane 不单独启停）；`M.pc[128]`/`halted[128]` 的 per-lane 现代 CPU 语义改为 vCPU 级 shared PC/group halt。B 不成立。
- **branch 语义（M0a 已定）**：shared PC 下采用组级 uniform branch——`B.cond/CBZ/CBNZ` 全 lane 一致才走，`BR/BLR/RET` 要求全 lane 目标一致，混合即 EC `0x00` 控制分叉。lane mask/predication 和 per-lane 分支/PC 不在 M0a，属于现代 CPU 模型，不是机器人小组。

## 7. 产品主线（方向，不是已实现）

- 宿主：AMD APU R9（当前 host 24 logical CPUs，实测 max 5.158 GHz）；推荐 SoC：LIT 时钟 5.0 GHz、8 GB RAM/128 GB 存储；纯 VirtIO；Ubuntu Core；Fedora/LIT 宿主启动菜单。
- LIT SoC 5.0 GHz 低于宿主 max 5.158 GHz，留约 3% 余量，不和 APU 抢 turbo；5.0 与带宽都是硬件 spec，不是 LIT 模型常量，也不是 guest 性能承诺。
- 路线：M0 内存基础 → M1 中断/GIC/timer → M2 纯 VirtIO → M3 EL0/MMU/atomics/FP-SIMD/PSCI/boot protocol → M4 硬件/系统超市；Linux/Ubuntu Core 最后。
- 当前树没有验证原版 Linux 启动；CPU 已有 EL0/EL1、4 KiB MMU、GICv2/GICv3、timer、atomics、PSCI、DTB、16550、Linux 寄存器模式、QEMU VirtIO 转发和 FP/SIMD/BF16 兼容子集。仍缺完整 AdvSIMD 与更广的 virtio 设备族；Ubuntu Core/Fedora 安装流程和固件/引导菜单不在本库。

## 8. 禁止回退 / 诚实边界

- 不重新引入独立的 V/F 状态层、第二个时钟、手写重连端口、图 MMIO 页或模式位。
- 不把 128 个计算簇写成 128 个 vCPU；不把 vCPU 内部 robot group 写成现代 CPU 的 per-hart early halt/wait；不把 SoC 层 vCPU 调度写成 lane 调度。
- 不声称第24章证明了 P=NP、3-SAT 多项式解或一般一步坍塌；一步坍塌只是 δ1=0 特例，尾巴一步是定理性质。
- 不把 `L=32` 当成 32 个寄存器或 128 核；`L` 是名字长度。
- 不把 128 槽 `distance_hamming` 冒充原文 `D` 上的 `d_w`；机器到 `X_L` 的编码是待解问题。
- 本仓库保持 C-only；RTL/HDL、Verilog、test bench、Makefile、FPGA 工具链不回退。QEMU 是宿主/硅片接入，不是 lane 外设。
- `docs/en` 与 `docs/cn` 必须同步；改层级/数字/计数就同步更新本文、`CLAUDE.md`、README 和 memory 索引。

## 9. 待确认清单

1. A 已确认：`M` 是一个 vCPU 的 128 计算簇；SoC = 128 个 `M`/vCPU；QEMU 128 vCPUs = 128 个 `M`/vCPU，lane 在 vCPU 内部。
2. 已解决（M0a）：shared PC 下采用组级 uniform branch，混合谓词/目标即 EC `0x00` 控制分叉；lane mask/predication 不在 M0a。
3. 图是 per-vCPU（每 vCPU 128 槽）还是 SoC 级（16,384 槽/聚合）？
4. QEMU 的 128 vCPUs 映射为 SoC 的 128 个 `M`/vCPU，每个 vCPU 内部 128 计算簇；QEMU vCPU count/接口不变，helper/barrier 复用到 128 个 vCPU 组。
5. 已解决（M0a）：图提交仍是全局 128 槽、坍塌 F 一步、组停机；OoO 退出 M 周期，保留为独立二级模块。分支采用组级 uniform，混合即 EC `0x00` 分叉；lane mask/predication 不在 M0a。
6. 固定 UMA 已定：8 GiB/2^7（Apple-class）；2^8 是 aspirational；die 数 N 可扩，N>1 时 MMIO 窗口随最大 die 数上移。

相关：[[lit-formal-core]]、[[lit-dynamic-graph]]、[[lit-broadcast]]、[[lit-ooo-fsm]]、[[lit-project-state]]、[[lit-vm-roadmap]]。
