/* 存储引擎单例：pthread_once 保证并发首次访问也只创建一份 */
#include "kvs_engine.h"
#include "config.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

static kvs_engine_t g_engine;
static pthread_once_t g_engine_once = PTHREAD_ONCE_INIT;

static void engine_create(void) {
  if (g_config.enable_rbtree) {
    g_engine.rbtree = (kvs_rbtree_t *)malloc(sizeof(kvs_rbtree_t));
    if (!g_engine.rbtree) {
      perror("malloc engine rbtree failed");
      exit(-1);
    }
    rbtree_create(g_engine.rbtree);
  }
  if (g_config.enable_hash) {
    g_engine.hash = (kvs_hash_t *)malloc(sizeof(kvs_hash_t));
    if (!g_engine.hash) {
      perror("malloc engine hash failed");
      exit(-1);
    }
    hash_creat(g_engine.hash, DEFAULT_TABLE_SIZE);
  }
  if (g_config.enable_skiplist) {
    g_engine.skiplist = (kvs_skiplist_t *)malloc(sizeof(kvs_skiplist_t));
    if (!g_engine.skiplist) {
      perror("malloc engine skiplist failed");
      exit(-1);
    }
    skiplist_creat(g_engine.skiplist);
  }
  if (g_config.enable_list) {
    g_engine.list = (kvs_list_store_t *)malloc(sizeof(kvs_list_store_t));
    if (!g_engine.list) {
      perror("malloc engine list failed");
      exit(-1);
    }
    if (list_store_init(g_engine.list, LIST_INIT_BUCKETS) != 0) {
      perror("list_store_init failed");
      exit(-1);
    }
  }
}

void kvs_engine_init(void) { pthread_once(&g_engine_once, engine_create); }

kvs_engine_t *kvs_engine(void) {
  pthread_once(&g_engine_once, engine_create);
  return &g_engine;
}
