/* RocksDB 状态持久化：按 key 存最终状态，启动时全量重建内存。
 * key = type(1B) | klen(2B BE) | key [| pos(8B BE)]，pos 仅用于 list 元素。 */
#ifndef _KVS_ROCKSDB_H
#define _KVS_ROCKSDB_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
  KVS_RS_RBTREE = 2,
  KVS_RS_HASH = 3,
  KVS_RS_SKIPLIST = 4,
  KVS_RS_LIST = 5,
} kvs_rs_type_t;

#define KVS_ROCKS_SYNC_NO 0
#define KVS_ROCKS_SYNC_EVERYSEC 1
#define KVS_ROCKS_SYNC_ALWAYS 2

/* 打开数据库；成功返回 0 */
int kvs_rocks_init(void);

/* 关闭数据库并 flush WAL */
void kvs_rocks_close(void);

/* RocksDB 已启用时返回 1 */
int kvs_rocks_enabled(void);

/* 全量遍历，重建内存结构 */
int kvs_rocks_load_all(void);

/* 四个 KV 结构：写/删 */
int kvs_rocks_set(int type, const char *key, const char *val, size_t vlen);
int kvs_rocks_del(int type, const char *key);
int kvs_rocks_set_len(int type, const void *key, size_t klen,
                      const void *val, size_t vlen);
int kvs_rocks_del_len(int type, const void *key, size_t klen);

/* List：按参数顺序 push */
int kvs_rocks_list_push(const char *key, char *const elems[], int n, int left);
/* List：从指定端弹出一个元素 */
int kvs_rocks_list_pop(const char *key, int left);

/* 清空整个 key 空间 */
int kvs_rocks_flushall(void);

/* 全量 compaction（SAVE 时调用） */
void kvs_rocks_compact(void);

/* everysec：每秒 flush 一次 WAL */
void kvs_rocks_tick(void);

/* 取走写失败标记 */
int kvs_rocks_take_error(void);

#endif /* _KVS_ROCKSDB_H */
