#include "config.h"
#include "hash.h"
#include "iouringTodesk.h"
#include "kvstore.h"
#include "list.h"
#include "rbtree.h"
#include "skiplist.h"
#include "traversal.h"
#include "rdb_format.h"
#include "crc32c.h"
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern kvs_rbtree_t *global_rbtree;
extern kvs_hash_t *global_hash;
extern kvs_skiplist_t *global_skiplist;
extern kvs_list_store_t *global_list;

// ====================== RDB 快照构造（引用计数 + 异步落盘） ======================
#define RDB_BUF_INIT_SIZE (1024 * 1024) // 初始 1MB

typedef struct {
  char *data;
  size_t len;
  size_t cap;
  int err; /* 一旦置位，后续写入全部忽略，避免扩容失败后越界 */
} RdbBuf;

static void rdb_buf_init(RdbBuf *buf) {
  buf->cap = RDB_BUF_INIT_SIZE;
  buf->data = (char *)malloc(buf->cap);
  buf->len = 0;
  buf->err = (buf->data == NULL);
}

static int rdb_buf_ensure(RdbBuf *buf, size_t need) {
  if (buf->err)
    return -1;
  if (buf->len + need > buf->cap) {
    while (buf->len + need > buf->cap)
      buf->cap *= 2;
    char *new_data = (char *)realloc(buf->data, buf->cap);
    if (!new_data) {
      buf->err = 1;
      return -1;
    }
    buf->data = new_data;
  }
  return 0;
}

static void rdb_buf_write(RdbBuf *buf, const void *src, size_t n) {
  if (buf->err)
    return;
  memcpy(buf->data + buf->len, src, n);
  buf->len += n;
}

// 写入一条二进制键值对：[4字节klen][4字节vlen][key bytes][value bytes]
static void rdb_buf_kv(RdbBuf *buf, const char *key, size_t klen,
                       const char *value, size_t vlen) {
  uint32_t k32 = (uint32_t)klen;
  uint32_t v32 = (uint32_t)vlen;
  rdb_buf_ensure(buf, 8 + klen + vlen);
  rdb_buf_write(buf, &k32, 4);
  rdb_buf_write(buf, &v32, 4);
  rdb_buf_write(buf, key, klen);
  rdb_buf_write(buf, value, vlen);
}

/* 写一条 list：[klen][count][key][elen][elem]...，head→tail 顺序 */
static void rdb_buf_list_entry(const char *key, const kvs_list_t *list,
                               void *ctx) {
  RdbBuf *buf = (RdbBuf *)ctx;
  if (!buf || !key || !list) return;
  uint32_t klen = (uint32_t)strlen(key);
  uint32_t nelem = (uint32_t)list->len;
  rdb_buf_ensure(buf, 8 + klen);
  rdb_buf_write(buf, &klen, 4);
  rdb_buf_write(buf, &nelem, 4);
  rdb_buf_write(buf, key, klen);
  for (list_node_t *n = list->head; n; n = n->next) {
    uint32_t elen = (uint32_t)n->len;
    rdb_buf_ensure(buf, 4 + elen);
    rdb_buf_write(buf, &elen, 4);
    if (elen > 0) rdb_buf_write(buf, n->value, elen);
  }
}

/* 直接遍历结构写入缓冲，避免中间 KvInf_t 拷贝 */
static void rdb_buf_section(RdbBuf *buf, const char *type, uint64_t count) {
  char header[64];
  int hlen = snprintf(header, sizeof(header), "%s %llu\n", type,
                      (unsigned long long)count);
  if (rdb_buf_ensure(buf, (size_t)hlen) == 0)
    rdb_buf_write(buf, header, (size_t)hlen);
}

static void rdb_rbtree_cb(const void *key, const void *value,
                          KvsRbtreeColor color, void *user_data) {
  (void)color;
  rdb_buf_kv((RdbBuf *)user_data, (const char *)key, sds_len((kvs_sds)key),
             (const char *)value, sds_len((kvs_sds)value));
}

static void rdb_buf_hash(RdbBuf *buf, kvs_hash_t *hash) {
  for (int i = 0; i < hash->max_slots; i++) {
    for (hashnode_t *node = hash->nodes[i]; node; node = node->next)
      rdb_buf_kv(buf, node->key, sds_len(node->key), node->value,
                 sds_len(node->value));
  }
}

static void rdb_buf_skiplist(RdbBuf *buf, kvs_skiplist_t *sl) {
  for (Node *n = sl->header->forward[0]; n; n = n->forward[0])
    rdb_buf_kv(buf, n->key, sds_len(n->key), n->value, sds_len(n->value));
}

/* ==================== 快照对象生命周期 ==================== */

static void rdb_snapshot_destroy(rdb_snapshot_t *snap) {
  if (!snap)
    return;
  free(snap->buf);
  free(snap);
}

void rdb_snapshot_hold(rdb_snapshot_t *snap) {
  if (snap)
    __atomic_add_fetch(&snap->refs, 1, __ATOMIC_ACQ_REL);
}

void rdb_snapshot_put(rdb_snapshot_t *snap) {
  if (!snap)
    return;
  if (__atomic_sub_fetch(&snap->refs, 1, __ATOMIC_ACQ_REL) == 0)
    rdb_snapshot_destroy(snap);
}

/* ==================== 快照构造 ==================== */

rdb_snapshot_t *rdb_snapshot_build(void) {
  RdbBuf buf;
  rdb_buf_init(&buf);
  if (buf.err) {
    perror("[RDB] malloc buffer failed");
    return NULL;
  }

  /* 文件头：magic + version + flags + payload_len，长度稍后回填 */
  if (rdb_buf_ensure(&buf, RDB_HEADER_SIZE) == 0) {
    char header[RDB_HEADER_SIZE] = {0};
    memcpy(header, RDB_MAGIC, RDB_MAGIC_LEN);
    rdb_put_u32(header + RDB_VERSION_OFFSET, RDB_VERSION_CURRENT);
    rdb_put_u32(header + RDB_FLAGS_OFFSET, 0);
    rdb_buf_write(&buf, header, sizeof(header));
  }

  // 红黑树
  if (g_config.enable_rbtree && global_rbtree) {
    rdb_buf_section(&buf, "rbtree", (uint64_t)global_rbtree->count);
    rbtree_traverse(global_rbtree, rdb_rbtree_cb, &buf);
  }

  // 哈希
  if (g_config.enable_hash && global_hash) {
    rdb_buf_section(&buf, "hash", (uint64_t)global_hash->count);
    rdb_buf_hash(&buf, global_hash);
  }

  // 跳表
  if (g_config.enable_skiplist && global_skiplist) {
    rdb_buf_section(&buf, "skiplist", (uint64_t)global_skiplist->count);
    rdb_buf_skiplist(&buf, global_skiplist);
  }

  // List：每个 key 一条记录，元素按 head→tail 顺序写入
  if (g_config.enable_list && global_list) {
    rdb_buf_section(&buf, "list", (uint64_t)list_key_count(global_list));
    list_foreach(global_list, rdb_buf_list_entry, &buf);
  }

  /* 回填 payload 长度，并在文件尾追加 CRC32C */
  uint64_t payload_len = buf.len - RDB_HEADER_SIZE;
  rdb_put_u64(buf.data + RDB_PAYLOAD_LEN_OFFSET, payload_len);
  uint32_t crc = crc32c(0, buf.data, buf.len);
  if (rdb_buf_ensure(&buf, RDB_CRC_LEN) == 0)
    rdb_buf_write(&buf, &crc, RDB_CRC_LEN);

  /* 任何一次扩容失败都放弃整份快照，绝不发布残缺镜像 */
  if (buf.err) {
    fprintf(stderr, "[RDB] snapshot build failed (out of memory)\n");
    goto fail;
  }

  rdb_snapshot_t *snap = (rdb_snapshot_t *)calloc(1, sizeof(*snap));
  if (!snap)
    goto fail;

  snap->buf = buf.data;
  snap->len = buf.len;
  snap->refs = 1;
  return snap;

fail:
  free(buf.data);
  return NULL;
}

/* ==================== 快照异步落盘 ==================== */

typedef struct {
  rdb_snapshot_t *snap;
  int fd;
} RdbWriteCtx;

extern volatile int g_rdb_write_done;

// RDB 写入完成回调：只释放自己持有的那个引用
static void rdb_write_callback(int res, void *data) {
  RdbWriteCtx *ctx = (RdbWriteCtx *)data;
  if (res < 0) {
    fprintf(stderr, "[RDB] io_uring write failed: %s\n", strerror(-res));
  } else {
    printf("[RDB] Async write complete (%d bytes)\n", res);
  }
  close(ctx->fd);
  rdb_snapshot_put(ctx->snap);
  free(ctx);
  g_rdb_write_done = 1;
}

int rdb_snapshot_persist(rdb_snapshot_t *snap) {
  if (!snap)
    return -1;

  // 打开文件（截断模式）
  int fd = open(g_config.log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) {
    perror("[RDB] open failed");
    return -1;
  }

  RdbWriteCtx *ctx = (RdbWriteCtx *)malloc(sizeof(RdbWriteCtx));
  if (!ctx) {
    perror("[RDB] malloc write ctx failed");
    close(fd);
    return -1;
  }
  ctx->snap = snap;
  ctx->fd = fd;

  // 提交成功才把引用交给异步写；失败则原样退回
  rdb_snapshot_hold(snap);
  int ret = uringAsyncWrite(fd, snap->buf, snap->len, 0, rdb_write_callback, ctx);
  if (ret < 0) {
    fprintf(stderr, "[RDB] uringAsyncWrite failed: %d\n", ret);
    rdb_snapshot_put(snap);
    free(ctx);
    close(fd);
    return -1;
  }

  /* 一次性大写入，立即提交；异步写持有快照引用，不再回读文件 */
  uringFlush();

  printf("[RDB] Submitted %zu bytes to io_uring\n", snap->len);
  return 0;
}

int dump_all_to_disk(void) {
  rdb_snapshot_t *snap = rdb_snapshot_build();
  if (!snap)
    return -1;

  int ret = rdb_snapshot_persist(snap);
  rdb_snapshot_put(snap); /* 异步写自己持有一个引用 */
  return ret;
}
