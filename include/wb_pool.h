/*
 * wb_pool.h -- worker pool over hive memory.
 *
 * A fixed-size pool of worker threads with a mutex-protected FIFO queue. The
 * design keeps the determinism discipline: jobs are independent, and the
 * deterministic parallel-for (wb_pool_map) gives every chunk its own slot, so
 * the caller reduces partials in slot order and the result is independent of
 * scheduling. No job ever writes a shared accumulator.
 *
 * pthreads (winpthreads on MinGW). C11, no other deps.
 */
#ifndef WB_POOL_H
#define WB_POOL_H

/* First capacity of the job queue (hive slots). It grows; this only sizes the first allocation, which is why it is a
 * named constant and not a 64 in the constructor. */
#define WB_POOL_JOBS_CAP 64u
/* How many times wb_pool_map re-attempts a failed enqueue when nothing is in flight. A failed allocation can be a
 * one-off; an unbounded retry would spin, and waiting for a worker to recycle a record would wait for a waker that
 * does not exist (no job is running). */
#define WB_POOL_ENQUEUE_RETRIES 1000

typedef void (*wb_pool_fn)(void *user);

/* A map chunk: [start,end) of [0,n), writing its partial into slot `slot`. */
typedef void (*wb_pool_map_fn)(int start, int end, int slot, void *user);

typedef struct wb_pool wb_pool;

wb_pool *wb_pool_new(int nthreads);
void     wb_pool_free(wb_pool *p);

/* Queue a job; returns 0 on success, -1 if the queue is closed/out of memory. */
int  wb_pool_submit(wb_pool *p, wb_pool_fn fn, void *user);
/* Block until every submitted job has finished. */
void wb_pool_wait(wb_pool *p);
int  wb_pool_nthreads(const wb_pool *p);

/* Deterministic parallel-for: [0,n) split into nslots contiguous chunks; chunk
 * i runs on the pool and reports through slot i. The caller reduces the nslots
 * partials, so the total is order-independent. */
/* Partition [0,n) into nslots chunks and run them. Returns 0 when every chunk ran. Returns -1 when the map could not
 * complete: the pool is shutting down, or an allocation failed and no job was in flight to recycle a record (retried
 * WB_POOL_ENQUEUE_RETRIES times). A caller that must distinguish "ran everything" from "stopped early" checks this;
 * a -1 never means "some chunks were silently dropped and we called it success". */
int  wb_pool_map(wb_pool *p, wb_pool_map_fn fn, int n, int nslots, void *user);

#endif /* WB_POOL_H */
