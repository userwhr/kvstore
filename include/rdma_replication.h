#ifndef RDMA_REPLICATION_H
#define RDMA_REPLICATION_H

#include <stddef.h>
#include <semaphore.h>

// 全局同步标志（由 kvstore.c 定义，用于在 SYNC 期间阻止写操作）
extern volatile int g_syncing;

/* Master：监听 RDMA 端口并发送文件；返回 0 成功，-1 失败 */
int rdma_master_send_file(const char *file_path, int rdma_port);

/* Master：通过 RDMA 发送内存缓冲区 */
int rdma_master_send_mem(const void *data, size_t data_size, int rdma_port);

/* Master：同 rdma_master_send_mem，另在监听就绪时 sem_post(ready_sem) */
int rdma_master_send_mem_ex(const void *data, size_t data_size, int rdma_port,
                            sem_t *ready_sem);

/* Master RDMA 传输线程入口（文件路径版） */
void *rdma_master_send_file_thread(void *arg);

/* Master RDMA 传输线程入口（内存数据版） */
void *rdma_master_send_mem_thread(void *arg);

/* Slave：连接 Master 并接收文件数据到内存（调用方 free） */
int rdma_slave_recv_file(const char *server_ip, int rdma_port, char **out_buf,
                         size_t *out_size);

/* Master：等待 Slave 发 SYNC，RDMA 发送内存数据，返回 Slave 的 TCP fd */
int rdma_master_wait_slave_and_sync(const void *data, size_t data_size,
                                    int listen_fd, int rdma_port, int *slave_fd);

#endif // RDMA_REPLICATION_H
