# Allocation failure policy

What every WuBuHIVE allocator does when `malloc` returns `NULL`, and why. This is a design document: the gates in
`tests/*_oom_test.c` enforce the parts that can be enforced mechanically, and this file names the parts that cannot.

## The three policies in the wild

| Policy | Who does it | Consequence |
|---|---|---|
| **Fail fast** — `abort()` / panic on OOM | [Arena allocator tips and tricks](https://nullprogram.com/blog/2023/09/27/) ("allocation failures are not communicated by a null return"), most Rust `alloc` errors, many game engines | No error paths to test, no half-built objects, no recovery. A library that does this to its host is unusable as a library. |
| **Return NULL** — caller decides | [mimalloc](https://github.com/microsoft/mimalloc/blob/main/doc/mimalloc-doc.h) (`@returns ... NULL if out of memory`), C standard | Every call site is a branch that is almost never taken, so it rots. Needs adversarial tests to stay honest. |
| **Return NULL and stay consistent** — evict, retry, or degrade | [SQLite](https://sqlite.org/malloc.html): "If a memory allocation ever fails ... SQLite will recover gracefully. SQLite will first attempt to free memory from unpinned cache pages then retry ... Failing that ... return SQLITE_NOMEM ... or make do without the requested memory", and "No memory leaks ... true even in the face of memory allocation failures" | The strongest promise, and the most expensive: it constrains every data structure's failure path, not just the allocator's. |

WuBuHIVE is a **library** for a local engine, so `abort()` is out: the host (engines, tests, tools) must be able to
survive a failed audio or video frame allocation. That leaves the NULL family, and SQLite's framing sets the bar we
adopt:

> A failed allocation may leave an operation undone, but it must never leave a structure in a state that a *later*
> operation will misread. Memory is released by teardown regardless of where the failure landed.

## The rules that follow

1. **No hidden aborts, no silent success.** Every allocation point either returns `NULL`/`-1`, or refuses the operation
   and leaves the previous state in force. Nothing pretends to have worked.
2. **Reserve before mutate.** Any operation that needs new capacity asks for it *before* changing a slot, a counter, or a
   link. `wb_hive_drop_at` used to erase the slot and then ask for freelist room; when that failed, the slot was free
   but unrecorded, and the append path handed the same bytes out twice — which deadlocked the pool's job queue (see
   `CHANGELOG.md`, 2026-12-01). A refusal is cheap; an invariant break is not.
3. **A refusal is a documented outcome, not a leak.** `wb_hive_drop` may refuse under OOM: the element stays live until
   `clear()`. `wb_tagheap_alloc` may refuse: the tag keeps whatever it already owns. Callers that need certainty call
   the teardown that always works.
4. **Teardown never fails.** `wb_hive_clear`, `wb_hive_clear_with`, `wb_tagheap_free`, `wb_pool_free` must release everything
   reachable, whatever partial state the failure left. This is the one guarantee callers can build on, and it is what
   makes "no leaks under OOM" (SQLite's phrasing) achievable without a GC.
5. **Partially built objects are freed on the spot.** A constructor that fails frees everything it allocated before
   returning `NULL` — one exit path, `free(NULL)` is a no-op. Two guards is one guard too many.
6. **Liveness after failure.** A container that survived a failure must still serve the next request. A failed
   allocation may reduce capacity; it may not wedge the structure.

## What is mechanically enforced

| Rule | Gate | How it is proven |
|---|---|---|
| Constructor failure leaks nothing | `test-hive-oom`, `test-pool-oom` | allocation ordinal swept; outstanding count must be 0 after teardown |
| No dangling/duplicate slot after OOM | `test-hive-oom` | `validate()` clean at every `k`; no two live elements share an address; deterministic refused-drop regression |
| Teardown releases everything | `test-hive-oom`, `test-pool-oom`, `test-tagheap-oom` | shim counts successful allocations minus frees; must return to 0 |
| Accounting stays exact | `test-tagheap-oom` | `used`/`peak` per tag compared to a model of the successful ops |
| Other tags untouched by a reset | `test-tagheap-oom` | next allocation for an untouched tag must not land on bytes it still holds |
| Accepted work still runs | `test-pool-oom` | every job whose submit returned 0 has run when `wb_pool_wait` returns |
| The gate itself would notice | every gate above | each rule has a recorded injection that turns the gate red (see `CHANGELOG.md`) |

## What is *not* enforced, and is therefore not claimed

- **No retry-after-eviction.** SQLite frees unpinned cache pages and retries. WuBuHIVE has no evictable cache inside the
  allocators themselves, so a failure is final for that call. If a cache layer is added later, the retry belongs there,
  and the gate for it must inject a failure *and* assert the retry happened.
- **No fragmentation guarantee.** `wb_tagheap` owns bytes per tag until reset, so a long-lived tag with mixed sizes can
  fragment. The gates probe aliasing and accounting, not fragmentation.
- **No hard memory ceiling.** `wb_tagheap_set_budget` is advisory per tag (`over` latches); it does not make the process
  stay under a limit. SQLite's `sqlite3_hard_heap_limit64` is stronger and we do not claim it.
- **`wb_tls`'s per-thread heap outlives its thread by design** (documented in `src/wb_tagheap.c`); the process owns it.
  That is a deliberate non-leak, not something teardown can fix.
