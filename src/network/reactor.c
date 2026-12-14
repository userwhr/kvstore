#include "resp.h"
#include "server.h"
#include "iouringTodesk.h"
#include "kvs_persist.h"
#include "kvs_rocksdb.h"
#include "config.h"
#include "slave_manager.h"
#include "repl_backlog.h"
#include "startup.h"
#include "thread_pool.h"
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

#define CONN_INIT_CAP 1024     /* 连接表初始槽数 */
#define CONN_MAX_CAP (1 << 20) /* 连接表上限，受进程 fd 上限约束 */
#define MAX_PORTS 1

/* 运行期上限：MAX_BULK_LEN 配置；未加载配置时回退 16MB */
static int max_bulk_len(void) {
  return g_config.max_bulk_len > 0 ? g_config.max_bulk_len : (16 * 1024 * 1024);
}
#define RBUF_MAX_CAP (max_bulk_len())
#define WBUF_MAX_CAP (max_bulk_len())

/* 单条命令响应预留空间：< 4KB 先 flush 再解析，防止写爆 wbuffer */
#define RESP_MIN_RESERVE 4096

extern file_content_t *kvs_log;
int accept_cb(int fd);
int recv_cb(int fd);
int send_cb(int fd);

int epfd = 0;
int g_listen_fd = -1; /* Reactor 的 listen fd，暴露给外部使用 */
int g_slave_fd =
    -1; /* Slave 模式下：与 Master 的连接 fd，Master 端不使用 */

/* 连接表：fd -> conn 槽，按需扩容；槽对象地址稳定，扩容不会搬动 */
static conn_t **conn_list = NULL;
static int conn_cap = 0;
static int conn_maxfd = 2;

/* 取已分配的槽；超出容量或从未分配时返回 NULL */
static conn_t *conn_at(int fd) {
  if (fd < 0 || fd >= conn_cap) return NULL;
  return conn_list[fd];
}

/* 确保 fd 有槽：指针表按需翻倍扩容，槽对象只分配一次、不移动 */
static conn_t *conn_ensure(int fd) {
  if (fd < 0 || fd >= CONN_MAX_CAP) return NULL;

  if (fd >= conn_cap) {
    int cap = conn_cap ? conn_cap : CONN_INIT_CAP;
    while (cap <= fd) cap <<= 1;
    if (cap > CONN_MAX_CAP) cap = CONN_MAX_CAP;
    conn_t **p = realloc(conn_list, (size_t)cap * sizeof(*p));
    if (!p) return NULL;
    memset(p + conn_cap, 0, (size_t)(cap - conn_cap) * sizeof(*p));
    conn_list = p;
    conn_cap = cap;
  }

  if (!conn_list[fd]) {
    conn_list[fd] = calloc(1, sizeof(conn_t));
    if (!conn_list[fd]) return NULL;
  }
  if (fd > conn_maxfd) conn_maxfd = fd;
  return conn_list[fd];
}

/* IO 线程池：IO 线程并行 recv+解析，主线程串行执行 */
#define IO_MAX_THREADS 8

typedef struct {
  resp_batch_t batch;
  resp_cmd_t cmds[RESP_BATCH_MAX_CMDS];
  char *toks[RESP_BATCH_MAX_TOKS];
  int tok_lens[RESP_BATCH_MAX_TOKS];
  uint8_t tok_zc[RESP_BATCH_MAX_TOKS];
} io_ctx_t;

typedef struct {
  int *fds;
  int n;
  int nthreads;
} io_round_t;

static io_ctx_t *g_io_ctx = NULL; /* [g_io_threads]，下标 0 固定给主线程 */
static int g_io_threads = 1;      /* 含主线程的总数 */
static tp_pool_t *g_io_pool = NULL;

/* 暂停屏障：同步线程在表关账前暂停主线程 */
static int g_pause_event_fd = -1;
static volatile int g_pause_request = 0;
static volatile int g_pause_acked = 0;
static volatile int g_paused = 0;
static pthread_mutex_t g_pause_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pause_cond = PTHREAD_COND_INITIALIZER;

/* 阻塞等待链表（FIFO，单线程内无需加锁） */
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
  if (off < 0 || len < 0 || off + len > c->wbuf_cap) return -1;
  c->send_off_queue[c->send_queue_tail] = (uint32_t)off;
  c->send_len_queue[c->send_queue_tail] = (uint32_t)len;
  c->send_queue_tail = (c->send_queue_tail + 1) % MAX_SEND_QUEUE;
  c->send_queue_cnt++;
  return 0;
}

/* Redis SDS 风格：小于 1MB 翻倍，大块每次只多加 1MB */
#define RESP_MAX_PREALLOC (1024 * 1024)

static int grow_cap(int cur, int need) {
  if (need <= cur) return cur;
  if (need < RESP_MAX_PREALLOC) {
    int cap = cur > 0 ? cur : 1024;
    while (cap < need)
      cap *= 2;
    return cap;
  }
  return need + RESP_MAX_PREALLOC;
}

/* 按需扩容响应缓冲区 */
static int conn_ensure_wbuf(conn_t *c, int need) {
  if (need <= c->wbuf_cap) return 0;
  if (need > WBUF_MAX_CAP) return -1;

  int cap = grow_cap(c->wbuf_cap, need);
  if (cap > WBUF_MAX_CAP) cap = WBUF_MAX_CAP;
  if (cap < need) return -1;

  char *p = realloc(c->wbuffer, (size_t)cap);
  if (!p) return -1;
  c->wbuffer = p;
  c->wbuf_cap = cap;
  return 0;
}

static void close_conn(int fd);

/* 把一段固定错误响应放入发送队列（用于协议层错误，不带业务处理） */
static int conn_reply_static(conn_t *c, const char *s) {
  int off = conn_tail_off(c);
  int len = (int)strlen(s);
  if (conn_ensure_wbuf(c, off + len) != 0) return -1;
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

/* 更新 epoll 关注事件：常驻 EPOLLIN，有待发数据时加 EPOLLOUT */
static void conn_update_events(int fd) {
  conn_t *c = conn_at(fd);
  if (!c || c->fd != fd) return;

  int ev;

  /* Master 上已交给 forwarder 的 Slave 连接：只保留断连通知，不再读数据 */
  if (c->is_slave && !g_config.enable_slave) {
    ev = EPOLLRDHUP;
    if (c->send_queue_cnt > 0) ev |= EPOLLOUT;
  } else {
    ev = EPOLLIN;
    if (c->state == CONN_BLOCKED) ev |= EPOLLRDHUP;
    if (c->send_queue_cnt > 0) ev |= EPOLLOUT;
  }

  /* 事件掩码没变就不做 epoll_ctl：每个请求能省掉 1~2 次系统调用。
   * 但带 EPOLLOUT 时必须强制 MOD：ET 模式下缓冲区写满（EAGAIN）后如果没有
   * 新边沿，epoll 不会再通知可写，队列里的响应会永久卡住。 */
  uint32_t want = (uint32_t)ev | EPOLLET;
  if (c->epoll_events == want && !(want & EPOLLOUT)) return;
  set_event(fd, ev, 0);
}

/* 解除阻塞：摘链 + 释放 key + 恢复事件 */
static void conn_unblock(conn_t *c) {
  if (c->state != CONN_BLOCKED) return;
  int fd = c->fd;
  conn_block_detach(c);
  conn_update_events(fd);
}

/* 把连接挂起为阻塞态（BLPOP/BRPOP 调用）；keys 会内部拷贝 */
int conn_block_on_keys(int fd, char *const keys[], int key_cnt, int is_left,
                       int64_t timeout_ms) {
  if (key_cnt <= 0 || key_cnt > MAX_BLOCK_KEYS) return -1;

  conn_t *c = conn_at(fd);
  if (!c || c->fd != fd || c->state == CONN_BLOCKED) return -1;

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
      if (conn_ensure_wbuf(c, base + len) == 0 &&
          conn_queue_push(c, base, len) == 0) {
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

/* 把同样的改写命令追加到复制 backlog */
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
/* 唤醒等待者：事件循环末尾按 FIFO 调用，避免在 push 路径递归 */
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
      if (need > WBUF_MAX_CAP - base ||
          c->send_queue_cnt >= MAX_SEND_QUEUE ||
          conn_ensure_wbuf(c, base + need) != 0) {
        /* 元素过大 / 队列满：放回元素并返回错误，避免缓冲区越界 */
        list_push(global_list, key, val, vlen, c->block_is_left, NULL);
        free(val);
        static const char err[] = "-ERR element too large for response buffer\r\n";
        int elen = (int)sizeof(err) - 1;
        if (conn_ensure_wbuf(c, base + elen) == 0 &&
            conn_queue_push(c, base, elen) == 0) {
          memcpy(c->wbuffer + base, err, elen);
          conn_unblock(c);
        } else {
          conn_block_detach(c);
          close_conn(fd);
        }
        break;
      }

      int n = snprintf(c->wbuffer + base, c->wbuf_cap - base,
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

      /* 唤醒时的弹出效果同步进复制 backlog（改写为 LPOP/RPOP） */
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
  conn_t *conn = conn_at(fd);
  if (!conn || conn->fd != fd) return; /* 已关闭 */

  conn_block_detach(conn);

  if (conn->is_slave) {
    fprintf(stderr, "[Reactor] Slave fd=%d disconnected\n", fd);
    /* forwarder 会通过 EOF/EPIPE 自行检测并 close 自己的 fd 副本 */
  }
  free(conn->rbuffer);
  conn->rbuffer = NULL;
  free(conn->wbuffer);
  conn->wbuffer = NULL;
  conn->wbuf_cap = 0;
  close(fd);
  epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
  conn->fd = -1;
  conn->state = CONN_IDLE;
}

/* ============================ epoll 封装 ============================ */

int set_event(int fd, int event, int flag) {
  struct epoll_event ev;
  ev.events = (uint32_t)event | EPOLLET; // 边缘触发
  ev.data.fd = fd;

  int ret = epoll_ctl(epfd, flag ? EPOLL_CTL_ADD : EPOLL_CTL_MOD, fd, &ev);
  conn_t *c = conn_at(fd);
  if (ret == 0 && c && c->fd == fd)
    c->epoll_events = ev.events;
  return ret;
}

int event_register(int fd, int event) {
  conn_t *c = conn_ensure(fd);
  if (!c) return -1;

  c->fd = fd;
  c->r_action.recv_callback = recv_cb;
  c->send_callback = send_cb;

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

    int opt = 1;
    setsockopt(clientfd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));

    /* 设置非阻塞模式，ET模式必须 */
    int flags = fcntl(clientfd, F_GETFL, 0);
    fcntl(clientfd, F_SETFL, flags | O_NONBLOCK);

    /* 按需扩容连接表；fd 复用时先清零，避免继承旧连接状态 */
    conn_t *c = conn_ensure(clientfd);
    if (!c) {
      fprintf(stderr, "[Reactor] fd=%d exceeds connection table limit\n",
              clientfd);
      close(clientfd);
      continue;
    }
    memset(c, 0, sizeof(*c));
    c->fd = clientfd;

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
static int conn_reserve_rbuf(conn_t *conn, int need) {
  if (need <= conn->rbuf_cap) return 0;
  if (need > RBUF_MAX_CAP) return -1;

  int cap = grow_cap(conn->rbuf_cap, need);
  if (cap > RBUF_MAX_CAP) cap = RBUF_MAX_CAP;
  if (cap < need) return -1;

  char *p = realloc(conn->rbuffer, (size_t)cap);
  if (!p) return -1;
  conn->rbuffer = p;
  conn->rbuf_cap = cap;
  return 0;
}

static void conn_make_room(conn_t *conn) {
  /* compact：读指针过半时把未消费数据移到开头 */
  if (conn->rpos > 0 && conn->rpos > conn->rbuf_cap / 2) {
    int remain = conn->rlength - conn->rpos;
    if (remain > 0)
      memmove(conn->rbuffer, conn->rbuffer + conn->rpos, remain);
    conn->rlength = remain;
    conn->rpos = 0;
  }

  int need = conn->rlength + 1024;
  if (need > conn->rbuf_cap)
    conn_reserve_rbuf(conn, need);
}

/* ==================== 解析结果执行（主线程串行） ==================== */

/* 执行一条已解析命令：业务处理 + 复制 backlog + 响应入队 */
static void tokens_restore(char *tokens[], int *lens, uint8_t *zc, int argc) {
  for (int t = 0; t < argc; t++)
    if (zc[t] && tokens[t]) tokens[t][lens[t]] = '\r';
}

static void execute_one_cmd(conn_t *conn, int fd, char *tokens[], int argc,
                            char *msg, int msg_len, int curr_off, int cap,
                            int *lens, uint8_t *zc) {
  /* 大 token 直接指向接收缓冲区：执行前临时补 NUL，执行后恢复 \r */
  for (int t = 0; t < argc; t++)
    if (zc[t] && tokens[t]) tokens[t][lens[t]] = '\0';

  kvs_result_t kvs_ret;
  for (int attempt = 0; attempt < 8; attempt++) {
    kvs_ret = kvs_filter_protocol(fd, tokens, lens, msg, argc,
                                  conn->wbuffer + curr_off, cap);
    if (kvs_ret.len >= 0) break;

    /* 负值 = 响应需要更多空间；扩容后重试（仅只读大响应会走到） */
    int need = -kvs_ret.len;
    if (need <= 0 || curr_off + need > WBUF_MAX_CAP ||
        conn_ensure_wbuf(conn, curr_off + need) != 0) {
      const char *emsg = "-ERR value too large\r\n";
      int elen = (int)strlen(emsg);
      if (conn_ensure_wbuf(conn, curr_off + elen) == 0) {
        memcpy(conn->wbuffer + curr_off, emsg, (size_t)elen);
        kvs_ret.len = elen;
        kvs_ret.no_reply = 0;
      } else {
        kvs_ret.len = 0;
        kvs_ret.no_reply = 1;
      }
      break;
    }
    cap = conn->wbuf_cap - curr_off;
  }
  int curr_len = kvs_ret.len;

  /* 状态持久化失败：内存已改但磁盘没落，不能回成功 */
  if (kvs_rocks_take_error()) {
    const char *emsg = "-ERR persistence failed\r\n";
    int elen = (int)strlen(emsg);
    if (curr_off + elen <= cap) {
      memcpy(conn->wbuffer + curr_off, emsg, (size_t)elen);
      curr_len = elen;
      kvs_ret.no_reply = 0;
    }
  }

  if (kvs_ret.list_pushed) g_ready_pending = 1;

  /* 复制 backlog：只记录已提交的写命令 */
  int restored = 0;
  if (!g_config.enable_slave) {
    if (kvs_ret.need_repl) {
      /* 复制的是原始命令字节：先把 NUL 恢复成 \r */
      tokens_restore(tokens, lens, zc, argc);
      restored = 1;
      if (repl_append(msg, (size_t)msg_len) == 0)
        fprintf(stderr, "[REPL] backlog append failed\r\n");
    } else if (kvs_ret.repl_cmd && kvs_ret.repl_key) {
      /* repl_key 指向 token，需要在 NUL 状态下取长度 */
      repl_append_rewritten(kvs_ret.repl_cmd, kvs_ret.repl_key);
    }
  }
  if (!restored) tokens_restore(tokens, lens, zc, argc);

  if (kvs_ret.client_type == CLIENT_TYPE_SLAVE)
    conn->is_slave = 1;

  if (kvs_ret.no_reply) /* 已挂起为阻塞态：本轮不再产生响应 */
    return;

  conn_queue_push(conn, curr_off, curr_len);
}

/* 执行一个连接本轮解析出的命令（仅主线程）；中途挂起/缓冲不足就丢弃剩余 */
static void execute_parsed(int fd) {
  conn_t *conn = conn_at(fd);
  if (!conn || conn->fd != fd || !conn->pres.valid) return;

  conn->pres.valid = 0;
  if (conn->read_status == 1) return; /* recv 出错：不再产生新响应 */

  resp_cmd_t *cmds = conn->pres.cmds;
  char **toks = conn->pres.toks;
  int *tok_lens = conn->pres.tok_lens;
  uint8_t *tok_zc = conn->pres.tok_zc;
  int base = conn->pres.base;

  for (int i = 0; i < conn->pres.ncmds; i++) {
    if (conn->state == CONN_BLOCKED || g_pause_request) return;

    int curr_off = conn_tail_off(conn);
    if (conn_ensure_wbuf(conn, curr_off + RESP_MIN_RESERVE) != 0) return;
    int cap = conn->wbuf_cap - curr_off;
    if (cap < RESP_MIN_RESERVE || conn->send_queue_cnt >= MAX_SEND_QUEUE)
      return;

    resp_cmd_t *pc = &cmds[i];
    int absoff = base + pc->off;

    /* 参数个数超限：解析器已完整消费，这里回错误即可 */
    if (pc->flags & RESP_CMD_F_OVERFLOW) {
      if (conn_reply_static(conn, "-ERR too many arguments\r\n") != 0) return;
      conn->rpos = absoff + pc->consumed;
      continue;
    }

    char *tokens[RESP_MAX_TOKENS] = {0};
    int lens[RESP_MAX_TOKENS] = {0};
    uint8_t zc[RESP_MAX_TOKENS] = {0};
    for (int t = 0; t < pc->argc; t++) {
      int idx = pc->tok_idx + t;
      tokens[t] = toks[idx];
      if (tok_lens) lens[t] = tok_lens[idx];
      if (tok_zc) zc[t] = tok_zc[idx];
    }

    execute_one_cmd(conn, fd, tokens, pc->argc, conn->rbuffer + absoff,
                    pc->consumed, curr_off, cap, lens, zc);
    conn->rpos = absoff + pc->consumed;

    if (conn->state == CONN_BLOCKED) return;
  }

  /* 协议错误：与旧实现一致，丢弃当前接收缓冲区里的全部内容 */
  if (conn->pres.status == RESP_PARSE_PROTO) {
    conn_reply_static(conn, "-ERR protocol error\r\n");
    conn->rpos = base + conn->pres.len;
  }
}

/* 解析连接缓冲区里的完整命令，结果追加进本线程的 g_io_ctx[wid] */
static void conn_parse_phase(conn_t *conn, int wid) {
  conn->pres.valid = 0;
  conn->pres.defer = 0;

  if (conn->state == CONN_BLOCKED) return;

  int avail = conn->rlength - conn->rpos;
  if (avail <= 0) return;

  io_ctx_t *x = &g_io_ctx[wid];
  resp_batch_t *b = &x->batch;

  /* 本轮预算连一条命令都放不下：留给主线程串行补处理 */
  if (b->ncmds >= b->max_cmds ||
      b->max_toks - b->ntok < RESP_MAX_TOKENS ||
      b->arena_cap - b->arena_used < 8192) {
    conn->pres.defer = 1;
    return;
  }

  int cmd_start = b->ncmds;
  int n = respParseBatch(conn->rbuffer + conn->rpos, avail, b);

  conn->pres.cmds = &b->cmds[cmd_start];
  /* tok_idx 是相对 b->toks 的绝对下标，这里保留整个 token 数组的基址 */
  conn->pres.toks = b->toks;
  conn->pres.tok_lens = b->tok_lens;
  conn->pres.tok_zc = b->tok_zc;
  conn->pres.ncmds = n;
  conn->pres.base = conn->rpos;
  conn->pres.len = avail;
  conn->pres.status = b->status;
  conn->pres.valid = 1;
}

/* 接收缓冲到上限仍是一条不完整命令：说明这条命令本身超限 */
static int conn_cmd_too_large(conn_t *c) {
  if (c->too_large) return 1;
  return c->rpos == 0 && c->rlength >= c->rbuf_cap &&
         c->rbuf_cap >= RBUF_MAX_CAP && c->pres.valid && c->pres.ncmds == 0 &&
         c->pres.status == RESP_PARSE_INCOMPLETE;
}

/* 超限关闭前丢弃已到达的输入，避免 close 触发 RST 冲掉错误响应 */
static void conn_drain_input(int fd) {
  char buf[8192];
  for (int i = 0; i < 8192; i++) {
    ssize_t n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
    if (n <= 0) break;
  }
}

/* IO 线程：只把 socket 里已就绪的数据搬进 rbuffer，不执行任何命令 */
static void conn_read_phase(int fd, int wid) {
  conn_t *conn = conn_at(fd);
  if (!conn || conn->fd != fd) return;

  conn->read_status = 0;

  /* 已交给 forwarder 的 Slave 连接不归 Reactor 读 */
  if (!g_config.enable_slave && conn->is_slave) return;

  if (ensure_rbuffer(conn) != 0) {
    conn->read_status = 1;
    return;
  }

  for (;;) {
    conn_make_room(conn);
    int space = conn->rbuf_cap - conn->rlength;

    /* 大 bulk：只读到当前参数末尾，避免多读/整块翻倍 */
    int avail = conn->rlength - conn->rpos;
    int hint = respReadHint(conn->rbuffer + conn->rpos, avail);
    int want = 0;
    if (hint > avail) {
      want = hint - avail;
      if (want > space) {
        if (conn->rlength + want > RBUF_MAX_CAP) {
          conn->too_large = 1;
          break;
        }
        if (conn_reserve_rbuf(conn, conn->rlength + want) != 0) {
          conn->need_read = 1;
          break;
        }
        space = conn->rbuf_cap - conn->rlength;
      }
    }

    if (space <= 0) { /* 用户态缓冲区已满：socket 里可能还有数据 */
      conn->need_read = 1;
      break;
    }

    int toread = space;
    if (want > 0 && want < toread) toread = want;

    ssize_t ret = recv(fd, conn->rbuffer + conn->rlength, (size_t)toread, 0);
    if (ret < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        conn->need_read = 0; /* socket 已读空 */
        break;
      }
      conn->read_status = 1; /* 其他错误：主线程在屏障后 close */
      return;
    }
    if (ret == 0) {
      /* 对端关闭：已经收到的完整命令仍要解析/执行（客户端可能只是半关闭），
       * 解析完再交给主线程收尾，不能直接 return 丢掉缓冲区 */
      conn->read_status = 2;
      break;
    }
    conn->rlength += (int)ret;

    /* 阻塞期间只收不解析，保持与旧行为一致 */
    if (conn->state == CONN_BLOCKED) continue;
  }

  conn_parse_phase(conn, wid);
}

/* fork-join 任务体：按 worker 下标做 stride 分片，负载比连续分片更均匀 */
static void io_round_read(void *arg, int wid) {
  io_round_t *r = (io_round_t *)arg;
  respBatchReset(&g_io_ctx[wid].batch);

  for (int i = wid; i < r->n; i += r->nthreads) {
    int fd = r->fds[i];
    if (fd < 0) continue;
    conn_read_phase(fd, wid);
  }
}

/* 单线程路径：解析并执行完缓冲区里的命令 */
static int process_buffered(int fd) {
  conn_t *conn = conn_at(fd);
  if (!conn || conn->fd != fd) return -1;

  int guard = 0;
  while (guard++ < 4096) {
    if (conn->state == CONN_BLOCKED || g_pause_request) break;
    if (conn->rpos >= conn->rlength) break;
    if (conn->send_queue_cnt >= MAX_SEND_QUEUE) break;
    if (conn_ensure_wbuf(conn, conn_tail_off(conn) + RESP_MIN_RESERVE) != 0)
      break;

    int before = conn->rpos;
    respBatchReset(&g_io_ctx[0].batch);
    conn_parse_phase(conn, 0);
    if (!conn->pres.valid) break;

    int status = conn->pres.status;
    execute_parsed(fd);
    if (status != RESP_PARSE_BUDGET) break; /* 不完整/协议错：不会再有完整命令 */
    if (conn->rpos == before) break;
  }

  conn_update_events(fd);
  return 0;
}

int recv_cb(int fd) {
  conn_t *conn = conn_at(fd);
  if (!conn || conn->fd != fd) return -1;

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

    int avail = conn->rlength - conn->rpos;
    int hint = respReadHint(conn->rbuffer + conn->rpos, avail);
    int want = 0;
    if (hint > avail) {
      want = hint - avail;
      if (want > space) {
        if (conn->rlength + want > RBUF_MAX_CAP) {
          conn->too_large = 1;
          break;
        }
        if (conn_reserve_rbuf(conn, conn->rlength + want) != 0) {
          conn->need_read = 1;
          break;
        }
        space = conn->rbuf_cap - conn->rlength;
      }
    }

    if (space <= 0) { /* 用户态缓冲区已满：socket 里可能还有数据 */
      conn->need_read = 1;
      break;
    }

    int toread = space;
    if (want > 0 && want < toread) toread = want;

    ret = recv(fd, conn->rbuffer + conn->rlength, toread, 0);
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

    /* 阻塞期间只收不解析，数据留给解除阻塞后的 process_buffered */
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
  conn_t *conn = conn_at(fd);
  if (!conn || conn->fd != fd) return -1;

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

  /* 已交给 forwarder 的 Slave 连接不再读，只保留 RDHUP 清理 */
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

  /* 队列已清空：继续处理之前因队列满而暂停解析的数据 */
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
  for (int fd = 3; fd <= conn_maxfd; fd++) {
    if (fd == g_pause_event_fd)
      continue;
    conn_t *c = conn_at(fd);
    if (!c || c->fd != fd)
      continue;
    /* master 侧的 slave fd 由 sync 线程读，reactor 不碰 */
    if (c->is_slave && !g_config.enable_slave)
      continue;
    if (c->state == CONN_BLOCKED)
      continue;
    if (c->r_action.recv_callback)
      c->r_action.recv_callback(fd);
    c = conn_at(fd);
    if (!c || c->fd != fd)
      continue;
    if (c->send_queue_cnt > 0 && c->send_callback)
      c->send_callback(fd);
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

int react_entrence(unsigned short port) {

  tokenPoolInit();
  epfd = epoll_create(1);

  g_pause_event_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (g_pause_event_fd >= 0)
    event_register(g_pause_event_fd, EPOLLIN);

  int i = 0;

  for (i = 0; i < MAX_PORTS; i++) {

    int sockfd = init_server(port + i);

    conn_t *lc = conn_ensure(sockfd);
    if (lc) {
      lc->fd = sockfd;
      lc->r_action.recv_callback = accept_cb;
    }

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

  /* ==================== 初始化 IO 线程池（FEAT-002） ==================== */
  int want = g_config.io_threads;
  long cpus = sysconf(_SC_NPROCESSORS_ONLN);
  if (cpus < 1)
    cpus = 1;
  if (want < 1)
    want = 1;
  if (want > (int)cpus)
    want = (int)cpus;
  if (want > IO_MAX_THREADS)
    want = IO_MAX_THREADS;

  g_io_ctx = (io_ctx_t *)calloc((size_t)want, sizeof(io_ctx_t));
  if (!g_io_ctx) {
    want = 1;
    g_io_ctx = (io_ctx_t *)calloc(1, sizeof(io_ctx_t));
  }
  if (!g_io_ctx) {
    fprintf(stderr, "[Reactor] io ctx alloc failed\n");
    _exit(1);
  }
  for (int t = 0; t < want; t++) {
    char *arena = (char *)malloc(RESP_BATCH_ARENA);
    if (!arena) {
      fprintf(stderr, "[Reactor] arena alloc failed\n");
      _exit(1);
    }
    respBatchInit(&g_io_ctx[t].batch, g_io_ctx[t].cmds, RESP_BATCH_MAX_CMDS,
                  g_io_ctx[t].toks, RESP_BATCH_MAX_TOKS, arena,
                  RESP_BATCH_ARENA);
    g_io_ctx[t].batch.tok_lens = g_io_ctx[t].tok_lens;
    g_io_ctx[t].batch.tok_zc = g_io_ctx[t].tok_zc;
  }

  g_io_threads = 1;
  if (want > 1) {
    g_io_pool = tp_create(want - 1);
    g_io_threads = tp_worker_count(g_io_pool) + 1;
    if (g_io_threads < 1)
      g_io_threads = 1;
  }
  log_info("Reactor      : %s (%d IO thread(s))",
           g_io_threads > 1 ? "parallel recv+parse, serial execute" : "serial",
           g_io_threads);
  startup_ready(port);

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

    struct epoll_event events[64] = {0};
    /* 有阻塞等待者时按最近 deadline 唤醒，兜底 1000ms；否则永久等待 */
    int timeout = g_paused ? 1000 : blocked_wait_timeout();
    int nready = epoll_wait(epfd, events, 64, timeout);

    int pending[64];
    int npending = 0;
    struct {
      int fd;
      int want_send;
      int want_close;
    } evs[64];
    int nev = 0;

    /* ---- 阶段 1：分类事件；listen fd 当场 accept ---- */
    for (int i = 0; i < nready; i++) {

      int connfd = events[i].data.fd;

      if (connfd == g_pause_event_fd) {
        uint64_t v;
        while (read(g_pause_event_fd, &v, sizeof(v)) > 0) {
        }
        continue;
      }

      if (connfd < 0) continue;

      if (g_pause_request && !g_paused) {
        g_paused = 1;
        pause_set_acked(1);
      }
      if (g_paused) continue;

      conn_t *conn = conn_at(connfd);
      if (!conn || conn->fd != connfd) continue; /* 同一轮内已关闭/复用 */

      int is_listen = (conn->r_action.recv_callback == accept_cb);
      if (events[i].events & EPOLLIN) {
        if (is_listen)
          accept_cb(connfd);
        else
          pending[npending++] = connfd;
      }

      evs[nev].fd = connfd;
      evs[nev].want_send = (events[i].events & EPOLLOUT) != 0;
      evs[nev].want_close =
          (events[i].events & (EPOLLRDHUP | EPOLLHUP | EPOLLERR)) != 0 &&
          connfd != g_listen_fd;
      nev++;
    }

    /* ---- 阶段 2：IO 线程并行 recv + RESP 解析（只读 socket，不改数据） ---- */
    if (npending > 0) {
      io_round_t round;
      round.fds = pending;
      round.n = npending;
      if (g_io_threads > 1 && npending >= g_io_threads) {
        round.nthreads = g_io_threads;
        tp_run(g_io_pool, io_round_read, &round);
      } else {
        round.nthreads = 1;
        io_round_read(&round, 0);
      }
    }

    /* ---- 阶段 3：主线程串行执行；数据结构只在这里被修改 ---- */
    int deferred[64];
    int ndefer = 0;
    for (int i = 0; i < npending; i++) {
      int fd = pending[i];
      conn_t *conn = conn_at(fd);
      if (!conn || conn->fd != fd) continue;

      if (conn_cmd_too_large(conn)) {
        conn_reply_static(conn, "-ERR command too large\r\n");
        send_cb(fd);
        conn = conn_at(fd);
        if (conn && conn->fd == fd) conn_drain_input(fd);
        close_conn(fd);
        continue;
      }

      int need_inline = 0;
      if (conn->pres.valid && conn->pres.status == RESP_PARSE_BUDGET)
        need_inline = 1;
      if (conn->pres.defer)
        need_inline = 1;

      execute_parsed(fd);

      conn = conn_at(fd);
      if (need_inline && conn && conn->fd == fd && conn->read_status != 1)
        deferred[ndefer++] = fd;
    }

    /* 解析预算之外的剩余命令：主线程串行补处理（罕见路径） */
    for (int i = 0; i < ndefer; i++) {
      int fd = deferred[i];
      conn_t *c = conn_at(fd);
      if (c && c->fd == fd)
        process_buffered(fd);
    }

    /* ---- 阶段 4：发送本轮产生的响应；need_read 的连接继续读 ---- */
    for (int i = 0; i < npending; i++) {
      int fd = pending[i];
      conn_t *conn = conn_at(fd);
      if (!conn || conn->fd != fd || conn->read_status == 1) continue;

      /* 持续 "发队列 → 继续处理缓冲区 → 再发" 直到没有进展或 EAGAIN，
       * 避免每个 256 条响应就回 epoll 等一次 EPOLLOUT */
      for (int guard = 0; guard < 4096; guard++) {
        conn = conn_at(fd);
        if (!conn || conn->fd != fd) break;
        if (conn->send_queue_cnt == 0 && conn->rpos >= conn->rlength &&
            !conn->need_read)
          break;

        int q_before = conn->send_queue_cnt;
        int pos_before = conn->rpos;
        send_cb(fd);
        conn = conn_at(fd);
        if (!conn || conn->fd != fd) break;
        if (conn->send_queue_cnt == q_before && conn->rpos == pos_before)
          break; /* 写不出去（EAGAIN）且没有新进展，等 EPOLLOUT */
      }
    }
    for (int i = 0; i < nev; i++) {
      int fd = evs[i].fd;
      if (!evs[i].want_send) continue;
      conn_t *conn = conn_at(fd);
      if (!conn || conn->fd != fd || conn->read_status == 1) continue;
      send_cb(fd);
    }

    /* ---- 阶段 5：收尾（EOF / recv 出错 / 对端 RDHUP） ---- */
    for (int i = 0; i < nev; i++) {
      int fd = evs[i].fd;
      if (fd == g_listen_fd) continue;
      conn_t *conn = conn_at(fd);
      if (!conn || conn->fd != fd) continue;
      if (evs[i].want_close || conn->read_status)
        close_conn(fd);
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
