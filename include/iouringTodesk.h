#ifndef _IOURING_
#define _IOURING_
#include <errno.h>
#include <fcntl.h>
#include <liburing.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// ====================== 配置 ======================
#define QUEUE_DEPTH 128

// ====================== 回调类型定义 ======================
// 小驼峰：asyncIoCb_t
typedef void (*asyncIoCb_t)(int result, void *userData);

// 内部请求上下文（小驼峰：ioReq）
struct ioReq {
  int fd;
  void *buf;
  size_t len;
  asyncIoCb_t cb;
  void *userData; // 小驼峰
};

// ====================== 全局 io_uring 实例 ======================
static struct io_uring gRing; // 小驼峰
static int gInited = 0;       // 小驼峰

// ====================== 对外可调用 API（小驼峰命名） ======================

int uringAsyncWrite(int fd, void *buf, size_t len, off_t offset, asyncIoCb_t cb,
                    void *userData);
int uringInit(void);
/*
 * 把本轮攒在 SQ ring 里的请求一次性提交给内核（一次 io_uring_enter）。
 * 事件循环每轮末尾调用一次；uringAsyncWrite 不再自己 submit。
 * 没有待提交请求时直接返回 0，不产生 syscall。
 */
int uringFlush(void);
void writeCallback(int res, void *data);
void uringProcessCqes(void);
#endif