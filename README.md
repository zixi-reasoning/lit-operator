# LIT

**简体中文** | [English docs](docs/en/)

> **把 `A(t+1) = F(A(t))` 做成一颗 SoC。**
>
> 128 个计算簇组成一个 vCPU，128 个 vCPU 组成一颗 SoC。
> 图不在内存里，也不在 MMIO 里——它在每个 lane 的寄存器堆里。

```text
S = (X, F),   T = (S, d),   A(t+1) = F(A(t))
```

一句话：**LIT 是一颗离散迭代 SoC**。它的一个周期就是一次 `F`；它的并行 lane 是同一次迭代里的坐标，不是 128 个各跑各的程序。

---

## SoC 名片

| 项目 | 数值 |
|---|---|
| 一个 vCPU（`M`） | 128 个计算簇（lanes），共享一个 PC 和一条指令流 |
| 一颗 SoC（`LitSoc`） | 128 个 `M`，共 **16,384 条 lane** |
| 地址空间 | 64 位，8 GiB 固定 UMA，MMIO 在 `0x2_0000_0000` |
| 中断 | GICv2（按 vCPU bank）+ GICv3（distributor / redistributor / ICC） |
| 设备 | 纯 VirtIO；QEMU 提供 block / net / input，LIT 不造第二套设备模型 |
| 指令集 | AArch64 子集 + 虚机所需平台层 + FP/SIMD/BF16 兼容子集 |
| 实现 | 纯 C11 静态库；无 `malloc`、无宿主 I/O、无数学库 |
| 尺寸 | `sizeof(M) = 127,800` B；`sizeof(LitSoc) = 17,486,000` B（约 16.7 MiB） |
| 启动 | 裸机 `lit_soc_*` runner，或 QEMU `lit-softmmu` / `lit-soc` |

---

## 它长什么样

一颗 LIT SoC 由 128 个 vCPU（`M`）组成。每个 vCPU 里是 128 个计算簇（lane）；同一个 vCPU 的 128 个 lane 共享一个 PC、一条指令流和一个组停机位，每个 lane 有自己的 `x0..x30`、SP、NZCV、DAIF、SPSR 和 SIMD&FP 寄存器。SoC 层再提供 8 GiB 统一内存、GICv2/GICv3、架构定时器、16550 和 virtio-mmio。QEMU 只是最外层宿主：128 个 QEMU vCPU 一一映射到 128 个 `M`。

**不是 128 个核。** 是 128 个 vCPU；每个 vCPU 里还有 128 个计算簇，合起来 16,384 条 lane。

---

## 图就在寄存器堆里

Lane `i` 的 `x0..x3` 就是图槽 `i`：

```text
x0   V[i]        势能
x1   src[i]      源槽
x2   gain[i]     映射增益
x3   weight[i]   加权汉明权重
```

每个周期：

```text
V_next[i] = oldV[src[i]] * gain[i]
```

所有读取都来自旧的 `V` 快照，所以跨槽读取与 lane 更新顺序无关。`d` 是 128 个槽上的加权汉明距离；没有求和、没有 combine rule、没有 XOR、没有 product mode。

`x4..x30` 是普通 A64 暂存寄存器。`m_step()` 就是一个统一周期：

1. 取一条共享指令；
2. 128 个 lane 一起执行；
3. 一次性提交 128 个槽的图转移；
4. 累积加权汉明距离。

### 重连是自动的

在普通 A64 代码里写 `x1` / `x2`，下一个周期图就换边：

- 没有 enable 位；
- 没有模式开关；
- 没有图 MMIO 页；
- 没有 host “commit” 调用。

### 三个每周期主张

| 主张 | 机器行为 |
|---|---|
| **广播** | 128 个 lane 每周期执行同一条指令，one PC, one stream |
| **动态图** | 写 `x1`/`x2`，下一周期自动重连；不需要任何控制寄存器 |
| **加权汉明** | 每个提交周期对 128 个槽计算 `d`，collapse 型 `F` 一步到底 |

乱序执行是二级模块 `lit_ooo`，不在 `M` 周期里，也不是第四个架构主张。

---

## 兼容性不是 PPT

Linux 需要的平台层已经落地并门禁：

| 层 | 已实现 |
|---|---|
| 特权级 | EL0 / EL1、SVC、ERET、lower-EL 向量、DAIF/SPSel |
| 内存 | 4 KiB stage-1 MMU：`TTBR0/TTBR1`、`TCR`、`MAIR`、`SCTLR.M`、翻译/权限/UXN 故障 |
| 中断 | IRQ/FIQ、WFI/WFE/SEV、架构通用定时器、GICv2、GICv3 + ICC 系统寄存器 |
| 原子 | LSE `LDADD` 家族、`SWP`、`CAS`、`LDXR/STXR`（8/16/32/64 位） |
| 启动 | PSCI over SMC/HVC、`VERSION`、`CPU_ON`、`AFFINITY_INFO`、`SYSTEM_OFF/RESET` |
| 控制台 | 原生 UART + Linux 8250/16550 页 |
| 设备 | virtio-mmio v2 virtio-blk：4 个 split queue、间接描述符、feature negotiation |
| 设备树 | 128 个 CPU 节点、PSCI、GICv3、timer、16550、8 个 virtio-mmio |
| Linux ABI | `x0..x3` 在 Linux 模式退回普通寄存器，图搬进每 M 的影子槽位 |
| 浮点 | FP/SIMD 兼容子集：标量 S/D、Q/D/S 访问、向量整数、BF16 |

BF16 不是“顺便提一句”的字段，而是完整的一套非 SVE 兼容子集：

```text
BFCVT · BFCVTN / BFCVTN2 · BFDOT（向量 + 按元素）
BFMLALB / BFMLALT（向量 + 按元素） · BFMMLA
```

`ID_AA64PFR0_EL1` 公开 FP/AdvSIMD，`ID_AA64ISAR1_EL1` 的 BF16 字段公开 FEAT_BF16。Linux 不需要为 LIT 改一行代码：它看到的是一颗有 FP、有 BF16、有 GICv3、有 PSCI、有 VirtIO 的 arm64 SoC。

---

## 门禁：7,992 项断言，全部 0 failures

| 层 | 门禁 | 断言 |
|---|---|---:|
| 机器人小组 | `group_check` | 3,530 |
| SoC / vCPU API | `vm_check` | 2,437 |
| 三个架构主张 | `pillars_check` | 1,043 |
| 外部 RAM / 地址 | `soc_ram_probe` | 198 |
| IRQ / FIQ / WFI | `irq_check` | 82 |
| 架构定时器 | `timer_check` | 29 |
| GICv2 bank | `gic_check` | 43 |
| timer → GIC → ERET | `timer_gic_check` | 12 |
| virtio-blk | `virtio_check` | 194 |
| VirtIO 多队列/间接描述符 | `virtio_mq_check` | 88 |
| LSE 原子 | `atomic_check` | 72 |
| CAS / LL-SC | `excl_check` | 17 |
| EL0 / EL1 | `el0_check` | 11 |
| 4 KiB MMU | `mmu_check` | 26 |
| Linux 寄存器 ABI | `linux_mode_check` | 15 |
| Linux RAZ/WI + DAIF/SPSel | `linux_compat_check` | 8 |
| PSCI | `psci_check` | 6 |
| 16550 | `uart16550_check` | 32 |
| GICv2 Linux 寄存器面 | `gic_linux_check` | 24 |
| GICv3 DIST/REDIST/ICC | `gicv3_check` | 45 |
| FP/SIMD + BF16 | `fpsimd_check` | 80 |

加总：**7,992 项断言，0 failures**。

---

## 跑一把

```sh
./sw/build.sh

cc -std=c11 -Wall -Wextra -Werror -O2 -Iinclude \
   tools/pillars_check.c lib/liblit.a -o /tmp/pillars_check
/tmp/pillars_check
```

输出：

```text
pillars: all lanes     128/128 executed the shared ADD
pillars: per-lane src  one ADD reconnected all 128 edges
pillars: collapse     128 slots in one step, d = 127
pillars: three claims on one robot group, 1043 checks, 0 failures
```

QEMU：

```sh
qemu/build/qemu-system-lit \
    -M lit-soc -smp 128 \
    -kernel build/guest/hello.elf \
    -display none -serial stdio
```

```text
elf guest: boot
hart 1: online
graph: v 1 -> 0
elf: ok
```

`hello` / `broadcast` / `allharts` 都是 status 13（`0x600D` 的低字节），`virtio_probe` 读到 VirtIO magic。`-kernel` 也接受 raw arm64 Linux `Image`，机器生成 DTB、加载 `-initrd`、把 DTB 放进 `x0`。

---

## 诚实的边界

- **原版 Linux 启动尚未在本仓库验证。** 平台层已门禁；产品 Linux 测试走定制镜像，直接在目标硬件上跑。
- **不声称完整 AdvSIMD。** FP/SIMD 是兼容子集；BF16 是完整的非 SVE 子集。
- **不重新引入 RTL/HDL。** 这个仓库保持纯 C11；QEMU 是宿主/硅片接入，不是 lane 外设。
- **不是外设。** LIT 以 SoC 的形式接入 QEMU（machine + 128 个 vCPU），不是 PCI/MMIO “智能外设”。
- **不用分配器。** `M` 和 `LitSoc` 都必须放在 static/global；库不做宿主 I/O。

---

## 文档地图

| 入口 | 内容 |
|---|---|
| [`docs/cn/architecture.md`](docs/cn/architecture.md) | 算法收敛理由与机器结构 |
| [`docs/cn/isa.md`](docs/cn/isa.md) | 已实现的 A64 指令、异常、FP/SIMD/BF16 |
| [`docs/cn/vm.md`](docs/cn/vm.md) | VM/SoC 契约、设备、门禁 |
| [`docs/cn/qemu.md`](docs/cn/qemu.md) | QEMU SoC machine、128 vCPU、DTB/Image |
| [`docs/en/`](docs/en/) | 英文镜像文档 |
| [`memory/`](memory/) | 开发记忆、决策与路线 |
| [`qemu/LIT.md`](qemu/LIT.md) | QEMU 构建与验收命令 |

---

> **LIT 不是“把神经网络塞进 FPGA”。**
>
> 它是一颗真正的 SoC：128 个 vCPU 共享 RAM、中断、16550 和 VirtIO；
> 每个 vCPU 有自己的 PC、异常、MMU 和 Linux ABI。
> 只是它每个周期都在做那件被现代 CPU 忘掉的事——**迭代**。
