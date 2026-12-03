#ifndef REPL_TABLE_H
#define REPL_TABLE_H

/*
 * ============================================================================
 * 同步表（replication table）线上格式
 *
 * 全量同步完成后，master 把 backlog 里 (base_seq, last_seq] 区间的命令
 * 通过同一条 TCP 连接发给从节点。格式：
 *
 *   repl_table_hdr_t   (magic/version/base_seq/last_seq/count)
 *   count × [u32 len + len 字节命令]
 *   repl_table_end_t   (magic/last_seq)
 *
 * 命令字节就是 RESP 原始请求（BLPOP 已改写为 LPOP），从节点按序应用。
 * 两边都是本机/同架构，字段用本机字节序；跨架构再考虑 hton。
 * ============================================================================
 */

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

/*
 * 发送 (base_seq, last_seq] 区间的 backlog 条目。
 * 区间为空（last_seq == base_seq）时只发头尾。
 * backlog 条目已被覆盖时返回 -1，调用方应中止本次同步。
 */
int repl_table_send(int fd, uint64_t base_seq, uint64_t last_seq,
                    int timeout_ms);

/*
 * 发送一帧；(base_seq, last_seq] 为本帧条目。
 * final=0 时从节点应用后继续等下一帧；final=1 表示同步表结束。
 */
int repl_table_send_frame(int fd, uint64_t base_seq, uint64_t last_seq,
                          int final, int timeout_ms);

/* 接收完成后回调；返回 0 继续，非 0 视为失败 */
typedef int (*repl_apply_fn)(const char *blob, size_t len, void *ctx);

/*
 * 接收一整张表，校验头尾后调用 apply(blob, len, ctx)。
 * 返回 0 成功，-1 失败（格式错误/超时/回调失败）。
 */
int repl_table_recv_apply(int fd, repl_apply_fn apply, void *ctx,
                          int timeout_ms);

#endif /* REPL_TABLE_H */
