#include "resp.h"
#include "kvstore.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
extern char *command[];
extern int COMMAND_COUNT;

/* 批量解析器：token 写入调用方 arena，零 malloc，可多线程并发 */

void respBatchInit(resp_batch_t *b, resp_cmd_t *cmds, int max_cmds, char **toks,
                   int max_toks, char *arena, int arena_cap) {
  memset(b, 0, sizeof(*b));
  b->cmds = cmds;
  b->max_cmds = max_cmds;
  b->toks = toks;
  b->max_toks = max_toks;
  b->arena = arena;
  b->arena_cap = arena_cap;
}

void respBatchReset(resp_batch_t *b) {
  b->ncmds = 0;
  b->ntok = 0;
  b->arena_used = 0;
  b->consumed = 0;
  b->status = RESP_PARSE_OK;
}

/* 把 [src, src+len) 拷贝成 NUL 结尾的 token 放进 arena */
static char *arenaPut(resp_batch_t *b, const char *src, int len) {
  if (len < 0 || b->arena_used + len + 1 > b->arena_cap)
    return NULL;
  char *dst = b->arena + b->arena_used;
  if (len > 0)
    memcpy(dst, src, (size_t)len);
  dst[len] = '\0';
  b->arena_used += len + 1;
  return dst;
}

/* 有界版本 parseInt：返回 -1 表示数字溢出 */
static int parseIntBounded(const char **pp, const char *end, int *out) {
  const char *p = *pp;
  long long v = 0;
  int digits = 0;
  while (p < end && *p >= '0' && *p <= '9') {
    v = v * 10 + (*p - '0');
    if (v > 0x3fffffffLL)
      return -1;
    p++;
    digits++;
  }
  *pp = p;
  *out = digits ? (int)v : 0;
  return 0;
}

static void skipCrlfBounded(const char **pp, const char *end) {
  const char *p = *pp;
  if (p < end && *p == '\r')
    p++;
  if (p < end && *p == '\n')
    p++;
  *pp = p;
}

/* 解析一条 multibulk；失败返回 INCOMPLETE/_BUDGET/_PROTO */
static int parseMultibulkOne(const char **pp, const char *end, resp_batch_t *b,
                             int *out_argc, int *out_flags,
                             int *out_consumed) {
  const char *p = *pp;
  p++; /* '*' */
  int total_args = 0;
  if (parseIntBounded(&p, end, &total_args) != 0 || total_args <= 0)
    return RESP_PARSE_PROTO;

  /* 超过 tokens 上限：只消费字节不分配 token，由上层回 -ERR */
  int overflow = total_args > RESP_MAX_TOKENS;
  if (p + 2 > end)
    return RESP_PARSE_INCOMPLETE;
  skipCrlfBounded(&p, end);

  int argc = 0;
  int tok_start = b->ntok;
  int arena_mark = b->arena_used;
  const char *cmd_start = *pp;

  for (int i = 0; i < total_args; i++) {
    /* 注意：p >= end 表示连接缓冲区正好截断在命令中间（例如只收到了
     * "*3\r\n"），这是"数据不完整"而不是协议错误，必须等下一批数据，
     * 否则会错位消费后续命令。 */
    if (p >= end)
      return RESP_PARSE_INCOMPLETE;
    if (*p != '$')
      return RESP_PARSE_PROTO;
    p++;
    if (p >= end)
      return RESP_PARSE_INCOMPLETE;

    int len = 0;
    if (parseIntBounded(&p, end, &len) != 0 || len < 0)
      return RESP_PARSE_PROTO;
    if (p + 2 > end)
      return RESP_PARSE_INCOMPLETE;
    skipCrlfBounded(&p, end);
    if ((size_t)len > (size_t)(end - p))
      return RESP_PARSE_INCOMPLETE;

    if (!overflow) {
      if (len >= RESP_BIG_ARG && b->tok_lens && b->tok_zc) {
        b->tok_lens[b->ntok] = len;
        b->tok_zc[b->ntok] = 1;
        b->toks[b->ntok++] = (char *)p; /* 零拷贝：直接指向接收缓冲区 */
      } else {
        char *t = arenaPut(b, p, len);
        if (!t) { /* arena 放不下：回滚本条命令已分配的 token */
          b->ntok = tok_start;
          b->arena_used = arena_mark;
          return RESP_PARSE_BUDGET;
        }
        if (b->tok_lens && b->tok_zc) {
          b->tok_lens[b->ntok] = len;
          b->tok_zc[b->ntok] = 0;
        }
        b->toks[b->ntok++] = t;
      }
      argc++;
    }

    p += len;
    if (p + 2 > end)
      return RESP_PARSE_INCOMPLETE;
    skipCrlfBounded(&p, end);
  }

  *out_argc = overflow ? 0 : argc;
  *out_flags = overflow ? RESP_CMD_F_OVERFLOW : 0;
  *out_consumed = (int)(p - cmd_start);
  *pp = p;
  return RESP_PARSE_OK;
}

/* 解析一条 inline 命令（"PING\r\n" / "SET k v\r\n"） */
static int parseInlineOne(const char **pp, const char *end, resp_batch_t *b,
                          int *out_argc, int *out_flags, int *out_consumed) {
  const char *start = *pp;
  const char *p = start;

  while (p < end && (*p == ' ' || *p == '\t'))
    p++;

  const char *line_end = p;
  while (line_end < end && *line_end != '\r' && *line_end != '\n')
    line_end++;
  if (line_end >= end)
    return RESP_PARSE_INCOMPLETE; /* 行还没收全 */
  if (line_end == p)
    return RESP_PARSE_PROTO;

  int argc = 0;
  int overflow = 0;
  int tok_start = b->ntok;
  int arena_mark = b->arena_used;

  const char *q = p;
  while (q < line_end) {
    while (q < line_end && (*q == ' ' || *q == '\t'))
      q++;
    if (q >= line_end)
      break;
    const char *t = q;
    while (q < line_end && *q != ' ' && *q != '\t')
      q++;
    int len = (int)(q - t);

    if (overflow || argc >= RESP_MAX_TOKENS) {
      overflow = 1;
      continue; /* 继续扫描完整行，保证字节消费正确 */
    }
    char *dst = arenaPut(b, t, len);
    if (!dst) {
      b->ntok = tok_start;
      b->arena_used = arena_mark;
      return RESP_PARSE_BUDGET;
    }
    if (b->tok_lens && b->tok_zc) {
      b->tok_lens[b->ntok] = len;
      b->tok_zc[b->ntok] = 0;
    }
    b->toks[b->ntok++] = dst;
    argc++;
  }

  const char *e = line_end;
  if (e < end && *e == '\r')
    e++;
  if (e < end && *e == '\n')
    e++;

  *out_argc = overflow ? 0 : argc;
  *out_flags = overflow ? RESP_CMD_F_OVERFLOW : 0;
  *out_consumed = (int)(e - start);
  *pp = e;
  return RESP_PARSE_OK;
}

int respParseBatch(const char *buf, int len, resp_batch_t *b) {
  const char *p = buf;
  const char *end = buf + len;
  int start_ncmds = b->ncmds; /* 追加语义：返回值只统计本次新增的命令数 */

  b->consumed = 0;
  b->status = RESP_PARSE_OK;

  while (p < end) {
    int cmd_off = (int)(p - buf);

    /* 预留最坏情况：一条命令最多 RESP_MAX_TOKENS 个 token */
    if (b->ncmds >= b->max_cmds ||
        b->ntok + RESP_MAX_TOKENS > b->max_toks) {
      b->status = RESP_PARSE_BUDGET;
      b->consumed = cmd_off;
      return b->ncmds - start_ncmds;
    }

    int argc = 0, flags = 0, consumed = 0;
    int st = (*p == '*')
                 ? parseMultibulkOne(&p, end, b, &argc, &flags, &consumed)
                 : parseInlineOne(&p, end, b, &argc, &flags, &consumed);

    if (st != RESP_PARSE_OK) {
      b->status = st;
      /* 协议错误：上层会丢弃整个接收缓冲区 */
      b->consumed = (st == RESP_PARSE_PROTO) ? len : cmd_off;
      return b->ncmds - start_ncmds;
    }

    resp_cmd_t *c = &b->cmds[b->ncmds++];
    c->off = cmd_off;
    c->consumed = consumed;
    c->tok_idx = b->ntok - argc;
    c->argc = (uint16_t)argc;
    c->flags = (uint8_t)flags;
    c->pad = 0;
    b->consumed = cmd_off + consumed;
  }

  b->status = RESP_PARSE_OK;
  b->consumed = len;
  return b->ncmds - start_ncmds;
}

/* 只扫头部，不碰数据：让 recv 精确读到当前大 bulk 参数的末尾 */
int respReadHint(const char *buf, int len) {
  if (!buf || len <= 0) return 0;
  const char *p = buf;
  const char *end = buf + len;

  while (p < end) {
    if (*p != '*') return 0; /* inline/未知协议：交给正常读取 */
    const char *q = p + 1;
    long long argc = 0;
    int digits = 0;
    while (q < end && *q >= '0' && *q <= '9') {
      argc = argc * 10 + (*q - '0');
      if (argc > 1000000) return 0;
      q++;
      digits++;
    }
    if (!digits) return 0;
    if (q + 2 > end) return (int)(q - buf) + 2;
    if (q[0] != '\r' || q[1] != '\n') return 0;
    q += 2;

    for (long long i = 0; i < argc; i++) {
      if (q >= end) return (int)(q - buf) + 2;
      if (*q != '$') return 0;
      q++;
      long long blen = 0;
      digits = 0;
      while (q < end && *q >= '0' && *q <= '9') {
        blen = blen * 10 + (*q - '0');
        if (blen > 0x3fffffffLL) return 0;
        q++;
        digits++;
      }
      if (!digits) return 0;
      if (q + 2 > end) return (int)(q - buf) + 2;
      if (q[0] != '\r' || q[1] != '\n') return 0;
      q += 2;

      long long total = (long long)(q - buf) + blen + 2;
      if (q + blen + 2 > end) return (int)total;
      q += blen + 2;
    }
    /* 第一条已经完整：正常读，rpos 会随解析推进；
     * 不在这里扫描整条 pipeline，避免每次 recv 都做无谓的重复扫描 */
    (void)q;
    return 0;
  }
  return 0;
}
