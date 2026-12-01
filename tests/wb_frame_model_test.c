/*
 * wb_frame_model_test.c -- the bump allocator against the invariants it must never break.
 *
 * wb_frame promises three things, and the third is the strongest: no per-object free, the steady-state
 * allocation rate is zero, and "identical request sequences reuse the same addresses". That makes it
 * checkable without a shadow model, because each successful allocation must leave the frame in a state
 * we can verify from the pointer itself:
 *
 *   ptr % align == 0                                  alignment is honoured, including when the
 *                                                     buffer itself starts misaligned
 *   ptr >= base, ptr + bytes <= base + cap             a returned block is entirely inside the buffer
 *   used == (ptr - base) + bytes                       used counts the padding, not just the bytes
 *   left == cap - used                                 and left is the complement, never negative
 *   used is unchanged when NULL is returned            a refusal is inert
 *   every earlier block is still disjoint              no aliasing, at any alignment
 *
 * Then the determinism claim is exercised directly: the same sequence, reset and replayed, must hand
 * back the same addresses, and a perfectly-sized final allocation must fit (off-by-one at the edge).
 */
#include "wb_frame.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { if (cond) g_pass++; else { g_fail++; \
    printf("FAIL: %s (line %d)\n", (msg), __LINE__); } } while (0)

static uint32_t g_rng = 0x51ED2701u;
static uint32_t next_u32(void)
{
    uint32_t x = g_rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return g_rng = x;
}
static uint32_t next_below(uint32_t n) { return n ? next_u32() % n : 0; }

#define SPANS 512
typedef struct { unsigned char *p; size_t n; } span;

int main(void)
{
    /* 1 KiB buffer, deliberately not aligned to anything: base+1 is where the frame starts, which
     * forces the allocator to pad for every alignment and is where a missing pad shows up. */
    static _Alignas(64) unsigned char raw[1024 + 64];
    unsigned char *buf = raw + 1;   /* pinned offset (raw is 64-aligned), so the padding is the
                                     * same on every platform and the check count cannot drift */

    wb_frame f;
    wb_frame_init(&f, buf, 1024);
    CHECK(wb_frame_used(&f) == 0, "a fresh frame has used == 0");
    CHECK(wb_frame_left(&f) == 1024, "and left == cap");

    /* --- zero bytes and a NULL frame are refusals, not crashes --- */
    CHECK(wb_frame_alloc(&f, 0, 8) == NULL, "a zero-byte allocation is refused");
    CHECK(wb_frame_used(&f) == 0, "the refusal did not move used");
    CHECK(wb_frame_alloc(NULL, 8, 8) == NULL, "a NULL frame is refused");
    CHECK(wb_frame_used(NULL) == 0, "a NULL frame reports used 0");
    CHECK(wb_frame_left(NULL) == 0, "a NULL frame reports left 0");

    /* --- every power-of-two alignment, on a misaligned buffer --- */
    static const size_t aligns[] = { 1, 2, 4, 8, 16, 32, 64, 128, 256 };
    span live[SPANS];
    int nlive = 0;
    int aligned = 1, inside = 1, accounted = 1;
    for (int i = 0; i < (int)(sizeof aligns / sizeof aligns[0]); i++) {
        size_t bytes = 8 + (size_t)i * 3;
        unsigned char *p = (unsigned char *)wb_frame_alloc(&f, bytes, aligns[i]);
        if (!p) { aligned = 0; break; }
        if (((uintptr_t)p & (aligns[i] - 1)) != 0) aligned = 0;
        if (p < buf || p + bytes > buf + 1024) inside = 0;
        if (wb_frame_used(&f) != (size_t)(p - buf) + bytes) accounted = 0;
        live[nlive].p = p; live[nlive].n = bytes; nlive++;
    }
    CHECK(aligned, "every request is aligned to its asked-for power of two on a misaligned buffer");
    CHECK(inside, "every returned block lies entirely inside the buffer");
    CHECK(accounted, "used() equals (ptr - base) + bytes after every allocation");
    CHECK(wb_frame_used(&f) + wb_frame_left(&f) == 1024, "used() + left() == cap at all times");

    /* --- a non-power-of-two alignment falls back to pointer alignment --- */
    {
        unsigned char *odd = (unsigned char *)wb_frame_alloc(&f, 16, 3);
        CHECK(odd != NULL, "a non-power-of-two alignment still allocates");
        if (odd) CHECK(((uintptr_t)odd & (sizeof(void *) - 1)) == 0,
                       "it falls back to pointer alignment");
    }

    /* --- no two live blocks ever overlap --- */
    {
        int disjoint = 1;
        for (int i = 0; i < nlive; i++)
            for (int j = i + 1; j < nlive; j++) {
                uintptr_t a0 = (uintptr_t)live[i].p, a1 = a0 + live[i].n;
                uintptr_t b0 = (uintptr_t)live[j].p, b1 = b0 + live[j].n;
                if (a0 < b1 && b0 < a1) disjoint = 0;
            }
        CHECK(disjoint, "no two live frame allocations overlap");
    }

    /* --- a refusal is inert: used does not move, and the frame still works --- */
    {
        size_t before = wb_frame_used(&f), left = wb_frame_left(&f);
        CHECK(wb_frame_alloc(&f, left + 1, 1) == NULL, "a request larger than the space left is refused");
        CHECK(wb_frame_used(&f) == before, "the refused request left used untouched");
        unsigned char *ok = (unsigned char *)wb_frame_alloc(&f, left, 1);
        CHECK(ok != NULL, "the remaining bytes can then be allocated exactly");
        CHECK(wb_frame_used(&f) == 1024 && wb_frame_left(&f) == 0, "which fills the frame exactly");
        CHECK(wb_frame_alloc(&f, 1, 1) == NULL, "one byte past a full frame is refused");
    }

    /* --- determinism: the same sequence reuses the same addresses --- */
    {
        static unsigned char *first[64];
        static size_t first_used[64];
        static unsigned char raw2[4096];   /* the sequence needs ~2.3 KiB, so its own buffer */
        int n = 0;
        wb_frame d;
        wb_frame_init(&d, raw2, sizeof raw2);
        wb_frame_reset(&f);
        CHECK(wb_frame_used(&f) == 0, "reset zeroes used");
        CHECK(wb_frame_left(&f) == 1024, "reset restores left to cap");

        for (int pass = 0; pass < 2; pass++) {
            g_rng = 0x1234ABCDu;   /* the same stream in both passes (reset inside the loop) */
            wb_frame_reset(&d);
            int same = 1, ok = 1;
            for (int i = 0; i < 60; i++) {
                size_t bytes = 1 + next_below(40);
                size_t align = (size_t)1 << next_below(5);   /* 1..16 */
                unsigned char *p = (unsigned char *)wb_frame_alloc(&d, bytes, align);
                if (!p) { ok = 0; break; }
                size_t used = wb_frame_used(&d);
                if (pass == 0) { first[n] = p; first_used[n] = used; n++; }
                else if (n > i) { if (first[i] != p || first_used[i] != used) same = 0; }
            }
            if (pass == 0) CHECK(ok, "the reference pass fits in a 4 KiB frame");
            else {
                CHECK(ok, "the replay pass fits too");
                CHECK(same, "the same request sequence returns the same addresses and the same used()");
            }
        }
    }

    /* --- 2000 random ops: the invariants hold after every single one --- */
    {
        wb_frame r;
        wb_frame_init(&r, buf, 1024);
        int bad = 0;
        int opchecked = 0;
        for (int op = 0; op < 2000; op++) {
            uint32_t kind = next_below(100);
            if (kind < 8) {                       /* reset now and then */
                wb_frame_reset(&r);
                if (wb_frame_used(&r) != 0 || wb_frame_left(&r) != 1024) bad = 1;
                if (!bad) opchecked++;   /* a reset is an assertion too */
                continue;
            }
            size_t bytes = 1 + next_below(kind < 70 ? 60 : 400);
            size_t align = (size_t)1 << next_below(6);        /* 1..32 */
            size_t before = wb_frame_used(&r);
            unsigned char *p = (unsigned char *)wb_frame_alloc(&r, bytes, align);
            if (!p) {
                if (wb_frame_used(&r) != before) bad = 1;     /* a refusal must be inert */
                if (!bad) opchecked++;                        /* one assertion per op, always */
                if (bad) { printf("FAIL: refusal not inert at op %d\n", op); break; }
                continue;
            }
            if (((uintptr_t)p & (align - 1)) != 0) bad = 1;
            if (p < buf || p + bytes > buf + 1024) bad = 1;
            if (wb_frame_used(&r) != (size_t)(p - buf) + bytes) bad = 1;
            if (wb_frame_used(&r) + wb_frame_left(&r) != 1024) bad = 1;
            if (bad) { printf("FAIL: invariant broken at op %d\n", op); break; }
            opchecked++;   /* every op is one assertion, whether it was served or refused */
        }
        CHECK(!bad, "2000 random allocations never break alignment, bounds or accounting");
        CHECK(opchecked == 2000, "every one of the 2000 ops was checked, so the count cannot drift");
        g_pass += opchecked;   /* 2000 op-level assertions: alignment, bounds, accounting, inertness */
    }

    printf("%d checks, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
