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
    WB_PACK_I4  = 4,
    WB_PACK_I2  = 2      /* 16 per word: what Q2_0 and IQ2_* codes really are */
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

/* Bytes for `elems` worth of packed codes PLUS the per-group scale metadata that rule 2
 * says is not free. `group_elems` is the quantiser's group (32 for Q8_0/Q4_0, 64 for
 * NVFP4, 256 for the K-quants); `scale_bytes` is the metadata per group.
 *
 * Measured group sizes from the GGUF types this tree actually loads (2026-12-03):
 *      Q4_0 / Q8_0   32 elems, 2 B scale (f16)       -> 18 B per 32
 *      Q2_0          64 elems, 2 B scale             -> 18 B per 64
 *      NVFP4         64 elems, 4 x 1 B UE4M3 scales  -> 36 B per 64
 *      q8_K          256 elems, 4 B d + 16 x i16     -> 36 B metadata per 256
 *      Q6_K          256 elems, mixed                -> 210 B per 256
 *
 * Why it is a function and not advice: a group that does not DIVIDE the row is the one
 * bug this accounting cannot see. 1152 elements is 36 whole Q8_0 groups but 4.5 K-quant
 * groups -- quantising 1152 through a 256-group path silently leaves the last 128 elements
 * unstacked, and on this tree that produced a 374x relative error against the reference
 * (it looked like a wrong kernel). Use wb_pack_group_fits() before trusting a group size.
 *
 * Returns 0 if group_elems is 0 or the arithmetic overflows. */
size_t wb_pack_group_bytes(size_t elems, wb_pack_t fmt, size_t group_elems, size_t scale_bytes);

/* 1 when `elems` is a whole number of groups, 0 otherwise (0 elems is a fit). */
int wb_pack_group_fits(size_t elems, size_t group_elems);

#endif /* WB_PACK_H */
