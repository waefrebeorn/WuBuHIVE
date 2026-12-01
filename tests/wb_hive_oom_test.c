/*
 * wb_hive_oom_test.c -- does the hive stay consistent when an allocation fails?
 *
 * Every module in the substrate assumes malloc returns; nothing tested what happens when it does not. This
 * gate makes one chosen allocation fail, sweeps the choice across the whole workload, and asserts the same
 * invariants after every phase regardless of where the failure landed:
 *
 *   wb_hive_validate(&h) == 0        no invariant is broken by an out-of-memory path
 *   wb_hive_live(&h) == model_live   the accounting follows the operations that actually succeeded
 *   emit() returns NULL or a usable element   never a half-built slot
 *
 * The sweep is what makes this worth a gate: a failure at the 3rd allocation exercises a different path from
 * a failure at the 300th, and the freelist's own growth is one of the allocations that can fail.
 *
 * The module under test is compiled with -Dmalloc=t_malloc -Dcalloc=t_calloc -Drealloc=t_realloc -Dfree=t_free,
 * so t_* in oom_shim.c is the only way it reaches the allocator.
 */
#include "wb_hive.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

extern _Atomic long g_alloc_calls, g_fail_at, g_failures, g_outstanding;

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { if (cond) g_pass++; else { g_fail++; \
    printf("FAIL: %s (line %d)\n", (msg), __LINE__); } } while (0)

#define ELEMS 72
#define SWEEP 400

int main(void)
{
    static void *live_set[ELEMS];
    long completed = 0, injected = 0, leaks = 0;
    long first_leak_k = -1;
    int bad_validate = 0, bad_live = 0, bad_emit = 0;

    for (long k = 1; k <= SWEEP; k++) {
        wb_hive h;
        memset(&h, 0, sizeof h);              /* safe to clear even if init fails part-way */
        g_alloc_calls = 0;
        g_failures = 0;
        g_fail_at = k;
        g_outstanding = 0;

        if (wb_hive_init_handles(&h, 24, 4, 16) != 0) {
            /* init itself may be the allocation that failed: the hive must be unusable but safe to clear */
            wb_hive_clear(&h);
            continue;
        }

        long live = 0;
        for (int i = 0; i < ELEMS; i++) {
            void *p = wb_hive_emit(&h);
            if (!p) break;                       /* refused: fine, the hive must still be consistent */
            live_set[live++] = p;
        }
        /* Drop every second element, compacting the live set as we go. The freelist grows as we drop, and its
         * own growth is one of the allocations that can fail -- in which case the drop is REFUSED (the element
         * stays live until clear) rather than leaving a hole the append path cannot see. The model follows
         * live() instead of assuming the drop succeeded, or the gate would report the library's correct
         * refusal as a mismatch. */
        {
            long w = 0;
            for (long i = 0; i < live; i++) {
                if (i % 2 == 0) {
                    size_t before = wb_hive_live(&h);
                    wb_hive_drop(&h, live_set[i]);
                    if (wb_hive_live(&h) == before) live_set[w++] = live_set[i];   /* refused: still live */
                } else {
                    live_set[w++] = live_set[i];
                }
            }
            live = w;
        }
        /* re-emit into whatever came back; a returned element must never alias a live one */
        for (int i = 0; i < 8; i++) {
            void *p = wb_hive_emit(&h);
            if (!p) break;
            live_set[live++] = p;
        }

        if (wb_hive_validate(&h) != 0) bad_validate++;
        if ((long)wb_hive_live(&h) != live) bad_live++;

        /* every element the hive says is live must be distinct from every other live one */
        {
            int alias = 0;
            for (long i = 0; i < live; i++)
                for (long j = i + 1; j < live; j++)
                    if (live_set[i] == live_set[j]) alias = 1;
            if (alias) bad_emit++;
        }
        wb_hive_clear(&h);
        if (wb_hive_validate(&h) != 0) bad_validate++;
        else g_pass++;   /* one assertion per k: the hive is still consistent after the whole workload */
        if (g_outstanding != 0) {
            if (first_leak_k < 0) first_leak_k = k;
            leaks++;
        }

        if (g_failures == 0) completed++; else injected++;
    }

    CHECK(injected > 0, "the sweep actually injected allocation failures");
    CHECK(completed + injected == SWEEP, "every k in the sweep ran one workload");
    CHECK(bad_validate == 0, "wb_hive_validate() passes after a failed allocation, at every k");
    CHECK(bad_live == 0, "live accounting matches the operations that succeeded, at every k");
    CHECK(bad_emit == 0, "no two live elements ever share an address, at every k");
    if (leaks) printf("  first leaking k=%ld, %ld of %d leaking%c", first_leak_k, leaks, SWEEP, 10);
    CHECK(leaks == 0, "clear() releases every allocation, at every k (no leak on any failure path)");

    /* A failure inside the freelist's growth must not corrupt the hive: the erased slot may be lost for
     * reuse (documented), but the append path must never write into it and validate must stay clean. */
    {
        wb_hive h;
        memset(&h, 0, sizeof h);
        g_alloc_calls = 0;
        g_fail_at = 0;
        g_failures = 0;
        CHECK(wb_hive_init_handles(&h, 24, 4, 16) == 0, "a clean init succeeds");
        void *p[40];
        int n = 0;
        for (int i = 0; i < 40; i++) { p[i] = wb_hive_emit(&h); if (!p[i]) break; n++; }
        CHECK(n == 40, "40 elements fit");

        /* the freelist starts at 16 entries and doubles; the 17th push is where its realloc happens */
        g_fail_at = 0;
        for (int i = 0; i < 20; i++) wb_hive_drop(&h, p[i]);
        CHECK(wb_hive_validate(&h) == 0, "dropping 20 elements keeps the hive valid");
        CHECK(wb_hive_live(&h) == 20, "and leaves 20 live");

        /* now fail the allocator, drop the rest, and check nothing breaks */
        g_fail_at = g_alloc_calls + 1;
        long refused = 0;
        for (int i = 20; i < 40; i++) {
            size_t before = wb_hive_live(&h);
            wb_hive_drop(&h, p[i]);
            if (wb_hive_live(&h) == before) refused++;   /* refused: stays live until clear */
        }
        CHECK(wb_hive_validate(&h) == 0, "drops under allocation failure leave the hive valid");
        CHECK(wb_hive_live(&h) == (size_t)refused, "exactly the refused drops remain live -- no slot is lost silently");
        CHECK(g_failures == 1, "exactly one allocation was made to fail in this phase");

        /* the hive must still accept new elements afterwards */
        g_fail_at = 0;
        void *again = wb_hive_emit(&h);
        CHECK(again != NULL, "the hive still allocates after surviving an allocation failure");
        CHECK(wb_hive_validate(&h) == 0, "and validates with that element live");
        wb_hive_clear(&h);
    }

    /* Deterministic regression for the pool deadlock: a drop whose freelist growth fails must be REFUSED.
     * It used to erase the slot anyway, leaving a hole below `live`; the next emit then returned a slot that
     * was still live (aliasing two live elements), which made jobs vanish from the pool's linked queue and
     * left wb_pool_wait asleep forever. */
    {
        wb_hive h;
        memset(&h, 0, sizeof h);
        g_alloc_calls = 0; g_failures = 0; g_fail_at = 0; g_outstanding = 0;
        /* The scenario is "fill the freelist exactly, then make one more drop need growth". Both numbers come from
         * the capacity constant, not from a literal: hardcoding 16/17 is how this test would silently stop testing the
         * boundary the day the initial capacity changes. */
        enum { CAP = (int)WB_HIVE_INITIAL_FREE_CAP };
        wb_hive_init_handles(&h, (size_t)CAP, 4, 0);
        void *p[CAP + 1];
        int n = 0;
        for (int i = 0; i <= CAP; i++) { p[i] = wb_hive_emit(&h); if (!p[i]) break; n++; }
        CHECK(n == CAP + 1, "capacity+1 elements fit");
        for (int i = 0; i < CAP; i++) wb_hive_drop(&h, p[i]);   /* exactly fills the freelist, no growth */
        CHECK(wb_hive_validate(&h) == 0, "the hive validates with the freelist full");

        g_fail_at = g_alloc_calls + 1;                 /* the next allocation is the freelist's growth */
        size_t before = wb_hive_live(&h);
        wb_hive_drop(&h, p[CAP]);
        CHECK(g_failures == 1, "the drop needed a freelist growth, and it was made to fail");
        CHECK(wb_hive_live(&h) == before, "so the drop is refused: the element stays live");
        CHECK(wb_hive_validate(&h) == 0, "and the block keeps its append invariant");

        g_fail_at = 0;
        void *again = wb_hive_emit(&h);
        CHECK(again != NULL, "the hive still allocates after a refused drop");
        CHECK(again != p[16], "and the new element is NOT the live one whose drop was refused");
        CHECK(wb_hive_validate(&h) == 0, "the hive validates with both elements live");
        wb_hive_clear(&h);
    }

    printf("%d checks, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
