/*
 * wb_tagheap_model_test.c -- the tag heap against a model of what it promises.
 *
 * The tag heap has no free(ptr): a block keeps owning its bytes until reset_tag frees the
 * tag. That makes the one invariant that matters checkable without knowing anything about
 * blocks: two live allocations must never share a byte, and used()/peak() must equal what
 * the caller actually asked for.
 *
 * A 256-byte block with 40-byte requests forces a block switch every few allocations, which
 * is the path a hand-written 128+128 case never reaches. Driving it with a deterministic op
 * stream (alloc with aligned sizes, reset_tag, set_budget) turned up a defect on the first
 * run: a full block was marked free while it still owned live bytes, so block_new() handed
 * the same registry record straight back and every allocation after the first returned the
 * same address.
 */
#include "wb_tagheap.h"
#include "wb_hive.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { if (cond) g_pass++; else { g_fail++; \
    printf("FAIL: %s (line %d)\n", (msg), __LINE__); } } while (0)

#define TAG_COUNT 4
#define MAX_LIVE  40

typedef struct { unsigned char *p; size_t len; uint32_t tag; int live; } rec;

typedef struct {
    rec     r[MAX_LIVE];
    size_t  n;
    size_t  used[TAG_COUNT], peak[TAG_COUNT];
} model;

static void model_reset_tag(model *m, uint32_t tag)
{
    for (size_t i = 0; i < m->n; i++)
        if (m->r[i].live && m->r[i].tag == tag) m->r[i].live = 0;
    m->used[tag] = 0;
}

static int overlaps(const model *m, const unsigned char *p, size_t len, const void *ignore)
{
    for (size_t i = 0; i < m->n; i++) {
        const rec *r = &m->r[i];
        if (!r->live || r->p == ignore) continue;
        if (p < r->p + r->len && r->p < p + len) return 1;
    }
    return 0;
}

/* ---- per-thread heaps: accounting is private, the bytes are not ----
 * Each worker records its own results in its own slot; nothing shared is incremented, because a
 * shared counter inside a callback is a read-modify-write race (that mistake has already made a
 * correct partition look wrong in this suite). */
enum { NTH = 4, PER_THREAD = 150, TH_SIZE = 48, TH_TAG = 20 };

typedef struct { wb_tagheap *heap; unsigned char *first; size_t expect; int ok; } tinfo;
static tinfo g_ti[NTH];

static void *th_worker(void *arg)
{
    int i = (int)(intptr_t)arg;
    wb_tagheap *hp = wb_tagheap_thread();
    g_ti[i].heap = hp;
    if (!hp) { g_ti[i].ok = 0; return NULL; }

    size_t expect = 0;
    int ok = 1;
    for (int k = 0; k < PER_THREAD; k++) {
        unsigned char *p = (unsigned char *)wb_tagheap_thread_alloc(TH_TAG, TH_SIZE, 16);
        if (!p) { ok = 0; break; }
        memset(p, (unsigned char)(0x40 + i), TH_SIZE);
        if (k == 0) g_ti[i].first = p;
        expect += TH_SIZE;
    }
    g_ti[i].expect = expect;
    g_ti[i].ok = ok && wb_tagheap_used(hp, TH_TAG) == expect;
    return NULL;
}

int main(void)
{
    wb_tagheap h;
    if (wb_tagheap_init(&h, 256) != 0) { printf("FAIL: init\n"); return 1; }

    model m;
    memset(&m, 0, sizeof m);

    uint64_t r = 0x7a9f0001ULL;
    const size_t aligns[7] = { 1, 2, 4, 8, 16, 32, 64 };

    for (int step = 0; step < 900; step++) {
        r = r * 6364136223846793005ULL + 1442695040888963407ULL;
        unsigned pick = (unsigned)((r >> 33) % 100u);
        uint32_t tag = (uint32_t)((r >> 17) % TAG_COUNT);

        if (pick < 10) {
            /* ---- reset a tag: every byte it owns dies at once ---- */
            wb_tagheap_reset_tag(&h, tag);
            model_reset_tag(&m, tag);
            CHECK(wb_tagheap_used(&h, tag) == 0, "reset_tag zeroes the tag's used bytes");
        } else if (pick < 16) {
            /* ---- budget: 0 means unlimited, and the flag is sticky ---- */
            size_t budget = (r >> 40) % 500u;
            wb_tagheap_set_budget(&h, tag, budget);
            if (budget == 0)
                CHECK(wb_tagheap_alloc(&h, tag, 16, 8) != NULL,
                      "a zero budget means unlimited");
        } else {
            size_t align = aligns[(r >> 29) % 7u];
            size_t len   = 1 + (size_t)((r >> 11) % 40u);
            size_t before = m.used[tag];
            unsigned char *p = (unsigned char *)wb_tagheap_alloc(&h, tag, len, align);

            if (!p) {
                /* The only legal reason to fail with a 256-byte block and 40-byte requests
                 * is the budget, so prove the budget is what refused it. */
                size_t budget = 0;
                for (int i = 0; i < h.ntags; i++)
                    if (h.tags[i].tag == tag) budget = h.tags[i].budget;
                CHECK(budget != 0 && before + len > budget,
                      "an allocation fails only when it would cross the tag's budget");
                CHECK(wb_tagheap_over(&h, tag) != 0, "the refusal sets the over-budget flag");
                CHECK(wb_tagheap_used(&h, tag) == before,
                      "a refused allocation does not move used()");
                continue;
            }

            /* ---- alignment ---- */
            CHECK(((uintptr_t)p & (align - 1)) == 0, "the returned pointer honours its alignment");

            /* ---- the invariant: live allocations never share a byte ---- */
            CHECK(!overlaps(&m, p, len, NULL), "a live allocation never overlaps another live one");

            /* ---- accounting is what the caller asked for, not what it cost ---- */
            m.used[tag] += len;
            if (m.used[tag] > m.peak[tag]) m.peak[tag] = m.used[tag];
            CHECK(wb_tagheap_used(&h, tag) == m.used[tag], "used() equals the requested bytes");
            CHECK(wb_tagheap_peak(&h, tag) == m.peak[tag], "peak() equals the high-water mark");

            if (m.n < MAX_LIVE) {
                m.r[m.n].p = p; m.r[m.n].len = len; m.r[m.n].tag = tag; m.r[m.n].live = 1;
                m.n++;
            } else {
                /* forget the oldest record rather than overflow the model; the overlap
                 * check above only needs the live ones it still tracks */
                for (size_t i = 0; i < m.n; i++) if (!m.r[i].live) { m.r[i].p = p; m.r[i].len = len; m.r[i].tag = tag; m.r[i].live = 1; break; }
            }
        }

        /* the block registry is hive memory: every allocation must leave it consistent,
         * including the address index handle_get depends on (validate code -6) */
        CHECK(wb_hive_validate(&h.blocks) == 0, "the block registry validates after every operation");
    }

    /* ---- a tag reset returns the bytes, keeps the peak, and keeps working ---- */
    wb_tagheap_reset_tag(&h, 0);
    CHECK(wb_tagheap_used(&h, 0) == 0, "reset_tag zeroes used()");
    CHECK(wb_tagheap_peak(&h, 0) >= 1, "reset_tag keeps the peak high-water mark");
    void *again = wb_tagheap_alloc(&h, 0, 32, 64);
    CHECK(again != NULL, "the tag works again after a reset");
    CHECK(((uintptr_t)again & 63) == 0, "alignment still holds after a reset");

    /* ---- zero-byte is refused; a request larger than the block cap is served ---- */
    CHECK(wb_tagheap_alloc(&h, 1, 0, 8) == NULL, "a zero-byte allocation is refused");
    {
        wb_tagheap bh;
        CHECK(wb_tagheap_init(&bh, 64) == 0, "oversize heap init (64-byte default block)");
        unsigned char *big = (unsigned char *)wb_tagheap_alloc(&bh, 1, 100000, 8);
        CHECK(big != NULL, "a request far larger than the block cap is served, not refused");
        if (big) {
            CHECK(((uintptr_t)big & 7u) == 0, "the oversized allocation is aligned");
            CHECK(wb_tagheap_used(&bh, 1) == 100000, "it is accounted at its full size");
            big[0] = 0x11; big[50000] = 0x22; big[99999] = 0x33;
            CHECK(big[0] == 0x11 && big[50000] == 0x22 && big[99999] == 0x33,
                  "the oversized allocation is writable end to end");
        }
        wb_tagheap_free(&bh);
    }

    /* ---- over-budget is an epoch flag: a reset starts clean ---- */
    {
        wb_tagheap o;
        CHECK(wb_tagheap_init(&o, 128) == 0, "epoch heap init");
        wb_tagheap_set_budget(&o, 5, 100);
        CHECK(wb_tagheap_alloc(&o, 5, 80, 8) != NULL, "a fitting allocation succeeds under budget");
        CHECK(wb_tagheap_alloc(&o, 5, 80, 8) == NULL, "the allocation that would cross the budget is refused");
        CHECK(wb_tagheap_over(&o, 5) == 1, "the refusal sets over");
        wb_tagheap_reset_tag(&o, 5);
        CHECK(wb_tagheap_over(&o, 5) == 0, "reset clears over: the next frame is not condemned");
        CHECK(wb_tagheap_used(&o, 5) == 0, "reset zeroes used");
        CHECK(wb_tagheap_alloc(&o, 5, 80, 8) != NULL, "the tag allocates in the new epoch");
        wb_tagheap_free(&o);
    }

    /* ---- per-thread heaps: private accounting, shared bytes ---- */
    {
        pthread_t th[NTH];
        for (int i = 0; i < NTH; i++) pthread_create(&th[i], NULL, th_worker, (void *)(intptr_t)i);
        for (int i = 0; i < NTH; i++) pthread_join(th[i], NULL);

        int own = 1, distinct = 1, readable = 1;
        for (int i = 0; i < NTH; i++) {
            if (!g_ti[i].ok) own = 0;
            if (!g_ti[i].heap || (i && g_ti[i].heap == g_ti[0].heap)) distinct = 0;
            /* the bytes written by a worker are ordinary process memory: readable here */
            if (!g_ti[i].first) { readable = 0; continue; }
            for (int b = 0; b < TH_SIZE; b++)
                if (g_ti[i].first[b] != (unsigned char)(0x40 + i)) readable = 0;
        }
        CHECK(own, "each thread's used() equals the bytes it asked for on its own heap");
        CHECK(distinct, "the workers' heaps are distinct instances");
        CHECK(readable, "bytes a worker wrote are intact and readable after it exits");

        /* the main thread's heap never saw any of it */
        CHECK(wb_tagheap_thread() != NULL, "the main thread still has its own heap");
        CHECK(wb_tagheap_used(wb_tagheap_thread(), TH_TAG) == 0,
              "a worker's 7200 bytes are invisible in the main thread's accounting");

        /* resetting a tag on this thread does not touch a worker's heap */
        wb_tagheap_thread_reset(TH_TAG);
        int untouched = 1;
        for (int i = 0; i < NTH; i++)
            if (!g_ti[i].heap || wb_tagheap_used(g_ti[i].heap, TH_TAG) != g_ti[i].expect) untouched = 0;
        CHECK(untouched, "thread_reset() only clears the calling thread's heap");
    }

    wb_tagheap_free(&h);
    printf("%d checks, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
