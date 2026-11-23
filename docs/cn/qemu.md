# 把 LIT 注册成 QEMU CPU

[English](../en/qemu.md)

**状态：Q2 已经完成。** C 侧是 CPU 契约，也是权威；本仓库继续保持纯 C，
不含 QEMU 代码。QEMU 10.0.2 分支（位于本仓库之外的源码树
`/Users/lizixi/Desktop/lit-qemu`）把机器注册成 `lit-softmmu`
target、`lit-cpu` QOM class 和 `lit-soc` machine。它在多线程 TCG 下创建
128 个 QEMU vCPU，能启动 `build/guest/hello.elf`（包括通过 MMIO 在运行中
启动的 hart 1）和 `build/guest/broadcast.elf`（128 个 hart 全部运行，各自
改写自己的图边）。Q3 是可观测性和设备；Linux 还没有开始。

## 1. 产品决定

LIT 是 CPU 和 SoC，不是外设。产品路线是把 128 hart 机器注册成 QEMU 的
**CPU target**，跑在 LIT **machine** 上。以下路线被拒绝：

- 用 PCI 或 MMIO 设备把 128 条 lane 暴露给另一颗客户机 CPU；
- QEMU 插件（插件只能给现有 CPU 加钩子，不能新增 CPU）；
- 在 `target/arm` 下挂一个名不副实的库存 `-cpu` 名字。

设备宿主会把机器变成一个巨大的智能外设，而不是这台 128 vCPU 的计算机。

QEMU 没有受支持的树外 CPU 执行后端。把 LIT 注册成 CPU，必须改 QEMU
源码：新增 target、CPU class 和 machine，以补丁系列或分支的形式维护。C 库
仍然是唯一的 CPU 模型权威；QEMU 分支是它的宿主，不是第二份实现。

这项交换是刻意单向的。QEMU 本来就是巨大的全家桶：CPU 周围的机器管道——
chardev、monitor、定时器、块设备和网络后端、迁移机制——它都已经提供。
LIT 只把 CPU/SoC target 接进去。RAM 和五个设备页留在 LIT 模型里，保证
客户机可见行为精确；QEMU 提供宿主侧设备和接口，不需要我们自己手搓一块
模拟硬盘或网卡。正统计算机不需要显卡，这台机器也不要显示。将来的磁盘或
网卡会以挂在总线后的正规 QEMU 设备出现，绝不会变成 LIT 的 lane 外设。
这就是为什么产品是 target，不是设备。

乱序执行控制同样不是设备。`lit_ooo` 是 CPU 内部的有限状态机——前驱计数、
确定性发射、顺序提交——它跑在每个 QEMU vCPU 已经调用的同一个模型里。
所以把 CPU 接进任意 QEMU machine 不需要总线、MMIO 页或额外外设。将来模型
长出多指令窗口时，QEMU 的 helper 和屏障也不用改：客户机看到的仍然是每个
屏障一个机器周期。

当前 `LitSoc` 带 1 MiB 静态 RAM 和五个 MMIO 页。要跑 4 GB 的 Fedora 之类
的客户机，RAM 需要改成 QEMU 提供的后端，同时改模型的内存映射；那是内存
改动，不是外设。磁盘、网络和显示再从 QEMU 的设备目录里挂到正规总线上。

## 2. 执行契约

128 个 hart 不是普通意义上互相独立的 128 颗 CPU。它们是同一台机器的 128 个
槽，图状态就在各自的寄存器文件里：

```text
hart c:  x0 = V[c]   x1 = src[c]   x2 = gain[c]   x3 = weight[c]
```

一个机器周期是全局的：

1. 快照全部 128 个 `V` 和 `weight`；
2. 算出全部 `V_next[i] = oldV[src[i]] * gain[i]`；
3. 每个运行中的 hart 执行一条 A64 指令；
4. 提交全部 128 个图槽，计算加权 Hamming 距离。

第 2 步必须读旧 V，不能读第 3 步改过的值。第 4 步必须推进每个槽，包括
hart 已经停机的槽。这样图转移才与 hart 的执行顺序无关；A64 效果按步进
顺序生效，共用 RAM 的 hart 必须自己同步。

公开 CPU API 用两种等价形式给出一个周期：

```c
/* 一次调用跑完整台机器。 */
m_step(&m);

/* 同一个周期，拆给 VMM 使用。 */
if (m_cycle_begin(&m)) {
    for (int hart = 0; hart < LIT_N; ++hart)
        m_cycle_step(&m, hart);      /* 任意顺序 */
    m_cycle_commit(&m);              /* 图提交、距离、done */
}
```

`m_cycle_step` 为一个 hart 执行一条指令。停机的 hart 也算“已到达”。
`m_cycle_commit` 提交全部 128 个槽并返回本周期距离。只要每个 hart 每周期
最多执行一次，无论按什么顺序推进，图结果（V 和 distance）都与 `m_step`
完全相同。

VMM 还需要每 hart 的生命周期控制：

```c
m_core_reset(&m, hart, entry);  /* 单个 hart 的完整 CPU 复位 */
m_core_start(&m, hart, entry);  /* 唤醒，保留寄存器 */
m_core_stop(&m, hart);
m_core_running(&m, hart);
m_running_count(&m);
```

`m_core_reset` 清掉该 hart 的 A64 状态，包括图四元组 `x0..x3`。如果板子只复位
一个 hart 而不整机复位，就必须重新给这个槽装入图状态。`m_core_start` 对应
MMIO 的唤醒操作：只改 PC 和停机位。

### 2.1 并发契约

V 快照、算出的 V_next、以及 16 KiB 取指窗口都是进程级静态状态。由此有三条
约束：

- 同一时刻只能打开一个周期；
- 一个周期内的各个调用本身不是线程安全的；
- 没有机器锁时，hart 不能并发取指和执行。

QEMU 的 vCPU 执行层必须用一把机器锁串行化 `m_cycle_step`，或者让一个调度
线程跑完整台 128 hart 的周期。这不是设备细节，而是确定性的机器周期本身的
代价。真要并行，需要每 hart 独立的取指窗口，那是后面的性能项目，不是语义
变更。

这同样解释了为什么简单的 QEMU `-smp 128` TCG 还不够。单线程 TCG 的 QEMU
一次只跑一个 vCPU，无法满足指令粒度的屏障。执行桥有两种候选：

- 多线程 TCG，加显式的 128 路屏障和机器锁；或者
- 调度器 accelerator，只要可运行的 vCPU 被调度，就执行完整周期。

Q1 走第二条：machine 只创建一个 QEMU vCPU，每条被翻译的指令都通过模型跑完
一个完整的 128 hart 周期。其余 127 个 hart 仍在这个周期里执行——它们是停着
的，不是不存在。Q2 现在换成 128 个 QEMU vCPU 对象，用多线程 TCG 和真正的
屏障：每个 vCPU 的 helper 每周期到达一次，最后一个到达者提交模型周期，
提交再发布每个运行中 hart 的下一条 PC，并唤醒本周期里被启动的 hart。屏障
状态由机器锁保护；QEMU 的停机/唤醒位在 BQL 下修改，顺序是先 BQL 后机器锁，
所以停着的 vCPU 不会丢掉唤醒。等待者比较的是周期代号计数器，而不是一个
“打开”布尔位：被上一次提交放行的 vCPU 可能在下一个周期已经打开之后才重新
检查，布尔位会让它永远等一个已经错过的关闭。

## 3. QEMU 需要提供什么

| QEMU 部分 | 要求 | 现有 C 契约 |
|---|---|---|
| target | 一个 `lit-softmmu` 构建目标 | `M` 与 A64 子集 |
| CPU QOM class | 每个 hart 一个 CPU 对象（128 个）、复位钩子 | `m_core_reset`、`M` |
| vCPU 执行 | 一条指令、屏障、图提交 | `m_cycle_*` |
| RAM | 地址 0 起 1 MiB 平坦内存 | `m_attach_memory`、`LIT_SOC_RAM_SIZE` |
| MMIO | `0x4000_0000` 起五个 4 KiB 页 | `lit_mmio.h`、总线回调 |
| hart 控制 | 启停 MMIO 和 CPU park | `m_core_start/stop/running` |
| 定时器 | 每周期推进一次的虚拟时钟 | `lit_soc_run` 的 tick 规则 |
| UART | 文档寄存器背后的 chardev | `LIT_SOC_UART_*` |
| 退出 | 停掉所有 vCPU，请求 QEMU 退出 | `LIT_SOC_EXIT_*`、退出码 |
| 镜像 | ELF64 `ET_EXEC` 入口装进 RAM | `lit_soc_load_elf` |
| 图 | CPU 特性，没有 MemoryRegion | `x0..x3` 自动转移 |

五个设备页每页恰好一个 `LIT_SOC_DEVICE_WINDOW`。Q1 里 RAM 和五个页都由模型
自己持有：machine 只把板子的 RAM 映射进 QEMU 地址空间（QEMU 需要在 PC 处有
可执行页才能建 TB），再用 chardev 排空 UART 发送环；MMIO 仍走模型的总线
回调。Q3 可以加 QEMU 侧的设备视图便于观察，但客户机可见寄存器必须始终与
`lit_mmio.h` 一致。机器里有 UART 设备很正常；CPU 本身不是设备。

## 4. 实际建出来的 QEMU 分支

分支是 QEMU 10.0.2 源码树，位于本仓库之外
（`/Users/lizixi/Desktop/lit-qemu`）。LIT 模型没有被复制：
`hw/lit/model/` 里是相对符号链接，指向本仓库的 `src/lit.c`、
`src/lit_soc.c`、`include/lit.h`、`include/lit_mmio.h`、
`include/lit_soc.h`，所以库和 QEMU 宿主共用同一份实现。

```text
configs/targets/lit-softmmu.mak          TARGET_ARCH=lit
configs/devices/lit-softmmu/default.mak  CONFIG_LIT_SOC=y
target/lit/Kconfig
target/lit/meson.build
target/lit/cpu-param.h                   4 KiB 页，32 位地址
target/lit/cpu-qom.h                     TYPE_LIT_CPU
target/lit/cpu.h                         CPUArchState { pc, hart }
target/lit/cpu.c                         QOM class、复位、PC 钩子
target/lit/translate.c                   每个 4 字节 PC 一个 TB
target/lit/helper.h
target/lit/helper.c                      helper_lit_cycle
hw/lit/Kconfig
hw/lit/meson.build
hw/lit/lit.c                        machine、板级桥、控制台
hw/lit/model/                            C 模型的符号链接
include/hw/lit/lit-board.h          CPU target 使用的桥
target/Kconfig  target/meson.build            source/subdir 接线
hw/Kconfig      hw/meson.build
include/system/arch_init.h                    QEMU_ARCH_LIT
```

QOM 名字稳定、直白：

```text
target:  lit-softmmu
CPU:     lit-cpu
machine: lit-soc
graph:   CPU 特性，不是设备
```

CPU 对象保存 hart 编号和共享板子的视图。`M`/`LitSoc` 是 machine 持有的单实例
静态状态；当前库不支持一个进程里跑两台机器。CPU 对象是一个 hart 的视图，
不是寄存器文件的副本。

执行：每条被翻译的指令就是一次 `helper_lit_cycle()` 调用，它以自己的 hart
进入 `lit_board_vcpu_cycle()`。每周期第一个到达者用
`lit_soc_cycle_begin()` 打开周期；每个到达者用 `lit_soc_cycle_step()` 执行
该 hart 的一条指令；当到达数等于周期边界时正在运行的 hart 集合，提交者调用
`lit_soc_cycle_commit()`，发布每个 hart 提交后的 PC 和运行状态，并唤醒新
启动的 hart。之后 vCPU 从自己的 `env->pc` 继续。翻译块随后退出到主循环
（`tcg_gen_exit_tb(NULL, 0)`）。TCG 从不解码 LIT 指令；C 模型仍是唯一的
解码器。QEMU 需要在 PC 处有可执行的客户机 RAM，所以 machine 用
`memory_region_init_ram_ptr` 映射模型的 1 MiB RAM；monitor 和
`info mtree` 的视图因此与模型一致。

machine 要求 `-kernel <ELF64 AArch64 ET_EXEC>`，用 `lit_soc_load_elf` 装载、
`lit_soc_boot` 启动。1 ms 的 realtime 定时器通过 `serial_hd(0)` 排空 UART
发送环。板子结束时（poweroff 或全部 hart 停机），定时器带着客户机退出码
请求 QEMU 退出；纯停机则为 0。

两种执行桥本来都接受：每指令 helper 加 128 路屏障，或者调度器 accelerator。
Q1 实现了后者；Q2 换成了真正的 128 vCPU 屏障。两者都不允许把图搬进 MMIO，
也不允许加图模式位。

Q1 的客户机内存访问走模型自己的总线，而不是 QEMU 地址空间；QEMU 的 RAM 区
用于分配翻译块，以及供 monitor/gdb 观察。取指仍然只读 RAM，从 MMIO 取指
仍在模型里故障。共享的 16 KiB 取指窗口和自修改代码失效逻辑留在 CPU 模型
里。以后可以把客户机内存接到 QEMU 地址空间，但不能改变客户机可见行为。

## 5. 分阶段交付

| 阶段 | 状态 | 结果 |
|---|---|---|
| Q0. CPU 契约 | 完成 | 每 hart 复位/启停、拆分周期、检查 |
| Q1. 最小 target | 完成 | 一个 QEMU vCPU，127 个停着，启动 `hello.elf` |
| Q2. 128 vCPU | 完成 | MTTCG、128 路屏障、hart 1 SMP 输出 |
| Q3. 设备 | 下一步 | monitor 观察、QEMU 设备视图 |
| Q4. 成熟 | 以后 | 性能、并行窗口、QEMU 测试 |

### Q0 —— CPU 契约（完成）

- `m_core_reset`、`m_core_start`、`m_core_stop`、`m_core_running`、
  `m_running_count` 定义每 vCPU 生命周期。
- `m_cycle_begin`、`m_cycle_step`、`m_cycle_commit` 以任意 hart 顺序暴露与
  `m_step` 相同的图转移（V 和 distance）。
- 静态状态和串行化规则写进公开头文件，不是口头约定。
- `vm_check` 覆盖每 hart 复位和乱序拆分周期。
- `LIT_SOC_DEVICE_WINDOW` 让 QEMU machine 可以直接使用板级映射。
- `lit_soc_cycle_begin`、`lit_soc_cycle_step`、`lit_soc_cycle_commit` 在板级
  暴露同一个拆分周期；计时器每个 commit 走一次，与 `lit_soc_run` 完全一致。
  QEMU machine 可以用 CPU 层或板级任一驱动 hart，tick 规则是共用的。

### Q1 —— 最小 QEMU target（完成）

第一版在 ELF 入口启动 hart 0，hart 1..127 停着。一个 QEMU vCPU 每条被翻译
的指令都跑一个完整的 128 hart 周期；此时还不需要屏障。已经针对 QEMU 10.0.2
构建并验证：

```sh
/Users/lizixi/Desktop/lit-qemu/build/qemu-system-lit \
    -M lit-soc \
    -kernel /Users/lizixi/Desktop/lit-arch/build/guest/hello.elf \
    -display none -serial stdio
```

```text
elf guest: boot
hart 1: online
graph: v 1 -> 0
elf: ok
```

输出与 `tools/elf_demo.c` 完全一致。客户机请求退出码 `0x600D`；POSIX 只保留
低 8 位，所以进程状态是 13。加 `-S` 时，`info registers` 显示 hart 0 停在
`PC=0x10000`，`V=1 src=0 gain=1 weight=1`；`info mtree` 显示 `lit.ram`
位于 0–0xFFFFF。`-smp` 大于 1 会被拒绝；RAM 固定 1 MiB，`-m` 还没有接。

验收项：

- QEMU 能装载 `build/guest/hello.elf`；
- 控制台输出与原生 `elf_demo` 完全一致；
- `graph: v 1 -> 0` 能通过 `info registers` 观察到；
- 退出端口能干净结束 QEMU 运行。

### Q2 —— 128 vCPU（完成）

machine 在 `TARGET_SUPPORTS_MTTCG=y` 下创建 128 个 vCPU，一 hart 一个。
machine class 把 `min_cpus = max_cpus = default_cpus = 128` 固定住，所以
省略 `-smp` 就是 128，其他值在客户机启动前被拒绝：

```text
qemu-system-lit: Invalid SMP CPUs 2. The min CPUs supported by machine 'lit-soc' is 128
```

运行命令与 Q1 完全相同：

```sh
/Users/lizixi/Desktop/lit-qemu/build/qemu-system-lit \
    -M lit-soc \
    -kernel /Users/lizixi/Desktop/lit-arch/build/guest/hello.elf \
    -display none -serial stdio
```

```text
elf guest: boot
hart 1: online
graph: v 1 -> 0
elf: ok
```

进程状态是 13，与 Q1 相同。输出与 `tools/elf_demo.c` 一致。客户机通过
MMIO 的 hart-start 寄存器启动 hart 1；该 hart 的 vCPU 被模型的开机策略停着，
启动它的那个周期提交会把它唤醒。停机的 hart 仍参与图提交——模型提交每个
槽——而且不会阻塞屏障。

第二个验收客户机是 `guest/broadcast.c`，由同一个 `guest/build.sh` 构建。
它用全部 128 个 hart 验证自动发射端口：

```sh
/Users/lizixi/Desktop/lit-qemu/build/qemu-system-lit \
    -M lit-soc -smp 128 \
    -kernel /Users/lizixi/Desktop/lit-arch/build/guest/broadcast.elf \
    -display none -serial stdio
```

```text
broadcast: hart 0
broadcast: 128 harts online
broadcast: ring live
broadcast: ok
```

进程状态是 13。hart 0 在同一个入口启动 hart 1..127；每个 hart 从
`MPIDR_EL1` 读出自己的编号，只用普通的 A64 写 `x1`/`x2` 改写自己那条边。
客户机里没有任何广播指令：共享程序和屏障本身就是广播。最终图是一条环形
置换。`tools/broadcast_demo.c` 用原生 runner 跑同一个镜像，检查输出、退出码，
以及每个 hart 的 `src[h] = (h + 1) % 128`、`gain = weight = 1`。

宿主必须守住的屏障规则：

- 一个进程同一时刻只有一个打开的机器周期；vCPU helper 在机器锁上串行化
  模型快照，因为模型的 V 快照和 16 KiB 取指窗口是静态状态；
- 加锁顺序是先 BQL 后机器锁。提交在机器锁下建好唤醒列表，放锁，再在 BQL
  下修改 QEMU 的停机位和 PC，因为 QEMU 的 idle 循环在 BQL 下检查并睡眠；
- 期望集合是周期边界时正在运行的 hart。被另一个 hart 的指令启动的 hart
  加入下一个周期；在周期中被停掉的 hart 仍然不带指令地到达，因为它属于
  已经开始的这个周期；
- 等待者用周期代号计数器同步，而不是“打开”布尔位。迟到的等待者可能在
  下一个周期已经打开之后才重新检查；比较代号能告诉它自己的周期已经关闭，
  于是它返回并为新周期重新进屏障，而不是睡过去；
- 客户机可以在周期内部 poweroff。因此周期打开时跳过“已结束”检查：每个
  期望中的 hart 仍然到达（带不带指令都可以），本周期照常提交，之后 vCPU
  才允许停靠；
- 关闭 QEMU 必须等静止条件：机器已结束而且没有打开的周期。console 定时器
  不能在屏障半开时暂停 vCPU 去关机；
- 在打开的周期里欠一次到达的 vCPU 绝不允许停靠，即使它的 hart 在本周期内
  被停掉、甚至客户机已 poweroff。它的 `has_work` 返回打开周期的期望集合，
  这样 QEMU 不会把它当成 idle 而睡在屏障外面。

压力验证：在 poweroff 修复之前，150 次顺序 hello 加 64 次并发 hello 全部
得到上面的输出和状态 13。修复之后，30 次顺序 broadcast 加 100 次顺序 hello
全部以状态 13 退出。monitor 的 `info cpus` 枚举不了这 128 个 CPU，因为树外
的 `lit` target 不在 QAPI 的 `SysEmuTarget` 枚举里；改用宿主线程数、
`info registers` 和 `info mtree`。

已满足的验收条件：

- 输出和图状态与 Q1 相同；
- 通过 MMIO 启动 hart 1 正常工作；
- vCPU 调度顺序变化不改变 V 和 distance；
- 停机的 hart 仍参与图提交，而且不会卡死屏障；
- 一个客户机启动的 128 个 hart 都收到共享程序、各自改写自己的边，并通过
  poweroff 端口干净退出。

### Q3 —— 设备与可观测性

Q1 已经有 UART chardev 和干净的 poweroff，MMIO 仍留在模型里。Q3 增加 QEMU
侧的观察：用 monitor 命令或属性读出 PC、停机位、V 和 distance，可选地把五个
设备页做成 QEMU memory region 视图，同时保持模型权威。客户机退出码通过
machine 属性或日志报告；标准 QEMU 进程状态不携带任意 `0x600D`（Q1 会把它
截成 13）。

### Q4 —— 成熟与 Linux

性能工作可以增加每 hart 取指窗口和并行安全周期。迁移和 savevm 要等静态
状态变成实例态以后才谈。Linux 仍然排最后：它需要 MMU、中断、原子、
FP/SIMD、PSCI 和设备树，这台机器现在都没有。

## 6. 必须诚实说明的限制

- 一条没有 MMU、指令级锁步的 128 hart target 很难进 QEMU 主线。维护分支，
  并让 C 模型保持权威。
- 每指令一个屏障很贵。正确性优先；不要为了速度偷偷削弱周期定义。
- QEMU 只是一个宿主。原生 `lit_soc_*` 运行器仍然是退出码、精确 tick 和回归
  输出的基准。
- QEMU 的进程退出状态只有 8 位。客户机请求 `0x600D` 时得到状态 13；完整
  退出码只出现在原生运行器里。
- CPU 没有 EL0、MMU、中断、LSE 原子和 FP/SIMD。需要这些的客户机还没有
  准备好。
- 当前静态状态契约是一个进程一台机器。多台 QEMU machine 需要把快照和取指
  窗口移进 `M`，不属于第一版移植。

## 7. 非目标

- PCI、virtio 或 MMIO 的“LIT lane accelerator”；
- 把图寄存器藏进设备或模式开关；
- 树外 QEMU 插件假扮 CPU；
- 把 16 KiB 窗口说成哈佛结构；
- 第一版 QEMU 移植里跑 Linux 或发行版镜像。
