## 2026-12-03 -- register stacking meets a real engine

* `wb_pack_group_bytes()` / `wb_pack_group_fits()`: the per-group scale metadata that rule 2 said "callers must add" is
  now priced by the module, and the self-check pins it against three layouts measured off a live engine
  (`Q2_0` 324 B, `NVFP4` 648 B, `q8_K` 9 x 292 B for a 1152/2304-element row).
* `WB_PACK_I2`: 2-bit codes, 16 per word -- what `Q2_0` and the `IQ2_*` families actually store.
* New `docs/REGISTER_STACKING_MEASURED.md`: the group table, the **divisor trap** (1152 is 36 whole 32-groups but 4.5
  256-groups; truncation there produced a 374x error that looked like a broken kernel), and why width is a throughput
  argument as much as an allocation one.
* New `docs/HIVE_AS_GPU_RESIDENCY.md`: the engine's residency slot table as a hive consumer, the four rules it already
  enforces (tuple identity, block-level padding, ownership flag, LRU clock), the measured 4096 slots / 192 slabs / 97.7 %
  hit rate, and the one thing it still lacks -- a per-slot generation counter.

## 2026-12-03 -- register stacking meets a real engine

* `wb_pack_group_bytes()` / `wb_pack_group_fits()`: the per-group scale metadata that rule 2 said "callers must add" is
  now priced by the module, and the self-check pins it against three layouts measured off a live engine
  (`Q2_0` 324 B, `NVFP4` 648 B, `q8_K` 9 x 292 B for a 1152/2304-element row).
* `WB_PACK_I2`: 2-bit codes, 16 per word -- what `Q2_0` and the `IQ2_*` families actually store.
* New `docs/REGISTER_STACKING_MEASURED.md`: the group table, the **divisor trap** (1152 is 36 whole 32-groups but 4.5
  256-groups; truncation there produced a 374x error that looked like a broken kernel), and why width is a throughput
  argument as much as an allocation one.
* New `docs/HIVE_AS_GPU_RESIDENCY.md`: the engine's residency slot table as a hive consumer, the four rules it already
  enforces (tuple identity, block-level padding, ownership flag, LRU clock), the measured 4096 slots / 192 slabs / 97.7 %
  hit rate, and the one thing it still lacks -- a per-slot generation counter.

## 2026-12-03 (register stacking: the packing table is the memory budget)

- **`wb_pack` added: element width as the memory accounting.** `wb_pack_elems_per_word(fmt)` is
  1/2/4/8 for f32/f16/i8/i4; `wb_pack_bytes()` converts an element count to word-rounded bytes;
  `wb_pack_slots_that_fit()` answers residency from a budget. Pure integer arithmetic, no
  allocation, no globals — a size table that can be wrong inside a malloc is not a size table.
- **A partial word is still a word.** 1 i4 element costs 4 bytes, 9 cost 8. Rounding element
  counts down to whole words silently under-allocates by up to `epw-1` words per tensor. Gated.
- **Scale/metadata is explicitly out of scope**, and the header says so: a packed tensor carries
  a per-group scale that callers must add with the same rounding, or the budget is a lower bound.
- Gate: `tests/wb_pack_test.c`, 39 checks, including SIZE_MAX overflow refusal, exact-boundary
  budgets (one byte short fits zero), and the ratio invariant (exact on word multiples, within one
  word otherwise — rounding must never make a narrower format cost more than half a wider one).
- Provenance: this is the packing census from WuBuMM's H3 hive (2026-12-03), where a
  385,351,680-element slot layout prices at 735 MB f16 / 367.5 MB i8 / 183.8 MB i4 and a 1,536 MB
  budget therefore holds 2 / 4 / 8 blocks.

## 2026-12-01 (the map deadlock a mutant exposed)

- **`wb_pool_map` deadlocked on an allocation failure with no jobs in flight.** Its enqueue loop waited on `p->cv` for
  a worker to recycle a record; with `pending == 0` no worker holds a record, so nothing could ever signal. Found by
  fault injection: `tests/wb_pool_map_oom_test.c` fails the first allocation the map attempt makes and runs under a
  watchdog, so the deadlock is reported as a failed check instead of a CI timeout. It waits only when jobs are in
  flight, otherwise retries `WB_POOL_ENQUEUE_RETRIES` times and then reports.
- **`wb_pool_map` returns `int`**: 0 complete, -1 stopped early (shutdown, or an allocation failure it could not get
  past). A `void` map that abandons part of a panel cannot be checked by its caller.
- **The queue comment was false.** It claimed a "fixed-capacity hive (64 records in flight)"; the hive grows 64 at a
  time and `wb_hive_emit` fails only when an allocation fails. The comment now says that, and the retry policy follows
  from it.
- The gate was vacuous in its first draft (32 chunks fit in the first block, so the injected failure never happened and
  a truncating mutant passed). It now submits `WB_POOL_JOBS_CAP + 32` chunks to force growth and asserts the injection
  actually fired. Mutation check: truncating mutant fails 2 of 4 checks; the real code passes all 4.
- **Persistent-failure mode in the OOM shim** (`g_fail_from`): one-shot injection can always be survived by retrying
  once, so it cannot test whether a retry loop *terminates*. Phase 2 of the gate fails every allocation from a chosen
  ordinal, uses a fresh pool (a recycled freelist is exactly what makes a permanent failure survivable), and requires
  `wb_pool_map` to return -1 having run nothing. Mutation check: restoring the unconditional
  `pthread_cond_wait` makes phase 2 deadlock and the watchdog fails the gate with exit 2.

## 2026-12-01 (thread heaps, and the hardcoded numbers that hid two bugs)

- **Thread heaps now die with their threads** (`wb_tagheap_thread_free`), and the pool calls it from every worker exit.
  Two bugs, one afternoon: nothing released a thread heap at all (2 MB per thread for the life of the process), and
  the release, once added, was skipped because the worker exited through an early `return NULL` instead of falling
  through to the teardown.
- **The TLS singleton is retryable.** Both platforms latched a failed first allocation permanently: Windows returned
  `TRUE` unconditionally from the `INIT_ONCE` callback, and `pthread_once` cannot re-run an initialiser. A single OOM
  at the wrong moment disabled per-thread heaps for the rest of the process. Windows now returns success only when the
  slot exists; POSIX uses an atomic fast path with a mutex around creation.
- **The gate harness was not thread-safe.** `g_outstanding` was a plain `long` incremented by every worker, so the
  same run reported 1, 2 and 27 live allocations and the gate called it a leak. The counters are atomics, and the
  shim can now dump every survivor by size (`WB_OOM_DUMP=1`) — a count with no sizes is a guess.
- **De-hardcoded, project-wide.** `WB_HIVE_INITIAL_{BLOCK,BIDX,FREE}_CAP`, `WB_HIVE_LANES`,
  `WB_HIVE_INVALID_{LIVE,TOTAL,FREELIST,SKIP,BIDX,BIDX_PTR}`, `WB_POOL_JOBS_CAP`, `WB_TAGHEAP_BLOCK_BYTES`,
  `WB_TAGHEAP_REGISTRY_CAP` replace the literals that were spelled out at each site (8 / 16 / 64 / 2<<20 and bare
  -3..-6 return codes). The gate roster is no longer duplicated: `tools/gates.sh` asks `make print-gates`, so a gate
  added to the Makefile can no longer be silently uncounted.
- **`make strict`** compiles every source with `-Wconversion -Wsign-conversion -Wshadow -Wcast-align -Wpedantic
  -Wstrict-prototypes -Wmissing-prototypes -Werror`; it is a CI step on all four legs.
- **A literal `
` in the Makefile's gate list** (an escaped newline pasted as text, not a line continuation) is gone.
- **`-Wcast-align` under clang was a true positive**, not a warning to silence: `wb_tagheap` reached into the hive's
  `unsigned char *` storage and cast it straight to `wb_tagheap_block *`, claiming char alignment for bytes that have
  malloc's. `wb_hive_elem_at()` returns the slot as `void *` so the consumer gets a typed pointer without a
  weaker-alignment cast. Named the remaining sizing literals in `tools/bench.c` and `examples/spatial_hash.c`, and
  made the hive OOM boundary test size itself from `WB_HIVE_INITIAL_FREE_CAP`.
- New gate `test-threadheap-life` (15 checks). Suite total **23613**; sanitizer coverage 19 binaries.

## 2026-12-01 (tagheap: no free(ptr), so the failure paths differ)

- **New gate `test-tagheap-oom` (309 checks)**. `wb_tagheap` owns memory by tag and releases it with `reset_tag`, so an
  allocation failure must not lose the block a tag is already using, must not disturb other tags, and must not leak a
  buffer. `used += bytes` and `peak = max` are exact, so the gate compares both per tag against a model at every `k`,
  over a 300-ordinal sweep with 120 mixed allocations (tags 0-2, sizes 1-40, alignments 4-32).
- **The first draft of the gate was too weak and an injection proved it**: making `reset_tag` walk every block instead
  of only its own tag stayed green, because each tag's `used` is a separate field that survives its block being marked
  free. The gate now also requires that the next allocation for an untouched tag never returns bytes that tag is still
  holding. Two other injections (leak in `free`, `alloc` returning the block base) were caught as written.
- Sanitizer coverage 18 binaries; suite total **23598 checks** (fifteen gates).

## 2026-12-01 (a 5% deadlock in the pool, root-caused to the hive's drop path)

- **Symptom**: the new pool OOM gate hung ~5% of runs on Windows, and the clang CI leg sat in `tools/gates.sh` for 25+
  minutes.
- **Evidence**: a watchdog in `wb_pool_wait` printed `pending=3 head=NULL tail=NULL` — jobs popped, never completed,
  and no longer in the queue. Instrumenting the worker stages ruled out the pool: every lost job had been handed the
  same arena slot as another live one.
- **Root cause** in `wb_hive_drop_at`: it marked the slot erased, decremented `live`, and *then* called `free_push`,
  which could fail because growing the freelist needs memory. A failed push left a hole below `live`, and the append
  path (`slot = block->live`) then wrote into a slot that was still live. Two jobs in one record → the pool's linked
  queue lost entries → `pending` never reached zero → `wb_pool_wait` slept forever. The old code called this "the slot
  leaks (no reuse)"; it was an invariant break wearing a leak's clothes.
- **Fix**: `wb_hive_free_reserve()` grows the freelist *before* anything is mutated; `drop_at` **refuses the drop** when
  the reservation fails, leaving the element live (released by `clear`/`clear_with`). The append invariant holds, so no
  slot is ever handed out twice. Documented in `wb_hive.h`.
- **Proof**: 200 consecutive pool-gate runs, 0 hangs (was ~5%); deterministic regression in `test-hive-oom` fails on
  the old ordering ("so the drop is refused: the element stays live") and passes on the fix.
- `test-hive-oom` is 423 checks; suite total **23289** (fourteen gates).

## 2026-12-01 (pool: threads plus out-of-memory, the combination that leaks or hangs)

- **New gate `test-pool-oom` (123 checks)**. The pool owns threads, so its failure paths can leak *or* hang. One
  chosen allocation fails (swept over 120 ordinals) and the requirements are: a failed start leaks nothing and leaves
  no thread running; every submit that returned 0 has executed by the time `wb_pool_wait` or `wb_pool_free` returns;
  `wb_pool_free` returns outstanding allocations to zero.
- Jobs count into an atomic from their own slot, so the harness never races with itself.
- **Proven by injection**: dropping `free(p)` from the failed-start path turns the gate red.
- Sanitizer coverage 17 binaries; suite total **23281 checks** (fourteen gates).

## 2026-12-01 (the OOM gate found a real leak on its first CI run)

- **Leak, fixed**: `wb_hive_block_new` had two failure guards. When `elems` or `skip` failed to allocate, the guard
  freed those two and the block — but not the `gen` array it had already allocated successfully. LeakSanitizer
  reported 12 blocks / 608 bytes on the first CI run of the new gate; the gate reproduces it deterministically at
  `k=2`, on Windows, with no sanitizer. Replaced by **one** failure path that frees all three arrays (`free(NULL)` is
  a no-op).
- The gate now also counts outstanding allocations in the shim (`successful allocs - frees`) and asserts zero after
  every teardown, so a leak on any failure path is caught on every platform, not only where ASan runs.
- `test-hive-oom` is 415 checks; suite total **23158** (thirteen gates).

## 2026-12-01 (OOM: what happens when malloc says no)

- **New gate `test-hive-oom` (414 checks)**. Every module here assumes the allocator returns; nothing tested what
  happens when it does not. The gate fails one chosen allocation by ordinal and sweeps the ordinal over 400 values, so
  the failure lands in block creation, in a block-index growth and in the freelist's own growth. After each workload
  the hive must validate, keep exact live accounting, and never return an address that is already live; a 40-element
  phase then injects the freelist-growth failure specifically, drops everything, and requires the hive to still
  allocate afterwards.
- **Injection is local**: `tests/oom_alloc.h` renames malloc/calloc/realloc/free, and `tests/oom_hive.c` compiles
  `wb_hive.c` + `wb_tls.c` in that one TU. No build flags, no linker `--wrap` (which produced a broken binary on this
  PE toolchain), and the real module is untouched.
- **Proven by injection**: making `wb_hive_bidx_add` swallow its `realloc` failure turns the gate red.
- Sanitizer coverage now 16 binaries; suite total **23157 checks** (thirteen gates).

## 2026-12-01 (hive handles: the lifetime edges an op stream never reaches)

- **`test-hive-model` +13 checks (6812)**. The randomised streams emit, drop and reuse, but they never call
  `handle_drop` twice, never `drop_at` a free slot, never hand `handle_of` a foreign pointer, and never take a handle
  across `clear()`. Those are the edges where a handle system is usually wrong, so they are now asserted: the second
  drop is **stale (-1)**, not a double free; a reused slot comes back with a **different generation**; `handle_of` on a
  foreign pointer returns `{NULL,0,0}`; a double `drop_at` is inert and still validates; and a handle from before
  `clear()` reads as stale afterwards, with a second `clear()` inert.
- **Checked before claiming**: a probe tried 100,000 clear/re-emit cycles for the case where malloc reuses both the
  block struct and its element array, which would let a gen-0 handle alias a fresh tenant. It never happened here, so
  the header's "gen catches aliasing" claim stands as documented rather than being quietly restated as proven.
- Suite total: **22743 checks** (twelve gates).

## 2026-12-01 (sanitizers: a rule that is never run is a skip dressed as a pass)

- **Found by inspection, not by a failure**: the atomic, budget and frame model gates each had a `build/san/...` rule
  but were **not listed in `SAN_BINS`**, so `make san` never executed them under ASan/UBSan. Green CI, unrun binaries.
- `SAN_BINS` now lists all **15** sanitized binaries, and `tools/gates.sh` derives both sets from the Makefile and fails
  on any difference, naming the offender (`gates: sanitizer rule(s) never run by 'make san': test_atomic_model`).
  Verified by deleting one name: the suite goes red and says which.
- Every run now prints `san-coverage  15 binaries  (ASan+UBSan, 15 listed / 15 rules)`.

## 2026-12-01 (atomics: the ordering contract, tested where it is load-bearing)

- **New gate `test-atomic-model` (1009 checks)**. The seven-line `wb_atomic.h` wrappers are what every threaded piece
  of the substrate stands on, and the existing gate had 8 checks. New coverage: exact totals under 8 threads ×
  100,000 relaxed increments over three rounds; the multiset of `fetch_add` return values (each value in `[0, 800000)`
  returned exactly once — a sum alone can be correct while two threads claim one predecessor); 400 release/acquire
  hand-offs with a two-field payload verified only after the flag is acquired; 200 exact sequential handbacks;
  `INT_MIN`/`INT_MAX` round trips; and 1000 single-threaded ops against an arithmetic model.
- **Proven by injection**: replacing `fetch_add` with load + store (the classic lost-update race) fails the sum check
  and both multiset checks.
- Suite total: **22730 checks** (twelve gates).

## 2026-12-01 (frame: invariants per allocation, and the determinism claim exercised)

- **New gate `test-frame-model` (2026 checks)**. `wb_frame` promises no per-object free, zero steady-state
  allocation, and identical addresses for identical request sequences; the first two are structural, the third is a
  claim and is now replayed directly (same sequence, reset, same pointers and same `used()`).
- Every allocation is checked for what it must leave behind: alignment to the asked-for power of two **on a
  deliberately misaligned buffer** (`raw + 1`), containment in the buffer, `used == (ptr - base) + bytes` (padding
  counted, not just bytes), `used + left == cap`, refusal inertness, pairwise disjointness, a perfectly-sized final
  allocation that must fit, and one byte past a full frame that must not.
- **2000 random allocations** recheck alignment, bounds, accounting and inert refusal after every op.
- **Proven by injection**: `f->used = f->used + bytes` (padding dropped) fails 3 checks, `bytes >= cap - off`
  (off-by-one at the boundary) fails 3, and forcing `align = 1` fails 3.
- **The gate's own count was platform-dependent, and the claim caught it.** The first version added the number of
  refused allocations to the check total; refusals depend on the buffer's address alignment, so clang measured 20373
  against gcc's 20372 and CI failed on the claim mismatch — the right failure. The buffer is now `_Alignas(64)` with a
  pinned offset and the count is one assertion per op plus a `CHECK(opchecked == 2000)`, so every platform reports the
  same number.
- Suite total: **21721 checks** (eleven gates).

## 2026-12-01 (budgets: the rules everything else leans on, now modelled)

- **New gate `test-budget-model` (2029 checks)**. `wb_budget` had 23 example-based checks; its rules are arithmetic,
  so they are now compared against a reference model: 2000 deterministic pseudo-random charge/refund/reset ops across
  three budgets (limit 0, 512, 2048), checking `used`, `peak`, `over` and `ok` on all three after every single op.
  Edges pinned around it: over-refund clamps at zero (a wrap to `SIZE_MAX` would make a budget permanently over),
  `peak` survives `reset`, `over` is sticky within an epoch and cleared by one, limit 0 is unlimited, unknown names
  and `NULL` sets are safe no-ops, and a 33rd declaration is refused rather than overrunning the table.
- **Proven by injection**: dropping the refund clamp fails 2 checks, dropping the over-clear in `reset` fails 2, and
  zeroing `peak` on reset fails 2 *and* diverges from the model at op 5.
- Suite total: **19695 checks** (eleven gates).

## 2026-12-01 (tagheap: block_cap is a default, not a ceiling; reset is an epoch)

- **Oversized requests were refused by construction.** `wb_tagheap_block_new()` always malloc'd exactly
  `block_cap`, so any request bigger than the cap could never be satisfied — `wb_tagheap_alloc(&h, 1, 100000, 8)` on
  a 64-byte heap returned `NULL` while the header documents no maximum. Blocks now size themselves to
  `max(block_cap, bytes + align - 1)`; `block_cap` is the default chunk. Proven: restoring the old sizing fails the
  served-oversize check.
- **The over-budget flag survived a reset.** `wb_tagheap_reset_tag()` freed the tag's bytes but left `over` set, so
  after one refusal every later frame on that tag reported over budget. `over` describes the live set, so reset
  clears it. Proven: restoring the sticky flag fails exactly the epoch check.
- **Gate extended (`test_tagheap_model`, 3576 checks)**: the 100,000-byte request end-to-end writability probe, the
  reset-clears-over epoch probe, and a per-thread section — each worker's `used()` equals its own requested bytes,
  heap instances are distinct, worker-written bytes are readable after the worker exits, a worker's bytes are
  invisible in the main thread's accounting, and `thread_reset()` clears only the caller's heap.
- Suite total: **17666 checks** (eleven gates).

## 2026-12-01 (pool: two ways `map` could quietly not map)

- **32-bit chunk arithmetic.** `wb_pool_map()` computed `(long)i * n / nslots`; `long` is 32 bits on Windows, so
  `i * n` wrapped for large panels. Measured with 300000 elements over 60000 slots: **299680 elements uncovered**,
  and the negative quotients would have handed other elements out twice as soon as the panel grew further. Now
  `int64_t`, and the same multiplication in `tools/skipspike.c` was fixed with it.
- **The partition could be abandoned mid-flight (latent, not reproduced).** If `wb_hive_emit()` ever refused a
  record, `map()` returned at once: the remaining chunks were never submitted, `wb_pool_wait()` was skipped so
  already-submitted chunks were still running, and the caller was free to free the buffers those workers were
  writing into. The job hive grows, so this did not reproduce under normal memory — a source-reading hazard, not a
  measured defect. `map()` now waits for a recycled record (workers signal on every drop, not only when the pool
  drains) and always waits before returning, which removes the path entirely.
- **New gate `test-pool-model` (2022 checks)**: coverage is measured per element — every index of `[0,n)` written
  exactly once — plus chunk bounds, adjacency, unique slots, the same partition at 1/2/4 threads, `n < nslots`
  clamping, degenerate maps, and a 300000×60000 panel that exercises the 32-bit trap. Proven to fire: with `long`
  restored, the large-panel check fails (2 failures, elements uncovered). The abandonment path does not fail the
  gate — its variant passes, which is exactly why it is recorded as a hazard rather than a defect.
- Suite total: **17649 checks** (eleven gates).

## 2026-12-01 (tagheap: a full block was handed out again)

- **`wb_tagheap_alloc()` marked a full block `in_use = 0`** when it switched to a new block. This heap has no
  `free(ptr)`: a block keeps owning its bytes until `reset_tag`. `wb_tagheap_block_new()` therefore picked that very
  registry record, reset `used` to 0 and returned the same base — with a 64-byte block, three live 60-byte
  allocations all came back as one address, and writing the third silently destroyed the first two. `used()` kept
  counting 180 bytes in a single 64-byte block. Ownership now ends only at `reset_tag`.
- **New gate `test-tagheap-model` (3559 checks)**: deterministic alloc/reset/budget streams over a 256-byte block,
  asserting after every operation that a live allocation never overlaps another live one, that alignment holds, that
  `used()`/`peak()` equal the requested bytes and high-water mark, that a refusal is always the budget's doing and
  never moves `used()`, and that the hive-backed block registry still validates. Proven to fire: a scratch copy with
  the defect reintroduced reports 111 failures.
- Suite total: **15627 checks** (ten gates).

## 2026-12-01 (hive: two defects the differential gate found)

- **`wb_hive_capacity()` was `n_blocks * block_cap`**, which is only true when every block is the same size. With
  geometric growth it reported **16 slots for a hive holding 40 elements** (real capacity 60). It now sums the blocks.
  Anything reserving from `capacity()` was under-reserving by a factor that grew with the block count.
- **`wb_hive_handle_get()` searched the wrong index.** The block index is sorted by *element* address; the presence
  test binary-searched it by *block struct* address. malloc gives no ordering relation between a block and its element
  array, so a live handle could read as stale — and `wb_hive_handle_drop()` then returned -1, leaving a live element
  that no handle could release. Blocks are now also kept in a second index sorted by their own address, searched by
  stored pointers only (so a handle to a `clear()`ed hive is still rejected without dereferencing freed memory), and
  `wb_hive_validate()` reports `-6` if that index disagrees with the block list.
- **New gate `test-hive-model` (6799 checks).** A flat-array reference model beside the hive, driven by deterministic
  pseudo-random op streams — emit, drop by pointer, drop by slot, deliberate double-drops, handle probes — over fixed,
  geometric-growth and handle-enabled hives. It cross-checks `validate`, live count, capacity, `empty()` and the live
  set through `foreach()` after every operation, and asserts that a reused slot rejects the previous tenant's handle
  (same address, different generation). Both defects above were found by its first run, not by review.
- Suite total: **12068 checks**.

## 2026-12-01 (build + gates)

- **The build is portable, not POSIX-only.** Recipes are selected per platform: `cmd.exe` on `Windows_NT`, `sh`
  elsewhere. Directory creation uses the shell builtin, executable paths get `\` and no `./`, the `.exe` suffix and
  `-static` pthread link are platform variables. Before this, `mingw32-make` died before compiling anything: a bundled
  `mkdir.exe` ahead of the real one on PATH returns *Access is denied*, `./build/x.exe` is not a runnable path under
  `cmd`, and `build\` never got created.
- **`make check`** = every gate + the starter template (portable). **`make check-all`** = check + sanitizers.
- **`make san` probes instead of assuming.** It asks `$(CC) -print-file-name=libasan.*`; with no runtime it names the
  missing library and exits 2 rather than dying in the linker or, worse, passing quietly. CI runs the real suite on
  Linux for gcc and clang.
- **The check count is enforced.** `tools/gates.sh` runs the counted gates, sums what they report, and fails when the
  total no longer equals the number in `README.md`. Its first real catch: validated handles took the suite to 5268
  while the README still claimed 5254.
- **`tools/check_vendored.c` replaces `check_vendored.sh`.** The drift gate now runs under `cmd.exe`, where `sh` on
  PATH is a bundled git sh the OS refuses to execute. SHA-256 is in-tree (no `sha256sum`/`cut`/`cmp`) and verified
  against 9 vectors including the 55/56/64-byte padding boundaries. Directory detection uses `stat`, not
  `fopen("<dir>/.")` — the latter never matches on Windows, which would have turned the gate into a permanent SKIP.
  `--skip-ok` keeps "no consumer on this machine" (77) a skip for make while drift still fails.
- **`.github/workflows/gates.yml`**: Linux/gcc, Linux/clang (check, count assertion, san, bench) and Windows via
  MSYS2/MinGW with `cmd` as make's shell.

## 2026-12-01 (latest)

- **Handles**: `wb_hive_init_handles`, `wb_hive_handle_of`, `wb_hive_handle_get`, `wb_hive_handle_drop`. Generation
  counters per slot make a stale reference detectable: dropped, dropped-and-recycled, or cleared. 4 bytes/slot, opt-in.
  14 new checks (77 -> 91 in the hive suite), sanitizer-clean.
- **Sanitizer gate** `make san`: all 9 binaries under ASan+UBSan; its first run found a leak in the suite itself.
- **Block growth** `wb_hive_init_growing`: 19532 -> 615 blocks at 5M; random drop 67.8 -> 24.8 ns.

## 2026-12-01 (later)

- **`examples/spatial_hash.c`** — the canonical justification as a runnable program: a 32x32 grid whose buckets hold raw
  `entity*` across 4000 emits, 1334 drops and 500 recycled-slot reuses, asserting that every surviving pointer still
  identifies its own entity (the assertion `vector`+swap-erase would fail). Also demonstrates erase-during-sweep and a
  neighbour query that is a bucket lookup rather than a scan. It is a **gate** (`test-examples`, first in `make test`):
  an example that does not run is documentation that has already rotted.
- `tools/skipspike.c` — boolean vs jump-counting skipfield, measured: the boolean field wins at 0/25/50/75/90 %
  erasures (1.5x-2.3x), so the eraser rewrite was spiked and refused, not deferred.
- `wb_hive_foreach` whole-word fast path: dense iteration 2.13 -> 1.81 ns/element.

## 2026-12-01

- **`wb_hive_clear_with(h, dtor)`** — clear the hive, handing every LIVE element to a destructor first. The library
  previously only had `wb_hive_clear`, which frees the block array and nothing else, so a hive of structs owning
  `char*`/child hives/descriptors leaked every nested allocation on teardown.
  Ported from the brain's `wubu_hive_clear_with`, with its defect fixed: that version casts a `void(*)(void*)` to
  `int(*)(void*,void*)` to reuse `foreach`, which is undefined behaviour and skips the remaining elements whenever the
  destructor happens to return nonzero. The portable version walks blocks directly and ignores the destructor's return.
- **`docs/USAGE.md`** — the manual: contract, recipes, anti-patterns, migration paths, and the invariants worth testing.
- **`templates/starter/`** — a buildable copy-me project (`make && ./starter`) showing stable addresses across churn,
  `drop_at` sweeps, and `clear_with` teardown. Demonstrates that `strdup` is not C11 and must not creep into a strict
  C11 project.
- `tests/wb_hive_test.c` — destructor-count and no-double-destruct coverage for `clear_with` (62 checks, 0 failed).

# Changelog

WuBuHIVE is the hive work extracted from the WWW engine (`~WuBu~/src/core/`).
This file records what changed in the extraction, so a project that already
carries an older copy can see what it is picking up.

## 1.0.0 — extraction from WWW

### Added

- **`wb_tls`** — a portable thread-local pointer slot, new in this repo. The
  per-thread heap code in `wb_tagheap.c` used to carry its own `#ifdef _WIN32`
  block with a hand-rolled `InterlockedCompareExchange` spin; that platform
  answer now lives in one header and one source, and every other wubu project
  gets the same correct one. Windows uses Win32 TLS; POSIX uses pthread keys;
  `wb_tls_slot()` is a lazily-created process-wide singleton
  (`InitOnceExecuteOnce` / `pthread_once`).
- **`test-tls`** — a gate for the above, including the case that matters: a
  worker thread writing its own slot must not disturb the creator's value.

### Changed

- **`wb_hive` emit/drop hint.** The hive remembers the block of the most recent
  emit and the most recent drop. `wb_hive_drop` checks that block first and only
  falls back to the block scan on a miss. Drops usually reverse the emits, so
  the common case is one range check instead of walking every block — which is
  the difference between O(1) and O(blocks) for a pool that has been running a
  while. `wb_hive_validate` still holds after the change (gated).
- **`wb_tagheap` per-thread heaps** now go through `wb_tls`, dropping the
  `_Thread_local` path on POSIX along with the Windows spin. Same behaviour,
  one platform answer, and the Windows path no longer busy-waits.

### Fixed

- **`wb_hive_clear` preserves its configuration.** The first version memset the
  whole hive, wiping `elem_size` and `block_cap`; a clear followed by an emit
  then wrote elements of the wrong stride. `clear` is a content reset, not a
  de-initialisation — the configuration now survives it. Caught by the
  adversarial gate, not by inspection.
- **`wb_hive_block_new` marks a fresh block fully erased.** Without it,
  `wb_hive_foreach` visited never-written slots.

### Kept as-is (deliberately)

- `wb_hive_free_push` still drops a slot on freelist growth failure rather than
  failing the erase; the slot leaks instead of corrupting. `wb_hive_validate`
  reports this as `-4`, because a hole with no freelist entry breaks the
  append-at-`live` invariant.
- The pool's job records stay in hive memory with intrusive `next` pointers:
  the hive is the memory, the links are the ordering.
