/* 存储引擎单例：四类结构全进程只有一份，按配置创建 */
#ifndef _KVS_ENGINE_H
#define _KVS_ENGINE_H

#include "hash.h"
#include "list.h"
#include "rbtree.h"
#include "skiplist.h"

typedef struct {
  kvs_hash_t *hash;
  kvs_rbtree_t *rbtree;
  kvs_skiplist_t *skiplist;
  kvs_list_store_t *list;
} kvs_engine_t;

/* 配置加载后由 main 显式调用；重复调用无副作用 */
void kvs_engine_init(void);

/* 唯一实例；未初始化时先按配置创建（未启用的结构保持 NULL） */
kvs_engine_t *kvs_engine(void);

#endif /* _KVS_ENGINE_H */
