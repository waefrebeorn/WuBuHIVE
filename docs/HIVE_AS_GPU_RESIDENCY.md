# The hive as GPU residency: what the engine's slot table already gets right

A residency cache for quantised expert slabs is a hive problem: objects are large, immutable, addressed by identity, and
must keep a stable device address for as long as a kernel may read them. Reading one that has been recycled is not a
crash -- it is a wrong number.

The engine's `iq2_slot_get_locked` already implements most of the contract, and it is worth recording because each rule
was paid for:

* **Identity is a tuple, not a pointer.** A slot matches only when `(ident, bytes, stride, bstride)` all agree, so a
  tensor cannot be confused with a differently-packaged copy of itself.
* **Pad the block, not just the row.** A 210-byte `Q6_K` block inside a 16-aligned row still misaligns; vector loads on
  the padded stride read the wrong bytes and diverged with `worst_rel 1.000` while looking fast.
* **Never free what you do not own.** Slots borrowed from a shared arena carry an ownership flag; eviction frees only
  owned slabs, because freeing an arena pointer corrupts a different consumer.
* **Eviction is LRU by use-clock**, and the clock is bumped on every hit -- frozen hot sets lose, because locality drifts.

Measured in situ: 4096 slots, 192 live slabs (both down-projection types resident), 97.7 % hit rate over 34,602 accesses.

## What the hive still owes it: a generation counter

The table cannot detect a **stale slot index**. A consumer that cached an index across calls is invisible to it, and a
recycled slot then answers with another tensor's bytes -- the one failure mode that survives all of the rules above.

The hive's answer is already specified by `std::hive`-style handles: 4 bytes per slot of generation, so that dropped,
dropped-and-recycled, and cleared are three distinguishable states instead of three look-alike invalid ones. Until that
lands, a residency consumer must re-resolve its slot **immediately before the launch that uses it** and never hold an
index across calls.

That is a rule about the consumer, not the container -- and it is the reason a defensible refactor cannot be postponed
on the grounds that the container "looks correct".
