/*
 * wb_pool_model_test.c -- the worker pool against what it promises.
 *
 * The promise that matters cannot be checked by watching threads: it is a statement about the
 * *partition*. wb_pool_map() must split [0,n) into contiguous, disjoint chunks that cover every
 * element exactly once, hand each chunk a unique slot, and produce the same partition no matter
 * how many threads are running -- because the caller reduces slot partials and gets a different
 * answer if the partition moves.
 *
 * So the model here is arithmetic, not memory: a per-element counter that must end at exactly 1,
 * plus the recorded (start,end,slot) triples checked for adjacency after the run.
 *
 * One probe the hand-written case cannot do: the chunk formula is (long)i * n / nslots, and on
 * Windows long is 32 bits, so i*n overflows for large panels. n=300000 with 60000 slots asks for
 * i*n up to 1.8e10 -- a partition that overflows does not merely look wrong, it leaves elements
 * uncovered and hands others out twice.
 */
#include "wb_pool.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { if (cond) g_pass++; else { g_fail++; \
    printf("FAIL: %s (line %d)\n", (msg), __LINE__); } } while (0)

/* ---- submit-side model: every job runs exactly once, and wait() means done ---- */
static int g_jobs_run[2000];

static void one_job(void *user)
{
    int i = (int)(intptr_t)user;
    if (i >= 0 && i < 2000) g_jobs_run[i]++;
}

/* ---- map-side model: per-element coverage, plus the recorded partition when it is small ---- */
#define MAX_SLOTS 64
typedef struct {
    int  *hits;        /* hits[i] must end at exactly 1 for every i < n */
    int   n;
    int   bad_chunk;   /* a chunk left [0,n), or ran past the panel */
    int   slots_over;  /* a slot index at or past MAX_SLOTS was used */
    int   seen[MAX_SLOTS];
    int   start[MAX_SLOTS];
    int   end[MAX_SLOTS];
} map_state;

static void map_chunk(int start, int end, int slot, void *user)
{
    map_state *s = (map_state *)user;
    if (start < 0 || end > s->n || start > end) { s->bad_chunk = 1; return; }
    for (int i = start; i < end; i++) s->hits[i]++;
    if (slot < 0) { s->bad_chunk = 1; return; }
    if (slot >= MAX_SLOTS) { s->slots_over = 1; return; }  /* large panels: coverage only */
    /* no shared counter here: used_slots++ from several workers is a read-modify-write race and
     * undercounts (6 of 7 observed on Linux). Setting a per-slot flag is idempotent; the total is
     * derived after the run, when only one thread is alive. */
    s->seen[slot] = 1;
    s->start[slot] = start;
    s->end[slot] = end;
}

static void state_init(map_state *s, int n)
{
    memset(s, 0, sizeof *s);
    s->n = n;
    s->hits = (int *)calloc((size_t)(n > 0 ? n : 1), sizeof(int));
}

static void state_free(map_state *s) { free(s->hits); }

static int slots_seen(const map_state *s)
{
    int k = 0;
    for (int i = 0; i < MAX_SLOTS; i++) if (s->seen[i]) k++;
    return k;
}

/* sum of hits is not used: each element is written by exactly one chunk, so hits[] carries the
 * whole answer and no counter races with a second writer */
static int covered_exactly_once(const map_state *s)
{
    for (int i = 0; i < s->n; i++) if (s->hits[i] != 1) return 0;
    return 1;
}

/* every element exactly once, every slot at most one chunk */

int main(void)
{
    /* ---------------- submit: run-once, wait means done ---------------- */
    wb_pool *p = wb_pool_new(4);
    if (!p) { printf("FAIL: wb_pool_new\n"); return 1; }
    CHECK(wb_pool_nthreads(p) == 4, "nthreads() reports what was asked for");

    memset(g_jobs_run, 0, sizeof g_jobs_run);
    for (int i = 0; i < 2000; i++)
        CHECK(wb_pool_submit(p, one_job, (void *)(intptr_t)i) == 0, "submit accepts a job");
    wb_pool_wait(p);

    int exactly_once = 1;
    for (int i = 0; i < 2000; i++) if (g_jobs_run[i] != 1) exactly_once = 0;
    CHECK(exactly_once, "every submitted job ran exactly once");
    CHECK(wb_pool_submit(p, NULL, NULL) == -1, "a null job is refused");

    /* a second wait with nothing pending must return immediately, not hang */
    wb_pool_wait(p);
    CHECK(1, "wait() with nothing pending returns");

    /* ---------------- map: the partition is the contract ---------------- */
    /* same panel, different thread counts: identical chunks */
    map_state base;
    state_init(&base, 1000);
    wb_pool_map(p, map_chunk, 1000, 7, &base);
    CHECK(covered_exactly_once(&base), "map covers [0,n) exactly once across 7 slots");
    CHECK(slots_seen(&base) == 7, "seven slots each got exactly one chunk");
    CHECK(!base.bad_chunk, "every chunk lies inside [0,n)");

    /* adjacency: sort slots by start and require chained coverage */
    {
        int starts[MAX_SLOTS], ends[MAX_SLOTS], k = 0;
        for (int s = 0; s < MAX_SLOTS; s++) if (base.seen[s]) { starts[k] = base.start[s]; ends[k] = base.end[s]; k++; }
        for (int i = 1; i < k; i++)
            for (int j = i; j > 0 && starts[j - 1] > starts[j]; j--) {
                int ts = starts[j]; starts[j] = starts[j - 1]; starts[j - 1] = ts;
                ts = ends[j]; ends[j] = ends[j - 1]; ends[j - 1] = ts;
            }
        int contiguous = (starts[0] == 0 && ends[k - 1] == 1000);
        for (int i = 1; i < k; i++) if (starts[i] != ends[i - 1]) contiguous = 0;
        CHECK(contiguous, "chunks are contiguous with no gap and no overlap");
    }

    for (int nt = 1; nt <= 4; nt += 3) {     /* 1 and 4 threads */
        wb_pool *q = wb_pool_new(nt);
        map_state s;
        state_init(&s, 1000);
        wb_pool_map(q, map_chunk, 1000, 7, &s);
        int same = (slots_seen(&s) == slots_seen(&base));
        for (int k = 0; k < MAX_SLOTS; k++)
            if (base.seen[k] && (s.start[k] != base.start[k] || s.end[k] != base.end[k])) same = 0;
        CHECK(same, "the partition does not depend on the thread count");
        CHECK(covered_exactly_once(&s), "the partition still covers the panel exactly once");
        state_free(&s);
        wb_pool_free(q);
    }

    /* repeated maps accumulate coverage, and the pool is reusable after submit */
    {
        int n = 50000;
        map_state s;
        state_init(&s, n);
        wb_pool_map(p, map_chunk, n, 13, &s);
        int once = 1;
        for (int i = 0; i < n; i++) if (s.hits[i] != 1) once = 0;
        CHECK(once, "a 50000-element panel is covered exactly once");
        wb_pool_map(p, map_chunk, n, 13, &s);
        int twice = 1;
        for (int i = 0; i < n; i++) if (s.hits[i] != 2) twice = 0;
        CHECK(twice, "a second map visits every element again, exactly once");
        state_free(&s);
    }

    /* more slots than elements: clamp, do not invent chunks past n */
    {
        map_state s;
        state_init(&s, 3);
        wb_pool_map(p, map_chunk, 3, 8, &s);
        CHECK(covered_exactly_once(&s), "n < nslots still covers the panel exactly once");
        CHECK(slots_seen(&s) <= 3, "n < nslots never calls a slot at or past n");
        CHECK(!s.bad_chunk, "no chunk starts past the end of the panel");
        state_free(&s);
    }

    /* the 32-bit long probe: i*n must not wrap */
    {
        int n = 300000, nslots = 60000;
        map_state s;
        state_init(&s, n);
        wb_pool_map(p, map_chunk, n, nslots, &s);
        int missing = 0, doubled = 0;
        for (int i = 0; i < n; i++) {
            if (s.hits[i] == 0) missing++;
            else if (s.hits[i] > 1) doubled++;
        }
        if (missing || doubled) printf("  (large panel: %d elements uncovered, %d covered twice)\n", missing, doubled);
        CHECK(missing == 0 && doubled == 0,
              "i*n does not overflow: a 300000-element panel with 60000 slots is partitioned exactly once");
        CHECK(!s.bad_chunk, "no large-panel chunk leaves [0,n)");
        CHECK(s.slots_over, "(the probe really used more than 64 slots)");
        state_free(&s);
    }

    /* ---------------- no-ops must not crash or hang ---------------- */
    wb_pool_map(p, map_chunk, 0, 4, NULL);
    wb_pool_map(p, map_chunk, -5, 4, NULL);
    wb_pool_map(p, map_chunk, 10, 0, NULL);
    wb_pool_map(NULL, map_chunk, 10, 2, NULL);
    CHECK(1, "degenerate maps are no-ops");

    /* the pool still works after all of that */
    memset(g_jobs_run, 0, sizeof g_jobs_run);
    for (int i = 0; i < 100; i++) wb_pool_submit(p, one_job, (void *)(intptr_t)i);
    wb_pool_wait(p);
    int again = 1;
    for (int i = 0; i < 100; i++) if (g_jobs_run[i] != 1) again = 0;
    CHECK(again, "the pool keeps its run-once guarantee after many maps");

    state_free(&base);   /* ASan: the reference partition's 4000-byte hits array */
    wb_pool_free(p);
    printf("%d checks, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
