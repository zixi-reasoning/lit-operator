---
name: lit-linux-abi
description: Linux 兼容模式把图移入影子槽位；QEMU 用 VirtIO transport、DTB/Image 加载和 PSCI
metadata:
  type: project
---

Linux 不能直接跑在“x0..x3 是图寄存器”的 ABI 上：内核入口、SVC/异常返回和编译出的 C 都会用 x0..x3。项目在 2026-11-24 增加 **Linux 寄存器模式**：由板级 `lit_soc_boot_linux()` 选择，`x0..x3` 变成普通 A64 寄存器，LIT 图改存在每个 M 的 `g_v/g_src/g_gain/g_weight` 影子槽位里，仍然每周期推进；原生 LIT 客户机继续用 x0..x3。模式只能由板级启动时选择，guest 不能切换。

Linux 侧已完成并门禁：EL0/EL1（lower-EL 向量 +0x400/0x480/0x500）、4 KiB stage-1 MMU（TTBR0/TTBR1/TCR/MAIR/SCTLR，translation/permission/UXN 故障）、PSCI over SMC/HVC（VERSION/CPU_ON/SYSTEM_OFF）、16550 控制台页、GICv2 Linux 寄存器面、GICv3 distributor/redistributor/ICC（`gicv3_check` 45/0）、FP/SIMD/BF16 兼容子集（`fpsimd_check` 80/0）、QEMU 外部总线转发。生成的 DTB 列出 128 个 CPU 节点；GICR_TYPER 报告 affinity/procnum/Last，PSCI CPU_ON 按 Aff0 启动从核。QEMU `lit-soc` 在 `0x2_0001_0000` 建 8 个 `virtio-mmio` transport，LIT 模型把未认领 MMIO 转发到 QEMU 地址空间；virtio IRQ 同时驱动 vCPU 0 的 GICv3 SPI 32..39 和旧 GICv2 PPI 16..23，DTB 用 `arm,gic-v3`。原生 LIT virtio-blk 也已支持四个 split queue、间接描述符和 feature negotiation（`virtio_mq_check` 88/0）。设备全用 QEMU VirtIO，不在库里长第二套设备模型。`-kernel` 接受 raw arm64 Image，机器生成 DTB、加载 `-initrd`、x0=DTB；原版 Linux 启动仍未验证。

**Why:** 这是“LIT 图”和“Linux 通用寄存器 ABI”能共存的唯一干净办法；不影子化就必然周期性覆写 x0，Linux 无法运行。

**How to apply:** 原生 guest 保持 `x0..x3` 图 ABI；Linux/board 路径用 `lit_soc_boot_linux`。不要把影子模式暴露成 guest MMIO 或模式位。新增 Linux 设备优先接 QEMU VirtIO，不要把 QEMU 设备模型复制进 `src/lit_soc.c`。相关：[[lit-project-state]]、[[lit-dynamic-graph]]、[[lit-vm-roadmap]]。
