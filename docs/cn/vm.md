# LIT VM 与 SoC

[English](../en/vm.md)

**状态（2026-11-23）：M0 全过。** `LitSoc` 由 128 个 `M`/vCPU 组成
（16,384 个 lane）；每个 `M` 是一个 vCPU，128 个 lane 共享一个 PC 和一条
指令流，组级停机。M0b/M0c/M0.4 已实现：SoC 有 128 个 M 实例和完整 128 字
启停页；QEMU 创建 128 个 QEMU vCPU，一一映射到 128 个 M；QEMU 板绑定
QEMU 自有的 8 GiB 固定 UMA 区域（`-m` 固定为 8 GiB）。客户机 `hello.elf`、
单 vCPU/128 lane 的 `broadcast.elf`、128 vCPU 的 `allharts.elf` 在原生
runner 和 QEMU 里都通过。M1 已有 IRQ/FIQ、WFI/WFE、架构通用定时器、
每 vCPU 独立 bank 的 GICv2 CPU 接口和 SEV；M2 已有 virtio-mmio v2 的
virtio-blk（四个 split queue、间接描述符、feature negotiation、轮询、
宿主镜像）；M3 已有 LSE 原子、CAS 和 LDXR/STXR。CPU 还具备 EL0/EL1、
4 KiB stage-1 MMU、SMC/HVC 上的 PSCI、Linux 寄存器模式（图在影子槽位）、
16550 控制台页、GICv3 distributor/redistributor/ICC 模型、FP/SIMD/BF16
兼容子集、生成的设备树和 QEMU VirtIO 转发。更广的 virtio 设备族和完整
AdvSIMD 尚未实现；当前树没有验证过原版 Linux 启动。LIT 库仍然是纯 C；
仓库里没有 Linux 代码。

移植把这台机器注册成 CPU target，而不是设备：见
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
| 128 个 lane，各有 `x0..x30`、SP、NZCV、DAIF、SPSR；共享 PC/组停机 | 有 |
| 官方 A64 整数子集（见 `isa.md`） | 有 |
| 平坦外挂 RAM，小端，非对齐访问按字节精确 | 有 |
| load/store：偏移、非缩放、前/后变址、成对、字面量、有符号 | 有 |
| EL1 同步异常和 `ERET` | 有 |
| 从 RAM 取指的冯诺依曼结构，16 KiB 窗口 | 有 |
| 图在 `x0..x3`，每个 `m_step` 一次转移 | 有 |
| 每步加权 Hamming 距离 | 有 |
| UART、周期定时器、vCPU 启停、退出口、syscon | 有 |
| ELF64 `PT_LOAD` 镜像加载器，清 `.bss` | 有 |
| 裸机 C 客户机 SDK、crt0、链接脚本、构建检查 | 有 |
| 静态 `M`/`LitSoc`，无分配器，无宿主 I/O | 有 |
| vCPU 复位/启停和每 M 拆分周期 API | 有 |
| IRQ/FIQ、WFI/WFE、架构定时器、banked GICv2、LSE/CAS/LL-SC | 有（M1/M3） |
| EL0/EL1、4 KiB MMU、PSCI、DTB 生成、Linux 寄存器模式 | 有 |
| GICv3 distributor/redistributor/ICC | 有 |
| FP/SIMD 兼容子集（标量 S/D、向量整数、BF16） | 有；完整 AdvSIMD 没有 |
| virtio-mmio + virtio-blk、四个 split queue、间接描述符、feature negotiation、轮询、宿主镜像 | 有（M2） |
| QEMU CPU target 和 machine | 有；128 vCPU、8 GiB、VirtIO transports、raw Image/DTB 路径 |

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

### 3.3 异常：EL0/EL1，同步加 IRQ/FIQ

EL0/EL1 已实现；没有 EL2/EL3。EL0 的 `SVC`/`BRK` 走
`VBAR_EL1 + 0x400`，EL1 同步异常走 `+0x200`。打开 `SCTLR_EL1.M` 后，
数据/取指中止带 MMU 故障状态。M1 层加入
异步 IRQ（`VBAR_EL1 + 0x280`）、FIQ（`+0x300`）、电平敏感的
`m_set_irq`/`m_set_fiq`、`WFI`/`WFE`、每 vCPU bank 的 GICv2 CPU 接口、
架构通用定时器和 MMIO timer compare 中断。定时器是 GIC PPI，电平经 GIC
进入 vCPU，而不是绕过 GIC。只有所有 lane 对应的 DAIF 位都为 0 时，组才
接收异步中断。`ERET` 返回。
`VBAR_EL1 == 0` 表示没有处理器；核直接停机（旧契约）。

完整的 syndrome 布局见 `isa.md`。关键状态码：未映射或被总线拒绝的地址是
翻译故障 `0x05`，对齐是 `0x21`，ISS 位 `0x40` 表示写。

### 3.4 静态状态，不做 I/O

`M` 是 127,800 字节，`LitSoc` 是 17,486,000 字节（约 16.7 MiB）。两个都必须放在 static/global。
vCPU 的 PC 和 `mem_size` 都是 64 位，宿主只要能提供后备存储，CPU 层挂载的
RAM 就可以超过 4 GiB；SoC 接缝把宿主挂载的板级 RAM 限制在 `0x2_0000_0000`
（8 GiB）以下，同时内联保留 1 MiB 原生后备。QEMU 机器映射 QEMU 自有的
8 GiB 固定 UMA 区域。
库不调用 `malloc`，不打印，也不读宿主的 stdin。控制台由宿主通过 SoC 里的
两个字节环搬运。QEMU 机器映射 QEMU 自有的 8 GiB 固定 UMA 区域。

## 4. SoC 地址映射与 ABI

| 范围 | 用途 |
|---|---|
| `0x0000_0000`–`0x1_FFFF_FFFF` | 平坦 RAM：1 MiB 原生后备，或宿主挂载的最多 8 GiB 缓冲区 |
| `0x2_0000_0000`–`0x2_0000_0FFF` | UART |
| `0x2_0000_1000`–`0x2_0000_1FFF` | 周期定时器 |
| `0x2_0000_2000`–`0x2_0000_2FFF` | vCPU 启停寄存器 |
| `0x2_0000_3000`–`0x2_0000_3FFF` | 退出（poweroff） |
| `0x2_0000_4000`–`0x2_0000_4FFF` | syscon（只读） |

每个设备恰好占一个 `LIT_SOC_DEVICE_WINDOW`（4 KiB）页，宿主板级模型可以按行
各映射一个 region。

启动策略（`lit_soc_boot`）：

- vCPU 冷复位；RAM 内容保留，仍然有效的外部挂载也保留；
- 整个 128-lane 机器人小组从唯一的共享 `entry` 开始跑；
- `sp[lane] = ram_size - lane * 2048`，每个 lane 有自己的 2 KiB 栈；
- 板级在 RAM 顶部保留 3 个 vCPU 栈区（每区 256 KiB）；镜像必须结束在
  `lit_soc_image_limit(soc)` 或以下（1 MiB 后备时为 `0x40000`）；
- 恒等单热图、设备状态、退出码、定时器都复位。

身份是 `MPIDR_EL1 = 0x40000000 | vcpu_id`，128 个 lane 读到同一个值。
每个启停字控制自己的 vCPU：写非零值让该 vCPU 从入口 PC 开始跑；写零停止。
M0b 里 128 个字全活。lane 不能单独启动；一个 vCPU 就是一个 128-lane 小组。

`lit_soc_load_elf` 接受 ELF64 小端 AArch64 `ET_EXEC` 文件。它先检查文件头、
程序头表和每个 `PT_LOAD` 段，全部合法后才写 RAM；每段都必须结束在
`lit_soc_image_limit(soc)` 以下。它把 `p_memsz` 字节清零、复制 `p_filesz` 字节，
所以 `.bss` 不占文件空间，然后返回 `e_entry`，但不启动机器。`PT_GNU_STACK`
这类非 `PT_LOAD` 头会被忽略。被拒绝的镜像不会改动 RAM。

仓库不提供 C 库。`guest/` 提供编译好的客户机需要的东西：`lit_guest.h`
（MMIO、定时器、hart、退出口、图访问）、`crt0.S`、`graph.S`、`linker.ld`、
`hello.c` 和 `build.sh`。没有堆，数据放静态存储。客户机 C ABI 是 3.2 节
描述的受限形式，不是 AAPCS。

没有受保护的内核边界：客户机拥有整台机器。

## 5. 设备

### 5.1 UART，`0x2_0000_0000`

| 偏移 | 名称 | 含义 |
|---|---|---|
| `+0x00` | RBR / THR | 读：收字节；写：发字节（按字节访问） |
| `+0x04` | LSR | bit 0 发送就绪，bit 1 接收就绪，bit 2 发送溢出，bit 3 发送空 |
| `+0x08` | CR | 写 bit 0 清接收，bit 1 清溢出 |

发送永不阻塞。64 KiB 发送环满时字节被丢弃并置溢出位，这就是真 UART 在
软件不看状态时的行为。接收环有 256 字节。宿主负责排空和填充这两个环；
UART 本身只负责在环之间搬字节。

### 5.2 周期定时器，`0x2_0000_1000`

| 偏移 | 名称 | 含义 |
|---|---|---|
| `+0x00` | TIME | 64 位 tick 计数；也可按两个 32 位半字读 |
| `+0x08` | HZ | 名义每秒 tick 数（`1_000_000`） |
| `+0x0C` | STEP | 每个机器周期加的 tick 数，可写 |

`lit_soc_run` 每执行一拍就加 `STEP` 个 tick。把 `STEP` 写零就冻结时间，
CPU 仍然继续跑。定时器还没接到中断控制器；今天只能轮询。

### 5.3 vCPU 启停，`0x2_0000_2000`

这一页是 128 个字、每 vCPU 一个字的寄存器文件，vCPU `v` 在 `+4*v`。128 个字全部是活的：写非零值设置该 vCPU 共享 PC 的低 32 位并唤醒整个
机器人小组；写零停止。读回入口字的低 32 位。宿主侧 `lit_soc_start_hart`/
`lit_soc_stop_hart` 和 PC getter 使用完整的 64 位入口，并接受全部 128 个
vCPU。vCPU 不能有效地启动自己：它写进 PC 的值会被同一拍的提交覆盖。

### 5.4 退出，`0x2_0000_3000`

32 位写会停掉所有 hart，并让 `lit_soc_run` 以 `LIT_SOC_RUN_EXITED` 结束。
写入值成为退出码。退出之后唤醒 hart 会被忽略，直到宿主重新冷启动。

### 5.5 syscon，`0x2_0000_4000`

| 偏移 | 值 |
|---|---|
| `+0x00` | magic `0x4C495431`（`LIT1`） |
| `+0x04` | vCPU 数，1（`LIT_SOC_VCPUS`） |
| `+0x08` | 当前 RAM 大小：4 字节读是低 32 位；8 字节读是完整 64 位值（1 MiB 后备，或挂载大小） |
| `+0x0C` | 版本，4 |
| `+0x10` | 当前镜像上限：4 字节读是低 32 位；8 字节读是完整 64 位值（当前 RAM 大小减去板级保留的栈池） |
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
uint64_t entry;
if (!lit_soc_load_elf(&soc, image, size, &entry))
    /* 格式错误或超出范围 */;
lit_soc_boot(&soc, entry);
```

需要更多 RAM 时，在启动前挂载宿主自己的缓冲区：

```c
static uint8_t ram[64u << 20] __attribute__((aligned(4096)));

if (lit_soc_attach_ram(&soc, ram, sizeof ram) != LIT_SOC_RAM_OK)
    /* 拒绝：参数/对齐/大小错误、太大，或已经挂载 */;
lit_soc_boot(&soc, entry);                /* 重算栈和 PC */
```

缓冲区必须可写、指针和大小都按 4 KiB 对齐、至少 1 MiB、至多
`LIT_SOC_RAM_ATTACH_MAX`（`0x2_0000_0000`，8 GiB 处的第一个 MMIO 页）。SoC 只保存
指针和大小，从不分配、清零或释放该缓冲区。`lit_soc_detach_ram` 恢复内联
后备；`lit_soc_init` 丢掉挂载且只清后备；`lit_soc_boot` 保留有效挂载。
第二次挂载返回 `LIT_SOC_RAM_BUSY`；任何拒绝都不改变原有绑定。挂载/卸载
是停机操作，不能与打开的拆分周期重叠。`lit_soc_ram`、`lit_soc_ram_size`、
`lit_soc_image_limit` 暴露当前绑定，syscon 的 RAM/上限字段也随之变化。

其他宿主调用：`lit_soc_load` 装字节镜像、`lit_soc_load_elf`、
`lit_soc_console_available`、
`lit_soc_console_read`、`lit_soc_console_inject`、`lit_soc_uart_tx_overflow`、
`lit_soc_ticks`、`lit_soc_powered_off`、`lit_soc_exit_code`、
`lit_soc_start_hart`、`lit_soc_stop_hart`、`lit_soc_hart_entry`、
`lit_soc_hart_pc`、`lit_soc_hart_running`。宿主若自行调度 hart，就用
`lit_soc_cycle_begin`、`lit_soc_cycle_step`、`lit_soc_cycle_commit`；计时器
在每个 commit 上走一次，与 `lit_soc_run` 完全一致。

SoC 下面的 vCPU 接口在 `lit.h`：VMM 使用 `m_vcpu_reset`、
`m_vcpu_start`、`m_vcpu_stop`、`m_vcpu_running`、
`m_set_vcpu_id`/`m_get_vcpu_id`，以及拆分周期 `m_cycle_begin`、
`m_cycle_step`、`m_cycle_commit`。SoC 的 vCPU-0 启停字建立在这些调用上；
没有 `m_running_count`。

`tools/boot_demo.c` 走完整条路。M0a 镜像是同一个共享程序：

1. 每个 lane 往 UART 写一个 `L` 字节（共 128 字节）；
2. 每个 lane 在第 7 拍往退出口写 `0x600D`；
3. 退出口写操作让小组停机，尾部的 HLT 不会再发射。

宿主看到的输出是：

```text
boot_demo: 128 lanes, exit=24589 ticks=7 ok
```

`tools/elf_demo.c` 是编译客户机这条路：用 `lit_soc_load_elf` 装载
`build/guest/hello.elf`，在 `e_entry` 冷启动整个 vCPU 小组，运行机器，然后
检查控制台、退出码和最终图状态。当前树会构建 `build/guest/hello.elf`，该
demo 通过。

```text
elf guest: boot
hart 1: online
graph: v 1 -> 0
elf: ok
elf_demo: entry=0x10000 exit=24589 ticks=436 ok
```

客户机由 `guest/hello.c`、`crt0.S`、`graph.S` 组成，用 `guest/build.sh`
编译。C 代码把槽 0 重连到读取槽 1（值为 0），所以 `V[0]` 从 1 变成 0。
这次修改就是普通编译出来的 A64 在写 `x1`；没有任何图设备参与。

`tools/group_check.c` 是 M0a 门禁：3530 项覆盖共享 PC/组停机、全 lane
发射、每 lane 寄存器/flags/CSEL、统一与混合分支、间接目标一致性以及
EC `0x00` 分叉、每 lane 内存散射、最后 lane 覆盖、首个 lane data abort、
每 lane SPSR/ERET、一步坍塌、同时打开两个 M 周期、MPIDR 和 `sizeof(M)`。
`tools/vm_check.c` 另有 2437 项覆盖旧程序模式和 SoC：16 KiB 边界取指
窗口、自修改代码、非对齐访问、SP 写回、全 lane MMIO、组执行、vCPU
复位/启停、拆分周期、标量 ELR/ESR/FAR 的 SVC/ERET、中止、设备寄存器、
启动策略、图初值和 ELF 加载器。

`tools/addr_probe.c` 是 64 位地址门禁：挂载 8 GiB 的 `MAP_NORESERVE`
缓冲区，在 4 GiB 以上执行高地址 A64（取指、分支、`ADRP` 加存储/加载、
`SVC`/`ERET`）。它打印 `M0.1 status: MET` 并以 0 退出；77 表示宿主无法
预留该缓冲区。它的 `M0.3 MMIO relocation` 行在 UART 基址为 `0x200000000`
时报告 `MET`；该行只是信息，不改变 M0.1 的退出状态。

`tools/soc_ram_probe.c` 是 M0.2/M0.3 外部 RAM 门禁，已按 M0b 128-M 模板
更新。198 项检查覆盖原生后备、挂载拒绝矩阵、真实 2 MiB 缓冲区上的
取指/数据/UART/退出/启动栈/syscon 的两种访问宽度、带“先校验后写”的运行时
ELF 上限、detach/init、两个独立实例、8 GiB 边界上的八个设备基址、syscon
`HARTS = LIT_SOC_VCPUS = 128`、活的 vCPU-1 启停字，以及宿主能预留时的
精确 8 GiB 上限。它打印 `198 checks, 0 failures`、`M0.3 status: MET` 和
`M0.2 status: MET` 并以 0 退出。宿主无法预留该映射时会跳过 exact-cap
分支，打印 `M0.3 status: MET (8 GiB exact-cap branch SKIPPED: unverified)`
和带同一限定的 `M0.2` 行，并以 77 退出；只要有检查失败，一律打印
`M0.3 status: NOT MET` 和 `M0.2 status: NOT MET` 并以 1 退出。

## 7. “把 LIT 接进 QEMU”能是什么

技术上有三种读法，但它们不是同一种产品。

- **当设备。** QEMU 模拟另一颗客户机 CPU，那颗 CPU 通过 MMIO 驱动 128 lane
  的 LIT 外设。这条路线被拒绝作为产品方向：它把机器变成巨大号的智能
  鼠标。
- **当整台 VM。** 原生 SoC 本身已经是 CPU 和 machine，也有宿主运行器。
  QEMU Q1 分支现在是同一模型的第二个宿主。
- **当 QEMU CPU target。** 新 target、CPU class 和 LIT machine 把
  hart 注册进 QEMU。QEMU 没有树外 CPU 执行后端，所以这需要 QEMU 源码
  补丁或分支。这是选定路线，详见 `qemu.md`。M0a 之前的记录里，Q1 只注册
  一个 QEMU vCPU，每条指令跑完整的 128 hart 周期；Q2 把 128 个 hart 都变成
  QEMU vCPU。M0a 之后每个 QEMU vCPU 映射一个 `M`（M0c），周期覆盖该 vCPU
  的 128 个 lane。

vCPU 周期对它的 128 个 lane 是全局的：一条共享指令、128 个图槽一起
转移。因此 QEMU 移植需要每个 QEMU vCPU 一个 M，而不是设备。Q1 走调度器
路线：唯一的 QEMU vCPU 把周期串行化。公开 API 把同一个周期拆成
`m_cycle_begin` / `m_cycle_step` / `m_cycle_commit`，并加上了 vCPU 的
`m_vcpu_reset` / `m_vcpu_start` / `m_vcpu_stop`。一个 M 的 16 KiB 取指
窗口由它的 lane 共享，所以该 M 的调用必须串行；周期快照在 M 内部，
不同 M 可以各自打开周期。

## 8. 路线图

| 阶段 | 工作量 | 依赖 | 结果 |
|---|---|---|---|
| 1. 裸机 CPU | 完成 | — | 内存、load/store、EL1、冯诺依曼取指 |
| 2. 板模板（单 vCPU） | 完成 | 1 | RAM、UART、定时器、单 vCPU 启停、退出、启动 |
| 2b. 128 vCPU SoC | M0b | 2 | 128 个 vCPU = 128 个 M；16,384 个 lane；完整启停页 |
| 3. 镜像加载与客户机 C | 完成 | 2 | ELF64 加载，裸机 C 客户机 |
| 4. QEMU CPU target | 完成 | 3 | 128 vCPU、8 GiB、VirtIO transports、raw Image/DTB 路径 |
| 5. Linux | XL | 2b | EL0/MMU/PSCI/DTB/VirtIO 已备；原版启动未验证 |

### 阶段 3 —— 镜像加载与裸机 C（完成）

加载器和客户机 SDK 已经有了：

- `lit_soc_load_elf` 接受 ELF64 小端 AArch64 `ET_EXEC`，写 RAM 前先检查
  所有 `PT_LOAD` 段；
- `guest/linker.ld` 把平坦镜像放在 `0x10000`，结束在 `0x40000` 以下；
- `guest/build.sh` 用 `aarch64-elf-gcc` 编译裸机 C，固定 `x0..x3`，
  拒绝除 `graph.S` 外任何提到它们的编译目标文件，和 `crt0.S`、`graph.S`
  链接，生成 `hello.elf`/`hello.bin` 和 `broadcast.elf`/`broadcast.bin`；
- 控制台和退出使用板上的 UART 与退出口；没有 hypervisor，所以不需要
  `SVC` 超调用约定；
- `tools/elf_demo.c` 装载并运行结果，`vm_check` 覆盖加载器的正反用例。

### 阶段 4 —— QEMU CPU target 与 LIT machine（完成）

QEMU target 现在创建 128 个 vCPU，绑定 QEMU 自有的 8 GiB RAM，并在
`0x2_0001_0000` 暴露 8 个 QEMU `virtio-mmio` transport。LIT 模型把未认领
的 MMIO 转发到 QEMU 地址空间，并把 virtio IRQ 送进 banked GIC。`-kernel`
接受 AArch64 ELF 客户机或 raw arm64 Linux `Image`；机器会生成 DTB、在有
`-initrd` 时加载它，并以影子图寄存器模式启动 Linux。当前树没有验证原版
Linux 启动。

把机器注册成 CPU，而不是外设。由于 QEMU 没有树外 CPU 后端，这是在 QEMU
源码分支上做。C 模型已经备好 VMM 侧契约：

- `m_vcpu_reset`、`m_vcpu_start`、`m_vcpu_stop`、`m_vcpu_running`、
  `m_set_vcpu_id`/`m_get_vcpu_id` 管一个 vCPU 的生命周期和身份；
- `m_cycle_begin`、`m_cycle_step`、`m_cycle_commit` 给出与 `m_step` 相同的
  图转移（V 和 distance）；
- 一个 M 的共享取指窗口和寄存器文件的串行化规则已经写进公开文档；周期
  快照本身在 M 内部。

QEMU 分支新增 `lit-softmmu` target、`lit-cpu` QOM class 和
`lit-soc` machine。M0a 之前的记录里，Q1 只跑一个 vCPU，另外 127 个停着；
每条被翻译的指令执行完整的 128 hart 周期，QEMU 的 PC 跟着 hart 0。Q2 才上
128 路锁步屏障和真正的 128 个 QEMU vCPU。M0a 之后每个 QEMU vCPU 必须跑一个
`M` 的 128-lane 周期（M0c），所以这些输出是历史记录。RAM 映射进 QEMU 地址
空间，好让翻译块能分配、monitor 也能与模型对得上；UART 发送环由 realtime
定时器排到 chardev；MMIO 留在模型里。图仍然是 CPU 特性。完整分阶段计划、集成文件
清单和诚实的限制都在 `docs/cn/qemu.md`。PCI 或 MMIO 的 lane 加速器明确
不是这个阶段。

原生 `lit_soc_*` 运行器仍然是输出、退出码和精确 tick 数的基准。

### 阶段 5 —— Linux

平台要求已经实现：EL0/EL1、4 KiB stage-1 MMU（`TTBR0/TTBR1`、`TCR`、
`MAIR`、`SCTLR.M`、故障）、GICv2 与 GICv3、架构定时器、`WFI`/`WFE`、
LSE/CAS/LL-SC、`SMC`/`HVC` 上的 PSCI、类似 `virt` 的设备树、
virtio-mmio transport、16550 控制台，以及 FP/SIMD/BF16 兼容子集。
cache 维护指令是架构 NOP，因为模型没有数据 cache。

产品 Linux 主线剩余的工作：

- 验证原版 arm64 `Image` 启动（产品测试是定制镜像直接在目标机上跑，
  不是本仓库的门禁套件）；
- 更广的 virtio 设备族和完整 AdvSIMD（如果负载需要）；
- Ubuntu Core 安装流程和 Fedora/LIT 启动菜单。

在那之前，裸机 SoC 就是这台 VM。

## 9. 不变量

- `sizeof(M) = 127,800`，`sizeof(LitSoc) = 17,486,000`；都放在 static/global。
- `m_step` 和拆分周期对同一个 M 不可重入；周期快照在 M 内部，所以两个
  M 可以同时打开周期，但同一个 M 的调用必须串行。
- 拆分周期必须产生与 `m_step` 完全相同的 V 和 distance。A64 效果（包括
  内存和 MMIO）在组发射时生效。
- `m_vcpu_reset` 清掉全部 128 个 lane 的 `x0..x3`；复位 vCPU 的板子必须
  重新装入它想保留的图槽。
- 任何地方都不 `malloc`；加载器用静态缓冲。
- 图每拍都转移，`x0..x3` 永远保留。没有模式位，也没有图的 MMIO 页面。
- 除 `guest/graph.S` 外，编译出的客户机目标文件不得提到 `x0..x3`；
  违反时 `guest/build.sh` 直接失败。
- ELF 加载器先检查每个 `PT_LOAD` 再写 RAM；镜像结束在
  `lit_soc_image_limit(soc)` 或以下。
- `docs/en` 和 `docs/cn` 保持镜像；`isa.md` 列出每个新字。
- 每次改动后旧图行为和单热环检查仍然通过。
