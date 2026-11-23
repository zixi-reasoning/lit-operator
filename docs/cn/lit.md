# LIT：一个离散迭代小工具

[English](../en/lit.md)

## 这是什么

LIT不是模型，也不是算法库。它就是一个循环：

- 有一些状态，组成集合 \(X\)。
- 当前有一个球 \(A\)，\(A\) 是 \(X\) 的子集。
- 有一条规则 \(F\)，把 \(A\) 变成下一个球 \(F(A)\)。
- 重复：\(A_{t+1}=F(A_t)\)。

想知道“这一步变了多少”，再加一个距离 \(d(A,B)\)。就这些。

\[
S=(X,F),\qquad T=(S,d),\qquad A_{t+1}=F(A_t)
\]

架构用显式的命名长度写出 \(S\) 的两半：

\[
X=V_{L=32},\qquad F=f_{L=32}
\]

\(L\) 是有限符号描述长度（命名长度）。\(32\) 是推荐值，不是固定常数。
命名让空间在可操作的意义上有限且离散：状态是长度有界的符号，所以能被写下来、
枚举和比较。这次构建在两点上体现了 \(L=32\)：32 位的指令字，以及每个 lane
的 32 个架构寄存器。

设计动机见 [architecture.md](architecture.md)。

## 状态怎么变成“空间”

把可能的状态都列出来，\(X\) 就是空间。状态长什么样都行：整数、
结构体、网格、元组。单个状态是空间里的一个点；一个球是一堆点。
\(F\) 把这堆点挪到下一堆点。

## 图就在 128 lane 的寄存器里

当前实现是一个 vCPU：128 个 A64 计算簇（lane）组成的机器人小组，共享
一个 PC 和一条指令流，带冯诺依曼内存和 EL1 异常。lane `i` 拥有图槽 `i`。
图的势能 V 和连接规则 F 就放在这些 lane 的寄存器文件里，不是另一个数组，
不是另一个设计，也不是 MMIO 设备。

```text
x0   V[i]                 第 i 个槽的势能
x1   src[i]               输入槽（低 7 位）
x2   gain[i]              第 i 个槽的增益
x3   weight[i]            汉明权重
```

`x4..x30` 保持普通 A64 scratch 的用途。

每个槽只有一条入边。一步的语义就是势能乘映射，直接赋给出边：

\[
V'_i = V_{\text{src}[i]}\cdot \operatorname{gain}[i]
\]

没有相加、没有合成规则、没有异或、也没有 product 模式。`src[i]` 可以
指向任意槽，这就是跨槽读取。所有槽读的都是同一份旧 V 快照，所以更新
顺序不影响结果。

### 它不是二分图

`src[]` 和 `gain[]` 是**一张 N×N 稠密转移矩阵的存储技巧**，不是二分图数据
结构。矩阵第 `i` 行恰好只有一个非零系数，所以机器只存它的（源，增益）对。
稠密乘积 \(V'_i=\sum_j M[i][j]V_j\) 变成一次带下标的乘法
\(V'_i=V_{\text{src}[i]}\cdot\text{gain}[i]\)。这是信奥赛里很老的技巧——
**二分图线性化**：保留 N 个下标/系数对而不是 N² 个系数，计算时用下标把两侧
线性化地算过去。O(N²) 的存储变成 O(N)，一次转移变成 O(N) 次带下标的乘法。
把旧槽画在一边、新槽画在另一边只是画法；真正存着的是两个 128 项数组，不是
图。`F` 还是 `F`，`X` 还是 `V`，只是编码压紧了。模型只允许每个槽一条入边，
正是因为寄存器文件只能装下这种压缩；一般稠密矩阵需要另一台机器。

## 一个统一周期

`m_step()` 同时推进 A64 程序和一次图转移：

1. 快照旧的 `x0` 和 `x3`；
2. 用旧 V 和当前的 `x1`/`x2` 算出每个槽的 `V_next`；图赋值对全部 128 槽全局生效；
3. 在全部 128 个 lane 上发射同一条官方 A64 指令（一次取指、一个共享 PC），
   包括通过共享内存总线的 load/store；
4. 把 `V_next` 装进每个 lane 的 `x0`，并计算全部 128 槽上的
   \(\sum_i w_i\cdot\operatorname{popcount}(V_i\oplus V'_i)\)。第 3 步的
   A64 写已经生效，提交不会重放它们。

图的读取发生在 A64 执行之前，所以 A64 程序在本周期写下的 `src` /
`gain` 会在下个周期生效。这就是运行中的动态重连。A64 写 `x0` 对本周期的
指令可见，但周期末尾会被图的提交覆盖。组停机只是一个标志：边界上已停机的组
不打开周期；周期内停机的组仍提交这一周期的转移，然后拉高 `done`。图提交是全局的，
写每个 lane 的 V，所以坍塌型 F 让全部 128 槽一步进入坍塌态。

## 广播

128 个 lane 共用一份程序和同一个 PC。每个周期，硬件把当前这一条指令发给
全部 128 个 lane，各用自己的寄存器和 PSTATE。这个自动的组发射就是广播：
每一步都做，客户机没有指令、寄存器或 MMIO 页可以写它。客户机只写普通
A64 程序；用户程序里没有任何东西能把广播写死。

`m_load_program()` 装入共享程序。每个 lane 仍有自己的寄存器，所以一次
共享的拓扑计算可以给每个 lane 写入不同的 `src`/`gain`，一次重连全部 128
条图边。这些字是普通 A64 编码；广播来自共享发射，不是私有指令。

`m_broadcast()` 只是宿主侧的测试垫片：装入一条字的程序并把小组放到
PC=0。没有客户机调用它，编程模型也不依赖它。

```c
m_clear(&m);
m_load_program(&m, (const uint32_t[]){ lit_a64_nop() }, 1);
m_step(&m);                     /* 一个周期 128 个 lane 执行 */
```

## 代码

```c
#include "lit.h"

static M m;

m_clear(&m);
m_graph_init(&m);                   /* 恒等源、增益 0、权重 1 */

m.x[1][LIT_GRAPH_V] = 5;
m_graph_set_edge(&m, 0, 1, 3);      /* 槽 0 <- 旧 V[1] * 3 */

m_load_program(&m, (const uint32_t[]){ lit_a64_hlt(0) }, 1);
m_step(&m);                         /* m.x[0][0] == 15 */
```

`m_graph_init` 在原生模式只写 `x0..x3`；Linux 模式写影子图，不动 x0..x30。`m_graph_set_edge` 写 `x1`（来源）和
`x2`（增益）。宿主也可以直接 `m_set_reg`。

上面的例子用的是旧的仅程序模式。挂上 RAM 后，同一个图在普通 A64 程序
运行期间照样转：load/store 访问 RAM，异常送到 EL1，图还是每拍转移一次。
程序通过写 `x1`/`x2` 重连，不涉及模式开关或设备调用。SoC 包装
（`lit_soc.h`）启动恒等图并令 `V[0] = 1`，从不把图暴露成外设。

F 可以是任意映射。每个槽各自选一个来源和一个增益：

```c
m_graph_set_edge(&m, 0, 1, 2);      /* 槽 0 <- 旧 V[1] * 2 */
m_graph_set_edge(&m, 1, 7, 5);      /* 槽 1 <- 旧 V[7] * 5 */
```

接口：

```c
void m_clear(M *m);
int  m_load_program(M *m, const uint32_t *code, int n);
void m_graph_init(M *m);
int  m_graph_set_edge(M *m, int i, uint32_t src, uint64_t gain);
uint64_t m_graph_distance(const M *m);
void m_step(M *m);
uint64_t m_run(M *m, uint64_t max_steps);

int      m_cycle_begin(M *m);
void     m_cycle_step(M *m);
uint64_t m_cycle_commit(M *m);
```

`m_cycle_begin` / `m_cycle_step` / `m_cycle_commit` 把一次 `m_step()` 拆成
同样的三个阶段。`m_cycle_step` 发射小组的一条指令；`m_cycle_commit` 在宿主
跳过 step 时代为发射，装入 V_next 并返回距离。图结果与 `m_step` 完全相同。
周期快照在每个 M 内部，所以两个 M 可以同时打开周期；同一个 M 的调用仍必须
串行，因为它的寄存器文件和取指窗口由 lane 共享。`m_vcpu_reset`、
`m_vcpu_start`、`m_vcpu_stop` 提供 vCPU 生命周期。

`m_graph_distance()` 返回最近一次 `m_step()` 或 `m_cycle_commit()` 算出的
距离。它只做加权汉明：

\[
d_H(a,b)=\sum_i w_i\cdot\operatorname{popcount}(a_i\oplus b_i)
\]

不参与乘法，也不改变 F。权重 `w_i` 是 `x3` 的低 32 位；当所有权重为正时，
`d = 0` 恰好等价于 V 向量没有变化。零权重会让 `d` 变成伪度量。

## 一个固定点

取增益：`gain[0]=1`、`gain[1]=0`、`gain[2]=1`，其余为 0；初状态
\(V_0=3\)、\(V_1=7\)、\(V_2=5\)：

```c
uint64_t w[LIT_N];

m_clear(&m);
m_graph_init(&m);
for (int i = 0; i < LIT_N; ++i)
    w[i] = 1;

m.x[0][LIT_GRAPH_GAIN] = 1;
m.x[1][LIT_GRAPH_GAIN] = 0;
m.x[2][LIT_GRAPH_GAIN] = 1;
m.x[0][LIT_GRAPH_V] = 3;
m.x[1][LIT_GRAPH_V] = 7;
m.x[2][LIT_GRAPH_V] = 5;

m_load_program(&m, (const uint32_t[]){ lit_a64_hlt(0) }, 1);
m_step(&m);
/* V0=3, V1=0, V2=5，其他槽 0；下一步距离为 0。 */
```

这里的 `src` 仍是恒等映射，固定点条件是每个槽满足
\(V_i\cdot\operatorname{gain}_i=V_i\)，或者被 \(\operatorname{gain}_i=0\)
清掉。

如果 A64 程序每一步都改写 `x1`/`x2`，轨迹就由变化的 \(F_t\) 决定，而不是
由一个固定的 F 决定。这是同一台机器里的普通寄存器写入，不需要额外的回调
或第二套时钟。

## 任意映射 F

每个槽只有一条输入边：一个来源槽和一个增益。因此 F 就是一个任意的
(src, gain) 数组，可以像别的映射一样穷举。它不建 \(N\times N\) 的稠密表，
也不需要动态分配。

把增益推广成实数，可以得到更一般的读法：\(F_{i,j}\) 是槽 \(i\) 到槽 \(j\)
的权重，

\[
w_j=\sum_i v_iF_{i,j}
\]

稠密关系会让多个来源同时贡献到一个槽；当前代码每个槽只留一条边，所以
`src` 是一个函数 \([N]\to[N]\)，再给每个槽配一个增益。两种读法都用同一份
旧 V 快照，不需要第二套时钟。

## 怎么用

1. 选 \(X\)：把所有可能状态枚举出来，或者知道怎么表示。
2. 填 F：每个槽用自己的 `m_graph_set_edge` 写来源和增益。
3. 填初始势能 V：每个槽填一个无符号整数。
4. 循环，记下总势能、加权汉明距离、支撑集，以及有没有落到固定点或进入周期。

```text
for each step:
    prev = V snapshot
    m_step(&m)
    print sum(V), m_graph_distance(&m)
    if V == prev: stop          # 固定点
    if V seen before: stop      # 进入周期
    # A64 程序可以在同一周期改写 x1/x2
```

代码只负责在这套整数格上把 V 往前走，并量出 \(d_H\)。

## 构建

```sh
./sw/build.sh            # 单 vCPU 机器人小组和图的 C 模型
./tools/bench.sh         # 广播 + 加权汉明 hyperfine 基线
./sw/clean.sh            # 清掉生成物，保留 sw/build.sh 和 sw/clean.sh
```

`lit.c`、`lit_soc.c` 和 `lit_ooo.c` 没有 `main`、宿主 I/O、`malloc`。`M` 是
127,800 字节（约 125 KiB，其中大部分是每 lane 的 128 位向量寄存器堆），
`LitSoc` 是 17,486,000 字节（约 16.7 MiB）；两个都放在 static/global，
不要放栈上。共享 PC 和 `mem_size` 都是 64 位，因此 CPU 可以挂载
超过 4 GiB 的 RAM；SoC 包装把宿主挂载的板级 RAM 限制在 `0x2_0000_0000`
（8 GiB）以下，并内联保留 1 MiB 后备。当前仓库没有 SAT 代码或扩展包。

## 看什么

- 总势能 \(\sum_iV_i\)：球变大还是变小。
- 支撑集 \(\{i:V_i\ne0\}\)：球塌到哪些槽。
- 相邻两步的 \(d_H\)：变化量。
- 固定点 \(d_H=0\)：球不动了。
- 周期：球回到见过的状态，但没停。

## 小提醒

`LIT_N` 是 128，原生图映射在 `x0..x3`，权重在 `x3`；Linux 模式把同一图规则放进影子槽位，把 x0..x3 让给 AArch64 ABI。`S=(X,F)` 是离散迭代
模型；不要在没有明确要求时往里面加深度学习、反向传播、注意力或复杂的
求解器特例。
