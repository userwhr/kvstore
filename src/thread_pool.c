/*
 * ============================================================================
 * 固定大小 fork-join 线程池
 *
 * 与通用线程池（每个任务 malloc + 全局队列 + 互斥锁）不同，这里针对 IO
 * 线程的用法做了三点取舍：
 *   1. 每次 tp_run 的"任务"是由调用者按 worker 下标静态分片的，worker 之间
 *      不抢队列，因此热路径上零分配、零全局锁竞争；
 *   2. 完成同步用 atomic pending + 条件变量，主线程先自旋等待（避免每次
 *      epoll 轮次都付一次 futex 唤醒），自旋超时才睡眠；
 *   3. 线程数固定，启动时创建，运行期不再 pthread_create。
 * ============================================================================
 */
#include "thread_pool.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 自旋轮数：约几十微秒。超过后转入条件变量睡眠，避免空闲时白烧 CPU。 */
#define TP_SPIN_LIMIT 20000

#if defined(__x86_64__) || defined(__i386__)
static inline void tp_cpu_relax(void) { __builtin_ia32_pause(); }
#elif defined(__aarch64__)
static inline void tp_cpu_relax(void) { __asm__ __volatile__("yield"); }
#else
static inline void tp_cpu_relax(void) { sched_yield(); }
#endif

typedef struct {
  tp_pool_t *pool;
  int wid; /* 1..nworkers */
} tp_worker_arg_t;

struct tp_pool {
  int nworkers;
  pthread_t *tids;
  tp_worker_arg_t *args;

  pthread_mutex_t mu;
  pthread_cond_t cv_work;
  pthread_cond_t cv_done;

  _Atomic uint64_t gen;     /* 每轮 +1，发布 fn/ctx */
  _Atomic int pending;      /* 本轮尚未完成的 worker 数 */
  _Atomic int shutdown;

  /* 以下两项在 gen 发布前写入，worker 观察到新 gen 后读取 */
  tp_task_fn fn;
  void *ctx;
};

static void *tp_worker_main(void *arg) {
  tp_worker_arg_t *wa = (tp_worker_arg_t *)arg;
  tp_pool_t *p = wa->pool;
  uint64_t seen = 0;

  for (;;) {
    uint64_t gen = atomic_load_explicit(&p->gen, memory_order_acquire);
    int spins = 0;

    while (gen == seen) {
      if (atomic_load_explicit(&p->shutdown, memory_order_relaxed))
        return NULL;

      if (++spins < TP_SPIN_LIMIT) {
        tp_cpu_relax();
        gen = atomic_load_explicit(&p->gen, memory_order_acquire);
        continue;
      }

      /* 自旋超时：睡到下一轮派发（或销毁）。 */
      pthread_mutex_lock(&p->mu);
      while (atomic_load(&p->gen) == seen && !atomic_load(&p->shutdown))
        pthread_cond_wait(&p->cv_work, &p->mu);
      gen = atomic_load(&p->gen);
      int stop = atomic_load(&p->shutdown);
      pthread_mutex_unlock(&p->mu);
      if (stop)
        return NULL;
      break;
    }

    if (gen == seen)
      continue;
    seen = gen;

    tp_task_fn fn = p->fn;
    void *ctx = p->ctx;
    if (fn)
      fn(ctx, wa->wid);

    if (atomic_fetch_sub_explicit(&p->pending, 1, memory_order_acq_rel) == 1) {
      pthread_mutex_lock(&p->mu);
      pthread_cond_broadcast(&p->cv_done);
      pthread_mutex_unlock(&p->mu);
    }
  }
}

tp_pool_t *tp_create(int nworkers) {
  if (nworkers < 0)
    return NULL;

  tp_pool_t *p = (tp_pool_t *)calloc(1, sizeof(*p));
  if (!p)
    return NULL;

  p->nworkers = nworkers;
  atomic_init(&p->gen, 0);
  atomic_init(&p->pending, 0);
  atomic_init(&p->shutdown, 0);

  if (pthread_mutex_init(&p->mu, NULL) != 0) {
    free(p);
    return NULL;
  }
  if (pthread_cond_init(&p->cv_work, NULL) != 0) {
    pthread_mutex_destroy(&p->mu);
    free(p);
    return NULL;
  }
  if (pthread_cond_init(&p->cv_done, NULL) != 0) {
    pthread_cond_destroy(&p->cv_work);
    pthread_mutex_destroy(&p->mu);
    free(p);
    return NULL;
  }

  if (nworkers == 0)
    return p;

  p->tids = (pthread_t *)calloc((size_t)nworkers, sizeof(pthread_t));
  p->args = (tp_worker_arg_t *)calloc((size_t)nworkers, sizeof(tp_worker_arg_t));
  if (!p->tids || !p->args) {
    free(p->tids);
    free(p->args);
    pthread_cond_destroy(&p->cv_done);
    pthread_cond_destroy(&p->cv_work);
    pthread_mutex_destroy(&p->mu);
    free(p);
    return NULL;
  }

  int live = 0;
  for (int i = 0; i < nworkers; i++) {
    p->args[i].pool = p;
    p->args[i].wid = i + 1;
    if (pthread_create(&p->tids[i], NULL, tp_worker_main, &p->args[i]) != 0)
      break;
    live++;
  }
  p->nworkers = live;
  return p;
}

void tp_destroy(tp_pool_t *p) {
  if (!p)
    return;

  atomic_store(&p->shutdown, 1);
  pthread_mutex_lock(&p->mu);
  atomic_fetch_add(&p->gen, 1); /* 唤醒自旋/睡眠中的 worker */
  pthread_cond_broadcast(&p->cv_work);
  pthread_mutex_unlock(&p->mu);

  for (int i = 0; i < p->nworkers; i++)
    pthread_join(p->tids[i], NULL);

  free(p->tids);
  free(p->args);
  pthread_cond_destroy(&p->cv_done);
  pthread_cond_destroy(&p->cv_work);
  pthread_mutex_destroy(&p->mu);
  free(p);
}

int tp_worker_count(const tp_pool_t *p) { return p ? p->nworkers : 0; }

int tp_run(tp_pool_t *p, tp_task_fn fn, void *ctx) {
  if (!fn)
    return -1;
  if (!p || p->nworkers == 0) {
    fn(ctx, 0);
    return 0;
  }

  pthread_mutex_lock(&p->mu);
  p->fn = fn;
  p->ctx = ctx;
  atomic_store_explicit(&p->pending, p->nworkers, memory_order_relaxed);
  atomic_fetch_add_explicit(&p->gen, 1, memory_order_release);
  pthread_cond_broadcast(&p->cv_work);
  pthread_mutex_unlock(&p->mu);

  fn(ctx, 0);

  int spins = 0;
  while (atomic_load_explicit(&p->pending, memory_order_acquire) != 0) {
    if (++spins < TP_SPIN_LIMIT) {
      tp_cpu_relax();
      continue;
    }
    pthread_mutex_lock(&p->mu);
    while (atomic_load(&p->pending) != 0)
      pthread_cond_wait(&p->cv_done, &p->mu);
    pthread_mutex_unlock(&p->mu);
    break;
  }
  return 0;
}
