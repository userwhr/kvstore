#ifndef __THREAD_POOL_H__
#define __THREAD_POOL_H__

/* 固定大小 fork-join 线程池：按 worker 静态分片，热路径零分配 */

#include <stdint.h>

typedef struct tp_pool tp_pool_t;

/* wid 取值范围 0..nthreads-1；其中 0 永远在调用 tp_run 的主线程里执行 */
typedef void (*tp_task_fn)(void *ctx, int wid);

/* 初始化进程内唯一实例；重复调用返回同一个池，nworkers 只生效一次。
 * nworkers 为后台线程数（不含调用者），返回 NULL 表示创建失败。 */
tp_pool_t *tp_init(int nworkers);

/* 后台 worker 数量（不含调用者）；未初始化返回 0。 */
int tp_workers(void);

/* 在单例上跑一轮并行任务：主线程跑 worker 0，全部完成后返回。 */
int tp_run(tp_task_fn fn, void *ctx);

#endif /* __THREAD_POOL_H__ */
