#ifndef KVS_SDS_H
#define KVS_SDS_H

#include <stddef.h>

/*
 * 二进制安全的简单动态字符串：头部保存 len/cap，buf 允许内嵌 \0。
 * buf 仍然在末尾补一个 \0，方便只处理文本的旧调用方继续使用。
 */
typedef char *kvs_sds;

kvs_sds sds_new(const void *init, size_t len);
kvs_sds sds_new_cstr(const char *s);
void sds_free(kvs_sds s);
size_t sds_len(const kvs_sds s);
int sds_cmp(const kvs_sds a, const kvs_sds b);
unsigned int sds_hash(const kvs_sds s);
unsigned int sds_hash_len(const void *data, size_t len);
kvs_sds sds_dup(const kvs_sds s);

#endif
