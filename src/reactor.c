#include "resp.h"
#include "server.h"
#include "iouringTodesk.h"
#include "kvs_persist.h"
#include "config.h"
#include "slave_manager.h"
#include "repl_backlog.h"
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/uio.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define CONNECTION_SIZE 1024
#define MAX_PORTS 1

/*
 * 单条命令响应预留的最小空间：小于此值先 flush 再解析，避免大响应写爆 wbuffer。
 * 取 4KB：保证 COMMAND 表（约 2.1KB）与 GET/LRANGE 的中等响应有足够空间；
 * 超过的部分由各命令的 resp_cap 保护逻辑返回错误，绝不越界写。
 */
#define RESP_MIN_RESERVE 4096

extern file_content_t *kvs_log;
extern file_content_t *Icr_log;
int accept_cb(int fd);
int recv_cb(int fd);
int send_cb(int fd);

int epfd = 0;
int g_listen_fd = -1; /* Reactor 的 listen fd，暴露给外部使用 */
int g_slave_fd =
    -1; /* Slave 模式下：与 Master 的连接 fd，Master 端不使用 */

struct conn conn_list[CONNECTION_SIZE] = {0};

/* 暂停屏障：同步线程在表关账前暂停主线程 */
static int g_pause_event_fd = -1;
static volatile int g_pause_request = 0;
static volatile int g_pause_acked = 0;
static volatile int g_paused = 0;
static pthread_mutex_t g_pause_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pause_cond = PTHREAD_COND_INITIALIZER;

/* ========================================================================
 * 阻塞等待链表（FEAT-001 §5.3）
 * 单线程 reactor 内无需加锁：FIFO 头插尾取，保证先阻塞者先被服务
 * ====================================================================== */
static conn_t *g_blocked_head = NULL;
static conn_t *g_blocked_tail = NULL;
/* 本轮是否有 push 发生，需要在事件循环末尾唤醒等待者 */
static int g_ready_pending = 0;

static int64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* 当前发送队列末尾的缓冲区偏移（新响应从这里开始写） */
static int conn_tail_off(conn_t *c) {
  if (c->send_queue_cnt <= 0) return 0;
  int last = c->send_queue_tail - 1;
  if (last < 0) last = MAX_SEND_QUEUE - 1;
  return (int)(c->send_off_queue[last] + c->send_len_queue[last]);
}

static int conn_queue_push(conn_t *c, int off, int len) {
  if (c->send_queue_cnt >= MAX_SEND_QUEUE) return -1;
  if (off < 0 || len < 0 || off + len > BUFFER_LENGTH) return -1;
  c->send_off_queue[c->send_queue_tail] = (uint32_t)off;
  c->send_len_queue[c->send_queue_tail] = (uint32_t)len;
  c->send_queue_tail = (c->send_queue_tail + 1) % MAX_SEND_QUEUE;
  c->send_queue_cnt++;
  return 0;
}

static void close_conn(int fd);

/* 把一段固定错误响应放入发送队列（用于协议层错误，不带业务处理） */
static int conn_reply_static(conn_t *c, const char *s) {
  int off = conn_tail_off(c);
  int len = (int)strlen(s);
  if (off + len > BUFFER_LENGTH) return -1;
  if (conn_queue_push(c, off, len) != 0) return -1;
  memcpy(c->wbuffer + off, s, len);
  return 0;
}

/* 从阻塞链表摘除并释放拷贝的 key（不碰 epoll） */
static void conn_block_detach(conn_t *c) {
  if (c->state != CONN_BLOCKED) return;

  if (c->block_prev)
    c->block_prev->block_next = c->block_next;
  else
    g_blocked_head = c->block_next;
  if (c->block_next)
    c->block_next->block_prev = c->block_prev;
  else
    g_blocked_tail = c->block_prev;

  for (int i = 0; i < c->block_key_cnt; i++) {
    free(c->block_keys[i]);
    c->block_keys[i] = NULL;
  }
  c->block_key_cnt = 0;
  c->block_deadline_ms = 0;
  c->block_next = NULL;
  c->block_prev = NULL;
  c->state = CONN_IDLE;
}

/*
 * 更新连接的 epoll 关注事件：
 *   - 正常态：EPOLLIN（有响应待发时加 EPOLLOUT）
 *   - 阻塞态：额外关注 EPOLLRDHUP，用于及时感知断开
 */
static void conn_update_events(int fd) {
  if (fd < 0 || fd >= CONNECTION_SIZE) return;
  conn_t *c = &conn_list[fd];
  if (c->fd != fd) return;

  /* Master 上已交给 forwarder 的 Slave 连接：只保留断连通知，不再读数据 */
  if (c->is_slave && !g_config.enable_slave) {
    int ev = EPOLLRDHUP;
    if (c->send_queue_cnt > 0) ev |= EPOLLOUT;
    set_event(fd, ev, 0);
    return;
  }

  int ev = EPOLLIN;
  if (c->state == CONN_BLOCKED) ev |= EPOLLRDHUP;
  if (c->send_queue_cnt > 0) ev |= EPOLLOUT;
  set_event(fd, ev, 0);
}

/* 解除阻塞：摘链 + 释放 key + 恢复事件 */
static void conn_unblock(conn_t *c) {
  if (c->state != CONN_BLOCKED) return;
  int fd = c->fd;
  conn_block_detach(c);
  conn_update_events(fd);
}

/*
 * 把连接挂起为阻塞态（由 kvs_filter_protocol 的 BLPOP/BRPOP 分支调用）。
 * keys 会在内部拷贝，调用方无需保留。
 */
int conn_block_on_keys(int fd, char *const keys[], int key_cnt, int is_left,
                       int64_t timeout_ms) {
  if (fd < 0 || fd >= CONNECTION_SIZE) return -1;
  if (key_cnt <= 0 || key_cnt > MAX_BLOCK_KEYS) return -1;

  conn_t *c = &conn_list[fd];
  if (c->fd != fd || c->state == CONN_BLOCKED) return -1;

  for (int i = 0; i < key_cnt; i++) {
    if (!keys[i]) {
      for (int j = 0; j < i; j++) free(c->block_keys[j]);
      for (int j = 0; j <= i; j++) c->block_keys[j] = NULL;
      return -1;
    }
    c->block_keys[i] = (char *)malloc(strlen(keys[i]) + 1);
    if (!c->block_keys[i]) {
      for (int j = 0; j <= i; j++) {
        free(c->block_keys[j]);
        c->block_keys[j] = NULL;
      }
      return -1;
    }
    strcpy(c->block_keys[i], keys[i]);
  }
  c->block_key_cnt = key_cnt;
  c->block_is_left = is_left ? 1 : 0;
  c->block_deadline_ms =
      (timeout_ms > 0) ? (now_ms() + timeout_ms) : 0; /* 0 = 永久 */

  /* FIFO：从尾部入链 */
  c->block_next = NULL;
  c->block_prev = g_blocked_tail;
  if (g_blocked_tail)
    g_blocked_tail->block_next = c;
  else
    g_blocked_head = c;
  g_blocked_tail = c;
  c->state = CONN_BLOCKED;

  conn_update_events(fd);
  return 0;
}

/* epoll_wait 的超时：取最近的 deadline（ms），兜底上限 1000ms */
static int blocked_wait_timeout(void) {
  int64_t now = now_ms();
  int64_t best = -1;
  for (conn_t *c = g_blocked_head; c; c = c->block_next) {
    if (c->block_deadline_ms <= 0) continue; /* 永久阻塞 */
    int64_t d = c->block_deadline_ms - now;
    if (d < 0) d = 0;
    if (best < 0 || d < best) best = d;
  }
  if (best < 0) return -1;
  if (best > 1000) best = 1000;
  return (int)best;
}

/* 给阻塞超时的连接回 *-1 并解除阻塞 */
static void blocked_expire(void) {
  static const char nil_reply[] = "*-1\r\n";
  int64_t now = now_ms();
  conn_t *c = g_blocked_head;
  while (c) {
    conn_t *next = c->block_next;
    if (c->block_deadline_ms > 0 && c->block_deadline_ms <= now) {
      int fd = c->fd;
      int base = conn_tail_off(c);
      int len = (int)sizeof(nil_reply) - 1;
      if (base + len <= BUFFER_LENGTH && conn_queue_push(c, base, len) == 0) {
        memcpy(c->wbuffer + base, nil_reply, len);
        conn_unblock(c);
      } else {
        /* 队列满等极端情况：直接断开，避免客户端永久悬挂 */
        close_conn(fd);
      }
    }
    c = next;
  }
}

/*
 * 把一条“改写后”的写命令写入 AOF（BLPOP/BRPOP 不能原样回放，会阻塞）。
 * 形如：*2\r\n$4\r\nLPOP\r\n$<klen>\r\n<key>\r\n
 */
static void aof_write_rewritten(const char *cmd, const char *key) {
  if (g_config.enable_incremental_persist != 1) return;
  if (!Icr_log || Icr_log->file_fd < 0 || !cmd || !key) return;

  size_t clen = strlen(cmd), klen = strlen(key);
  size_t cap = clen + klen + 64;
  char *buf = (char *)malloc(cap);
  if (!buf) return;
  int n = snprintf(buf, cap, "*2\r\n$%zu\r\n%s\r\n$%zu\r\n%s\r\n", clen, cmd,
                   klen, key);
  if (n <= 0 || (size_t)n >= cap) {
    free(buf);
    return;
  }
  if (uringAsyncWrite(Icr_log->file_fd, buf, (size_t)n, 0, writeCallback, buf) <
      0)
    free(buf);
}

/*
 * 把 BLPOP/BRPOP 的弹出效果以等价 LPOP/RPOP 追加到复制 backlog，
 * 与 AOF 改写保持同一份命令，保证从节点复现的是实际执行效果。
 */
static void repl_append_rewritten(const char *cmd, const char *key) {
  if (g_config.enable_slave || !cmd || !key)
    return;

  size_t clen = strlen(cmd), klen = strlen(key);
  size_t cap = clen + klen + 64;
  char *buf = (char *)malloc(cap);
  if (!buf)
    return;

  int n = snprintf(buf, cap, "*2\r\n$%zu\r\n%s\r\n$%zu\r\n%s\r\n", clen, cmd, klen, key);
  if (n > 0 && (size_t)n < cap)
    repl_append(buf, (size_t)n);
  free(buf);
}
/*
 * 唤醒等待者（事件循环末尾调用，避免在 push 路径里递归）。
 * 按阻塞先后（FIFO）遍历，每个连接的 key 按参数顺序检查。
 */
static void service_blocked(void) {
  if (!global_list) return;

  conn_t *c = g_blocked_head;
  while (c) {
    conn_t *next = c->block_next;
    if (c->state != CONN_BLOCKED) {
      c = next;
      continue;
    }
    for (int i = 0; i < c->block_key_cnt; i++) {
      const char *key = c->block_keys[i];
      uint64_t llen = 0;
      if (list_len(global_list, key, &llen) != 0 || llen == 0) continue;

      size_t vlen = 0;
      char *val = list_pop(global_list, key, c->block_is_left, &vlen);
      if (!val) continue;

      int fd = c->fd;
      int klen = (int)strlen(key);
      int base = conn_tail_off(c);
      int need = 32 + klen + (int)vlen;
      if (base + need > BUFFER_LENGTH || c->send_queue_cnt >= MAX_SEND_QUEUE) {
        /* 元素过大 / 队列满：放回元素并返回错误，避免缓冲区越界 */
        list_push(global_list, key, val, vlen, c->block_is_left, NULL);
        free(val);
        static const char err[] = "-ERR element too large for response buffer\r\n";
        int elen = (int)sizeof(err) - 1;
        if (base + elen <= BUFFER_LENGTH && conn_queue_push(c, base, elen) == 0) {
          memcpy(c->wbuffer + base, err, elen);
          conn_unblock(c);
        } else {
          conn_block_detach(c);
          close_conn(fd);
        }
        break;
      }

      int n = snprintf(c->wbuffer + base, BUFFER_LENGTH - base,
                       "*2\r\n$%d\r\n%s\r\n$%zu\r\n", klen, key, vlen);
      memcpy(c->wbuffer + base + n, val, vlen);
      n += (int)vlen;
      memcpy(c->wbuffer + base + n, "\r\n", 2);
      n += 2;
      if (conn_queue_push(c, base, n) != 0) {
        /* 理论上不可达（上面已检查），回退：放回元素并断开 */
        list_push(global_list, key, val, vlen, c->block_is_left, NULL);
        free(val);
        conn_block_detach(c);
        close_conn(fd);
        break;
      }

      /* BLPOP/BRPOP 写入 AOF 时改写为等价的 LPOP/RPOP（Redis 行为） */
      aof_write_rewritten(c->block_is_left ? "lpop" : "rpop", key);
      repl_append_rewritten(c->block_is_left ? "lpop" : "rpop", key);
      free(val);

      conn_unblock(c);
      break; /* 一个连接一次只服务一个元素 */
    }
    c = next;
  }
}

/* ============================ 连接关闭 ============================ */

/* 关闭连接：清理阻塞状态、slave 状态、释放 buffer、关闭 fd、从 epoll 移除 */
static void close_conn(int fd) {
  if (fd < 0 || fd >= CONNECTION_SIZE) return;
  conn_t *conn = &conn_list[fd];
  if (conn->fd != fd) return; /* 已关闭 */

  conn_block_detach(conn);

  if (conn->is_slave) {
    fprintf(stderr, "[Reactor] Slave fd=%d disconnected\n", fd);
    /* forwarder 会通过 EOF/EPIPE 自行检测并 close 自己的 fd 副本 */
  }
  free(conn->rbuffer);
  conn->rbuffer = NULL;
  close(fd);
  epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
  conn->fd = -1;
  conn->state = CONN_IDLE;
}

/* ============================ epoll 封装 ============================ */

int set_event(int fd, int event, int flag) {
  struct epoll_event ev;
  ev.events = event | EPOLLET; // 边缘触发
  ev.data.fd = fd;

  if (flag) { // non-zero add
    return epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
  } else { // zero mod
    return epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &ev);
  }
}

int event_register(int fd, int event) {
  if (fd < 0 || fd >= CONNECTION_SIZE)
    return -1;

  conn_list[fd].fd = fd;
  conn_list[fd].r_action.recv_callback = recv_cb;
  conn_list[fd].send_callback = send_cb;

  return set_event(fd, event, 1);
}

// listenfd(sockfd) --> EPOLLIN --> accept_cb
int accept_cb(int fd) {

  struct sockaddr_in clientaddr;
  socklen_t len = sizeof(clientaddr);

  /* ET模式：循环accept直到EAGAIN */
  while (1) {
    int clientfd = accept(fd, (struct sockaddr *)&clientaddr, &len);
    if (clientfd < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        break;  /* 没有更多连接，退出循环 */
      printf("accept errno: %d --> %s\n", errno, strerror(errno));
      break;
    }

    /* fd 超出连接表容量：直接拒绝，防止 conn_list 越界 */
    if (clientfd >= CONNECTION_SIZE) {
      fprintf(stderr, "[Reactor] fd=%d exceeds CONNECTION_SIZE, rejected\n",
              clientfd);
      close(clientfd);
      continue;
    }

    int opt = 1;
    setsockopt(clientfd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));

    /* 设置非阻塞模式，ET模式必须 */
    int flags = fcntl(clientfd, F_GETFL, 0);
    fcntl(clientfd, F_SETFL, flags | O_NONBLOCK);

    /* 重置连接状态，防止 fd 复用时继承旧连接的脏数据 */
    memset(&conn_list[clientfd], 0, sizeof(conn_t));
    conn_list[clientfd].fd = clientfd;

    event_register(clientfd, EPOLLIN);
  }

  return 0;
}

/* ============================ 接收与解析 ============================ */

/* 懒分配接收缓冲区 */
static int ensure_rbuffer(conn_t *conn) {
  if (conn->rbuffer != NULL) return 0;
  conn->rbuffer = malloc(RBUF_INIT_CAP);
  if (conn->rbuffer == NULL) return -1;
  conn->rbuf_cap = RBUF_INIT_CAP;
  conn->rpos = 0;
  conn->rlength = 0;
  return 0;
}

/* compact + 扩容：保证后续 recv 至少有可写空间 */
static void conn_make_room(conn_t *conn) {
  /* compact：读指针过半时把未消费数据移到开头 */
  if (conn->rpos > 0 && conn->rpos > conn->rbuf_cap / 2) {
    int remain = conn->rlength - conn->rpos;
    if (remain > 0)
      memmove(conn->rbuffer, conn->rbuffer + conn->rpos, remain);
    conn->rlength = remain;
    conn->rpos = 0;
  }

  /* 扩容：剩余空间不足时翻倍 */
  int avail = conn->rbuf_cap - conn->rlength;
  if (avail < 1024) {
    int new_cap = conn->rbuf_cap * 2;
    if (new_cap > RBUF_MAX_CAP) new_cap = RBUF_MAX_CAP;
    if (new_cap > conn->rbuf_cap) {
      char *new_buf = realloc(conn->rbuffer, new_cap);
      if (new_buf != NULL) {
        conn->rbuffer = new_buf;
        conn->rbuf_cap = new_cap;
      }
    }
  }
}

/*
 * 处理连接接收缓冲区里已到达的完整命令。
 * 返回 0 正常；-1 连接已关闭。
 * 遇到阻塞命令（no_reply）时立即停止解析，剩余数据留到解除阻塞后再处理。
 */
static int process_buffered(int fd) {
  conn_t *conn = &conn_list[fd];
  if (conn->fd != fd) return -1;

  while (conn->state != CONN_BLOCKED && conn->rpos < conn->rlength) {
    if (g_pause_request)
      break;
    char *cmd = NULL;
    char *params[PARSE_MAX_PARAMS] = {0};
    int paramCnt = 0;
    StoreType type;

    int consumed = parseRespKvOnePass(conn->rbuffer + conn->rpos,
                                      conn->rlength - conn->rpos, &cmd,
                                      &params[0], &paramCnt, &type);
    if (consumed == 0) /* 数据不完整，等待更多数据 */
      break;
    if (consumed == -1) { /* 协议格式错误：回错误并丢弃当前缓冲区内容 */
      conn_reply_static(conn, "-ERR protocol error\r\n");
      tokenPoolFreeAll(cmd, params, paramCnt);
      conn->rpos = conn->rlength;
      break;
    }
    /* consumed < -1: 命令不存在或参数超限，consumed 的绝对值为已消耗字节数 */
    if (consumed < -1) {
      consumed = -consumed;
    }

    /* 参数个数超过 tokens 上限：解析器已完整消费，这里回错误即可 */
    if (cmd == NULL) {
      if (conn_reply_static(conn, "-ERR too many arguments\r\n") != 0)
        break;
      conn->rpos += consumed;
      continue;
    }

    /* 构造原始 RESP 消息 */
    char *msg = conn->rbuffer + conn->rpos;
    int msg_len = consumed;

    char *tokens[20] = {0};
    tokens[0] = cmd;
    for (int i = 0; i < paramCnt; i++)
      tokens[i + 1] = params[i];

    int curr_off = conn_tail_off(conn);
    int cap = BUFFER_LENGTH - curr_off;
    if (cap < RESP_MIN_RESERVE || conn->send_queue_cnt >= MAX_SEND_QUEUE) {
      /* 发送队列/缓冲区快满：先 flush，剩余输入稍后继续处理 */
      tokenPoolFreeAll(cmd, params, paramCnt);
      break;
    }

    kvs_result_t kvs_ret;
    kvs_ret = kvs_filter_protocol(fd, tokens, msg, paramCnt + 1,
                                  conn->wbuffer + curr_off, cap);
    int curr_len = kvs_ret.len;

    if (kvs_ret.list_pushed) g_ready_pending = 1;

    if (kvs_ret.need_aof && g_config.enable_incremental_persist == 1) {
      char *async_buf = (char *)malloc(msg_len + 1);
      if (async_buf) {
        memcpy(async_buf, msg, msg_len);
        async_buf[msg_len] = '\0';
        if (uringAsyncWrite(Icr_log->file_fd, async_buf, msg_len, 0,
                            writeCallback, async_buf) < 0)
          free(async_buf);
      }
    } else if (kvs_ret.aof_cmd && kvs_ret.aof_key) {
      /* 阻塞命令的弹出效果：改写为等价的 LPOP/RPOP 写日志 */
      aof_write_rewritten(kvs_ret.aof_cmd, kvs_ret.aof_key);
    }

    /* 复制 backlog：与 AOF 同源，只记录已提交的命令 */
    if (!g_config.enable_slave) {
      if (kvs_ret.need_aof || kvs_ret.need_repl) {
        if (repl_append(msg, (size_t)msg_len) == 0)
          fprintf(stderr, "[REPL] backlog append failed\r\n");
      } else if (kvs_ret.aof_cmd && kvs_ret.aof_key) {
        repl_append_rewritten(kvs_ret.aof_cmd, kvs_ret.aof_key);
      }
    }

    if (kvs_ret.client_type == CLIENT_TYPE_SLAVE) {
      conn_list[fd].is_slave = 1;
    }

    tokenPoolFreeAll(cmd, params, paramCnt);

    conn->rpos += consumed;

    if (kvs_ret.no_reply) /* 已挂起为阻塞态：本轮不再产生响应 */
      break;

    if (conn_queue_push(conn, curr_off, curr_len) != 0)
      break;
  }

  conn_update_events(fd);
  return 0;
}

int recv_cb(int fd) {
  conn_t *conn = &conn_list[fd];
  if (conn->fd != fd) return -1;

  /* Master 上已交给 forwarder 的 Slave 连接：不读数据，只等 RDHUP 清理 */
  if (!g_config.enable_slave && conn->is_slave)
    return 0;

  if (ensure_rbuffer(conn) != 0) {
    close_conn(fd);
    return 0;
  }

  int ret = 0;
  /* ET模式：循环读取直到 EAGAIN */
  while (1) {
    conn_make_room(conn);
    int space = conn->rbuf_cap - conn->rlength;
    if (space <= 0) { /* 用户态缓冲区已满：socket 里可能还有数据 */
      conn->need_read = 1;
      break;
    }

    ret = recv(fd, conn->rbuffer + conn->rlength, space, 0);
    if (ret < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        conn->need_read = 0; /* socket 已读空 */
        break;
      }
      /* 其他错误，关闭连接 */
      close_conn(fd);
      return 0;
    }
    if (ret == 0) {
      /* 对端关闭连接 */
      close_conn(fd);
      return 0;
    }
    conn->rlength += ret;

    /*
     * 阻塞期间只收不解析：
     *  - 未解析的数据留在缓冲区，解除阻塞后由 process_buffered 继续处理；
     *  - 依然会读到 EOF，从而及时清理断开的等待者。
     */
    if (conn->state == CONN_BLOCKED) continue;

    if (process_buffered(fd) != 0) return 0;
    if (conn->state == CONN_BLOCKED) { /* 挂起：socket 可能还有数据 */
      conn->need_read = 1;
      break;
    }
  }

  conn_update_events(fd);
  return ret;
}

int send_cb(int fd) {
  conn_t *conn = &conn_list[fd];
  if (conn->fd != fd) return -1;

  if (conn->send_queue_cnt > 0) {
    /* ET模式：循环 writev 直到 EAGAIN，一次事件通知内发完所有数据 */
    while (conn->send_queue_cnt > 0) {
      struct iovec iov[MAX_SEND_QUEUE];
      int cnt = conn->send_queue_cnt;
      for (int i = 0; i < cnt; i++) {
        int idx = (conn->send_queue_head + i) % MAX_SEND_QUEUE;
        iov[i].iov_base = conn->wbuffer + conn->send_off_queue[idx];
        iov[i].iov_len = conn->send_len_queue[idx];
      }

      ssize_t sent = writev(fd, iov, cnt);
      if (sent <= 0) {
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
          break; /* 缓冲区满，等下次 EPOLLOUT */
        close_conn(fd);
        return (int)sent;
      }

      /* 推进队列：跳过已完整发出的条目 */
      while (sent > 0 && conn->send_queue_cnt > 0) {
        uint32_t head_len = conn->send_len_queue[conn->send_queue_head];
        if (sent >= (ssize_t)head_len) {
          sent -= head_len;
          conn->send_queue_head =
              (conn->send_queue_head + 1) % MAX_SEND_QUEUE;
          conn->send_queue_cnt--;
        } else {
          /* 当前条目部分发出 */
          conn->send_off_queue[conn->send_queue_head] += (uint32_t)sent;
          conn->send_len_queue[conn->send_queue_head] -= (uint32_t)sent;
          sent = 0;
        }
      }
    }
  }

  if (conn->send_queue_cnt > 0) {
    conn_update_events(fd);
    return 0;
  }

  /*
   * Master 上 +OK 发完后，不再读取该 Slave 连接：
   * 增量由 forwarder 直接写 socket；Reactor 只保留断连通知，
   * 用于在 Slave 断开时回收 fd（写使用的是另一份 SCM_RIGHTS 引用）。
   */
  if (!g_config.enable_slave && conn->is_slave) {
    set_event(fd, EPOLLRDHUP, 0);
    /* FIN 可能早于本次注册到达（ET 不会补发边沿），补一次探测 */
    char probe;
    if (recv(fd, &probe, 1, MSG_PEEK | MSG_DONTWAIT) == 0) {
      close_conn(fd);
      return 0;
    }
    return 0;
  }

  if (conn->state == CONN_BLOCKED) {
    conn_update_events(fd);
    return 0;
  }

  /*
   * 队列已清空。若之前因为发送队列满而暂停解析（ET 模式下不会再有
   * EPOLLIN 边沿），这里继续处理已到达的数据，然后再尝试读取 socket。
   */
  for (int guard = 0; guard < 4; guard++) {
    if (conn->send_queue_cnt > 0) break;
    if (conn->rpos >= conn->rlength) break;
    if (process_buffered(fd) != 0) return 0;
    if (conn->state == CONN_BLOCKED) break;
  }
  if (conn->send_queue_cnt > 0 || conn->state == CONN_BLOCKED) {
    conn_update_events(fd);
    return 0;
  }

  /* 只有确实还留有未读数据时才再进一次 recv（避免每个请求多一次 EAGAIN 系统调用） */
  if (conn->need_read) {
    conn->need_read = 0;
    return recv_cb(fd);
  }

  conn_update_events(fd);
  return 0;
}

int init_server(unsigned short port) {

  int sockfd = socket(AF_INET, SOCK_STREAM, 0);

  /* 设置 SO_REUSEADDR，允许快速重用端口 */
  int opt = 1;
  setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  /* 设置非阻塞模式，ET模式必须 */
  int flags = fcntl(sockfd, F_GETFL, 0);
  fcntl(sockfd, F_SETFL, flags | O_NONBLOCK);

  struct sockaddr_in servaddr;
  servaddr.sin_family = AF_INET;
  servaddr.sin_addr.s_addr = htonl(INADDR_ANY); // 0.0.0.0
  servaddr.sin_port = htons(port);              // 0-1023,

  if (-1 ==
      bind(sockfd, (struct sockaddr *)&servaddr, sizeof(struct sockaddr))) {
    printf("bind failed: %s\n", strerror(errno));
  }

  listen(sockfd, 1024);

  /* 保存为全局 listen fd */
  g_listen_fd = sockfd;

  return sockfd;
}

/* ==================== 暂停屏障（交接期） ==================== */

static void pause_set_acked(int v) {
  pthread_mutex_lock(&g_pause_mutex);
  g_pause_acked = v;
  pthread_cond_broadcast(&g_pause_cond);
  pthread_mutex_unlock(&g_pause_mutex);
}

/* 恢复后补一次全连接 drain：ET 边沿在暂停期间被跳过，需要重新读 */
static void reactor_resume_drain(void) {
  for (int fd = 3; fd < CONNECTION_SIZE; fd++) {
    if (fd == g_pause_event_fd)
      continue;
    conn_t *c = &conn_list[fd];
    if (c->fd != fd)
      continue;
    /* master 侧的 slave fd 由 sync 线程读，reactor 不碰 */
    if (c->is_slave && !g_config.enable_slave)
      continue;
    if (c->state == CONN_BLOCKED)
      continue;
    if (c->r_action.recv_callback)
      c->r_action.recv_callback(fd);
    if (conn_list[fd].fd != fd)
      continue;
    if (conn_list[fd].send_queue_cnt > 0 && conn_list[fd].send_callback)
      conn_list[fd].send_callback(fd);
  }
}

int reactor_pause(int timeout_ms) {
  if (g_pause_event_fd < 0)
    return -1;

  pthread_mutex_lock(&g_pause_mutex);
  g_pause_acked = 0;
  g_pause_request = 1;

  uint64_t one = 1;
  ssize_t wr1 = write(g_pause_event_fd, &one, sizeof(one));
  (void)wr1;

  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  ts.tv_sec += timeout_ms / 1000;
  ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
  if (ts.tv_nsec >= 1000000000L) {
    ts.tv_sec++;
    ts.tv_nsec -= 1000000000L;
  }

  int rc = 0;
  while (!g_pause_acked) {
    if (pthread_cond_timedwait(&g_pause_cond, &g_pause_mutex, &ts) ==
        ETIMEDOUT) {
      rc = -1;
      g_pause_request = 0;
      break;
    }
  }
  pthread_mutex_unlock(&g_pause_mutex);

  ssize_t wr2 = write(g_pause_event_fd, &one, sizeof(one));
  (void)wr2;
  return rc;
}

void reactor_resume(void) {
  if (g_pause_event_fd < 0)
    return;
  g_pause_request = 0;
  uint64_t one = 1;
  ssize_t wr3 = write(g_pause_event_fd, &one, sizeof(one));
  (void)wr3;
}

int react_entrence(unsigned short port, kvs_handler hd) {

  tokenPoolInit();
  epfd = epoll_create(1);

  g_pause_event_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (g_pause_event_fd >= 0)
    event_register(g_pause_event_fd, EPOLLIN);

  int i = 0;

  for (i = 0; i < MAX_PORTS; i++) {

    int sockfd = init_server(port + i);

    conn_list[sockfd].fd = sockfd;
    conn_list[sockfd].r_action.recv_callback = accept_cb;

    set_event(sockfd, EPOLLIN, 1);
  }

  /* 如果是 Slave 模式，将 g_slave_fd 注册到 epoll 接收写命令 */
  if (g_config.enable_slave && g_slave_fd >= 0) {
    /* ET模式必须：g_slave_fd 是阻塞 socket，必须转为非阻塞，
     * 否则 recv_cb 的 while(1) 循环会在第二次 recv() 时阻塞，
     * 卡死整个事件循环，导致 listen fd 无法 accept 新连接 */
    int flags = fcntl(g_slave_fd, F_GETFL, 0);
    fcntl(g_slave_fd, F_SETFL, flags | O_NONBLOCK);

    event_register(g_slave_fd, EPOLLIN);
  }

  while (1) { // mainloop

    /* 暂停屏障：同步线程请求后，停在命令边界 */
    if (g_pause_request && !g_paused) {
      g_paused = 1;
      pause_set_acked(1);
    }
    if (!g_pause_request && g_paused) {
      g_paused = 0;
      reactor_resume_drain();
    }

    struct epoll_event events[32] = {0};
    /* 有阻塞等待者时按最近 deadline 唤醒，兜底 1000ms；否则永久等待 */
    int timeout = g_paused ? 1000 : blocked_wait_timeout();
    int nready = epoll_wait(epfd, events, 32, timeout);

    int i = 0;
    for (i = 0; i < nready; i++) {

      int connfd = events[i].data.fd;

      if (connfd == g_pause_event_fd) {
        uint64_t v;
        while (read(g_pause_event_fd, &v, sizeof(v)) > 0) {
        }
        continue;
      }

      if (connfd < 0 || connfd >= CONNECTION_SIZE) continue;

      if (g_pause_request && !g_paused) {
        g_paused = 1;
        pause_set_acked(1);
      }
      if (g_paused) continue;

      conn_t *conn = &conn_list[connfd];
      if (conn->fd != connfd) continue; /* 同一轮内已关闭/复用 */

      if (events[i].events & EPOLLIN) {
        conn->r_action.recv_callback(connfd);
        if (conn_list[connfd].fd != connfd) continue;
      }

      if (events[i].events & EPOLLOUT) {
        conn_list[connfd].send_callback(connfd);
        if (conn_list[connfd].fd != connfd) continue;
      }

      /* 对端关闭/错误：先处理完可读数据，再清理（阻塞等待者尤其重要） */
      if ((events[i].events & (EPOLLRDHUP | EPOLLHUP | EPOLLERR)) &&
          connfd != g_listen_fd) {
        close_conn(connfd);
      }
    }

    if (!g_paused) {
      /* 超时：给所有到期等待者回 *-1 */
      blocked_expire();

      /* push 唤醒：本轮结束时统一处理，避免在 push 路径内递归 */
      if (g_ready_pending) {
        g_ready_pending = 0;
        service_blocked();
      }
    }

    /* 统一提交本轮的异步写，再回收完成事件（RDB 也走 io_uring） */
    uringFlush();
    uringProcessCqes();
  }
}
