#ifndef _CRC32C_H
#define _CRC32C_H

#include <stddef.h>
#include <stdint.h>

/* CRC32C（Castagnoli），用于落盘与传输的端到端校验 */
uint32_t crc32c(uint32_t crc, const void *data, size_t len);

#endif /* _CRC32C_H */
