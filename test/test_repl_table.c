/*
 * repl_table framing 单元测试：
 *   - 正常区间发送/接收
 *   - 空区间
 *   - backlog 条目已被覆盖时发送失败
 *   - 非法头
 */
#include "repl_backlog.h"
#include "repl_table.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int g_fail = 0;

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
      g_fail++;                                                                \
    }                                                                          \
  } while (0)

typedef struct {
  char *data;
  size_t len;
} blob_t;

static int collect_cb(const char *blob, size_t len, void *ctx) {
  blob_t *b = (blob_t *)ctx;
  b->data = (char *)malloc(len ? len : 1);
  if (!b->data)
    return -1;
  if (len)
    memcpy(b->data, blob, len);
  b->len = len;
  return 0;
}

typedef struct {
  int fd;
  uint64_t base;
  uint64_t last;
  int rc;
} send_arg_t;

static void *send_thread(void *arg) {
  send_arg_t *sa = (send_arg_t *)arg;
  sa->rc = repl_table_send(sa->fd, sa->base, sa->last, 3000);
  return NULL;
}

static void test_roundtrip(void) {
  CHECK(repl_backlog_init(1024, 1 << 20) == 0);
  CHECK(repl_append("SET a 1", 7) == 1);
  CHECK(repl_append("SET b 2", 7) == 2);
  CHECK(repl_append("LPOP q", 6) == 3);

  int sv[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

  send_arg_t sa = {sv[1], 0, 3, -1};
  pthread_t th;
  CHECK(pthread_create(&th, NULL, send_thread, &sa) == 0);

  blob_t b = {NULL, 0};
  int rc = repl_table_recv_apply(sv[0], collect_cb, &b, 3000);

  pthread_join(th, NULL);
  CHECK(sa.rc == 0);
  CHECK(rc == 0);
  CHECK(b.len == 20);
  if (b.len == 20)
    CHECK(memcmp(b.data, "SET a 1SET b 2LPOP q", 20) == 0);

  free(b.data);
  close(sv[0]);
  close(sv[1]);
}

typedef struct {
  char *data;
  size_t len;
  size_t cap;
  int calls;
} accum_t;

static int accum_cb(const char *blob, size_t len, void *ctx) {
  accum_t *a = (accum_t *)ctx;
  if (a->len + len > a->cap) {
    size_t ncap = a->cap ? a->cap : 4096;
    while (ncap < a->len + len)
      ncap *= 2;
    char *nb = (char *)realloc(a->data, ncap);
    if (!nb)
      return -1;
    a->data = nb;
    a->cap = ncap;
  }
  if (len)
    memcpy(a->data + a->len, blob, len);
  a->len += len;
  a->calls++;
  return 0;
}

static void *send_multi_thread(void *arg) {
  send_arg_t *sa = (send_arg_t *)arg;
  sa->rc = repl_table_send_frame(sa->fd, 0, 2, 0, 3000);
  if (sa->rc == 0)
    sa->rc = repl_table_send_frame(sa->fd, 2, 4, 1, 3000);
  return NULL;
}

static void test_multiframe(void) {
  CHECK(repl_backlog_init(1024, 1 << 20) == 0);
  CHECK(repl_append("SET a 1", 7) == 1);
  CHECK(repl_append("SET b 2", 7) == 2);
  CHECK(repl_append("SET c 3", 7) == 3);
  CHECK(repl_append("SET d 4", 7) == 4);

  int sv[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

  send_arg_t sa = {sv[1], 0, 4, -1};
  pthread_t th;
  CHECK(pthread_create(&th, NULL, send_multi_thread, &sa) == 0);

  accum_t a = {0};
  int rc = repl_table_recv_apply(sv[0], accum_cb, &a, 3000);

  pthread_join(th, NULL);
  CHECK(sa.rc == 0);
  CHECK(rc == 0);
  CHECK(a.calls == 2);
  CHECK(a.len == 28);
  if (a.len == 28)
    CHECK(memcmp(a.data, "SET a 1SET b 2SET c 3SET d 4", 28) == 0);

  free(a.data);
  close(sv[0]);
  close(sv[1]);
}

static void test_empty(void) {  CHECK(repl_backlog_init(16, 1 << 20) == 0);
  CHECK(repl_append("SET a 1", 7) == 1);

  int sv[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

  send_arg_t sa = {sv[1], 1, 1, -1};
  pthread_t th;
  CHECK(pthread_create(&th, NULL, send_thread, &sa) == 0);

  blob_t b = {NULL, 0};
  int rc = repl_table_recv_apply(sv[0], collect_cb, &b, 3000);

  pthread_join(th, NULL);
  CHECK(sa.rc == 0);
  CHECK(rc == 0);
  CHECK(b.len == 0);

  free(b.data);
  close(sv[0]);
  close(sv[1]);
}

static void test_evicted(void) {
  /* max_entries=4，追加 5 条后 seq1 已被覆盖 */
  CHECK(repl_backlog_init(4, 1 << 20) == 0);
  for (int i = 1; i <= 5; i++) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "SET k%d v", i);
    CHECK(repl_append(buf, (size_t)n) == (uint64_t)i);
  }

  int sv[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  CHECK(repl_table_send(sv[1], 0, 5, 2000) == -1);
  close(sv[0]);
  close(sv[1]);
}

static void test_bad_header(void) {
  int sv[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

  repl_table_hdr_t hdr;
  memset(&hdr, 0xAB, sizeof(hdr));
  CHECK(repl_send_all(sv[1], &hdr, sizeof(hdr), 2000) == 0);

  blob_t b = {NULL, 0};
  CHECK(repl_table_recv_apply(sv[0], collect_cb, &b, 500) == -1);
  free(b.data);
  close(sv[0]);
  close(sv[1]);
}

int main(void) {
  test_roundtrip();
  test_multiframe();
  test_empty();
  test_evicted();
  test_bad_header();

  repl_backlog_free();

  if (g_fail == 0) {
    printf("repl_table: ALL PASS\n");
    return 0;
  }
  fprintf(stderr, "repl_table: %d FAIL\n", g_fail);
  return 1;
}
