> 2026-11-23 层级修正：`M` = 一个 vCPU（内部 128 计算簇/lane）；SoC = 128 个 `M`/vCPU；QEMU 128 vCPU = 128 个 `M`；`lane` = 计算簇。M0a（2026-11-23）已把 M 改成单 vCPU 的 128-lane 组：共享 PC、组停机、每 lane 寄存器/flags/SPSR、图快照在 M 内；旧笔记里的 "128 核 / hart / per-core PC" 是 M0a 前扁平实现的历史口径，不是当前 robot-group 语义。固定 UMA：8 GiB + 2^7（LIT 5.0 GHz → 640 GB/s；Apple-class），详见 [lit-architecture.md](lit-architecture.md)。

- [LIT 实现风格](lit-style.md) — 最简 S=(X,F)、T=(S,d) 与迭代；纯 C/静态状态；不做硬件、不要深度学习/HF
- [LIT 形式核心](lit-formal-core.md) — S=(X,F), X=V_{L=32}, F=f_{L=32}, T=(S,d)；L 为有限符号描述长度，推荐 32、可配置；收敛证书在机器外
- [LIT C 子集](lit-c-subset.md) — Python 字节码、C99 子集解释器和桥接层都已删除；只保留 LIT 模型和 128 核 A64 C 虚拟机
- [LIT 换指令集](lit-isa-replacement.md) — 128 核 × 真 AArch64 寄存器、官方 32 位编码、每核 PC（历史扁平口径；目标 lane 共享 vCPU PC）；SAT 已删
- [LIT 当前状态](lit-project-state.md) — 2026-11-24 LIT/lit-arch；M0 全过（group 3530/0，vm 2437/0，pillars 1043/0，soc_ram_probe 198/0，QEMU hello/broadcast/allharts 均 status 13）；M=127,800，LitSoc=17,486,000；M1 82/0+29/0+43/0+12/0，M2 194/0+88/0，M3 72/0+17/0；EL0 11/0、MMU 26/0、Linux 寄存器模式 15/0、Linux compat 8/0、PSCI 6/0、16550 32/0、GIC Linux 24/0、GICv3 45/0、FP/SIMD+BF16 80/0；QEMU 8 个 VirtIO transport + raw Image/DTB 已通（virtio_probe V，fake Image D×128）；完整 AdvSIMD、更广 virtio 设备族、原版 Linux 启动未验证；详见 [Linux ABI 与 VirtIO](lit-linux-abi.md)
- [LIT 动态图](lit-dynamic-graph.md) — 图映射到 x0..x3；每槽一条乘边 V_next=V[src]*gain 直接赋值；重连必须自动，不做模式位/MMIO 页
- [LIT 广播](lit-broadcast.md) — 广播是硬件每周期自动发射端口，用户不能手写；一条共享程序在同一 PC 下进入 128 个 lane；Q2 的 128 vCPU 屏障已在当前树复跑；M0c 把 128 QEMU vCPU 映射为 128 个 M
- [LIT 二分图线性化](lit-bipartite-linearization.md) — src/gain 是稠密 N×N 矩阵的两数组压缩存法（信奥赛技巧），不是二分图
- [LIT 乱序 FSM](lit-ooo-fsm.md) — 四态前驱计数 FSM；M0a 起退出 M 周期，保留独立模块（ooo_check）；是二级结论不是第四主张；不做启发式/模式位
- [Linux ABI 与 VirtIO](lit-linux-abi.md) — x0..x3 普通化靠影子图；QEMU VirtIO transport/DTB/Image/PSCI 路线
- [LIT VM 路线](lit-vm-roadmap.md) — 裸机/镜像/VMM 契约已通；M0 全过；M1/M2/M3 层全过；EL0/MMU/PSCI/DTB/16550/GICv2/GICv3/FP-SIMD+BF16/QEMU VirtIO 已实现；完整 AdvSIMD、原版 Linux 启动待验；Linux 测试走定制镜像直接上机，绝不做 lane 外设
- [LIT 总架构](lit-architecture.md) — 计算簇/compute cluster (lane) → 128/vCPU → 128 vCPU/SoC（16,384 计算簇）；M=vCPU，LitSoc=板，SoC=128 M；QEMU 128 vCPU=128 M；固定 UMA 8 GiB+2^7（LIT 5.0 GHz → 640 GB/s）；第24章定理条件性 N≤δ0+1；M0a/M0b/M0c 已把 M 实现为 128-lane 组、LitSoc 扩成 128 M、QEMU 映射 128 vCPU；M0.4 固定 8 GiB QEMU RAM
