/*
 * list.c 单元测试（可在 ASAN 下运行验证无泄漏）
 *
 * 覆盖：
 *   - 100 万次 push/pop 混合（key 反复创建/销毁）
 *   - 单 key 100 万元素 push 后全部 pop，内存释放
 *   - 10 万 key × 5 元素，list_foreach / list_element_count
 *   - LRANGE 负索引与越界裁剪、list_range 提前终止
 *   - 空列表自动删除 key、store destroy 释放全部节点
 *
 * 构建运行：
 *   make list-unit        # 普通
 *   make list-unit-asan   # ASAN + LeakSanitizer
 */
#include "list.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_visit_cnt = 0;
static int g_visit_stop = 0;

static int visit_cb(const char *value, size_t len, void *ctx) {
  (void)ctx;
  (void)value;
  (void)len;
  g_visit_cnt++;
  return (g_visit_stop > 0 && g_visit_cnt >= g_visit_stop) ? 1 : 0;
}

static int g_foreach_keys = 0;
static uint64_t g_foreach_elems = 0;

static void key_iter_cb(const char *key, const kvs_list_t *list, void *ctx) {
  (void)key;
  (void)ctx;
  g_foreach_keys++;
  g_foreach_elems += list->len;
}

int main(void) {
  kvs_list_store_t s;
  assert(list_store_init(&s, 64) == 0);
  assert(s.bucket_count == 64);

  /* ---------------- 100 万次 push/pop 混合 ---------------- */
  for (int i = 0; i < 1000000; i++) {
    char v[64];
    int n = snprintf(v, sizeof(v), "task-%d-0123456789abcdef", i);
    assert(list_push(&s, "q", v, (size_t)n, i & 1, NULL) == 0);
    char *p = list_pop(&s, "q", i & 1, NULL);
    assert(p != NULL);
    assert((int)strlen(p) == n);
    free(p);
  }
  assert(list_key_count(&s) == 0);
  assert(list_element_count(&s) == 0);

  /* ---------------- 单 key 100 万元素，再全部弹出 ---------------- */
  const char *payload = "0123456789abcdef0123456789abcdef"; /* 32B */
  for (int i = 0; i < 1000000; i++) {
    uint64_t len = 0;
    assert(list_push(&s, "big", payload, 32, 0, &len) == 0);
    if (i == 0) assert(len == 1);
  }
  uint64_t len = 0;
  assert(list_len(&s, "big", &len) == 0 && len == 1000000);
  assert(list_element_count(&s) == 1000000);
  for (int i = 0; i < 1000000; i++) {
    size_t vlen = 0;
    char *p = list_pop(&s, "big", 0, &vlen);
    assert(p != NULL && vlen == 32);
    free(p);
  }
  assert(list_len(&s, "big", &len) == 0 && len == 0);
  assert(list_key_count(&s) == 0);

  /* ---------------- 10 万 key × 5 元素 ---------------- */
  for (int i = 0; i < 100000; i++) {
    char k[40];
    snprintf(k, sizeof(k), "key-%d", i);
    for (int j = 0; j < 5; j++) {
      char v[32];
      int n = snprintf(v, sizeof(v), "v-%d-%d", i, j);
      assert(list_push(&s, k, v, (size_t)n, j & 1, NULL) == 0);
    }
  }
  assert(list_key_count(&s) == 100000);
  assert(list_element_count(&s) == 500000);
  g_foreach_keys = 0;
  g_foreach_elems = 0;
  list_foreach(&s, key_iter_cb, NULL);
  assert(g_foreach_keys == 100000);
  assert(g_foreach_elems == 500000);

  /* ---------------- LRANGE 语义 ---------------- */
  /* 单独构造一个确定的列表：RPUSH a b c d e */
  const char *abcde[] = {"a", "b", "c", "d", "e"};
  for (int i = 0; i < 5; i++)
    assert(list_push(&s, "seq", abcde[i], 1, 0, NULL) == 0);

  g_visit_cnt = 0;
  assert(list_range(&s, "seq", 0, -1, visit_cb, NULL) == 5 && g_visit_cnt == 5);
  g_visit_cnt = 0;
  assert(list_range(&s, "seq", -2, -1, visit_cb, NULL) == 2 && g_visit_cnt == 2);
  g_visit_cnt = 0;
  assert(list_range(&s, "seq", 3, 100, visit_cb, NULL) == 2 && g_visit_cnt == 2);
  g_visit_cnt = 0;
  assert(list_range(&s, "seq", 3, 1, visit_cb, NULL) == 0);
  g_visit_cnt = 0;
  assert(list_range(&s, "seq", -100, -50, visit_cb, NULL) == 0);
  g_visit_cnt = 0;
  assert(list_range(&s, "nokey", 0, -1, visit_cb, NULL) == 0);

  /* 提前终止：只访问 2 个就停 */
  g_visit_cnt = 0;
  g_visit_stop = 2;
  assert(list_range(&s, "seq", 0, -1, visit_cb, NULL) == 2 && g_visit_cnt == 2);
  g_visit_stop = 0;

  /* 顺序校验：pop 出来应是 a,b,c,d,e */
  const char *expect[] = {"a", "b", "c", "d", "e"};
  for (int i = 0; i < 5; i++) {
    size_t vlen = 0;
    char *p = list_pop(&s, "seq", 1, &vlen);
    assert(p != NULL && vlen == 1 && p[0] == expect[i][0]);
    free(p);
  }
  assert(list_exists_nonempty(&s, "seq") == 0);

  /* ---------------- destroy ---------------- */
  list_store_destroy(&s);
  assert(list_key_count(&s) == 0);

  printf("test_list_unit: OK\n");
  return 0;
}
