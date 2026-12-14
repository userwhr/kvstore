#include "config.h"
#include "ebpf_forwarder.h"
#include "kvs_engine.h"
#include "kvs_persist.h"
#include "kvs_rocksdb.h"
#include "kvstore.h"
#include "master_service.h"
#include "repl_backlog.h"
#include "slave_manager.h"
#include "slave_service.h"
#include "startup.h"
#include "traversal.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

file_content_t *kvs_log = NULL;

/* 全局退出标志，用于通知 sync_thread 退出 */
volatile int g_shutdown_requested = 0;

/* RDB io_uring 写入完成标志（由 rdb_write_callback 设置） */
volatile int g_rdb_write_done = 0;

/* 捕获 SIGINT/SIGTERM：落盘、清理后退出 */
static void signal_handler(int sig) {
  log_warn("Caught signal %d, shutting down (boot %s)...", sig,
           startup_boot_id());

  /* 设置退出标志 */
  g_shutdown_requested = 1;

  /* RDB 落盘 */
  if (g_config.enable_full_persist) {
    log_info("Saving RDB snapshot to disk...");
    g_rdb_write_done = 0;
    dump_all_to_disk();
    for (int i = 0; i < 100 && !g_rdb_write_done; i++) {
      uringProcessCqes();
      usleep(10000);
    }
    if (g_rdb_write_done)
      log_info("RDB snapshot saved");
    else
      log_error("RDB snapshot write timeout");
  }

  /* 提交 io_uring 里剩余的请求（RDB 异步写） */
  uringFlush();

  /* RocksDB：flush WAL 并关闭，避免最后一批状态只在内存里 */
  kvs_rocks_close();

  /* 通知 forwarder 退出并等待 */
  slave_manager_shutdown();

  /* 等待 sync_thread 退出 */
  usleep(500000);

  /* 卸载 XDP */
  ebpf_unload_xdp();

  log_info("Cleanup complete, exiting (boot %s)", startup_boot_id());
  _exit(0);
}

int main(int argc, char *argv[]) {
  /* 日志按行刷新：重定向到文件时也能及时看到 RocksDB 加载/恢复信息 */
  setvbuf(stdout, NULL, _IOLBF, 0);

  startup_banner();

  if (load_config("./kvstore.yaml") != 0) {
    log_error("Failed to load config: ./kvstore.yaml");
    exit(EXIT_FAILURE);
  }
  startup_config_summary("./kvstore.yaml");

  /* 复制 backlog：master 写成功后按 seq 追加，供全量同步后的增量补发使用 */
  if (repl_backlog_init(REPL_DEFAULT_MAX_ENTRIES, REPL_DEFAULT_MAX_BYTES) != 0) {
    log_error("Replication backlog init failed");
  }

  /* 注册信号处理函数 */
  signal(SIGINT, signal_handler);
  signal(SIGTERM, signal_handler);
  /* 客户端提前断开时 writev 可能触发 SIGPIPE，忽略后由返回值处理 */
  signal(SIGPIPE, SIG_IGN);

  // 初始化数据结构（单例，一次创建）
  kvs_engine_init();
  cmdHashTableInit();  /* 初始化命令哈希表，O(1) 命令查找 */
  uringInit();

  if (g_config.enable_slave) {
    /* Slave 模式：连接 Master，接收同步 */
    start_slave();
  } else {
    /* Master 模式：启动 Reactor */
    /* forwarder 和 XDP 在第一个 Slave SYNC 时按需启动（见 slave_manager.c） */
    start_master();
  }

  return 0;
}
