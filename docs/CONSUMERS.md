# Consumers of the hive, and what they cost

The hive exists because three trees needed stable pointers with cache-friendly iteration. This page records what each
consumer actually does, measured, so the duplication decisions are evidence rather than taste.

## WWW (`wubuos/src/lua/www/~WuBu~/src/core/wb_hive.[ch]`) — vendored copy, now synced

Same module, copied in. It had drifted **194 lines** behind canonical, missing `clear_with`, block growth, validated
handles and the sorted drop index. Nothing failed; it simply rotted until someone read both files.
`make test-vendored` now fails loudly when it drifts again, and prints the exact `cp` to fix it.
The honest structural fix is a submodule or a build-time fetch instead of a copy, but that changes how WWW builds for
anyone who clones it, so it is a decision, not a cleanup.

## The brain (`wubuos/src/brain/src/wubu_hive.c`) — a second DESIGN, not a copy

The brain has its own 293-line hive: fixed 64-slot blocks holding `void*`, skipfield, freelist. Same pattern, different
contract: **it erases by payload pointer**, and that single choice is what it costs.

`make compare_brain` links both implementations, read-only, over identical work (100 k caller-owned ints: fill, foreach,
erase-and-reinsert every even slot, drain the rest). ns per slot-op:

| operation | brain, before | brain, after | canonical |
|---|---|---|---|
| fill | 8.7 | **6.4** | 4.3 |
| iterate | 2.1 | 2.3 | 1.2 |
| churn (erase even + reinsert) | **12 777** | **68.7** | 5.1 |
| drain (erase the rest) | **12 541** | **4.6** | 2.2 |

The brain's hive no longer scans to erase. It now keeps a pointer -> (block, slot) index,
built **lazily on the first erase** so insert pays nothing for an index it may never need
(building it eagerly made fill 125.7 ns -- slower than the scan it replaced; sizing it
exactly in one pass brought fill to 6.4, better than the 8.7 it started at). Churn drops
**186x**, drain **2 726x**, and the churn figure now includes the one-time index build
amortised over 100 k operations.

The gap is not constant-factor tuning. `wubu_hive_erase(h, ptr)` walks every block and every slot until it finds a slot
whose *value* equals `ptr` — O(capacity) per erase, so erasing N elements is O(N²). Canonical `wb_hive_drop(h, elem)`
takes the **slot address**, which is stable for the element's lifetime, and binary-searches a block index sorted by
address — O(log blocks). Measured spread at 100 k slots: **2 555x on churn, 7 377x on drain**.

Cost of the difference: canonical allocates a block index (one pointer per block) and requires callers to hold the slot
address, which is exactly what a stable container hands out anyway.

### Migration, when it is worth doing

Not a drop-in: brain call sites erase by payload, so they must keep the slot handle from insert. The path is

1. `wubu_hive_insert` returns the slot address instead of 0 (callers already ignore the result).
2. `wubu_hive_erase(h, ptr)` becomes `wb_hive_drop(h, slot)`; a temporary `wubu_hive_erase(h, ptr)` may keep the old
   signature by finding the slot once and caching the mapping, but the point is to remove the search, not hide it.
3. `clear_with` already matches canonical's `wb_hive_clear_with`, so teardown is unchanged.

**Done (2026-12-01):** the index above was added inside `src/wubu_hive.c` with no call-site changes, because 44 files
use `wubu_hive_t` and `test_hive_stress.c` reads `h.n_blocks`/`h.total_live`/`h.allocs` directly — the struct layout is
the contract. The full canonical migration (erase by slot handle, no index table at all) remains the better endpoint,
and is now a straightforward follow-up rather than an emergency.
