/*
 * ============================================================================
 * 复制积压缓冲区实现
 *
 * 环形数组 + 双上限（条数/字节数）。所有操作由一把 mutex 保护：
 * 主线程 repl_append，同步线程 repl_get，二者并发。
 * ============================================================================
 */
#include "repl_backlog.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint64_t seq;  /* 0 表示空槽 */
  uint32_t len;
  char *data;
} repl_entry_t;

static repl_entry_t *g_entries = NULL;
static size_t g_max_entries = 0;
static size_t g_max_bytes = 0;
static size_t g_count = 0;
static size_t g_bytes = 0;
static uint64_t g_head_seq = 0; /* 最新已分配的 seq */
static uint64_t g_tail_seq = 0; /* 最老仍保留的 seq */
static int g_initialized = 0;
static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;

static void entries_free_locked(void) {
  if (!g_entries)
    return;
  for (size_t i = 0; i < g_max_entries; i++) {
    free(g_entries[i].data);
    g_entries[i].data = NULL;
    g_entries[i].seq = 0;
    g_entries[i].len = 0;
  }
  free(g_entries);
  g_entries = NULL;
}

/* 调用方必须持有 g_mutex */
static int init_locked(size_t max_entries, size_t max_bytes) {
  if (max_entries == 0 || max_bytes == 0)
    return -1;

  entries_free_locked();

  g_entries = (repl_entry_t *)calloc(max_entries, sizeof(repl_entry_t));
  if (!g_entries) {
    g_initialized = 0;
    return -1;
  }

  g_max_entries = max_entries;
  g_max_bytes = max_bytes;
  g_count = 0;
  g_bytes = 0;
  g_head_seq = 0;
  g_tail_seq = 0;
  g_initialized = 1;
  return 0;
}

static int ensure_init_locked(void) {
  if (g_initialized)
    return 0;
  return init_locked(REPL_DEFAULT_MAX_ENTRIES, REPL_DEFAULT_MAX_BYTES);
}

int repl_backlog_init(size_t max_entries, size_t max_bytes) {
  pthread_mutex_lock(&g_mutex);
  int ret = init_locked(max_entries, max_bytes);
  pthread_mutex_unlock(&g_mutex);
  return ret;
}

void repl_backlog_free(void) {
  pthread_mutex_lock(&g_mutex);
  entries_free_locked();
  g_max_entries = 0;
  g_max_bytes = 0;
  g_count = 0;
  g_bytes = 0;
  g_head_seq = 0;
  g_tail_seq = 0;
  g_initialized = 0;
  pthread_mutex_unlock(&g_mutex);
}

void repl_backlog_reset(void) {
  pthread_mutex_lock(&g_mutex);
  for (size_t i = 0; i < g_max_entries; i++) {
    free(g_entries[i].data);
    g_entries[i].data = NULL;
    g_entries[i].seq = 0;
    g_entries[i].len = 0;
  }
  g_count = 0;
  g_bytes = 0;
  g_head_seq = 0;
  g_tail_seq = 0;
  pthread_mutex_unlock(&g_mutex);
}

uint64_t repl_current_seq(void) {
  pthread_mutex_lock(&g_mutex);
  uint64_t seq = g_head_seq;
  pthread_mutex_unlock(&g_mutex);
  return seq;
}

uint64_t repl_oldest_seq(void) {
  pthread_mutex_lock(&g_mutex);
  uint64_t seq = (g_count == 0) ? 0 : g_tail_seq;
  pthread_mutex_unlock(&g_mutex);
  return seq;
}

/* 调用方必须持有 g_mutex；覆盖最老的一条，返回被释放的字节数 */
static size_t evict_oldest_locked(void) {
  if (g_count == 0)
    return 0;

  size_t idx = (size_t)(g_tail_seq % g_max_entries);
  repl_entry_t *e = &g_entries[idx];
  if (e->seq != g_tail_seq) {
    /* 不应该发生：环形窗口不连续 */
    fprintf(stderr, "[REPL] backlog tail mismatch: slot=%zu seq=%llu tail=%llu\n",
            idx, (unsigned long long)e->seq,
            (unsigned long long)g_tail_seq);
  }

  size_t freed = e->len;
  free(e->data);
  e->data = NULL;
  e->len = 0;
  e->seq = 0;

  g_count--;
  g_bytes -= freed;
  g_tail_seq++;
  if (g_count == 0)
    g_tail_seq = 0;
  return freed;
}

uint64_t repl_append(const char *cmd, size_t len) {
  if (!cmd || len == 0 || len > UINT32_MAX)
    return 0;

  pthread_mutex_lock(&g_mutex);

  if (ensure_init_locked() != 0) {
    pthread_mutex_unlock(&g_mutex);
    return 0;
  }
  if (len > g_max_bytes) {
    pthread_mutex_unlock(&g_mutex);
    return 0;
  }

  /* 双上限：腾出条数和字节空间 */
  while (g_count >= g_max_entries || g_bytes + len > g_max_bytes) {
    if (g_count == 0)
      break;
    evict_oldest_locked();
  }

  char *copy = (char *)malloc(len);
  if (!copy) {
    pthread_mutex_unlock(&g_mutex);
    return 0;
  }
  memcpy(copy, cmd, len);

  uint64_t seq = g_head_seq + 1;
  size_t idx = (size_t)(seq % g_max_entries);
  repl_entry_t *e = &g_entries[idx];

  /* 理论上该槽位应已空（上面已按条数腾出），防御性释放一次 */
  if (e->data) {
    free(e->data);
    e->data = NULL;
    g_bytes -= e->len;
    if (g_count > 0)
      g_count--;
  }

  e->seq = seq;
  e->len = (uint32_t)len;
  e->data = copy;
  g_count++;
  g_bytes += len;
  g_head_seq = seq;

  if (g_count == 1)
    g_tail_seq = seq;

  pthread_mutex_unlock(&g_mutex);
  return seq;
}

int repl_get(uint64_t seq, char **out, size_t *out_len) {
  if (!out || !out_len || seq == 0)
    return -1;

  pthread_mutex_lock(&g_mutex);

  if (!g_initialized || g_count == 0 || seq > g_head_seq ||
      seq < g_tail_seq) {
    pthread_mutex_unlock(&g_mutex);
    return -1;
  }

  size_t idx = (size_t)(seq % g_max_entries);
  repl_entry_t *e = &g_entries[idx];
  if (e->seq != seq || !e->data) {
    pthread_mutex_unlock(&g_mutex);
    return -1;
  }

  char *copy = (char *)malloc(e->len ? e->len : 1);
  if (!copy) {
    pthread_mutex_unlock(&g_mutex);
    return -1;
  }
  memcpy(copy, e->data, e->len);
  *out = copy;
  *out_len = e->len;

  pthread_mutex_unlock(&g_mutex);
  return 0;
}
