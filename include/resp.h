#include "kvstore.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _RESP_
#define _RESP_

/* 单条命令最多参数个数：tokens[20] = 1 个命令名 + 19 个参数。
 * LPUSH key [element x18] / BLPOP key [x18] timeout 都在此上限内 */
#define PARSE_MAX_PARAMS 19

/* 一条命令最多 token 数（含命令名） */
#define RESP_MAX_TOKENS (PARSE_MAX_PARAMS + 1)

/* ---- 批量解析（IO 线程使用，解析结果放在调用方提供的固定缓冲区） ---- */
#define RESP_BATCH_MAX_CMDS 1024
#define RESP_BATCH_MAX_TOKS (RESP_BATCH_MAX_CMDS * RESP_MAX_TOKENS)
#define RESP_BATCH_ARENA (1024 * 1024)

/* 命令 entry 标志 */
#define RESP_CMD_F_OVERFLOW 0x01 /* 参数个数超限：只消费字节，由上层回 -ERR */

/* respBatch 的停止原因 */
enum {
  RESP_PARSE_OK = 0,        /* 缓冲区已全部解析完 */
  RESP_PARSE_INCOMPLETE,    /* 剩余的是一条不完整命令，等更多数据 */
  RESP_PARSE_BUDGET,        /* 本轮命令/ token /arena 预算用完，剩下的下轮再解析 */
  RESP_PARSE_PROTO          /* 协议错误：应丢弃整个缓冲区 */
};

/* 一条已解析命令的元信息；token 本身在 resp_batch_t.toks 中连续存放 */
typedef struct {
  int32_t off;      /* 相对本次解析缓冲区起点的偏移 */
  int32_t consumed; /* 该命令消费的字节数 */
  int32_t tok_idx;  /* 第一个 token 在 resp_batch_t.toks 中的下标 */
  uint16_t argc;    /* token 个数（含命令名） */
  uint8_t flags;    /* RESP_CMD_F_* */
  uint8_t pad;
} resp_cmd_t;

/*
 * 批量解析器。调用方提供 cmds/toks/arena 三块固定内存，解析过程零 malloc，
 * 因此可以在 IO 线程里并发调用（每个线程一份 ctx 即可）。
 * 解析是"追加"语义：ncmds/ntok/arena_used 会累加，便于一个 worker 一轮
 * 处理多个连接时把各自的结果都保留下来；下一轮开始前调用 respBatchReset。
 */
typedef struct {
  resp_cmd_t *cmds;
  int max_cmds;
  char **toks;
  int max_toks;
  char *arena;
  int arena_cap;

  /* 输出 / 累计状态 */
  int ncmds;
  int ntok;
  int arena_used;
  int consumed; /* 本次调用消费的字节数 */
  int status;   /* RESP_PARSE_* */
} resp_batch_t;

void respBatchInit(resp_batch_t *b, resp_cmd_t *cmds, int max_cmds, char **toks,
                   int max_toks, char *arena, int arena_cap);
void respBatchReset(resp_batch_t *b);
int respParseBatch(const char *buf, int len, resp_batch_t *b);

typedef enum {
  STORE_ARRAY,
  STORE_RBTREE,
  STORE_HASH,
  STORE_SKIPLIST,
  STORE_LIST
} StoreType;
// 给字符串添加4字节的头,并且修改字符串src=4+src
char *add_length_prefix(char *src);
// 解析头
int parse_head(const char *str, uint32_t *out_len);
int checkLastTwoCharsIsCRLF(char *str);
int removeLastTwoChars(char *str);
int parseRespKvOnePass(const char *buf, int bufLen, char **outCmd,
                       char **params, int *paramCnt, StoreType *type);
void tokenPoolInit(void);
void tokenPoolFreeAll(char *cmd, char **params, int paramCnt);
#endif