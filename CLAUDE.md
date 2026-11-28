# Lit

Two cores, nothing else:

- `lit/lit_core.c` / `lit/lit_core.h` — the LIT algebraic core: VF
  state, reconnect, strict-less weighted Hamming, the L mask, clusters,
  `LIT_FLAT=6` (one tick applies F^64). Do not change the semantics.
- `wasm3/` — the WebAssembly bytecode machine (vendored upstream, MIT).

The machine belongs on the physical machine. Everything between the two
cores and the metal — Linux, compilers, UML, brute-force translators,
host drivers — is a showpiece, not the product. If it differs from the
metal, it cannot reach the optimum.

No Python, no UML, no third-party Linux port, no build harness, no
samples. Just LIT and WASM.
