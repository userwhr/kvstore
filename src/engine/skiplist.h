#ifndef _SKIPLIST_H
#define _SKIPLIST_H

#include "sds.h"
#include <stddef.h>

typedef struct Node {
  kvs_sds key;   // 二进制安全 key
  kvs_sds value; // 二进制安全 value
  struct Node **forward;
} Node;

typedef struct SkipList {
  int level;
  int max_level;
  Node *header;
  int count;
} SkipList;
typedef SkipList kvs_skiplist_t;

int skiplist_creat(kvs_skiplist_t *inst);
void skiplist_destory(kvs_skiplist_t *inst);

/* 长度感知接口：key/value 允许二进制（含 \0） */
int skiplist_set_len(kvs_skiplist_t *inst, const void *key, size_t klen,
                     const void *value, size_t vlen);
char *skiplist_get_len(kvs_skiplist_t *inst, const void *key, size_t klen,
                       size_t *vlen);
int skiplist_del_len(kvs_skiplist_t *inst, const void *key, size_t klen);
int skiplist_mod_len(kvs_skiplist_t *inst, const void *key, size_t klen,
                     const void *value, size_t vlen);
int skiplist_exist_len(kvs_skiplist_t *inst, const void *key, size_t klen);

/* 文本兼容接口 */
int skiplist_set(kvs_skiplist_t *inst, char *key, char *value);
char *skiplist_get(kvs_skiplist_t *inst, char *key);
int skiplist_del(kvs_skiplist_t *inst, char *key);
int skiplist_mod(kvs_skiplist_t *inst, char *key, char *value);
int skiplist_exist(kvs_skiplist_t *inst, char *key);

#endif
