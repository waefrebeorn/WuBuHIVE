/* wb_pack.h — register stacking: the element width IS the memory accounting.
 *
 * The hive decides where an object lives; this decides HOW BIG it is, in the only unit
 * the allocator actually spends: 32-bit words. A word holds 32/bits elements, so the
 * same logical tensor costs a different number of words per element type:
 *
 *      f32 -> 1 per word      f16 -> 2 per word
 *      i8  -> 4 per word      i4  -> 8 per word
 *
 * That single table answers "how many blocks can be resident" before a single byte is
 * allocated, which is how a fixed budget (VRAM, arena, cache) is maxed instead of
 * discovered by OOM.
 *
 * Two rules that are not negotiable:
 *   1. A partial word is still a word. 1 i4 element costs 4 bytes, 9 i4 elements cost 8.
 *      Rounding elements down to words silently under-allocates by up to (epw-1) words
 *      per tensor — the classic "it fit last week" bug.
 *   2. Row/scale metadata is NOT free and is not included here. A packed weight tensor
 *      also carries one scale per group; callers must add that with the same word
 *      rounding, or the budget is a lower bound pretending to be exact.
 *
 * C11, no dependencies, no global state. Derived from WuBuMM's wubu_hive packing census
 * (2026-12-03), where a 385,351,680-element slot layout priced at 1,470 MB f16,
 * 735 MB i8 and 367.5 MB i4 for two slots.
 */
#ifndef WB_PACK_H
#define WB_PACK_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
    WB_PACK_F32 = 32,
    WB_PACK_F16 = 16,
    WB_PACK_I8  = 8,
    WB_PACK_I4  = 4
} wb_pack_t;

/* Elements that share one 32-bit word: 1 / 2 / 4 / 8. Unknown format -> 1 (f32). */
size_t wb_pack_elems_per_word(wb_pack_t fmt);

/* Words needed for `elems`, rounded UP. Returns 0 on overflow. */
size_t wb_pack_words(size_t elems, wb_pack_t fmt);

/* Bytes needed for `elems`, rounded up to whole words. Returns 0 on overflow. */
size_t wb_pack_bytes(size_t elems, wb_pack_t fmt);

/* Largest slot count whose packed slots fit in `budget` bytes; 0 if not even one fits. */
size_t wb_pack_slots_that_fit(size_t budget_bytes, size_t slot_elems, wb_pack_t fmt);

/* Adversarial self-check. Returns 0 when every invariant holds, else the count of
 * failures (each printed to stderr). Deterministic and dependency-free so it can run in
 * any host project's test suite. */
int wb_pack_selftest(void);

#endif /* WB_PACK_H */
