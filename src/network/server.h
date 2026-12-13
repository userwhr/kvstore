#include "kvstore.h"
#include "resp.h"
#ifndef __SERVER_H__
#define __SERVER_H__

#define BUFFER_LENGTH (1024 * 10)
#define MAX_SEND_QUEUE 256
#define RBUF_INIT_CAP 4096 * 2
#define RBUF_MAX_CAP (16 * 1024 * 1024)
#define WBUF_MAX_CAP (16 * 1024 * 1024)

/* 单条 BLPOP/BRPOP 最多等待的 key 个数（受 tokens[20] 限制） */
#define MAX_BLOCK_KEYS KVS_LIST_MAX_TOKENS

/* 连接状态（FEAT-001 §5.2） */
typedef enum {
  CONN_IDLE = 0,   /* 正常收发 */
  CONN_BLOCKED = 1 /* BLPOP/BRPOP 挂起中 */
} conn_state_t;

typedef int (*RCALLBACK)(int fd);

// 连接结构体：动态接收缓冲区 + 零拷贝发送队列
typedef struct conn {
  int fd;
  int is_slave; // 标记此连接是否为 Slave

  // 接收缓存（动态分配，懒分配+翻倍扩容）
  char *rbuffer; // 动态分配的接收缓冲区
  int rbuf_cap;  // 当前容量
  int rpos;      // 读指针（已解析到的位置）
  int rlength;   // 有效数据末尾位置

  // 发送队列（零拷贝设计，完全保留）
  char *wbuffer;  // 动态响应缓冲区
  int wbuf_cap;   // 当前容量
  uint32_t send_len_queue[MAX_SEND_QUEUE];
  uint32_t send_off_queue[MAX_SEND_QUEUE];
  int send_queue_head;
  int send_queue_tail;
  int send_queue_cnt;

  // ---------------- 阻塞状态（BLPOP/BRPOP，FEAT-001 §5.2） ----------------
  conn_state_t state;              // 连接状态
  int block_is_left;               // 1=BLPOP，0=BRPOP
  int block_key_cnt;               // 等待的 key 数量
  char *block_keys[MAX_BLOCK_KEYS]; // 拷贝的 key（strdup/free）
  int64_t block_deadline_ms;       // 绝对超时时刻（monotonic ms），0=永久
  int need_read;                   // 1=socket 可能还有未读数据，flush 后需继续读
  uint8_t too_large;               // 1=单条命令超过接收缓冲上限
  struct conn *block_next;         // 全局等待链表（FIFO：头插尾取）
  struct conn *block_prev;         // 双向便于 O(1) 摘除（断开/超时）
  // 批量解析结果：IO 线程解析、主线程执行；cmds/toks 指向本线程固定上下文
  struct {
    resp_cmd_t *cmds; // 本连接的命令描述数组
    char **toks;      // token 指针数组的起点
    int *tok_lens;    // token 长度（zero-copy 用）
    uint8_t *tok_zc;  // 1 = token 指向接收缓冲区，未 NUL 结尾
    int ncmds;        // 命令条数
    int base;         // 解析起点（conn->rpos）
    int len;          // 本次解析的可用字节数
    int status;       // RESP_PARSE_*（含 PROTO / BUDGET）
    uint8_t valid;    // 1 = 有待执行结果
    uint8_t defer;    // 1 = 本轮解析预算耗尽，交由主线程串行处理
  } pres;
  int read_status;           // 0=正常，1=recv 错误，2=EOF（主线程负责收尾）
  uint32_t epoll_events;     // 当前 epoll 关注的事件，用于跳过无意义的 MOD

  union {
    RCALLBACK recv_callback;
    RCALLBACK accept_callback;
  } r_action;
  RCALLBACK send_callback;
} conn_t;
int set_event(int fd, int event, int flag);
int event_register(int fd, int event);

/* 主线程暂停屏障（复制交接用）：reactor_pause 返回 0 表示已停在命令边界 */
int reactor_pause(int timeout_ms);
void reactor_resume(void);
#endif
