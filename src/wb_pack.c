/* wb_pack.c — see include/wb_pack.h.
 *
 * Pure integer arithmetic. No float, no division of floats, no allocation, no globals:
 * a size table that can be wrong in the middle of a malloc is not a size table.
 */
#include "wb_pack.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

size_t wb_pack_elems_per_word(wb_pack_t fmt) {
    switch (fmt) {
        case WB_PACK_F32: return 1;
        case WB_PACK_F16: return 2;
        case WB_PACK_I8:  return 4;
        case WB_PACK_I4:  return 8;
        case WB_PACK_I2:  return 16;
    }
    return 1;
}

size_t wb_pack_words(size_t elems, wb_pack_t fmt) {
    const size_t epw = wb_pack_elems_per_word(fmt);
    if (elems == 0) return 0;
    if (elems > SIZE_MAX - (epw - 1)) return 0;          /* would overflow the rounding */
    return (elems + (epw - 1)) / epw;                    /* a partial word is still a word */
}

size_t wb_pack_bytes(size_t elems, wb_pack_t fmt) {
    const size_t words = wb_pack_words(elems, fmt);
    if (words > SIZE_MAX / sizeof(uint32_t)) return 0;   /* would overflow the multiply */
    return words * sizeof(uint32_t);
}

size_t wb_pack_slots_that_fit(size_t budget_bytes, size_t slot_elems, wb_pack_t fmt) {
    const size_t per_slot = wb_pack_bytes(slot_elems, fmt);
    if (!per_slot) return 0;
    return budget_bytes / per_slot;
}

/* ---- adversarial gate ------------------------------------------------------------- */

static int cz(size_t got, size_t want, const char *what) {
    if (got == want) return 0;
    fprintf(stderr, "wb_pack: %s: got %zu, want %zu\n", what, got, want);
    return 1;
}

int wb_pack_selftest(void) {
    int f = 0;

    /* element-per-word table */
    f += cz(wb_pack_elems_per_word(WB_PACK_F32), 1, "epw f32");
    f += cz(wb_pack_elems_per_word(WB_PACK_F16), 2, "epw f16");
    f += cz(wb_pack_elems_per_word(WB_PACK_I8),  4, "epw i8");
    f += cz(wb_pack_elems_per_word(WB_PACK_I4),  8, "epw i4");
    f += cz(wb_pack_elems_per_word((wb_pack_t)7), 1, "epw unknown -> f32");

    /* zero elements cost zero bytes at every width */
    f += cz(wb_pack_bytes(0, WB_PACK_F32), 0, "0 f32");
    f += cz(wb_pack_bytes(0, WB_PACK_I4),  0, "0 i4");

    /* exact multiples */
    f += cz(wb_pack_bytes(8, WB_PACK_I4), 4,  "8 i4 = 1 word");
    f += cz(wb_pack_bytes(16, WB_PACK_I8), 16, "16 i8 = 4 words");
    f += cz(wb_pack_bytes(32, WB_PACK_F16), 64, "32 f16 = 16 words");

    /* PARTIAL WORDS ROUND UP — the invariant that keeps the budget honest.
     * 1 i4 needs a whole word, 9 i4 needs two, 385351680+1 i4 needs one more word. */
    f += cz(wb_pack_bytes(1, WB_PACK_I4), 4, "1 i4 = 1 word");
    f += cz(wb_pack_bytes(9, WB_PACK_I4), 8, "9 i4 = 2 words");
    f += cz(wb_pack_bytes(1, WB_PACK_F16), 4, "1 f16 = 1 word");
    f += cz(wb_pack_bytes(3, WB_PACK_I8), 4, "3 i8 = 1 word");

    /* overflow is reported, never wrapped */
    f += cz(wb_pack_words(SIZE_MAX, WB_PACK_I4), 0, "overflow words i4");
    f += cz(wb_pack_bytes(SIZE_MAX, WB_PACK_F32), 0, "overflow bytes f32");

    /* the real WuBuMM layout: 385,351,680 elements per slot, two slots */
    {
        const size_t slot = (size_t)385351680;
        f += cz(wb_pack_bytes(slot, WB_PACK_F16), (size_t)770703360, "h3 slot f16");
        f += cz(wb_pack_bytes(slot, WB_PACK_I8),  (size_t)385351680, "h3 slot i8");
        f += cz(wb_pack_bytes(slot, WB_PACK_I4),  (size_t)192675840, "h3 slot i4");
        f += cz(wb_pack_slots_that_fit((size_t)1536 * 1024 * 1024, slot, WB_PACK_F16), 2, "1536MB f16");
        f += cz(wb_pack_slots_that_fit((size_t)1536 * 1024 * 1024, slot, WB_PACK_I4), 8, "1536MB i4");
        f += cz(wb_pack_slots_that_fit((size_t)1024 * 1024, slot, WB_PACK_F16), 0, "1MB f16 -> none");
    }

    /* group accounting reproduces the engine's real block sizes (measured 2026-12-03) */
    {
        /* Q2_0: 2-bit codes, 64-elem group, 2 B f16 scale -> 18 B per 64; rb for K=1152 is 324 */
        f += cz(wb_pack_group_bytes(1152, WB_PACK_I2, 64, 2), 324, "q2_0 K=1152 rb");
        /* NVFP4: 4-bit codes, 64-elem group, 4 x UE4M3 scale -> 36 B per 64; rb is 648 */
        f += cz(wb_pack_group_bytes(1152, WB_PACK_I4, 64, 4), 648, "nvfp4 K=1152 rb");
        /* q8_K: int8 codes, 256-elem group, 4 B d + 16 x i16 bsums = 36 B -> 292 B per 256 */
        f += cz(wb_pack_group_bytes(2304, WB_PACK_I8, 256, 36), 2304 + 9 * 36, "q8_K 2304 = 9 x 292");
        /* the divisor trap: 1152 is 36 whole Q8_0 groups but 4.5 q8_K groups */
        f += cz((size_t) wb_pack_group_fits(1152, 32), 1, "1152 fits 32-groups");
        f += cz((size_t) wb_pack_group_fits(1152, 256), 0, "1152 does NOT fit 256-groups");
        f += cz((size_t) wb_pack_group_fits(0, 256), 1, "0 elements fits anything");
        f += cz(wb_pack_group_bytes(1152, WB_PACK_I2, 0, 2), 0, "group 0 -> 0");
    }

    /* ratios: each step down in width halves the bytes */
    {
        size_t b32 = wb_pack_bytes(1000000, WB_PACK_F32);
        size_t b16 = wb_pack_bytes(1000000, WB_PACK_F16);
        size_t b8  = wb_pack_bytes(1000000, WB_PACK_I8);
        size_t b4  = wb_pack_bytes(1000000, WB_PACK_I4);
        if (!(b32 == 2 * b16 && b16 == 2 * b8 && b8 == 2 * b4)) {
            fprintf(stderr, "wb_pack: ratio f32/f16/i8/i4 = %zu/%zu/%zu/%zu\n", b32, b16, b8, b4);
            f++;
        }
    }
    return f;
}

size_t wb_pack_group_bytes(size_t elems, wb_pack_t fmt, size_t group_elems, size_t scale_bytes)
{
    if (group_elems == 0) return 0;
    const size_t data = wb_pack_bytes(elems, fmt);
    if (data == 0 && elems != 0) return 0;
    /* ceil(elems / group), without overflowing on elems = SIZE_MAX */
    const size_t groups = elems / group_elems + (elems % group_elems ? 1 : 0);
    if (scale_bytes && groups > (SIZE_MAX - data) / scale_bytes) return 0;
    return data + groups * scale_bytes;
}

int wb_pack_group_fits(size_t elems, size_t group_elems)
{
    if (group_elems == 0) return 0;
    return (elems % group_elems) == 0;
}
