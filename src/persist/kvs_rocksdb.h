/*
 * RocksDB 持久化：按 key 保存最终状态，替代 AOF 命令日志
 *
 * 设计要点：
 *   - 存的是"状态"而不是"命令"：反复 SET 同一个 key 只会覆盖同一个 RocksDB
 *     记录，compaction 之后只保留最新版本，不会像 AOF 那样堆积历史命令；
 *   - 恢复时全量遍历 RocksDB 重建内存结构，不需要回放命令、不需要 rewrite；
 *   - 写路径：命令在内存执行成功后同步写 RocksDB，写完才回包；
 *   - 每个 key 的编码为  type(1B) | klen(2B, 大端) | key [| pos(8B, 大端)]
 *     其中 pos 只用于 List 元素，保证同一列表的元素按 (head -> tail) 顺序排列。
 */
#ifndef _KVS_ROCKSDB_H
#define _KVS_ROCKSDB_H

#include <stddef.h>
#include <stdint.h>

/* 与 kvs_rocksdb.c 的 type 字节一一对应 */
typedef enum {
  KVS_RS_ARRAY = 1,
  KVS_RS_RBTREE = 2,
  KVS_RS_HASH = 3,
  KVS_RS_SKIPLIST = 4,
  KVS_RS_LIST = 5,
} kvs_rs_type_t;

/* ROCKSDB_SYNC 配置值 */
#define KVS_ROCKS_SYNC_NO 0
#define KVS_ROCKS_SYNC_EVERYSEC 1
#define KVS_ROCKS_SYNC_ALWAYS 2

/* 打开数据库（按 g_config）。成功返回 0；失败返回 -1（调用方应终止启动） */
int kvs_rocks_init(void);

/* 关闭数据库：尽量把 WAL fsync 一次再关 */
void kvs_rocks_close(void);

/* 配置里打开了 RocksDB 且已成功 open 时返回 1 */
int kvs_rocks_enabled(void);

/* 全量遍历 RocksDB，重建 array/rbtree/hash/skiplist/list 内存结构 */
int kvs_rocks_load_all(void);

/* ---- 四个 KV 结构：写/删一个 key ---- */
int kvs_rocks_set(int type, const char *key, const char *val, size_t vlen);
int kvs_rocks_del(int type, const char *key);

/* ---- List：元素级增量写（不重写整个列表） ---- */
/* 按参数顺序 push：left 时依次插到头部，与 LPUSH 语义一致 */
int kvs_rocks_list_push(const char *key, char *const elems[], int n, int left);
/* 从指定端弹出一个元素（位置来自 meta，不需要元素值） */
int kvs_rocks_list_pop(const char *key, int left);

/* FLUSHALL：删掉整个 key 空间 */
int kvs_rocks_flushall(void);

/* 全量 compaction：回收被覆盖/删除的旧版本（SAVE 时调用） */
void kvs_rocks_compact(void);

/* everysec 模式下由事件循环调用：最多每秒 flush 一次 WAL */
void kvs_rocks_tick(void);

/* 取走并清除本轮的写失败标记（reactor 用来把成功回包改成错误） */
int kvs_rocks_take_error(void);

#endif /* _KVS_ROCKSDB_H */
