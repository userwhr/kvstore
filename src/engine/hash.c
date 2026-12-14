#include "hash.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HASH_LOAD_FACTOR 0.75

/* sds 自带长度，哈希与比较都不依赖 strlen */
static unsigned int _hash_bytes(const void *key, size_t klen, int size) {
  if (!key || size <= 0)
    return 0;
  return sds_hash_len(key, klen) % (unsigned int)size;
}

static int hash_key_eq(kvs_sds a, const void *key, size_t klen) {
  return sds_len(a) == klen && (klen == 0 || memcmp(a, key, klen) == 0);
}

static int _hash_resize(kvs_hash_t *hash) {
  int new_size = hash->max_slots * 2;
  hashnode_t **new_nodes =
      (hashnode_t **)malloc(sizeof(hashnode_t *) * (size_t)new_size);
  if (!new_nodes)
    return -1;
  memset(new_nodes, 0, sizeof(hashnode_t *) * (size_t)new_size);

  for (int i = 0; i < hash->max_slots; i++) {
    hashnode_t *node = hash->nodes[i];
    while (node) {
      hashnode_t *next = node->next;
      unsigned int idx = _hash_bytes(node->key, sds_len(node->key), new_size);
      node->next = new_nodes[idx];
      new_nodes[idx] = node;
      node = next;
    }
  }

  free(hash->nodes);
  hash->nodes = new_nodes;
  hash->max_slots = new_size;
  return 0;
}

int hash_creat(kvs_hash_t *hash, int size) {
  if (!hash)
    return -1;
  if (size <= 0)
    size = DEFAULT_TABLE_SIZE;

  hash->nodes = (hashnode_t **)malloc(sizeof(hashnode_t *) * (size_t)size);
  if (!hash->nodes)
    return -1;
  memset(hash->nodes, 0, sizeof(hashnode_t *) * (size_t)size);
  hash->max_slots = size;
  hash->count = 0;
  return 0;
}

void hash_destory(kvs_hash_t *hash) {
  if (!hash)
    return;

  for (int i = 0; i < hash->max_slots; i++) {
    hashnode_t *node = hash->nodes[i];
    while (node) {
      hashnode_t *tmp = node;
      node = node->next;
      sds_free(tmp->key);
      sds_free(tmp->value);
      free(tmp);
    }
  }
  free(hash->nodes);
  hash->nodes = NULL;
  hash->count = 0;
}

int hash_set_len(kvs_hash_t *hash, const void *key, size_t klen,
                 const void *value, size_t vlen) {
  if (!hash || !key || !value)
    return -1;

  int idx = (int)_hash_bytes(key, klen, hash->max_slots);
  hashnode_t *node = hash->nodes[idx];
  while (node) {
    if (hash_key_eq(node->key, key, klen))
      return 1;
    node = node->next;
  }

  hashnode_t *new_node = (hashnode_t *)malloc(sizeof(hashnode_t));
  if (!new_node)
    return -1;

  new_node->key = sds_new(key, klen);
  new_node->value = sds_new(value, vlen);
  if (!new_node->key || !new_node->value) {
    sds_free(new_node->key);
    sds_free(new_node->value);
    free(new_node);
    return -1;
  }
  new_node->next = hash->nodes[idx];
  hash->nodes[idx] = new_node;
  hash->count++;

  if ((double)hash->count / hash->max_slots > HASH_LOAD_FACTOR)
    _hash_resize(hash);
  return 0;
}

const char *hash_get_len(kvs_hash_t *hash, const void *key, size_t klen,
                         size_t *vlen) {
  if (vlen)
    *vlen = 0;
  if (!hash || !key)
    return NULL;

  hashnode_t *node =
      hash->nodes[(int)_hash_bytes(key, klen, hash->max_slots)];

  while (node) {
    if (hash_key_eq(node->key, key, klen)) {
      if (vlen)
        *vlen = sds_len(node->value);
      return node->value;
    }
    node = node->next;
  }
  return NULL;
}

int hash_mod_len(kvs_hash_t *hash, const void *key, size_t klen,
                 const void *value, size_t vlen) {
  if (!hash || !key || !value)
    return -1;

  int idx = (int)_hash_bytes(key, klen, hash->max_slots);
  hashnode_t *node = hash->nodes[idx];
  while (node) {
    if (hash_key_eq(node->key, key, klen))
      break;
    node = node->next;
  }
  if (!node)
    return 1;

  kvs_sds nv = sds_new(value, vlen);
  if (!nv)
    return -2;
  sds_free(node->value);
  node->value = nv;
  return 0;
}

int hash_count(kvs_hash_t *hash) { return hash ? hash->count : 0; }

int hash_del_len(kvs_hash_t *hash, const void *key, size_t klen) {
  if (!hash || !key)
    return -2;

  int idx = (int)_hash_bytes(key, klen, hash->max_slots);
  hashnode_t *head = hash->nodes[idx];
  if (!head)
    return -1;

  if (hash_key_eq(head->key, key, klen)) {
    hash->nodes[idx] = head->next;
    sds_free(head->key);
    sds_free(head->value);
    free(head);
    hash->count--;
    return 0;
  }

  hashnode_t *cur = head;
  while (cur->next) {
    if (hash_key_eq(cur->next->key, key, klen))
      break;
    cur = cur->next;
  }
  if (!cur->next)
    return -1;

  hashnode_t *tmpnode = cur->next;
  cur->next = tmpnode->next;
  sds_free(tmpnode->key);
  sds_free(tmpnode->value);
  free(tmpnode);
  hash->count--;
  return 0;
}

int hash_exist_len(kvs_hash_t *hash, const void *key, size_t klen) {
  return hash_get_len(hash, key, klen, NULL) ? 0 : 1;
}

/* ---------- 文本兼容包装 ---------- */
int hash_set(kvs_hash_t *hash, char *key, char *value) {
  if (!key || !value)
    return -1;
  return hash_set_len(hash, key, strlen(key), value, strlen(value));
}

char *hash_get(kvs_hash_t *hash, char *key) {
  if (!key)
    return NULL;
  return (char *)hash_get_len(hash, key, strlen(key), NULL);
}

int hash_mod(kvs_hash_t *hash, char *key, char *value) {
  if (!key || !value)
    return -1;
  return hash_mod_len(hash, key, strlen(key), value, strlen(value));
}

int hash_del(kvs_hash_t *hash, char *key) {
  if (!key)
    return -2;
  return hash_del_len(hash, key, strlen(key));
}

int hash_exist(kvs_hash_t *hash, char *key) {
  if (!key)
    return 1;
  return hash_exist_len(hash, key, strlen(key));
}
