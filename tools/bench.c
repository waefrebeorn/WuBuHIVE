/*
 * bench.c -- what the hive costs, measured, so the README can quote numbers
 * instead of adjectives.
 *
 * Four measurements, all single-threaded, C11 clock() so nothing here needs a
 * POSIX feature-test macro:
 *
 *   1. emit+drop churn, hive            (the hot path: one slot recycled forever)
 *   2. emit+drop churn, malloc/free     (the thing the hive replaces)
 *   3. growth: emit N without dropping  (block allocation, no recycling)
 *   4. iteration over a full hive       (elements walked per second)
 *
 * Build: make bench      Run: ./build/bench
 */
#include "wb_hive.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

typedef struct { int id; float pos[3]; double vel[2]; } elem;   /* 32 bytes */

static double now_s(void) { return (double)clock() / (double)CLOCKS_PER_SEC; }

static volatile long g_sink;   /* stops the optimiser deleting the work */

/* Benchmark parameters, named: a 5M-element churn at a 256-slot block is the decode-path shape being modelled, and a
 * reader had to reverse-engineer that from two literals in three places. */
enum {
    BENCH_ELEMS     = 5000000,   /* elements pushed through the hive */
    BENCH_BLOCK_CAP = 256,       /* slots per hive block for the churn cases */
    BENCH_REPS      = 10         /* repeats for the measured loop */
};

int main(void) {
    const long N = BENCH_ELEMS;

    /* 1. hive churn: one slot recycled N times -- the decode-path shape */
    {
        wb_hive h;
        if (wb_hive_init(&h, sizeof(elem), BENCH_BLOCK_CAP) != 0) return 1;
        elem *e;
        double t0 = now_s();
        for (long i = 0; i < N; i++) {
            e = (elem *)wb_hive_emit(&h);
            e->id = (int)i;
            g_sink += e->id;
            wb_hive_drop(&h, e);
        }
        double t1 = now_s();
        printf("hive    emit+drop   %8.1f ns/op   %6.1f Mops/s   (allocs=%zu reuses=%zu live=%zu)\n",
               (t1 - t0) * 1e9 / (double)N, (double)N / (t1 - t0) / 1e6,
               h.allocs, h.reuses, wb_hive_live(&h));
        wb_hive_clear(&h);
    }

    /* 2. malloc/free churn: the baseline this replaces */
    {
        double t0 = now_s();
        for (long i = 0; i < N; i++) {
            elem *e = (elem *)malloc(sizeof(elem));
            if (!e) return 1;
            e->id = (int)i;
            g_sink += e->id;
            free(e);
        }
        double t1 = now_s();
        printf("malloc  alloc+free  %8.1f ns/op   %6.1f Mops/s\n",
               (t1 - t0) * 1e9 / (double)N, (double)N / (t1 - t0) / 1e6);
    }

    /* 3. growth without recycling: pure block allocation */
    {
        wb_hive h;
        if (wb_hive_init(&h, sizeof(elem), BENCH_BLOCK_CAP) != 0) return 1;
        double t0 = now_s();
        for (long i = 0; i < N; i++) {
            elem *e = (elem *)wb_hive_emit(&h);
            if (!e) { printf("grow: out of memory at %ld\n", i); return 1; }
            e->id = (int)i;
        }
        double t1 = now_s();
        printf("hive    grow-only   %8.1f ns/op   %6.1f Mops/s   (%zu blocks, %zu live)\n",
               (t1 - t0) * 1e9 / (double)N, (double)N / (t1 - t0) / 1e6,
               h.n_blocks, wb_hive_live(&h));

        /* 4. iteration over the same hive */
        size_t n = 0;
        double t2 = now_s();
        for (int rep = 0; rep < BENCH_REPS; rep++) {
            n = 0;
            for (wb_hive_block *b = h.head; b; b = b->next)
                for (size_t s = 0; s < b->cap; s++)
                    if (!b->skip[s]) { g_sink += ((elem *)(b->elems + s * h.elem_size))->id; n++; }
        }
        double t3 = now_s();
        printf("hive    iterate     %8.3f ns/elem (%zu elems x10 passes)\n",
               (t3 - t2) * 1e9 / (double)(n * BENCH_REPS), n);
        wb_hive_clear(&h);
    }

    /* 5. the case that decides whether drop() scales: RANDOM drop order.
     * drop() must find the block from a bare pointer; the hint only helps when
     * drops reverse the emits. drop_at() skips the search entirely -- this is
     * why the {block, slot} handle exists. */
    {
        const long M = 300000;
        wb_hive h;
        if (wb_hive_init(&h, sizeof(elem), BENCH_BLOCK_CAP) != 0) return 1;
        void **v = (void **)malloc((size_t)M * sizeof(void *));
        if (!v) return 1;
        for (long i = 0; i < M; i++) v[i] = wb_hive_emit(&h);
        /* deterministic shuffle (xorshift) so the run is reproducible */
        unsigned long long r = 88172645463325252ull;
        for (long i = M - 1; i > 0; i--) {
            r ^= r << 13; r ^= r >> 7; r ^= r << 17;
            long j = (long)(r % (unsigned long long)(i + 1));
            void *t = v[i]; v[i] = v[j]; v[j] = t;
        }
        double t0 = now_s();
        for (long i = 0; i < M; i++) wb_hive_drop(&h, v[i]);
        double t1 = now_s();
        printf("hive    drop rand   %8.1f ns/op   (%zu blocks, pointer lookup, fixed 256)\n",
               (t1 - t0) * 1e9 / (double)M, h.n_blocks);

        free(v); wb_hive_clear(&h);
    }
    {
        const long M = 300000;
        wb_hive h;
        if (wb_hive_init_growing(&h, sizeof(elem), 256, 8192) != 0) return 1;
        void **v = (void **)malloc((size_t)M * sizeof(void *));
        if (!v) return 1;
        for (long i = 0; i < M; i++) v[i] = wb_hive_emit(&h);
        unsigned long long r2 = 88172645463325252ull;
        for (long i = M - 1; i > 0; i--) {
            r2 ^= r2 << 13; r2 ^= r2 >> 7; r2 ^= r2 << 17;
            long j = (long)(r2 % (unsigned long long)(i + 1));
            void *t = v[i]; v[i] = v[j]; v[j] = t;
        }
        double t0 = now_s();
        for (long i = 0; i < M; i++) wb_hive_drop(&h, v[i]);
        double t1 = now_s();
        printf("hive    drop rand   %8.1f ns/op   (%zu blocks, pointer lookup, growing)\n",
               (t1 - t0) * 1e9 / (double)M, h.n_blocks);
        free(v); wb_hive_clear(&h);
    }
    {
        const long M = 300000;
        wb_hive h;
        if (wb_hive_init(&h, sizeof(elem), BENCH_BLOCK_CAP) != 0) return 1;
        wb_hive_slot *v = (wb_hive_slot *)malloc((size_t)M * sizeof *v);
        if (!v) return 1;
        for (long i = 0; i < M; i++) {          /* record the handle at emit time */
            elem *e = (elem *)wb_hive_emit(&h);
            v[i].block = h.hint; v[i].slot = (size_t)((unsigned char *)e - h.hint->elems) / sizeof(elem);
        }
        double t0 = now_s();
        for (long i = 0; i < M; i++) wb_hive_drop_at(&h, v[i].block, v[i].slot);
        double t1 = now_s();
        printf("hive    drop_at     %8.1f ns/op   (handle, no lookup)\n",
               (t1 - t0) * 1e9 / (double)M);
        free(v); wb_hive_clear(&h);
    }

    /* 6. iteration with holes: the case a boolean skipfield is supposed to lose.
     * A boolean field branches once per slot, so at 50% erased the branch
     * mispredicts half the time (plflib's skipfield comparison). A jump-counting
     * field stores the distance to the next live slot instead, so a run of holes
     * is one addition. This measures which regime we are in. */
    {
        const long M = 1000000;
        wb_hive h;
        if (wb_hive_init(&h, sizeof(elem), BENCH_BLOCK_CAP) != 0) return 1;
        void **v = (void **)malloc((size_t)M * sizeof(void *));
        if (!v) return 1;
        for (long i = 0; i < M; i++) v[i] = wb_hive_emit(&h);

        unsigned long long r = 88172645463325252ull;
        for (long i = 0; i < M / 2; i++) {          /* erase half, at scattered positions */
            r ^= r << 13; r ^= r >> 7; r ^= r << 17;
            wb_hive_drop(&h, v[r % (unsigned long long)M]);
        }
        /* now walk it: 50% of slots are holes */
        size_t live = 0;
        double t0 = now_s();
        for (int rep = 0; rep < BENCH_REPS; rep++) {
            live = 0;
            for (wb_hive_block *b = h.head; b; b = b->next)
                for (size_t s2 = 0; s2 < b->cap; s2++) {
                    if (b->skip[s2]) continue;
                    g_sink += ((elem *)(b->elems + s2 * h.elem_size))->id;
                    live++;
                }
        }
        double t1 = now_s();
        printf("hive    iterate 50%%holes %5.2f ns/live elem  (%zu live of %ld)\n",
               (t1 - t0) * 1e9 / (double)(live * 10), live, M);
        free(v); wb_hive_clear(&h);
    }

    /* 7. block growth policy: fixed capacity vs doubling up to a ceiling
     * (std::hive's default shape). Same insert work, fewer blocks -- and the
     * block count is what the sorted drop index and the per-block calloc scale with. */
    {
        const long M = 5000000;
        struct { const char *name; size_t maxcap; } cfg[2] = { {"fixed 256", 0}, {"grow 256->8192", 8192} };
        for (int c = 0; c < 2; c++) {
            wb_hive h;
            if (wb_hive_init_growing(&h, sizeof(elem), 256, cfg[c].maxcap) != 0) return 1;
            double t0 = now_s();
            for (long i = 0; i < M; i++) {
                elem *e = (elem *)wb_hive_emit(&h);
                if (!e) return 1;
                e->id = (int)i;
            }
            double t1 = now_s();
            printf("hive    grow %-14s %6.2f ns/op  %6zu blocks  validate=%d\n",
                   cfg[c].name, (t1 - t0) * 1e9 / (double)M, h.n_blocks, wb_hive_validate(&h));
            wb_hive_clear(&h);
        }
    }

    return (int)(g_sink & 0);
}
