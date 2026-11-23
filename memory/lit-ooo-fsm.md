---
name: lit-ooo-fsm
description: "Out-of-order execution in LIT is a four-state predecessor-count FSM (READY/ISSUE/EXEC/COMMIT), not a heuristic; implemented as lit_ooo with lowest-index issue and in-order commit"
metadata: 
  node_type: memory
  type: project
  originSessionId: 7b344f12-1212-48f4-86ed-fc3018d88d7f
  modified: 2026-11-23T10:33:52.252Z
---

**2026-11-23 user direction: make out-of-order execution a finite-state machine driven by predecessor counts, not a heuristic scheduler.** Quote: "把乱序执行做成一个有限状态机，再用前驱关系控制状态推进…乱序执行不要乱写启发式，直接把状态命名到操作码里面。" The machine is already a point-to-point evolving dynamic graph; enumerate it.

Design implemented in `include/lit_ooo.h` + `src/lit_ooo.c`:
- `typedef enum { LIT_OP_READY, LIT_OP_ISSUE, LIT_OP_EXEC, LIT_OP_COMMIT } LitOpState;` — no fifth WAIT state.
- For op `f_i`, `p_i = |Pred(f_i) \ D_t|`; it is eligible only when `p_i = 0`. A predecessor is spent at **commit**, not at EXEC.
- Three separate decisions: predecessor relation = may it execute; deterministic rule = which first; commit rule = when architectural.
- Policy is exactly "lowest-numbered eligible op"; commit retires from the window head in op order. Execution order may differ from commit order.
- External holds model an older in-flight predecessor outside the window and count in `p_i` until released.
- Stall returns -1 for a cycle or an unresolved external hold.

**2026-11-23 follow-up, superseded by M0a: the layer was welded into the clock loop, then removed.** M0a makes one `M` a vCPU whose 128 lanes share one PC, so nothing inside a vCPU can be reordered; OoO stays a standalone module and modern-CPU scheduling belongs to the 128-vCPU SoC layer. The historical wiring was: `m_cycle_begin` calls `lit_ooo_begin(live_count)` and maps op→hart for the live set; `m_cycle_step` admits each live hart via `lit_ooo_execute(op)` (READY→ISSUE→EXEC in one call, recording arrival order, returning 0 if not admitted) before `cpu_issue_one`; `m_cycle_commit` executes any unstepped live op so `lit_ooo_tick()` retires the live ops in live-hart order before installing `V_next`; halted harts are absent from the A64 issue window, but the graph commit is global over all 128 slots. QEMU's model symlinks include `lit_ooo.c`/`lit_ooo.h`; the current `lit-softmmu` build compiles the same module; it is not called per cycle. The broadcast and V snapshot make every live slot's operands available at the cycle boundary, so all live slot ops have `p_i=0`; execution order is hart arrival order, commit order is fixed, neither is guest-configurable. It changes neither `V` nor `d`. It is the **secondary adaptation to modern parallel CPUs, not a fourth architectural claim** — the user's three claims are broadcast, dynamic graph move, and weighted Hamming. Do not add a graph mode bit or MMIO page to "enable" OoO, and do not silently change the one-group-issue-per-cycle contract. `tools/ooo_check.c` (`ooo: 0 failures`) checks the diamond A→C→E, B→C, D→F, out-of-order issue [1,3,0,2] with in-order commit [0,1,2,3], external holds, cycle detection, 128-op limit, repeatability, and the arrival-order `lit_ooo_execute` path. `tools/pillars_check.c` checks all three claims, per-lane reconnection, and one-step collapse on one machine (1043 checks, 0 failures); it no longer exercises OoO, which is covered only by `ooo_check`. See [[lit-project-state]], [[lit-vm-roadmap]], [[lit-broadcast]].
