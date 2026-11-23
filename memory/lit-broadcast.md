---
name: lit-broadcast
description: "LIT broadcast is automatic hardware behavior, not a user-written instruction: every cycle the one shared PC issues one instruction to all 128 lanes, each with its own registers; users never write broadcast"
metadata:
  node_type: memory
  type: project
  originSessionId: 7b344f12-1212-48f4-86ed-fc3018d88d7f
  modified: 2026-11-23T09:41:45.304Z
---

The user considers **broadcast** as important as the dynamic graph — "动态图和广播指令其实就是它的最大卖点" — but corrected the framing: **broadcast must not be user-written**. Verbatim: "广播这个东西也不要手写，用户接触不到广播。广播在硬件内部自动每一步都要做，这是个傻子端口，这是个指令端口，每一步都需要做。不需要用户来手写广播，用户手写广播会把用户写死的。"

What broadcast means in the current A64 C machine:

- All harts share one program store and one 16 KiB fetch window. **Every cycle the hardware issues each live hart's current instruction from that shared store into that hart's execution slot**, with that hart's own registers, SP, PC, NZCV, and halt bit. This automatic per-step instruction port is the broadcast: one issue stream, 128 independent execution slots.
- It is **not** an instruction, register, MMIO page, API, or mode the guest can touch. A guest writes an ordinary shared A64 program. There is nothing for a user program to hard-code around, and docs must not present broadcast as a user programming surface.
- Because graph edges live in `x1`/`x2`, one ordinary shared A64 write can move every lane's edge it applies to; that one cycle reconnects all 128 slots and the next cycle commits the new topology. `MPIDR_EL1` identifies the vCPU, not the lane.
- `m_load_program()` is the host loader for the shared program. `m_broadcast(m, insn)` is only a host-side test shim that installs a one-word program and sets the group to PC=0; no guest calls it and it is not part of the programming model.
- Every executed word is official A64. A vCPU has one shared entry and one PC; the code store and global cycle are shared by all lanes.

The earlier QEMU Q2 used 128 vCPUs with one hart per vCPU; current M0c maps each QEMU vCPU to one 128-lane M, and the 128-vCPU barrier is re-run. The barrier covers vCPUs, not lanes. The barrier is machine plumbing, not a guest device.

**Why:** the user wants the broadcast as a selling point but insists it stay automatic hardware behavior, so users cannot freeze a hand-written broadcast into their program.

**How to apply:** keep the automatic framing in `docs/en|cn/architecture.md`, `docs/en|cn/lit.md`, headers, and QEMU docs; never document a guest broadcast opcode; keep `m_broadcast` described as a host test shim only. Related: [[lit-dynamic-graph]], [[lit-formal-core]], [[lit-vm-roadmap]], [[lit-project-state]], [[lit-bipartite-linearization]].
