#ifndef REPL_TABLE_H
#define REPL_TABLE_H

/* 同步表线上格式：头部 + count 条 RESP 命令 + 尾部（本机字节序） */

#include <stddef.h>
#include <stdint.h>

#define REPL_TABLE_MAGIC 0x5245504Cu     /* "REPL" */
#define REPL_TABLE_END_MAGIC 0x454E4452u /* "RDNE" */
#define REPL_TABLE_VERSION 1u
#define REPL_TABLE_FLAG_FINAL 0x1u /* 最后一帧：从节点应用完即可启动 reactor */

/* 全量同步阶段在 SYNC 连接上的握手消息（含结尾换行） */
#define REPL_RESTORE_DONE_MSG "RESTORE_DONE\n"
#define REPL_TABLE_DONE_MSG "TABLE_DONE\n"

/* 单次同步表允许的最大字节数（防御异常/恶意数据） */
#define REPL_TABLE_MAX_BYTES (256u * 1024u * 1024u)

typedef struct __attribute__((packed)) {
  uint32_t magic;
  uint32_t version;
  uint32_t flags;    /* REPL_TABLE_FLAG_FINAL */
  uint32_t reserved;
  uint64_t base_seq;
  uint64_t last_seq;
  uint64_t count;
} repl_table_hdr_t;

typedef struct __attribute__((packed)) {
  uint32_t magic;
  uint64_t last_seq;
} repl_table_end_t;

/* 带超时的完整发送/接收；超时或错误返回 -1 */
int repl_send_all(int fd, const void *buf, size_t len, int timeout_ms);
int repl_recv_all(int fd, void *buf, size_t len, int timeout_ms);

/* 发送 (base_seq, last_seq] 的 backlog；条目被覆盖时返回 -1 */
int repl_table_send(int fd, uint64_t base_seq, uint64_t last_seq,
                    int timeout_ms);

/* 发送一帧；final=1 表示同步表结束 */
int repl_table_send_frame(int fd, uint64_t base_seq, uint64_t last_seq,
                          int final, int timeout_ms);

/* 接收完成后回调；返回 0 继续，非 0 视为失败 */
typedef int (*repl_apply_fn)(const char *blob, size_t len, void *ctx);

/* 接收整张表，校验后调用 apply()；返回 0 成功，-1 失败 */
int repl_table_recv_apply(int fd, repl_apply_fn apply, void *ctx,
                          int timeout_ms);

#endif /* REPL_TABLE_H */
