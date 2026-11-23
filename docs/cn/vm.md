# LIT VM 与 SoC

[English](../en/vm.md)

**状态：裸机 VM 已经存在，并且能跑编译好的 C。** `src/lit.c` 是 CPU，
`src/lit_soc.c` 是包在它外面的板子。ELF64 或原始镜像装进 RAM，
hart 0 启动，hart 通过 MMIO 启停，UART 提供控制台，写退出口带着退出码
结束运行。`guest/` 能为这块板编译裸机 C。给 VMM 用的 CPU 契约已经实现，
包括每 hart 复位/启停和可拆分的机器周期。QEMU 集成已经作为 `qemu/` 嵌套
目录放进本仓库：QEMU 10.0.2 源码树把机器注册成 CPU target，已经能用 128 个
vCPU 启动 `hello.elf` 和 `broadcast.elf`（Q2）。LIT 库本身仍然是纯 C；
仓库里没有 Linux 代码。移植把这台机器注册成 CPU target，而不是设备：见
`qemu.md`。

## 1. 目标与顺序

长期顺序是定死的：

1. **先裸机** —— 内存、异常、启动、控制台（已完成）；
2. **再接虚拟机** —— QEMU 或其他 VM 栈；
3. **Linux 排最后**，而且可选。

连一个程序都启动不了的机器，不值得接进 QEMU。裸机机器本身就是 CPU；
QEMU 集成只是它的第二个宿主。

## 2. 现状盘点

| 部分 | 状态 |
|---|---|
| 128 个 hart，各有 `x0..x30`、SP、NZCV、PC、停机位 | 有 |
| 官方 A64 整数子集（见 `isa.md`） | 有 |
| 平坦外挂 RAM，小端，非对齐访问按字节精确 | 有 |
| load/store：偏移、非缩放、前/后变址、成对、字面量、有符号 | 有 |
| EL1 同步异常和 `ERET` | 有 |
| 从 RAM 取指的冯诺依曼结构，16 KiB 窗口 | 有 |
| 图在 `x0..x3`，每个 `m_step` 一次转移 | 有 |
| 每步加权 Hamming 距离 | 有 |
| UART、周期定时器、hart 启停、退出口、syscon | 有 |
| ELF64 `PT_LOAD` 镜像加载器，清 `.bss` | 有 |
| 裸机 C 客户机 SDK、crt0、链接脚本、构建检查 | 有 |
| 静态 `M`/`LitSoc`，无分配器，无宿主 I/O | 有 |
| 每 hart 复位/启停和拆分周期 API | 有 |
| 中断、MMU、原子指令/LSE、FP/SIMD、PSCI | 没有 |
| QEMU CPU target 和 machine | Q2 已在仓库内 `qemu/` 树完成 |

## 3. 架构决定

### 3.1 冯诺依曼，不是哈佛

数据和指令共用同一个地址空间。挂上 RAM 后，PC 是真实地址，取指直接读
RAM。`prog[4096]` 只是 16 KiB 的取指窗口；只要 PC 离开当前 16 KiB 对齐块，
CPU 就从 RAM 重新填满它：

```text
运行：PC = 0x0003_4F0C
      窗口基址 = PC & ~0x3FFF = 0x0003_4000
      从 RAM 装入 [0x0003_4000, 0x0003_8000)
```

写进当前窗口的 store 会把有效位清掉，所以下一次取指就能看到新字节。
自修改代码和加载器补丁都按普通的一拍可见性工作。机器层面没有只读代码段：
软件真的要往窗口里写，写就会成功，取指也就会看见。

不挂 RAM 时保留旧行为：PC 直接索引 `prog[]`，没有数据内存。这样旧的图实验
仍然可以复现。

### 3.2 图是 CPU 特性，不是设备

没有 `m_vm_enable`，没有模式开关，没有图的 MMIO 页面，也没有运行时宿主的
“重连”调用。（`m_graph_set_edge` 和 `m_graph_init` 只是宿主装载初始拓扑的
辅助接口，例如 `lit_soc_boot` 内部会用到；运行中的客户程序永远不需要它们。）
`x0..x3` 在所有模式下都留给图：

```text
x0 V    x1 src    x2 gain    x3 weight
```

图转移每个机器周期都跑。软件用普通 A64 指令写 `x1`/`x2` 就是重连；
下一拍就读到新规则。图的提交永远拥有 `x0`。

这是故意的。把重连做成一个手动 MMIO 页面，等于把机器的定义性特性降级成
可选外设，也把“每拍自动转移”这个 LIT CPU 的灵魂拿掉了。代价是 `x0..x3`
不能拿来做编译器的 scratch 寄存器。裸机 A64 编译器可以显式避开：

```sh
aarch64-elf-gcc -ffreestanding \
      -ffixed-x0 -ffixed-x1 -ffixed-x2 -ffixed-x3 ...
```

固定寄存器是必要的，但不充分：AAPCS 仍然会把参数放进 `x0..x3`，把返回值
放进 `x0`。所以客户机 ABI 只允许 `void f(void)` 形式的跨函数调用，数据走
全局变量，带参数的辅助函数一律 `static inline`。`guest/graph.S` 是唯一
允许提到 `x0..x3` 的已编译客户机代码；`guest/build.sh` 会反汇编其他每个
目标文件来强制执行这条规则。

手写 A64 仍然可以用 `x1`/`x2` 编 F，也可以读它们来检查图。寄存器 0 实际
上只读：每拍结束时提交会覆盖它。

SoC 启动时装入恒等映射（`src=i`、`gain=1`、`weight=1`）并令 `V[0] = 1`，
所以经典的单热态在软件启动期间一直保留。没有谁强迫软件碰图；它自己转。

### 3.3 异常：只有 EL1，只有同步

没有中断，没有 EL0，没有 MMU，没有特权切换。`SVC`、`BRK`、未定义字、
数据中止、取指中止都通过 `VBAR_EL1 + 0x200` 进入 EL1。`ERET` 返回。
`VBAR_EL1 == 0` 表示没有处理器；核直接停机（旧契约）。

完整的 syndrome 布局见 `isa.md`。关键状态码：未映射或被总线拒绝的地址是
翻译故障 `0x05`，对齐是 `0x21`，ISS 位 `0x40` 表示写。

### 3.4 静态状态，不做 I/O

`M` 是 55,744 字节，`LitSoc` 是 1,170,664 字节。两个都必须放在 static/global。
库不调用 `malloc`，不打印，也不读宿主的 stdin。控制台由宿主通过 SoC 里的
两个字节环搬运。

## 4. SoC 地址映射与 ABI

| 范围 | 用途 |
|---|---|
| `0x0000_0000`–`0x000F_FFFF` | 1 MiB 平坦 RAM（镜像、数据、栈） |
| `0x4000_0000`–`0x4000_0FFF` | UART |
| `0x4000_1000`–`0x4000_1FFF` | 周期定时器 |
| `0x4000_2000`–`0x4000_2FFF` | hart 启停寄存器 |
| `0x4000_3000`–`0x4000_3FFF` | 退出（poweroff） |
| `0x4000_4000`–`0x4000_4FFF` | syscon（只读） |

每个设备恰好占一个 `LIT_SOC_DEVICE_WINDOW`（4 KiB）页，宿主板级模型可以按行
各映射一个 region。

启动策略（`lit_soc_boot`）：

- CPU 冷复位；RAM 内容保留；
- hart 0 从 `entry` 开始跑，hart `1..127` 停着；
- `sp[h] = 1 MiB - h * 2048`，每个 hart 有自己的 2 KiB 栈；
- RAM 顶上 256 KiB 是栈区，镜像必须结束在 `LIT_SOC_IMAGE_LIMIT = 0xC0000`
  或以下；
- 恒等单热图、设备状态、退出码、定时器都复位。

hart 编号是 `MPIDR_EL1 = 0x40000000 | hart`。hart 0 通过往其他 hart 的启动
寄存器写非零入口 PC 来唤醒它们；写零停止。

`lit_soc_load_elf` 接受 ELF64 小端 AArch64 `ET_EXEC` 文件。它先检查文件头、
程序头表和每个 `PT_LOAD` 段，全部合法后才写 RAM；每段都必须结束在
`LIT_SOC_IMAGE_LIMIT` 以下。它把 `p_memsz` 字节清零、复制 `p_filesz` 字节，
所以 `.bss` 不占文件空间，然后返回 `e_entry`，但不启动机器。`PT_GNU_STACK`
这类非 `PT_LOAD` 头会被忽略。被拒绝的镜像不会改动 RAM。

仓库不提供 C 库。`guest/` 提供编译好的客户机需要的东西：`lit_guest.h`
（MMIO、定时器、hart、退出口、图访问）、`crt0.S`、`graph.S`、`linker.ld`、
`hello.c` 和 `build.sh`。没有堆，数据放静态存储。客户机 C ABI 是 3.2 节
描述的受限形式，不是 AAPCS。

没有受保护的内核边界：客户机拥有整台机器。

## 5. 设备

### 5.1 UART，`0x4000_0000`

| 偏移 | 名称 | 含义 |
|---|---|---|
| `+0x00` | RBR / THR | 读：收字节；写：发字节（按字节访问） |
| `+0x04` | LSR | bit 0 发送就绪，bit 1 接收就绪，bit 2 发送溢出，bit 3 发送空 |
| `+0x08` | CR | 写 bit 0 清接收，bit 1 清溢出 |

发送永不阻塞。64 KiB 发送环满时字节被丢弃并置溢出位，这就是真 UART 在
软件不看状态时的行为。接收环有 256 字节。宿主负责排空和填充这两个环；
UART 本身只负责在环之间搬字节。

### 5.2 周期定时器，`0x4000_1000`

| 偏移 | 名称 | 含义 |
|---|---|---|
| `+0x00` | TIME | 64 位 tick 计数；也可按两个 32 位半字读 |
| `+0x08` | HZ | 名义每秒 tick 数（`1_000_000`） |
| `+0x0C` | STEP | 每个机器周期加的 tick 数，可写 |

`lit_soc_run` 每执行一拍就加 `STEP` 个 tick。把 `STEP` 写零就冻结时间，
CPU 仍然继续跑。定时器还没接到中断控制器；今天只能轮询。

### 5.3 hart 启停，`0x4000_2000`

128 个连续的 32 位字，hart `h` 在 `+4*h`。写非零值设置该 hart 的 PC 并
唤醒它；写零停止。读回入口字。hart 不能有效地启动自己：它写进 PC 的
值会被同一拍的提交覆盖。

### 5.4 退出，`0x4000_3000`

32 位写会停掉所有 hart，并让 `lit_soc_run` 以 `LIT_SOC_RUN_EXITED` 结束。
写入值成为退出码。退出之后唤醒 hart 会被忽略，直到宿主重新冷启动。

### 5.5 syscon，`0x4000_4000`

| 偏移 | 值 |
|---|---|
| `+0x00` | magic `0x4C495431`（`LIT1`） |
| `+0x04` | hart 数，128 |
| `+0x08` | RAM 大小，1 MiB |
| `+0x0C` | 版本，2 |
| `+0x10` | 镜像上限，`0xC0000` |
| `+0x14` | 定时器 HZ |

只读；未知偏移会被总线拒绝。

## 6. 宿主 API

```c
#include "lit_soc.h"

static LitSoc soc;

lit_soc_init(&soc);                       /* 清设备，从 0 启动 */
lit_soc_load_words(&soc, addr, words, n); /* 把镜像字写进 RAM */
lit_soc_boot(&soc, entry);                /* CPU 冷启动，RAM 保留 */

int why = lit_soc_run(&soc, max_steps);   /* EXITED、HALTED 或 LIMIT */
```

编译好的镜像改用 ELF 加载器；它不负责启动，所以仍然要显式调用
`lit_soc_boot`：

```c
uint32_t entry;
if (!lit_soc_load_elf(&soc, image, size, &entry))
    /* 格式错误或超出范围 */;
lit_soc_boot(&soc, entry);
```

其他宿主调用：`lit_soc_load` 装字节镜像、`lit_soc_load_elf`、
`lit_soc_console_available`、
`lit_soc_console_read`、`lit_soc_console_inject`、`lit_soc_uart_tx_overflow`、
`lit_soc_ticks`、`lit_soc_powered_off`、`lit_soc_exit_code`、
`lit_soc_start_hart`、`lit_soc_stop_hart`、`lit_soc_hart_entry`、
`lit_soc_hart_pc`、`lit_soc_hart_running`。宿主若自行调度 hart，就用
`lit_soc_cycle_begin`、`lit_soc_cycle_step`、`lit_soc_cycle_commit`；计时器
在每个 commit 上走一次，与 `lit_soc_run` 完全一致。

SoC 下面的 CPU 接口在 `lit.h`：VMM 使用 `m_core_reset`、
`m_core_start`、`m_core_stop`、`m_core_running`、`m_running_count`，以及
拆分周期 `m_cycle_begin`、`m_cycle_step`、`m_cycle_commit`。SoC 的 hart
寄存器就是建立在这些调用上的。

`tools/boot_demo.c` 走完整条路。客户机镜像：

1. 打印 `hart 0: boot`；
2. 往 hart 1 的启动寄存器写 `0x800`；
3. 轮询 RAM 里的标志，直到 hart 1 写入值 `0x5442`；
4. 打印 `soc: ok`；
5. 往退出口写 `0x600D`。

hart 1 打印 `hart 1: online`，设置标志，然后停机。宿主看到的输出是：

```text
hart 0: boot
hart 1: online
soc: ok
boot_demo: exit=24589 ticks=170 ok
```

`tools/elf_demo.c` 是编译客户机这条路：用 `lit_soc_load_elf` 装载
`build/guest/hello.elf`，在 `e_entry` 冷启动 hart 0，运行机器，然后检查
控制台、退出码和最终图状态：

```text
elf guest: boot
hart 1: online
graph: v 1 -> 0
elf: ok
elf_demo: entry=0x10000 exit=24589 ticks=297 ok
```

客户机由 `guest/hello.c`、`crt0.S`、`graph.S` 组成，用 `guest/build.sh`
编译。C 代码把槽 0 重连到读取槽 1（值为 0），所以 `V[0]` 从 1 变成 0。
这次修改就是普通编译出来的 A64 在写 `x1`；没有任何图设备参与。

`tools/vm_check.c` 是架构检查：1243 项覆盖旧程序模式和 SoC，包括 16 KiB
边界上的取指窗口、自修改代码、非对齐访问、SP 写回、MMIO、128 核分叉、
SVC/ERET、中止、设备寄存器、启动策略、图初值、每 hart 复位与停机、乱序
拆分周期、SoC 拆分周期的 tick 规则，以及 ELF 加载器（段装载、`.bss` 清零、
入口提取、畸形镜像拒绝）。

## 7. “把 LIT 接进 QEMU”能是什么

技术上有三种读法，但它们不是同一种产品。

- **当设备。** QEMU 模拟另一颗客户机 CPU，那颗 CPU 通过 MMIO 驱动 128 lane
  的 LIT 外设。这条路线被拒绝作为产品方向：它把机器变成巨大号的智能
  鼠标。
- **当整台 VM。** 原生 SoC 本身已经是 CPU 和 machine，也有宿主运行器。
  QEMU Q1 分支现在是同一模型的第二个宿主。
- **当 QEMU CPU target。** 新 target、CPU class 和 LIT machine 把
  hart 注册进 QEMU。QEMU 没有树外 CPU 执行后端，所以这需要 QEMU 源码
  补丁或分支。这是选定路线，详见 `qemu.md`。Q1 只注册一个 QEMU vCPU，
  每条指令跑完整的 128 hart 周期；Q2 把 128 个 hart 都变成 QEMU vCPU。

CPU 周期是全局的：每个运行中的 hart 执行一条指令，128 个图槽一起转移。
因此 QEMU 移植需要显式的 hart 屏障（或调度器 accelerator），而不是设备。
Q1 走调度器路线：唯一的 QEMU vCPU 把周期串行化。公开 API 把同一个周期
拆成 `m_cycle_begin` / `m_cycle_step` / `m_cycle_commit`，并加上了每 hart
的 `m_core_reset` / `m_core_start` / `m_core_stop`。16 KiB 取指窗口和图
快照是静态状态，所以这些调用必须串行；要并行，先得做每 hart 独立的取指
窗口。

## 8. 路线图

| 阶段 | 工作量 | 依赖 | 结果 |
|---|---|---|---|
| 1. 裸机 CPU | 完成 | — | 内存、load/store、EL1、冯诺依曼取指 |
| 2. SoC | 完成 | 1 | RAM、UART、定时器、hart、退出、启动 |
| 3. 镜像加载与客户机 C | 完成 | 2 | ELF64 加载，裸机 C 客户机 |
| 4. QEMU CPU target | L | 3、CPU 契约已完成 | Q1/Q2 都完成；128 个 QEMU vCPU 能跑 `hello` 和 `broadcast` |
| 5. Linux | XL | 2 | SoC 上跑 128 vCPU Linux |

### 阶段 3 —— 镜像加载与裸机 C（完成）

加载器和客户机 SDK 已经有了：

- `lit_soc_load_elf` 接受 ELF64 小端 AArch64 `ET_EXEC`，写 RAM 前先检查
  所有 `PT_LOAD` 段；
- `guest/linker.ld` 把平坦镜像放在 `0x10000`，结束在 `0xC0000` 以下；
- `guest/build.sh` 用 `aarch64-elf-gcc` 编译裸机 C，固定 `x0..x3`，
  拒绝任何提到它们的编译目标文件，和 `crt0.S` 链接，生成 `hello.elf`
  和 `hello.bin`；
- 控制台和退出使用板上的 UART 与退出口；没有 hypervisor，所以不需要
  `SVC` 超调用约定；
- `tools/elf_demo.c` 装载并运行结果，`vm_check` 覆盖加载器的正反用例。

### 阶段 4 —— QEMU CPU target 与 LIT machine（Q2 完成）

把机器注册成 CPU，而不是外设。由于 QEMU 没有树外 CPU 后端，这是在 QEMU
源码分支上做。C 模型已经备好 VMM 侧契约：

- `m_core_reset`、`m_core_start`、`m_core_stop`、`m_core_running`、
  `m_running_count` 管一个 vCPU 的生命周期；
- `m_cycle_begin`、`m_cycle_step`、`m_cycle_commit` 用任意 hart 顺序给出与
  `m_step` 相同的图转移（V 和 distance）；
- 共享取指窗口和图快照的串行化规则已经写进公开文档。

QEMU 分支新增 `lit-softmmu` target、`lit-cpu` QOM class 和
`lit-soc` machine。Q1 只跑一个 vCPU，另外 127 个停着；每条被翻译的
指令执行完整的 128 hart 周期，QEMU 的 PC 跟着 hart 0。Q2 才上 128 路
锁步屏障和真正的 128 个 QEMU vCPU。RAM 映射进 QEMU 地址空间，好让翻译块
能分配、monitor 也能与模型对得上；UART 发送环由 realtime 定时器排到
chardev；MMIO 留在模型里。图仍然是 CPU 特性。完整分阶段计划、实际文件
清单和诚实的限制都在 `docs/cn/qemu.md`。PCI 或 MMIO 的 lane 加速器明确
不是这个阶段。

原生 `lit_soc_*` 运行器仍然是输出、退出码和精确 tick 数的基准。

### 阶段 5 —— Linux

这是深水区，而且可选。剩余工作包括：

- MMU：`TTBR0/TTBR1`、`TCR`、`MAIR`、`SCTLR.M`、页故障、小 TLB；
- GICv3 或 v2、带中断的通用定时器、`WFI`；
- `LDXR/STXR` 或 LSE 原子、真正的屏障、cache 维护当 NOP；
- 用户态 FP/SIMD；
- `HVC`/`SMC` 上的 PSCI、128 hart SMP 启动；
- 设备树和类似 `virt` 的映射，让原版 `Image` 能启动。

在那之前，裸机 SoC 就是这台 VM。

## 9. 不变量

- `sizeof(M) = 55,744`，`sizeof(LitSoc) = 1,170,664`；都放在 static/global。
- `m_step`、拆分周期和 `lit_soc_run` 不可重入；全进程同时只能打开一个
  周期，hart 必须串行执行。
- 拆分周期对任意 hart 顺序都必须产生与 `m_step` 完全相同的 V 和 distance。
  A64 效果（包括内存和 MMIO）按步进顺序生效。
- `m_core_reset` 清掉单个 hart 的 `x0..x3`；只复位一个 hart 的板子必须
  重新装入那个图槽。
- 任何地方都不 `malloc`；加载器用静态缓冲。
- 图每拍都转移，`x0..x3` 永远保留。没有模式位，也没有图的 MMIO 页面。
- 除 `guest/graph.S` 外，编译出的客户机目标文件不得提到 `x0..x3`；
  违反时 `guest/build.sh` 直接失败。
- ELF 加载器先检查每个 `PT_LOAD` 再写 RAM；镜像结束在
  `LIT_SOC_IMAGE_LIMIT` 或以下。
- `docs/en` 和 `docs/cn` 保持镜像；`isa.md` 列出每个新字。
- 每次改动后旧图行为和单热环检查仍然通过。
