#ifndef __KVSTORE_H
#define __KVSTORE_H

#include "config.h"
#include "iouringTodesk.h"
#include "kvs_persist.h"
#include "list.h"
#include "mempool.h"
#include "rbtree.h"
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// kvstore.c 中的宏定义
#define KV_MAX 1024 // 单条指令支持的最大tokens数

/* 单条 PUSH 命令最多元素个数 / 单条 BLPOP 最多 key 个数（受 tokens[20] 限制） */
#define KVS_LIST_MAX_TOKENS 18

// 客户端类型
#define CLIENT_TYPE_NORMAL 0
#define CLIENT_TYPE_SLAVE 1

// kvs_filter_protocol 返回值结构体
typedef struct {
  int len;         // 响应长度（原返回值）
  int client_type; // 客户端类型：CLIENT_TYPE_NORMAL 或 CLIENT_TYPE_SLAVE
  int need_aof;    // 是否需要 AOF 落盘（写命令成功时为 1，写入原始 msg）
  int need_repl;   // 是否需要写入复制 backlog（need_aof 之外的补充，如 FLUSHALL）
  // ---- List/阻塞扩展（FEAT-001） ----
  int no_reply;       // 1 = 命令已挂起为阻塞态，本次不产生任何响应
  int list_pushed;    // 1 = 本次执行了 LPUSH/RPUSH，需要唤醒阻塞等待者
  const char *aof_cmd; // 非 NULL：AOF 改写为 `<aof_cmd> <aof_key>`（如 LPOP/RPOP）
  const char *aof_key; // 改写时使用的 key（指向 tokens，调用方需在释放前写完 AOF）
} kvs_result_t;

// kvstore.c的函数
typedef kvs_result_t (*kvs_handler)(int fd, char *tokens[], char *msg, int count,
                                    char *response, int resp_cap);
void kvs_init(void);
int kvs_protocol(char *msg, int length, char *response);
int execute_recovered_cmds(const char *file);
int react_entrence(unsigned short port, kvs_handler hd);
int nytco_start(int port, kvs_handler hd);
int kvs_split_multi_cmd(char *msg, char *cmds[]);
int kvs_split_token(char *msg, char *tokens[]);
kvs_result_t kvs_filter_protocol(int fd, char *tokens[], char *msg, int count,
                                 char *response, int resp_cap);

/* WAL 预写：修改存储引擎前先把原始命令追加进 AOF；返回 1 表示已预写 */
int kvs_aof_prelog(char *tokens[], int argc, const char *msg, int msg_len);

// Cmd.c 命令哈希表
void cmdHashTableInit(void);
int cmdHashLookup(const char *cmd, int cmd_len);

// Reactor 的 listen fd（在 reactor.c 中定义）
extern int g_listen_fd;

// Slave 模式下：与 Master 的连接 fd（在 slave_service.c 中设置）
// 仅在 Slave 端使用，Master 端使用 slave_manager.h 中的 API 管理多个 Slave
extern int g_slave_fd;

// List 存储（独立命名空间，FEAT-001）
extern kvs_list_store_t *global_list;

// Reactor 阻塞框架（reactor.c）：把当前连接挂起等待 keys 中的列表出现元素。
// timeout_ms <= 0 表示永久阻塞。返回 0 成功挂起，-1 失败。
int conn_block_on_keys(int fd, char *const keys[], int key_cnt, int is_left,
                       int64_t timeout_ms);

// 不直接使用系统调用分配内存，优势:跨平台能力
void *kvs_malloc(size_t size);
void kvs_free(void *table);

enum {
  KVS_CMD_START = 0,
  KVS_CMD_SET = KVS_CMD_START,
  KVS_CMD_GET,
  KVS_CMD_DEL,
  KVS_CMD_MOD,
  KVS_CMD_EXIST,
  // rbtree
  KVS_CMD_RSET,
  KVS_CMD_RGET,
  KVS_CMD_RDEL,
  KVS_CMD_RMOD,
  KVS_CMD_REXIST,
  // hash
  KVS_CMD_HSET,
  KVS_CMD_HGET,
  KVS_CMD_HDEL,
  KVS_CMD_HMOD,
  KVS_CMD_HEXIST,
  // skiplist
  KVS_CMD_SKSET,
  KVS_CMD_SKGET,
  KVS_CMD_SKDEL,
  KVS_CMD_SKMOD,
  KVS_CMD_SKEXIST,
  SAVE,
  COMMAND,
  SYNC,
  ECHO,
  FLUSHALL,
  DBCOUNT,
  PING,
  CONFIG_CMD,
  // list（FEAT-001，顺序必须与 Cmd.c 的 command[] 严格一致）
  KVS_CMD_LPUSH,
  KVS_CMD_RPUSH,
  KVS_CMD_LPOP,
  KVS_CMD_RPOP,
  KVS_CMD_BLPOP,
  KVS_CMD_BRPOP,
  KVS_CMD_LLEN,
  KVS_CMD_LRANGE,
  KVS_CMD_MAX,
};
#endif
