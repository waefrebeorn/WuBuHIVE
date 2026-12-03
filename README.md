# WuBuHIVE

**Stable-address storage with O(1) erase** — the substrate for anything that creates and destroys objects constantly and
must keep pointing at them afterwards. Extracted from the wubuwizard/slermes engine; used across ~WuBu~.

```c
wb_hive entities;
wb_hive_init(&entities, sizeof(entity), 256);

entity *e = wb_hive_emit(&entities);   /* the address is stable until drop */
e->target = wb_hive_emit(&entities);   /* point at it forever; nothing ever moves */

wb_hive_drop(&entities, e);            /* O(1): one skip byte + one freelist entry */
```

C11, no dependencies, no global state. `make` builds it; `make test` runs **23620 adversarial checks**.

```sh
git clone https://github.com/waefrebeorn/WuBuHIVE && cd WuBuHIVE
make && make test                                    # 23598 checks, 0 failed
make bench                                           # the numbers quoted below
cp -r templates/starter ~/myproject && cd ~/myproject && make && ./starter
```

> **~WuBu~ AGI** — one system, many repositories. This is the **hive memory substrate**. The Body is
> [WuBuOS](https://github.com/waefrebeorn/WuBuOS), the Brain wubuwizard, the Compiler WuBuNOS.

---

## The problem

You need a container of mutable objects where **an object's address never changes** and objects are **created and
destroyed constantly**. Every obvious container fails one half of that:

| container | stable address | random erase | locality | cost per object |
|---|---|---|---|---|
| `malloc`/`free` per object | yes | yes | **no** | allocator call, fragmentation |
| linked list | yes | yes | **no** | a node + a pointer chase per step |
| FIFO ring | yes | **no** | yes | — |
| `vector` + swap-erase | **no** — the swap moves the last element | yes | yes | `memmove` growth |
| `vector` + tombstones, compact later | no — compaction invalidates everything | yes | yes | two passes |
| **the hive** | **yes** | **yes** | **yes** | one skip byte + one freelist entry |

The hive is **linked fixed blocks + a skipfield + a freelist**:

```
struct block {
    unsigned char  *elems;   /* cap * elem_size, inline storage */
    uint8_t        *skip;    /* one byte per slot: 0 live, 1 erased */
    size_t          live, cap;
    struct block   *next;
};
```

Elements are stored **inline** in their block, so a block is an ordinary array and iteration walks memory sequentially.
Erasing moves nothing: it sets one byte and pushes the slot onto a LIFO freelist, which the next emit pops. Nothing is
ever compacted, so **an address handed out by `wb_hive_emit` stays valid until `wb_hive_drop`**.

That stability is the product. It means you can store raw pointers to elements in other structures — parent links,
queues, spatial-hash buckets, listener lists — and never repair them.

## Guarantees

- **Stable slots.** A live element's address never moves. No compaction, no handles going stale.
- **O(1) amortised insert.** Reuse a freelist slot, else append to the tail block, else open a new block.
- **O(1) erase** (`wb_hive_drop_at` with a handle) and **O(log blocks)** by bare pointer (`wb_hive_drop`, binary search
  over a sorted block index — see the numbers).
- **Cache-friendly iteration.** Contiguous element arrays; the skipfield skips holes one byte at a time.
- **Configuration survives `clear`.** `clear` is a content reset, not a de-initialisation.

## Modules

| Module | What it is | Depends on |
|---|---|---|
| `wb_hive` | linked fixed blocks + skipfield + freelist + sorted block index | — |
| `wb_tagheap` | Naughty Dog tagged-lifetime heaps (`alloc(tag, bytes, align)`, `reset_tag`) over hive memory, per-thread | `wb_hive`, `wb_tls` |
| `wb_frame` | bump allocator over caller-provided storage, reset in one store | — |
| `wb_pool` | worker pool: `submit` fire-and-forget, `wait`, `map(fn, n, nslots)` for data-parallel loops | `wb_hive`, pthread |
| `wb_budget` | named byte budgets that fail the build when exceeded | — |
| `wb_tls` | one pointer per thread, portably | — |
| `wb_atomic` | explicit memory-ordering wrappers | — |
| `wb_pack` | register stacking: element width as the memory accounting (f32/f16/i8/i4 per word) | — |

Headers are in `include/`, each self-contained and documented where it is declared.

## Numbers

`make bench` — single-threaded, 5 Mops, i7-14650HX. Reproduce it: a benchmark nobody runs is a claim, not evidence.

| operation | cost | note |
|---|---|---|
| hive emit + drop, one slot recycled | **6.3 ns** (158 Mops/s) | `allocs=1, reuses=4999999` |
| `malloc` + `free`, same cycle | 5.1 ns (198 Mops/s) | glibc fastbin — **malloc wins this one** |
| hive emit, growing to 5 M live | 9.5 ns (105 Mops/s) | 19 532 blocks, no recycling |
| iterate a full hive | **1.81 ns/elem** | whole-word fast path; `std::hive` measures 1.77 on a Xeon (Lemire) |
| `wb_hive_drop`, random order, 1172 blocks | **70.8 ns** | was **1810 ns** before the sorted block index |
| `wb_hive_drop_at` with a handle | 7.1 ns | no lookup at all |
| `wb_hive_drop` random, **growing** blocks (41 vs 1172) | **24.8 ns** | `wb_hive_init_growing(h, es, 256, 8192)` |

Read the second row honestly: **for a pure same-size alloc/free cycle, malloc is faster** — glibc's fastbin is a
one-slot LIFO too. The hive is not sold on that microbenchmark. It is sold on never moving your objects, on iterating
at 2 ns/element, and on erase that does not fragment. Where a workload drops in LIFO order the two are within noise;
where it iterates, the hive is far ahead; where it needs stable pointers, `malloc` is the only alternative and it costs
locality plus an allocator call per object.

Iteration improved to 1.81 ns/element with a whole-word fast path: eight skip bytes are read at once, and an all-live
word costs no per-slot branch. At 50 % holes it is 4.45 ns/live element — the boolean-skipfield penalty plflib's
comparison predicts, and the reason `docs/USAGE.md` §8 records jump-counting as measured-but-not-yet-attempted.
See that section for the prior art ([P0447](https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2022/p0447r19.html),
[Lemire's std::hive benchmarks](https://lemire.me/blog/2026/08/02/how-fast-is-c26s-stdhive/),
[plflib's skipfield comparison](https://www.plflib.org/skipfield_comparison.htm)) and what we deliberately did not copy.

The random-drop row is the one that changed this week: `drop()` used to walk the block list to find the block that owns
a bare pointer — 1810 ns/op at 1172 blocks, i.e. **257× slower than `drop_at`**. Blocks are now kept in an index sorted
by address and the lookup is a binary search, so the unlucky drop costs ~11 compares instead of 1172. If you know the
slot, `drop_at` is still 10× faster than that — the `wb_hive_slot {block, slot}` handle exists exactly for hot loops.

### Block growth is a policy, and it pays where it counts

`wb_hive_init` gives fixed-size blocks. `wb_hive_init_growing(h, elem_size, first_cap, max_cap)` doubles each block's
capacity up to `max_cap` — the shape `std::hive` uses by default (P0447: geometric growth between a minimum and a
maximum, default ceiling 8192). At 5 M elements that is **615 blocks instead of 19 532**, and it is measured, not
assumed:

| workload | fixed 256 | growing 256→8192 |
|---|---|---|
| append 5 M elements | 8.51 ns/op | 9.07 ns/op (**+6.6 %**) |
| 300 k elements, random-order `drop` | 67.8 ns/op (1172 blocks) | **24.8 ns/op** (41 blocks, **2.7× faster**) |

Growth costs a little on append (bigger `calloc`s, up to `max_cap-1` slots of slack) and pays back several times over
on the erase path, because `drop`'s binary search scales with the block count. For a churn-heavy hive — the case this
library exists for — use `wb_hive_init_growing`. It stays opt-in because `wb_hive_init`'s fixed blocks are what every
existing caller's capacity arithmetic assumes.

### When a stable pointer is not enough: handles

A stable address tells you the slot did not move. It cannot tell you the element is **still yours** — after a `drop`
the slot may already belong to somebody else, and a raw pointer to it reads their bytes happily. Opt into generation
counters and that becomes a detectable error:

```c
wb_hive_init_handles(&h, sizeof(ent), 256, 8192);   /* 4 bytes per slot */
wb_hive_handle hd = wb_hive_handle_of(&h, e);       /* validated reference */
ent *p = wb_hive_handle_get(&h, hd);                /* NULL once it is stale */
```

`handle_get` returns `NULL` when the slot was dropped, when it was dropped **and recycled by a different element**
(the generation differs), and when the hive was cleared — the block index is checked first, so a stale handle is
refused rather than dereferenced. Tested for all three in `make test-hive`, sanitizer-clean in `make san`.

The cost is honest: 4 bytes per slot, which is why it is opt-in rather than default. One caveat kept in the header: if a
hive is cleared and a *new* block happens to be allocated at the freed block's address, a handle into the old block can
alias. That is why `wb_hive_handle_drop` re-validates instead of trusting the handle, and why handles are for catching
lifetime bugs, not for replacing ownership.

## Register stacking: packing is the memory budget

The hive answers *where* an object lives. `wb_pack` answers *how big it is* in the only unit the
allocator spends — 32-bit words. One word holds `32 / bits` elements, so the same logical tensor
costs a different number of words depending on how it is stacked:

| stack | elements per word | 1 M elements |
|---|---|---|
| f32 | 1 | 4,000,000 B |
| f16 | 2 | 2,000,000 B |
| i8 | 4 | 1,000,000 B |
| i4 | 8 | 500,000 B |

That table is what turns a fixed budget into a decision made *before* allocating: how many
weight blocks can be resident, whether a tensor fits beside its transients, which precision a
layer can afford. Measured in WuBuMM's H3 engine (2026-12-03), one 385,351,680-element slot
layout prices at **735 MB f16, 367.5 MB i8, 183.8 MB i4** — so a 1,536 MB budget holds 2, 4 or
8 slots respectively. The engine's GEMM transients are what overflow that budget, which is why
the same 8 GB card behaves completely differently at i4 than at f16.

Two invariants, both gated in `tests/wb_pack_test.c` (39 checks):

1. **A partial word is still a word.** 1 i4 element costs 4 bytes; 9 cost 8. Rounding element
   counts down to whole words under-allocates by up to `epw - 1` words per tensor — the bug that
   makes a budget look satisfied and then OOMs.
2. **Scale/metadata is not free and is not included.** A packed weight tensor carries a scale per
   group; callers must add that with the same rounding, or the number is a lower bound wearing an
   exact number's clothes.

```c
#include "wb_pack.h"
size_t need = wb_pack_bytes(385351680, WB_PACK_I4);            /* 183.8 MB  */
size_t fit  = wb_pack_slots_that_fit(1536u<<20, 385351680, WB_PACK_I4);  /* 8 */
```

## Documentation

- **[`docs/USAGE.md`](docs/USAGE.md)** — the manual. The contract in full, the three mistakes everyone makes, recipes
  (entity stores, pools with erase-during-iteration, elements that own memory, per-frame scratch, tagged lifetimes,
  budgets), when *not* to use it, and migrations from `malloc`-per-object, FIFO rings, and `vector` + swap-erase.
- **[`examples/spatial_hash.c`](examples/spatial_hash.c)** — a spatial hash whose buckets hold raw `entity*` across
  4000 emits, 1334 drops and 500 slot reuses, with the assertion that would fail under `vector`+swap-erase: every
  surviving pointer still identifies its own entity. Built and run by the gate (`make test-examples`).
- **[`templates/starter/`](templates/starter/)** — copy-me project, also built by `make starter` so the docs cannot
  drift from something that compiles. Shows stable addresses across 400 churn cycles, `drop_at` sweeps, and
  `clear_with` teardown.

## The three things people get wrong

1. **`emit` does not zero.** A recycled slot holds the previous tenant's bytes — stale pointers included. Write every
   field.
2. **`clear` is not a destructor.** It frees the block array and nothing else. If elements own memory, use
   `wb_hive_clear_with(h, dtor)`, which visits every *live* element exactly once.
3. **Iteration is slot order, not creation order.** Store a sequence number if order matters.

## Build and test

```sh
make          # build build/libwubuhive.a
make check    # every gate + the starter template: the portable green light
make test     # run every gate
make bench    # the measurements above
make starter  # build the template, so the docs cannot drift from what compiles
make san      # every gate + the example under ASan+UBSan (needs a sanitizer runtime)
sh tools/gates.sh   # run the gates and assert the check count below is still true
```

`make check` is the target to run on any toolchain. `make san` is deliberately separate: a toolchain with no
`libasan`/`libubsan` (this box's MSYS2 gcc ships neither) cannot run it, so the target names the missing library and
**exits 2** instead of passing quietly — a skip that looks like a pass is how "verified" becomes a lie. CI runs the real
thing on Linux with both gcc and clang.

`make test` runs eleven gates: `test-hive`, `test-tagheap`, `test-budget`, `test-frame`, `test-atomic`, `test-tls`,
`test-pool`, `test-threadheap` — **23598 checks, 0 failed**. They are adversarial, not smoke tests: holes at block
boundaries, double-drop, unknown-pointer drop, freelist exhaustion and recycling, address stability across churn,
destructor counts under `clear_with`, scrambled drop order, NULL callbacks, and `wb_hive_validate` catching a corrupted
live count, an unsorted block index, and a short index (`-1`…`-6`).

`test-tagheap-model` does the same for the tag heap, where the promise is different and sharper: this heap has
no `free(ptr)`, so a block keeps owning its bytes until `reset_tag`, and **two live allocations may never share a
byte**. A 256-byte block with 40-byte requests forces the block-switch path a single 128+128 case never reaches.
It found that a *filled* block was marked free while it still owned live bytes, so `block_new()` handed the same
registry record straight back with `used = 0` — with a 64-byte block, three live 60-byte allocations all returned
the same address and the first two were silently overwritten. Ownership now ends only at `reset_tag`. Proved by
reintroducing the defect in a scratch copy: the gate reports 111 failures, all `a live allocation never overlaps
another live one`.

`test-atomic-model` checks the ordering contract that the pool and the per-thread heaps are built on, which no
amount of single-threaded arithmetic can reach: **exact** sums under 8 threads × 100,000 relaxed increments, three
rounds running; the **multiset of `fetch_add` previous values** (each predecessor claimed exactly once — a sum can be
right while two threads claim the same value and another is never claimed); 400 release/acquire hand-offs carrying a
two-field payload, verified by the consumer only after it acquires the flag; 200 sequential handbacks that must be
exact; extremes (`INT_MIN`, `INT_MAX`) round-tripped; and 1000 single-threaded ops against an arithmetic model.
Proven by injection: replacing the atomic add with a load/store pair (a lost-update race) fails the sum and both
multiset checks.

`test-frame-model` guards the bump allocator by invariant rather than example: on a deliberately **misaligned**
buffer, every request must come back aligned to its asked-for power of two, inside the buffer, with
`used == (ptr - base) + bytes` (the padding is counted) and `used + left == cap`; a refusal must be inert; no two live
blocks may overlap; a perfectly-sized final allocation must fit. The documented determinism claim is exercised
directly — the same sequence, reset and replayed, returns the same addresses and the same `used()` — and then 2000
random allocations re-check every invariant after each one, counted as one assertion per op so the total is
identical on every platform (an earlier version counted refusals, which vary with the buffer's address alignment —
clang measured one more check than gcc and the enforced claim caught it). Proven by injection: dropping the padding from `used`,
offering one byte too many at the boundary, or ignoring alignment each turn the gate red.

`test-budget-model` checks the module that turns "we are a bit over" into a red build. Every rule it holds is
arithmetic, so it is compared against a reference model over a deterministic pseudo-random stream of 2000 mixed
charge/refund/reset ops across three budgets (unlimited, small, large), field by field: `used`, `peak`, `over` and
`ok` on all three after every op. Around that it pins the edges that have bitten allocators forever — a **refund
larger than the charge clamps at zero** rather than wrapping to `SIZE_MAX`, which would make a budget permanently
over and block every later frame; `peak` is history and survives `reset`; `over` is sticky inside an epoch and cleared
by one; limit 0 is unlimited; unknown names and `NULL` sets are no-ops; the table refuses a 33rd declaration instead
of overrunning. Proven by injection: removing the refund clamp, the over-clear, or the peak-keep each turns the gate
red (the last also diverges from the model at op 5).

`test-tagheap-model` drives the tag heap's arithmetic with a deterministic op stream (aligned sizes,
`reset_tag`, budgets) and checks the invariant no hand-written case reaches: a full block must keep owning its live
bytes, and two live allocations must never share one. Two guarantees it now pins, both of which the header implied by
silence and the code got wrong: a request **larger than the block cap** must be served (it sized every block to
`block_cap`, so a 100,000-byte request on a 64-byte heap returned `NULL` with nothing wrong at the call site), and
`reset_tag` must clear the tag's **over-budget flag** with its bytes, or one frame's overflow condemns every later
frame. Both are proven against the old code: restoring either behaviour fails exactly one check. It also checks that
per-thread heaps keep private accounting over shared bytes, and that `thread_reset` only clears the caller's heap.

`test-pool-model` treats the worker pool's promise as arithmetic, not threading: `wb_pool_map()` must split
`[0,n)` into contiguous, disjoint chunks covering every element exactly once, hand each chunk a unique slot, and
produce the *identical* split at 1, 2 and 4 threads — callers reduce slot partials, so a partition that moves changes
their answer. It found one measured defect: the chunk formula was `(long)i * n / nslots`, and `long` is 32 bits on
Windows, so a 300,000-element panel with 60,000 slots left **299,680 elements uncovered** (and negative quotients
would hand others out twice as the panel grew). It also closed a latent one found by reading: if the job hive ever
refused a record, `map()` returned at once — the rest of the partition was never submitted, `wb_pool_wait()` was
skipped so already-submitted chunks were still running, and the caller was free to free the buffers those workers
were writing into. The hive grows, so this was **not reproducible under normal memory** and is a hazard, not a
measured defect; `map()` now waits for a recycled record and always waits before returning, which removes the path.

`test-hive-oom` is the gate for the assumption every module in the substrate makes and none of them tested:
that **malloc returns**. A single chosen allocation is made to fail and the ordinal is swept across the whole
workload (400 values of `k`, so the failure lands in block creation, in a block index growth, and in the freelist's
own growth), and after every phase the hive must still satisfy `validate() == 0`, account for exactly the operations
that succeeded, and never hand out an address that is already live. A failure in the freelist's growth may cost a
reusable slot — that is documented — but it must not corrupt the hive. Because the injection has to rename the
allocator inside the module under test and nowhere else, `tests/oom_hive.c` compiles `wb_hive.c` in a TU that
includes `tests/oom_alloc.h`; the rest of the tree is untouched. Proven by injection: making `bidx_add` swallow its
`realloc` failure (return success) turns the gate red.

It also earned its keep immediately: LeakSanitizer flagged 12 leaked blocks (608 bytes) in the first CI run, and the
gate reproduces the same leak deterministically at `k=2`. The cause was two failure guards in `wb_hive_block_new`
instead of one — the `elems`/`skip` guard freed those two arrays but not the `gen` array that had already been
allocated successfully. One failure path that frees all three fixed it.

**This gate found a deadlock on its first day.** It hung about 5% of runs on Windows and stalled the clang CI leg for
25 minutes. A watchdog inside `wb_pool_wait` showed `pending = 3, head = NULL, tail = NULL`: jobs had been popped and
never completed. The cause was not in the pool — `wb_hive_drop_at` erased the slot and *then* tried to record it in the
freelist, so an allocation failure left a hole below `live`, and the next `emit` handed out a slot that was still live.
Two jobs then shared one record, the linked queue lost entries, and `pending` never reached zero. `drop_at` now
**reserves freelist capacity before mutating anything and refuses the drop if it cannot** (the element stays live until
`clear`), which is the only failure that keeps the append invariant intact. A deterministic regression for it lives in
`test-hive-oom`: fail the freelist growth, attempt a drop, then emit and require the new element not to be the live one
whose drop was refused.

`test-threadheap-life` proves the newest rule: a per-thread heap belongs to its thread and must not outlive it. It
caught two bugs in one afternoon. Nothing released a thread heap at all, so a process that churns threads collected a
2 MB block per thread for its life. Then, once release existed, the pool's worker exited through an early
`return NULL` and skipped the teardown, so a destroyed pool still stranded one heap per worker. The gate holds twelve
threads' heaps live at once (a barrier, not a hope) to prove they are distinct, compares each tag's accounting against
a model built by the same loop that allocates, and counts through the hooks so "released" means the counter went back
down.

`test-threadheap-life` also forced the harness itself to be fixed: the allocation counters were plain `long`s that
several threads incremented at once, so the same run reported 1, 2 and 27 outstanding allocations. They are atomics
now, and the shim can dump every surviving allocation by size (`WB_OOM_DUMP=1`) instead of leaving a bare count to be
guessed at.

`test-pool-map-oom` came out of a mutant that the whole suite let through. The job queue is not fixed capacity, so the
only way `wb_pool_map` can fail to enqueue is a failed allocation -- and when that happened with nothing in flight, it
waited on a condition variable that no worker could signal, because no worker had a job. The panel hung forever: the
gate proves it with a watchdog rather than letting CI's timeout report "something was slow". A failed allocation is now
retried a bounded number of times (`WB_POOL_ENQUEUE_RETRIES`), `wb_pool_map` returns 0 or -1 instead of abandoning work
behind a `void` return, and the comment that claimed a "fixed-capacity hive (64 records in flight)" is gone -- it
described a queue that grows.

The policy those gates enforce — fail with `NULL`, reserve before mutate, refuse rather than corrupt, teardown always
releases — is written down in [docs/ALLOCATION_FAILURE_POLICY.md](docs/ALLOCATION_FAILURE_POLICY.md), with the three
industry policies it chooses between and an explicit list of what is *not* claimed.

`test-tagheap-oom` covers the heap with no `free(ptr)`: a tag owns its bytes until `reset_tag`, so a failure must not
lose the block a tag is already using, must keep the other tags' live bytes untouched, and must still release every
buffer. Its accounting is exact (`used += bytes`, `peak` = max), so the gate compares `used`/`peak` per tag against a
model at every `k`. Proven by three injections: forgetting a buffer in `free`, walking every block in `reset_tag`
instead of only its own tag, and returning the block base from `alloc` — each turns it red. The second one was missed
by the first draft of the gate (the per-tag counters are separate fields and stay put), so the gate now also requires
that the next allocation for an untouched tag never lands on bytes that tag is still holding.

`test-pool-oom` is the same treatment for the one component that owns threads, where an out-of-memory path can leak
*or* hang: at every `k`, a pool that fails to start must leak nothing and leave no thread behind, every submit that
returned 0 must have run by the time `wb_pool_wait`/`wb_pool_free` returns, and `wb_pool_free` must return outstanding
allocations to zero. Proven by injection: dropping `free(p)` from the failed-start path turns the gate red.

`test-hive-model` also pins the lifetime edges that an op stream will not produce on its own: a second
`handle_drop` on the same handle is **stale** (-1), not a double free; the slot that comes back after a drop carries a
**different generation**, so the old handle reads as stale rather than as the new tenant; `handle_of` on a pointer the
hive never emitted returns `{NULL,0,0}`; `drop_at` twice is inert; and a handle taken before `clear()` reads as stale
afterwards, twice over.

`test-hive-model` is the one gate that does not trust this repository's idea of correct: it keeps a flat-array
reference model beside the hive and replays deterministic pseudo-random op streams (emit, drop by pointer, drop by
slot, deliberate double-drops, handle probes) over fixed, geometric-growth and handle-enabled configurations,
cross-checking `wb_hive_validate`, the live count, capacity, `empty()`, and the live set seen through `foreach()`
after every operation. It found two real defects on its first run: `wb_hive_capacity()` reported
`n_blocks × block_cap` (16 slots for a hive holding 40, because geometrically grown blocks do not share the first
block's capacity), and `wb_hive_handle_get()` binary-searched the *element*-sorted block index by *block* address, so
a live handle could read as stale — and `handle_drop` would then refuse to release a live element. The address index
is now its own sorted array, and `wb_hive_validate` returns `-6` if it ever disagrees with the block list.

`make test-vendored` fails if a consumer that **vendors** this module holds a copy that has drifted (currently the WWW
repo's `src/core/wb_hive.[ch]`, which is how the two silently diverged by 194 lines until it was noticed). It prints the
canonical and vendored hashes and the exact `cp` to fix it; on a machine with no consumer it exits **77** and is treated
as a skip, never a pass. `WUBU_HIVE_CONSUMERS="/a /b"` points it wherever the copies live.

`make san` builds the same gates plus the example under **AddressSanitizer and UndefinedBehaviorSanitizer** and runs
all nine. That target exists because its first run found a real bug — the suite itself dropped three elements that still
owned `strdup`ed strings, which is precisely the `drop`-is-not-a-destructor hazard this README lists under "the three
things people get wrong". The leak was in the test, the lesson was in the library. It is enforced in CI on Linux/gcc and
Linux/clang; where the runtime is missing the target refuses rather than reporting a clean run it did not have.

The list of sanitized binaries is itself checked: `SAN_BINS` and the `build/san/...` rules must name the same set, and
`tools/gates.sh` fails and names the offender when they do not. That guard exists because they diverged — the atomic,
budget and frame model gates each grew a `build/san/` rule but were never added to `SAN_BINS`, so `make san` built the
rules never and ran them never, which is a skip dressed as a pass. It now prints `san-coverage  N binaries (N listed /
M rules)` on every run.

**The check count is enforced, not asserted.** `tools/gates.sh` runs every counted gate, sums what each one reports, and
fails when the total stops matching this README — so the number can only move when the code does. It is also what made
the drift visible when validated handles landed and the claim still said 5254.

`wb_hive_validate` is the gate to call from your own tests: it checks every invariant and returns the first violation
as a negative code.

On Windows the threaded gates link winpthreads statically (`PTHREAD := -static` in the Makefile). The static
`libpthread.a` still imports `libwinpthread-1.dll` through emutls, so only `-static` removes the dependency — and this
machine's Code Integrity policy blocks that DLL outright.

**Building on Windows.** The Makefile selects its recipes per platform instead of assuming a POSIX shell: on
`Windows_NT` it runs under `cmd.exe`, creates directories with the shell builtin, normalises `/` to `\` for executable
paths and drops the `./` prefix. All three matter, and the directory one is worse than cosmetic — a bundled `mkdir.exe`
ahead of the real one on PATH fails with *Access is denied*, which aborted the build before the first file compiled, and
`./build/x.exe` is not a runnable path under `cmd`. Use `mingw32-make` (`make` is not on PATH in a stock MSYS2 shell),
and prefer the make targets over typing binary paths by hand.

The Makefile picks its shell from `MAKE_HOST`: a native `mingw32-make` (default `sh.exe` here is the
unusable bundle on PATH) gets `cmd.exe`, while an MSYS2/Cygwin make — a POSIX build that always invokes
`SHELL -c` — keeps `/bin/sh`. Handing cmd to the POSIX make is not a style choice: cmd prints its banner,
echoes the recipe and exits 0, so the build reports success and compiles nothing.

## Portability

**Thread-local storage.** `wb_tls` is the one place that knows the answer:

- Windows: Win32 TLS (`TlsAlloc`/`TlsGetValue`/`TlsSetValue`). `_Thread_local` under a static link routes through
  emutls, which imports `libwinpthread-1.dll`.
- POSIX: `pthread_key_create`/`pthread_getspecific`/`pthread_setspecific`.

Both expose the same three calls, plus `wb_tls_slot()`: a process-wide lazily-created singleton slot, which is what
`wb_tagheap_thread()` uses for its per-thread heaps.

**Threads.** Only `wb_pool` and the two threaded gates need pthread. Everything else is single-threaded and lock-free
by construction.

## Reuse

Copy `include/` and `src/` into a project, add `-Iinclude`, and compile the `.c` files you use — `wb_hive.c` is the
only mandatory one. `build/libwubuhive.a` is there if you would rather link an archive. `templates/starter/` is a
working example of exactly that (`make HIVE=/path/to/WuBuHIVE` if you move it outside the repo).

Nothing here includes a project header, and nothing here allocates behind your back beyond the blocks the hive itself
manages.

## Layout

```
include/   wb_hive.h  wb_tagheap.h  wb_budget.h  wb_frame.h
           wb_atomic.h  wb_tls.h  wb_pool.h  wb_pack.h
src/       wb_hive.c  wb_tagheap.c  wb_budget.c  wb_frame.c
           wb_tls.c  wb_pool.c  wb_pack.c
tests/     one gate per module, plus the threaded pair
tools/     bench.c — the measurements above
docs/      USAGE.md — the manual
templates/ starter/ — copy-me project
```

## Where it came from

Slermed from the wubuwizard/slermes HIVE (`wubu_hive.c`) and re-cut as the reusable substrate it always was. In
wubuwizard, WuBuOS and slermes the hive replaces FIFO rings and `malloc`/`free` chains for exactly the reasons above:
mutable state with stable addresses, at high churn.

## License

WaefreBeorn Umbrella License v3.0 — see [LICENSE](LICENSE).
