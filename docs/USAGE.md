# Using the hive

This is the working manual: what the hive is for, the exact contract, and the recipes it is actually used for in
WuBuOS and wubuwizard. Read §1-§3 once; after that use §4 as a cookbook.

---

## 1. The problem it solves

You need a container of mutable objects where **an object's address never changes** and objects are **created and
destroyed constantly**. Every obvious container fails one half of that:

| container | stable address | random erase | locality | cost per object |
|---|---|---|---|---|
| `malloc`/`free` per object | yes | yes | **no** | allocator call, fragmentation |
| linked list | yes | yes | **no** | a node + a pointer chase per step |
| FIFO ring | yes | **no** | yes | — |
| `vector` + swap-erase | **no** (swap moves the last element) | yes | yes | `memmove` growth, addresses move |
| `vector` + tombstone, compact later | no | yes | yes | compaction invalidates everything |
| **the hive** | **yes** | **yes** | **yes** | one skip byte + one freelist entry |

The hive is **linked fixed blocks + a skipfield + a freelist**:

```
struct block {
    unsigned char *elems;   // cap * elem_size, inline storage
    uint8_t       *skip;    // skipfield: 1 = erased, 0 = live
    size_t         live, cap;
    struct block  *next;
};
```

Elements are stored **inline** in their block, so a block is an ordinary array and iteration walks memory
sequentially. Erasing does not move anything: it sets one byte and pushes the slot on a LIFO freelist, which the next
emit pops. Nothing is ever compacted, so **an address handed out by `wb_hive_emit` stays valid until `wb_hive_drop`**.

The address stability is the whole point. It means you can store raw pointers to elements in other structures — parent
links, queues, spatial-hash buckets, listener lists — and never repair them.

---

## 2. The mental model

```
hive
 ├── head ──► block ──► block ──► block      (fixed cap each, e.g. 64 slots)
 │             elems[cap*es]                  contiguous element storage
 │             skip[cap]                      one byte per slot: 0 live, 1 erased
 │             live  = number of 0 bytes in skip
 │             next
 ├── free_entries[]                          LIFO stack of {block, slot}
 ├── hint                                    block of the most recent emit
 └── total_live, n_blocks, allocs, reuses
```

Four facts that follow, and that explain every recipe below:

1. **Iteration order is slot order, not creation order.** After churn, a newly emitted element can appear *before* an
   older one in `foreach`. If order matters, store an explicit sequence number in the element.
2. **`foreach` sees a snapshot of "live" as it walks.** Dropping the current element inside the callback is safe;
   dropping a *later* element is also safe (its skip byte becomes 1 before it is reached). Emitting inside the callback
   is **not** safe — it can append a new block and the walk may or may not reach it. Collect first, mutate after.
3. **Memory never shrinks.** `drop` returns a slot to the freelist; the block stays. Peak live count determines the
   footprint until `clear`. This is the trade for never relocating anything.
4. **`elem_size` is fixed at init.** Variant-sized objects need either a max-size element or a pointer to heap payload
   (which is what the hive deliberately avoids, but is sometimes correct — then use `wb_hive_clear_with` to free them).

---

## 3. The API, exactly

```c
int   wb_hive_init(wb_hive *h, size_t elem_size, size_t block_cap);  /* 0 ok, nonzero = bad args */
void *wb_hive_emit(wb_hive *h);                    /* live slot, contents UNDEFINED, or NULL on OOM */
void  wb_hive_drop(wb_hive *h, void *elem);        /* drop by pointer (finds the block) */
void  wb_hive_drop_at(wb_hive *h, wb_hive_block *blk, size_t slot);  /* O(1) when you know the slot */
size_t wb_hive_foreach(wb_hive *h, int (*fn)(void*, void*), void *user); /* returns elements visited */
void  wb_hive_clear(wb_hive *h);                   /* free everything, keep elem_size/block_cap */
void  wb_hive_clear_with(wb_hive *h, void (*dtor)(void*)); /* dtor per LIVE element, then clear */
size_t wb_hive_live(const wb_hive *h);
size_t wb_hive_capacity(const wb_hive *h);
int    wb_hive_empty(const wb_hive *h);
int    wb_hive_validate(const wb_hive *h);         /* 0 = every invariant holds; negative = which one broke */
```

### The three things people get wrong

**`emit` does not zero.** Slot contents are whatever the previous tenant left, or uninitialised heap on a fresh block.
Always assign every field, or `memset` the element. A recycled slot holding a stale pointer is the single most common
hive bug — and `clear_with` will happily `free()` that stale pointer.

**`drop` on a pointer that is not live is a no-op, not an error.** It cannot detect a stale address. If you need
detection, keep a generation counter in your element or a separate handle table; the hive gives you stability, not
validation.

**`drop` is not a destructor either.** An element that owns memory has to be cleaned up by the caller *before* it is
dropped. After the drop the slot is a freelist entry, and `clear_with` visits only live slots — correctly, since a
recycled slot may already belong to someone else. This is not theoretical: the first ASan run over the test suite found
exactly this leak in the suite itself, three `strdup`ed names whose elements were dropped without being freed.

**`clear` does not run destructors.** It frees the block array only. If elements own memory, use `clear_with`.

---

## 4. Recipes

### 4.1 Entities with cross-references (the canonical use)

```c
typedef struct { int id; int parent; float pos[3]; struct entity *target; } entity;

wb_hive ents;
wb_hive_init(&ents, sizeof(entity), 256);

entity *e = wb_hive_emit(&ents);
e->id = next_id++; e->parent = -1; e->target = NULL;

/* another entity can point straight at it, forever, with no handle indirection: */
entity *t = wb_hive_emit(&ents);
t->target = e;

/* e's address never moved, so t->target is still correct after a thousand
   emits and drops elsewhere. That property is what you are buying. */
```

Because `target` is a raw pointer, **dropping `e` leaves `t->target` dangling**. Two standard answers:

- store an `int id` instead of a pointer and resolve through a lookup, when lifetimes are independent;
- keep a "dead" flag in the element and treat dropped-but-referenced entities as tombstones, clearing them in one sweep.

The hive does not decide this for you; it only guarantees the address is stable *while live*.

### 4.2 Object pool with O(1) erase during iteration

Bullets, particles, projectiles — the container you mutate while walking:

```c
wb_hive bullets;
wb_hive_init(&bullets, sizeof(bullet), 128);

/* update: hit test, drop what died */
typedef struct { float x, y, vx, vy; int dead; } bullet;

static int step(void *elem, void *user) {
    bullet *b = elem;
    float dt = *(float *)user;
    b->x += b->vx * dt; b->y += b->vy * dt;
    if (b->x < 0.0f) b->dead = 1;
    return 0;                     /* nonzero would stop the walk early */
}
wb_hive_foreach(&bullets, step, &dt);

/* collect-then-drop keeps the walk's view coherent and is the safe default */
for (wb_hive_block *blk = bullets.head; blk; blk = blk->next)
    for (size_t s = 0; s < blk->cap; s++) {
        if (blk->skip[s]) continue;
        bullet *b = (bullet *)(blk->elems + s * bullets.elem_size);
        if (b->dead) wb_hive_drop_at(&bullets, blk, s);   /* O(1), no block scan */
    }
```

`wb_hive_drop_at` exists for exactly this loop: `wb_hive_drop(h, b)` re-derives the block from the pointer, which is
fine once but wasteful for thousands of drops.

### 4.3 Elements that own memory

```c
typedef struct { char *name; size_t len; } named;

static void named_dtor(void *elem) {
    named *n = elem;
    free(n->name);          /* safe: clear_with calls this exactly once per LIVE element */
    n->name = NULL;
}

wb_hive_clear_with(&h, named_dtor);   /* destructs live elements, then frees the blocks */
wb_hive_clear_with(&h, NULL);         /* same as wb_hive_clear */
```

`clear_with` visits only **live** slots, in block order, once each. Dropped slots are not destructed — which is
correct, because their contents are either already freed or belong to whoever freed them.

### 4.4 Per-frame scratch (no allocation in the frame)

```c
wb_frame f;
wb_frame_init(&f, 1 << 20);                  /* 1 MiB bump arena */

for (;;) {
    wb_frame_reset(&f);                      /* O(1): one pointer store */
    float *tmp = wb_frame_alloc(&f, n * sizeof(float));
    /* ... build the frame's temporaries ... */
}
```

Use the frame for data whose lifetime is "this frame and no longer". Do not store a frame pointer anywhere that
outlives the reset — that is the mirror image of the hive's promise.

### 4.5 Tagged lifetimes across frames

`wb_tagheap` layers Naughty-Dog-style tagged heaps over hive memory, one per thread: a tag names a lifetime ("physics",
"audio", "net") and `wb_tagheap_free_tag` frees everything allocated under it at once. Use it for groups of objects that
die together but at unpredictable moments — a level unload, a connection teardown.

### 4.6 Budgets as build gates

`wb_budget` names byte budgets and **fails the build** when a budget is exceeded. The useful discipline is to give each
subsystem a name and a number, and treat a budget increase as a reviewed change, because it is one:

```c
wb_budget_set("kv-cache", 576ull << 20);
wb_budget_charge("kv-cache", bytes);
```

### 4.7 Threads

A hive is not internally locked. The design that works is **one hive per thread** with no shared mutation; results are
merged by the owning thread. `wb_tagheap` already takes this shape (per-thread heaps). If you truly need a shared hive,
put a mutex outside it — do not add locking inside, because emit/drop are meant to be a handful of instructions.

---

## 5. When not to use it

- **Millions of tiny objects with no erase.** A plain array is smaller and faster; the skip byte and the freelist are
  overhead you are not using.
- **Strict ordering is required.** Iteration is slot order. If you need creation order, keep a separate list of ids or
  a sequence field and sort at the point of use.
- **Objects that must move to stay contiguous** (SIMD over a dynamic set, GPU uploads). The hive never compacts, by
  design; that guarantee is exactly what makes it unsuitable here.
- **A single object.** Use a variable.

---

## 6. Migrating existing code

**From `malloc` per object:** replace `obj = malloc(sizeof *obj)` with `obj = wb_hive_emit(&h)`, `free(obj)` with
`wb_hive_drop(&h, obj)`, and the whole teardown loop with `wb_hive_clear_with(&h, dtor)`. Everything that stored `obj`
keeps working — that is the point.

**From a FIFO ring of fixed slots:** the hive keeps the stable addresses and adds erase; replace the head/tail indices
with emit/drop. Where the ring's "full" check was an error path, the hive's `emit` returning NULL is the same check.

**From `vector` + swap-erase:** the swap moves the last element into the hole, which is why every pointer into the
vector had to be re-validated. Replacing it with the hive removes those re-validation passes entirely — expect to
delete code, not add it.

---

## 7. Proving it

`wb_hive_validate` checks every invariant and returns the first violation as a negative code (-1 live count vs
skipfield, -2 total_live vs sum, -3 bad freelist entry, -4 non-contiguous live slots with an empty freelist). Call it
from tests after adversarial sequences — holes at block boundaries, double-drop, freelist exhaustion, recycling — which
is exactly what `tests/wb_hive_test.c` does.

The two habits worth copying into your own tests:

- **assert the destructor count** equals live elements after `clear_with`, and that no element is destructed twice;
- **assert address stability** by storing every emitted pointer and checking them all still resolve after heavy churn.

---

## 8. Design notes, prior art, and what we deliberately did not copy

This container is not novel: it is the **skipfield + freelist** design, standardised as `std::hive` in C++26
([P0447](https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2022/p0447r19.html), from Matt Bentley's `plf::hive`).
Two published results shaped what is here.

**Iteration is latency-bound, not throughput-bound.** Lemire's measurements of `std::hive`
([lemire.me, 2026-08-02](https://lemire.me/blog/2026/08/02/how-fast-is-c26s-stdhive/)): insert 1.57 ns/element,
iterate **1.77 ns/element** — about 8x slower than `std::vector`, and the same as a linked list, because the per-slot
skipfield check is a dependent branch. Two interleaved traversals nearly double throughput (6.18 → 3.10 cycles), which
is the signature of a latency-bound loop. Our measured 1.81 ns/element is that same number on this CPU; there is no
large win hiding in the scalar loop.

**A jump-counting skipfield was measured on this machine and LOST.** `make skipspike` walks the same synthetic
block with both mechanisms at every erase density (slots=2048, 200000 passes, function called through a volatile
pointer so neither side can be hoisted):

| erased | boolean | jump-counting | ratio |
|---|---|---|---|
| 0 % | 0.23 ns | 0.34 ns | boolean **1.5x faster** |
| 25 % | 0.28 ns | 0.59 ns | boolean **2.1x** |
| 50 % | 0.36 ns | 0.81 ns | boolean **2.3x** |
| 75 % | 0.45 ns | 0.97 ns | boolean **2.2x** |
| 90 % | 0.53 ns | 1.06 ns | boolean **2.0x** |

Jump-counting loses at every density here, including the dense-holes regime the [plflib comparison](https://www.plflib.org/skipfield_comparison.htm)
was written about (a 2016 Core 2 era result; branch predictors on a Raptor Lake P-core handle the boolean check, and
jump-counting adds a serial `i += skip[i]` dependency chain that blocks the loop from running ahead). **So the eraser
keeps the boolean skipfield: the rewrite was spiked, measured, and rejected — not deferred.** The 4.45 ns/live at 50 %
holes in `make bench` is memory traffic over a million elements, not the skipfield branch, which is why the whole
mechanism question is worth 0.1 ns there and not 4.

Two lessons kept from this: an optimiser hoisted the first version of the spike out of its repeat loop and printed
**0.00 ns** for the boolean scan — a spike that reports zero is broken, not fast; and a published comparison from a
different microarchitecture does not transfer without re-measurement.

**The older result that made jump-counting look right.** plflib's comparison
([plflib.org](https://www.plflib.org/skipfield_comparison.htm)) shows the boolean field's per-slot branch mispredicting
at 25/50/75 % erasures ("iteration performance almost halves"), while a jump-counting field — where a slot stores the
distance to the next live element instead of a flag — scales with the number of *live* elements. We use the boolean
field, and measured exactly the predicted penalty: **2.13 ns/live element when dense, 4.65 ns at 50 % holes.**

That is why `wb_hive_foreach` gained a whole-word fast path: eight skip bytes are read at once, and a word that is all-live
(no branch per slot) or all-erased (skipped whole) costs one comparison. Dense iteration went 2.13 → **1.81 ns**; the
50 %-holes case barely moved (4.65 → 4.45), because a mixed word still falls back to a scalar pass. **An earlier attempt
used the broadword zero-byte trick to enumerate live slots inside mixed words; it failed the `foreach` gate and was
replaced with the two provably-correct cases plus a scalar fallback.** The general fix is a jump-counting skipfield, which
is a rewrite of erase (run lengths stored at both ends), not a loop change — measured before attempting, not assumed.

**Also borrowed from `plf::hive` (source, master):** skip value `0` means live and a non-zero value is the jump length,
which is why the word test can be `w == 0` for "all live"; and the observation that the freelist can live *inside*
erased element storage with a per-block head index. We keep a separate `free_entries` array — one extra allocation per
hive, but it costs nothing in the hot path and keeps erased elements inert. That is a trade, not an oversight.

**What we did not copy, on purpose:** the 64-bit broadword range-erase path (`non_erased = ~(((word & low_bits) +
low_bits) | word) & top_bits`) — our API has no range erase yet, and an unexercised bit trick is exactly the kind of
code that reads correctly and is wrong.
