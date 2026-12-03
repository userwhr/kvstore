#ifndef SLAVE_MANAGER_H
#define SLAVE_MANAGER_H

/*
 * ============================================================================
 * Slave 同步管理模块
 *
 * 负责 forwarder 子进程、UDS 协议（RESERVE/CANCEL/ADD/QUIT）
 * 以及 RDMA 全量传输线程。
 *
 * 从节点数量上限由 forwarder 判断；master 不维护 Slave fd 表。
 * ============================================================================
 */

#include <pthread.h>
#include <stdint.h>

#include "traversal.h"

/* 启动 eBPF forwarder 子进程（master 启动时调用；重复调用是空操作） */
int forwarder_start(void);

/*
 * 预约一个从节点名额。
 * 返回：0=预约成功，-1=已满，-2=通信失败
 */
int forwarder_reserve_slot(void);

/* 释放预约（同步失败或启动线程失败时调用） */
void forwarder_cancel_slot(void);

/* 切换屏障：HOLD 让 forwarder 暂存增量，RESUME 先 flush 再实时 */
int forwarder_hold(void);
int forwarder_resume(void);

/*
 * 把 Slave 连接的 fd 交给 forwarder（SCM_RIGHTS）。
 * 返回：0 成功，-1 失败
 */
int forwarder_send_add_slave(int slave_fd);

/*
 * 启动 Slave 同步（独立线程里通过 RDMA 发送内存快照）。
 * 调用方把 snap 的引用转交给本函数：线程负责在发送结束后 put，
 * 创建失败时由本函数 put。
 * 返回：0 成功，-1 失败
 */
int slave_start_sync(int slave_fd, rdb_snapshot_t *snap, uint64_t base_seq);

/* 信号处理：通知 forwarder 退出并等待 */
void slave_manager_shutdown(void);

#endif // SLAVE_MANAGER_H
