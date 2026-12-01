/*
 * spatial_hash.c -- the reason stable addresses matter, in one file.
 *
 * A grid of buckets holds raw entity pointers. Entities are created and destroyed
 * constantly. With malloc/free or vector+swap-erase, every bucket would have to be
 * repaired on every move and every erase. With the hive, a bucket entry is a plain
 * entity* that stays correct until the drop, so the only work per frame is what the
 * game actually cares about: which neighbours are in range.
 *
 * Demonstrates, in order:
 *   1. entities emitted into a hive, addressed by stable pointers
 *   2. buckets that hold those pointers across churn (the stability contract)
 *   3. erase-during-sweep with drop_at, and the recombination of bucket lists
 *   4. a neighbour query that is a hash lookup, not a scan
 *
 * Build and run: make examples && ./build/spatial_hash
 */
#include "wb_hive.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GRID 32                       /* 32 x 32 cells */

/* What the example is made of. Named because the hash's bucket count, the entity block size and the entity count are
 * the three numbers that decide whether this example stresses collisions -- they were literals at four sites. */
enum {
    MAP_INITIAL_BUCKETS = 4,
    ENTITY_BLOCK_CAP    = 512,
    ENTITY_COUNT        = 4000
};

#define CELL 6.0f                     /* world units per cell */

typedef struct {
    int   id;
    float x, y;
    int   alive;
} entity;

typedef struct {                      /* one bucket: a small hive of pointers */
    entity **items;
    size_t   n, cap;
} bucket;

static bucket grid[GRID][GRID];

static int cell_of(float v) {
    int c = (int)(v / CELL);
    return c < 0 ? 0 : (c >= GRID ? GRID - 1 : c);
}

static int bucket_push(bucket *b, entity *e) {
    if (b->n == b->cap) {
        size_t nc = b->cap ? b->cap * 2u : (size_t)MAP_INITIAL_BUCKETS;
        entity **nv = (entity **)realloc(b->items, nc * sizeof(*nv));
        if (!nv) return -1;
        b->items = nv; b->cap = nc;
    }
    b->items[b->n++] = e;
    return 0;
}

static int bucket_remove(bucket *b, entity *e) {
    for (size_t i = 0; i < b->n; i++) {
        if (b->items[i] != e) continue;
        b->items[i] = b->items[--b->n];      /* order does not matter for buckets */
        return 0;
    }
    return -1;                               /* the pointer was not in this bucket */
}

/* 4. neighbour query: only cells that can be in range are touched */
static int count_within(const wb_hive *h, float x, float y, float radius) {
    int cx = cell_of(x), cy = cell_of(y);
    int span = (int)(radius / CELL) + 1;
    int found = 0;
    (void)h;
    for (int gy = cy - span; gy <= cy + span; gy++) {
        if (gy < 0 || gy >= GRID) continue;
        for (int gx = cx - span; gx <= cx + span; gx++) {
            if (gx < 0 || gx >= GRID) continue;
            bucket *b = &grid[gy][gx];
            for (size_t i = 0; i < b->n; i++) {
                entity *e = b->items[i];
                float dx = e->x - x, dy = e->y - y;
                if (dx * dx + dy * dy <= radius * radius) found++;
            }
        }
    }
    return found;
}

int main(void) {
    wb_hive ents;
    if (wb_hive_init(&ents, sizeof(entity), ENTITY_BLOCK_CAP) != 0) return 1;

    /* 1 + 2: emit 4000 entities, and let the buckets keep bare pointers to them */
    const int N = ENTITY_COUNT;
    entity *all[ENTITY_COUNT];
    unsigned long long r = 0x2545F4914F6CDD1Dull;
    for (int i = 0; i < N; i++) {
        entity *e = (entity *)wb_hive_emit(&ents);
        if (!e) return 1;
        r ^= r << 13; r ^= r >> 7; r ^= r << 17;
        e->id = i;
        e->x = (float)(r % (GRID * (int)CELL));
        e->y = (float)((r >> 20) % (GRID * (int)CELL));
        e->alive = 1;
        all[i] = e;
        if (bucket_push(&grid[cell_of(e->y)][cell_of(e->x)], e) != 0) return 1;
    }

    /* churn: kill 1 in 3, and prove every surviving pointer is still itself --
     * this is the assertion that would fail with vector+swap-erase */
    for (int i = 0; i < N; i += 3) {
        all[i]->alive = 0;
        if (bucket_remove(&grid[cell_of(all[i]->y)][cell_of(all[i]->x)], all[i]) != 0) return 1;
        wb_hive_drop(&ents, all[i]);
    }
    int ok = 1;
    for (int i = 0; i < N; i++) {
        if (i % 3 == 0) continue;
        if (all[i]->id != i) ok = 0;                  /* address still means the same entity */
    }
    printf("surviving pointers still identify their entity: %s\n", ok ? "yes" : "NO");

    /* spawn a few hundred more afterwards: recycled slots must not disturb the rest */
    for (int i = 0; i < 500; i++) {
        entity *e = (entity *)wb_hive_emit(&ents);
        if (!e) return 1;
        e->id = N + i; e->x = 10.0f; e->y = 10.0f; e->alive = 1;
        if (bucket_push(&grid[cell_of(e->y)][cell_of(e->x)], e) != 0) return 1;
    }
    ok = 1;
    for (int i = 0; i < N; i++) {
        if (i % 3 == 0) continue;
        if (all[i]->id != i) ok = 0;
    }
    printf("after reusing %d recycled slots: %s\n", 500, ok ? "still yes" : "NO");

    /* 4: neighbourhood queries */
    printf("entities within 12 units of (10,10): %d\n", count_within(&ents, 10.0f, 10.0f, 12.0f));
    printf("entities within 12 units of (96,96): %d\n", count_within(&ents, 96.0f, 96.0f, 12.0f));

    /* the hive's own invariants, after all that */
    printf("hive validate: %d (0 = consistent), live=%zu\n", wb_hive_validate(&ents), wb_hive_live(&ents));

    for (int y = 0; y < GRID; y++)
        for (int x = 0; x < GRID; x++) free(grid[y][x].items);
    wb_hive_clear(&ents);
    return ok ? 0 : 2;
}
