#include "resp.h"
#include "kvstore.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
extern char *command[];
extern int COMMAND_COUNT;

/* ===== Token 内存池：连续块 + 栈式索引，无锁（reactor 单线程） ===== */
#define TOKEN_POOL_SIZE 4096
#define TOKEN_BUF_SIZE  128

static char *pool_base = NULL;                 /* 整块内存起始地址 */
static char *token_free_stack[TOKEN_POOL_SIZE]; /* 空闲槽位指针栈 */
static int   token_free_top = 0;

void tokenPoolInit(void) {
  pool_base = malloc((size_t)TOKEN_POOL_SIZE * TOKEN_BUF_SIZE);
  for (int i = 0; i < TOKEN_POOL_SIZE; i++)
    token_free_stack[i] = pool_base + (size_t)i * TOKEN_BUF_SIZE;
  token_free_top = TOKEN_POOL_SIZE;
}

static char *tokenPoolAlloc(int len) {
  if (len >= TOKEN_BUF_SIZE || token_free_top <= 0)
    return NULL;                          /* 超大 token 或池耗尽，走 malloc */
  return token_free_stack[--token_free_top];
}

void tokenPoolFreeAll(char *cmd, char **params, int paramCnt) {
  if (cmd) {
    if (cmd >= pool_base && cmd < pool_base + (size_t)TOKEN_POOL_SIZE * TOKEN_BUF_SIZE)
      token_free_stack[token_free_top++] = cmd;
    else
      free(cmd);
  }
  for (int i = 0; i < paramCnt; i++) {
    if (params[i]) {
      if (params[i] >= pool_base && params[i] < pool_base + (size_t)TOKEN_POOL_SIZE * TOKEN_BUF_SIZE)
        token_free_stack[token_free_top++] = params[i];
      else
        free(params[i]);
    }
  }
}
// ====================== RESP 工具函数（小驼峰）======================
// 解析RESP中的数字（*和$后的长度）
static int parseInt(char **p) {
  int num = 0;
  while (isdigit(**p)) {
    num = num * 10 + (**p - '0');
    (*p)++;
  }
  return num;
}

// 跳过 \r\n 或 \0\n（当\r被替换为\0时）
static void skipCrlf(char **p) {
  if (**p == '\r' || **p == '\0')
    (*p)++;
  if (**p == '\n')
    (*p)++;
}

// ====================== 命令匹配函数（小驼峰）======================
// 输入命令字符串，返回命令索引、存储类型（使用哈希表 O(1) 查找）
int matchCommand(const char *cmd, StoreType *type) {
  // 计算命令长度（直到\r\n或结束符）
  int cmd_len = 0;
  while (cmd[cmd_len] != '\0' && cmd[cmd_len] != '\r' && cmd[cmd_len] != '\n') {
    cmd_len++;
  }

  int idx = cmdHashLookup(cmd, cmd_len);
  if (idx < 0) return -1;

  // 判定存储类型
  if (idx >= KVS_CMD_LPUSH && idx <= KVS_CMD_LRANGE)
    *type = STORE_LIST;
  else if (idx >= KVS_CMD_SKSET && idx <= KVS_CMD_SKEXIST)
    *type = STORE_SKIPLIST;
  else if (idx >= KVS_CMD_HSET && idx <= KVS_CMD_HEXIST)
    *type = STORE_HASH;
  else if (idx >= KVS_CMD_RSET && idx <= KVS_CMD_REXIST)
    *type = STORE_RBTREE;
  else
    *type = STORE_ARRAY;
  return idx;
}

// ====================== 单次解析：同时提取 token 并返回消耗字节数
// 返回值：>0 消耗字节数，0 数据不完整，-1 协议错误，-2 命令不存在
/* 内联命令解析：PING\r\n → cmd="PING", 返回消耗字节数 */
static int parseInlineCommand(const char *buf, int bufLen, char **outCmd,
                              char **params, int *paramCnt) {
  const char *p = buf;
  const char *end = buf + bufLen;

  /* 跳过前导空格 */
  while (p < end && (*p == ' ' || *p == '\t'))
    p++;

  /* 找到 \r\n 或 \n 结尾 */
  const char *line_end = p;
  while (line_end < end && *line_end != '\r' && *line_end != '\n')
    line_end++;

  if (line_end >= end)
    return 0; /* 数据不完整 */

  int line_len = line_end - p;
  if (line_len == 0)
    return -1;

  /* 按空格分割 tokens */
  char *line = malloc(line_len + 1);
  memcpy(line, p, line_len);
  line[line_len] = '\0';

  *paramCnt = 0;
  char *saveptr = NULL;
  char *token = strtok_r(line, " \t", &saveptr);
  int first = 1;
  int overflow = 0;
  while (token != NULL) {
    /* 参数个数保护：tokens[20] 最多容纳 19 个参数。
     * 超限时不再分配 token，但必须继续消费整行，否则客户端会等不到回包。 */
    if (!first && (*paramCnt >= PARSE_MAX_PARAMS || overflow)) {
      overflow = 1;
    } else {
      char *tbuf = tokenPoolAlloc((int)strlen(token));
      if (tbuf == NULL)
        tbuf = strdup(token);
      else
        strcpy(tbuf, token);

      if (tbuf == NULL) {
        overflow = 1; /* 内存不足也按超限处理，避免悬挂 */
      } else if (first) {
        *outCmd = tbuf;
        first = 0;
      } else {
        params[(*paramCnt)++] = tbuf;
      }
    }
    token = strtok_r(NULL, " \t", &saveptr);
  }
  free(line);

  /* 跳过 \r\n */
  int consumed = line_end - buf;
  if (consumed < bufLen && buf[consumed] == '\r')
    consumed++;
  if (consumed < bufLen && buf[consumed] == '\n')
    consumed++;

  if (overflow) {
    /* 返回负的已消费字节数，由上层回 -ERR 并推进读指针 */
    tokenPoolFreeAll(*outCmd, params, *paramCnt);
    *outCmd = NULL;
    *paramCnt = 0;
    return -consumed;
  }
  return consumed;
}

int parseRespKvOnePass(const char *buf, int bufLen, char **outCmd,
                       char **params, int *paramCnt, StoreType *type) {
  const char *p = buf;
  const char *end = buf + bufLen;
  *paramCnt = 0;

  /* 内联命令：不以 '*' 开头 */
  if (p >= end)
    return 0;
  if (*p != '*') {
    int consumed = parseInlineCommand(buf, bufLen, outCmd, params, paramCnt);
    if (consumed <= 0)
      return consumed;
    int cmdIdx = matchCommand(*outCmd, type);
    if (cmdIdx == -1)
      return -consumed; /* 返回负的已消耗字节数 */
    return consumed;
  }
  p++;
  if (p >= end) return 0;
  int totalArgs = parseInt((char **)&p);
  if (totalArgs <= 0)
    return -1;
  /* 元素个数上限：1 个命令名 + 最多 PARSE_MAX_PARAMS 个参数。
   * 超限命令也必须完整消费，再交由上层回 -ERR，不能静默丢弃。 */
  int overflow = (totalArgs > PARSE_MAX_PARAMS + 1);
  /* 跳过 \r\n */
  if (p + 2 > end) return 0;
  skipCrlf((char **)&p);

  for (int i = 0; i < totalArgs; i++) {
    if (p >= end || *p != '$')
      return -1;
    p++;
    if (p >= end) return 0;
    int len = parseInt((char **)&p);
    if (len < 0) return -1;
    if (p + 2 > end) return 0;
    skipCrlf((char **)&p);
    if (p + len > end) return 0;  /* 数据不完整 */
    if (overflow || (i > 0 && *paramCnt >= PARSE_MAX_PARAMS)) {
      overflow = 1; /* 超限：只消费字节，不分配 token */
    } else {
      /* 分配 token 并拷贝 */
      char *tbuf = tokenPoolAlloc(len);
      if (tbuf == NULL)
        tbuf = malloc(len + 1);
      if (tbuf == NULL) return -1; /* OOM */
      memcpy(tbuf, p, len);
      tbuf[len] = '\0';
      if (i == 0)
        *outCmd = tbuf;
      else
        params[(*paramCnt)++] = tbuf;
    }
    p += len;
    if (p + 2 > end) return 0;
    skipCrlf((char **)&p);
  }

  if (overflow) {
    tokenPoolFreeAll(*outCmd, params, *paramCnt);
    *outCmd = NULL;
    *paramCnt = 0;
    return -(int)(p - buf); /* 负的已消费字节数：上层回 -ERR */
  }

  int cmdIdx = matchCommand(*outCmd, type);
  if (cmdIdx == -1)
    return -(int)(p - buf); /* 返回负的已消耗字节数 */
  return p - buf;
}
