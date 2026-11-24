# LIT SoC：x86-64 嵌套架构

> 统一命名：**LIT SoC**。一个 LIT SoC 由 n 个 **LIT vCPU（LIT core）** 组成；
> 一个 LIT vCPU 默认由 **32 个计算簇（compute cluster）** 组成；一个计算簇
> 就是一组 **32 个 64 位寄存器槽**。广播只发生在 vCPU 内的计算簇之间；
> vCPU 之间不广播，它们通过共享 UMA 和 SoC 设备协作。
> **`cluster_count` 和 `vcpu_count` 都是运行时可配置的**，32/4 只是产品默认值。

## 1. 层级

```text
LIT SoC
├─ LIT vCPU 0
│  ├─ cluster 0   32 × 64-bit registers
│  ├─ cluster 1
│  ├─ ...
│  └─ cluster 31
├─ LIT vCPU 1
│  └─ ...
└─ LIT vCPU n-1
```

- 默认 `vcpu_count = 4`，硅目标 128；宿主可以在初始化时改成别的值。
- 默认 `cluster_count = 32`，宿主可以按 vCPU 配置；硅目标也是 32。
- 每个 vCPU 有自己的一条指令流、一个共享 PC、一个组停机位。
- vCPU 之间没有广播、没有锁步、没有共享 PC；它们是 SoC 里的独立核心。
- 所有 vCPU 共享同一块 **8 GiB 单 die UMA** 和 SoC 设备；需要更大内存时
  以 8 GiB die 为颗粒叠 N 颗（N × 8 GiB），不把单颗 die 做成可变大小。

## 2. 计算簇（register cluster）

```c
#define LIT_N 32              /* 产品默认 cluster_count，不是运行时上限 */
#define LIT_CLUSTER_REGS 32

typedef struct {
    uint64_t r[LIT_CLUSTER_REGS];
} LitCluster;
```

一个计算簇就是一组寄存器，不是一个小核：

- 没有独立 PC、没有独立调度、没有独立异常上下文。
- `cluster_count` 个计算簇共享 vCPU 的 PC 和指令流；每周期收到同一条
  x86-64 指令。默认 32，可配置。
- x86-64 的寄存器映射建议：
  - `r[0..15]`：RAX、RBX、RCX、RDX、RSI、RDI、RBP、RSP、R8..R15；
  - `r[16..31]`：SIMD/控制/暂存槽（可按 AVX-512 的 32 个向量寄存器规划）；
  - 图固定使用 `r[0..3]`：`V`、`src`、`gain`、`weight`。
- 宿主也可以不把寄存器放在 `LitCluster` 里，而通过 `LitClusterOps` 把
  `CPUX86State` 的寄存器接进来；两种方式语义相同。

## 3. 三主张

### 3.1 VF 动态图

图就在计算簇的寄存器里：

```text
r[0] = V[i]        势能
r[1] = src[i]      源簇
r[2] = gain[i]     映射增益
r[3] = weight[i]   汉明权重
```

每个周期：

```text
V_next[i] = oldV[src[i]] * gain[i]
```

全部读取来自旧的 `V` 快照；`cluster_count` 个簇全局提交；加权汉明距离：

```text
d = sum_i weight[i] * popcount(oldV[i] xor V_next[i])
```

写 `r[1]` / `r[2]` 就在下一个周期重连图。没有模式位、没有图 MMIO 页、
没有宿主 commit 调用。Linux 模式把图移到 `g_v/g_src/g_gain/g_weight`
影子槽，`r[0..3]` 让给 x86 ABI。

### 3.2 广播

- **广播在 vCPU 内的 `cluster_count` 个计算簇上做**：一个共享 PC，每周期
  把同一条 x86-64 指令发给全部计算簇，每个簇用自己的寄存器执行。
- 组停机是原子的：最后一拍全部簇同时停；没有 per-cluster PC、提前
  停机、等待或时间锁。
- **vCPU 之间不广播**。vCPU 0 和 vCPU 1 各有自己的 PC；它们只在内存和
  设备层面交互。
- `lit_original_run()` 把三步写死成一个傻瓜循环：

```text
广播 issue(ctx) 一次（对全部计算簇）
-> VF 过渡（V_next[i] = oldV[src[i]] * gain[i]）
-> 提交（写回 V，累加汉明 d）
```

用户只调 `lit_original_run()` 或 `lit_original_step()`，不手动调用
begin/commit；三阶段是内部实现。

### 3.3 汉明规约

`distance_hamming()` 是精确的整数加权汉明，不是启发式、不是采样：

```c
uint64_t distance_hamming(const uint64_t *a,
                          const uint64_t *b,
                          const uint32_t *w,
                          uint32_t cluster_count);
```

`d = 0` 是固定点；收敛证书在机器外，机器只提供有限状态、精确距离和
有序周期。

## 4. 数据结构

```c
/* 宿主提供的存储；cluster_count 是运行时配置 */
typedef struct {
    uint32_t cluster_count;
    LitCluster *cluster;   /* [cluster_count] */
    uint64_t *g_v, *g_src, *g_gain, *g_weight; /* [cluster_count] */
    uint64_t *old_v, *next_v;                  /* [cluster_count] */
    uint32_t *old_w;                           /* [cluster_count] */
} LitOriginalConfig;

typedef struct {
    LitCluster *cluster;
    uint64_t *g_v, *g_src, *g_gain, *g_weight;
    LitCycle cycle;           /* 旧 V 快照 + next V，数组由宿主提供 */
    LitClusterOps cluster_ops;
    void *cluster_ctx;
    uint64_t pc;              /* 一个共享 PC */
    uint64_t distance;        /* 上一次提交的加权汉明 */
    uint32_t cluster_count;   /* 运行时簇数 */
    uint32_t id;
    uint8_t halted, done, linux_mode, graph_identity;
} LitOriginal;                /* sizeof = 128 字节；存储全由宿主提供 */
```

- `LitOriginal` 是 **LIT vCPU / LIT core**；它只持有指针，不分配存储。
- `LitClusterOps` 是商品寄存器接缝；为 `NULL` 时使用 `cluster[]`。
- 默认 32 簇时，每 vCPU 存储约
  `32 × (256 + 32 + 16 + 4) + 128 = 9,984` 字节。
- `LitSoc` 是逻辑容器，vCPU 数和存储都由宿主提供：

```c
typedef struct {
    LitOriginal *vcpu;   /* [vcpu_count] */
    uint32_t vcpu_count; /* 产品默认 4，硅目标 128，可配置 */
    uint8_t *ram;        /* 8 GiB 单 die UMA，宿主提供；可叠 N 颗 */
    uint64_t ram_size;
    uint32_t soc_id;
} LitSoc;                /* sizeof = 40 字节；vCPU 数组由宿主分配 */
```

`lit_soc_init(&soc, vcpu, vcpu_count, ram, ram_size, soc_id)` 绑定 vCPU
数组和 UMA；每个 `LitOriginal` 仍由宿主单独初始化。`vcpu_count` 就是
暴露给 QEMU machine 的定制点。

## 5. QEMU x86 注册（已观察原型）

`-cpu lit` 是 QEMU `max` CPU 模型的 QOM 子类：

```c
struct LITX86CPU {
    X86CPU parent_obj;                       /* cluster 0 */
    X86CPU cluster[LIT_X86_MAX_CLUSTERS - 1]; /* 隐藏簇，完整 X86CPU 布局 */
    LitOriginal lit;                         /* 共享 PC、组停机、图、汉明 */
    /* g_* 影子图、周期 scratch、cluster_count */
};
```

- 每个隐藏簇是完整 `X86CPU`，所以 `env_cpu()` / `env_archcpu()` 和
  softmmu helper 都拿到有效布局；每簇有自己的 TLB。
- 注册仍是标准 QOM `TypeInfo`；`CPUClass::lit_exec_tb` 是新增的通用
  TB 执行钩子，只有 LIT CPU 安装它。
- `LitClusterOps` 把 `LIT_GRAPH_*` 映射到 `CPUX86State->regs`：

```text
LIT_GRAPH_V      -> regs[R_EAX]
LIT_GRAPH_SRC    -> regs[R_EBX]
LIT_GRAPH_GAIN   -> regs[R_ECX]
LIT_GRAPH_WEIGHT -> regs[R_EDX]
```

- QOM 属性 `cluster-count` 已接通（实测 8 簇）和 `linux-mode` 已接通；
  原型数组上限仍是 `LIT_X86_MAX_CLUSTERS = 32`，原创层支持运行时 count。
- `lit-soc` machine 已实现：继承 microvm，默认 CPU 类型 `lit`、默认
  12 个 LIT vCPU、8 GiB UMA；`-smp N` 改 vCPU 数。machine 创建多个
  `LITX86CPU`，**不做 vCPU 间广播**。
- `lit` 是 CPU 型号，不绑定 `lit-soc`：`-M q35 -cpu lit` 可直接把 LIT
  CPU 传给标准 q35；已观察 `model=lit`、`cluster-count=8`、`-smp 2`。
  `lit-soc` 只是带默认值的便利 machine。

## 6. 执行循环

QEMU 的**精确模式**用 `one-insn-per-tb=on` 让每个 TB 只含一条 x86-64
指令；Ubuntu VM 脚本为吞吐关掉了它，图改为每 TB 提交一次。每个 TB：

```text
1. lit_x86_cycle_begin：图快照 + VF 过渡
2. 在 lane 0 和 31 个隐藏簇上各执行同一个 TB 一次
3. lit_x86_cycle_commit：写回 V，累加汉明 d
```

- 商品指令由 QEMU TCG 翻译；LIT 不手写 x86 语义。
- 固件窗口（`<1 MiB`、OVMF DXE `0x00800000..0x00c00000`、pflash
  `>=0xFFC00000`）只在 cluster 0 执行；guest 的其他地址（GRUB/Linux）
  才广播到全部计算簇。
- 原生 LIT guest 和 Linux 模式都执行全部计算簇；**vCPU 是监督粒度**，
  不再只盯 cluster 0（2026-11-24 用户决定）。
- `lit_original_run()` / `lit_original_step()` 仍是独立宿主的傻瓜循环；
  QEMU 钩子直接调用 begin/commit，因为 TB 执行就是那一拍 issue。
- 组停机：最后一拍所有簇停，仍提交该拍一次，然后 `done`。
- vCPU 之间不共享循环；未来 n 个 vCPU 可以并行推进。

## 7. 已观察与未实现（不糊弄）

**已观察（2026-11-24，QEMU x86 原型）**：以下输出来自当时的 dev-only
探针；探针已按“只留产品”的要求删除，证据保存在
`memory/status.md`，不是现在可直接复现的测试命令。

```text
lit: cpu0 200 cycles, clusters=32, d=2, pc=100019, hidden_exc=0
lit: cpu0 cluster  0 rax=1043 rbx=9500
lit: cpu0 cluster  1 rax=1044 rbx=9500
...
lit: cpu0 cluster 31 rax=1062 rbx=9500
```

- 一个 32 位 multiboot guest 在 `-cpu lit` 上运行；每个簇的 `%eax`
  从不同初值开始，200 拍后正好相差簇号。
- guest 含一条 RAM store（走 softmmu helper），说明隐藏簇的
  `CPUState`/TLB 路径可用。
- `d=2` 来自影子图的一热环（`src=(i+1)%32`, `gain=1`）。
- `-cpu lit,cluster-count=8` 已观察：输出只有 8 个簇，`%eax` 为
  `0x1043..0x104a`。
- `-M lit-soc` 默认 4 个 `model=lit` vCPU、8 GiB UMA；`-smp 2` 的
  `info cpus` 显示 2 个 LIT vCPU。
- `-M q35 -cpu lit` 已观察：q35 上仍是 `model=lit`，`cluster-count=8`
  和 `-smp 2` 都正常。
- 组 port I/O 已观察：32 簇执行同一条 `outb $0xE9`，debugcon 每簇组只
  产生 1 字节（67 字节），不是 32 倍。
- 组 MMIO 已观察：APIC ID 读 1 次、guest ICR 写（IPI 请求）1 次、
  IOAPIC IOREGSEL/IOWIN 各 1 次，全部是 `cpu 0`；隐藏簇（`cpu 1001+`）
  没有重复事务。cluster 0 做一次，隐藏簇重放读值、跳过写。
- `linux-mode=on` 也执行整个 vCPU；vCPU 是监督粒度，不再只盯 cluster 0。
- 隐藏簇的中断被屏蔽，隐藏簇异常用每簇 `sigsetjmp` 捕获，不逃出 vCPU；
  除零测试中 1240 次隐藏 `#DE` 被丢弃，cluster 0 正常跑完 200 拍。

**不是 Linux。** Linux 由用户决定，当前没有尝试或声称。

**仍未实现**：

- 任何 Linux、Ubuntu 或桌面启动。APIC MMIO/IPI 组语义和 MMIO 设备组
  过滤已实现；剩下的是把组语义放进真实 Linux 启动里验证。

## 8. 命名

- 机器：**LIT SoC**
- 核心：**LIT vCPU / LIT core**
- 单元：**计算簇 / compute cluster / register cluster**
- 商品层：**x86-64 QEMU**（外部依赖，不 vendor）
- 不再使用 A64、flat table、A64 SoC、QEMU-A64 等旧命名。

## 9. 本机最优配置（2026-11-24）

实测物理机：AMD Ryzen AI 9 HX 370（Zen 5），12 核/24 线程，最大 5.158 GHz，
AVX-512（含 VPOPCNTDQ/BF16），2×16 GB DDR5-5600（理论 89.6 GB/s），
1 TB NVMe。

| 项 | 最优值 | 依据 |
|---|---|---|
| `cluster_count` | **32 / vCPU** | 32 簇 = 4 个 512-bit ZMM/guest 寄存器；8 KiB/vCPU 放得进 48 KiB L1d；32 槽正好是图和 Hamming 的槽数 |
| `vcpu_count` | **12** | 12 物理核，一个重 vCPU 一核；另外 12 个 SMT 兄弟留给 VMM/IO |
| 总计算簇 | **384** | 12 × 32 |
| UMA | **8 GiB** | 8 GiB die 颗粒；8 GiB / 12 = 682.67 MiB/vCPU |
| 磁盘 | **256 GB** | 1 TB NVMe 划出，余量给镜像/快照 |
| LIT 虚拟主频 | **2.4 GHz** | 产品目标；宿主实际全核频率另算 |

带宽诚实口径：

```text
LIT 2^8 B/cycle × 2.4 GHz   = 614.4 GB/s 理论
LIT 2^8 B/cycle × 5.158 GHz = 1,320.4 GB/s 理论
物理 DDR5-5600 双通道        = 89.6 GB/s 理论（实际约 70–80）
比值                         = 6.86× / 14.74×
2.4 GHz 下物理 DRAM 只够      ≈ 37.3 B/cycle
```

结论：32/12 是按**核、L1 和 AVX-512**选出的最大吞吐配置；2^8 B/cycle 是
硅片/虚拟峰值，这台机器的 DRAM 兑现不了。内存密集负载会被物理带宽卡住，
不能把 614.4 GB/s 当本机实测承诺。

GRUB 直启规划：黑白菜单显示 **LIT**（`terminal_output console`，
`menu_color_normal=white/black`，`menu_color_highlight=black/white`）；
GRUB 用 multiboot2 加载 `lit.elf` 裸金属 VMM，VMM 取 E820/ACPI，
初始化 12 vCPU、8 GiB UMA、256 GB NVMe 分区，再引导 guest。Linux 由
用户决定，当前只是规划。
