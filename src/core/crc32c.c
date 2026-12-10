#include "crc32c.h"

/* 0x82F63B78 是 Castagnoli 多项式的反射形式 */
static uint32_t table[256];
static int ready = 0;

static void crc32c_init(void) {
  for (uint32_t i = 0; i < 256; i++) {
    uint32_t c = i;
    for (int k = 0; k < 8; k++)
      c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : c >> 1;
    table[i] = c;
  }
  ready = 1;
}

uint32_t crc32c(uint32_t crc, const void *data, size_t len) {
  const unsigned char *p = (const unsigned char *)data;
  if (!ready) crc32c_init();
  crc = ~crc;
  while (len--)
    crc = table[(crc ^ *p++) & 0xff] ^ (crc >> 8);
  return ~crc;
}
