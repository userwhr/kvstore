/*
 * repl_backlog 单元测试：追加/读取/覆盖/字节上限/reset/并发读写
 * 编译：make repl-unit
 */
#include "repl_backlog.h"

#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
      g_fail++;                                                                \
    }                                                                          \
  } while (0)

static int get_matches(uint64_t seq, const char *expect) {
  char *out = NULL;
  size_t len = 0;
  if (repl_get(seq, &out, &len) != 0)
    return 0;
  int ok = (len == strlen(expect)) && memcmp(out, expect, len) == 0;
  free(out);
  return ok;
}

static void test_basic(void) {
  CHECK(repl_backlog_init(4, 1024) == 0);
  CHECK(repl_current_seq() == 0);
  CHECK(repl_oldest_seq() == 0);

  char *out = NULL;
  size_t len = 0;
  CHECK(repl_get(1, &out, &len) == -1);

  CHECK(repl_append("SET a 1", 7) == 1);
  CHECK(repl_current_seq() == 1);
  CHECK(repl_oldest_seq() == 1);
  CHECK(get_matches(1, "SET a 1"));
  CHECK(repl_get(2, &out, &len) == -1);
  CHECK(repl_get(0, &out, &len) == -1);
}

static void test_eviction(void) {
  CHECK(repl_backlog_init(4, 1024) == 0);
  for (int i = 1; i <= 5; i++) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "SET k%d v%d", i, i);
    CHECK(repl_append(buf, (size_t)n) == (uint64_t)i);
  }
  /* 只保留 2..5 */
  CHECK(repl_oldest_seq() == 2);
  CHECK(repl_current_seq() == 5);
  CHECK(get_matches(2, "SET k2 v2"));
  CHECK(get_matches(5, "SET k5 v5"));

  char *out = NULL;
  size_t len = 0;
  CHECK(repl_get(1, &out, &len) == -1);
  CHECK(repl_get(6, &out, &len) == -1);
}

static void test_byte_limit(void) {
  /* 每条 10 字节，上限 25：第 3 条进来时会挤掉第 1 条 */
  CHECK(repl_backlog_init(100, 25) == 0);
  CHECK(repl_append("0123456789", 10) == 1);
  CHECK(repl_append("abcdefghij", 10) == 2);
  CHECK(repl_oldest_seq() == 1);

  CHECK(repl_append("ABCDEFGHIJ", 10) == 3);
  CHECK(repl_oldest_seq() == 2);
  CHECK(get_matches(2, "abcdefghij"));
  CHECK(get_matches(3, "ABCDEFGHIJ"));

  char *out = NULL;
  size_t len = 0;
  CHECK(repl_get(1, &out, &len) == -1);
}

static void test_oversize(void) {
  CHECK(repl_backlog_init(4, 8) == 0);
  CHECK(repl_append("123456789", 9) == 0);
  CHECK(repl_current_seq() == 0);
  CHECK(repl_append("", 0) == 0);
  CHECK(repl_append(NULL, 1) == 0);
}

static void test_reset(void) {
  CHECK(repl_backlog_init(4, 1024) == 0);
  CHECK(repl_append("SET a 1", 7) == 1);
  repl_backlog_reset();
  CHECK(repl_current_seq() == 0);
  CHECK(repl_oldest_seq() == 0);

  char *out = NULL;
  size_t len = 0;
  CHECK(repl_get(1, &out, &len) == -1);

  /* reset 后 seq 从 1 重新开始 */
  CHECK(repl_append("SET b 2", 7) == 1);
}

typedef struct {
  int appends;
  int errors;
} writer_arg_t;

static void *writer_fn(void *arg) {
  writer_arg_t *wa = (writer_arg_t *)arg;
  for (int i = 0; i < wa->appends; i++) {
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "SET concurrent%d %d", i, i);
    if (repl_append(buf, (size_t)n) == 0)
      wa->errors++;
  }
  return NULL;
}

static void test_concurrent(void) {
  CHECK(repl_backlog_init(1024, 4 * 1024 * 1024) == 0);

  writer_arg_t wa = {20000, 0};
  pthread_t th;
  CHECK(pthread_create(&th, NULL, writer_fn, &wa) == 0);

  /* 等 writer 至少写入一条，避免 reader 跑在 writer 启动之前导致 reads==0 */
  for (int i = 0; i < 1000000 && repl_current_seq() == 0; i++)
    sched_yield();

  int reads = 0;
  for (int i = 0; i < 20000; i++) {
    uint64_t head = repl_current_seq();
    if (head > 0) {
      uint64_t oldest = repl_oldest_seq();
      if (oldest > 0) {
        char *out = NULL;
        size_t len = 0;
        if (repl_get(oldest, &out, &len) == 0) {
          free(out);
          reads++;
        }
      }
    }
  }
  pthread_join(th, NULL);
  CHECK(wa.errors == 0);
  CHECK(reads > 0);
  CHECK(repl_current_seq() == 20000);
}

int main(void) {
  test_basic();
  test_eviction();
  test_byte_limit();
  test_oversize();
  test_reset();
  test_concurrent();

  repl_backlog_free();

  if (g_fail == 0) {
    printf("repl_backlog: ALL PASS\n");
    return 0;
  }
  fprintf(stderr, "repl_backlog: %d FAIL\n", g_fail);
  return 1;
}
