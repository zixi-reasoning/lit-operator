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
       │  第三层：LIT C     │
       │                   │
       │   LIT Machine     │
       │  VF 动态图/汉明    │
       │  lit flat F^64    │
       │  字节码 VM         │
       ├───────────────────┤
       │  第二层：Python 世界│
       │                   │
       │  world.py / install│
       │  Python 控制安装    │
       │  调用 C 引擎 litc  │
       ├───────────────────┤
       │  第一层：C init +  │
       │  Linux ABI         │
       │  原生系统调用       │
       └─────────┬─────────┘
                 │
            Linux Kernel
                 │
          物理硬件与驱动
                 │
        x86-64 / AArch64
```

第一层是 C `/init` + Linux ABI：进程、内存映射、文件描述符、时钟、设备；init 是 C，它负责挂载、early switch-root，然后进入 Python（install.py 装盘，或 world.py 系统世界）。Miniconda 是 Python 运行时，不是 LIT 接口。

第二层是 Python 世界：`world.py` / `install.py`。Python 控制控制台和磁盘安装，也可以在需要 LIT 计算时调用 C 引擎 `litc`。没有 Python LIT 接口。

第三层是 LIT C Machine：`lit_core.h` / `litc`，VF 动态图、严格小于汉明、lit flat 的 F^64、字节码 VM；没有 CPython。`litc --python` 摄入 Python 16 位 code unit 流，但它是 VF 状态路径，不是 CPython 语义解释器。

三层之间在同一进程地址空间内直接函数调用；没有网络协议、没有设备模拟器、没有 CM，也没有 Python 胶水。

### 两个傻子：物理字节码与高级字节码

第一个傻子是经典现代 CPU：64 位指令、32 位立即数/指令字段；所有操作系统都在它上面跑；它把一切拆成 64 位的加加减减。Python 要先把程序变成它能理解的低级字节码，所以慢到秒级。

第二个傻子是 LIT：只懂 Python 编译出来的巨大型字节码。Python 可以把整个函数对象、程序对象、整个程序（任何 16 位 code unit 流也是）变成字节码；LIT 在 64 位符号、65 步 strict-less 上界内把它穷出来，并且能并行（cluster 广播）。它是万能字节码傻子。

分工：LIT 执行高级字节码；CPU 通过 Linux 内核执行 LIT 的低级字节码。CPU 驱动 Linux 内核；内核是第一层算子层；上面是 C `/init` + Python 世界 + C 引擎。LIT 的接口只有 C：`lit_core.h` / `lit_core.c` 是代数核心，没有 CPython 依赖；`litc` 是纯 C 引擎（LIT 字节码，或 `--python` 摄入 Python 16 位 code unit）。init 是 C，它进入 Python 世界；Python 控制系统/安装，并在需要时调用 `litc`。没有 Python LIT 接口，没有 QEMU，没有 guest。两个傻子配合就是指令怪物：CPU 的墙钟时间下降，LIT 的 64 倍速 apply（lit flat 的 6 项图序列 F^64）把高级程序压成一次 apply；高性能计算不必上显卡。

这不是苹果独占：任何 x86 Linux 内核（upstream stable/master，或 `KERNEL_SRC`）拉下来，装上 LIT 算子、开一个用户态，第二个傻子就位；操作水平是苹果标准（KISS、傻瓜接口），不是苹果硬件。

**林纳斯的内核一行都不要改。** Linux 负责把用户态程序分发到所有物理设备、榨干硬件（林纳斯传信算法）；这一层已经玩了三十多年，不要去挑战。LIT 是代数处理器：VF 图 + strict-less 汉明 + 65 步 + lit flat 的 F^64 64× apply。产品宣纸就是：在 Linus 的内核上跑我们的代数结构，1+1>3、1+1>英伟达；墙钟绝对时间是唯一裁判。CPU 不是傻子——它是图灵机，GPU 也要过 CPU；显卡再快，CPU 跟不上也没用。

CPU 是主板调度器，所有物理设备都过它；CUDA GPU 可以插，CPU + GPU 1+1 打更大的；但 CPU 降频，整个主板和 wall-clock 都跟不上。LIT 的代数结构用物理晶振/石英/强钟（`CLOCK_MONOTONIC` 的 `_clock_word`）来 tick，不用任何模拟器的内部时钟；C init 进入 Python 世界，Python 拥有根文件系统，`litc` 是它调用的 C 引擎。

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
p2  其余 ext4    LITROOT    LIT 根（极简用户空间、Python、LIT、上游内核、
                            启动 initramfs）
```

没有 P3，没有 LITGUEST，没有 guest 镜像。U 盘就是一次性登陆艇：ISO 只带内核和 C LIT 引擎（lit_core + /lit + litc），不把宿主盘尺寸烘进介质。装到宿主机后，P1/P2 就是全部；C 引擎拥有 P2 文件系统。

安装器从同一份 rootfs 生成启动 initramfs，因此磁盘与镜像由构造保持一致。安装 GRUB 后只有一个 `Run LIT` 入口（默认 0），ISO 另有 install/live 双入口。ISO 安装入口带 `lit.install.erase=1`：无键盘、自动选唯一候选盘并擦盘，装完关机提示拔盘（避免再次启动安装器重复擦同一块盘）；手动 `lit.install` 仍需键入 `ERASE`。写入只发生一次。磁盘上没有 qcow2、没有 guest 盘、没有 QEMU。

启动入口是 C `/init`：内核把机器交给 init，init 挂载、early switch-root，然后进入 Python 世界（install.py 装盘，或 world.py 系统世界）；Python 需要 LIT 计算时调用 `litc`（C）。`lit.program` 可让 init 直接启动 C 引擎。`sysrq=0` 仍保留为内核安全参数。

这里的裸机部署指系统直接运行在物理主机上，不经过额外整机虚拟化。它仍然使用 Linux 内核，而非脱离操作系统运行。

### 上游内核与 C init/Python 世界

产品内核来自 upstream Linux，而不是 Fedora/Debian/Ubuntu 的内核：`build.sh` 拉最新 stable 或 Linus 的 master 夜更（也可用 `KERNEL_SRC` 指向已有源码树），用 `linuxLIT/kernel.config` 最小片段编译 `bzImage`，写入 `build/kver`。构建机或构建容器只提供 gcc/make、GRUB、xorriso 工具链；不复制发行版内核、config、补丁或 `/lib/modules`。

构建可以完全在 macOS 上完成：`stub.sh` 在 Linux x86_64 上原生构建，或在 macOS/ARM 上用 Docker/Podman 跑一个 Debian `linux/amd64` 构建容器（`linuxLIT/Containerfile`）。容器只是工具链，产品是 upstream Linux + C 核心（`lit_core.h`）+ `litc` + C init + Python 世界（world.py/install.py）；没有 Python LIT 接口。容器里的 Debian 不会被复制进产品，产品里没有 QEMU。内核源码拉到 `.linuxLIT/linux`（`KERNEL_REF=stable|master`，或 `KERNEL_SRC`）；容器构建默认 `LIT_MARCH=x86-64-v3`，i3 用 `x86-64-v2`，R9 上原生构建用 `-march=native`。

没有 P3/guest/QEMU 物理映射：P2 是 LIT 的 ext4 文件系统；P1 是 ESP。`Run LIT` 启动 C init -> Python 世界；没有 feed 路径、没有 TCG 控制台、没有 VFIO/IOMMU/guest 指令解码。LIT 计算引擎只有 C 核心（litc）。

内核裁剪的最高含义是：Linux 内核就是第一层算子层（cyber mapper），不是完整发行版；上面的入口是 C `/init`，它进入 Python 世界；LIT 接口是 C（`lit_core.h` / `litc`）。Python 控制系统和安装，需要 LIT 计算时调用 `litc`。没有 QEMU，没有 guest。`stub.sh` 可以把整条流水在一台 macOS 上打通（构建容器 + `--flash`），产物直接写 U 盘，R9 上量 ns。

### 无头 SSH agent（产品形态）

装好的 box 没有显示器，只有一根网线。内核 `ip=dhcp` 在任何用户态之前拿到地址；C init 把 `/proc/net/pnp` 的 nameserver 写进 `/etc/resolv.conf`。`world.py` 先启动 Dropbear（22），在串口打印 DHCP 地址，然后 exec Hermes。SSH 登录 shell 是 `/opt/lit/agent-shell`，连上直接是 `hermes --cli`；`ssh -t root@<box> /bin/sh` 仍然是裸 BusyBox shell。root 的一次性密码是 `lit`，首次登录后自己改。

BusyBox 是唯一的 shell/toolbox（单静态二进制、applet symlink）；Dropbear 是唯一 SSH 服务；Hermes 是 Python agent，不是 LIT 接口。镜像里的 `/root/.hermes` 是全新的，只带 `linuxLIT/SOUL.md`：温和、不骂人、按用户语言回答；不复制 Mac 的 `config.yaml`、历史、记忆和 `.env`。Hermes 源码保留 `.git`，被识别为 developer checkout，避免启动时 `uv sync`；依赖安装在 rootfs 的 Miniconda 里。

串口是本地屏幕；中文输入和显示在 Mac 终端完成（拼音 + UTF-8），box 只收发 UTF-8。

### CPU-first 与教育民主化

LIT 的默认部署是用户现有 CPU + 内存：不要求 CUDA/GPU/远程，i3 也应能跑出效果。第一台硬件门禁是 i3 级别机器，不是 R9。能在 CPU 上跑就绝不上 GPU；用现有内存玩现有规模。宿主工作集跟随 `MemTotal`，扩展/宿主用 `-march=native` 在目标机上构建；跨机时显式 `LIT_MARCH=x86-64-v2`（SSE4.2 下限）或 `x86-64-v3`（AVX2）。64×64 算子、每核一个算子、还是下到寄存器调度，是后续的工程优化（整数/线性规划/约束回归），不是新的数学核心。数学武器已经存在：VF 整数格迭代 + 状态空间迭代；产品要做的是把它变成人人可用的教育工具。

内存路径也按第一性原理：VF 状态就在 uint64 数组里；`ring_tick` 可对调用方提供的 mmap 原地倒序走，结果留在内存，成本 G 而不是 2G。未来把乘+popcount 放进内存 bank/近内存（PIM/SRAM CIM）时，VF 和 strict-less 语义不变，CPU 只发 tick、收 `d`。

`litc` 是通用入口：LIT 字节码，或 `--python` 摄入 Python 16 位 code unit 流；最多走 L+1 步（16 位字节码 17 步，64 位整程序 65 步）就在 d=0 停机。没有 per-program 接口，没有 Python API，没有额外 UI 代码，没有额外依赖。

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

显式 C 调用与 LIT 字节码是 LIT 的唯一执行路径；Hermes 作为 Python agent 在 world 层调用 `litc`，但 LIT 接口本身没有 Python API。选择性字节码接管已回退，不再作为后续方向。

系统的最终定位是：

**Lit 是一种以 Linux 为硬件运行底座、以 C 引擎为计算后端、以 Hermes Python agent 为世界入口的无头可编程计算环境。**

它既可以作为可直接部署的计算系统，也可以作为普通 Linux 环境中的计算加速服务。

其核心价值不在于替代 Linux 或 Python，而在于让 Li's Iter Typingball 所定义的计算机制，以独立、可移植、可验证的形式供实际程序调用。Hermes 是 agent，不是 LIT 接口；LIT 接口仍然是 C（`lit_core.h` / `litc`）。
