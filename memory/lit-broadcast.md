---
name: lit-broadcast
description: "LIT broadcast is automatic hardware behavior, not a user-written instruction: every cycle the shared program issues one instruction to every live hart, each with its own registers; users never write broadcast"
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
- Because graph edges live in `x1`/`x2`, one ordinary shared topology pass can compute each hart's own edge (for example from `MPIDR_EL1`) and write `x1`/`x2`; that one cycle reconnects all 128 slots and the next cycle commits the new topology.
- `m_load_program()` is the host loader for the shared program. `m_broadcast(m, insn)` is only a host-side test shim that installs a one-word program and sets every hart to PC=0; no guest calls it and it is not part of the programming model.
- Every executed word is official A64. Harts started at different entries may sit at different points in the same program; the code store and global cycle remain shared.

QEMU Q2 realizes the same property: 128 vCPUs, a hardware barrier admitting one instruction slot per running hart per cycle, and a commit after every slot. The barrier is machine plumbing, not a guest device.

**Why:** the user wants the broadcast as a selling point but insists it stay automatic hardware behavior, so users cannot freeze a hand-written broadcast into their program.

**How to apply:** keep the automatic framing in `docs/en|cn/architecture.md`, `docs/en|cn/lit.md`, headers, and QEMU docs; never document a guest broadcast opcode; keep `m_broadcast` described as a host test shim only. Related: [[lit-dynamic-graph]], [[lit-formal-core]], [[lit-vm-roadmap]], [[lit-project-state]], [[lit-bipartite-linearization]].
