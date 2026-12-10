/* Slave 端启动：SYNC → RDMA 全量 → 应用同步表 → 启动 Reactor */
#include "slave_service.h"
#include "config.h"
#include "kvs_persist.h"
#include "kvstore.h"
#include "rdma_replication.h"
#include "repl_table.h"
#include "server.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* 同步表的应用回调：把命令流逐条应用到存储引擎 */
static int apply_table_blob(const char *blob, size_t len, void *ctx) {
  (void)ctx;

  file_content_t fc;
  memset(&fc, 0, sizeof(fc));
  fc.file_fd = -1;
  fc.file_data = (char *)blob;
  fc.file_size = len;

  return kvs_apply_commands(&fc);
}

int start_slave(void) {
  int sockfd = -1;
  int ret = -1;
  char *rdma_data = NULL;
  size_t rdma_size = 0;

  /* ========== 第1步：通过 TCP 连接 Master ========== */
  sockfd = socket(AF_INET, SOCK_STREAM, 0);
  if (sockfd < 0) {
    perror("socket failed");
    return -1;
  }

  struct sockaddr_in server_addr;
  memset(&server_addr, 0, sizeof(server_addr));
  server_addr.sin_family = AF_INET;
  server_addr.sin_port = htons(g_config.slave_of_port);
  if (inet_pton(AF_INET, g_config.slave_of_ip, &server_addr.sin_addr) <= 0) {
    perror("inet_pton failed");
    close(sockfd);
    return -1;
  }

  if (connect(sockfd, (struct sockaddr *)&server_addr, sizeof(server_addr)) <
      0) {
    perror("connect to master failed");
    close(sockfd);
    return -1;
  }

  /* ========== 第2步：发送 RESP 格式的 SYNC 命令 ========== */
  const char *sync_cmd = "*1\r\n$4\r\nSYNC\r\n";
  int send_ret = send(sockfd, sync_cmd, strlen(sync_cmd), 0);
  if (send_ret <= 0) {
    perror("send SYNC failed");
    close(sockfd);
    return -1;
  }

  /* ========== 第3步：接收 Master 的响应 ========== */
  char response[1024] = {0};
  int recv_ret = recv(sockfd, response, sizeof(response) - 1, 0);
  if (recv_ret <= 0) {
    perror("recv SYNC response failed");
    close(sockfd);
    return -1;
  }
  response[recv_ret] = '\0';

  if (strncmp(response, "+OK", 3) != 0) {
    fprintf(stderr, "[Slave] Master returned error: %s\n", response);
    close(sockfd);
    return -1;
  }

  /* ========== 注意：不关闭 sockfd！后续用于接收写命令 ========== */

  /* ========== 第4步：通过 RDMA 接收全量数据到内存缓冲区 ========== */
  ret = rdma_slave_recv_file(g_config.slave_of_ip, g_config.slave_rdma_port,
                             &rdma_data, &rdma_size);
  if (ret != 0) {
    fprintf(stderr, "[Slave] RDMA data receive failed\n");
    close(sockfd);
    return -1;
  }

  /* ========== 第5步：加载数据到 KV 存储 ========== */
  file_content_t fc;
  memset(&fc, 0, sizeof(fc));
  fc.filename = "name";
  fc.file_fd = -1;
  fc.file_data = rdma_data;
  fc.file_size = rdma_size;

  if (snapshot_restore_from_mmap(&fc) != 0) {
    fprintf(stderr, "[Slave] full snapshot invalid, abort sync");
    fputc(10, stderr);
    free(rdma_data);
    close(sockfd);
    return -1;
  }
  free(rdma_data);
  rdma_data = NULL;

  /* ========== 第6步：同步表握手（同一条 TCP 连接） ========== */
  /* 转非阻塞：repl_send_all/recv_all 内部用 poll 做超时 */
  int flags = fcntl(sockfd, F_GETFL, 0);
  if (flags >= 0)
    fcntl(sockfd, F_SETFL, flags | O_NONBLOCK);

  if (repl_send_all(sockfd, REPL_RESTORE_DONE_MSG,
                    strlen(REPL_RESTORE_DONE_MSG), 30000) != 0) {
    fprintf(stderr, "[Slave] send RESTORE_DONE failed\n");
    close(sockfd);
    return -1;
  }

  if (repl_table_recv_apply(sockfd, apply_table_blob, NULL, 120000) != 0) {
    fprintf(stderr, "[Slave] apply replication table failed\n");
    close(sockfd);
    return -1;
  }

  if (repl_send_all(sockfd, REPL_TABLE_DONE_MSG, strlen(REPL_TABLE_DONE_MSG),
                    30000) != 0) {
    fprintf(stderr, "[Slave] send TABLE_DONE failed\n");
    close(sockfd);
    return -1;
  }

  /* ========== 第7步：保存 slave fd 到全局变量 ========== */
  g_slave_fd = sockfd;

  /* ========== 第8步：启动 Reactor 服务 ========== */
  react_entrence(g_config.port, kvs_filter_protocol);

  return 0;
}
