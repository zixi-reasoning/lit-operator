# LIT 设计（因果）

## 1. 形式核心

```text
S = (X, F)
T = (S, d)
A(t+1) = F(A(t))
```

`S` 是离散迭代系统，`F` 是演化，`d` 是距离。机器只实现这个迭代：
有限状态、精确距离、有序周期。**收敛证书在机器外**——没有证明器、
模式位、特殊指令、MMIO 页或宿主 commit 调用。不要给公式加没有的东西
（transformer、反向传播、注意力、大矩阵花活）。

第 24 章定理：条件性 `N ≤ δ0 + 1`；一步坍塌是 `δ1 = 0` 的特例；
NP 是结构统一，不是 P/NP；`L = 32` 是名字长度，不是寄存器数。

## 2. 层级与计数

```text
LIT SoC
└─ vcpu_count × LIT vCPU（默认 4，硅目标 128）
   └─ cluster_count × 计算簇（默认 32）
      └─ 32 × 64 位寄存器槽
```

- 计算簇没有独立 PC、调度或异常上下文；一个 vCPU 的 `cluster_count`
  个簇共享 PC 和指令流。
- vCPU 有独立 PC，不广播、不锁步；共享 UMA 和 SoC 设备。
- `cluster_count`、`vcpu_count` 运行时配置；槽索引用模 `cluster_count`。
- 产品默认 4/32；硅目标 128/32 = 4,096 簇；本机规划 12/32 = 384 簇。

## 3. V/F 图

图住在计算簇的寄存器文件里（x86 商品层映射）：

```text
r[0] = V        -> EAX
r[1] = src      -> EBX
r[2] = gain     -> ECX
r[3] = weight   -> EDX
```

每拍：

```text
V_next[i] = oldV[src[i]] * gain[i]
d = sum_i weight[i] * popcount(oldV[i] xor V_next[i])
```

- 所有读都来自上一拍的 `V` 快照；所有 `cluster_count` 个槽全局提交。
- 每个槽恰好一条入边。存 `src[]`/`gain[]` 两个数组，而不是 N×N 稠密
  矩阵——这是**二分图线性化**（信奥赛的边表/下标技巧），不是“变成了
  二分图”。`O(N²)` 存储变 `O(N)`，零系数不存。
- 写 `src`/`gain` 在下一拍自动重连；没有模式位、MMIO 图页或宿主重连
  调用。重连是 CPU 特性，不是用户端口。
- 扇入 ≥ 2 结构上不可能：边不是边表项，而是槽自己的 `(src, gain)`；
  第二条边只会覆盖。扇出允许；轨迹可以合并（`F` 不必单射，`gain=0`
  坍塌），那是吸引子/不动点，不是接线冲突。
- Linux 模式把图搬到 `g_v/g_src/g_gain/g_weight` 影子槽，
  `r[0..3]` 保持普通 x86 寄存器；图仍每拍推进。模式只由宿主选择，
  guest 不能切换。

## 4. 广播

- **广播在 vCPU 内部，跨它的 `cluster_count` 个计算簇**：一个共享 PC，
  每拍把同一条 x86-64 指令发给所有簇，各自用自己的寄存器执行。
- 组停机原子：最后一拍所有簇一起停；没有 per-cluster PC、提前停机、
  等待、超时或时间锁。
- 用户**不能手写广播**。它是硬件每拍的自动指令端口，不是指令、寄存器、
  MMIO 页、API 或模式。
- **vCPU 之间不广播。** vCPU 0 和 vCPU 1 各有 PC，只通过内存和设备
  交互。

## 5. 三步傻瓜循环

`lit_original_run()` / `lit_original_step()` 把三步写死：

```text
broadcast issue（所有簇一条商品指令）
-> VF transition（V_next[i] = oldV[src[i]] * gain[i]）
-> commit（写 V，累加加权汉明 d）
```

正常宿主只调用 `run()` 或 `step()`；`cycle_begin()`/`cycle_commit()`
是 QEMU 细粒度胶水用的内部阶段，不是用户编程面。组在边界已停机就不开
新拍；组在拍中停机，这一拍仍然全局提交一次，然后 `done` 升起。

## 6. 实现边界

- 原创层纯 C11、静态、无分配器、无 `main`、无宿主 I/O；商品指令语义
  全部属于 QEMU。
- 不手写商品指令解码器或平坦 opcode 表；缺形式就补 QEMU 侧或回退到
  QEMU 执行。
- 产品不加 RTL/HDL、Verilog/SystemVerilog、测试台、vendor 板卡模型或
  `sw/` 之外的构建系统。
- 文档英文/中文镜像；`docs/{cn,en}/x86-soc.md` 是当前架构说明。
