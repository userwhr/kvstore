#ifndef REPL_BACKLOG_H
#define REPL_BACKLOG_H

/*
 * ============================================================================
 * 复制积压缓冲区（replication backlog）
 *
 * master 在每条写命令执行成功后调用 repl_append() 追加原始命令字节，
 * 模块分配一个单调递增的 seq。同步线程按 seq 从 S+1 开始补发。
 *
 * - 有界：按条数和字节数双重限制，满了从最老的开始覆盖；
 * - 消费者发现 seq 已被覆盖（repl_get 返回 -1）时，必须中止本次同步，
 *   让从节点重新做全量，而不是静默跳过。
 * ============================================================================
 */

#include <stddef.h>
#include <stdint.h>

#define REPL_DEFAULT_MAX_ENTRIES 65536u
#define REPL_DEFAULT_MAX_BYTES (64u * 1024u * 1024u)

/*
 * 初始化/重置 backlog。
 * max_entries：最多保留多少条；max_bytes：最多占用多少字节。
 * 返回 0 成功，-1 失败。
 */
int repl_backlog_init(size_t max_entries, size_t max_bytes);

/* 释放所有条目 */
void repl_backlog_free(void);

/* 清空条目，seq 归零 */
void repl_backlog_reset(void);

/* 最新一条的 seq；空时返回 0 */
uint64_t repl_current_seq(void);

/* 仍保留的最老一条的 seq；空时返回 0 */
uint64_t repl_oldest_seq(void);

/*
 * 追加一条命令（原始 RESP 字节）。
 * 返回分配到的 seq（从 1 开始）；失败（参数非法/内存不足/单条过大）返回 0。
 */
uint64_t repl_append(const char *cmd, size_t len);

/*
 * 取出 seq 对应的命令副本（malloc 分配，调用方 free）。
 * 返回 0 成功；-1 表示该 seq 不在保留窗口内（太老/太新/未初始化）。
 */
int repl_get(uint64_t seq, char **out, size_t *out_len);

#endif /* REPL_BACKLOG_H */
