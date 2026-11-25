# Lit：基于极简 Linux 用户态与 Python 字节码的原生计算运行时

**项目名称：** Lit / LIT Machine

**计算引擎：** LIT — Li's Iter Typingball

**作者：** Li Tsz-kai（李籽溪）

**文档性质：** 系统架构设计与运行时接口规范

**设计定位：** 可部署于 Linux 板卡、通用计算机及计算服务节点的轻量级可编程计算后端。

## 一、工程概述

Lit 是一种面向通用硬件的专用计算运行环境。它采用极简 Linux 用户空间作为系统基础，以 Miniconda 提供 Python 解释器、包管理及依赖环境，并将 LIT Machine 作为原生计算后端直接集成到 Python 运行时中。

系统不要求独立的虚拟主板、完整的外设模拟体系，也不要求为不同处理器架构人工实现机器指令。

原生 C 算子库通过已有编译器分别构建为 x86-64、AArch64 等平台上的可执行代码。Python 提供程序组织、对象管理与任务入口，LIT Machine 则承担可识别计算任务的执行。

系统的基本目标是：

**让 Linux 管理硬件，让 Python 管理程序，让 LIT 管理计算。**

LIT 的计算语义不依赖特定处理器品牌。不同硬件平台可以实现同一套 LIT 运算接口，而无需改变用户的 Python 程序。

## 二、三层系统结构

整个系统采用三层用户空间组织方式，底层由 Linux 内核提供运行条件。

```text
             Lit
                 │
       ┌─────────┴─────────┐
       │   第三层：LIT     │
       │                   │
       │    LIT Machine    │
       │   C 原生算子库    │
       │                   │
       │    广播并行       │
       │    VF 动态图      │
       │    汉明归约       │
       ├───────────────────┤
       │  第二层：Python   │
       │                   │
       │     Miniconda     │
       │      CPython      │
       │    对象与缓冲区    │
       │    字节码执行接口  │
       ├───────────────────┤
       │ 第一层：Lit      │
       │                   │
       │   极简用户空间     │
       │   Linux ABI       │
       │   原生系统调用     │
       └─────────┬─────────┘
                 │
            Linux Kernel
                 │
          物理硬件与驱动
                 │
        x86-64 / AArch64
```

第一层负责提供必要的系统运行条件，包括进程、内存映射、文件描述符、线程、时钟和硬件设备访问。该层不承担 LIT 的计算语义。

第二层提供 Python 语言环境。Miniconda 主要用于环境部署与依赖管理，并不需要作为独立的常驻守护进程。实际计算任务由 CPython 解释器进程承载。

第三层是 LIT Machine。它通过原生扩展模块进入 Python 进程，并调用编译后的 C 算子执行计算。

三层之间不需要通过网络协议或完整设备模拟器通信，能够在同一个用户进程地址空间中进行函数调用与数据交换。

### 两个傻子：物理字节码与高级字节码

第一个傻子是经典现代 CPU：64 位指令、32 位立即数/指令字段；所有操作系统都在它上面跑；它把一切拆成 64 位的加加减减。Python 要先把程序变成它能理解的低级字节码，所以慢到秒级。

第二个傻子是 LIT：只懂 Python 编译出来的巨大型字节码。Python 可以把整个函数对象、程序对象、整个程序（QEMU 被实例化后的 16 位 code unit 也是）变成字节码；LIT 在 64 位符号、65 步 strict-less 上界内把它穷出来，并且能并行（cluster 广播）。它是万能字节码傻子。

分工：LIT 执行高级字节码；CPU 通过 Linux 内核执行 LIT 的低级字节码。CPU 驱动 Linux 内核；内核是第一层算子层；上面只有一个 ABI 用户态 `/init` + `/lit`（第二个傻子）；QEMU 只是 guest 的机器。两个傻子配合就是指令怪物：CPU 的墙钟时间下降，LIT 的 64 倍速 apply（lit flat 的 6 项图序列 F^64）把高级程序压成一次 apply；高性能计算不必上显卡。

这不是苹果独占：任何 x86 Linux 内核（upstream stable/master，或 `KERNEL_SRC`）拉下来，装上 LIT 算子、开一个用户态，第二个傻子就位；操作水平是苹果标准（KISS、傻瓜接口），不是苹果硬件。

**林纳斯的内核一行都不要改。** Linux 负责把用户态程序分发到所有物理设备、榨干硬件（林纳斯传信算法）；这一层已经玩了三十多年，不要去挑战。LIT 是代数处理器：VF 图 + strict-less 汉明 + 65 步 + lit flat 的 F^64 64× apply。产品宣纸就是：在 Linus 的内核上跑我们的代数结构，1+1>3、1+1>英伟达；墙钟绝对时间是唯一裁判。CPU 不是傻子——它是图灵机，GPU 也要过 CPU；显卡再快，CPU 跟不上也没用。

CPU 是主板调度器，所有物理设备都过它；CUDA GPU 可以插，CPU + GPU 1+1 打更大的；但 CPU 降频，整个主板和 wall-clock 都跟不上。LIT 的代数结构用物理晶振/石英/强钟（`CLOCK_MONOTONIC` 的 `_clock_word`）来 tick，不用 QEMU 的内部时钟；feed 时 QEMU 是 `-S` 暂停的，宿主在原地 tick guest RAM。

## 三、Python 执行入口

LIT 对外提供简洁的 Python 接口。

预期调用形式：

```python
import lit

machine = lit.litmachine(array)
result = machine.run()
```

`litmachine` 接收 Python 对象，分析对象所包含的数据与操作描述，为能够交给 LIT 执行的任务建立计算上下文。

内部执行分为三个步骤。

**第一步：对象接收与计算提取。**

CPython 负责提供对象引用、类型信息和程序执行上下文。

对于支持缓冲区协议的数组对象，LIT 可以读取数据缓冲区及其形状、元素类型、步长等描述信息。在满足连续性、对齐和生命周期要求时，可以采用零拷贝访问。

对于普通 Python 对象，则通过适配器提取可计算内容。无法识别或存在复杂动态语义的对象继续由 Python 原生执行。

**第二步：生成 LIT 计算序列。**

计算前端将可支持的操作转换成 LIT 内部操作表示。

例如：

```text
Python 对象 / 计算表达式
            │
       LIT 前端
            │
      数据类型检查
            │
       操作语义提取
            │
      LIT 内部指令流
            │
       C 算子执行器
```

内部操作表示应独立于 CPython 字节码版本。

这样即使 Python 解释器升级，LIT 的广播、VF 图与汉明归约语义也不必跟随解释器改变。

**第三步：执行与返回。**

LIT Machine 根据任务描述执行相应算子，直到执行序列抵达显式结束状态。

```text
LOAD
  │
BROADCAST
  │
VF_TRANSFER
  │
HAMMING_REDUCE
  │
HALT
  │
RETURN
```

上述操作是拟定的 LIT 内部表示，不是 CPython 原有操作码。

任务完成后，LIT 将结果交还 Python。返回值可以是新的 Python 对象，也可以是对原有缓冲区的受控引用。

## 四、Python 字节码执行机制

LIT 通过一个显式入口取得 Python 计算任务：`lit.operator`。

CPython 已把源码编译为字节码，代码单元统一为 16 位（3.11+ 的内联缓存也是 2 字节单元）。一个代码单元直接作为一个 LIT 变量：操作码进入 V，同一张 VF 图在每个变量上运行，整条流广播到 1024 个 lane。没有宽度搜索、没有打包、没有分类器，也没有 CPython 回退路径。

```python
r = lit.operator(lambda x: x * 6)   # 或 fn.__code__、co_code
r.words, r.state, r.distances
```

函数、代码对象与原始字节是同一个入口。ELF 路径与活动进程号是调试用的整程序喂养路径，不是启动路径。程序不被解码。

帧求值接管（takeover）已于 2026-11-24 回退：帧求值是 CPython 的内部调度，不是 ABI。LIT 只作为最终执行 ABI 存在，不安装 `_PyInterpreterState_SetEvalFrameFunc`，不实现小型求值器。

## 五、LIT 原生计算内核

LIT Machine 以 C 语言实现三类核心算子。

### 广播并行

将同一计算操作分发至多个逻辑计算簇，在独立的数据状态上执行。

计算簇数量由运行时配置决定，不必与宿主机物理 CPU 核心数量一致。

### VF 动态图

通过动态连接关系组织计算单元之间的数据竞争与搬运。

执行器管理源节点、目标节点、连接关系及冲突处理规则。实现上可以采用稀疏图表示，避免直接构造规模巨大的稠密连接矩阵。

### 汉明归约

对离散状态执行**严格小于**的加权汉明归约：只数 `old` 中 1→0 的位
（`old & ~new`），不数 0→1；整数格迭代只有严格小于，没有 `<=`，
所以没有自连接环。归约用于状态比较、目标追踪及迭代停止判定。

三类算子共同构成 LIT 的计算语义：

\[
\boxed{
\mathcal L=
\{
B_{\mathrm{broadcast}},
F_{\mathrm{VF}},
H_{\mathrm{reduce}}
\}
}
\]

### lit flat：6 项图序列

VF 映射 \(F(V)_i=V_{s_i}g_i\) 在复合下封闭：

\[
(G\circ F)(V)_i=V_{s_{r_i}}\,g_{r_i}h_i
\]

所以复合后仍然只是同一组 `src`/`gain` 数组：`src'[i]=src_F[src_G[i]]`，
`gain'[i]=gain_F[src_G[i]]*gain_G[i]`。

机器端把这张图封装成 **6 项图序列**：\(F^2,F^4,F^8,F^{16},F^{32},F^{64}\)，
由局部递推 \(G_{i+1}=G_i\circ G_i\) 得到。6 是最优操作，不准动；6 是
静态常量（`LIT_FLAT`），不准动。一次 tick 应用第 6 项 \(F^{64}\)。这是把
函数复合**堆化**成 6 项数组，不是浮点数幂运算，也不是嵌套 Machine 或栈
递归。Python 端与系统端不变；`lit.operator` 仍是唯一的傻子接口。

\(2^6=64\)；L=64 时停机上界 \(H=L+1=65\)，6 层正好落在 64/65 边缘。
\(P=F^H\) 幂等（\(P\circ P=P\)），饱和后是零映射，可压缩。一次 tick 给出
最终状态与一次 64 步汉明，不保留中间逐 tick 的 \(d\) 轨迹。

LIT 的核心知识产权集中在这些算子的语义、数据结构、执行组织及其实现，而不在重复实现普通处理器的标准机器指令。

## 六、内存与对象模型

Lit 不要求 Python 对象全部转换成某一种统一数组。

它为不同对象提供不同的数据访问路径。

对于 NumPy、内存视图或其他支持缓冲区协议的数据结构，可在满足条件时访问其原生数据缓冲区。

对于列表、字典、自定义类等对象，LIT 通过对象适配器建立可计算的数据表示。适配所需的转换、复制与对象管理成本必须计入执行开销。

对象类型并不自动决定其能否加速。实际加速对象是其内部能够转换为 LIT 算子的计算任务。

内存管理由 Linux 与 CPython 共同提供基础支持。LIT 则负责其计算缓冲区、任务状态、内部寄存器表示和临时图结构。

运行时必须保证缓冲区生命周期、写入权限、线程安全及返回结果的一致性。

## 七、部署方式

Lit 支持两类主要部署场景。

### 整机独占部署

安装器从一个只存在于内存的安装 initramfs 运行（GRUB 入口 `Install LIT (erase this disk)`，内核参数 `lit.install=DEV|auto`）。它把整块磁盘重建为：

```text
p1  1 GiB vfat   LITEFI     EFI 系统分区（GRUB，回退路径 BOOTX64.EFI）
p2  固定 ext4    LITROOT    LIT 根（极简用户空间、Python、LIT、上游内核、
                            启动 initramfs、guest 镜像）
p3  其余 raw     LITGUEST   唯一交给 QEMU 的整块 SATA/AHCI 盘
```

U 盘就是一次性登陆艇：ISO 只带内核和 LIT 怪兽（rootfs ≈1.3G，ISO ≈2G），不把宿主的 P3 尺寸烘进介质。装到宿主机后，P1/P2 很小，P3 = 宿主整盘剩余（1TB、800TB 都一样）；`stub.sh --disk` 才生成自含的成品系统盘（P3 按 `--system-size`）。

P1/P2 是隐藏的 LIT 领地；P3 不格式化、不挂载，作为一整块 AHCI/SATA 盘交给 QEMU。guest 安装器只看到 P3，可以自己分区、格式化、装系统；它看不到 P1/P2，也看不到系统盘全貌。只有根暴露文件存在时，P2 才以只读 SATA 整盘附加给 QEMU，并把 lit-operator 窗口追加到冻结 feed；默认不暴露。

安装器从同一份 rootfs 生成启动 initramfs，因此磁盘与镜像由构造保持一致。安装 GRUB 后有 `Run LIT`（默认 0）和（存在 guest 镜像时）`Install guest OS in QEMU`；ISO 另有 install/live 双入口。ISO 安装入口带 `lit.install.erase=1`：无键盘、自动选唯一候选盘并擦盘，装完关机提示拔盘（避免再次启动安装器重复擦同一块盘）；手动 `lit.install` 仍需键入 `ERASE`。写入只发生一次。磁盘上没有 qcow2，也没有 `/var/lit/LITFS9.img`：guest 盘就是 P3 分区本身。

启动输入不被 PID 1 读取：`/init` 忽略终止类信号，内核参数带 `sysrq=0`；guest 的串口控制台由 QEMU 子进程继承。开机按键不能离开 nanny。

这里的裸机部署指系统直接运行在物理主机上，不经过额外整机虚拟化。它仍然使用 Linux 内核，而非脱离操作系统运行。

### 上游内核与物理映射

产品内核来自 upstream Linux，而不是 Fedora/Debian/Ubuntu 的内核：`build.sh` 拉最新 stable 或 Linus 的 master 夜更（也可用 `KERNEL_SRC` 指向已有源码树），用 `linuxLIT/kernel.config` 最小片段编译 `bzImage` 和模块，写入 `build/kver`。构建机或构建容器只提供 gcc/make、GRUB、QEMU 工具链；不复制发行版内核、config、补丁或 `/lib/modules`。

构建可以完全在 macOS 上完成：`stub.sh` 在 Linux x86_64 上原生构建，或在 macOS/ARM 上用 Docker/Podman 跑一个 Debian `linux/amd64` 构建容器（`linuxLIT/Containerfile`）。容器只是工具链，产品仍然是 upstream Linux + Miniconda + QEMU + LIT；容器里的 Debian 不会被复制进产品。内核源码拉到 `.linuxLIT/linux`（`KERNEL_REF=stable|master`，或 `KERNEL_SRC`）；容器构建默认 `LIT_MARCH=x86-64-v3`，i3 用 `x86-64-v2`，R9 上原生构建用 `-march=native`。64G U 盘的系统盘大小由 `--system-size` 或闪存盘自动决定。

物理映射：P3 通过 AHCI/SATA 作为整块盘交给 QEMU；根暴露时 P2 作为只读整盘；CPU 用 KVM `-cpu host` 和全部逻辑核，把整个物理 CPU 特征集交给 guest（无 KVM 时才退回 TCG `-cpu max`）。物理设备走 VFIO 直通：`/init` 扫描全部 PCI endpoint，把磁盘控制器的 IOMMU group 留在宿主，其余绑到 `vfio-pci` 原样交给 QEMU（真 APU/GPU/NIC/USB，不是模型）；唯一隔离是磁盘——guest 只看到 LITGUEST 整盘。feed 模式设备留在宿主（htop 面板要控制台），`lit.devices=host` 可关。不做 9p/virtiofs 文件共享，不用阉割 CPU，不做第二套计算引擎。

内核裁剪的最高含义是：Linux 内核就是第一层算子层（cyber mapper），不是完整发行版；上面只有一个 ABI 用户态 `/init` + `/lit`，负责把 LIT 这个赛博字节码大怪物跑起来，QEMU 只是 guest 的机器。不接不必要的外设，不复制发行版包装；guest 的 Arch/Alpine 与宿主无关，P3 是 OS-agnostic 的整盘。`stub.sh` 可以把整条苹果流水在一台 macOS 上打通（构建容器 + `--flash`），产物直接写 64G U 盘，R9 上量 ns。

### CPU-first 与教育民主化

LIT 的默认部署是用户现有 CPU + 内存：不要求 CUDA/GPU/远程，i3 也应能跑出效果。第一台硬件门禁是 i3 级别机器，不是 R9。能在 CPU 上跑就绝不上 GPU；用现有内存玩现有规模。guest 大小跟随 `MemTotal`，扩展用 `-march=native` 在目标机上构建；跨机时显式 `LIT_MARCH=x86-64-v2`（SSE4.2 下限）或 `x86-64-v3`（AVX2）。安装器 QEMU 内存跟随宿主而不是硬编码服务器规格。内核 config 同时带 `KVM_AMD` 和 `KVM_INTEL`。64×64 算子、每核一个算子、还是下到寄存器调度，是后续的工程优化（整数/线性规划/约束回归），不是新的数学核心。数学武器已经存在：VF 整数格迭代 + 状态空间迭代；产品要做的是把它变成人人可用的教育工具。

内存路径也按第一性原理：guest RAM 就是状态，`ring_tick` 直接在其 mmap 上倒序原地走，结果留在内存，成本 G 而不是 2G；`lit.feed.compact=1` 只是保留旧的 RAM+BIOS/ROM+operator 平铺窗口做对比。未来把乘+popcount 放进内存 bank/近内存（PIM/SRAM CIM）时，VF 和 strict-less 语义不变，CPU 只发 tick、收 `d`。

测试面板也不自己画：`Run LIT (feed)` 的 `lit.feed.panel=1` 让 PID 1 直接拉起 htop/top。`lit` 的通用入口是 `lit.operator`（callable/code/bytes/ELF/PID）；`lit /usr/bin/htop` 把 htop 当数据喂给算子，最多走 L+1 步（16 位字节码 17 步，64 位整程序 65 步）就在 d=0 停机。没有 per-program 接口，没有额外 UI 代码，没有额外依赖。

### 计算加速服务

在已有 Linux 服务器上，安装 Miniconda 与 LIT 原生扩展，通过常驻 Python 进程承接计算任务。

这种模式可以对外提供 Python 接口，也可以在其上构建进程间通信或网络服务接口。

服务端使用宿主 CPU 的真实计算资源执行 LIT 算子，不要求具有 LIT 专用物理芯片。

两种部署方式共享相同的上层接口与核心计算语义。

## 八、可移植性与硬件演进

LIT Machine 的计算语义与具体机器代码分离。

同一套 C 算子可以针对不同宿主架构重新编译：

```text
             LIT 算子源码
                   │
             原生编译器
                   │
        ┌──────────┴─────────┐
        │                    │
     x86-64               AArch64
        │                    │
        └──────────┬─────────┘
                   │
              LIT Runtime
                   │
              Python API
```

在软件部署阶段，LIT 的并行执行最终由宿主硬件承担。广播语义和计算簇数量不必直接对应真实物理执行单元。

未来如果存在 LIT 专用硬件，可在保持上层 Python 接口的情况下增加新的计算后端。

软件运行时可作为功能参考实现，但不自动代表专用硬件的周期精度、物理带宽或能耗表现。

## 九、性能评估

系统评测应覆盖以下方面：

一是 Python 到原生算子的调用开销，包括对象检查、缓冲区取得、任务转换和结果返回。

二是广播算子在不同计算簇规模与宿主线程数量下的吞吐量。

三是 VF 动态图在不同连接稀疏度、竞争强度和数据搬运规模下的执行开销。

四是汉明归约的吞吐量、目标判定正确性及迭代停止行为。

五是系统级表现，包括冷启动时间、常驻内存、计算墙钟时间和运行波动。

应以相同硬件上的普通 Python、NumPy 或其他适当原生实现作为基线，分别报告纯计算时间与端到端耗时。

不能仅凭系统用户空间较小，推断计算任务一定更快。

## 十、工程边界与最终定位

Lit 不以重新实现完整的 Python 解释器、通用 CPU 指令集或传统 Linux 发行版作为核心目标。

其研发工作集中在三个方面：建立稳定的 Python 计算入口，实现独立的 LIT 原生算子语义，以及使同一运行时能够部署到不同 Linux 硬件环境。

显式 Python 调用与 C 算子集成是唯一的执行路径；选择性字节码接管已回退，不再作为后续方向。

系统的最终定位是：

**Lit 是一种以 Linux 为硬件运行底座、以 Python 为程序入口、以 LIT Machine 为专用计算后端的轻量级可编程计算环境。**

它既可以作为可直接部署的计算系统，也可以作为普通 Linux 环境中的计算加速服务。

其核心价值不在于替代 Linux 或 Python，而在于让 Li's Iter Typingball 所定义的计算机制，以独立、可移植、可验证的形式供实际程序调用。
