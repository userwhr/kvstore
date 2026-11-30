/*
 * ============================================================================
 * List 数据结构（双向链表 + 独立哈希索引）
 *
 * 设计要点（对应 FEAT-001 §4）：
 *   - 每个 key 对应一条 kvs_list_t（head/tail/len），LPUSH/RPUSH/LPOP/RPOP O(1)；
 *   - key -> kvs_list_t 通过独立桶表索引，O(1) 查找，桶数按负载因子翻倍；
 *   - 与 array/rbtree/hash/skiplist 并列的独立命名空间（不受其它类型影响）；
 *   - 列表变空后立即释放 kvs_list_t 并从索引中删除（不泄漏空列表）；
 *   - value 以 [len, bytes] 保存，二进制安全（内部始终带长度使用）。
 * ============================================================================
 */
#ifndef _KVS_LIST_H
#define _KVS_LIST_H

#include <stddef.h>
#include <stdint.h>

/* key 索引初始桶数（必须是 2 的幂） */
#define LIST_INIT_BUCKETS 1024
/* 负载因子：超过后桶数翻倍 */
#define LIST_LOAD_FACTOR_NUM 3 /* total * 4 > buckets * 3 → 扩容 */
#define LIST_LOAD_FACTOR_DEN 4

/* 双向链表节点 */
typedef struct list_node {
  struct list_node *prev;
  struct list_node *next;
  size_t len;    /* value 字节数 */
  char *value;   /* 二进制安全，始终以 len 为准 */
} list_node_t;

/* 一条列表 */
typedef struct kvs_list {
  list_node_t *head; /* 头部（L 端） */
  list_node_t *tail; /* 尾部（R 端） */
  uint64_t len;      /* 元素个数（LLEN O(1)） */
} kvs_list_t;

/* key 索引节点 */
typedef struct list_entry {
  char *key;
  size_t klen;
  kvs_list_t *list;
  struct list_entry *next;
} list_entry_t;

/* 列表存储（独立命名空间） */
typedef struct kvs_list_store {
  list_entry_t **buckets;
  int bucket_count; /* 2 的幂 */
  uint64_t total;   /* key 数量（DBCOUNT 用） */
} kvs_list_store_t;

/* ============================ 生命周期 ============================ */
int list_store_init(kvs_list_store_t *s, int buckets);
void list_store_destroy(kvs_list_store_t *s);

/* ============================ 元素操作 ============================ */
/*
 * 头部/尾部插入一个元素（key 不存在时自动创建列表）。
 * left != 0: 头插（LPUSH），left == 0: 尾插（RPUSH）。
 * vlen 为 val 的字节数（二进制安全）。
 * out_len 非 NULL 时返回插入后的列表长度。
 * 返回 0 成功，-1 内存分配失败/参数非法。
 */
int list_push(kvs_list_store_t *s, const char *key, const char *val, size_t vlen,
              int left, uint64_t *out_len);

/*
 * 头部/尾部弹出一个元素。返回 malloc 出来的 value（len + 1，已补 '\0'），
 * 由调用方 free；key 不存在或列表为空返回 NULL。
 * 弹出后列表为空时自动删除 key 并释放 kvs_list_t。
 */
char *list_pop(kvs_list_store_t *s, const char *key, int left, size_t *out_len);

/* LLEN：key 不存在时 *out = 0，返回 0；参数非法返回 -1 */
int list_len(kvs_list_store_t *s, const char *key, uint64_t *out);

/* key 存在且列表非空返回 1，否则 0 */
int list_exists_nonempty(kvs_list_store_t *s, const char *key);

/* 返回值供 LRANGE 一次遍历的元素访问回调；返回非 0 提前终止 */
typedef int (*list_visit_fn)(const char *value, size_t len, void *ctx);

/*
 * LRANGE：start/stop 已按 Redis 语义做了负索引归一与裁剪的工作在内部完成。
 * 若归一后区间为空则不调用回调并返回 0。
 * 返回实际访问的元素个数。
 */
int list_range(kvs_list_store_t *s, const char *key, long long start,
               long long stop, list_visit_fn fn, void *ctx);

/* ============================ 全量遍历（RDB） ============================ */
typedef void (*list_key_iter_fn)(const char *key, const kvs_list_t *list,
                                 void *ctx);

/* 遍历所有 key（顺序不保证），供 RDB 落盘/统计使用 */
void list_foreach(kvs_list_store_t *s, list_key_iter_fn fn, void *ctx);

/* 当前 key 数量 */
uint64_t list_key_count(kvs_list_store_t *s);

/* 调试/统计：元素总数（所有列表元素之和） */
uint64_t list_element_count(kvs_list_store_t *s);

#endif /* _KVS_LIST_H */
