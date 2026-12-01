/*
 * wb_tagheap_oom_test.c -- the tagged heap under allocation failure.
 *
 * wb_tagheap has no free(ptr): memory is owned by a tag and released by reset_tag. That makes its failure paths
 * different from the hive's -- a failed block allocation must not lose the block a tag is already using, must not
 * corrupt the accounting other tags rely on, and must not leak the block's buffer. At every k the gate requires:
 *
 *   used(tag)/peak(tag) exactly match a model of the allocations that succeeded
 *   no two live pointers are the same address      (the heap never hands the same bytes out twice)
 *   reset_tag(0) zeroes tag 0 and leaves tags 1 and 2 untouched
 *   wb_tagheap_free returns every buffer          (outstanding allocations back to zero)
 */
#include "wb_tagheap.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern _Atomic long g_alloc_calls, g_fail_at, g_failures, g_outstanding;

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { if (cond) g_pass++; else { g_fail++; \
    printf("FAIL: %s (line %d)\n", (msg), __LINE__); } } while (0)

#define OPS   120
#define TAGS  3
#define SWEEP 300

int main(void)
{
    long started = 0, refused = 0, bad_used = 0, bad_peak = 0, aliased = 0, bad_reset = 0, leaked = 0;
    long passed_after_failure = 0, failure_seen = 0;

    for (long k = 1; k <= SWEEP; k++) {
        wb_tagheap h;
        memset(&h, 0, sizeof h);
        g_alloc_calls = 0;
        g_failures = 0;
        g_outstanding = 0;

        if (wb_tagheap_init(&h, 64) != 0) {          /* 64-byte chunks: growth happens immediately */
            refused++;
            if (g_outstanding != 0) leaked++;
            continue;
        }
        started++;
        g_fail_at = k;

        size_t used[TAGS], peak[TAGS];
        for (int t = 0; t < TAGS; t++) { used[t] = 0; peak[t] = 0; }

        void *live[OPS];
        int nlive = 0;
        void *live_tag[TAGS][OPS];
        int nlive_tag[TAGS] = { 0, 0, 0 };

        for (int i = 0; i < OPS; i++) {
            uint32_t tag = (uint32_t)(i % TAGS);
            size_t bytes = (size_t)(1 + (i * 37) % 40);
            size_t align = (size_t)1 << (2 + (i % 4));      /* 4, 8, 16, 32 */
            void *p = wb_tagheap_alloc(&h, tag, bytes, align);
            if (!p) continue;
            live[nlive++] = p;
            live_tag[tag][nlive_tag[tag]++] = p;
            used[tag] += bytes;                              /* the header's accounting: bytes, not padding */
            if (used[tag] > peak[tag]) peak[tag] = used[tag];
        }
        if (g_failures) failure_seen++;

        for (int t = 0; t < TAGS; t++) {
            if (wb_tagheap_used(&h, (uint32_t)t) != used[t]) bad_used++;
            if (wb_tagheap_peak(&h, (uint32_t)t) != peak[t]) bad_peak++;
        }

        for (int i = 0; i < nlive; i++)
            for (int j = i + 1; j < nlive; j++)
                if (live[i] == live[j]) { aliased++; i = nlive; break; }

        size_t keep1 = wb_tagheap_used(&h, 1), keep2 = wb_tagheap_used(&h, 2);
        wb_tagheap_reset_tag(&h, 0);
        if (wb_tagheap_used(&h, 0) != 0 || wb_tagheap_used(&h, 1) != keep1 ||
            wb_tagheap_used(&h, 2) != keep2) bad_reset++;

        /* The counters alone cannot see a reset that walks every block instead of its own tag: the other
         * tags' used() are separate fields and stay put while their blocks are silently marked free. The
         * observable damage is the next allocation for those tags landing on bytes that are still live. */
        for (int t = 1; t < TAGS; t++) {
            void *q = wb_tagheap_alloc(&h, (uint32_t)t, 8, 8);
            if (!q) continue;
            for (int i = 0; i < nlive_tag[t]; i++)
                if (live_tag[t][i] == q) { bad_reset++; break; }
        }

        /* Liveness: after the failure has been consumed the heap must still serve the next request. */
        if (g_failures && wb_tagheap_alloc(&h, 0, 16, 8) != NULL) passed_after_failure++;

        wb_tagheap_free(&h);
        if (g_outstanding != 0) leaked++;
        else g_pass++;                                       /* one assertion per k: it allocated, reset and freed clean */
    }

    CHECK(started > 0, "the sweep produced working heaps");
    CHECK(refused == 0, "wb_tagheap_init never fails for a plain struct (it allocates nothing)");
    CHECK(failure_seen > 0, "the sweep actually injected allocation failures");
    CHECK(bad_used == 0, "used(tag) matches the model of successful allocations, at every k");
    CHECK(bad_peak == 0, "peak(tag) matches the model, at every k");
    CHECK(aliased == 0, "no two live allocations ever share an address, at every k");
    CHECK(bad_reset == 0, "reset_tag(0) zeroes tag 0 and leaves the other tags alone, at every k");
    CHECK(passed_after_failure > 0, "the heap still serves allocations after a failure was consumed");
    CHECK(leaked == 0, "wb_tagheap_free returns every buffer, at every k");

    printf("%d checks, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
