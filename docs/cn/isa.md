# LIT 的官方 AArch64 子集

[English](../en/isa.md)

这份文档讲一个 vCPU：128 个 A64 计算簇（lane）组成的机器人小组，以及
放在同一组寄存器文件里的 LIT 图；它跑在冯诺依曼内存总线上，带 EL1 同步
异常。它不定义私有指令格式，也不给任何 A64 字另编含义。每条执行的字都是
真实的 ARMv8-A A64 指令；不在子集里的字让小组停机。

## 1. 机器结构

- 128 个 lane 在一个共享 PC 下同时执行同一条指令。
- 每个 lane 有 31 个通用寄存器 `x0..x30`，一个栈指针 SP，NZCV 标志，
  DAIF 和 SPSR_EL1。小组有一个程序计数器 PC 和一个停机位；EL1 的
  `VBAR/ELR/ESR/FAR` 是 vCPU 标量状态。
- 寄存器编号 31 不是一个独立寄存器：在 add/subtract-immediate 和
  load/store 基址形式里它是 SP，在其他形式里它是 XZR（读 0，写丢弃）。
- 所有 lane 共用同一个 64 位地址空间。挂上 RAM 后，PC 是真实的 RAM 地址，
  指令从 RAM 取；`prog[4096]` 只是 16 KiB 的取指窗口。不挂 RAM 时，旧模式把 PC
  当作 `prog[]` 的偏移。
- 一条组指令占一个时钟：PC 只取一次，然后发给全部 lane。没有每 lane PC、
  提前停机或等待。
- load/store 和取指访问同一份内存。没有单独的代码内存。FP/SIMD 是兼容性
  子集（标量 S/D、Q/D/S 访问、向量整数运算和 BF16），不是完整 AdvSIMD；
  EL0/EL1、4 KiB MMU、GICv2/GICv3、LSE、CAS/LL-SC、IRQ/FIQ、WFI/WFE 和
  架构通用定时器已经实现。

寄存器堆大小：

```text
128 lanes * 32 * 8 bytes  =  32,768 bytes  （通用寄存器）
128 lanes * 32 * 16 bytes =  65,536 bytes  （SIMD&FP 寄存器）
SP:      128 * 8          =   1,024 bytes
NZCV/DAIF: 128 + 128      =     256 bytes
SPSR:    128 * 4          =     512 bytes
PC:      1 * 8            =       8 bytes
```

整个 `M` 是 127,800 字节，放在 static/global。SoC 包装另外带一个 1 MiB
原生 RAM 后备和若干设备（`LitSoc` 是 17,486,000 字节，约 16.7 MiB）。PC 和挂载 RAM 的
大小都是 64 位；宿主可以在 MMIO 窗口 `0x2_0000_0000` 以下挂载最多 8 GiB
板级 RAM；QEMU 机器映射 QEMU 自有的 8 GiB 固定 UMA。

## 2. 官方编码，不是子机

`lit_a64_*` 编码器只产生官方的 A64 字。例如：

```text
mrs x3, mpidr_el1   = 0xD53800A3
hlt #1              = 0xD4400020
ret                 = 0xD65F03C0
```

不给任何字另编含义。参考语义就是 `src/lit.c` 里的 C 模型。

## 3. 已实现的指令

### 3.1 系统、控制与异常

| 指令 | 语义 |
|---|---|
| `NOP` | 不做任何事 |
| hint 与 barrier | 按 NOP 解码 |
| `HLT #imm16` | 整个机器人小组停机；立即数不使用 |
| `MRS Xd, <sysreg>` | 读系统寄存器（见下表） |
| `MSR <sysreg>, Xn` | 写可写系统寄存器 |
| `SVC #imm16` | 同步异常，EC `0x15`，ISS = imm16 |
| `BRK #imm16` | 同步异常，EC `0x3C`，ISS = imm16 |
| `ERET` | 用 ELR、SPSR、DAIF 返回 EL1 |

系统寄存器：

| 寄存器 | 访问 |
|---|---|
| `MPIDR_EL1` | 只读：`0x40000000 \| vcpu_id`（每个 lane 相同） |
| `TPIDRRO_EL0` | 只读：lane id `0..127`（每个 lane 不同） |
| `CurrentEL` | 只读：`4`（EL1） |
| `DAIF` | 读/写；bit 9:6 是 D、A、I、F |
| `VBAR_EL1` | 读/写；向量基址 |
| `ESR_EL1` | 读/写；最近一次异常的 syndrome |
| `ELR_EL1` | 读/写；首选返回地址 |
| `SPSR_EL1` | 读/写；保存的 PSTATE |
| `FAR_EL1` | 读/写；故障地址 |

`MPIDR_EL1` 是官方的 vCPU 身份寄存器；bit 30 固定为 1。id 放在
Aff2:Aff1:Aff0。它标识 vCPU（`M`），不是 lane：同一个 M 的全部 128 个
lane 读到同一个值。每 lane 身份来自只读 `TPIDRRO_EL0`（`0..127`）或
lane 寄存器，不来自 MPIDR。

### 3.2 立即数、位域、逻辑立即数

| 指令 | 说明 |
|---|---|
| `MOVN/MOVZ/MOVK` | W 形式允许 hw=0,1；X 形式允许 hw=0..3 |
| `ADD/SUB/ADDS/SUBS #imm12{, lsl #12}` | Rn=31 读 SP；S=0、Rd=31 写 SP；S=1、Rd=31 写 XZR |
| `AND/ORR/EOR/ANDS #bitmask` | 按官方逻辑立即数位掩码算法解码 |
| `LSL/LSR/ASR #imm` | `UBFM`/`SBFM` 的别名；不改 NZCV |
| 原始 `UBFM`/`SBFM` | 任何合法位域字，包括 `SBFX`/`UBFX`/`SBFIZ`/`UBFIZ` 别名 |

位域语义遵循官方规则：

- `imms >= immr`：源位 `imms:immr` 搬到低端，其余清零。
- `imms < immr`：低 `imms+1` 个源位搬到目标位 `width-immr`，其余清零。
- `SBFM` 的符号位是插入字段的最高位，不是字段掩码。
- `UBFM/SBFM` 不改 NZCV。不是合法 A64 位掩码模式的逻辑立即数让核停机。

### 3.3 寄存器操作

| 指令 | 说明 |
|---|---|
| `ADD/SUB/ADDS/SUBS Rd, Rn, Rm, shift` | shift 可以是 LSL/LSR/ASR；ROR 是保留编码，停机 |
| `AND/ORR/EOR/ANDS` | 移位寄存器形式，支持 LSL/LSR/ASR/ROR |
| `BIC/ORN/EON/BICS` | 上面的取反形式；ROR 合法 |
| `LSLV/LSRV/ASRV` | 移位量是 `amount & 63`（W 形式 `& 31`） |
| `MADD/MSUB/MUL` | `Ra ± Rn*Rm`；MUL 是 Ra=XZR |
| `UDIV/SDIV` | 除零返回 0；`INT_MIN / -1` 返回 `INT_MIN`；不改 NZCV |
| `CMP/CMN` | SUBS/ADDS 且 Rd=XZR 的别名 |
| `MOV/MVN` | ORR/ORN 的别名 |
| `CSEL/CSINC/CSINV/CSNEG` | 条件选择族，支持全部 16 个条件 |
| `ADR/ADRP` | PC 相对地址；ADRP 清低 12 位 |

32 位（W）形式写寄存器会清高 32 位。W 形式移位寄存器指令要求编码的移位量
小于 32；bit 5 置位的字是保留编码，停机。

### 3.4 分支

| 指令 | 说明 |
|---|---|
| `B` / `BL` | imm26，±128 MB；BL 把返回地址写进 x30 |
| `B.cond` | 全部 16 个条件编码；1111 是 NV，合法但永不跳转 |
| `CBZ/CBNZ Rt, label` | W 形式看低 32 位；X 形式看全部 64 位 |
| `BR/BLR/RET Xn` | 目标来自寄存器；`RET` 默认 X30 |

条件码：

```text
0000 EQ Z=1        0001 NE Z=0
0010 CS C=1        0011 CC C=0
0100 MI N=1        0101 PL N=0
0110 VS V=1        0111 VC V=0
1000 HI C=1 && Z=0 1001 LS C=0 || Z=1
1010 GE N=V        1011 LT N!=V
1100 GT Z=0 && N=V 1101 LE Z=1 || N!=V
1110 AL 总是       1111 NV 永不
```

`B.NV` 是合法编码但不跳转；Apple 汇编器接受它，原生 Apple arm64 执行也
确认它不分支。

### 3.5 load 与 store

CPU 支持常用的 A64 整数寻址形式。表中的 size 是访问宽度：字节 (0)、
半字 (1)、字 (2)、双字 (3)。

| 形式 | 指令 | 说明 |
|---|---|---|
| 无符号偏移 | `LDR/STR Rt, [Xn, #imm12]` | 偏移 = imm12 `<:size>`；有符号 load 用同一编码类 |
| 非缩放 | `LDUR/STUR Rt, [Xn, #simm9]` | 有符号字节偏移，不缩放 |
| 前/后变址 | `LDR/STR Rt, [Xn, #simm9]!`、`LDR/STR Rt, [Xn], #simm9` | 把更新后的基址写回 Xn（允许 SP） |
| 寄存器偏移 | `LDR/STR Rt, [Xn, Xm]` | 索引修饰支持 LSL、UXTW、SXTW、SXTX；S 位按访问宽度缩放 Xm |
| 字面量 | `LDR Rt, label`、`LDRSW Rt, label` | PC 相对，读同一个地址空间 |
| 成对 | `LDP/STP Rt, Rt2, [Xn, #simm7]` | 偏移按访问宽度缩放；支持前/后变址 |
| 有符号成对 | `LDPSW Rt, Rt2, [Xn, #simm7]` | 两个 32 位 load 符号扩展到 64 位 |

单寄存器有符号 load：

```text
LDRSB Xt / LDRSB Wt   8 位，符号扩展到 64 / 32 位
LDRSH Xt / LDRSH Wt  16 位，符号扩展到 64 / 32 位
LDRSW Xt             32 位，符号扩展到 64 位
```

`PRFM` 当作空操作执行，因为机器没有数据 cache；保留的预取编码仍然停机。
LSE 原子 `LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/SWP` 已实现
8/16/32/64 位；`CAS` 和 `LDXR/STXR`（`LDAXR/STLXR`）也已实现。任一 lane
  的 store 会使其他 lane 对同一地址的独占监视失效。`opc=11` 的成对字、不是 load 的
有符号成对、未定义的有符号 load 组合，以及未分配的 load/store 类，都会停机。

基址和结果寄存器规则：

- load/store 寻址里 Rn=31 是 SP（单寄存器和成对都一样）。
- Rt=31 是 XZR：load 丢弃，store 写零。`LDP` 的目标 31 读到 XZR 并丢弃
  那一半。
- 前/后变址对 SP 的写回已实现。

内存行为：

- RAM 访问是小端；非对齐访问也按字节精确处理。
- MMIO 要求对齐，且宽度是设备接受的；否则总线拒绝，访问变成翻译故障。
- RAM 之外、又没有设备接受的地址是翻译故障。

### 3.6 FP/SIMD 与 BF16 兼容子集

每个 lane 有 32 个 128 位向量寄存器。已实现的是兼容性子集，不是完整
AdvSIMD。

| 形式 | 指令 |
|---|---|
| 访问 | `LDR/STR` Q/D/S，无符号缩放立即数 |
| 标量浮点 | S 和 D 形式的 `FADD/FSUB/FMUL/FDIV` |
| 搬移 | `FMOV Dd,Xn`、`FMOV Xd,Dn`、`FMOV Sd,Wn`、`FMOV Wd,Sn` |
| 向量整数 | `ADD/SUB Vd.2D` 与 `.4S`、按位 `AND/ORR/EOR Vd.16B` |
| BF16 | `BFCVT Hd,Sn`（合并写）、`BFCVTN/BFCVTN2 Vd.4H,Vn.4S`、`BFDOT Vd.2S/.4S`（向量和按元素）、`BFMLALB/BFMLALT Vd.4S`（向量和按元素）、`BFMMLA Vd.4S` |

标量 S/D 运算使用宿主的 round-to-nearest-even。FPCR 舍入模式、异常标志
以及表外的 SIMD 形式没有建模；保留的 FP/SIMD 字会像其他未分配字一样让
小组停机。BF16 窄化使用 round-to-nearest-even，并保持非零 NaN payload。按元素的 `BFDOT` 从 Vm 广播一对 BF16，按元素的 `BFMLALB/BFMLALT` 广播一个 BF16 半字。
`BFDOT` 和矩阵形式用普通 FP32 乘加累积。标量 `BFCVT` 把半字合并进向量
寄存器的低 16 位；`BFCVTN` 写低 64 位并清高半，`BFCVTN2` 写高半并保留
低半。

`ID_AA64PFR0_EL1` 读出 `0x00110011`（EL0/EL1、FP、AdvSIMD），
`ID_AA64ISAR1_EL1` 的 BF16 字段 `[47:44]` 读出 1（FEAT_BF16）。公开
AdvSIMD 描述的是这个兼容性子集，不声称完整 AdvSIMD 指令空间。

## 4. NZCV

- `ADDS/SUBS/CMP/CMN`：N 是结果符号，Z 是结果为零，C 是加法进位
  （减法无借位时为 1），V 是有符号溢出。
- `ANDS/BICS`：写 N 和 Z，清 C 和 V。
- 其他指令不改 NZCV，包括 CSEL 族和 load。

## 5. SP 与 XZR

A64 只有 31 个通用寄存器。编号 31 的含义取决于指令形式：

- add/subtract-immediate：Rn=31 读 SP；S=0、Rd=31 写 SP；S=1、Rd=31 是
  XZR，不写。
- load/store 基址：Rn=31 是 SP，包括写回。
- 其他已实现形式：31 永远是 XZR，读 0，写丢弃。

SP 是独立寄存器，不是 `x[31]`。宿主接口是 `m_set_sp`/`m_get_sp`。现在
有了 load/store，SP 就是真正的栈指针：`STP x29, x30, [sp, #-16]!` 和配对
的 `LDP` 都能工作。

## 6. 内存、取指与对齐

挂上 RAM（`m_attach_memory`）时：

- PC 是 64 位字节地址；必须 4 字节对齐且小于 `mem_size`。因此宿主提供的
  RAM 可以超过 4 GiB。
- CPU 通过 16 KiB 窗口取指。PC 不在
  `[icache_base, icache_base + 16384)` 时，就从 RAM 的
  `pc & ~0x3FFF` 重新填满窗口。这是缓存，不是单独的代码空间。
- 写当前窗口会清有效位，下一次取指就看到新字节。自修改代码有效。
- 分支目标按同样规则检查。`BL`/`BLR` 先写 x30 再检查目标；目标非法时
  链接写保留，只有 PC 冻结。
- 不挂 RAM 时，旧模式检查 `pc < prog_len*4` 并直接索引 `prog[]`。

不认识的 A64 字默认让小组停机；装了向量表后则产生未定义指令异常。PC 非
对齐或取指越出 RAM，在向量存在时是取指中止。`B.cond`/`CBZ`/`CBNZ` 的
lane 谓词混合，或间接目标不一致，是控制分叉，产生 EC `0x00`、ISS 0、
ELR = 分支字。

## 7. EL0/EL1 异常

- EL1 的同步异常跳到 `VBAR_EL1 + 0x200`，IRQ `+0x280`，FIQ `+0x300`；
  EL0 的向量是 `+0x400`（同步）、`+0x480`（IRQ）、`+0x500`（FIQ）。
  EL0/EL1 已实现；没有 EL2/EL3。
- `SCTLR_EL1.M` 打开 4 KiB stage-1 翻译。`TTBR0_EL1`/`TTBR1_EL1` 选择
  低/高 VA 范围，`TCR_EL1` 提供 T0SZ/T1SZ，`MAIR_EL1` 只保存不建模
  cache 属性。翻译、AF、权限、UXN/PXN 和对齐故障通过 DFSR/IFSC 报告；
  接受 4 KiB granule 和最多 48 位 VA。
- Linux 模式下可通过 `SMC`/`HVC` 调用 PSCI：`PSCI_VERSION`、`CPU_ON`、
  `AFFINITY_INFO`、`SYSTEM_OFF`、`SYSTEM_RESET`。
- 异步 IRQ/FIQ 是电平敏感的 vCPU 输入。只有所有 lane 对应的 DAIF 位都
  为 0 时，组才在指令边界接收；混合屏蔽会延迟。`WFI` 让组停等到有中断
  待处理；`WFE` 还会被 `SEV` 投递的事件唤醒。
- 架构通用定时器提供 `CNTFRQ_EL0`、`CNTPCT_EL0`、`CNTVCT_EL0` 和物理/
  虚拟 `TVAL/CTL/CVAL`。它的电平是每个 vCPU 的 GIC PPI，再由 GIC 驱动
  IRQ 线，因此 GIC 的使能、优先级和 PMR 语义都生效。定时器中断是电平
  敏感的，进入异常不会清除它。
- LSE 原子 `LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN/SWP`、
  `CAS` 和 `LDXR/STXR`（`LDAXR/STLXR`）已实现 8/16/32/64 位。
  `m_set_irq`/`m_set_fiq` 是宿主/板级输入。
- 写 `VBAR_EL1` 安装向量表。必须 8 字节对齐，并且位于可执行内存。同 EL
  的同步异常跳到 `VBAR_EL1 + 0x200`。
- 进入时保存标量 `ELR_EL1`、`ESR_EL1`、`FAR_EL1` 和每个 lane 的
  `SPSR_EL1`（保存的 PSTATE），并把每个 lane 的 `DAIF` 置全 1。
- `ERET` 用 `ELR_EL1` 恢复共享 PC，用每个 lane 自己的 SPSR 恢复
  NZCV/DAIF，然后在 EL1 继续。

`ESR_EL1` 格式：

```text
bits 31:26  EC    异常类
bit  25     IL    1 = 32 位指令
bits 24:0   ISS   syndrome
```

| 原因 | EC | ISS |
|---|---|---|
| `SVC #imm16` | `0x15` | imm16 |
| `BRK #imm16` | `0x3C` | imm16 |
| 未定义字 | `0x00` | 0 |
| 数据中止 | `0x25` | 低 5:0 是 DFSC，bit 6 = 写 |
| 取指中止 | `0x21` | 低 5:0 是 IFSC |

这里用到的故障状态码：`0x05` 翻译故障（未映射地址或被拒绝的 MMIO），
`0x21` 对齐故障。写中止会把 ISS 的 `0x40` 置位。例如写一个未映射的
MMIO 地址产生 `ESR = 0x96000045`。

`SPSR_EL1` 使用 A64 的 PSTATE 布局：

```text
bits 31:28 NZCV
bits 9:6   DAIF
bit  5     M = 1  （EL1h：SP_EL1）
bit  4     M = 0
```

`VBAR_EL1 == 0`（或向量不可用）表示没装处理器；小组直接停机，不进入
异常，也不记录 ESR/ELR/FAR。这保持了旧契约：任何故障都只是停机。内存
中止由最低的故障 lane 报告：更早 lane 的效果保留，更晚 lane 不执行，
FAR/ESR 描述该 lane。

## 8. 图和 A64 共用一组寄存器

图不是另一个状态层。`x0..x3` 就是全部图状态；`x4..x30` 保持普通 A64
scratch：

```text
x0   V[i]                势能
x1   src[i]              源槽
x2   gain[i]             增益（这个槽的映射 F）
x3   weight[i]           汉明权重
```

每个槽只有一条入边。一步就是势能乘映射，直接赋给出边：

```text
V_next[i] = oldV[src[i]] * gain[i]
```

没有求和，没有 combine 规则，没有异或，也没有 product 模式。`x1` 选源，
`x2` 选增益。`m_graph_init` 设置恒等源、增益 0、权重 1。

一次 `m_step()` 是一个统一的机器步：

1. 快照旧的 V 和 `x3`；
2. 用旧 V 和当前 `x1`/`x2` 算出每个槽的 `V_next`；图赋值对全部 128 槽全局生效；
3. 对整个小组发射一条 A64 指令（一次取指，全部 lane）；
4. 把 `V_next` 装进每个 lane 的 `x0`，计算全部 128 槽上的加权 Hamming 距离。
   第 3 步的 A64 写已经生效，提交不会重放它们。

A64 写 `x1`/`x2` 就是在线重连机制：这一拍写，下一拍读。没有单独的
“重连”指令或设备。A64 写 `x0` 对这一拍的指令可见，但拍末的图提交会覆盖
它。跨槽读取由图完成，不走 A64 数据通路，也不改变任何 A64 编码。
边界上停机的小组不打开周期；周期内停机的小组仍提交这一拍的转移，然后
`done` 升起。坍塌型 F 让全部 128 槽一步进入坍塌态。宿主可以用
`m_cycle_begin`、`m_cycle_step`、`m_cycle_commit` 拆开这一周期；图结果
（V 和 distance）与 `m_step` 完全一致。周期快照在 M 内部，所以两个 M
可以同时打开周期；同一个 M 的调用仍必须串行，因为它的寄存器文件和
16 KiB 取指窗口由 lane 共享。

SoC 启动时装入恒等图并令 `V[0] = 1`，所以经典单热态会一直保留，直到普通
A64 代码写 `x1`/`x2`。
