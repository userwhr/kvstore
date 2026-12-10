#ifndef EBPF_FORWARDER_H
#define EBPF_FORWARDER_H

#include <stddef.h>

/* 初始化 eBPF 环境（解除 RLIMIT_MEMLOCK），须在加载 BPF 前调用 */
void ebpf_init_rlimit(void);

/* 加载 XDP 程序到指定网卡；返回 0 成功，-1 失败 */
int ebpf_load_xdp(const char *ifname);

/**
 * @brief 卸载 XDP 程序
 */
void ebpf_unload_xdp(void);

/* 检查 XDP 程序是否已加载；1 已加载，0 未加载 */
int ebpf_is_xdp_loaded(void);

/* eBPF 转发主循环：轮询 perf buffer，把写命令扇出给所有 Slave */
int ebpf_forwarder_run(int uds_fd);

/* 添加 Slave fd 到转发列表；返回 0 成功，-1 失败 */
int ebpf_forwarder_add_slave(int slave_fd);

/* 从转发列表移除 Slave fd */
void ebpf_forwarder_remove_slave(int slave_fd);

#endif // EBPF_FORWARDER_H
