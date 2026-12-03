/*
 * wb_pack_test.c — register stacking size table.
 *
 * Devil's-advocate cases: zero elements, one element, partial words at every width,
 * exact word multiples, SIZE_MAX overflow, budget smaller than one slot, budgets that
 * land exactly on a boundary, unknown format fallback, and the ratio invariant
 * (each step down in width halves the bytes).
 *
 * The case that matters most is the partial word: rounding element counts DOWN to whole
 * words is the bug that makes a budget look satisfied and then OOM.
 */
#include "wb_pack.h"

#include <stdio.h>
#include <stdint.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { if (cond) g_pass++; else { g_fail++; printf("FAIL: %s (line %d)\n", msg, __LINE__); } } while (0)

int main(void) {
    /* ---- elements per word ---- */
    CHECK(wb_pack_elems_per_word(WB_PACK_F32) == 1, "f32 is one per word");
    CHECK(wb_pack_elems_per_word(WB_PACK_F16) == 2, "f16 is two per word");
    CHECK(wb_pack_elems_per_word(WB_PACK_I8)  == 4, "i8 is four per word");
    CHECK(wb_pack_elems_per_word(WB_PACK_I4)  == 8, "i4 is eight per word");
    CHECK(wb_pack_elems_per_word((wb_pack_t)99) == 1, "unknown format falls back to f32");

    /* ---- zero ---- */
    CHECK(wb_pack_words(0, WB_PACK_I4) == 0, "zero elements are zero words");
    CHECK(wb_pack_bytes(0, WB_PACK_F32) == 0, "zero elements are zero bytes");

    /* ---- partial words round UP ---- */
    CHECK(wb_pack_bytes(1, WB_PACK_I4) == 4,  "1 i4 costs a whole word");
    CHECK(wb_pack_bytes(7, WB_PACK_I4) == 4,  "7 i4 still one word");
    CHECK(wb_pack_bytes(8, WB_PACK_I4) == 4,  "8 i4 exactly one word");
    CHECK(wb_pack_bytes(9, WB_PACK_I4) == 8,  "9 i4 needs two words");
    CHECK(wb_pack_bytes(1, WB_PACK_I8) == 4,  "1 i8 costs a whole word");
    CHECK(wb_pack_bytes(3, WB_PACK_I8) == 4,  "3 i8 one word");
    CHECK(wb_pack_bytes(5, WB_PACK_I8) == 8,  "5 i8 two words");
    CHECK(wb_pack_bytes(1, WB_PACK_F16) == 4, "1 f16 costs a whole word");
    CHECK(wb_pack_bytes(2, WB_PACK_F16) == 4, "2 f16 one word");
    CHECK(wb_pack_bytes(3, WB_PACK_F16) == 8, "3 f16 two words");

    /* ---- exact multiples ---- */
    CHECK(wb_pack_bytes(1024, WB_PACK_F32) == 4096, "1024 f32 = 4 KiB");
    CHECK(wb_pack_bytes(4096, WB_PACK_I8)  == 4096, "4096 i8 = 4 KiB");
    CHECK(wb_pack_bytes(8192, WB_PACK_I4)  == 4096, "8192 i4 = 4 KiB");

    /* ---- overflow is refused, not wrapped ---- */
    CHECK(wb_pack_words(SIZE_MAX, WB_PACK_I4) == 0, "SIZE_MAX i4 refused");
    CHECK(wb_pack_bytes(SIZE_MAX, WB_PACK_F32) == 0, "SIZE_MAX f32 refused");
    CHECK(wb_pack_bytes((size_t)1 << 62, WB_PACK_F32) == 0, "2^62 f32 refused");

    /* ---- residency from a budget ---- */
    {
        const size_t slot = (size_t)385351680;         /* WuBuMM H3 hive slot, measured */
        CHECK(wb_pack_bytes(slot, WB_PACK_F16) == (size_t)770703360, "H3 slot f16 = 735 MiB");
        CHECK(wb_pack_bytes(slot, WB_PACK_I8)  == (size_t)385351680, "H3 slot i8  = 367 MiB");
        CHECK(wb_pack_bytes(slot, WB_PACK_I4)  == (size_t)192675840, "H3 slot i4  = 184 MiB");
        CHECK(wb_pack_slots_that_fit((size_t)1536 << 20, slot, WB_PACK_F16) == 2, "1536 MiB fits 2 f16 slots");
        CHECK(wb_pack_slots_that_fit((size_t)1536 << 20, slot, WB_PACK_I8)  == 4, "1536 MiB fits 4 i8 slots");
        CHECK(wb_pack_slots_that_fit((size_t)1536 << 20, slot, WB_PACK_I4)  == 8, "1536 MiB fits 8 i4 slots");
        CHECK(wb_pack_slots_that_fit((size_t)1 << 20, slot, WB_PACK_I4) == 0, "1 MiB fits nothing");
        CHECK(wb_pack_slots_that_fit(0, slot, WB_PACK_I4) == 0, "zero budget fits nothing");
        /* exact boundary: budget == one slot must fit exactly one */
        CHECK(wb_pack_slots_that_fit(wb_pack_bytes(slot, WB_PACK_F16), slot, WB_PACK_F16) == 1,
              "budget equal to one slot fits one");
        /* one byte short must fit zero */
        CHECK(wb_pack_slots_that_fit(wb_pack_bytes(slot, WB_PACK_F16) - 1, slot, WB_PACK_F16) == 0,
              "one byte short fits zero");
    }

    /* ---- ratio invariant: f32 = 2x f16 = 2x i8 = 2x i4 (exact only on word multiples) ---- */
    {
        const size_t n = 1000000;   /* divisible by 8: no partial-word rounding */
        size_t a = wb_pack_bytes(n, WB_PACK_F32);
        size_t b = wb_pack_bytes(n, WB_PACK_F16);
        size_t c = wb_pack_bytes(n, WB_PACK_I8);
        size_t d = wb_pack_bytes(n, WB_PACK_I4);
        CHECK(a == 2 * b, "f32 is twice f16");
        CHECK(b == 2 * c, "f16 is twice i8");
        CHECK(c == 2 * d, "i8 is twice i4");
    }
    /* On a non-multiple the ratios are within one word of exact — never the other way:
     * rounding must not make a narrower format cost MORE than half the wider one. */
    {
        const size_t n = 1000003;
        size_t c = wb_pack_bytes(n, WB_PACK_I8);
        size_t d = wb_pack_bytes(n, WB_PACK_I4);
        CHECK(c + 4 >= 2 * d && c <= 2 * d + 4, "i8 vs i4 within one word");
        size_t a = wb_pack_bytes(n, WB_PACK_F32);
        size_t b = wb_pack_bytes(n, WB_PACK_F16);
        CHECK(a + 4 >= 2 * b && a <= 2 * b + 4, "f32 vs f16 within one word");
    }

    /* ---- the module's own gate ---- */
    {
        int sf = wb_pack_selftest();
        CHECK(sf == 0, "wb_pack_selftest reports no failures");
        if (sf) printf("selftest reported %d failure(s)\n", sf);
    }

    printf("wb_pack: %d checks, %d failed\n", g_pass + g_fail, g_fail);
    return g_fail ? 1 : 0;
}
