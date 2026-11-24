# LIT 历史：为什么只剩今天这套

## 1. 被删除的旧路线

LIT 早期换过几次商品层，全部已删除，**不要回流**：

- **自研 64 位 ISA / SAT3**：用户认为臃肿、私有编码不是真机器，删除。
- **CPython 字节码解释器**：被嫌“太低级”，删除。
- **C99 子集解释器 + 桥接层**：用户明确说没用，`lit_c.c`/`lit_bridge.c`
  删除。
- **RTL/Verilog/SystemVerilog、测试台、vendor 板卡模型**：用户停止流片
  计划，全部删除；产品只留 C。
- **A64 商品层**：曾做到 128 核、EL0/EL1、4 KiB MMU、GICv2/v3、
  VirtIO、PSCI、DTB；QEMU-A64 加速器甚至观察到 EDK2 进入 DXE 驱动
  分发并越过 BDS。2026-11-24 整条 A64 路径删除（git 历史仍可查），
  **不是当前能力**。
- **vendor 的 `qemu/` 源码树**（约 791 MB、11,432 个文件）：删除，改为
  外部 checkout + 小型胶水。
- **自研 A64 JIT + 裸金属 VMM 计划**：在 x86 宿主上绕远路，被
  x86-64 QEMU 方向取代。
- **乱序 FSM（`lit_ooo`）**：曾是四状态前驱计数模块，M0a 后不再焊进
  vCPU 周期；作为历史模块删除。
- **`guest/` SDK、`dev/` 测试 guest、调试探针**：2026-11-24 清理，
  产品树只留产品。

## 2. 为什么改 x86-64

用户原话要点：

> “我们这个是 x86 R9 芯片的宿主，x86 复杂指令 CPU……直接 qemu for x86
> 下下来，拿到 qemu 的 CPU 结构体……继承现有架构的结构体，加上我自己的
> 创新架构作为父结构体再注册回 qemu……三主张写死在 LIT 计算循环里……
> 完全不要手写平凡指令！”

因果：

1. 宿主是 x86 R9，商品 ISA 应该是 x86-64，不是 A64。
2. 商品指令语义无穷多，LIT 不该手写解码器或平坦表；用 QEMU TCG。
3. LIT 只保留三大主张：**广播计算簇 + VF 动态图演化 + 汉明规约**。
4. QOM 子类 `LITX86CPU` 继承 `X86CPU`，内嵌 31 个完整隐藏 `X86CPU`
   （各带 `CPUState`/TLB），`CPUClass::lit_exec_tb` 路由 TB。
5. QEMU 外部树在 `build/qemu-x86/`，胶水/补丁在 `vm/qemu-x86/`；
   不 vendor。

## 3. 旧口径（仅历史）

- 每 vCPU 128 lanes、产品 128 核、`sizeof(M)=44,624`、
  `sizeof(LitSoc)=1,297,696`、8 GiB/2^7/5.0 GHz、QEMU-A64 分支、
  测试门禁计数——全部是旧口径。
- 当前口径：32 簇/vCPU、默认 4 vCPU、硅目标 128 vCPU、本机 12 vCPU；
  8 GiB die、2^8 B/cycle、2.4 GHz。
- 第 24 章定理（条件性 `N ≤ δ0 + 1`）仍有效；一步坍塌是 `δ1=0`
  特例；`L=32` 是名字长度。

## 4. 教训

- 商品层不手写；缺形式补 QEMU 或回退 QEMU。
- 不 vendor QEMU；不把 A64 加回来。
- 产品树不放测试、探针、中间产物；证据记录在 [状态](status.md)。
- 没有观察过的启动阶段不写“已通过”；Linux 由用户决定。
- 带宽、频率、容量分开说：2^8 B/cycle 是虚拟峰值，DDR5 是物理上限。
- **per-TB/热路径探针必须限流、限大小**。一次 `LIT_X86_TRACE_HANG`
  无界打印在 7 秒写了 3.4 GB，直接拖死启动；验证完立刻删。
- **先取证再怀疑盘**：`info block` 已显示 `virtio0`（qcow2）+
  `ide2-cd0`（ISO），不是盘混。
- **Ubuntu 26.04 ISO 的 GRUB 有裸 `grub_platform` 行**；UEFI/GRUB 路径
  还要通过 emulated CD 读 109 MB 内核+initrd，很慢。Ubuntu 安装脚本
  改为**纯 QEMU**：SeaBIOS + `-kernel/-initrd` + `-cdrom` +
  `-drive if=virtio`，没有 OVMF/pflash/GRUB/手写 `-device` 拓扑。
- **Linux 必须 `group-exec=off`**：32 簇共用栈/内核内存会写坏 lane0，
  三连故障回 GRUB；leader-only 才进图形安装器。
- 用户手跑安装器时不要抢跑长 VM；只读日志、改代码、重编。
