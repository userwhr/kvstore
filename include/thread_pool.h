#ifndef __THREAD_POOL_H__
#define __THREAD_POOL_H__

/*
 * 固定大小的 fork-join 线程池（非通用任务队列）。
 *
 * 设计目标（对应 Redis 6 的 io-threads 模型）：
 *   - 任务按 worker 下标静态分片（stride 方式），每次派发不分配任何内存；
 *   - 主线程自己也是 worker 0，与后台 worker 一起干活，最后等待全部完成；
 *   - 空闲时 worker 先短暂自旋，再睡眠在条件变量上，兼顾延迟与空转占用。
 *
 * 用法：
 *   tp_pool_t *p = tp_create(3);        // 3 个后台线程
 *   tp_run(p, task_fn, ctx);            // task_fn(ctx, 0..3) 全部返回后 tp_run 返回
 *   tp_destroy(p);
 */

#include <stdint.h>

typedef struct tp_pool tp_pool_t;

/* wid 取值范围 0..nthreads-1；其中 0 永远在调用 tp_run 的主线程里执行 */
typedef void (*tp_task_fn)(void *ctx, int wid);

/* nworkers：后台线程数（不含调用者）。返回 NULL 表示创建失败。 */
tp_pool_t *tp_create(int nworkers);

/* 销毁线程池并 join 所有 worker（需保证没有并发 tp_run）。 */
void tp_destroy(tp_pool_t *pool);

/* 后台 worker 数量（不含调用者）。 */
int tp_worker_count(const tp_pool_t *pool);

/*
 * 执行一轮并行任务：调用者执行 fn(ctx, 0)，后台 worker 执行 fn(ctx, 1..n)，
 * 全部完成后返回 0。返回后可以安全修改/释放 ctx 指向的数据。
 */
int tp_run(tp_pool_t *pool, tp_task_fn fn, void *ctx);

#endif /* __THREAD_POOL_H__ */
