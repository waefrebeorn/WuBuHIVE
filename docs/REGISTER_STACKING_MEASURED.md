# Register stacking, measured against a real engine

Everything here comes from pricing an actual 26.07 B-parameter MoE engine (IQ2_XXS experts, mixed Q2_0/NVFP4 down
projections, q8_K activations) on its way to the GPU. The point of `wb_pack` is that the element width *is* the memory
accounting; these are the numbers it has to reproduce, and the one failure mode it could not see until now.

## The group sizes are real, and they divide or they lie

| format | group | metadata per group | bytes per group | elements in one row (K=1152) | whole groups |
| --- | --: | --- | --: | --: | --: |
| `Q4_0`  | 32  | 2 B `f16` scale | 18 | 1152 | 36 |
| `Q8_0`  | 32  | 2 B `f16` scale | 34 | 1152 | 36 |
| `Q2_0`  | 64  | 2 B `f16` scale | 18 | 1152 | 18 |
| `NVFP4` | 64  | 4 x 1 B `UE4M3` | 36 | 1152 | 18 |
| `q8_K`  | 256 | 4 B `d` + 16 x `i16` bsums | 292 | 1152 | **4.5** |
| `Q6_K`  | 256 | mixed | 210 | 2304 | 9 |

`wb_pack_group_bytes(elems, fmt, group, scale_bytes)` now prices the metadata that rule 2 of `wb_pack.h` says is not free,
and the self-check pins it against three layouts measured off the running engine:

```c
wb_pack_group_bytes(1152, WB_PACK_I2, 64, 2)   == 324   // Q2_0 down projection, rb from the tensor
wb_pack_group_bytes(1152, WB_PACK_I4, 64, 4)   == 648   // NVFP4 down projection, rb from the tensor
wb_pack_group_bytes(2304, WB_PACK_I8, 256, 36) == 2628  // 9 q8_K blocks x 292
```

## The failure mode: a group that does not divide the row

`1152` elements is **36 whole Q8_0 groups** but **4.5 q8_K groups**. Quantising 1152 values through a 256-element group
path leaves the last **128 elements unstacked** -- they keep whatever was in the buffer.

Measured consequence: a per-expert activation quantised that way produced a **374x relative error** against the reference
and looked exactly like a broken GPU kernel. The kernel was correct; the accounting was truncating.

So the rule is a gate, not a comment: `wb_pack_group_fits(elems, group)` must be true before a group size is trusted, and
the fix for a row that does not divide is a **tail path with the same exact arithmetic**, never a silent truncation.

## Why the width matters beyond allocation

The same census that makes residency predictable is also the throughput argument. On this engine, one `u32` register
holds 8 E2M1 codes (`i4`), 16 `i8`, or 32 `f16` -- and the fast kernels are the ones that consume a whole word at a time:
`dp4a` / `vpmaddubsw` over int8 lanes with the per-group scale applied once, rather than a float multiply per element.
An external engine that beats `llama.cpp` CUDA by 44 % does exactly this (`INT8xINT8` with `F16C` block scales) in
~500 KB of assembly. Packing density is not only how the budget fits; it is how the inner loop is written.
