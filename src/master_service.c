/*
 * ============================================================================
 * Master 端启动服务
 *
 * 完整流程：
 *   1. 从磁盘加载数据（全量持久化 + 增量日志）
 *   2. 启动 eBPF forwarder 子进程（forwarder_start）：XDP 在第一个 SYNC 前就绪
 *   3. 启动 Reactor（监听端口，处理客户端请求）
 *      - 收到 SYNC 命令时，在 kvs_filter_protocol 的 case SYNC 中：
 *        a. 向 forwarder 预约一个从节点名额（RESERVE）
 *        b. 遍历生成内存快照（RDMA 和落盘共享）
 *        c. 回复 +OK
 *        d. 独立线程 RDMA 传输 → 成功后 ADD(SCM_RIGHTS) 把连接交给 forwarder
 *      - 交接之后增量由 forwarder 直接写 Slave 连接；
 *        Reactor 只在该 fd 上保留 EPOLLRDHUP，用于断连时回收
 * ============================================================================
 */
#include "master_service.h"
#include "config.h"
#include "kvs_persist.h"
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

  /* ========== 第2步：启动 Reactor ========== */
  /*
   * Reactor 会创建 listen fd 并进入 event loop。
   * 当 Slave 连接并发送 SYNC 命令时：
   *   1. accept_cb 接受连接
   *   2. recv_cb 解析 RESP，调用 kvs_filter_protocol
   *   3. case SYNC 中执行 RDMA 传输 + XDP 加载 + fork forwarder
   *   4. recv_cb 检测到 CLIENT_TYPE_SLAVE，保存 g_slave_fd
   */
  /* 启动 eBPF forwarder：保证第一次 SYNC 之前 XDP 已就绪 */
  if (forwarder_start() != 0) {
    fprintf(stderr,
            "[Master] eBPF forwarder start failed; replication disabled\n");
  }

  printf("[Master] Starting reactor on port %d\n", g_config.port);
  react_entrence(g_config.port, kvs_filter_protocol);

  return 0;
}
