#include "skiplist.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_LEVEL 16
#define P 0.5

static int random_level(void) {
  int level = 1;
  while (rand() < RAND_MAX * P && level < MAX_LEVEL)
    level++;
  return level;
}

/* 节点 key 与外部字节串比较；返回值语义同 strcmp */
static int key_cmp_bytes(const kvs_sds node_key, const void *key,
                         size_t klen) {
  size_t nlen = sds_len(node_key);
  size_t n = nlen < klen ? nlen : klen;
  int c = n ? memcmp(node_key, key, n) : 0;
  if (c != 0)
    return c;
  if (nlen == klen)
    return 0;
  return nlen < klen ? -1 : 1;
}

static Node *create_node(const void *key, size_t klen, const void *value,
                         size_t vlen, int level) {
  Node *node = (Node *)malloc(sizeof(Node));
  if (!node)
    return NULL;

  node->key = sds_new(key, klen);
  node->value = sds_new(value, vlen);
  node->forward = (Node **)malloc(sizeof(Node *) * (size_t)level);
  if (!node->key || !node->value || !node->forward) {
    sds_free(node->key);
    sds_free(node->value);
    free(node->forward);
    free(node);
    return NULL;
  }
  memset(node->forward, 0, sizeof(Node *) * (size_t)level);
  return node;
}

static void free_node(Node *node) {
  if (!node)
    return;
  sds_free(node->key);
  sds_free(node->value);
  free(node->forward);
  free(node);
}

int skiplist_creat(kvs_skiplist_t *inst) {
  if (!inst)
    return -1;

  srand((unsigned)time(NULL));
  inst->max_level = MAX_LEVEL;
  inst->level = 1;
  inst->count = 0;

  inst->header = create_node("", 0, "", 0, MAX_LEVEL);
  return inst->header ? 0 : -1;
}

void skiplist_destory(kvs_skiplist_t *inst) {
  if (!inst || !inst->header)
    return;

  Node *current = inst->header->forward[0];
  while (current) {
    Node *next = current->forward[0];
    free_node(current);
    current = next;
  }
  free_node(inst->header);
  memset(inst, 0, sizeof(kvs_skiplist_t));
}

int skiplist_set_len(kvs_skiplist_t *inst, const void *key, size_t klen,
                     const void *value, size_t vlen) {
  if (!inst || !key || klen == 0 || !value)
    return -1;

  Node *update[MAX_LEVEL] = {0};
  Node *current = inst->header;

  for (int i = inst->level - 1; i >= 0; i--) {
    while (current->forward[i] &&
           key_cmp_bytes(current->forward[i]->key, key, klen) < 0)
      current = current->forward[i];
    update[i] = current;
  }

  current = current->forward[0];
  if (current && key_cmp_bytes(current->key, key, klen) == 0) {
    kvs_sds nv = sds_new(value, vlen);
    if (!nv)
      return -1;
    sds_free(current->value);
    current->value = nv;
    return 0;
  }

  int new_level = random_level();
  Node *new_node = create_node(key, klen, value, vlen, new_level);
  if (!new_node)
    return -1;

  if (new_level > inst->level) {
    for (int i = inst->level; i < new_level; i++)
      update[i] = inst->header;
    inst->level = new_level;
  }

  for (int i = 0; i < new_level; i++) {
    new_node->forward[i] = update[i]->forward[i];
    update[i]->forward[i] = new_node;
  }

  inst->count++;
  return 0;
}

static Node *skiplist_search_node(kvs_skiplist_t *inst, const void *key,
                                  size_t klen) {
  if (!inst || !inst->header || inst->level <= 0 || !key || klen == 0)
    return NULL;

  Node *current = inst->header;
  for (int i = inst->level - 1; i >= 0; i--) {
    while (current->forward[i] &&
           key_cmp_bytes(current->forward[i]->key, key, klen) < 0)
      current = current->forward[i];
  }

  current = current->forward[0];
  if (current && key_cmp_bytes(current->key, key, klen) == 0)
    return current;
  return NULL;
}

char *skiplist_get_len(kvs_skiplist_t *inst, const void *key, size_t klen,
                       size_t *vlen) {
  if (vlen)
    *vlen = 0;
  Node *node = skiplist_search_node(inst, key, klen);
  if (!node)
    return NULL;

  size_t len = sds_len(node->value);
  char *out = (char *)malloc(len + 1);
  if (!out)
    return NULL;
  if (len)
    memcpy(out, node->value, len);
  out[len] = '\0';
  if (vlen)
    *vlen = len;
  return out;
}

int skiplist_del_len(kvs_skiplist_t *inst, const void *key, size_t klen) {
  if (!inst || !key || klen == 0)
    return -1;

  Node *update[MAX_LEVEL] = {0};
  Node *current = inst->header;

  for (int i = inst->level - 1; i >= 0; i--) {
    while (current->forward[i] &&
           key_cmp_bytes(current->forward[i]->key, key, klen) < 0)
      current = current->forward[i];
    update[i] = current;
  }

  current = current->forward[0];
  if (!current || key_cmp_bytes(current->key, key, klen) != 0)
    return -1;

  for (int i = 0; i < inst->level; i++) {
    if (update[i]->forward[i] != current)
      break;
    update[i]->forward[i] = current->forward[i];
  }

  free_node(current);
  inst->count--;

  while (inst->level > 1 && inst->header->forward[inst->level - 1] == NULL)
    inst->level--;
  return 0;
}

int skiplist_mod_len(kvs_skiplist_t *inst, const void *key, size_t klen,
                     const void *value, size_t vlen) {
  if (!inst || !key || klen == 0 || !value)
    return -1;

  Node *node = skiplist_search_node(inst, key, klen);
  if (!node)
    return 1;

  kvs_sds nv = sds_new(value, vlen);
  if (!nv)
    return -1;
  sds_free(node->value);
  node->value = nv;
  return 0;
}

int skiplist_exist_len(kvs_skiplist_t *inst, const void *key, size_t klen) {
  if (!inst || !key || klen == 0)
    return -1;
  return skiplist_search_node(inst, key, klen) ? 0 : 1;
}

/* ---------- 文本兼容包装 ---------- */
int skiplist_set(kvs_skiplist_t *inst, char *key, char *value) {
  if (!key || !value)
    return -1;
  return skiplist_set_len(inst, key, strlen(key), value, strlen(value));
}

char *skiplist_get(kvs_skiplist_t *inst, char *key) {
  if (!key)
    return NULL;
  return skiplist_get_len(inst, key, strlen(key), NULL);
}

int skiplist_del(kvs_skiplist_t *inst, char *key) {
  if (!key)
    return -1;
  return skiplist_del_len(inst, key, strlen(key));
}

int skiplist_mod(kvs_skiplist_t *inst, char *key, char *value) {
  if (!key || !value)
    return -1;
  return skiplist_mod_len(inst, key, strlen(key), value, strlen(value));
}

int skiplist_exist(kvs_skiplist_t *inst, char *key) {
  if (!key)
    return -1;
  return skiplist_exist_len(inst, key, strlen(key));
}
