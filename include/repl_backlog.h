#ifndef REPL_BACKLOG_H
#define REPL_BACKLOG_H

/* 复制积压：环形数组 + 条数/字节数双上限；seq 被覆盖时消费方必须重做全量 */

#include <stddef.h>
#include <stdint.h>

#define REPL_DEFAULT_MAX_ENTRIES 65536u
#define REPL_DEFAULT_MAX_BYTES (64u * 1024u * 1024u)

/* 初始化/重置 backlog；返回 0 成功，-1 失败 */
int repl_backlog_init(size_t max_entries, size_t max_bytes);

/* 释放所有条目 */
void repl_backlog_free(void);

/* 清空条目，seq 归零 */
void repl_backlog_reset(void);

/* 最新一条的 seq；空时返回 0 */
uint64_t repl_current_seq(void);

/* 仍保留的最老一条的 seq；空时返回 0 */
uint64_t repl_oldest_seq(void);

/* 追加一条原始 RESP 命令，返回 seq（从 1 开始），失败返回 0 */
uint64_t repl_append(const char *cmd, size_t len);

/* 取 seq 对应的命令副本（调用方 free）；-1 表示不在保留窗口内 */
int repl_get(uint64_t seq, char **out, size_t *out_len);

#endif /* REPL_BACKLOG_H */
