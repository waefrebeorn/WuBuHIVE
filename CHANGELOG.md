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
