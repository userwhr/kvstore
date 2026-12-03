/*
 * 同步表 framing 实现
 */
#include "repl_table.h"

#include "repl_backlog.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int wait_fd(int fd, short events, int64_t deadline) {
  int64_t left = deadline - now_ms();
  if (left <= 0)
    return -1;
  if (left > 60000)
    left = 60000; /* poll 单次最多等 60s，外层会循环 */
  struct pollfd pfd = {.fd = fd, .events = events};
  return poll(&pfd, 1, (int)left);
}

int repl_send_all(int fd, const void *buf, size_t len, int timeout_ms) {
  if (fd < 0 || (!buf && len > 0))
    return -1;

  const char *p = (const char *)buf;
  size_t off = 0;
  int64_t deadline = now_ms() + (timeout_ms > 0 ? timeout_ms : 1);

  while (off < len) {
    ssize_t n = send(fd, p + off, len - off, MSG_NOSIGNAL);
    if (n > 0) {
      off += (size_t)n;
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (wait_fd(fd, POLLOUT, deadline) <= 0)
        return -1;
      continue;
    }
    return -1;
  }
  return 0;
}

int repl_recv_all(int fd, void *buf, size_t len, int timeout_ms) {
  if (fd < 0 || (!buf && len > 0))
    return -1;

  char *p = (char *)buf;
  size_t off = 0;
  int64_t deadline = now_ms() + (timeout_ms > 0 ? timeout_ms : 1);

  while (off < len) {
    ssize_t n = recv(fd, p + off, len - off, 0);
    if (n > 0) {
      off += (size_t)n;
      continue;
    }
    if (n == 0)
      return -1; /* EOF */
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      if (wait_fd(fd, POLLIN, deadline) <= 0)
        return -1;
      continue;
    }
    return -1;
  }
  return 0;
}

int repl_table_send_frame(int fd, uint64_t base_seq, uint64_t last_seq,
                          int final, int timeout_ms) {
  if (fd < 0 || last_seq < base_seq)
    return -1;

  repl_table_hdr_t hdr;
  memset(&hdr, 0, sizeof(hdr));
  hdr.magic = REPL_TABLE_MAGIC;
  hdr.version = REPL_TABLE_VERSION;
  hdr.flags = final ? REPL_TABLE_FLAG_FINAL : 0;
  hdr.base_seq = base_seq;
  hdr.last_seq = last_seq;
  hdr.count = last_seq - base_seq;

  if (repl_send_all(fd, &hdr, sizeof(hdr), timeout_ms) != 0)
    return -1;

  for (uint64_t seq = base_seq + 1; seq <= last_seq; seq++) {
    char *data = NULL;
    size_t len = 0;
    if (repl_get(seq, &data, &len) != 0) {
      fprintf(stderr,
              "[REPL] table send: seq=%llu already evicted, abort sync\n",
              (unsigned long long)seq);
      return -1;
    }
    if (len > UINT32_MAX) {
      free(data);
      return -1;
    }
    uint32_t l32 = (uint32_t)len;
    int rc = repl_send_all(fd, &l32, sizeof(l32), timeout_ms);
    if (rc == 0 && len > 0)
      rc = repl_send_all(fd, data, len, timeout_ms);
    free(data);
    if (rc != 0)
      return -1;
  }

  repl_table_end_t end;
  memset(&end, 0, sizeof(end));
  end.magic = REPL_TABLE_END_MAGIC;
  end.last_seq = last_seq;
  return repl_send_all(fd, &end, sizeof(end), timeout_ms);
}

int repl_table_send(int fd, uint64_t base_seq, uint64_t last_seq,
                    int timeout_ms) {
  return repl_table_send_frame(fd, base_seq, last_seq, 1, timeout_ms);
}

static int recv_one_frame(int fd, repl_apply_fn apply, void *ctx,
                          int timeout_ms, int *is_final) {
  if (fd < 0)
    return -1;

  repl_table_hdr_t hdr;
  if (repl_recv_all(fd, &hdr, sizeof(hdr), timeout_ms) != 0) {
    fprintf(stderr, "[REPL] table recv: header failed\n");
    return -1;
  }
  if (hdr.magic != REPL_TABLE_MAGIC || hdr.version != REPL_TABLE_VERSION ||
      hdr.last_seq < hdr.base_seq ||
      hdr.count != hdr.last_seq - hdr.base_seq) {
    fprintf(stderr, "[REPL] table recv: invalid header\n");
    return -1;
  }
  if (hdr.count > REPL_TABLE_MAX_BYTES / 4) {
    fprintf(stderr, "[REPL] table recv: count too large\n");
    return -1;
  }

  size_t cap = 4096;
  size_t len = 0;
  char *blob = (char *)malloc(cap);
  if (!blob)
    return -1;

  for (uint64_t i = 0; i < hdr.count; i++) {
    uint32_t l32 = 0;
    if (repl_recv_all(fd, &l32, sizeof(l32), timeout_ms) != 0)
      goto fail;
    if (l32 > REPL_TABLE_MAX_BYTES || len + l32 > REPL_TABLE_MAX_BYTES) {
      fprintf(stderr, "[REPL] table recv: entry too large\n");
      goto fail;
    }
    if (len + l32 > cap) {
      size_t ncap = cap;
      while (ncap < len + l32)
        ncap *= 2;
      char *nb = (char *)realloc(blob, ncap);
      if (!nb)
        goto fail;
      blob = nb;
      cap = ncap;
    }
    if (l32 > 0 && repl_recv_all(fd, blob + len, l32, timeout_ms) != 0)
      goto fail;
    len += l32;
  }

  repl_table_end_t end;
  if (repl_recv_all(fd, &end, sizeof(end), timeout_ms) != 0)
    goto fail;
  if (end.magic != REPL_TABLE_END_MAGIC || end.last_seq != hdr.last_seq) {
    fprintf(stderr, "[REPL] table recv: invalid end marker\n");
    goto fail;
  }

  if (apply && apply(blob, len, ctx) != 0) {
    fprintf(stderr, "[REPL] table recv: apply failed\n");
    goto fail;
  }

  if (is_final)
    *is_final = (hdr.flags & REPL_TABLE_FLAG_FINAL) != 0;

  free(blob);
  return 0;

fail:
  free(blob);
  return -1;
}

int repl_table_recv_apply(int fd, repl_apply_fn apply, void *ctx,
                          int timeout_ms) {
  if (fd < 0)
    return -1;

  for (;;) {
    int final = 0;
    if (recv_one_frame(fd, apply, ctx, timeout_ms, &final) != 0)
      return -1;
    if (final)
      return 0;
  }
}
