/*
 * wb_hive_model_test.c -- THE HIVE, checked against a model that cannot be wrong.
 *
 * Every other gate asserts what a hand-written case expects. Those cases come from the
 * same head that wrote the implementation, so they agree about what "correct" means even
 * when both are wrong. This gate keeps a trivially-correct model (a flat array of records)
 * beside the hive and replays a deterministic pseudo-random operation stream against both:
 * emit, drop by pointer, drop by slot, deliberate double-drops, and handle probes.
 *
 * After every operation it asks the hive's own validator and the model the same question,
 * and every sixteenth operation it compares the live sets through foreach(). Nothing here
 * knows how the hive allocates blocks or recycles slots -- that is the point.
 *
 * The generation counter gets its own case: a slot that is dropped and then reused must
 * reject the handle that pointed at the previous tenant. That aliasing bug is invisible to
 * a use-after-free hunt because the memory is legitimately live again.
 */
#include "wb_hive.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { if (cond) g_pass++; else { g_fail++; \
    printf("FAIL: %s (line %d)\n", (msg), __LINE__); } } while (0)

/* 16 bytes: large enough that the id at offset 0 is a real field and small enough that the
 * block capacities below exercise several blocks. */
typedef struct { int id; int tag; double pad; } payload;

typedef struct {
    payload       *addr;
    wb_hive_handle hh;
    int            id;
    int            live;
    int            visited;
    int            tombstone;   /* dropped, and its address may be handed out again */
} entry;

typedef struct {
    entry  *e;
    size_t  n, cap, live;
    int     next_id;
} model;

static void model_reserve(model *m, size_t need)
{
    if (need <= m->cap) return;
    size_t cap = m->cap ? m->cap * 2 : 16;
    while (cap < need) cap *= 2;
    entry *e = (entry *)realloc(m->e, cap * sizeof *e);
    if (!e) { printf("FAIL: model out of memory (line %d)\n", __LINE__); exit(1); }
    m->e = e;
    m->cap = cap;
}

static size_t model_new(model *m, payload *addr)
{
    model_reserve(m, m->n + 1);
    size_t i = m->n++;
    memset(&m->e[i], 0, sizeof m->e[i]);
    m->e[i].addr = addr;
    m->e[i].id = m->next_id++;
    m->e[i].live = 1;
    m->live++;
    return i;
}

/* An address can appear twice: once as a tombstone, once as the live tenant that reused the
 * slot. The live record is the answer -- returning the tombstone makes a correct visit look
 * like a visit to a dead slot. */
static size_t model_find(const model *m, const void *addr)
{
    size_t dead = (size_t)-1;
    for (size_t i = 0; i < m->n; i++) {
        if (m->e[i].addr != addr) continue;
        if (m->e[i].live) return i;
        if (dead == (size_t)-1) dead = i;
    }
    return dead;
}

static void model_kill(model *m, size_t i)
{
    if (i < m->n && m->e[i].live) { m->e[i].live = 0; m->live--; }
}

static size_t model_pick_live(const model *m, uint64_t r)
{
    size_t want = (size_t)(r % (m->live ? m->live : 1)), seen = 0;
    for (size_t i = 0; i < m->n; i++)
        if (m->e[i].live && seen++ == want) return i;
    for (size_t i = 0; i < m->n; i++)
        if (m->e[i].live) return i;
    return (size_t)-1;
}

/* ---- iteration as a set comparison ---------------------------------------- */

typedef struct { model *m; int unknown, wrong_id; } visit_ctx;

static int visit(void *elem, void *user)
{
    visit_ctx *c = (visit_ctx *)user;
    size_t i = model_find(c->m, elem);
    if (i == (size_t)-1 || !c->m->e[i].live) { c->unknown++; return 0; }
    if (((payload *)elem)->id != c->m->e[i].id) c->wrong_id++;
    c->m->e[i].visited++;
    return 0;
}

/* 1 when foreach visited exactly the live set, once each, with the ids the model gave. */
static int iteration_matches(wb_hive *h, model *m)
{
    for (size_t i = 0; i < m->n; i++) m->e[i].visited = 0;
    visit_ctx c;
    c.m = m; c.unknown = 0; c.wrong_id = 0;
    size_t seen = wb_hive_foreach(h, visit, &c);
    if (seen != m->live || c.unknown || c.wrong_id) return 0;
    for (size_t i = 0; i < m->n; i++)
        if (m->e[i].live && m->e[i].visited != 1) return 0;
    return 1;
}

/* ---- clear_with: one destructor call per live element --------------------- */

static int g_dtors = 0;
static void count_dtor(void *elem)
{
    (void)elem;
    g_dtors++;
}

/* ---- one configuration, one op stream ------------------------------------- */

static void run_config(int kind, uint64_t seed, int ops)
{
    const char *name = kind == 0 ? "fixed blocks" : kind == 1 ? "geometric growth" : "handles";
    wb_hive h;
    memset(&h, 0, sizeof h);

    int rc = kind == 0 ? wb_hive_init(&h, sizeof(payload), 8)
           : kind == 1 ? wb_hive_init_growing(&h, sizeof(payload), 4, 64)
                       : wb_hive_init_handles(&h, sizeof(payload), 2, 32);
    if (rc != 0) { printf("FAIL: init for %s\n", name); g_fail++; return; }

    model m;
    memset(&m, 0, sizeof m);

    uint64_t r = seed;
    for (int step = 0; step < ops; step++) {
        r = r * 6364136223846793005ULL + 1442695040888963407ULL;
        unsigned pick = (unsigned)((r >> 33) % 100u);

        if (m.live == 0 || (m.live < 96 && pick < 58)) {
            /* ---- emit ---- */
            payload *e = (payload *)wb_hive_emit(&h);
            if (!e) { CHECK(0, "emit returned NULL below the model's own bound"); break; }
            size_t i = model_new(&m, e);
            e->id = m.e[i].id;
            e->tag = (int)i;
            e->pad = 0.0;

            if (kind == 2) {
                m.e[i].hh = wb_hive_handle_of(&h, e);
                CHECK(m.e[i].hh.block != NULL, "handle_of a live element");
                CHECK(wb_hive_handle_get(&h, m.e[i].hh) == (void *)e,
                      "handle_get returns the element it was taken from");
                /* A reused slot must reject the previous tenant's handle: same address,
                 * different generation. */
                for (size_t k = 0; k < m.n; k++) {
                    if (k != i && m.e[k].tombstone && m.e[k].addr == e) {
                        CHECK(wb_hive_handle_get(&h, m.e[k].hh) == NULL,
                              "a reused slot refuses the previous tenant's handle");
                        CHECK(wb_hive_handle_drop(&h, m.e[k].hh) == -1,
                              "a reused slot refuses the previous tenant's handle on drop");
                        m.e[k].tombstone = 0;
                    }
                }
            }
        } else if (pick < 86) {
            /* ---- drop by pointer ---- */
            size_t i = model_pick_live(&m, r >> 20);
            if (i == (size_t)-1) continue;
            payload *e = m.e[i].addr;
            wb_hive_drop(&h, e);
            model_kill(&m, i);
            m.e[i].tombstone = 1;
            if (kind == 2) {
                CHECK(wb_hive_handle_get(&h, m.e[i].hh) == NULL,
                      "a dropped slot's handle no longer resolves");
                CHECK(wb_hive_handle_drop(&h, m.e[i].hh) == -1,
                      "handle_drop refuses an already-dropped slot");
            }
        } else if (pick < 93) {
            /* ---- drop by slot, the O(1) path ---- */
            size_t i = model_pick_live(&m, r >> 21);
            if (i == (size_t)-1) continue;
            if (kind == 2) {
                wb_hive_handle hh = m.e[i].hh;
                wb_hive_drop_at(&h, hh.block, hh.slot);
            } else {
                wb_hive_drop(&h, m.e[i].addr);
            }
            model_kill(&m, i);
            m.e[i].tombstone = 1;
        } else if (pick < 98) {
            /* ---- deliberate double drop: must be inert ---- */
            size_t i = model_pick_live(&m, r >> 22);
            if (i == (size_t)-1) continue;
            size_t live_before = wb_hive_live(&h);
            wb_hive_drop(&h, m.e[i].addr);          /* first: real */
            model_kill(&m, i);
            m.e[i].tombstone = 1;
            wb_hive_drop(&h, m.e[i].addr);          /* second: no-op */
            CHECK(wb_hive_live(&h) == live_before - 1,
                  "a second drop of the same element does not decrement live twice");
        } else {
            /* ---- iterate an arbitrary moment ---- */
            CHECK(iteration_matches(&h, &m), "iteration visits the live set exactly once");
        }

        /* Same three questions after every operation. */
        CHECK(wb_hive_validate(&h) == 0, "the hive's own validator finds no defect");
        CHECK(wb_hive_live(&h) == m.live, "live count agrees with the model");
        CHECK(wb_hive_capacity(&h) >= m.live, "capacity covers the live set");
        CHECK((wb_hive_empty(&h) != 0) == (m.live == 0), "empty() agrees with the model");

        if ((step & 15) == 0)
            CHECK(iteration_matches(&h, &m), "periodic iteration matches the live set");
    }

    CHECK(iteration_matches(&h, &m), "final iteration matches the live set");

    g_dtors = 0;
    wb_hive_clear_with(&h, count_dtor);
    CHECK(g_dtors == (int)m.live, "clear_with calls the destructor once per live element");
    CHECK(wb_hive_live(&h) == 0, "clear_with leaves nothing live");
    CHECK(wb_hive_validate(&h) == 0, "the hive validates after clear_with");

    free(m.e);
    printf("  %-18s %d ops, %zu elements seen\n", name, ops, m.n);
}

int main(void)
{
    /* Fixed seeds: a failure is reproducible from the printed configuration alone. */
    run_config(0, 0x5eed0001ULL, 500);
    run_config(1, 0x5eed0002ULL, 500);
    run_config(2, 0x5eed0003ULL, 400);

        /* ---- lifetime edges the op streams will not produce on their own ---- */
    {
        wb_hive lh;
        wb_hive_init_handles(&lh, 32, 4, 64);

        void *a = wb_hive_emit(&lh);
        wb_hive_handle ha = wb_hive_handle_of(&lh, a);
        CHECK(ha.block != NULL, "handle_of returns a handle for a live element");
        CHECK(wb_hive_handle_drop(&lh, ha) == 0, "the first handle_drop releases the element");
        CHECK(wb_hive_handle_drop(&lh, ha) == -1, "a second handle_drop on the same handle is stale, not a double free");
        CHECK(wb_hive_validate(&lh) == 0 && wb_hive_live(&lh) == 0, "the double drop left the freelist consistent");

        void *b = wb_hive_emit(&lh);
        wb_hive_handle hb = wb_hive_handle_of(&lh, b);
        CHECK(b == a, "the dropped slot is the one that comes back");
        CHECK(hb.gen != ha.gen, "and it comes back with a different generation, so old handles stay stale");
        CHECK(wb_hive_handle_get(&lh, ha) == NULL, "the old handle reads as stale, not as the new tenant");

        int foreign = 0;
        wb_hive_handle bogus = wb_hive_handle_of(&lh, &foreign);
        CHECK(bogus.block == NULL, "handle_of on a pointer the hive never emitted returns {NULL,0,0}");

        wb_hive_drop_at(&lh, hb.block, hb.slot);
        size_t after = wb_hive_live(&lh);
        wb_hive_drop_at(&lh, hb.block, hb.slot);
        CHECK(wb_hive_live(&lh) == after && wb_hive_validate(&lh) == 0,
              "a double drop_at is inert: live is unchanged and the hive still validates");

        /* a handle from before clear() must not survive it, whatever malloc does with the addresses */
        void *c = wb_hive_emit(&lh);
        wb_hive_handle hc = wb_hive_handle_of(&lh, c);
        wb_hive_clear(&lh);
        CHECK(wb_hive_live(&lh) == 0, "clear empties the hive");
        CHECK(wb_hive_handle_get(&lh, hc) == NULL, "a handle taken before clear reads as stale afterwards");
        CHECK(wb_hive_validate(&lh) == 0, "and the hive validates after clear");
        wb_hive_clear(&lh);   /* clear twice: still consistent */
        CHECK(wb_hive_validate(&lh) == 0, "a second clear is inert");
    }

    printf("%d checks, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
