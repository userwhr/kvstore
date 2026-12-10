#include "kvstore.h"
#include "config.h"
#include "kvs_rocksdb.h"
#include "list.h"
#include "repl_backlog.h"
#include "server.h"
#include "slave_manager.h"
#include "traversal.h"
#ifdef USE_JEMALLOC
#include <jemalloc/jemalloc.h>
#else
#include <malloc.h>
#endif
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

extern file_content_t *kvs_log; // 日志文件mmap以及信息存储的结构体
extern file_content_t *Icr_log;
extern char *command[];
extern int COMMAND_COUNT;

// 声明函数
int kvs_split_token(char *msg, char *tokens[]);
// 新增：按&&拆分多条指令
int kvs_split_multi_cmd(char *msg, char *cmds[]);

// 原有全局变量定义...
kvs_array_t *global_array = NULL;
kvs_rbtree_t *global_rbtree = NULL;
kvs_hash_t *global_hash = NULL;
kvs_skiplist_t *global_skiplist = NULL;
kvs_list_store_t *global_list = NULL; // List 独立命名空间（FEAT-001）

/* 有界 RESP 响应写入器：保证大响应绝不写越 wbuffer */
typedef struct {
  char *buf;
  int len;
  int cap;
  int overflow;
} resp_writer_t;

static void rw_init(resp_writer_t *w, char *buf, int cap) {
  w->buf = buf;
  w->len = 0;
  w->cap = cap > 0 ? cap : 0;
  w->overflow = 0;
  if (w->cap > 0) w->buf[0] = '\0';
}

static void rw_raw(resp_writer_t *w, const char *s, int n) {
  if (w->overflow || n <= 0 || !s) return;
  if (w->len + n >= w->cap) {
    w->overflow = 1;
    return;
  }
  memcpy(w->buf + w->len, s, n);
  w->len += n;
  w->buf[w->len] = '\0';
}

static void rw_str(resp_writer_t *w, const char *s) {
  if (!s) return;
  rw_raw(w, s, (int)strlen(s));
}

static void rw_fmt(resp_writer_t *w, const char *fmt, ...) {
  if (w->overflow) return;
  int avail = w->cap - w->len;
  if (avail <= 1) {
    w->overflow = 1;
    return;
  }
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(w->buf + w->len, (size_t)avail, fmt, ap);
  va_end(ap);
  if (n < 0) {
    w->overflow = 1;
    return;
  }
  if (n >= avail) {
    w->len = w->cap - 1;
    w->overflow = 1;
    return;
  }
  w->len += n;
}

static void rw_bulk(resp_writer_t *w, const char *data, size_t len) {
  rw_fmt(w, "$%zu\r\n", len);
  if (w->overflow) return;
  rw_raw(w, data, (int)len);
  rw_raw(w, "\r\n", 2);
}

/* 解析整数（严格：必须是完整十进制整数，不允许空格/尾部字符） */
static int parse_llong(const char *s, long long *out) {
  if (!s || !*s) return -1;
  errno = 0;
  char *end = NULL;
  long long v = strtoll(s, &end, 10);
  if (errno != 0 || end == s || (end && *end != '\0')) return -1;
  if (out) *out = v;
  return 0;
}

/* redis 风格参数个数错误 */
static int resp_wrong_args(char *response, int resp_cap, const char *name) {
  int n = snprintf(response, (size_t)resp_cap,
                   "-ERR wrong number of arguments for '%s' command\r\n", name);
  return n > 0 ? n : 0;
}

// 原有kvs_init函数...
void kvs_init(void) {
  if (g_config.enable_array) {
    global_array = (kvs_array_t *)malloc(sizeof(kvs_array_t));
    if (global_array == NULL) {
      perror("malloc global_array failed");
      exit(-1);
    }
    memset(global_array, 0, sizeof(kvs_array_t));
    array_creat(global_array);
  }
  if (g_config.enable_rbtree) {
    global_rbtree = (kvs_rbtree_t *)malloc(sizeof(kvs_rbtree_t));
    if (global_rbtree == NULL) {
      perror("malloc global_rbtree failed");
      exit(-1);
    }
    rbtree_create(global_rbtree);
  }
  if (g_config.enable_hash) {
    global_hash = (kvs_hash_t *)malloc(sizeof(kvs_hash_t));
    if (global_hash == NULL) {
      perror("malloc global_hash failed");
      exit(-1);
    }
    hash_creat(global_hash, DEFAULT_TABLE_SIZE);
  }
  if (g_config.enable_skiplist) {
    global_skiplist = (kvs_skiplist_t *)malloc(sizeof(kvs_skiplist_t));
    if (global_skiplist == NULL) {
      perror("malloc global_skiplist failed");
      exit(-1);
    }
    skiplist_creat(global_skiplist);
  }
  if (g_config.enable_list) {
    global_list = (kvs_list_store_t *)malloc(sizeof(kvs_list_store_t));
    if (global_list == NULL) {
      perror("malloc global_list failed");
      exit(-1);
    }
    if (list_store_init(global_list, LIST_INIT_BUCKETS) != 0) {
      perror("list_store_init failed");
      exit(-1);
    }
  }
}
/* ============================ LRANGE 辅助 ============================ */
typedef struct {
  long long count;  /* 已计入的元素个数 */
  long long used;   /* 已占用的响应字节数 */
  long long budget; /* 可用预算 */
} lr_measure_t;

/* 第一遍：统计能放进响应缓冲区的元素个数（保证 RESP 合法，不会写越界） */
static int lr_measure_cb(const char *value, size_t len, void *ctx) {
  lr_measure_t *m = (lr_measure_t *)ctx;
  (void)value;
  long long need = (long long)len + 24; /* "$<len>\r\n" + 数字位 + "\r\n" 余量 */
  if (m->used + need > m->budget) return 1; /* 放不下，停止 */
  m->used += need;
  m->count++;
  return 0;
}

typedef struct {
  resp_writer_t *w;
} lr_emit_t;

/* 第二遍：按统计好的区间输出 bulk string */
static int lr_emit_cb(const char *value, size_t len, void *ctx) {
  lr_emit_t *e = (lr_emit_t *)ctx;
  rw_bulk(e->w, value, len);
  return e->w->overflow ? 1 : 0;
}

// tokens中是不包括\r\n的

/* 写命令白名单：从节点只读检查使用（GET 等读命令不在其中） */
static int cmdIsWrite(int cmd) {
  return (cmd == KVS_CMD_SET || cmd == KVS_CMD_DEL || cmd == KVS_CMD_MOD ||
          cmd == KVS_CMD_RSET || cmd == KVS_CMD_RDEL || cmd == KVS_CMD_RMOD ||
          cmd == KVS_CMD_HSET || cmd == KVS_CMD_HDEL || cmd == KVS_CMD_HMOD ||
          cmd == KVS_CMD_SKSET || cmd == KVS_CMD_SKDEL || cmd == KVS_CMD_SKMOD ||
          cmd == KVS_CMD_LPUSH || cmd == KVS_CMD_RPUSH ||
          cmd == KVS_CMD_LPOP || cmd == KVS_CMD_RPOP ||
          cmd == KVS_CMD_BLPOP || cmd == KVS_CMD_BRPOP ||
          cmd == SAVE || cmd == FLUSHALL);
}
/* COMMAND 元数据：与 KVS_CMD_* 同序，供 COMMAND 子命令使用 */
typedef struct {
  int arity;
  const char *flags; /* write / readonly */
  int first_key;
  int last_key;
  int step;
  const char *group;
  const char *summary;
} kvs_cmd_meta_t;

static const kvs_cmd_meta_t g_cmd_meta[] = {
    /* KVS_CMD_SET      */ {3, "write", 1, 1, 1, "string", "Sets the string value of a key."},
    /* KVS_CMD_GET      */ {2, "readonly", 1, 1, 1, "string", "Returns the string value of a key."},
    /* KVS_CMD_DEL      */ {-2, "write", 1, -1, 1, "generic", "Deletes a key."},
    /* KVS_CMD_MOD      */ {3, "write", 1, 1, 1, "string", "Modifies the value of an existing key."},
    /* KVS_CMD_EXIST    */ {2, "readonly", 1, 1, 1, "generic", "Determines whether a key exists."},
    /* KVS_CMD_RSET     */ {3, "write", 1, 1, 1, "generic", "Sets a key in the red-black tree store."},
    /* KVS_CMD_RGET     */ {2, "readonly", 1, 1, 1, "generic", "Returns a value from the red-black tree store."},
    /* KVS_CMD_RDEL     */ {2, "write", 1, 1, 1, "generic", "Deletes a key from the red-black tree store."},
    /* KVS_CMD_RMOD     */ {3, "write", 1, 1, 1, "generic", "Modifies a value in the red-black tree store."},
    /* KVS_CMD_REXIST   */ {2, "readonly", 1, 1, 1, "generic", "Checks whether a key exists in the red-black tree store."},
    /* KVS_CMD_HSET     */ {3, "write", 1, 1, 1, "hash", "Sets a field in a hash."},
    /* KVS_CMD_HGET     */ {2, "readonly", 1, 1, 1, "hash", "Returns the value of a field in a hash."},
    /* KVS_CMD_HDEL     */ {2, "write", 1, 1, 1, "hash", "Deletes a field from a hash."},
    /* KVS_CMD_HMOD     */ {3, "write", 1, 1, 1, "hash", "Modifies the value of a field in a hash."},
    /* KVS_CMD_HEXIST   */ {2, "readonly", 1, 1, 1, "hash", "Checks whether a field exists in a hash."},
    /* KVS_CMD_SKSET    */ {3, "write", 1, 1, 1, "generic", "Sets a key in the skiplist store."},
    /* KVS_CMD_SKGET    */ {2, "readonly", 1, 1, 1, "generic", "Returns a value from the skiplist store."},
    /* KVS_CMD_SKDEL    */ {2, "write", 1, 1, 1, "generic", "Deletes a key from the skiplist store."},
    /* KVS_CMD_SKMOD    */ {3, "write", 1, 1, 1, "generic", "Modifies a value in the skiplist store."},
    /* KVS_CMD_SKEXIST  */ {2, "readonly", 1, 1, 1, "generic", "Checks whether a key exists in the skiplist store."},
    /* SAVE             */ {1, "write", 0, 0, 0, "server", "Saves the dataset to disk."},
    /* COMMAND          */ {-1, "readonly", 0, 0, 0, "server", "Returns information about commands."},
    /* SYNC             */ {1, "write", 0, 0, 0, "replication", "Starts a full synchronization with a replica."},
    /* ECHO             */ {2, "readonly", 0, 0, 0, "connection", "Echoes the given message."},
    /* FLUSHALL         */ {1, "write", 0, 0, 0, "server", "Removes all keys from all databases."},
    /* DBCOUNT          */ {1, "readonly", 0, 0, 0, "server", "Returns the number of keys in the database."},
    /* PING             */ {-1, "readonly", 0, 0, 0, "connection", "Returns PONG."},
    /* CONFIG_CMD       */ {-2, "readonly", 0, 0, 0, "server", "Returns configuration parameters."},
    /* KVS_CMD_LPUSH    */ {-3, "write", 1, 1, 1, "list", "Prepends one or more elements to a list."},
    /* KVS_CMD_RPUSH    */ {-3, "write", 1, 1, 1, "list", "Appends one or more elements to a list."},
    /* KVS_CMD_LPOP     */ {2, "write", 1, 1, 1, "list", "Removes and returns the first element of a list."},
    /* KVS_CMD_RPOP     */ {2, "write", 1, 1, 1, "list", "Removes and returns the last element of a list."},
    /* KVS_CMD_BLPOP    */ {-3, "write", 1, -2, 1, "list", "Removes and returns the first element, blocking if needed."},
    /* KVS_CMD_BRPOP    */ {-3, "write", 1, -2, 1, "list", "Removes and returns the last element, blocking if needed."},
    /* KVS_CMD_LLEN     */ {2, "readonly", 1, 1, 1, "list", "Returns the length of a list."},
    /* KVS_CMD_LRANGE   */ {4, "readonly", 1, 1, 1, "list", "Returns a range of elements from a list."},
};
_Static_assert(sizeof(g_cmd_meta) / sizeof(g_cmd_meta[0]) == KVS_CMD_MAX,
               "g_cmd_meta must match KVS_CMD_* enum");

/* COMMAND 条目的 10 字段格式（Redis 7/8）：name, arity, flags, first, last,
 * step, ACL categories, tips, key specs, subcommands */
static void cmdEmitInfo(resp_writer_t *w, int idx) {
  const kvs_cmd_meta_t *m = &g_cmd_meta[idx];
  rw_fmt(w, "*10\r\n");
  rw_bulk(w, command[idx], strlen(command[idx]));
  rw_fmt(w, ":%d\r\n", m->arity);
  rw_fmt(w, "*1\r\n+%s\r\n", m->flags);
  rw_fmt(w, ":%d\r\n:%d\r\n:%d\r\n", m->first_key, m->last_key, m->step);
  rw_str(w, "*0\r\n"); /* ACL categories */
  rw_str(w, "*0\r\n"); /* tips */
  rw_str(w, "*0\r\n"); /* key specs */
  rw_str(w, "*0\r\n"); /* subcommands */
}

/* COMMAND DOCS 的一条：name + [summary, since, group]（RESP2 下是偶数长度数组） */
static void cmdEmitDocs(resp_writer_t *w, int idx) {
  const kvs_cmd_meta_t *m = &g_cmd_meta[idx];
  rw_bulk(w, command[idx], strlen(command[idx]));
  rw_fmt(w, "*6\r\n");
  rw_str(w, "$7\r\nsummary\r\n");
  rw_bulk(w, m->summary, strlen(m->summary));
  rw_str(w, "$5\r\nsince\r\n$5\r\n1.0.0\r\n");
  rw_str(w, "$5\r\ngroup\r\n");
  rw_bulk(w, m->group, strlen(m->group));
}

static int cmdMetaCount(void) {
  return COMMAND_COUNT < KVS_CMD_MAX ? COMMAND_COUNT : KVS_CMD_MAX;
}

/* 需要 WAL 预写的写命令（与各 case 里置 need_aof 的条件对应） */
static int cmdNeedsAof(int cmd) {
  switch (cmd) {
  case KVS_CMD_SET:
  case KVS_CMD_DEL:
  case KVS_CMD_MOD:
  case KVS_CMD_RSET:
  case KVS_CMD_RDEL:
  case KVS_CMD_RMOD:
  case KVS_CMD_HSET:
  case KVS_CMD_HDEL:
  case KVS_CMD_HMOD:
  case KVS_CMD_SKSET:
  case KVS_CMD_SKDEL:
  case KVS_CMD_SKMOD:
  case KVS_CMD_LPUSH:
  case KVS_CMD_RPUSH:
  case KVS_CMD_LPOP:
  case KVS_CMD_RPOP:
    return 1;
  default:
    return 0;
  }
}

/* 与执行阶段一致的参数个数检查，避免把必然失败的命令写进 AOF */
static int cmdAofArityOk(int cmd, int argc) {
  switch (cmd) {
  case KVS_CMD_SET:
  case KVS_CMD_MOD:
  case KVS_CMD_RSET:
  case KVS_CMD_RMOD:
  case KVS_CMD_HSET:
  case KVS_CMD_HMOD:
  case KVS_CMD_SKSET:
  case KVS_CMD_SKMOD:
    return argc == 3;
  case KVS_CMD_DEL:
  case KVS_CMD_RDEL:
  case KVS_CMD_HDEL:
  case KVS_CMD_SKDEL:
  case KVS_CMD_LPOP:
  case KVS_CMD_RPOP:
    return argc == 2;
  case KVS_CMD_LPUSH:
  case KVS_CMD_RPUSH:
    return argc >= 3;
  default:
    return 0;
  }
}

/*
 * WAL 预写：在修改存储引擎之前把原始 RESP 命令追加到 AOF，并立即提交 SQ。
 * 返回 1 表示已预写（执行成功后不要再写一次），0 表示不需要或写入失败。
 *
 * 说明：依赖运行时状态才会失败的命令（key 不存在/空列表）无法在预写阶段判断，
 * 可能留下一条 no-op 记录；回放时同样的状态会再次失败，不影响最终数据。
 * BLPOP/BRPOP 的 AOF 记录是"实际弹出效果"（LPOP/RPOP），仍在执行后写。
 */
int kvs_aof_prelog(char *tokens[], int argc, const char *msg, int msg_len) {
  if (g_config.enable_incremental_persist != 1)
    return 0;
  /* RocksDB 状态持久化生效时不再写命令日志（否则同一份数据写两遍） */
  if (kvs_rocks_enabled())
    return 0;
  if (!Icr_log || Icr_log->file_fd < 0)
    return 0;
  if (!tokens || !tokens[0] || argc <= 0 || !msg || msg_len <= 0)
    return 0;

  int cmd = cmdHashLookup(tokens[0], (int)strlen(tokens[0]));
  if (cmd < 0 || cmd >= KVS_CMD_MAX || !cmdNeedsAof(cmd))
    return 0;
  if (!cmdAofArityOk(cmd, argc))
    return 0;

  char *buf = (char *)malloc((size_t)msg_len + 1);
  if (!buf)
    return 0;
  memcpy(buf, msg, (size_t)msg_len);
  buf[msg_len] = '\0';

  if (uringAsyncWrite(Icr_log->file_fd, buf, (size_t)msg_len, 0, writeCallback,
                      buf) < 0) {
    free(buf);
    return 0;
  }

  /* SQ 只是用户态队列：必须在改内存之前 submit，否则崩溃时记录还在环里 */
  uringFlush();
  return 1;
}

kvs_result_t kvs_filter_protocol(int fd, char *tokens[], char *msg, int count,
                                 char *response, int resp_cap) {
  kvs_result_t result = {0};
  result.client_type = CLIENT_TYPE_NORMAL;
  int len_rsp = 0;

  /* 没有可写的响应缓冲区：直接返回，避免空指针写入 */
  if (response == NULL || resp_cap <= 0) {
    result.len = 0;
    return result;
  }
  response[0] = '\0';
  int length = 0;

  // 参数校验
  if (tokens == NULL || count == 0 || msg == NULL) {
    length = snprintf(response, (size_t)resp_cap, "-ERR invalid params\r\n");
    result.len = strlen(response);
    return result;
  }
  if (tokens[0] == NULL) {
    length = snprintf(response, (size_t)resp_cap, "-ERR empty command\r\n");
    result.len = strlen(response);
    return result;
  }

  // 匹配命令（O(1) 哈希查找）
  int cmd = cmdHashLookup(tokens[0], strlen(tokens[0]));
  if (cmd < 0) cmd = KVS_CMD_MAX;  /* 未知命令 */

  // ====================== 从节点只读检查 ======================
  // 从节点只接受 Master 复制连接（g_slave_fd）上的写命令，普通客户端只读
  if (g_config.enable_slave && g_slave_fd >= 0 && fd != g_slave_fd &&
      cmdIsWrite(cmd)) {
    length = sprintf(response,
                     "-READONLY You can't write against a read only replica.\r\n");
    result.len = strlen(response);
    return result;
  }
  // ==========================================================

  int ret = 0;
  switch (cmd) {
  // 数组 SET（兼容 Redis：key 存在时覆盖）
  case KVS_CMD_SET:
    if (count != 3) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    ret = array_set(global_array, tokens[1], tokens[2]);
    if (ret < 0) {
      length = sprintf(response, "-MSG ERR\r\n");
    } else if (ret == 0) {
      result.need_aof = 1;
      kvs_rocks_set(KVS_RS_ARRAY, tokens[1], tokens[2], strlen(tokens[2]));
      length = sprintf(response, "+OK\r\n");
    } else if (ret > 0) {
      // key 已存在，覆盖旧值
      int mod_ret = array_mod(global_array, tokens[1], tokens[2]);
      if (mod_ret == 0) {
        result.need_aof = 1;
        kvs_rocks_set(KVS_RS_ARRAY, tokens[1], tokens[2], strlen(tokens[2]));
        length = sprintf(response, "+OK\r\n");
      } else {
        length = sprintf(response, "-ERR overwrite failed\r\n");
      }
    }
    break;

  // 数组 GET
  case KVS_CMD_GET: {
    if (count != 2) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    char *result_array = array_get(global_array, tokens[1]);
    if (result_array == NULL) {
      length = sprintf(response, "-KEY NO EXIST\r\n");
    } else {
      int val_len = strlen(result_array);
      if (val_len + 32 > resp_cap) {
        length = snprintf(response, (size_t)resp_cap,
                          "-ERR value too large for response buffer\r\n");
        break;
      }
      length = sprintf(response, "$%d\r\n%s\r\n", val_len, result_array);
    }
    break;
  }

  // 数组 DEL
  case KVS_CMD_DEL:
    if (count != 2) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    ret = array_del(global_array, tokens[1]);
    if (ret == -1) {
      length = sprintf(response, "-Param error\r\n");
    } else if (ret == 0) {
      result.need_aof = 1;
      kvs_rocks_del(KVS_RS_ARRAY, tokens[1]);
      length = sprintf(response, "+OK\r\n");
    } else if (ret == 1) {
      length = sprintf(response, "-ERR error\r\n");
    }
    break;

  // 数组 MOD
  case KVS_CMD_MOD:
    if (count != 3) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    ret = array_mod(global_array, tokens[1], tokens[2]);
    if (ret < 0) {
      length = sprintf(response, "-Param Error\r\n");
    } else if (ret == 0) {
      result.need_aof = 1;
      kvs_rocks_set(KVS_RS_ARRAY, tokens[1], tokens[2], strlen(tokens[2]));
      length = sprintf(response, "+OK\r\n");
    } else if (ret > 0) {
      length = sprintf(response, "-KEY NO EXIST\r\n");
    }
    break;

  // 数组 EXIST
  case KVS_CMD_EXIST:
    if (count != 2) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    ret = array_exist(global_array, tokens[1]);
    if (ret == 0) {
      length = sprintf(response, "+EXIST\r\n");
    } else {
      length = sprintf(response, "-KEY NO EXIST\r\n");
    }
    break;

  // 红黑树 RSET
  case KVS_CMD_RSET:
    if (count != 3) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    ret = rbtree_set(global_rbtree, tokens[1], tokens[2]);
    result.need_aof = 1;
    if (ret < 0) {
      length = sprintf(response, "-ERR error\r\n");
    } else if (ret == 0) {
      kvs_rocks_set(KVS_RS_RBTREE, tokens[1], tokens[2], strlen(tokens[2]));
      length = sprintf(response, "+OK\r\n");
    } else if (ret > 0) {
      length = sprintf(response, "+exist\r\n");
    }
    break;

  // 红黑树 RGET
  case KVS_CMD_RGET: {
    if (count != 2) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    char *result_2 = rbtree_get(global_rbtree, tokens[1]);
    if (result_2 == NULL) {
      length = sprintf(response, "-key no exist\r\n");
    } else {
      int val_len = strlen(result_2);
      if (val_len + 32 > resp_cap) {
        length = snprintf(response, (size_t)resp_cap,
                          "-ERR value too large for response buffer\r\n");
        free(result_2);
        break;
      }
      length = sprintf(response, "$%d\r\n%s\r\n", val_len, result_2);
    }
    free(result_2);
    break;
  }

  // 红黑树 RDEL
  case KVS_CMD_RDEL:
    if (count != 2) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    ret = rbtree_del(global_rbtree, tokens[1]);
    if (ret == -1) {
      length = sprintf(response, "-ERR error\r\n");
    } else if (ret == 0) {
      result.need_aof = 1;
      kvs_rocks_del(KVS_RS_RBTREE, tokens[1]);
      length = sprintf(response, "+OK\r\n");
    } else {
      /* ret > 0: KVS_RBTREE_ERR_KEY_NOT_EXIST
       * 必须回包：漏掉这个分支会让 response 保持空串、len=0，
       * reactor 会把 0 字节响应入队，客户端永远等不到回复 */
      length = sprintf(response, "-ERR key not exist\r\n");
    }
    break;

  // 红黑树 RMOD
  case KVS_CMD_RMOD:
    if (count != 3) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    ret = rbtree_mod(global_rbtree, tokens[1], tokens[2]);
    if (ret < 0) {
      length = sprintf(response, "-ERR error\r\n");
    } else if (ret == 0) {
      result.need_aof = 1;
      kvs_rocks_set(KVS_RS_RBTREE, tokens[1], tokens[2], strlen(tokens[2]));
      length = sprintf(response, "+OK\r\n");
    } else if (ret > 0) {
      length = sprintf(response, "-ERR key not exist\r\n");
    }
    break;

  // 红黑树 REXIST
  case KVS_CMD_REXIST:
    if (count != 2) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    ret = rbtree_exist(global_rbtree, tokens[1]);
    if (ret == 0) {
      length = sprintf(response, "+exist\r\n");
    } else {
      length = sprintf(response, "-ERR key not exist\r\n");
    }
    break;

  // 哈希 HSET
  case KVS_CMD_HSET:
    if (count != 3) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    ret = hash_set(global_hash, tokens[1], tokens[2]);
    result.need_aof = 1;
    if (ret < 0) {
      length = sprintf(response, "-ERR error\r\n");
    } else if (ret == 0) {
      kvs_rocks_set(KVS_RS_HASH, tokens[1], tokens[2], strlen(tokens[2]));
      length = sprintf(response, "+OK\r\n");
    } else if (ret > 0) {
      length = sprintf(response, "+exist\r\n");
    }
    break;

  // 哈希 HGET
  case KVS_CMD_HGET: {
    if (count != 2) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    char *result_hash = hash_get(global_hash, tokens[1]);
    if (result_hash == NULL) {
      length = sprintf(response, "-ERR no exist\r\n");
    } else {
      int val_len = strlen(result_hash);
      if (val_len + 32 > resp_cap) {
        length = snprintf(response, (size_t)resp_cap,
                          "-ERR value too large for response buffer\r\n");
        break;
      }
      length = sprintf(response, "$%d\r\n%s\r\n", val_len, result_hash);
    }
    break;
  }

  // 哈希 HDEL
  case KVS_CMD_HDEL:
    if (count != 2) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    ret = hash_del(global_hash, tokens[1]);
    if (ret == -1) {
      length = sprintf(response, "-ERR error\r\n");
    } else if (ret == 0) {
      result.need_aof = 1;
      kvs_rocks_del(KVS_RS_HASH, tokens[1]);
      length = sprintf(response, "+OK\r\n");
    }
    break;

  // 哈希 HMOD
  case KVS_CMD_HMOD:
    if (count != 3) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    ret = hash_mod(global_hash, tokens[1], tokens[2]);
    if (ret < 0) {
      length = sprintf(response, "-ERR error\r\n");
    } else if (ret == 0) {
      result.need_aof = 1;
      kvs_rocks_set(KVS_RS_HASH, tokens[1], tokens[2], strlen(tokens[2]));
      length = sprintf(response, "+OK\r\n");
    } else if (ret > 0) {
      length = sprintf(response, "-ERR key not exist\r\n");
    }
    break;

  // 哈希 HEXIST
  case KVS_CMD_HEXIST:
    if (count != 2) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    ret = hash_exist(global_hash, tokens[1]);
    if (ret == 0) {
      length = sprintf(response, "+exist\r\n");
    } else {
      length = sprintf(response, "-ERR key not exist\r\n");
    }
    break;

  // 跳表 SKSET
  case KVS_CMD_SKSET:
    if (count != 3) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    ret = skiplist_set(global_skiplist, tokens[1], tokens[2]);
    result.need_aof = 1;
    if (ret < 0) {
      length = sprintf(response, "-ERR error\r\n");
    } else if (ret == 0) {
      kvs_rocks_set(KVS_RS_SKIPLIST, tokens[1], tokens[2], strlen(tokens[2]));
      length = sprintf(response, "+OK\r\n");
    } else if (ret > 0) {
      length = sprintf(response, "-ERR KEY EXIST\r\n");
    }
    break;

  // 跳表 SKGET
  case KVS_CMD_SKGET: {
    if (count != 2) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    char *result_sk = skiplist_get(global_skiplist, tokens[1]);
    if (result_sk == NULL) {
      length = sprintf(response, "-ERR no exist\r\n");
    } else {
      int val_len = strlen(result_sk);
      if (val_len + 32 > resp_cap) {
        length = snprintf(response, (size_t)resp_cap,
                          "-ERR value too large for response buffer\r\n");
        free(result_sk);
        break;
      }
      length = sprintf(response, "$%d\r\n%s\r\n", val_len, result_sk);
    }
    free(result_sk);
    break;
  }

  // 跳表 SKDEL
  case KVS_CMD_SKDEL:
    if (count != 2) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    ret = skiplist_del(global_skiplist, tokens[1]);
    if (ret == -1) {
      length = sprintf(response, "-ERR error\r\n");
    } else if (ret == 0) {
      result.need_aof = 1;
      kvs_rocks_del(KVS_RS_SKIPLIST, tokens[1]);
      length = sprintf(response, "+OK\r\n");
    }
    break;

  // 跳表 SKMOD
  case KVS_CMD_SKMOD:
    if (count != 3) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    ret = skiplist_mod(global_skiplist, tokens[1], tokens[2]);
    if (ret < 0) {
      length = sprintf(response, "-ERR error\r\n");
    } else if (ret == 0) {
      result.need_aof = 1;
      kvs_rocks_set(KVS_RS_SKIPLIST, tokens[1], tokens[2], strlen(tokens[2]));
      length = sprintf(response, "+OK\r\n");
    } else if (ret > 0) {
      length = sprintf(response, "-ERR key not exist\r\n");
    }
    break;

  // 跳表 SKEXIST
  case KVS_CMD_SKEXIST:
    if (count != 2) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    ret = skiplist_exist(global_skiplist, tokens[1]);
    if (ret == 0) {
      length = sprintf(response, "+exist\r\n");
    } else {
      length = sprintf(response, "-ERR key not exist\r\n");
    }
    break;

  // ============================ List（FEAT-001） ============================
  // LPUSH key element [element ...] / RPUSH key element [element ...]
  case KVS_CMD_LPUSH:
  case KVS_CMD_RPUSH: {
    int left = (cmd == KVS_CMD_LPUSH);
    const char *name = left ? "lpush" : "rpush";
    if (count < 3) {
      length = resp_wrong_args(response, resp_cap, name);
      break;
    }
    if (count - 2 > KVS_LIST_MAX_TOKENS) {
      length = snprintf(response, (size_t)resp_cap,
                        "-ERR too many elements (max %d)\r\n",
                        KVS_LIST_MAX_TOKENS);
      break;
    }
    if (global_list == NULL) {
      length = snprintf(response, (size_t)resp_cap,
                        "-ERR list storage is disabled\r\n");
      break;
    }

    uint64_t new_len = 0;
    int push_ok = 1;
    /* 按参数顺序逐个插入：LPUSH k a b c => c b a；RPUSH k a b c => a b c */
    for (int i = 2; i < count; i++) {
      if (list_push(global_list, tokens[1], tokens[i], strlen(tokens[i]), left,
                    &new_len) != 0) {
        push_ok = 0;
        break;
      }
    }
    if (!push_ok) {
      length = snprintf(response, (size_t)resp_cap, "-ERR out of memory\r\n");
      break;
    }
    result.need_aof = 1;
    kvs_rocks_list_push(tokens[1], &tokens[2], count - 2, left);
    result.list_pushed = 1; /* 需要唤醒 BLPOP/BRPOP 等待者 */
    length = snprintf(response, (size_t)resp_cap, ":%llu\r\n",
                      (unsigned long long)new_len);
    break;
  }

  // LPOP key / RPOP key
  case KVS_CMD_LPOP:
  case KVS_CMD_RPOP: {
    int left = (cmd == KVS_CMD_LPOP);
    const char *name = left ? "lpop" : "rpop";
    if (count != 2) {
      length = resp_wrong_args(response, resp_cap, name);
      break;
    }
    if (global_list == NULL) {
      length = snprintf(response, (size_t)resp_cap,
                        "-ERR list storage is disabled\r\n");
      break;
    }

    size_t vlen = 0;
    char *val = list_pop(global_list, tokens[1], left, &vlen);
    if (val == NULL) { /* key 不存在或列表为空 */
      length = snprintf(response, (size_t)resp_cap, "$-1\r\n");
      break;
    }
    if ((int)vlen + 32 > resp_cap) {
      /* 响应缓冲区放不下：把元素放回原端，保持列表不变 */
      list_push(global_list, tokens[1], val, vlen, left, NULL);
      free(val);
      length = snprintf(response, (size_t)resp_cap,
                        "-ERR element too large for response buffer\r\n");
      break;
    }

    resp_writer_t w;
    rw_init(&w, response, resp_cap);
    rw_bulk(&w, val, vlen);
    free(val);
    if (w.overflow) {
      rw_init(&w, response, resp_cap);
      rw_str(&w, "-ERR response too large\r\n");
    }
    result.need_aof = 1;
    kvs_rocks_list_pop(tokens[1], left);
    length = w.len;
    break;
  }

  // BLPOP key [key ...] timeout / BRPOP key [key ...] timeout
  case KVS_CMD_BLPOP:
  case KVS_CMD_BRPOP: {
    int left = (cmd == KVS_CMD_BLPOP);
    const char *name = left ? "blpop" : "brpop";
    if (count < 3) {
      length = resp_wrong_args(response, resp_cap, name);
      break;
    }
    if (global_list == NULL) {
      length = snprintf(response, (size_t)resp_cap,
                        "-ERR list storage is disabled\r\n");
      break;
    }

    long long timeout_s = 0;
    if (parse_llong(tokens[count - 1], &timeout_s) != 0 || timeout_s < 0) {
      length = snprintf(response, (size_t)resp_cap,
                        "-ERR value is not an integer or out of range\r\n");
      break;
    }
    int key_cnt = count - 2;
    if (key_cnt > MAX_BLOCK_KEYS) {
      length = snprintf(response, (size_t)resp_cap,
                        "-ERR too many keys (max %d)\r\n", MAX_BLOCK_KEYS);
      break;
    }

    /* 1) 按参数顺序找第一个非空列表，立即弹出 */
    int served = 0;
    for (int i = 1; i < count - 1; i++) {
      size_t vlen = 0;
      if (!list_exists_nonempty(global_list, tokens[i])) continue;
      char *val = list_pop(global_list, tokens[i], left, &vlen);
      if (val == NULL) continue;

      int klen = (int)strlen(tokens[i]);
      if ((int)vlen + klen + 64 > resp_cap) {
        list_push(global_list, tokens[i], val, vlen, left, NULL);
        free(val);
        length = snprintf(response, (size_t)resp_cap,
                          "-ERR element too large for response buffer\r\n");
        served = 1;
        break;
      }

      resp_writer_t w;
      rw_init(&w, response, resp_cap);
      rw_str(&w, "*2\r\n");
      rw_bulk(&w, tokens[i], (size_t)klen);
      rw_bulk(&w, val, vlen);
      free(val);
      if (w.overflow) {
        rw_init(&w, response, resp_cap);
        rw_str(&w, "-ERR response too large\r\n");
      }
      /* AOF 中不能出现 BLPOP（回放会阻塞），改写为等价的 LPOP/RPOP */
      result.aof_cmd = left ? "lpop" : "rpop";
      result.aof_key = tokens[i];
      result.need_aof = 0;
      kvs_rocks_list_pop(tokens[i], left);
      length = w.len;
      served = 1;
      break;
    }
    if (served) break;

    /* 2) 无数据：从节点上来自 Master 的复制连接不阻塞（否则复制流停摆） */
    if (g_config.enable_slave && g_slave_fd >= 0 && fd == g_slave_fd) {
      length = snprintf(response, (size_t)resp_cap, "*-1\r\n");
      break;
    }

    /* 3) 挂起连接，等 push 唤醒或超时 */
    int64_t timeout_ms = 0;
    if (timeout_s > 0) {
      if (timeout_s > 31536000LL) timeout_s = 31536000LL; /* 上限 1 年，防溢出 */
      timeout_ms = (int64_t)timeout_s * 1000;
    }
    if (conn_block_on_keys(fd, &tokens[1], key_cnt, left, timeout_ms) != 0) {
      length = snprintf(response, (size_t)resp_cap,
                        "-ERR cannot block on this connection\r\n");
      break;
    }
    /* 阻塞期间不产生任何响应（关键） */
    result.no_reply = 1;
    length = 0;
    break;
  }

  // LLEN key
  case KVS_CMD_LLEN: {
    if (count != 2) {
      length = resp_wrong_args(response, resp_cap, "llen");
      break;
    }
    uint64_t n = 0;
    if (global_list) list_len(global_list, tokens[1], &n);
    length = snprintf(response, (size_t)resp_cap, ":%llu\r\n",
                      (unsigned long long)n);
    break;
  }

  // LRANGE key start stop
  case KVS_CMD_LRANGE: {
    if (count != 4) {
      length = resp_wrong_args(response, resp_cap, "lrange");
      break;
    }
    long long start = 0, stop = 0;
    if (parse_llong(tokens[2], &start) != 0 ||
        parse_llong(tokens[3], &stop) != 0) {
      length = snprintf(response, (size_t)resp_cap,
                        "-ERR value is not an integer or out of range\r\n");
      break;
    }

    uint64_t total = 0;
    if (global_list) list_len(global_list, tokens[1], &total);
    if (total == 0) {
      length = snprintf(response, (size_t)resp_cap, "*0\r\n");
      break;
    }

    long long llen = (long long)total;
    long long s = start, e = stop;
    if (s < 0) s += llen; /* 负索引：-1 表示最后一个 */
    if (e < 0) e += llen;
    if (s < 0) s = 0;
    if (e < 0 || s > e || s >= llen) { /* 越界自动裁剪 */
      length = snprintf(response, (size_t)resp_cap, "*0\r\n");
      break;
    }
    if (e >= llen) e = llen - 1;

    /* 第一遍：在 resp_cap 预算内确定能返回多少个元素，保证 RESP 合法 */
    lr_measure_t m = {0, 0, (long long)resp_cap - 64};
    list_range(global_list, tokens[1], s, e, lr_measure_cb, &m);
    if (m.count == 0) {
      length = snprintf(response, (size_t)resp_cap,
                        "-ERR element too large for response buffer\r\n");
      break;
    }

    /* 第二遍：输出 *count + bulk strings */
    resp_writer_t w;
    rw_init(&w, response, resp_cap);
    rw_fmt(&w, "*%lld\r\n", m.count);
    lr_emit_t em = {&w};
    list_range(global_list, tokens[1], s, s + m.count - 1, lr_emit_cb, &em);
    if (w.overflow) {
      rw_init(&w, response, resp_cap);
      rw_str(&w, "-ERR response too large\r\n");
    }
    length = w.len;
    break;
  }

  // SAVE
  case SAVE: {
    if (count != 1) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    if (g_config.enable_full_persist == 1) {
      dump_all_to_disk();
    }
    /* RocksDB 状态库：顺便做一次全量 compaction，回收被覆盖的旧版本 */
    if (kvs_rocks_enabled())
      kvs_rocks_compact();
    /* 持久化关闭时 SAVE 是空操作，但依然要回包，否则客户端会一直等 */
    length = sprintf(response, "+OK\r\n");
    break;
  }
  case COMMAND: {
    const char *sub = (count >= 2) ? tokens[1] : NULL;
    int total = cmdMetaCount();
    resp_writer_t w;
    rw_init(&w, response, resp_cap);

    if (sub && strcasecmp(sub, "count") == 0) {
      rw_fmt(&w, ":%d\r\n", total);
    } else if (sub && strcasecmp(sub, "list") == 0) {
      rw_fmt(&w, "*%d\r\n", total);
      for (int i = 0; i < total && !w.overflow; i++)
        rw_bulk(&w, command[i], strlen(command[i]));
    } else if (sub && strcasecmp(sub, "info") == 0) {
      if (count <= 2) {
        rw_str(&w, "*0\r\n");
      } else {
        rw_fmt(&w, "*%d\r\n", count - 2);
        for (int a = 2; a < count && !w.overflow; a++) {
          int idx = cmdHashLookup(tokens[a], strlen(tokens[a]));
          if (idx < 0 || idx >= total)
            rw_str(&w, "*-1\r\n");
          else
            cmdEmitInfo(&w, idx);
        }
      }
    } else if (sub && strcasecmp(sub, "docs") == 0) {
      /* redis-cli 8.x 交互模式启动时必发：返回 RESP2 的 [name, docs] 扁平数组 */
      int idxs[KVS_CMD_MAX];
      int n = 0;
      if (count <= 2) {
        for (int i = 0; i < total; i++)
          idxs[n++] = i;
      } else {
        for (int a = 2; a < count; a++) {
          int idx = cmdHashLookup(tokens[a], strlen(tokens[a]));
          if (idx >= 0 && idx < total)
            idxs[n++] = idx;
        }
      }
      rw_fmt(&w, "*%d\r\n", n * 2);
      for (int i = 0; i < n && !w.overflow; i++)
        cmdEmitDocs(&w, idxs[i]);
    } else if (sub && strcasecmp(sub, "getkeys") == 0) {
      rw_init(&w, response, resp_cap);
      rw_str(&w, "-ERR COMMAND GETKEYS is not supported\r\n");
    } else if (sub) {
      rw_init(&w, response, resp_cap);
      rw_str(&w, "-ERR unknown subcommand\r\n");
    } else {
      rw_fmt(&w, "*%d\r\n", total);
      for (int i = 0; i < total && !w.overflow; i++)
        cmdEmitInfo(&w, i);
    }

    if (w.overflow) {
      rw_init(&w, response, resp_cap);
      rw_str(&w, "-ERR command table too large for response buffer\r\n");
    }
    length = w.len;
    break;
  }
  case SYNC: {
    /* Slave 模式下不允许再接受 SYNC */
    if (g_config.enable_slave) {
      length = sprintf(response, "-ERR SYNC command is for master only\r\n");
      break;
    }

    /* 数量上限由 forwarder 统一维护：先预约一个名额 */
    int slot_ret = forwarder_reserve_slot();
    if (slot_ret != 0) {
      length = sprintf(response,
                        slot_ret == -1
                            ? "-ERR max slaves reached\r\n"
                            : "-ERR forwarder unavailable\r\n");
      break;
    }

    /* 构建内存快照：遍历期间不执行写命令，镜像即同步起点 */
    rdb_snapshot_t *snap = rdb_snapshot_build();
    if (!snap) {
      forwarder_cancel_slot();
      length = sprintf(response, "-ERR snapshot build failed\r\n");
      break;
    }

    /* 落盘与 RDMA 发送并行，二者只读同一块快照 */
    if (g_config.enable_full_persist == 1) {
      if (rdb_snapshot_persist(snap) != 0)
        fprintf(stderr,
                "[SYNC] persist snapshot failed, continue with memory copy\n");
    }

    /* 快照最后一个 seq；同步表从 base_seq+1 开始 */
    uint64_t base_seq = repl_current_seq();

    /* 先起 RDMA 线程；失败则释放预约并回错误，不发送 +OK */
    if (slave_start_sync(fd, snap, base_seq) != 0) {
      forwarder_cancel_slot();
      length = sprintf(response, "-ERR cannot start sync\r\n");
      break;
    }

    /* 标记此连接为 Slave，并回复 +OK（由 Reactor 发送） */
    result.client_type = CLIENT_TYPE_SLAVE;
    length = sprintf(response, "+OK\r\n");
    break;
  }
  case ECHO: {
    if (count < 2) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    int echo_len = strlen(tokens[1]);
    if (echo_len + 32 > resp_cap) {
      length = snprintf(response, (size_t)resp_cap,
                        "-ERR value too large for response buffer\r\n");
      break;
    }
    length = sprintf(response, "$%d\r\n%s\r\n", echo_len, tokens[1]);
    break;
  }
  case FLUSHALL: {
    if (count != 1) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    if (g_config.enable_array) {
      array_destory(global_array);
      array_creat(global_array);
    }
    if (g_config.enable_rbtree) {
      rbtree_destroy(global_rbtree);
      rbtree_create(global_rbtree);
    }
    if (g_config.enable_hash) {
      hash_destory(global_hash);
      hash_creat(global_hash, DEFAULT_TABLE_SIZE);
    }
    if (g_config.enable_skiplist) {
      skiplist_destory(global_skiplist);
      skiplist_creat(global_skiplist);
    }
    /* List：释放全部链表节点与索引 */
    if (global_list) {
      list_store_destroy(global_list);
      list_store_init(global_list, LIST_INIT_BUCKETS);
    }
    // 强制归还 free 的内存给 OS，降低 RSS
    #ifdef USE_JEMALLOC
    {
      unsigned narenas = 0;
      size_t len = sizeof(narenas);
      if (mallctl("arenas.narenas", &narenas, &len, NULL, 0) == 0) {
        for (unsigned i = 0; i < narenas; i++) {
          char cmd[64];
          snprintf(cmd, sizeof(cmd), "arena.%u.purge", i);
          mallctl(cmd, NULL, NULL, NULL, 0);
        }
      }
    }
    #else
    malloc_trim(0);
    #endif
    /* FLUSHALL 不写 AOF，但属于状态变更，要进复制 backlog */
    kvs_rocks_flushall();
    result.need_repl = 1;
    length = sprintf(response, "+OK\r\n");
    break;
  }
  case DBCOUNT: {
    if (count != 1) {
      length = sprintf(response, "-syntax error\r\n");
      break;
    }
    int array_cnt = global_array ? global_array->total : 0;
    int rbtree_cnt = global_rbtree ? global_rbtree->count : 0;
    int hash_cnt = global_hash ? global_hash->count : 0;
    int skiplist_cnt = global_skiplist ? global_skiplist->count : 0;
    int list_cnt = global_list ? (int)list_key_count(global_list) : 0;
    int total = array_cnt + rbtree_cnt + hash_cnt + skiplist_cnt + list_cnt;
    char info[256];
    int info_len = snprintf(info, sizeof(info),
                            "array:%d rbtree:%d hash:%d skiplist:%d list:%d "
                            "total:%d",
                            array_cnt, rbtree_cnt, hash_cnt, skiplist_cnt,
                            list_cnt, total);
    length = sprintf(response, "$%d\r\n%s\r\n", info_len, info);
    break;
  }
  case PING: {
    length = sprintf(response, "+PONG\r\n");
    break;
  }
  case CONFIG_CMD: {
    // CONFIG GET <param> — 返回基本配置信息
    if (count >= 3 && strcasecmp(tokens[1], "GET") == 0) {
      const char *param = tokens[2];
      if (strcasecmp(param, "maxmemory") == 0) {
        /* "maxmemory" 是 9 字节（原 $10 会让 redis-cli 解析错位） */
        length = sprintf(response, "*2\r\n$9\r\nmaxmemory\r\n$1\r\n0\r\n");
      } else if (strcasecmp(param, "save") == 0) {
        length = sprintf(response, "*2\r\n$4\r\nsave\r\n$0\r\n\r\n");
      } else if (strcasecmp(param, "appendonly") == 0) {
        length = sprintf(response, "*2\r\n$10\r\nappendonly\r\n$2\r\nno\r\n");
      } else {
        length = sprintf(response, "*0\r\n");
      }
    } else {
      length = sprintf(response, "+OK\r\n");
    }
    break;
  }
  // 未知命令
  default:
    length = sprintf(response, "-ERR unknown command\r\n");
    break;
  }

  // 兜底：除 no_reply 外不允许空响应，否则客户端会一直等
  if (response[0] == '\0' && !result.no_reply) {
    length = sprintf(response, "-ERR empty response\r\n");
  }

  len_rsp = strlen(response);
  result.len = len_rsp;
  return result;
}