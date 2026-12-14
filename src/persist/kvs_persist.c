#include "config.h"
#include "kvstore.h"
#include "hash.h"
#include "kvs_engine.h"
#include "resp.h"
#include "rdb_format.h"
#include "crc32c.h"
#include <strings.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

// 文件恢复指令枚举（和你的网络指令一一对应）
enum {
  APPLY_CMD_START = 0, // 指令起始位

  // KV（hash 存储）
  APPLY_SET = APPLY_CMD_START,
  APPLY_DEL,
  APPLY_MOD,

  // 红黑树结构指令
  APPLY_RSET,
  APPLY_RDEL,
  APPLY_RMOD,

  // 跳表结构指令
  APPLY_SKSET,
  APPLY_SKDEL,
  APPLY_SKMOD,

  // List 结构指令（FEAT-001）
  APPLY_LPUSH,
  APPLY_RPUSH,
  APPLY_LPOP,
  APPLY_RPOP,

  /* 复制表里可能出现 FLUSHALL */
  APPLY_FLUSHALL,

  APPLY_CMD_MAX // 指令总数（用于循环匹配）
};
// 【必须配套】指令名称数组（和上面枚举一一对应）
const char *apply_command[] = {"set",  "del",   "mod",   "rset",
                              "rdel", "rmod",  "skset", "skdel",
                              "skmod", "lpush", "rpush", "lpop",
                              "rpop", "flushall"};
/* 打开文件并初始化结构体；返回 0 成功，-1 失败 */
int fcInit(const char *filename, file_content_t *fc) {
  // 1. 先判空！！！
  if (fc == NULL || filename == NULL) {
    return -1;
  }

  // 2. 初始化结构体
  memset(fc, 0, sizeof(file_content_t));

  // 3. 保存文件名（分配内存）
  fc->filename = malloc(strlen(filename) + 1);
  if (fc->filename == NULL) {
    perror("malloc filename failed");
    return -1;
  }
  strcpy(fc->filename, filename);

  // 4. 打开文件
  fc->file_fd = open(filename, O_RDWR | O_CREAT | O_APPEND, 0644);
  if (fc->file_fd == -1) {
    perror("open failed");
    free(fc->filename);
    fc->filename = NULL;
    return -1;
  }

  // ===================== 新增：获取文件大小 =====================
  struct stat file_stat;
  // fstat：通过文件描述符获取文件元信息（大小、权限、时间等）
  if (fstat(fc->file_fd, &file_stat) == -1) {
    perror("fstat get file size failed");
    // 失败必须清理资源！关闭fd、释放文件名内存
    close(fc->file_fd);
    free(fc->filename);
    fc->filename = NULL;
    fc->file_fd = -1;
    return -1;
  }

  // 赋值文件真实大小到结构体
  fc->file_size = (size_t)file_stat.st_size;
  // ============================================================

  return 0;
}

/* mmap 文件到内存（复用已打开的 fd）；返回 0 成功，-1 失败 */
int map_file_to_struct(file_content_t *fc) {
  // 1. 合法性校验
  if (fc == NULL || fc->file_fd == -1) {
    fprintf(stderr, "map_file_to_struct：未初始化或fd无效\n");
    return -1;
  }

  // 2. 直接复用已有fd，获取文件大小（无open！）
  struct stat st;
  if (fstat(fc->file_fd, &st) == -1) {
    perror("fstat failed");
    return -1;
  }
  fc->file_size = st.st_size;

  // 3. 文件为空，直接返回（无需mmap）
  if (fc->file_size == 0) {
    printf("Void file no need mmap\n");
    return 0;
  }

  // 4. 直接复用fd做mmap映射（核心：无open，纯复用）
  fc->file_data = mmap(NULL, fc->file_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                       fc->file_fd, // ✅ 复用init中打开的fd
                       0);

  if (fc->file_data == MAP_FAILED) {
    perror("mmap failed");
    return -1;
  }

  return 0;
}
/* 执行同步表/回放命令（无回包、不写持久化） */
static int apply_command_tokens(char *tokens[], int token_cnt) {
  kvs_engine_t *eng = kvs_engine();
  // 安全校验
  if (tokens == NULL || tokens[0] == NULL || token_cnt < 1) {
    fprintf(stderr, "命令应用：无效指令参数\n");
    return -1;
  }

  // 匹配指令类型（完全复用你的协议逻辑）
  int cmd = APPLY_CMD_START;
  for (cmd = APPLY_CMD_START; cmd < APPLY_CMD_MAX; cmd++) {
    if (strcasecmp(tokens[0], apply_command[cmd]) == 0) {
      break;
    }
  }

  // 仅执行内存操作，无持久化、无响应回发
  switch (cmd) {
  // KV（hash）：SET/DEL/MOD
  case APPLY_SET:
    if (hash_set(eng->hash, tokens[1], tokens[2]) > 0)
      hash_mod(eng->hash, tokens[1], tokens[2]);
    break;
  case APPLY_DEL:
    hash_del(eng->hash, tokens[1]);
    break;
  case APPLY_MOD:
    hash_mod(eng->hash, tokens[1], tokens[2]);
    break;

  // 红黑树：RSET/RDEL/RMOD
  case APPLY_RSET:
    rbtree_set(eng->rbtree, tokens[1], tokens[2]);
    break;
  case APPLY_RDEL:
    rbtree_del(eng->rbtree, tokens[1]);
    break;
  case APPLY_RMOD:
    rbtree_mod(eng->rbtree, tokens[1], tokens[2]);
    break;

  // 跳表：SKSET/SKDEL/SKMOD
  case APPLY_SKSET:
    skiplist_set(eng->skiplist, tokens[1], tokens[2]);
    break;
  case APPLY_SKDEL:
    skiplist_del(eng->skiplist, tokens[1]);
    break;
  case APPLY_SKMOD:
    skiplist_mod(eng->skiplist, tokens[1], tokens[2]);
    break;

  // List（FEAT-001）：LPUSH/RPUSH 多参数循环插入
  case APPLY_LPUSH:
  case APPLY_RPUSH: {
    int left = (cmd == APPLY_LPUSH);
    if (token_cnt < 3 || eng->list == NULL) break;
    for (int i = 2; i < token_cnt; i++) {
      if (tokens[i])
        list_push(eng->list, tokens[1], tokens[i], strlen(tokens[i]), left, NULL);
    }
    break;
  }
  // 弹出并丢弃：按记录的方向弹出
  case APPLY_LPOP:
  case APPLY_RPOP: {
    int left = (cmd == APPLY_LPOP);
    if (token_cnt < 2 || eng->list == NULL) break;
    free(list_pop(eng->list, tokens[1], left, NULL));
    break;
  }

  /* 全量/增量复制表可能出现 FLUSHALL */
  case APPLY_FLUSHALL: {
    if (g_config.enable_rbtree) {
      rbtree_destroy(eng->rbtree);
      rbtree_create(eng->rbtree);
    }
    if (g_config.enable_hash) {
      hash_destory(eng->hash);
      hash_creat(eng->hash, DEFAULT_TABLE_SIZE);
    }
    if (g_config.enable_skiplist) {
      skiplist_destory(eng->skiplist);
      skiplist_creat(eng->skiplist);
    }
    if (eng->list) {
      list_store_destroy(eng->list);
      list_store_init(eng->list, LIST_INIT_BUCKETS);
    }
    break;
  }

  default:
    fprintf(stderr, "命令应用：不支持的指令 -> %s\n", tokens[0]);
    break;
  }

  return 0;
}
// 配套释放函数（必须调用，防止内存/文件句柄泄漏）
void free_file_content(file_content_t *fc) {
  if (fc == NULL)
    return;

  // 1. 解除mmap映射
  if (fc->file_data != NULL && fc->file_size > 0) {
    munmap(fc->file_data, fc->file_size);
    fc->file_data = NULL;
  }

  // 2. 关闭文件描述符
  if (fc->file_fd != -1) {
    close(fc->file_fd);
    fc->file_fd = -1;
  }

  // 3. 释放文件名内存
  if (fc->filename != NULL) {
    free(fc->filename);
    fc->filename = NULL;
  }

  // 4. 清空结构体
  memset(fc, 0, sizeof(file_content_t));
  printf("✅ 资源释放完成\n");
}

/* 逐条解析 RESP 命令流并应用到存储引擎；返回 0 成功，-1 失败 */
int kvs_apply_commands(file_content_t *fc) {
  // 空文件直接返回
  if (fc->file_size == 0 || fc->file_data == NULL) {
    printf("NO CMD TO APPLY\n");
    return 0;
  }

  // 数据源：mmap映射的文件指令区 + 游标（替代原网络接收缓冲区）
  char *mmap_data = (char *)fc->file_data;
  size_t total_size = fc->file_size;
  size_t processed = 0; // 已处理的指令字节数

  // ====================== 完全复用你的原解析+执行循环逻辑
  // ======================
  while (processed < total_size) {
    char *curr_data = mmap_data + processed;
    int remaining = total_size - processed;

    char *cmd = NULL;
    char *params[PARSE_MAX_PARAMS] = {0};
    int paramCnt = 0;
    StoreType type;

    int consumed = parseRespKvOnePass(curr_data, remaining,
                                      &cmd, &params[0], &paramCnt, &type);

    if (consumed == 0)
      break;
    if (consumed < 0) {
      fprintf(stderr, "❌ 指令格式错误，终止执行\n");
      free(cmd);
      for (int i = 0; i < paramCnt; i++) free(params[i]);
      return -1;
    }

    char *tokens[20] = {0};
    tokens[0] = cmd;
    for (int i = 0; i < paramCnt; i++)
      tokens[i + 1] = params[i];

    apply_command_tokens(tokens, paramCnt + 1);

    free(cmd);
    for (int i = 0; i < paramCnt; i++)
      free(params[i]);

    processed += consumed;
  }
  return 0;
}

int snapshot_restore_from_mmap(file_content_t *fc) {
  kvs_engine_t *eng = kvs_engine();
  if (!fc || fc->file_data == MAP_FAILED || fc->file_size == 0) {
    printf("⚠️  空文件或映射失败，无需恢复\n");
    return 0;
  }

  char *data = (char *)fc->file_data;
  size_t size = fc->file_size;

  /* 只接受带 magic 的文件，不做旧格式兼容 */
  if (size < RDB_HEADER_SIZE ||
      memcmp(data, RDB_MAGIC, RDB_MAGIC_LEN) != 0) {
    fprintf(stderr, "错误：RDB magic 不匹配");
    fputc(10, stderr);
    return -1;
  }
  if (rdb_get_u32(data + RDB_VERSION_OFFSET) != RDB_VERSION_CURRENT) {
    fprintf(stderr, "错误：不支持的 RDB 版本 %u",
            rdb_get_u32(data + RDB_VERSION_OFFSET));
    fputc(10, stderr);
    return -1;
  }
  if (size < RDB_HEADER_SIZE + RDB_CRC_LEN) {
    fprintf(stderr, "错误：RDB 文件头不完整");
    fputc(10, stderr);
    return -1;
  }
  uint64_t payload_len = rdb_get_u64(data + RDB_PAYLOAD_LEN_OFFSET);
  if (payload_len != (uint64_t)(size - RDB_HEADER_SIZE - RDB_CRC_LEN)) {
    fprintf(stderr, "错误：RDB payload 长度不匹配");
    fputc(10, stderr);
    return -1;
  }
  uint32_t expected = rdb_get_u32(data + size - RDB_CRC_LEN);
  uint32_t actual = crc32c(0, data, size - RDB_CRC_LEN);
  if (expected != actual) {
    fprintf(stderr, "错误：RDB CRC 校验失败（期望 %08x，实际 %08x）",
            expected, actual);
    fputc(10, stderr);
    return -1;
  }
  data += RDB_HEADER_SIZE;
  size = (size_t)payload_len;
  size_t pos = 0;

  char current_type[32] = {0};

  while (pos < size) {
    // 1. 尝试读取类型行（文本格式："array 100\n"）
    char *line_start = data + pos;
    size_t remain = size - pos;
    char *line_end = memchr(line_start, '\n', remain);

    // 检查是否是合法的类型行：有\n、首字符是小写字母、行内全是可打印字符
    int is_type_line = 0;
    if (line_end && line_start[0] >= 'a' && line_start[0] <= 'z') {
      size_t check_len = (size_t)(line_end - line_start);
      int all_printable = 1;
      for (size_t i = 0; i < check_len; i++) {
        if (line_start[i] < 0x20 && line_start[i] != '\r') {
          all_printable = 0;
          break;
        }
      }
      if (all_printable) {
        size_t line_len = line_end - line_start;
        if (line_len > 0 && line_start[line_len - 1] == '\r')
          line_len--;

        char type_buf[32] = {0};
        int count;
        char temp[256] = {0};
        if (line_len < sizeof(temp)) {
          memcpy(temp, line_start, line_len);
          if (sscanf(temp, "%31s %d", type_buf, &count) == 2 &&
              (strcmp(type_buf, "array") == 0 ||
               strcmp(type_buf, "rbtree") == 0 ||
               strcmp(type_buf, "hash") == 0 ||
               strcmp(type_buf, "skiplist") == 0 ||
               strcmp(type_buf, "list") == 0)) {
            strncpy(current_type, type_buf, sizeof(current_type) - 1);
            pos = (size_t)(line_end - data + 1);
            is_type_line = 1;
          }
        }
      }
    }
    if (is_type_line)
      continue;

    // 2. 解析二进制数据：[4字节klen][4字节vlen][key bytes][value bytes]
    if (current_type[0] == '\0') {
      fprintf(stderr, "错误：在类型行之前遇到键值对\n");
      return -1;
    }

    if (pos + 8 > size) {
      fprintf(stderr, "错误：数据不完整\n");
      return -1;
    }

    uint32_t klen = *(uint32_t *)(data + pos);
    uint32_t vlen = *(uint32_t *)(data + pos + 4);
    pos += 8;

    if (klen > 4096 || (vlen > 4096 && strcmp(current_type, "list") != 0)) {
      fprintf(stderr, "错误：key或value长度异常 klen=%u vlen=%u\n", klen, vlen);
      return -1;
    }

    // 读取 key
    if (pos + klen > size) {
      fprintf(stderr, "错误：key数据不完整\n");
      return -1;
    }
    char key[4097] = {0};
    memcpy(key, data + pos, klen);
    pos += klen;

    /* List 段格式：[4B klen][4B nelem][key][4B elen][elem] * nelem
     * 其中 vlen 字段被复用为元素个数 */
    if (strcmp(current_type, "list") == 0) {
      uint32_t nelem = vlen;
      if (nelem > 1000000) {
        fprintf(stderr, "错误：list元素个数异常 nelem=%u\n", nelem);
        return -1;
      }
      for (uint32_t i = 0; i < nelem; i++) {
        if (pos + 4 > size) {
          fprintf(stderr, "错误：list元素长度不完整\n");
          return -1;
        }
        uint32_t elen = *(uint32_t *)(data + pos);
        pos += 4;
        if (elen > 4096 || pos + elen > size) {
          fprintf(stderr, "错误：list元素数据不完整 elen=%u\n", elen);
          return -1;
        }
        list_push(eng->list, key, data + pos, elen, 0, NULL);
        pos += elen;
      }
      continue;
    }

    // 读取 value
    if (pos + vlen > size) {
      fprintf(stderr, "错误：value数据不完整\n");
      return -1;
    }
    char value[4097] = {0};
    memcpy(value, data + pos, vlen);
    pos += vlen;

    // 插入数据结构
    if (strcmp(current_type, "array") == 0 ||
        strcmp(current_type, "hash") == 0) {
      hash_set_len(eng->hash, key, klen, value, vlen);
    } else if (strcmp(current_type, "rbtree") == 0) {
      rbtree_set_len(eng->rbtree, key, klen, value, vlen);
    } else if (strcmp(current_type, "skiplist") == 0) {
      skiplist_set_len(eng->skiplist, key, klen, value, vlen);
    }
  }
  return 0;
}