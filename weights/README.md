# LITOperator causal tree

`LITOperator-community_open_pretrain.safetensors` is a snapshot of the
LIT causal tree after an open-set pass over `lerobot/community_dataset_v3`.

- nodes: 635,998
- seen keys: 635,458
- open nodes: 318,269
- last subdataset: `lerobot/community_dataset_v3/1g0rrr/demo3_frames_grab3`
- format: safetensors, one tensor per node field (`parent`, `act_*`,
  `key_*`, `g`, `depth`, `goal`, `dead`, `open`)
- license: MIT

Load it with the C core:

```c
lit_search *s = lit_search_load_safetensors(&host, path);
```

or inspect it with `demo/tree_io.py` (numpy). The tree is append-only:
a node index is stable across snapshots. Duplicate keys are intentional
in an open-set tree (a sampled counterfactual can land on a seen state).
