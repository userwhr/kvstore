#ifndef _TRAVERSAL_H_
#define _TRAVERSAL_H_

#include "config.h"

typedef struct KvInf {
  char *type_name;
  char **key;
  char **value;
  int count;
} KvInf_t;

// 遍历函数声明
KvInf_t *traverse_array(void);
KvInf_t *traverse_rbtree(void);
KvInf_t *traverse_hash(void);
KvInf_t *traverse_skiplist(void);

// 释放KvInf_t内存
void free_kvinf(KvInf_t *inf);

/*
 * RDB 快照对象
 *
 * 一次遍历生成的完整内存镜像，发布后 buf 即冻结（只读）。
 * 落盘和 RDMA 发送可以并行共享同一块 buf，用引用计数管理生命周期：
 * 最后一个 rdb_snapshot_put() 负责释放。
 */
typedef struct rdb_snapshot {
  char *buf;   /* 冻结的 RDB 镜像 */
  size_t len;  /* 镜像长度，0 表示空库 */
  int refs;    /* 原子引用计数，归零时释放 buf */
} rdb_snapshot_t;

/* 构建快照，成功返回 refs=1 的对象（调用方负责 put），失败返回 NULL */
rdb_snapshot_t *rdb_snapshot_build(void);

/* 增加引用（线程安全） */
void rdb_snapshot_hold(rdb_snapshot_t *snap);

/* 减少引用，归零时释放 buf 与对象（线程安全） */
void rdb_snapshot_put(rdb_snapshot_t *snap);

/*
 * 异步把快照写入 g_config.log_path（O_TRUNC）。
 * 成功时内部持有一个引用，写完成后释放；失败返回 -1 且不持引用。
 */
int rdb_snapshot_persist(rdb_snapshot_t *snap);

/* 遍历所有数据结构并落盘（build + persist + put 的便捷封装） */
int dump_all_to_disk(void);

#endif // _TRAVERSAL_H_