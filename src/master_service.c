/* Master 端启动：加载数据、启动 forwarder 与 Reactor */
#include "master_service.h"
#include "config.h"
#include "kvs_persist.h"
#include "kvs_rocksdb.h"
#include "kvstore.h"
#include "slave_manager.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>

/* 全局变量声明（在 main.c 中定义） */
extern file_content_t *kvs_log;
extern file_content_t *Icr_log;

int start_master(void) {

  /* ========== 第1步：从磁盘加载数据 ========== */
  if (g_config.enable_rocksdb == 1) {
    /* RocksDB 保存的是最终状态：直接全量遍历重建内存结构，不回放命令 */
    if (kvs_rocks_init() != 0) {
      fprintf(stderr, "[Master] RocksDB init failed, abort\n");
      exit(EXIT_FAILURE);
    }
    kvs_rocks_load_all();
    printf("[Master] DB loaded from RocksDB (state persistence)\n");
  } else {
    if (g_config.enable_full_persist == 1) {
      kvs_log = (file_content_t *)malloc(sizeof(file_content_t));
      fcInit(g_config.log_path, kvs_log);
      map_file_to_struct(kvs_log);

      struct timeval rdb_start, rdb_end;
      gettimeofday(&rdb_start, NULL);
      int ret = snapshot_restore_from_mmap(kvs_log);
      gettimeofday(&rdb_end, NULL);

      double rdb_time_ms = (rdb_end.tv_sec - rdb_start.tv_sec) * 1000.0 +
                           (rdb_end.tv_usec - rdb_start.tv_usec) / 1000.0;
      printf("[Master] DB loaded from disk (full persist), RDB load time: %.2f ms\n", rdb_time_ms);
    }
    if (g_config.enable_incremental_persist == 1) {
      Icr_log = (file_content_t *)malloc(sizeof(file_content_t));
      fcInit(g_config.log_path_icr, Icr_log);
      map_file_to_struct(Icr_log);
      AOF_commands_from_mmap(Icr_log);
      printf("[Master] AOF loaded from disk\n");
    }
  }

  /* ========== 第2步：启动 Reactor ========== */
  /* 启动 Reactor；SYNC 时在 case SYNC 里完成快照与 RDMA 交接 */
  /* 启动 eBPF forwarder：保证第一次 SYNC 之前 XDP 已就绪 */
  if (forwarder_start() != 0) {
    fprintf(stderr,
            "[Master] eBPF forwarder start failed; replication disabled\n");
  }

  printf("[Master] Starting reactor on port %d\n", g_config.port);
  react_entrence(g_config.port, kvs_filter_protocol);

  return 0;
}
