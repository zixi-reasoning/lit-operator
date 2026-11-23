# Development memory

These are exported notes from the author's Claude Code memory for this
project, first copied in on 2026-11-23 and re-synced from the live memory
before every push, so the GitHub copy is always the freshest version. They
record design decisions, corrections, and roadmap context that are not all
obvious from the code alone.

> **2026-11-23 hierarchy correction.** `M` = one vCPU with 128 compute
> clusters (lanes); 128 vCPUs = one SoC; QEMU's 128 vCPUs = 128 `M`; a
> `lane` is a compute cluster inside a vCPU. M0a has implemented the vCPU
> layer: one shared PC, group halt, per-lane registers/flags/SPSR. The older
> notes' "128 cores / hart / per-core PC" wording describes the pre-M0a flat
> implementation or the modern-CPU layer, not the current robot-group
> semantics. Fixed UMA: 8 GiB is
> one memory die, bandwidth 2^7 = 128 B/cycle (Apple-class); 2^8 is
> aspirational. See `lit-architecture.md`.

This directory is documentation only. Nothing here is compiled, and no build
script reads it. `MEMORY.md` is the index; the `lit-*.md` files hold the notes.

Paths such as `/Users/lizixi/...` refer to the author's Mac and are historical.
The source of truth for behavior is `docs/` plus the checks in `tools/`.
