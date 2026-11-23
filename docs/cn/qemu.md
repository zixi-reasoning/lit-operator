# 把 LIT 注册成 QEMU CPU

[English](../en/qemu.md)

**状态（2026-11-23）：M0c/M0.4 完成。** C 模型是权威；LIT 库继续是
纯 C。vendored QEMU 10.0.2 树注册 `lit-softmmu`、`lit-cpu`、`lit-soc`。
machine 创建 128 个 QEMU vCPU，每个映射到一个 128-lane `M`；板把 QEMU
自有的 8 GiB RAM 绑定到 `LitSoc`，`-m` 固定为 8 GiB。`-smp 128` 验收：
`hello.elf`（55 字节，状态 13）、`broadcast.elf`（85 字节，状态 13）、
`allharts.elf`（57 字节，状态 13）都打印正确 transcript。QEMU TCG 插件
已构建；`libhotblocks.so` 加 `-d plugin` 可打印翻译块统计。8 个 QEMU
VirtIO transport 已转发给客户机，`virtio_probe.elf` 读到 magic 并打印 `V`，
状态 13。`-kernel` 也接受 raw arm64 Linux Image，机器会生成 DTB，但当前
树没有验证原版 Linux 启动。下面的 M0a/M0.3 说明是历史记录，以本块为准。

## 1. 产品决定

LIT 是 CPU 和 SoC，不是外设。产品路线是把 128 vCPU 机器注册成 QEMU 的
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
LIT 只把 CPU/SoC target 接进去。RAM 和八个设备页留在 LIT 模型里，保证
客户机可见行为精确；QEMU 提供宿主侧设备和接口，不需要我们自己手搓一块
模拟硬盘或网卡。正统计算机不需要显卡，这台机器也不要显示。将来的磁盘或
网卡会以挂在总线后的正规 QEMU 设备出现，绝不会变成 LIT 的 lane 外设。
这就是为什么产品是 target，不是设备。

乱序执行控制同样不是设备。`lit_ooo` 是 CPU 内部的有限状态机——前驱计数、
确定性发射、顺序提交——但 M0a 之后它是独立模块：一个 `M` 的 128 个 lane
共享一个 PC、每周期只发射一条指令，vCPU 内部没有可重排的东西，
`m_cycle_*` 和 QEMU helper 都不调用它。`tools/ooo_check.c` 是它的门禁；
现代 CPU 调度属于 SoC 的 128-vCPU 层（M0c），不属于机器人小组。所以把 CPU
接进任意 QEMU machine 不需要总线、MMIO 页或额外外设。将来模型长出多指令
窗口时，QEMU 的 helper 和屏障也不用改：客户机看到的仍然是每个屏障一个
机器周期。

CPU 模型、宿主 API 和 `CPUArchState.pc` 现在都用 64 位地址，目标声明
40 位物理/虚拟宽度。库已经有了 M0.2 的外部 RAM 接缝：宿主可以挂载自己
的对齐缓冲区，最大到 `0x2_0000_0000`（8 GiB），所有依赖大小的板级路径
都会跟随它。M0.3 已经把 MMIO 页搬到 8 GiB 边界；M0.4 让 QEMU 在启动前映射并绑定
8 GiB 固定 UMA。磁盘、网络、输入等设备通过 `virtio-mmio` transport 接到
QEMU 的设备栈，不再往 LIT 模型里长第二套设备模型。QEMU 设备的 IRQ 同时
驱动 vCPU 0 的 GICv3 SPI 32..39 和旧 GICv2 PPI 16..23；生成的 DTB 列出全部
128 个 CPU，使用 `arm,gic-v3`；每个 redistributor 在 `GICR_TYPER` 里报告自己的
affinity 和 processor number，所以 Linux Image 走 SPI 路径，并能通过 PSCI
启动从核。

## 2. 执行契约（M0a）

一个 `M` 就是一个 vCPU：128 个计算簇（lane）共享一个 PC 和一条指令流。
lane `c` 拥有图槽 `c`：

```text
lane c:  x0 = V[c]   x1 = src[c]   x2 = gain[c]   x3 = weight[c]
```

一个 vCPU 周期对它的 128 个 lane 是全局的：

1. 快照全部 128 槽的 `V` 和 `weight`；
2. 算出每个槽的 `V_next[i] = oldV[src[i]] * gain[i]`；
3. 对整个小组发射一条 A64 指令（一次取指，全部 lane）；
4. 提交全部 128 个图槽，计算全部 128 槽上的加权 Hamming 距离。

第 2 步必须读旧 V，不能读第 3 步改过的值。边界上停机的小组不打开周期；
周期内停机的小组仍提交这一次转移。A64 效果在小组发射时生效。同一个地址的
store 以 lane 127 的值为准；lane `k` 的 data abort 会停掉 `k` 以上的 lane，
更早 lane 的效果保留。

公开 CPU API 用两种等价形式给出一个周期：

```c
/* 一次调用跑完一个 vCPU 周期。 */
m_step(&m);

/* 同一个周期，拆给 VMM 使用。 */
if (m_cycle_begin(&m)) {
    m_cycle_step(&m);                /* 小组的一次发射 */
    m_cycle_commit(&m);              /* 图提交、距离、done */
}
```

`m_cycle_step` 发射小组的一条指令；重复调用被忽略。`m_cycle_commit` 在宿主
跳过 step 时代为发射，提交全部 128 槽的全局图并返回本周期距离。图结果与
`m_step` 完全相同。周期快照在每个 `M` 内部。

VMM 还需要 vCPU 生命周期控制：

```c
m_vcpu_reset(&m, entry);   /* vCPU 完整复位：全部 128 lane */
m_vcpu_start(&m, entry);   /* 唤醒，保留寄存器 */
m_vcpu_stop(&m);
m_vcpu_running(&m);
m_set_vcpu_id(&m, id);     /* MPIDR_EL1 身份 */
```

`m_vcpu_reset` 清掉每个 lane 的 A64 状态，包括图四元组 `x0..x3`，以及标量
EL1 状态。板子必须重新装入它想保留的槽。`m_vcpu_start` 只改共享 PC 和组
停机位。

### 2.1 并发契约

一个 `M` 的 128 个 lane 共享 16 KiB 取指窗口和寄存器文件，但 V 快照和算出的
V_next 都在这个 `M` 内部。由此有三条约束：

- 两个 `M` 可以同时打开周期；
- 同一个 `M` 的各个调用本身不是线程安全的；
- 没有机器锁时，同一个 `M` 的 lane 不能并发取指和执行。

QEMU 的 vCPU 执行层必须用一把机器锁串行化同一个 `M` 的 `m_cycle_step`，或者
让一个调度线程跑完这个 vCPU 的小组周期。这不是设备细节，而是确定性的组周期
本身的代价。由 128 个 `M` 组成的 SoC 可以正常调度它的 vCPU；M0c 做这个映射。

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
| CPU QOM class | 每个 vCPU 一个 CPU 对象（128 个 `M`）、复位钩子 | `m_vcpu_reset`、`M` |
| vCPU 执行 | 一条指令、屏障、图提交 | `m_cycle_*` |
| RAM | 当前板级 RAM（目前是 1 MiB 原生后备） | `lit_soc_attach_ram`、`lit_soc_ram_size`、`m_attach_memory` |
| MMIO | `0x2_0000_0000` 起八个 4 KiB 页 | `lit_mmio.h`、总线回调 |
| hart 控制 | 启停 MMIO 和 CPU park | `m_vcpu_start/stop/running` |
| 定时器 | 每周期推进一次的虚拟时钟 | `lit_soc_run` 的 tick 规则 |
| UART | 文档寄存器背后的 chardev | `LIT_SOC_UART_*` |
| 退出 | 停掉所有 vCPU，请求 QEMU 退出 | `LIT_SOC_EXIT_*`、退出码 |
| 镜像 | ELF64 `ET_EXEC` 入口装进 RAM | `lit_soc_load_elf` |
| 图 | CPU 特性，没有 MemoryRegion | `x0..x3` 自动转移 |

八个设备页每页恰好一个 `LIT_SOC_DEVICE_WINDOW`。Q1 里 RAM 和五个页都由模型
自己持有：machine 只把板子的 RAM 映射进 QEMU 地址空间（QEMU 需要在 PC 处有
可执行页才能建 TB），再用 chardev 排空 UART 发送环；MMIO 仍走模型的总线
回调。Q3 可以加 QEMU 侧的设备视图便于观察，但客户机可见寄存器必须始终与
`lit_mmio.h` 一致。机器里有 UART 设备很正常；CPU 本身不是设备。

## 4. 实际建出来的 QEMU 分支

分支是 QEMU 10.0.2 源码树，已经作为嵌套目录放在本仓库的 `qemu/` 下。
LIT 模型没有被复制：`qemu/hw/lit/model/` 里是相对符号链接，指回本仓库的
`src/lit.c`、`src/lit_soc.c`、`src/lit_ooo.c`、`include/lit.h`、
`include/lit_mmio.h`、`include/lit_soc.h`、`include/lit_ooo.h`，所以库和
QEMU 宿主共用同一份实现。`lit_ooo` 仍被编进 QEMU 构建，但 M0a 之后没有任何
周期路径调用它。

```text
configs/targets/lit-softmmu.mak          TARGET_ARCH=lit
configs/devices/lit-softmmu/default.mak  CONFIG_LIT_SOC=y
target/lit/Kconfig
target/lit/meson.build
target/lit/cpu-param.h                   4 KiB 页，40 位目标地址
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

CPU 对象保存 hart 编号和它所属板子实例的视图。M0a 起周期快照和 16 KiB 取指
窗口都在各自 `M` 内部；对同一个 `M` 的调用必须串行，不同的 `M`/`LitSoc`
实例可以并存（`group_check`、`vm_check`、`soc_ram_probe` 都覆盖两个实例）。
只有独立的 `lit_ooo` 模块仍是进程级状态。CPU 对象是一个 vCPU/`M` 的视图，
不是寄存器文件的副本。

执行：每条被翻译的指令就是一次 `helper_lit_cycle()` 调用，它以自己的 hart
进入 `lit_board_vcpu_cycle()`。每周期第一个到达者用
`lit_soc_cycle_begin()` 打开周期；每个到达者用 `lit_soc_cycle_step()` 执行
该 hart 的一条指令；当到达数等于周期边界时正在运行的 hart 集合，提交者调用
`lit_soc_cycle_commit()`，发布每个 hart 提交后的 PC 和运行状态，并唤醒新
启动的 hart。之后 vCPU 从自己的 `env->pc` 继续。翻译块随后退出到主循环
（`tcg_gen_exit_tb(NULL, 0)`）。TCG 从不解码 LIT 指令；C 模型仍是唯一的
解码器。QEMU 需要在 PC 处有可执行的客户机 RAM，所以 machine 用
`memory_region_init_ram_ptr` 映射模型的当前板级 RAM（`lit_soc_ram`、
`lit_soc_ram_size`；目前是 1 MiB 原生后备）；monitor 和 `info mtree`
的视图因此与模型一致。

machine 要求 `-kernel <ELF64 AArch64 ET_EXEC>`，用 `lit_soc_load_elf` 装载、
`lit_soc_boot` 启动。1 ms 的 realtime 定时器通过 `serial_hd(0)` 排空 UART
发送环。板子结束时（poweroff 或没有 live hart），定时器带着客户机退出码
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
| Q0. CPU 契约 | 完成，已随 M0a 更新 | vCPU 复位/启停、每 M 拆分周期、检查 |
| Q1. 最小 target | 完成；当前树通过 | 一个 QEMU vCPU，127 个停着，启动 `hello.elf` |
| Q2. 128 vCPU | 完成；当前树通过 | MTTCG、128 路屏障、hart 1 SMP 输出 |
| Q3. 设备 | 下一步 | monitor 观察、QEMU 设备视图 |
| Q4. 成熟 | 以后 | 性能、并行窗口、QEMU 测试 |

### Q0 —— CPU 契约（完成）

- `m_vcpu_reset`、`m_vcpu_start`、`m_vcpu_stop`、`m_vcpu_running`、
  `m_set_vcpu_id`/`m_get_vcpu_id` 定义 vCPU 生命周期和身份。
- `m_cycle_begin`、`m_cycle_step`、`m_cycle_commit` 暴露与 `m_step` 相同的
  图转移（V 和 distance）。
- 每 M 的串行化规则写进公开头文件，不是口头约定。
- `group_check` 覆盖共享 PC/组停机、全 lane 发射、分支和两个同时打开的
  M 周期；`vm_check` 覆盖 vCPU 复位和拆分周期。
- `LIT_SOC_DEVICE_WINDOW` 让 QEMU machine 可以直接使用板级映射。
- `lit_soc_cycle_begin`、`lit_soc_cycle_step`、`lit_soc_cycle_commit` 在板级
  暴露同一个拆分周期；计时器每个 commit 走一次，与 `lit_soc_run` 完全一致。
  QEMU machine 可以用 CPU 层或板级任一驱动 hart，tick 规则是共用的。

### Q1 —— 最小 QEMU target（历史；Q2 已取代）

第一版在 ELF 入口启动 hart 0，hart 1..127 停着。一个 QEMU vCPU 每条被翻译
的指令都跑一个完整的 128 hart 周期；此时还不需要屏障。以下记录在 M0.3
之前针对 QEMU 10.0.2 构建并验证；M0.3 移动了 MMIO 页并改动了
`guest/crt0.S`，本树没有重新构建或复跑：

```sh
qemu/build/qemu-system-lit \
    -M lit-soc \
    -kernel build/guest/hello.elf \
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
位于 0–0xFFFFF。Q1 里 `-smp` 大于 1 会被拒绝（Q2 固定为 128）；QEMU 机器
仍把 RAM 固定为 1 MiB 后备，并拒绝其他 `-m` 值，尽管库接缝已经存在。
QEMU 拥有的 RAM 是 M0.4。

M0.3 之前的验收项记录：

- QEMU 能装载 `build/guest/hello.elf`；
- 控制台输出与原生 `elf_demo` 完全一致；
- `graph: v 1 -> 0` 能通过 `info registers` 观察到；
- 退出端口能干净结束 QEMU 运行。

### Q2 —— 128 vCPU（完成；当前树通过）

本节的输出、退出状态和压力测试次数都是 M0.3 之前的记录；M0.3 移动了
MMIO 板级映射并改动了 `guest/crt0.S`，这些记录没有复跑，不是当前验收。

machine 在 `TARGET_SUPPORTS_MTTCG=y` 下创建 128 个 vCPU，一 hart 一个。
machine class 把 `min_cpus = max_cpus = default_cpus = 128` 固定住，所以
省略 `-smp` 就是 128，其他值在客户机启动前被拒绝：

```text
qemu-system-lit: Invalid SMP CPUs 2. The min CPUs supported by machine 'lit-soc' is 128
```

运行命令与 Q1 完全相同：

```sh
qemu/build/qemu-system-lit \
    -M lit-soc \
    -kernel build/guest/hello.elf \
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
启动它的那个周期提交会把它唤醒。周期边界上停机的 hart 不在 A64 发射窗口里；
图提交全局仍写它的 V，live hart 不会等它。

第二个验收客户机是 `guest/broadcast.c`，由同一个 `guest/build.sh` 构建。
它用全部 128 个 hart 验证自动发射端口：

```sh
qemu/build/qemu-system-lit \
    -M lit-soc -smp 128 \
    -kernel build/guest/broadcast.elf \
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

- 当前桥同一时刻只有一个打开的机器周期；vCPU helper 在机器锁上串行化模型的
  寄存器文件和 16 KiB 取指窗口。V 快照在 `M` 内部（`m->cycle`），不是
  进程级静态状态；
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

压力验证（早期记录；当前树已通过）：在 poweroff 修复之前，150 次
顺序 hello 加 64 次并发 hello 全部得到上面的输出和状态 13。修复之后，
30 次顺序 broadcast 加 100 次顺序 hello 全部以状态 13 退出。monitor 的
`info cpus` 枚举不了这 128 个 CPU，因为树外的 `lit` target 不在 QAPI 的
`SysEmuTarget` 枚举里；改用宿主线程数、`info registers` 和 `info mtree`。

M0.3 之前的验收条件记录：

- 输出和图状态与 Q1 相同；
- 通过 MMIO 启动 hart 1 正常工作；
- vCPU 调度顺序变化不改变 V 和 distance；
- 周期边界上停机的 hart 离开 A64 发射窗口（图提交全局仍写它的 V），不会卡死屏障；
- 一个客户机启动的 128 个 hart 都收到共享程序、各自改写自己的边，并通过
  poweroff 端口干净退出。

### Q3 —— 设备与可观测性

Q1 已经有 UART chardev 和干净的 poweroff，MMIO 仍留在模型里。Q3 增加 QEMU
侧的观察：用 monitor 命令或属性读出 PC、停机位、V 和 distance，可选地把五个
设备页做成 QEMU memory region 视图，同时保持模型权威。客户机退出码通过
machine 属性或日志报告；标准 QEMU 进程状态不携带任意 `0x600D`（Q1 会把它
截成 13）。

### Q4 —— 成熟与 Linux

性能工作可以在 128-vCPU 层增加取指窗口和并行安全周期。迁移和 savevm 不在
第一版范围；库的 `M`/`LitSoc` 状态是实例态，只有独立的 `lit_ooo` 模块是
进程级，QEMU 桥还需先能交接板级/设备状态。Linux 仍然排最后：它需要
EL0/EL1、4 KiB stage-1 MMU、PSCI、DTB 生成、16550 控制台和 QEMU VirtIO
转发、GICv3 和 FP/SIMD/BF16 兼容子集已经实现并有门禁。完整 AdvSIMD、
更广的 virtio 设备族仍未做；当前树没有验证过原版 Linux 启动。产品测试内核是定制构建、直接在目标硬件上跑，
不在本仓库的门禁里。

## 6. 必须诚实说明的限制

- 一条 C 模型 MMU、指令级锁步的 128 vCPU target 很难进 QEMU 主线。维护分支，
  并让 C 模型保持权威。
- 每指令一个屏障很贵。正确性优先；不要为了速度偷偷削弱周期定义。
- QEMU 只是一个宿主。原生 `lit_soc_*` 运行器仍然是退出码、精确 tick 和回归
  输出的基准。
- QEMU 的进程退出状态只有 8 位。客户机请求 `0x600D` 时得到状态 13；完整
  退出码只出现在原生运行器里。
- CPU 已有 EL0/EL1、4 KiB stage-1 MMU、架构定时器、banked GICv2、GICv3、
  PSCI、`CAS`/`LL-SC`、Linux 寄存器模式和 FP/SIMD/BF16 兼容子集。仍缺
  完整 AdvSIMD 和原版 Linux 启动验证。
- 同一个 `M` 的调用必须串行，但不同的 `M`/`LitSoc` 实例可以并存；只有独立
  的 `lit_ooo` 模块是进程级状态。多台 QEMU machine 超出第一版移植范围，
  因为 QEMU 桥持有单块板。

## 7. 非目标

- PCI、virtio 或 MMIO 的“LIT lane accelerator”；
- 把图寄存器藏进设备或模式开关；
- 树外 QEMU 插件假扮 CPU；
- 把 16 KiB 窗口说成哈佛结构；
- 第一版 QEMU 移植里跑 Linux 或发行版镜像。
