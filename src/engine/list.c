#include "list.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================ 内部工具 ============================ */

/* FNV-1a + 位混合，返回桶下标（bucket_count 为 2 的幂） */
static unsigned int _list_hash(const char *key, size_t klen, int bucket_count) {
  unsigned int h = 2166136261u;
  const unsigned char *p = (const unsigned char *)key;
  for (size_t i = 0; i < klen; i++) {
    h ^= p[i];
    h *= 16777619u;
  }
  h ^= h >> 16;
  h *= 0x85ebca6b;
  h ^= h >> 13;
  return h & (unsigned int)(bucket_count - 1);
}

static int _next_pow2(int n) {
  if (n < 64) n = 64;
  int p = 64;
  while (p < n && p < (1 << 30)) p <<= 1;
  return p;
}

static list_entry_t *_entry_find(kvs_list_store_t *s, const char *key,
                                 size_t klen) {
  if (!s || !s->buckets || !key) return NULL;
  unsigned int idx = _list_hash(key, klen, s->bucket_count);
  list_entry_t *e = s->buckets[idx];
  while (e) {
    if (e->klen == klen && memcmp(e->key, key, klen) == 0) return e;
    e = e->next;
  }
  return NULL;
}

static void _node_free_value(list_node_t *n) {
  if (n) {
    free(n->value);
    free(n);
  }
}

/* 释放整条列表的所有节点（不释放 kvs_list 本身） */
static void _list_free_nodes(kvs_list_t *l) {
  list_node_t *n = l->head;
  while (n) {
    list_node_t *next = n->next;
    _node_free_value(n);
    n = next;
  }
  l->head = l->tail = NULL;
  l->len = 0;
}

/* 从索引桶中摘除并释放一个 entry 及其列表 */
static void _entry_remove(kvs_list_store_t *s, list_entry_t *e) {
  unsigned int idx = _list_hash(e->key, e->klen, s->bucket_count);
  list_entry_t **pp = &s->buckets[idx];
  while (*pp) {
    if (*pp == e) {
      *pp = e->next;
      break;
    }
    pp = &(*pp)->next;
  }
  if (e->list) {
    _list_free_nodes(e->list);
    free(e->list);
  }
  free(e->key);
  free(e);
  if (s->total > 0) s->total--;
}

/* 负载因子检查：桶数翻倍并 rehash */
static int _store_resize(kvs_list_store_t *s) {
  int new_count = s->bucket_count << 1;
  if (new_count <= s->bucket_count) return 0; /* 溢出保护 */
  list_entry_t **nb = (list_entry_t **)malloc(sizeof(list_entry_t *) * new_count);
  if (!nb) return -1;
  memset(nb, 0, sizeof(list_entry_t *) * new_count);

  for (int i = 0; i < s->bucket_count; i++) {
    list_entry_t *e = s->buckets[i];
    while (e) {
      list_entry_t *next = e->next;
      unsigned int idx = _list_hash(e->key, e->klen, new_count);
      e->next = nb[idx];
      nb[idx] = e;
      e = next;
    }
  }
  free(s->buckets);
  s->buckets = nb;
  s->bucket_count = new_count;
  return 0;
}

static list_entry_t *_entry_create(kvs_list_store_t *s, const char *key,
                                   size_t klen) {
  list_entry_t *e = (list_entry_t *)malloc(sizeof(list_entry_t));
  if (!e) return NULL;
  e->key = (char *)malloc(klen + 1);
  if (!e->key) {
    free(e);
    return NULL;
  }
  memcpy(e->key, key, klen);
  e->key[klen] = '\0';
  e->klen = klen;
  e->list = (kvs_list_t *)malloc(sizeof(kvs_list_t));
  if (!e->list) {
    free(e->key);
    free(e);
    return NULL;
  }
  memset(e->list, 0, sizeof(kvs_list_t));
  e->next = NULL;

  unsigned int idx = _list_hash(key, klen, s->bucket_count);
  e->next = s->buckets[idx];
  s->buckets[idx] = e;
  s->total++;

  /* 扩容失败不影响本次插入（只是冲突链变长） */
  if (s->total * LIST_LOAD_FACTOR_DEN > (uint64_t)s->bucket_count * LIST_LOAD_FACTOR_NUM)
    _store_resize(s);
  return e;
}

/* ============================ 生命周期 ============================ */

int list_store_init(kvs_list_store_t *s, int buckets) {
  if (!s) return -1;
  memset(s, 0, sizeof(*s));
  s->bucket_count = _next_pow2(buckets > 0 ? buckets : LIST_INIT_BUCKETS);
  s->buckets = (list_entry_t **)malloc(sizeof(list_entry_t *) * s->bucket_count);
  if (!s->buckets) {
    s->bucket_count = 0;
    return -1;
  }
  memset(s->buckets, 0, sizeof(list_entry_t *) * s->bucket_count);
  s->total = 0;
  return 0;
}

void list_store_destroy(kvs_list_store_t *s) {
  if (!s || !s->buckets) return;
  for (int i = 0; i < s->bucket_count; i++) {
    list_entry_t *e = s->buckets[i];
    while (e) {
      list_entry_t *next = e->next;
      if (e->list) {
        _list_free_nodes(e->list);
        free(e->list);
      }
      free(e->key);
      free(e);
      e = next;
    }
  }
  free(s->buckets);
  s->buckets = NULL;
  s->bucket_count = 0;
  s->total = 0;
}

/* ============================ 元素操作 ============================ */

int list_push(kvs_list_store_t *s, const char *key, const char *val, size_t vlen,
              int left, uint64_t *out_len) {
  if (!s || !s->buckets || !key || (!val && vlen > 0)) return -1;

  size_t klen = strlen(key);
  list_entry_t *e = _entry_find(s, key, klen);
  if (!e) {
    e = _entry_create(s, key, klen);
    if (!e) return -1;
  }

  list_node_t *n = (list_node_t *)malloc(sizeof(list_node_t));
  if (!n) return -1;
  n->value = (char *)malloc(vlen + 1);
  if (!n->value) {
    free(n);
    return -1;
  }
  if (vlen > 0) memcpy(n->value, val, vlen);
  n->value[vlen] = '\0';
  n->len = vlen;
  n->prev = n->next = NULL;

  kvs_list_t *l = e->list;
  if (left) {
    n->next = l->head;
    if (l->head)
      l->head->prev = n;
    else
      l->tail = n;
    l->head = n;
  } else {
    n->prev = l->tail;
    if (l->tail)
      l->tail->next = n;
    else
      l->head = n;
    l->tail = n;
  }
  l->len++;
  if (out_len) *out_len = l->len;
  return 0;
}

char *list_pop(kvs_list_store_t *s, const char *key, int left, size_t *out_len) {
  if (!s || !s->buckets || !key) return NULL;
  size_t klen = strlen(key);
  list_entry_t *e = _entry_find(s, key, klen);
  if (!e || !e->list || e->list->len == 0) return NULL;

  kvs_list_t *l = e->list;
  list_node_t *n = left ? l->head : l->tail;
  if (!n) return NULL;

  if (n->prev)
    n->prev->next = n->next;
  else
    l->head = n->next;
  if (n->next)
    n->next->prev = n->prev;
  else
    l->tail = n->prev;
  l->len--;

  char *value = n->value;
  if (out_len) *out_len = n->len;
  n->value = NULL;
  free(n);

  /* Redis 行为：列表变空后删除 key，避免空列表堆积 */
  if (l->len == 0) _entry_remove(s, e);

  return value;
}

int list_len(kvs_list_store_t *s, const char *key, uint64_t *out) {
  if (out) *out = 0;
  if (!s || !s->buckets || !key) return -1;
  list_entry_t *e = _entry_find(s, key, strlen(key));
  if (!e || !e->list) return 0;
  if (out) *out = e->list->len;
  return 0;
}

int list_exists_nonempty(kvs_list_store_t *s, const char *key) {
  if (!s || !s->buckets || !key) return 0;
  list_entry_t *e = _entry_find(s, key, strlen(key));
  return (e && e->list && e->list->len > 0) ? 1 : 0;
}

static list_node_t *list_node_at(const kvs_list_t *l, uint64_t idx) {
  if (!l || idx >= l->len) return NULL;
  /* 取更近的一端，保证定位 O(min(idx, len-idx)) */
  if (idx * 2 < l->len) {
    list_node_t *n = l->head;
    for (uint64_t i = 0; i < idx && n; i++) n = n->next;
    return n;
  } else {
    list_node_t *n = l->tail;
    for (uint64_t i = l->len - 1; i > idx && n; i--) n = n->prev;
    return n;
  }
}

int list_range(kvs_list_store_t *s, const char *key, long long start,
               long long stop, list_visit_fn fn, void *ctx) {
  if (!s || !s->buckets || !key) return 0;
  list_entry_t *e = _entry_find(s, key, strlen(key));
  if (!e || !e->list || e->list->len == 0) return 0;

  kvs_list_t *l = e->list;
  long long llen = (long long)l->len;
  if (start < 0) start += llen;
  if (stop < 0) stop += llen;
  if (start < 0) start = 0;
  if (stop < 0) return 0;
  if (start > stop || start >= llen) return 0;
  if (stop >= llen) stop = llen - 1;

  list_node_t *n = list_node_at(l, (uint64_t)start);
  int visited = 0;
  for (long long i = start; i <= stop && n; i++) {
    visited++;
    if (fn && fn(n->value, n->len, ctx) != 0) break;
    n = n->next;
  }
  return visited;
}

void list_foreach(kvs_list_store_t *s, list_key_iter_fn fn, void *ctx) {
  if (!s || !s->buckets || !fn) return;
  for (int i = 0; i < s->bucket_count; i++) {
    for (list_entry_t *e = s->buckets[i]; e; e = e->next) {
      if (e->key && e->list) fn(e->key, e->list, ctx);
    }
  }
}

uint64_t list_key_count(kvs_list_store_t *s) {
  return s ? s->total : 0;
}

uint64_t list_element_count(kvs_list_store_t *s) {
  if (!s || !s->buckets) return 0;
  uint64_t total = 0;
  for (int i = 0; i < s->bucket_count; i++)
    for (list_entry_t *e = s->buckets[i]; e; e = e->next)
      if (e->list) total += e->list->len;
  return total;
}
