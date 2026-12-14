#include "sds.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
  size_t len;
  size_t cap;
} sdshdr_t;

#define SDS_HDR(s) ((sdshdr_t *)((s) - sizeof(sdshdr_t)))

kvs_sds sds_new(const void *init, size_t len) {
  if (len > (size_t)-1 - sizeof(sdshdr_t) - 1)
    return NULL;

  char *base = (char *)malloc(sizeof(sdshdr_t) + len + 1);
  if (!base)
    return NULL;

  sdshdr_t *h = (sdshdr_t *)base;
  h->len = len;
  h->cap = len;

  char *buf = base + sizeof(sdshdr_t);
  if (len > 0 && init)
    memcpy(buf, init, len);
  buf[len] = '\0';
  return buf;
}

kvs_sds sds_new_cstr(const char *s) {
  if (!s)
    return sds_new(NULL, 0);
  return sds_new(s, strlen(s));
}

void sds_free(kvs_sds s) {
  if (s)
    free((char *)s - sizeof(sdshdr_t));
}

size_t sds_len(const kvs_sds s) {
  if (!s)
    return 0;
  return SDS_HDR(s)->len;
}

int sds_cmp(const kvs_sds a, const kvs_sds b) {
  size_t alen = sds_len(a);
  size_t blen = sds_len(b);
  size_t n = alen < blen ? alen : blen;

  int c = n ? memcmp(a, b, n) : 0;
  if (c != 0)
    return c;
  if (alen == blen)
    return 0;
  return alen < blen ? -1 : 1;
}

unsigned int sds_hash(const kvs_sds s) {
  return sds_hash_len(s, sds_len(s));
}

unsigned int sds_hash_len(const void *data, size_t len) {
  const unsigned char *p = (const unsigned char *)data;
  unsigned int h = 2166136261u;

  for (size_t i = 0; i < len; i++) {
    h ^= p[i];
    h *= 16777619u;
  }

  h ^= h >> 16;
  h *= 0x85ebca6b;
  h ^= h >> 13;
  return h;
}

kvs_sds sds_dup(const kvs_sds s) {
  if (!s)
    return sds_new(NULL, 0);
  return sds_new(s, sds_len(s));
}
