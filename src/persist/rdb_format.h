#ifndef _RDB_FORMAT_H
#define _RDB_FORMAT_H

#include <stdint.h>
#include <string.h>

/* 文件头：magic(8) + 保留区(8) */
#define RDB_MAGIC "KVSRDB\0\0"
#define RDB_MAGIC_LEN 8
/* v2 头：magic + version + flags + payload_len，文件尾 4 字节 CRC32C */
#define RDB_HEADER_SIZE 24
#define RDB_PAYLOAD_LEN_OFFSET 16
#define RDB_CRC_LEN 4
/* 版本字段：magic 之后的 u32 */
#define RDB_VERSION_OFFSET 8
#define RDB_FLAGS_OFFSET 12
#define RDB_VERSION_CURRENT 2

/* 小端读写，避免未对齐访问 */
static inline uint32_t rdb_get_u32(const void *p) {
  uint32_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}

static inline uint64_t rdb_get_u64(const void *p) {
  uint64_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}

static inline void rdb_put_u32(void *p, uint32_t v) { memcpy(p, &v, sizeof(v)); }

static inline void rdb_put_u64(void *p, uint64_t v) { memcpy(p, &v, sizeof(v)); }

#endif /* _RDB_FORMAT_H */
