#include "iouringTodesk.h"
#include "mempool.h"

/**
 * @brief 初始化 io_uring（全局调用一次）
 */
int uringInit(void) {
  if (gInited)
    return 0;
  int ret = io_uring_queue_init(QUEUE_DEPTH, &gRing, 0);
  if (ret < 0) {
    fprintf(stderr, "uring init failed: %s\n", strerror(-ret));
    return ret;
  }
  gInited = 1;
  return 0;
}

/**
 * @brief 【外部核心调用】异步写文件（fd 作为第一个参数）
 * @param fd: 目标文件描述符（必传）
 * @param buf: 数据缓冲区
 * @param len: 数据长度
 * @param offset: 文件偏移量
 * @param cb: 完成回调
 * @param userData: 回调自定义数据
 */
int uringAsyncWrite(int fd, void *buf, size_t len, off_t offset, asyncIoCb_t cb,
                    void *userData) {
  if (!gInited)
    return -ENOLINK;

  // 分配请求对象
  struct ioReq *req = malloc(sizeof(*req));
  if (!req)
    return -ENOMEM;

  req->fd = fd;
  req->buf = buf;
  req->len = len;
  req->cb = cb;
  req->userData = userData;

  // 获取 SQE；环满时先把已入队的请求交给内核，腾出槽位
  struct io_uring_sqe *sqe = io_uring_get_sqe(&gRing);
  if (!sqe) {
    uringFlush();
    sqe = io_uring_get_sqe(&gRing);
  }
  if (!sqe) {
    free(req);
    return -EBUSY;
  }

  // 准备异步写请求
  io_uring_prep_write(sqe, fd, buf, len, offset);
  io_uring_sqe_set_data(sqe, req);
  /*
   * 不设置 IOSQE_ASYNC：
   *  - 内核优先在提交者上下文内联执行，省一次 io-wq 上下文切换；
   *  - 内联执行严格按 SQ 顺序，AOF 记录不会乱序（IOSQE_ASYNC 会并发
   *    丢给多个 io-wq worker，实测 1000 条里会出现十几处逆序）；
   *  - 少数真的会阻塞的写，内核会自动 fallback 到 io-wq，功能不受影响。
   */

  /*
   * 这里不再 io_uring_submit()：SQE 已经写进共享环，
   * 由事件循环末尾的 uringFlush() 统一提交，
   * 一轮 epoll_wait 内的多条 AOF 写入合并成 1 次 syscall。
   */
  return 0;
}

/**
 * @brief 异步落盘（fsync）同样带 fd 参数
 */
int uringAsyncFsync(int fd, asyncIoCb_t cb, void *userData) {
  if (!gInited)
    return -ENOLINK;

  struct ioReq *req = malloc(sizeof(*req));
  if (!req)
    return -ENOMEM;
  req->fd = fd;
  req->cb = cb;
  req->userData = userData;

  struct io_uring_sqe *sqe = io_uring_get_sqe(&gRing);
  if (!sqe) {
    uringFlush();
    sqe = io_uring_get_sqe(&gRing);
  }
  if (!sqe) {
    free(req);
    return -EBUSY;
  }

  io_uring_prep_fsync(sqe, fd, 0);
  io_uring_sqe_set_data(sqe, req);

  /* 同 uringAsyncWrite：只入队，交给 uringFlush() 统一提交 */
  return 0;
}

/**
 * @brief 把当前攒在 SQ ring 里的请求一次性提交给内核
 *
 * 事件循环每轮末尾调用一次：一轮里产生的所有 AOF 写入只花一次
 * io_uring_enter。没有待提交请求时直接返回，不产生 syscall。
 * 内核可能只消费一部分（资源紧张/信号），剩下的下次再提交。
 *
 * @return >=0 本次提交的数量, <0 错误码
 */
int uringFlush(void) {
  if (!gInited)
    return -ENOLINK;
  if (io_uring_sq_ready(&gRing) == 0)
    return 0;
  return io_uring_submit(&gRing);
}

/**
 * @brief 处理所有完成事件（循环处理）
 */
void uringProcessCqes(void) {
  if (!gInited)
    return;

  while (1) {
    struct io_uring_cqe *cqe;
    int ret = io_uring_peek_cqe(&gRing, &cqe);
    if (ret == -EAGAIN)
      break;
    if (ret < 0)
      return;

    struct ioReq *req = (struct ioReq *)io_uring_cqe_get_data(cqe);
    if (req->cb) {
      req->cb(cqe->res, req->userData);
    }

    free(req);
    io_uring_cqe_seen(&gRing, cqe);
  }
}

/**
 * @brief 释放资源
 */
void uringCleanup(void) {
  if (gInited) {
    io_uring_queue_exit(&gRing);
    gInited = 0;
  }
}

// ====================== 回调函数示例（小驼峰） ======================
// 修复后的回调函数
void writeCallback(int res, void *data) {
  // data 就是我们分配的堆内存 async_buf
  char *asyncBuf = (char *)data;

  if (res < 0) {
    printf("[❌ 异步写入失败] 错误: %s\n", strerror(-res));
  }
  // ✅ 关键：释放异步IO的堆内存（必须做！）
  free(asyncBuf);
}