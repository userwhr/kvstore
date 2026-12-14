/* RocksDB 状态持久化：写路径存最终状态，启动时全量重建内存。
 * List 的 meta 存 head/tail/len，元素按 pos 大端编码，字典序即 head→tail。 */
#define _GNU_SOURCE
#include "kvs_rocksdb.h"
#include "kvs_engine.h"
#include "config.h"
#include "kvstore.h"
#include <rocksdb/c.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static rocksdb_t *g_db = NULL;
static rocksdb_options_t *g_opts = NULL;
static rocksdb_writeoptions_t *g_wopt = NULL;
static rocksdb_readoptions_t *g_ropt = NULL;
static int g_enabled = 0;
static int g_failed = 0;
static uint64_t g_last_wal_sync_ms = 0;

/* 主线程串行执行，复用静态缓冲即可 */
static char g_kbuf[3 + 65536];
static char g_ebuf[3 + 65536 + 8];

typedef struct {
  int64_t head;
  int64_t tail;
  uint64_t len;
} list_meta_t;

static uint64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void mark_failed(const char *what, char *err) {
  g_failed = 1;
  fprintf(stderr, "[ROCKSDB] %s failed: %s\n", what, err ? err : "(unknown)");
  if (err) rocksdb_free(err);
}

static int build_key_len(char *out, size_t cap, uint8_t type,
                         const void *key, size_t klen) {
  if (klen > 0xffffu || cap < 3 + klen) return -1;
  out[0] = (char)type;
  out[1] = (char)((klen >> 8) & 0xff);
  out[2] = (char)(klen & 0xff);
  memcpy(out + 3, key, klen);
  return (int)(3 + klen);
}

static int build_key(char *out, size_t cap, uint8_t type, const char *key) {
  return build_key_len(out, cap, type, key, strlen(key));
}

static void pos_encode(int64_t pos, char out[8]) {
  uint64_t u = (uint64_t)pos + 0x8000000000000000ULL;
  for (int i = 7; i >= 0; i--) {
    out[i] = (char)(u & 0xff);
    u >>= 8;
  }
}

static void meta_encode(const list_meta_t *m, char out[24]) {
  uint64_t a = (uint64_t)m->head, b = (uint64_t)m->tail, c = m->len;
  for (int i = 0; i < 8; i++) {
    out[i] = (char)((a >> (8 * i)) & 0xff);
    out[8 + i] = (char)((b >> (8 * i)) & 0xff);
    out[16 + i] = (char)((c >> (8 * i)) & 0xff);
  }
}

static int meta_decode(const char *v, size_t n, list_meta_t *m) {
  if (n != 24) return -1;
  uint64_t a = 0, b = 0, c = 0;
  for (int i = 0; i < 8; i++) {
    a |= (uint64_t)(unsigned char)v[i] << (8 * i);
    b |= (uint64_t)(unsigned char)v[8 + i] << (8 * i);
    c |= (uint64_t)(unsigned char)v[16 + i] << (8 * i);
  }
  m->head = (int64_t)a;
  m->tail = (int64_t)b;
  m->len = c;
  return 0;
}

/* 1 = 找到，0 = 不存在，-1 = 出错 */
static int list_meta_get(const char *mkey, size_t mlen, list_meta_t *m) {
  char *err = NULL;
  size_t vlen = 0;
  char *v = rocksdb_get(g_db, g_ropt, mkey, mlen, &vlen, &err);
  if (err) {
    mark_failed("list meta get", err);
    return -1;
  }
  if (!v) return 0;
  int ret = meta_decode(v, vlen, m) == 0 ? 1 : -1;
  rocksdb_free(v);
  if (ret < 0) {
    fprintf(stderr, "[ROCKSDB] corrupt list meta, ignored\n");
    g_failed = 1;
  }
  return ret;
}

int kvs_rocks_init(void) {
  if (!g_config.enable_rocksdb) return 0;

  g_opts = rocksdb_options_create();
  rocksdb_options_set_create_if_missing(g_opts, 1);
  /* 限制后台 compaction 线程，避免抢主循环 CPU */
  rocksdb_options_set_max_background_jobs(g_opts, 2);
  rocksdb_options_set_write_buffer_size(g_opts, 64 << 20);
  rocksdb_options_set_max_write_buffer_number(g_opts, 3);
  rocksdb_options_set_max_open_files(g_opts, 256);
  rocksdb_options_set_keep_log_file_num(g_opts, 3);

  char *err = NULL;
  g_db = rocksdb_open(g_opts, g_config.rocksdb_path, &err);
  if (!g_db || err) {
    fprintf(stderr, "[ROCKSDB] open %s failed: %s\n", g_config.rocksdb_path,
            err ? err : "(unknown)");
    if (err) rocksdb_free(err);
    if (g_db) {
      rocksdb_close(g_db);
      g_db = NULL;
    }
    rocksdb_options_destroy(g_opts);
    g_opts = NULL;
    return -1;
  }

  g_wopt = rocksdb_writeoptions_create();
  rocksdb_writeoptions_set_sync(g_wopt,
                                g_config.rocksdb_sync == KVS_ROCKS_SYNC_ALWAYS);
  g_ropt = rocksdb_readoptions_create();
  g_enabled = 1;
  printf("[ROCKSDB] opened %s (sync=%s)\n", g_config.rocksdb_path,
         g_config.rocksdb_sync == KVS_ROCKS_SYNC_ALWAYS  ? "always"
         : g_config.rocksdb_sync == KVS_ROCKS_SYNC_EVERYSEC ? "everysec"
                                                           : "no");
  return 0;
}

void kvs_rocks_close(void) {
  if (!g_db) return;
  if (g_enabled) {
    char *err = NULL;
    rocksdb_flush_wal(g_db, 1, &err);
    if (err) {
      fprintf(stderr, "[ROCKSDB] flush WAL on close: %s\n", err);
      rocksdb_free(err);
    }
  }
  rocksdb_close(g_db);
  g_db = NULL;
  g_enabled = 0;
  if (g_wopt) {
    rocksdb_writeoptions_destroy(g_wopt);
    g_wopt = NULL;
  }
  if (g_ropt) {
    rocksdb_readoptions_destroy(g_ropt);
    g_ropt = NULL;
  }
  if (g_opts) {
    rocksdb_options_destroy(g_opts);
    g_opts = NULL;
  }
}

int kvs_rocks_enabled(void) { return g_enabled; }

int kvs_rocks_set_len(int type, const void *key, size_t keylen,
                      const void *val, size_t vlen) {
  if (!g_enabled) return 0;
  int klen = build_key_len(g_kbuf, sizeof g_kbuf, (uint8_t)type, key, keylen);
  if (klen < 0) {
    fprintf(stderr, "[ROCKSDB] key too long (max 65535)\n");
    g_failed = 1;
    return -1;
  }
  char *err = NULL;
  rocksdb_put(g_db, g_wopt, g_kbuf, (size_t)klen, val, vlen, &err);
  if (err) {
    mark_failed("put", err);
    return -1;
  }
  kvs_rocks_tick();
  return 0;
}

int kvs_rocks_del_len(int type, const void *key, size_t keylen) {
  if (!g_enabled) return 0;
  int klen = build_key_len(g_kbuf, sizeof g_kbuf, (uint8_t)type, key, keylen);
  if (klen < 0) {
    g_failed = 1;
    return -1;
  }
  char *err = NULL;
  rocksdb_delete(g_db, g_wopt, g_kbuf, (size_t)klen, &err);
  if (err) {
    mark_failed("delete", err);
    return -1;
  }
  kvs_rocks_tick();
  return 0;
}

int kvs_rocks_set(int type, const char *key, const char *val, size_t vlen) {
  if (!key) return -1;
  return kvs_rocks_set_len(type, key, strlen(key), val, vlen);
}

int kvs_rocks_del(int type, const char *key) {
  if (!key) return -1;
  return kvs_rocks_del_len(type, key, strlen(key));
}

int kvs_rocks_list_push(const char *key, char *const elems[], int n, int left) {
  if (!g_enabled || n <= 0) return 0;
  int mlen = build_key(g_kbuf, sizeof g_kbuf, KVS_RS_LIST, key);
  if (mlen < 0) {
    g_failed = 1;
    return -1;
  }

  list_meta_t m;
  int got = list_meta_get(g_kbuf, (size_t)mlen, &m);
  if (got < 0) return -1;
  if (got == 0) {
    m.head = 0;
    m.tail = -1;
    m.len = 0;
  }

  rocksdb_writebatch_t *wb = rocksdb_writebatch_create();
  for (int i = 0; i < n; i++) {
    int64_t pos = left ? --m.head : ++m.tail;
    memcpy(g_ebuf, g_kbuf, (size_t)mlen);
    pos_encode(pos, g_ebuf + mlen);
    const char *e = elems[i] ? elems[i] : "";
    rocksdb_writebatch_put(wb, g_ebuf, (size_t)(mlen + 8), e, strlen(e));
    m.len++;
  }
  char meta[24];
  meta_encode(&m, meta);
  rocksdb_writebatch_put(wb, g_kbuf, (size_t)mlen, meta, sizeof meta);

  char *err = NULL;
  rocksdb_write(g_db, g_wopt, wb, &err);
  rocksdb_writebatch_destroy(wb);
  if (err) {
    mark_failed("list push", err);
    return -1;
  }
  kvs_rocks_tick();
  return 0;
}

int kvs_rocks_list_pop(const char *key, int left) {
  if (!g_enabled) return 0;
  int mlen = build_key(g_kbuf, sizeof g_kbuf, KVS_RS_LIST, key);
  if (mlen < 0) {
    g_failed = 1;
    return -1;
  }

  list_meta_t m;
  int got = list_meta_get(g_kbuf, (size_t)mlen, &m);
  if (got <= 0) return 0;
  if (m.len == 0 || m.head > m.tail) return 0;

  int64_t pos = left ? m.head : m.tail;
  memcpy(g_ebuf, g_kbuf, (size_t)mlen);
  pos_encode(pos, g_ebuf + mlen);

  rocksdb_writebatch_t *wb = rocksdb_writebatch_create();
  rocksdb_writebatch_delete(wb, g_ebuf, (size_t)(mlen + 8));
  if (left)
    m.head++;
  else
    m.tail--;
  m.len--;
  if (m.len == 0) {
    rocksdb_writebatch_delete(wb, g_kbuf, (size_t)mlen);
  } else {
    char meta[24];
    meta_encode(&m, meta);
    rocksdb_writebatch_put(wb, g_kbuf, (size_t)mlen, meta, sizeof meta);
  }

  char *err = NULL;
  rocksdb_write(g_db, g_wopt, wb, &err);
  rocksdb_writebatch_destroy(wb);
  if (err) {
    mark_failed("list pop", err);
    return -1;
  }
  kvs_rocks_tick();
  return 0;
}

int kvs_rocks_flushall(void) {
  if (!g_enabled) return 0;
  rocksdb_writebatch_t *wb = rocksdb_writebatch_create();
  /* 所有 key 的首字节都是 type(1..5)，小于 0xff，一次范围删除即可 */
  rocksdb_writebatch_delete_range(wb, "", 0, "\xff", 1);
  char *err = NULL;
  rocksdb_write(g_db, g_wopt, wb, &err);
  rocksdb_writebatch_destroy(wb);
  if (err) {
    mark_failed("flushall", err);
    return -1;
  }
  kvs_rocks_tick();
  return 0;
}

void kvs_rocks_compact(void) {
  if (!g_enabled) return;
  /* 阻塞：flush memtable 并合并，回收旧版本 */
  rocksdb_compact_range(g_db, NULL, 0, NULL, 0);
}

void kvs_rocks_tick(void) {
  if (!g_enabled || g_config.rocksdb_sync != KVS_ROCKS_SYNC_EVERYSEC) return;
  uint64_t now = now_ms();
  if (now - g_last_wal_sync_ms < 1000) return;
  g_last_wal_sync_ms = now;
  char *err = NULL;
  rocksdb_flush_wal(g_db, 1, &err);
  if (err) {
    mark_failed("flush WAL", err);
  }
}

int kvs_rocks_take_error(void) {
  int f = g_failed;
  g_failed = 0;
  return f;
}

/* ---------- 启动恢复 ---------- */

/* list 元素按 pos 升序排列，直接 RPUSH 即可还原顺序 */
int kvs_rocks_load_all(void) {
  if (!g_enabled) return 0;
  kvs_engine_t *eng = kvs_engine();

  rocksdb_iterator_t *it = rocksdb_create_iterator(g_db, g_ropt);
  if (!it) {
    fprintf(stderr, "[ROCKSDB] create iterator failed\n");
    return -1;
  }

  uint64_t n_rbtree = 0, n_hash = 0, n_skip = 0;
  uint64_t n_list_key = 0, n_list_elem = 0, n_unknown = 0;
  uint64_t t0 = now_ms();

  for (rocksdb_iter_seek_to_first(it); rocksdb_iter_valid(it);
       rocksdb_iter_next(it)) {
    size_t klen = 0, vlen = 0;
    const char *k = rocksdb_iter_key(it, &klen);
    const char *v = rocksdb_iter_value(it, &vlen);
    if (klen < 3) {
      n_unknown++;
      continue;
    }
    unsigned type = (unsigned char)k[0];
    size_t nlen = ((size_t)(unsigned char)k[1] << 8) |
                  (size_t)(unsigned char)k[2];
    if (nlen + 3 > klen) {
      n_unknown++;
      continue;
    }

    char *name = (char *)malloc(nlen + 1);
    char *val = (char *)malloc(vlen + 1);
    if (!name || !val) {
      free(name);
      free(val);
      fprintf(stderr, "[ROCKSDB] out of memory during load\n");
      break;
    }
    memcpy(name, k + 3, nlen);
    name[nlen] = '\0';
    if (type != KVS_RS_LIST) {
      memcpy(val, v, vlen);
      val[vlen] = '\0';
    }

    switch (type) {
    case 1: /* 旧版 array 数据，并入 hash */
    case KVS_RS_HASH:
      if (g_config.enable_hash && eng->hash) {
        hash_set_len(eng->hash, name, nlen, val, vlen);
        n_hash++;
      }
      break;
    case KVS_RS_RBTREE:
      if (g_config.enable_rbtree && eng->rbtree) {
        rbtree_set_len(eng->rbtree, name, nlen, val, vlen);
        n_rbtree++;
      }
      break;
    case KVS_RS_SKIPLIST:
      if (g_config.enable_skiplist && eng->skiplist) {
        skiplist_set_len(eng->skiplist, name, nlen, val, vlen);
        n_skip++;
      }
      break;
    case KVS_RS_LIST:
      if (klen == nlen + 3) {
        n_list_key++; /* meta，位置信息留在 DB 里，恢复时不需要 */
      } else if (klen == nlen + 11) {
        if (g_config.enable_list && eng->list) {
          list_push(eng->list, name, v, vlen, 0, NULL);
          n_list_elem++;
        }
      } else {
        n_unknown++;
      }
      break;
    default:
      n_unknown++;
      break;
    }

    free(name);
    free(val);
  }

  rocksdb_iter_destroy(it);
  printf("[ROCKSDB] loaded in %llu ms: rbtree=%llu hash=%llu "
         "skiplist=%llu list=%llu keys/%llu elems, skipped=%llu\n",
         (unsigned long long)(now_ms() - t0),
         (unsigned long long)n_rbtree, (unsigned long long)n_hash,
         (unsigned long long)n_skip, (unsigned long long)n_list_key,
         (unsigned long long)n_list_elem, (unsigned long long)n_unknown);
  return 0;
}
