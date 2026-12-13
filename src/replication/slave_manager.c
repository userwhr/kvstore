/* Slave 同步管理：forwarder 子进程、UDS 协议、RDMA 全量传输 */
#include "slave_manager.h"
#include "config.h"
#include "ebpf_forwarder.h"
#include "rdma_replication.h"
#include "repl_backlog.h"
#include "repl_table.h"
#include "server.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

/* 等待 forwarder 回复的超时（ms）：forwarder 主循环 poll 周期为 10ms */
#define FORWARDER_REPLY_TIMEOUT_MS 500

/* ==================== Forwarder 进程管理 ==================== */
static pid_t g_forwarder_pid = -1;
static int g_forwarder_started = 0;
static int g_uds_fd = -1;
static pthread_mutex_t g_uds_mutex = PTHREAD_MUTEX_INITIALIZER;

/* 启动 forwarder 子进程；0 成功，-1 失败 */
int forwarder_start(void) {
  if (g_forwarder_started)
    return 0;

  const char *forwarder_path = "./build/ebpf/ebpf_forwarder_main";
  if (access(forwarder_path, X_OK) != 0)
    return -1;

  int sv[2];
  /* SEQPACKET：保留消息边界，避免 ADD/ADD 两条消息被流式 socket 粘在一起 */
  if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) < 0) {
    fprintf(stderr, "[SYNC] socketpair failed: %s\n", strerror(errno));
    return -1;
  }

  pid_t pid = fork();
  if (pid < 0) {
    fprintf(stderr, "[SYNC] fork failed: %s\n", strerror(errno));
    close(sv[0]);
    close(sv[1]);
    return -1;
  }

  if (pid == 0) {
    /* ===== 子进程：exec eBPF forwarder ===== */
    close(sv[0]);

    extern int g_listen_fd;
    if (g_listen_fd >= 0)
      close(g_listen_fd);

    char uds_fd_str[16];
    snprintf(uds_fd_str, sizeof(uds_fd_str), "%d", sv[1]);

    const char *ifname = "ens33";

    execl(forwarder_path, forwarder_path, uds_fd_str, ifname, NULL);

    fprintf(stderr, "[Forwarder] exec failed: %s\n", strerror(errno));
    _exit(EXIT_FAILURE);
  }

  /* ===== 父进程 ===== */
  close(sv[1]);
  g_forwarder_pid = pid;
  g_uds_fd = sv[0];
  g_forwarder_started = 1;
  return 0;
}

/* ==================== UDS 命令（统一加锁） ==================== */

/* 调用方必须持有 g_uds_mutex */
static int uds_send_locked(const char *buf, size_t len) {
  if (g_uds_fd < 0)
    return -1;
  ssize_t n = send(g_uds_fd, buf, len, MSG_NOSIGNAL);
  return (n == (ssize_t)len) ? 0 : -1;
}

/* 向 forwarder 预约名额；0 成功，-1 已满，-2 通信失败 */
int forwarder_reserve_slot(void) {
  if (g_uds_fd < 0)
    return -2;

  int rc = -2;

  pthread_mutex_lock(&g_uds_mutex);

  /* 丢弃上一次超时可能残留的回复，保证读到的是本次请求的响应 */
  char stale[32];
  while (recv(g_uds_fd, stale, sizeof(stale), MSG_DONTWAIT) > 0) {
  }

  if (uds_send_locked("RESERVE", 7) != 0)
    goto out;

  struct pollfd pfd = {.fd = g_uds_fd, .events = POLLIN};
  if (poll(&pfd, 1, FORWARDER_REPLY_TIMEOUT_MS) <= 0) {
    fprintf(stderr, "[SYNC] forwarder RESERVE timeout\n");
    /* UDS 是保序的：补一个 CANCEL，避免名额被永久占住 */
    uds_send_locked("CANCEL", 6);
    goto out;
  }

  char reply[32];
  ssize_t n = recv(g_uds_fd, reply, sizeof(reply) - 1, MSG_DONTWAIT);
  if (n <= 0) {
    fprintf(stderr, "[SYNC] forwarder RESERVE reply failed: %s\n",
            strerror(errno));
    goto out;
  }
  reply[n] = '\0';

  if (strncmp(reply, "OK", 2) == 0) {
    rc = 0;
  } else if (strncmp(reply, "FULL", 4) == 0) {
    rc = -1;
  } else {
    fprintf(stderr, "[SYNC] unexpected forwarder reply: %s\n", reply);
  }

out:
  pthread_mutex_unlock(&g_uds_mutex);
  return rc;
}

/* 释放一个已预约但未能完成同步的名额 */
void forwarder_cancel_slot(void) {
  pthread_mutex_lock(&g_uds_mutex);
  uds_send_locked("CANCEL", 6);
  pthread_mutex_unlock(&g_uds_mutex);
}

/* 调用方必须持有 g_uds_mutex：发 HOLD/START 并等 OK */
static int forwarder_cmd_wait_ok_locked(const char *cmd, size_t len) {
  char stale[32];
  while (recv(g_uds_fd, stale, sizeof(stale), MSG_DONTWAIT) > 0) {
  }

  if (uds_send_locked(cmd, len) != 0)
    return -1;

  struct pollfd pfd = {.fd = g_uds_fd, .events = POLLIN};
  if (poll(&pfd, 1, FORWARDER_REPLY_TIMEOUT_MS) <= 0) {
    fprintf(stderr, "[SYNC] forwarder %.*s timeout\n", (int)len, cmd);
    return -1;
  }

  char reply[32];
  ssize_t n = recv(g_uds_fd, reply, sizeof(reply) - 1, MSG_DONTWAIT);
  if (n <= 0)
    return -1;
  reply[n] = '\0';
  return strncmp(reply, "OK", 2) == 0 ? 0 : -1;
}

/* 通知 forwarder 进入 HOLD：切换期的增量先缓存 */
int forwarder_hold(void) {
  if (g_uds_fd < 0)
    return -1;
  pthread_mutex_lock(&g_uds_mutex);
  int rc = forwarder_cmd_wait_ok_locked("HOLD", 4);
  pthread_mutex_unlock(&g_uds_mutex);
  return rc;
}

/* 通知 forwarder 结束 HOLD：先 flush 缓存，再继续实时转发 */
int forwarder_resume(void) {
  if (g_uds_fd < 0)
    return -1;
  pthread_mutex_lock(&g_uds_mutex);
  int rc = forwarder_cmd_wait_ok_locked("START", 5);
  pthread_mutex_unlock(&g_uds_mutex);
  return rc;
}

/* 通过 SCM_RIGHTS 把 Slave fd 交给 forwarder */
int forwarder_send_add_slave(int slave_fd) {
  if (g_uds_fd < 0)
    return -1;

  char buf[] = "ADD";
  struct msghdr msg = {0};
  struct iovec iov = {buf, strlen(buf)};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;

  /* 使用 SCM_RIGHTS 传递 fd */
  char ctrl_buf[CMSG_SPACE(sizeof(int))];
  memset(ctrl_buf, 0, sizeof(ctrl_buf));
  msg.msg_control = ctrl_buf;
  msg.msg_controllen = sizeof(ctrl_buf);

  struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
  cmsg->cmsg_level = SOL_SOCKET;
  cmsg->cmsg_type = SCM_RIGHTS;
  cmsg->cmsg_len = CMSG_LEN(sizeof(int));
  *(int *)CMSG_DATA(cmsg) = slave_fd;

  pthread_mutex_lock(&g_uds_mutex);
  ssize_t ret = sendmsg(g_uds_fd, &msg, MSG_NOSIGNAL);
  pthread_mutex_unlock(&g_uds_mutex);

  if (ret < 0) {
    fprintf(stderr, "[SYNC] Failed to send ADD_SLAVE via UDS: %s\n",
            strerror(errno));
    return -1;
  }
  return 0;
}

/* ==================== SYNC 同步线程 ==================== */

typedef struct {
  int slave_fd;
  uint64_t base_seq;    /* 快照对应的 seq：同步表从 base_seq+1 开始 */
  rdb_snapshot_t *snap; /* 线程接管这个引用 */
} sync_thread_arg_t;

/* SYNC 后处理线程：RDMA 快照 → 同步表 → 交给 forwarder */
static void *sync_thread_func(void *arg) {
  sync_thread_arg_t *st_arg = (sync_thread_arg_t *)arg;
  int slave_fd = st_arg->slave_fd;
  uint64_t base_seq = st_arg->base_seq;
  rdb_snapshot_t *snap = st_arg->snap;
  free(st_arg);

  /* 用 dup 发同步表：reactor 的原 fd 只用于感知断连，不受 fd 复用影响 */
  int sfd = dup(slave_fd);
  if (sfd < 0) {
    fprintf(stderr, "[SYNC] dup slave fd failed: %s\n", strerror(errno));
    rdb_snapshot_put(snap);
    forwarder_cancel_slot();
    return NULL;
  }
  int flags = fcntl(sfd, F_GETFL, 0);
  if (flags >= 0)
    fcntl(sfd, F_SETFL, flags | O_NONBLOCK);

  /* 1. RDMA 发送内存快照 */
  int rdma_ret =
      rdma_master_send_mem(snap->buf, snap->len, g_config.slave_rdma_port);
  rdb_snapshot_put(snap);
  if (rdma_ret != 0) {
    fprintf(stderr, "[SYNC] RDMA data transfer failed for slave fd=%d\n",
            slave_fd);
    close(sfd);
    forwarder_cancel_slot();
    return NULL;
  }

  /* 2. 等从节点加载完快照 */
  char msg[32] = {0};
  size_t mlen = strlen(REPL_RESTORE_DONE_MSG);
  if (repl_recv_all(sfd, msg, mlen, 30000) != 0 ||
      memcmp(msg, REPL_RESTORE_DONE_MSG, mlen) != 0) {
    fprintf(stderr, "[SYNC] RESTORE_DONE handshake failed for fd=%d\n",
            slave_fd);
    close(sfd);
    forwarder_cancel_slot();
    return NULL;
  }

  /* 先发追赶帧（final=0），覆盖 RDMA 期间积累的增量 */
  uint64_t h1 = repl_current_seq();
  if (h1 < base_seq)
    h1 = base_seq;
  if (repl_table_send_frame(sfd, base_seq, h1, 0, 120000) != 0) {
    fprintf(stderr, "[SYNC] send catch-up table failed for fd=%d\n", slave_fd);
    close(sfd);
    forwarder_cancel_slot();
    return NULL;
  }

  /* 暂停主线程固定 H2 后 HOLD forwarder；pause 到 HOLD 之间有已知微小窗口 */
  if (reactor_pause(2000) != 0) {
    fprintf(stderr, "[SYNC] reactor pause failed for fd=%d\n", slave_fd);
    close(sfd);
    forwarder_cancel_slot();
    return NULL;
  }

  uint64_t h2 = repl_current_seq();
  if (h2 < h1)
    h2 = h1;

  if (forwarder_hold() != 0) {
    fprintf(stderr, "[SYNC] forwarder HOLD failed for fd=%d\n", slave_fd);
    reactor_resume();
    close(sfd);
    forwarder_cancel_slot();
    return NULL;
  }

  if (repl_table_send_frame(sfd, h1, h2, 1, 60000) != 0) {
    fprintf(stderr, "[SYNC] send final table failed for fd=%d\n", slave_fd);
    forwarder_resume();
    reactor_resume();
    close(sfd);
    forwarder_cancel_slot();
    return NULL;
  }
  close(sfd);

  /* 交接：ADD 后 forwarder 才能写，RESUME 先 flush 暂停期间缓存 */
  if (forwarder_send_add_slave(slave_fd) != 0) {
    fprintf(stderr, "[SYNC] Failed to send slave fd=%d to forwarder\n", slave_fd);
    forwarder_resume();
    reactor_resume();
    forwarder_cancel_slot();
    return NULL;
  }

  forwarder_resume();
  reactor_resume();

  return NULL;
}

/* 启动 Slave 同步线程；snap 引用转交本函数，失败时由本函数 put */
int slave_start_sync(int slave_fd, rdb_snapshot_t *snap, uint64_t base_seq) {
  sync_thread_arg_t *st_arg =
      (sync_thread_arg_t *)malloc(sizeof(sync_thread_arg_t));
  if (!st_arg) {
    fprintf(stderr, "[SYNC] malloc sync thread arg failed\n");
    rdb_snapshot_put(snap);
    return -1;
  }

  st_arg->slave_fd = slave_fd;
  st_arg->base_seq = base_seq;
  st_arg->snap = snap;

  pthread_t sync_thread;
  int rc = pthread_create(&sync_thread, NULL, &sync_thread_func, st_arg);
  if (rc != 0) {
    fprintf(stderr, "[SYNC] pthread_create failed: %s\n", strerror(rc));
    free(st_arg);
    rdb_snapshot_put(snap);
    return -1;
  }

  pthread_detach(sync_thread);
  return 0;
}

/*
 * 信号处理：通知 forwarder 退出并等待
 */
void slave_manager_shutdown(void) {
  /* 信号处理里不能拿 g_uds_mutex，避免打断持锁的 RESERVE/ADD 造成死锁 */
  if (g_uds_fd >= 0)
    send(g_uds_fd, "QUIT", 4, MSG_NOSIGNAL);

  /* 等待 forwarder 子进程退出 */
  if (g_forwarder_pid > 0) {
    int status;
    for (int i = 0; i < 50; i++) {
      pid_t ret = waitpid(g_forwarder_pid, &status, WNOHANG);
      if (ret > 0 || ret < 0)
        break;
      usleep(100000); /* 100ms */
    }
  }

  /* 关闭 UDS */
  if (g_uds_fd >= 0) {
    close(g_uds_fd);
    g_uds_fd = -1;
  }
}
