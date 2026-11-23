---
name: lit-style
description: LIT style — minimal S=(X,F)/T=(S,d) iteration, no ML/HF, static C only, official A64 in the C model
metadata:
  node_type: memory
  type: feedback
  originSessionId: d0d958df-0c4f-4012-ab2c-ffdfd9756c48
  modified: 2026-11-22T19:43:36.698Z
---

做 lit 时只实现用户给出的最简公式：状态空间 \(X\)、演化 \(F\)、系统 \(S=(X,F)\)、带距离的 \(T=(S,d)\)，然后迭代 \(A_{t+1}=F(A_t)\)。公式里没有的东西不要加，尤其不要引入 transformer、深度学习、反向传播、注意力、大型依赖或固定的大矩阵花活。

代码偏好：纯 C、静态/全局状态、连续数组和结构体、无 `malloc`/`calloc`/`free`、无 make、无大型包装库；注释用 MIT 本科风格英文。C 库用 `./sw/build.sh` 构建。

2026-11-23 的机器层是 128 个核，每核真实 AArch64 寄存器、SP、NZCV、PC，执行官方 32 位 A64 字。用户明确要求“不要套子机”，所以任何新指令都必须查得到官方编码；不支持的词让核停机。SAT3 已整体删除。旧的 64 位自定义 ISA、link mode、WIRE、Python/CPython 字节码层都是已弃用历史，不要再加回来。用户先说过 128,256 核，后来承认不现实，改成 128 核整机；所有描述和计数现在都是 128。流片计划已放弃。

2026-11-23 用户先要求把公司模板删掉，随后又明确“现在不考虑做硬件了…硬件描述语言相关全部删掉，只留下C虚拟机”。所以 mpc-frame 模板、`rtl/`、`tests/`、Verilog/SystemVerilog、Verilator 测试和 `Makefile` 都已删除；文档里的 RTL 章节也删了。现在只有 C 模型：`include/lit.h`、`src/lit.c`、`sw/build.sh`、`sw/clean.sh`、`tools/bench*`、`docs/`。备份在 `/tmp/TypeBall-rtl-backup-20261123.tar.gz` 和 `/tmp/TypeBall-mpc-frame-backup-20261123.tar.gz`。不要再加回 RTL/HDL、测试台、Makefile、design 目录、汇编器/对拍脚本。相关：[[lit-project-state]]。

**Why:** 用户反感把简单东西做成花活，要一个干净的 C 虚拟机；带宽/大下载也是现实约束（未经授权不要重新下载 Hugging Face 数据）。

**How to apply:** 先问最简状态空间迭代是否已经回答了问题；能用 \(F\)、\(d\)、固定点、周期说清楚就不要上模型或数据管道。实现偏差直接说，一句话带过，不铺陈。C 模型里的 A64 编码必须查官方编码。验证可以做在仓库外，产品目录里只保留 C 源码、构建脚本和 `tools/bench*`；不要把 RTL、测试台、检查脚本或 bench 的 verify 模式写回产品目录。相关：[[lit-project-state]]、[[lit-isa-replacement]]、[[lit-c-subset]]。
