#ifndef CONFIG_H
#define CONFIG_H

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// 配置结构体：替代你原来的所有宏
typedef struct {
  // 持久化
  int enable_full_persist;
  int enable_incremental_persist;

  // RocksDB 状态持久化（替代 AOF：按 key 保存最新状态，重复 SET 不产生冗余）
  int enable_rocksdb;
  char rocksdb_path[256];
  int rocksdb_sync; // KVS_ROCKS_SYNC_NO / EVERYSEC / ALWAYS

  // 路径（固定大小，避免内存泄漏）
  char log_path[256];
  char log_path_icr[256];
  // 数值配置
  int buffer_length;

  // 存储引擎
  int enable_rbtree;
  int enable_array;
  int enable_hash;
  int enable_skiplist;
  int enable_list; // List（FEAT-001）

  // 主从模式
  int enable_slave;
  int max_slaves;  // 最大 Slave 数量

  // Slave 配置（仅在 enable_slave=1 时生效）
  char slave_of_ip[64];
  int slave_of_port;
  int slave_rdma_port;

  // 端口
  int port;

  // IO 线程数（含主线程）：1 = 单线程模式；N>1 时 N-1 个 worker 并行 recv+解析，
  // 命令执行 / 数据结构修改仍由主线程串行完成（FEAT-002）
  int io_threads;
} KvConfig;

// 全局配置变量（替代宏，程序中直接使用）
extern KvConfig g_config;

/* 加载并解析配置文件；返回 0 成功，-1 失败 */
int load_config(const char *config_path);

#endif // CONFIG_H