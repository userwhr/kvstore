#ifndef _HASH_H
#define _HASH_H

#include "sds.h"
#include <stddef.h>

#define MAX_KEY_LEN 128
#define MAX_VALUE_LEN 512
#define DEFAULT_TABLE_SIZE 1024

typedef struct hashnode_s {
  kvs_sds key;
  kvs_sds value;
  struct hashnode_s *next;
} hashnode_t;

typedef struct hashtable_s {
  hashnode_t **nodes; // 桶数组
  int max_slots;
  int count;
} hashtable_t;

typedef struct hashtable_s kvs_hash_t;

int hash_creat(kvs_hash_t *hash, int size);
void hash_destory(kvs_hash_t *hash);

/* 长度感知接口：key/value 都允许二进制（含 \0） */
int hash_set_len(kvs_hash_t *hash, const void *key, size_t klen,
                 const void *value, size_t vlen);
const char *hash_get_len(kvs_hash_t *hash, const void *key, size_t klen,
                         size_t *vlen);
int hash_mod_len(kvs_hash_t *hash, const void *key, size_t klen,
                 const void *value, size_t vlen);
int hash_del_len(kvs_hash_t *hash, const void *key, size_t klen);
int hash_exist_len(kvs_hash_t *hash, const void *key, size_t klen);

/* 文本兼容接口，内部按 strlen 转换到长度接口 */
int hash_set(kvs_hash_t *hash, char *key, char *value);
char *hash_get(kvs_hash_t *hash, char *key);
int hash_mod(kvs_hash_t *hash, char *key, char *value);
int hash_del(kvs_hash_t *hash, char *key);
int hash_exist(kvs_hash_t *hash, char *key);

int hash_count(kvs_hash_t *hash);

#endif
