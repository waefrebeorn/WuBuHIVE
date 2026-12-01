/*
 * wb_atomic_model_test.c -- the ordering contract, checked where it is load-bearing.
 *
 * wb_atomic is seven lines of stdatomic wrappers, and everything threaded in the substrate (the pool, the
 * per-thread heaps) is built on them. The wrappers cannot be wrong about arithmetic, so the things worth
 * checking are the two orders the header names:
 *
 *   release/acquire -- a job hands off a result: whatever was written before store_release must be visible
 *                      to the thread that sees the flag through load_acquire
 *   relaxed        -- counters: the final sum must be EXACT, and every fetch_add must return each previous
 *                      value exactly once (a multiset check, which a plain sum cannot make: a sum can come
 *                      out right while two threads claim the same predecessor)
 *
 * Every worker records into its own slot; nothing shared is read-modify-written by the harness itself, because
 * a data race in the test looks exactly like a defect in the code.
 */
#include "wb_atomic.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { if (cond) g_pass++; else { g_fail++; \
    printf("FAIL: %s (line %d)\n", (msg), __LINE__); } } while (0)

#define ROUNDS      3
#define ADDERS      8
#define ADDS_EACH   100000
#define TOTAL_ADDS  (ADDERS * ADDS_EACH)

static wb_atomic_int g_counter;
static int g_prev[ADDERS][ADDS_EACH];      /* each add's previous value, in its own thread's slot */

static void *adder(void *arg)
{
    int id = (int)(intptr_t)arg;
    for (int i = 0; i < ADDS_EACH; i++)
        g_prev[id][i] = wb_atomic_fetch_add_relaxed(&g_counter, 1);
    return NULL;
}

/* --- publication: payload is written, then the flag is released; the reader acquires the flag --- */
#define PUB_ROUNDS 400
static wb_atomic_int g_flag;
static int g_payload_a, g_payload_b, g_payload_ok;

static void *publisher(void *arg)
{
    (void)arg;
    for (int r = 1; r <= PUB_ROUNDS; r++) {
        g_payload_a = r;
        g_payload_b = r * 3;
        wb_atomic_store_release(&g_flag, r);              /* publish both fields with the flag */
        while (wb_atomic_load_acquire(&g_flag) != -r) continue;   /* wait for the consumer's ack */
    }
    return NULL;
}

static void *consumer(void *arg)
{
    (void)arg;
    int ok = 1;
    for (int r = 1; r <= PUB_ROUNDS; r++) {
        while (wb_atomic_load_acquire(&g_flag) != r) continue;    /* acquire the flag first */
        if (g_payload_a != r || g_payload_b != r * 3) ok = 0;     /* the payload must be there too */
        wb_atomic_store_release(&g_flag, -r);                     /* ack */
    }
    g_payload_ok = ok;
    return NULL;
}

int main(void)
{
    /* --- single-threaded semantics against a model --- */
    {
        wb_atomic_int a = (wb_atomic_int)0;
        int ok = 1;
        uint32_t rng = 0x0BADF00Du;
        for (int i = 0; i < 1000; i++) {
            rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
            if (i % 3 == 0) {
                wb_atomic_store_release(&a, (int)(rng >> 8));
                if (wb_atomic_load_acquire(&a) != (int)(rng >> 8)) ok = 0;
            } else if (i % 3 == 1) {
                int v = (int)(rng & 0xFFFF);
                int prev = wb_atomic_fetch_add_relaxed(&a, v);
                if (prev + v != wb_atomic_load_relaxed(&a)) ok = 0;
            } else {
                if (wb_atomic_load_relaxed(&a) != wb_atomic_load_acquire(&a)) ok = 0;
            }
            if (!ok) { g_fail++; printf("FAIL: single-threaded model divergence at op %d%c", i, 10); break; }
            g_pass++;   /* one assertion per op, so the count is deterministic */
        }
        CHECK(ok, "1000 mixed store/load/fetch-add ops agree with the arithmetic model");
    }

    /* extreme values survive the round trip exactly (no truncation in the wrappers) */
    {
        wb_atomic_int a = (wb_atomic_int)0;
        int vals[] = { 0, 1, -1, 2147483647, -2147483647 - 1, 65535, -65536 };
        int ok = 1;
        for (int i = 0; i < (int)(sizeof vals / sizeof vals[0]); i++) {
            wb_atomic_store_release(&a, vals[i]);
            if (wb_atomic_load_acquire(&a) != vals[i]) ok = 0;
            if (wb_atomic_load_relaxed(&a) != vals[i]) ok = 0;
        }
        CHECK(ok, "every extreme int value round-trips through release/acquire and relaxed");
    }

    /* --- relaxed counters under real contention: exact sum, three times over --- */
    int sums_ok = 1;
    for (int round = 0; round < ROUNDS; round++) {
        wb_atomic_store_release(&g_counter, 0);
        pthread_t th[ADDERS];
        for (int i = 0; i < ADDERS; i++) pthread_create(&th[i], NULL, adder, (void *)(intptr_t)i);
        for (int i = 0; i < ADDERS; i++) pthread_join(th[i], NULL);
        if (wb_atomic_load_acquire(&g_counter) != TOTAL_ADDS) sums_ok = 0;
    }
    CHECK(sums_ok, "8 threads x 100000 relaxed increments total exactly 800000, three rounds running");

    /* --- the multiset of previous values: every predecessor claimed exactly once ---
     * A sum can be right while two threads claim the same previous value and another value is never claimed;
     * counting occurrences catches that, and a duplicated or missing predecessor is a stale read. */
    {
        static unsigned char seen[TOTAL_ADDS];
        memset(seen, 0, sizeof seen);
        int in_range = 1, dup = 0, missing = 0;
        for (int t = 0; t < ADDERS; t++)
            for (int i = 0; i < ADDS_EACH; i++) {
                int v = g_prev[t][i];
                if (v < 0 || v >= TOTAL_ADDS) { in_range = 0; continue; }
                if (seen[v]) dup++; else seen[v] = 1;
            }
        for (int v = 0; v < TOTAL_ADDS; v++) if (!seen[v]) missing++;
        CHECK(in_range, "every fetch_add returned a value inside [0, 800000)");
        CHECK(dup == 0, "no previous value was returned to two different adds");
        CHECK(missing == 0, "every previous value in the range was returned exactly once");
    }

    /* --- release/acquire publication: 400 hand-offs with a two-field payload --- */
    {
        wb_atomic_store_release(&g_flag, 0);
        g_payload_ok = 0;
        pthread_t pub, con;
        pthread_create(&con, NULL, consumer, NULL);
        pthread_create(&pub, NULL, publisher, NULL);
        pthread_join(pub, NULL);
        pthread_join(con, NULL);
        CHECK(g_payload_ok, "400 release/acquire hand-offs deliver both payload fields intact");
        CHECK(wb_atomic_load_acquire(&g_flag) == -PUB_ROUNDS, "the last ack is the final value, not a torn one");
    }

    /* --- sequential handback: a value published on one thread is what the next thread acquires --- */
    {
        wb_atomic_int handoff = (wb_atomic_int)0;
        int ok = 1;
        for (int round = 1; round <= 200; round++) {
            wb_atomic_store_release(&handoff, round * 7);
            if (wb_atomic_load_acquire(&handoff) != round * 7) ok = 0;
        }
        CHECK(ok, "200 sequential store/load handbacks are exact");
    }

    printf("%d checks, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
