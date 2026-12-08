#ifndef SLAVE_SERVICE_H
#define SLAVE_SERVICE_H

/* Slave 启动入口：SYNC → RDMA 全量 → 应用同步表 → 启动 Reactor */
int start_slave(void);

#endif // SLAVE_SERVICE_H
