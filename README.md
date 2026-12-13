# KVStore

一个用 C 语言编写的高性能键值存储引擎，兼容 Redis RESP 协议。

## 特性

- **数据结构**：哈希表（主 KV：SET/GET/DEL/MOD/EXIST）+ 红黑树 + 跳表 + 列表（List）
- **高性能**：基于 Epoll 的 Reactor 模型 + io_uring 异步 I/O（每轮事件循环批量提交，pipeline=160 时 QPS 提升约 70%）
- **Redis 兼容**：完整 RESP 协议支持，可使用 `redis-cli` 连接
- **持久化**：RocksDB 状态持久化（按 key 保存最新值，崩溃恢复）+ RDB 快照（SAVE / 主从全量同步）
- **主从复制**：RDMA 全量同步 + eBPF XDP 增量同步
- **内存优化**：链接 jemalloc 覆盖 glibc malloc（不依赖其头文件），FLUSHALL 时按 arena purge 归还内存
- **Pipeline 支持**：批量命令执行，大幅提升吞吐量
- **配置驱动**：灵活的配置文件控制所有参数
- **大 key / 大 value**：默认单条命令/响应上限 16MB，可通过 `MAX_BULK_LEN` 调整；大 bulk 精确读取 + 零拷贝解析
- **可观测性**：启动横幅、每次进程唯一的 Boot ID、带时间戳的结构化启动/退出日志（INFO/WARN/ERROR）
## 架构

```
┌─────────────────────────────────────────────────────────────┐
│                      KVStore Master                         │
├─────────────────────────────────────────────────────────────┤
│  ┌──────────┐  ┌────────────────┐  ┌──────────┐           │
│  │  RBTree  │  │  Hash (主 KV)  │  │ Skiplist │           │
│  └──────────┘  └────────────────┘  └──────────┘           │
├─────────────────────────────────────────────────────────────┤
│                      存储引擎层                              │
├─────────────────────────────────────────────────────────────┤
│  ┌──────────────┐  ┌──────────────┐  ┌──────────────────┐  │
│  │   Reactor    │  │   io_uring   │  │   RESP 解析器    │  │
│  │   (epoll)    │  │   异步 I/O   │  │   协议处理       │  │
│  └──────────────┘  └──────────────┘  └──────────────────┘  │
├─────────────────────────────────────────────────────────────┤
│  ┌──────────────┐  ┌──────────────┐  ┌──────────────────┐  │
│  │ RocksDB/RDB  │  │   RDMA       │  │   eBPF/XDP       │  │
│  │   持久化     │  │   主从复制   │  │   增量同步       │  │
│  └──────────────┘  └──────────────┘  └──────────────────┘  │
└─────────────────────────────────────────────────────────────┘
```

## 支持的命令

| 类别 | 命令 |
|------|------|
| **主 KV（hash）** | `SET`, `GET`, `DEL`, `MOD`, `EXIST` |
| **红黑树** | `RSET`, `RGET`, `RDEL`, `RMOD`, `REXIST` |
| **跳表** | `SKSET`, `SKGET`, `SKDEL`, `SKMOD`, `SKEXIST` |
| **列表/队列** | `LPUSH`, `RPUSH`, `LPOP`, `RPOP`, `BLPOP`, `BRPOP`, `LLEN`, `LRANGE` |
| **工具命令** | `SAVE`, `FLUSHALL`, `DBCOUNT`, `ECHO`, `COMMAND`, `SYNC` |

## 环境要求

### 系统要求

- Linux（内核 >= 5.1，支持 io_uring）
- GCC >= 9.0
- Clang/LLVM（编译 eBPF 程序）

### 依赖库

| 库 | 用途 | Ubuntu/Debian 安装包 |
|----|------|---------------------|
| liburing | io_uring 异步 I/O | `liburing-dev` |
| libibverbs | RDMA verbs | `libibverbs-dev` |
| librdmacm | RDMA 连接管理 | `librdmacm-dev` |
| libbpf | eBPF 库 | `libbpf-dev` |
| libelf | ELF 解析（eBPF 依赖） | `libelf-dev` |
| zlib | 压缩（eBPF 依赖） | `zlib1g-dev` |
| jemalloc | 内存分配器（链接时覆盖 glibc malloc，不需要头文件） | `libjemalloc-dev` |
| hiredis | Redis 客户端（测试用） | `libhiredis-dev` |

一键安装所有依赖（Ubuntu/Debian）：

```bash
# 必需依赖
sudo apt-get update
sudo apt-get install -y \
    build-essential \
    clang \
    llvm \
    liburing-dev \
    libibverbs-dev \
    librdmacm-dev \
    libbpf-dev \
    libelf-dev \
    zlib1g-dev

# 可选：jemalloc 内存分配器（推荐）
sudo apt-get install -y libjemalloc-dev

# 测试工具
sudo apt-get install -y libhiredis-dev
```

## 编译

### 快速开始

```bash
# 克隆仓库
git clone <repository-url>
cd kvstore
mkdir build log

# 编译（默认使用 jemalloc）
make

```

### 编译目标

| 目标 | 说明 |
|------|------|
| `make` | 编译主服务器（链接 jemalloc + eBPF） |
| `make nojemalloc` | 编译主服务器（链接 glibc malloc，用于对比） |
| `make debug` | 编译调试版本（含调试符号） |
| `make slave` | 编译从服务器 |
| `make test` | 编译测试客户端 |
| `make bench` | 编译性能测试工具 |

### 编译产物

- `master` - 主服务器
- `slave` - 从服务器
- `kv_client` - 测试客户端
- `test/benchmark` - 性能测试工具

## 启动与日志

启动时会打印产品横幅、版本、本次进程唯一的 Boot ID 和配置摘要：

```text
================================================================================
  █   █ █   █  ███  █████  ███  ████  █████
  █  █  █   █ █       █   █   █ █   █ █
  ███   █   █  ██     █   █   █ ████  ███
  █  █   █ █     █    █   █   █ █  █  █
  █   █   █   ███     █    ███  █   █ █████
================================================================================
  KVSTORE 1.1.0  ·  In-memory key-value store
  Boot ID: 83e4afa5c695965a

2026-12-14 00:28:14.001 [INFO] Boot ID      : 83e4afa5c695965a
2026-12-14 00:28:14.001 [INFO] Version      : 1.1.0
2026-12-14 00:28:14.001 [INFO] Listen       : 0.0.0.0:6379
2026-12-14 00:28:14.001 [INFO] Mode         : standalone
2026-12-14 00:28:14.001 [INFO] IO threads   : 1
2026-12-14 00:28:14.001 [INFO] Max bulk     : 16777216 bytes (16.0 MB)
2026-12-14 00:28:14.001 [INFO] Ready to accept connections on port 6379
```

- 日志格式统一为 `YYYY-MM-DD HH:MM:SS.mmm [INFO|WARN|ERROR]`；
- `Boot ID` 是每次进程启动时生成的 16 位十六进制随机标识，用于区分重启/多实例的日志；
- 启动、运行和退出日志都带 Boot ID，方便把同一次运行的事件串起来。

## 配置

运行前编辑 `kvstore.conf`：

### 大 key / 大 value 与缓冲区上限

单条命令/响应的默认上限是 **16MB**，可在 `kvstore.conf` 调整：

```conf
# 支持 k/kb/m/mb/g/gb，范围 1KB ~ 1GB
MAX_BULK_LEN 16mb
```

- rbuffer / wbuffer 按需扩容：小于 1MB 翻倍，达到 1MB 后每次增加 1MB（Redis SDS 风格）；
- ≥32KB 的 key/value 采用精确读取 + 零拷贝解析，不再整体翻倍或额外拷入 arena；
- 超过上限：请求返回 `-ERR command too large` 并关闭连接，响应返回 `-ERR value too large`。
### 使用 redis-cli 连接

```bash
redis-cli

# 示例命令
127.0.0.1:6379> SET mykey myvalue
OK
127.0.0.1:6379> GET mykey
"myvalue"
```

## List 数据结构与队列命令

FEAT-001 新增第 5 种数据结构 **List**：`哈希索引 + 双向链表`，用于「多 worker 抢任务、
FIFO 执行、无任务时不空转」的队列场景，可直接被 `redis-cli` 使用。

### 命令一览

| 命令 | 说明 | 复杂度 |
|---|---|---|
| `LPUSH key element [element ...]` | 头部插入，返回新长度 | O(1)/元素 |
| `RPUSH key element [element ...]` | 尾部插入，返回新长度 | O(1)/元素 |
| `LPOP key` | 头部弹出，空返回 nil | O(1) |
| `RPOP key` | 尾部弹出，空返回 nil | O(1) |
| `BLPOP key [key ...] timeout` | 头部弹出，无数据则阻塞 | O(1) |
| `BRPOP key [key ...] timeout` | 尾部弹出，无数据则阻塞 | O(1) |
| `LLEN key` | 列表长度 | O(1) |
| `LRANGE key start stop` | 范围查询，支持负索引 | O(返回元素数) |

### 使用示例

```bash
# 生产者
127.0.0.1:6379> RPUSH jobs t1 t2 t3
(integer) 3
127.0.0.1:6379> LRANGE jobs 0 -1
1) "t1"
2) "t2"
3) "t3"

# LPUSH 逐个头插：LPUSH k a b c => c b a
127.0.0.1:6379> LPUSH jobs hi
(integer) 4
127.0.0.1:6379> LRANGE jobs 0 -1
1) "hi"
2) "t1"
3) "t2"
4) "t3"

# 消费者（无任务时阻塞，timeout=0 表示永久阻塞）
127.0.0.1:6379> BLPOP jobs 5
1) "jobs"
2) "hi"
127.0.0.1:6379> BRPOP jobs 1
1) "jobs"
2) "t3"

# 超时返回 nil 数组（空 key 才会超时）
127.0.0.1:6379> BLPOP empty_jobs 1
(nil)
```

### 阻塞模型（BLPOP/BRPOP）

单线程 reactor 内实现，**不阻塞线程，只挂起连接**：

- 等待者按**阻塞先后**（FIFO）挂在全局链表上；push 成功后由事件循环统一唤醒，
  保证「先阻塞者先被服务」，多 key 时按**参数顺序**选择第一个非空列表；
- `epoll_wait` 的超时取「最近 deadline - now」（毫秒级，兜底 1000ms），
  因此超时精度不劣于 ±100ms，且空闲等待时进程不空转（CPU < 1%）；
- 阻塞期间不写任何响应、不解析该连接后续命令（pipeline 顺序保持），
  数据先留在接收缓冲区，解除阻塞后继续处理；
- 连接断开（EOF/RDHUP）时自动从等待链表摘除并释放 key 拷贝，不泄漏、不误唤醒。

### 持久化与复制

- **RocksDB 状态持久化（默认开启）**：每个写命令在内存执行成功后按 key 写入 RocksDB
  （编码 `type|klen|key[|pos]`），重复 `SET` 同一 key 只保留最新版本，不再按历史命令
  堆积；启动时 `rocksdb_open()` 自动重放 WAL，再全量遍历逻辑 key 重建内存结构，
  **不回放命令**。`SAVE` 会顺带触发一次全量 compaction 回收被覆盖的旧版本；
  `ROCKSDB_SYNC` 支持 `no / everysec / always`，默认 `everysec`。RocksDB 与内存结构是
  「durable mirror + 内存服务层」的关系。
- **RDB 全量快照**：用于 `SAVE`、退出落盘和主从全量同步；`list` 段格式为
  `[4B klen][4B 元素个数][key][4B elen][elem]...`，元素按 head → tail 顺序写入，
  恢复时追加到尾部，顺序完整；
- **FLUSHALL** 释放全部链表节点与索引，同时清空 RocksDB 状态库（DeleteRange）；
  **DBCOUNT** 输出 `rbtree:<n> hash:<n> skiplist:<n> list:<n> total:<n>`；
- **主从**：全量同步走 RDB（含 list 段）；增量同步由 eBPF forwarder 按写命令白名单
  转发，8 条 list 命令已加入白名单；从节点上来自 Master 的复制连接遇到 BLPOP
  **不会阻塞**（避免复制流停摆；客户端直连从节点的 BLPOP 仍可正常阻塞）。

### 兼容性说明与已知差异

1. **key 命名空间独立**：`SET k v` 与 `LPUSH k a` 可以共存（沿用现有每种结构独立
   命名空间的设计），而 Redis 会报 `WRONGTYPE`；
2. **单条命令元素 / key 上限 18**（受 `tokens[20]` 解析上限约束），超出返回
   `-ERR too many arguments`，需要拆成多条命令；Redis 上限为 1024×1024；
3. 不支持 `LPOP/RPOP key count`（Redis 6.2+）、`LINDEX/LSET/LINSERT/LREM/LTRIM`、
   `LMOVE/RPOPLPUSH/BLMOVE/BRPOPLPUSH`、`LMPOP/BLMPOP`；
4. `LRANGE` 单次响应受连接发送缓冲区剩余空间限制（约 4~9KB），超出时只返回能放下的
   前缀（返回的 `*count` 仍然合法），请用 `start/stop` 分批读取；
5. 启动时以 RocksDB 为准；RDB 只用于 `SAVE` 和主从全量同步，不再参与启动恢复
   （旧版本遗留的 AOF 文件不会再被读取，可以删除）；
6. `FLUSHALL` 会同时清空 RocksDB 状态库，重启不会复活已删除数据；
7. 主从复制走「XDP 抓包 + eBPF forwarder 转发原始命令」：`LPUSH/RPUSH/LPOP/RPOP`
   以及「有数据时立即返回的 BLPOP/BRPOP」可正常同步；但当 `BLPOP/BRPOP` 在 Master
   上真阻塞、随后被 PUSH 唤醒时，从节点只会应用那条 PUSH，**不会同步唤醒时的这次弹出**，
   因此该场景下主从可能短暂不一致。需要严格一致的场景建议用 `RPUSH` + 轮询 `LPOP`，
   或在后续版本为「唤醒弹出」补发一条复制的 `LPOP`。

### 配置项

```conf
# kvstore.conf
ENABLE_LIST yes   # 默认开启；关闭后 list 命令返回 -ERR list storage is disabled
```

### 测试与压测

```bash
make list-unit        # list.c 单元测试（100 万次 push/pop）
make list-unit-asan   # 同上，ASAN + LeakSanitizer 无泄漏
make test-list        # 一键验收：功能/并发/阻塞 + RDB/RocksDB 持久化 + Redis 差分
python3 test/test_list_acceptance.py 6390   # 也可对已启动的服务单独跑
```

`test/test_list_vs_redis.py` 会把同一串命令分别发给 kvstore 与本机真实的
`redis-server`（8.x）逐条比对响应；本机实测 52 条用例全部一致（仅按附录差异
排除了 `LPOP count`、`DBCOUNT` 等命令）。

本机（4 vCPU 共享虚拟机，单连接、无 pipeline，`redis-benchmark -n 200000`）实测：

| 指标 | 结果 |
|---|---|
| SET 基线 / LPUSH / RPUSH | 18.5k / 18.2k（98%）/ 18.3k rps |
| LPOP / RPOP | 18.3k / 18.4k rps |
| Pipeline（LPUSH，P=10 / P=100） | 185k / 1.23M rps |
| p50 延迟 | 0.047 ms |
| p99 延迟 | 0.079 ~ 0.127 ms（随宿主机调度抖动；安静时 0.079ms） |
| 唤醒延迟（push → BLPOP 收到响应） | p50 0.12ms，p99 0.21ms，max 0.27ms |
| 空闲阻塞 CPU | 0.000%（目标 < 1%） |
| 100 万元素（32B）内存 | RSS 增量 77.6 MB，81.4 B/元素（目标 < 120MB） |
| 全部弹出后 RSS | 回落到 8.6 MB（jemalloc 归还） |
| 并发 exactly-once | 10 消费者 × BRPOP × 10000 任务，0 重复 0 丢失 |

> 说明：LPUSH 吞吐约为 SET 的 98%~100%，满足「≥ SET 的 80%」；p99 受共享 VM 的
> 宿主机调度影响会有波动（本机偶见 10ms+ 的 max 尖刺，与 SET/GET 基线一致，
> 说明不是 List 路径引入的开销）。

## 测试

### 运行性能测试

```bash
# 编译测试工具
make bench

# 基础测试
./test/benchmark -t set -n 100000 -c 1 -p 6379

# Pipeline 测试
./test/benchmark_pipeline -t set -n 100000 -c 1 -P 10 -H <host> -p <port>
```

## RDMA 配置

主从复制需要配置 RDMA：

```bash
# 加载 RDMA 内核模块
sudo modprobe rdma_rxe

# 绑定网卡到 RDMA 设备
sudo ./scripts/setup_rdma.sh

# 或手动绑定：
sudo rdma link add rxe0 type rxe netdev ens33
```

## 项目结构

```
kvstore/
├── main.c                # 程序入口
├── src/
│   ├── core/             # 基础设施
│   │   ├── config.c/.h          # 配置解析
│   │   ├── kvs_mempool.c / mempool.h
│   │   ├── io_uringTodesk.c / iouringTodesk.h
│   │   └── thread_pool.c/.h     # IO 线程池（FEAT-002）
│   ├── engine/           # 存储引擎与命令层
│   │   ├── rbtree.c/.h          # 红黑树
│   │   ├── hash.c/.h            # 主 KV（SET/GET）
│   │   ├── skiplist.c/.h        # 跳表
│   │   ├── list.c/.h            # 列表（双向链表 + 哈希索引）
│   │   ├── kvstore.c/.h         # 命令分发 / 数据结构 API
│   │   └── Cmd.c                # 命令表
│   ├── network/          # 网络层
│   │   ├── reactor.c            # epoll Reactor / 阻塞唤醒
│   │   ├── resp.c/.h            # RESP 协议解析
│   │   └── server.h             # 连接结构
│   ├── persist/          # 持久化
│   │   ├── kvs_persist.c/.h     # RDB mmap + 命令流应用
│   │   ├── traversal.c/.h       # RDB 快照构建
│   │   └── kvs_rocksdb.c/.h     # RocksDB 状态库
│   └── replication/      # 复制：RDMA + eBPF
│       ├── rdma_replication.c/.h
│       ├── repl_backlog.c/.h
│       ├── repl_table.c/.h
│       ├── master_service.c/.h
│       ├── slave_service.c/.h
│       ├── slave_manager.c/.h
│       ├── ebpf_forwarder.c/.h
│       ├── ebpf_forwarder_main.c
│       └── XDP.bpf.c
├── docs/                 # 设计文档
│   └── feat-io-threadpool-and-rocksdb.md # IO 线程池 / RocksDB 持久化
├── test/                 # 测试和性能工具
│   ├── benchmark.c      # 基础性能测试
│   ├── benchmark_pipeline.c # Pipeline 测试
│   ├── test_list_unit.c     # list.c 单元测试（可 ASAN）
│   ├── test_list_acceptance.py # List 功能/并发/阻塞验收（T01~T13）
│   ├── test_list_persist.py    # List RDB/RocksDB 持久化验收
│   ├── test_list_vs_redis.py   # 与真实 Redis 的 List 行为差分对比
│   └── ...
├── scripts/              # 辅助脚本
│   ├── setup_rdma.sh    # RDMA 配置脚本
│   └── run_list_tests.sh # List 一键验收（make test-list）
├── kvstore.conf          # 配置文件
├── makefile              # 构建系统
└── README.md             # 项目说明
```

设计记录：[IO 线程池与 RocksDB 持久化](docs/feat-io-threadpool-and-rocksdb.md)。

# KVSTORE 性能测试报告
## 二、echo benchmark 测试

### 2.1 单连接测试（无 pipeline）

> 测试指令：`redis-benchmark -n 100000 -P 1 -p 6379 -c 1`
> 并发连接数：1，Pipeline 大小：1（无 pipeline）,网卡: lo

| 指标 | Redis | kvstore |
|------|-----------------|-----------------|
| QPS | 1841 请求/秒 | 2031 请求/秒 |

---

## 三、AOF 的性能对比（历史数据：AOF 已被 RocksDB 取代）

> 测试条件：单连接（c=1），无 pipeline（P=1）
> 目的：对比增量持久化/AOF 开关对性能的影响

| 测试场景 | QPS (请求/秒) | 平均延迟 | 性能影响（相对关闭AOF） |
|----------|---------------|----------|------------------------|
| kvstore 关闭 AOF | 2,041 | 0.4355 ms | 基准 |
| kvstore 开启 AOF | 1,884 | 0.4592 ms | -7.6% |
| Redis AOF 关闭 | 1,877 | 0.3126 ms | 基准 |
| Redis AOF 开启 | 1,620 | 0.3413 ms | -13.7% |

> 注：AOF 持久化路径已移除（改由 RocksDB 状态库承担），本表仅保留改造前的历史数据。

## 四、Pipeline 性能测试

> 测试命令：`redis-benchmark -n 1000000 -P <pipeline> -c 1 -t set`
> 测试环境：Ubuntu 虚拟机，lo 网卡

### 吞吐量对比

| Pipeline | KVSTORE QPS | Redis QPS | KVSTORE/Redis |
|----------|-------------|-----------|---------------|
| 1        | 2,041       | 1,877     | 1.1x          |
| 10       | 20,357      | 13,838    | 1.5x          |
| 20       | 40,205      | 21,068    | 1.9x          |
| 40       | 80,230      | 29,757    | 2.7x          |
| 80       | 156,470     | 36,921    | 4.2x          |
| 160      | 304,901     | 41,772    | **7.3x**      |

### Pipeline 160 火焰图分析

以下是 Pipeline=160 条件下 Redis 和 KVSTORE 的 CPU 火焰图对比：

**Redis 火焰图 (flamegraph.svg)**

![Redis 火焰图](./test/flamegraph.svg)

**KVSTORE 火焰图 (flamegraphkv.svg)**

![KVSTORE 火焰图](./test/flamegraphkv.svg)

> **性能差距分析**：从火焰图可以清晰看出，在 Pipeline 160 的高并发场景下，Redis 的 RESP 协议解析部分（`redisCommand`、`processMultibulkBuffer` 等函数）占据了大量 CPU 时间，成为性能瓶颈。而 KVSTORE 的协议解析更加高效，因此在高 Pipeline 场景下展现出显著的性能优势。

## 五、内存测试

> 测试方法：通过 `/proc/<pid>/status` 读取 VmSize（虚拟内存）和 VmRSS（物理内存）
> 测试流程：启动 → 写入 100w 条 rset → flushall
> jemalloc 版本 FLUSHALL 后通过 `mallctl arena.purge` 主动归还 dirty 页给 OS

### 详细数据（jemalloc + arena.purge）

| 阶段 | VmSize (KB) | VmRSS (KB) | VmHWM (KB) | RssAnon (KB) |
|------|-------------|------------|------------|--------------|
| 初始状态 | 34,876 | 6,080 | 6,080 | 644 |
| 100w rset 后 | 111,676 | 78,368 | 78,368 | 72,932 |
| flushall 后 | 111,676 | 24,808 | 78,504 | 19,244 |
| **释放量** | 0 | **-53,560 (-68.3%)** | - | -53,688 |

### 详细数据（glibc malloc）

| 阶段 | VmSize (KB) | VmRSS (KB) | VmHWM (KB) | RssAnon (KB) |
|------|-------------|------------|------------|--------------|
| 初始状态 | 20,544 | 3,340 | 3,340 | 320 |
| 100w rset 后 | 145,944 | 129,300 | 129,300 | 126,280 |
| flushall 后 | 145,880 | 32,592 | 129,080 | 29,572 |
| **释放量** | -64 | **-96,708 (-74.8%)** | - | -96,708 |

### 汇总对比

| 分配器 | VmRSS 启动 | VmRSS 峰值 | VmRSS 结束 | 每条占用 | flushall 释放率 |
|--------|------------|------------|------------|----------|----------------|
| jemalloc + purge | 6,080 | 78,368 | 24,808 | ~72 字节 | 68.3% |
| glibc malloc | 3,340 | 129,300 | 32,592 | ~126 字节 | **74.8%** |

### 结论

| 指标 | jemalloc + purge | glibc malloc | 差异 |
|------|------------------|--------------|------|
| 100w rset 后 VmRSS | 78,368 KB | 129,300 KB | **jemalloc 省 50 MB** |
| flushall 后 VmRSS | 24,808 KB | 32,592 KB | **jemalloc 省 7.6 MB** |
| flushall 内存释放率 | 68.3% | 74.8% | glibc 回收率略高 |
| 每条 rset 平均占用 | 72 字节 | 126 字节 | **jemalloc 省 43%** |

> jemalloc 的核心优势在**分配阶段**：每条数据省 54 字节，100w 条节省约 50 MB RSS。flushall 后两者 RSS 接近（24 MB vs 32 MB），但 glibc 在峰值时多占用了 50 MB。jemalloc 的 `arena.purge` 可主动归还 dirty 页，避免内存长期驻留。

## 六、Save 持久化性能影响测试

> 测试条件：单连接（c=1），Pipeline=1，命令 SET
> 总命令数：1,000,000（100 万条）
> 基准：无 SAVE 时 QPS = 1984
> 目的：评估不同 SAVE 间隔对整体 QPS 的影响

### 不同 SAVE 间隔的 QPS 对比

| SAVE 间隔 | SAVE 次数 | 总耗时 | QPS | 相对基准 |
|-----------|----------|-------|-----|---------|
| 不落盘 | 0 | 504s | **1984** | 基准 |
| 1,000 | 1000 | 624s | **1603** | -19.2% |
| 10,000 | 100 | 516s | **1938** | -2.3% |
| 100,000 | 10 | 505.2s | **1979** | -0.3% |
| 1,000,000 | 1 | 504.1s | **1983** | -0.1% |


## 七、eBPF 增量同步性能测试

> 测试条件：单连接（c=1），无 pipeline（P=1），端口 6379
> 目的：评估 eBPF XDP 拦截转发对主路径 QPS 的影响
> 命令：`./benchmark_pipeline -t <cmd> -n 100000 -c 1 -P 1 -H <> -p 6379`

| 测试场景 | 命令 | QPS (请求/秒) |
|----------|------|---------------|
| 未开启 BPF | set | 1215 |
| 开启 BPF| set | 966 |


## 八、sendfile 与 RDMA 文件传输对比测试

> 测试条件：两台虚拟机直连（桥接模式，无路由），通过 ens33 网卡传输
> 工具：`test_rdma_vs_sendfile`
> 注：RDMA 使用 Soft-RoCE（软件模拟），非 RDMA 硬件

### sendfile (TCP mmap+send) 测试

> 测试文件：500 MB

| 传输方式 | 传输速度 |
|----------|----------|
| sendfile | **338.08 MB/s** |

### RDMA (Soft-RoCE) 测试

> 测试文件：500 MB

| 传输方式 | 数值 |
|------|------|
| RDMA | **331.63 MB/s** |

### iperf3 网络带宽测试

| 测试场景 | 带宽 | 说明 |
|----------|------|------|
| 虚拟机直连（无路由） | **2.68 Gbits/sec (335 MB/s)** | 桥接模式，同一子网 |
| 经过路由 | **470 Mbits/sec (58.75 MB/s)** | 跨网段传输 |

### 对比结论

| 传输方式 | 速度 | 说明 |
|----------|------|------|
| sendfile (TCP) | **338.08 MB/s** | 接近网络带宽极限 |
| RDMA (Soft-RoCE) | **331.63/s** | 接近网络带宽极限 |
| 网络带宽（直连） | **335 MB/s** | iperf3 测试基准 |

> - sendfile 速度接近网络带宽极限，性能优秀
> - Soft-RoCE 是内核软件实现的 RDMA，相比真 RDMA 硬件（InfiniBand）性能仍有差距差距

## 九、io_uring 批量提交优化（历史；现在只用于 RDB 异步写）

> 背景（AOF 已移除，以下为历史记录）：原先 `uringAsyncWrite()` 每写一条 AOF 就调用一次 `io_uring_submit()`，
> 一条写命令对应一次 `io_uring_enter`，io_uring 的攒批能力完全没有用上。

### 9.1 改动

| 位置 | 改动 |
|------|------|
| `src/core/io_uringTodesk.c` | `uringAsyncWrite` / `uringAsyncFsync` 只把 SQE 写进共享环，不再提交；新增 `uringFlush()` |
| `src/network/reactor.c` | 每轮 `epoll_wait` 事件处理结束后统一 `uringFlush()` + `uringProcessCqes()` |
| `src/persist/traversal.c` | RDB 落盘后立即 flush |
| `main.c` | 信号处理退出前 flush 未提交的 io_uring 请求（RDB） |
| 提交标志 | 去掉 `IOSQE_ASYNC`：内联执行严格按 SQ 顺序，提交不再乱序，同时省一次 io-wq 上下文切换 |

效果：20000 条 `SET`（pipeline=100）的 `io_uring_enter` 从 20000 次降到 **200 次**。

> 注：AOF 路径已经移除；现在 `io_uring` 只用于 RDB 大块快照的异步落盘，
> 批量提交（`uringFlush()`）作用于 RDB 路径。下面的数据是 AOF 时代的记录。

### 9.2 与 Redis 的对比（历史数据：AOF 已移除）

> 测试条件：同一台 4 vCPU 虚拟机、本机 loopback、同一个 `redis-benchmark` 客户端、单连接（c=1）
> 三个进程同时存活、交替压测；kvstore 与 Redis 8.0 均开启 AOF
> （Redis `appendfsync everysec`，kvstore 未做 fsync，等于对 kvstore 更有利）
> 每档跑 2 轮取平均；共享虚拟机，数值有 ±10% 抖动

| Pipeline | 优化前 QPS | 优化后 QPS | Redis 8.0 QPS | 优化前 / Redis | 优化后 / Redis |
|---------:|-----------:|-----------:|--------------:|---------------:|---------------:|
| 1   | 16,400  | 15,800  | 17,200  | 0.95x | 0.92x |
| 10  | 134,400 | 150,400 | 148,800 | 0.90x | 1.01x |
| 20  | 187,900 | 251,100 | 278,500 | 0.67x | 0.90x |
| 40  | 262,500 | 361,300 | 440,200 | 0.60x | 0.82x |
| 80  | 325,700 | 544,300 | 726,000 | 0.45x | 0.75x |
| 160 | 362,600 | 634,900 | 972,200 | **0.37x** | **0.65x** |

- pipeline=1 时两者基本一样（本来就没有可攒的批，一条命令一次 enter）；
- pipeline 越深收益越大：pipeline=160 时 **+75%**，与 Redis 的差距从 0.37x 拉近到 0.65x。

### 9.3 历史结论（AOF 时代）

> AOF 路径已经移除，以下只作为当时的记录：

- pipeline=160 时批量提交把 QPS 从 36.3 万提升到 63.5 万（**+75%**），
  `io_uring_enter` 从 20000 降到 200；
- 但 AOF 改成 WAL 后恢复为每条命令一次 submit，开 AOF 相比关闭下降约 68%，
  瓶颈完全落在 AOF 写入路径；
- 后续对比发现：这种「小记录顺序追加」场景下 `writev`/`write` 明显快于
  io_uring 每命令提交（详见 AOF vs RocksDB 的压测记录）。这也是最终放弃
  AOF/io_uring 方案、改用 RocksDB 状态库的原因之一。

## 十、IO 线程池与 array 索引扩容（FEAT-002，历史）

> 注：array 结构已移除（SET/GET 改由 hash 承担），本节保留当时的测试记录。

### 10.1 目标

c30 之后单线程既要处理网络 IO / RESP 解析，又要修改数据结构，QPS 落后于
Redis。本特性把 **recv + 解析** 拆到多个 IO 线程，**命令执行 / 数据结构修改
仍然只在主线程串行**（与 Redis 6 的 `io-threads` 模型一致）：

```
IO worker 0..N-1 : recv() → 批量解析 RESP → 结果写进各自固定缓冲区
        │ barrier（fork-join）
        ▼
主线程           : 按连接顺序逐条执行 → 改数据结构 / RocksDB / 复制 backlog → 写响应
```

- 每个连接一轮内只属于一个 IO 线程，执行严格保序；BLPOP/BRPOP、复制交接
  暂停屏障、RocksDB/复制 backlog 的写入顺序语义不变；
- 解析器不碰全局 token 池：token 连续拷贝进每线程 1MB arena，热路径零
  `malloc`、零全局锁；
- 一轮内解析预算（1024 条命令 / 20480 个 token）用尽时，剩余数据由主线程
  用同一套解析器串行补处理，不会丢命令。

### 10.2 线程池选型

C 语言可直接用的开源线程池不少（Pithikos/C-Thread-Pool、Apache APR
`apr_thread_pool`、libuv 的线程池等），但它们都是"通用任务队列"模型：
每个任务一次入队/出队、全局互斥锁、往往还有每任务 `malloc`。本场景每轮只有
几十微秒、任务粒度是"一个连接的一批命令"，这类开销会吃掉全部收益，因此
`src/core/thread_pool.c` 实现了一个约 150 行的固定 fork-join 池：

- 启动时建好线程，按 worker 下标静态分片，运行期不再创建线程；
- 派发只用一次原子自增 + 条件变量广播，完成等待先自旋后睡眠；
- 无每任务内存分配。

### 10.3 实测（4 vCPU 共享 VM，redis-benchmark 与服务同机）

测试方法：先预填 10 万 key（`key:%012d`，value 16B）再测稳态 SET 覆盖写和
GET 命中读；每档 3 轮取中位数，`redis-benchmark -d 16 -r 100000`，P1 档
`-n 100000`，c30/P16 档 `-n 500000`，c10/P160 档 `-n 1000000`。Redis 8.0.2。
LPUSH/LLEN 在 flush 后的空 list 命名空间上测（`-n 500000`）。

| 场景 | Redis 8.0.2 | kvstore（当前构建） | kvstore/Redis |
|---|---:|---:|---:|
| SET c1 / P1 | 18,067 | **18,950** | 1.05x |
| SET c30 / P1 | 106,270 | 99,602 | 0.94x |
| SET c30 / P16 | 1,118,568 | **1,162,791** | 1.04x |
| SET c100 / P1 | 101,010 | 100,000 | 0.99x |
| SET c10 / P160 | 2,004,008 | **2,217,295** | 1.11x |
| GET c1 / P1 | 17,966 | **18,720** | 1.04x |
| GET c30 / P1 | 100,100 | 100,402 | 1.00x |
| GET c30 / P16 | 1,116,071 | 998,004 | 0.89x |
| GET c100 / P1 | 99,651 | 99,059 | 0.99x |
| GET c10 / P160 | 2,164,502 | 1,862,197 | 0.86x |
| LPUSH c30 / P16 | 1,344,086 | **1,408,451** | 1.05x |
| LLEN c30 / P16 | 1,428,572 | **1,510,574** | 1.06x |

> 共享 VM，3 轮中位数，抖动约 ±10%。SET/LPUSH/LLEN 在深 pipeline 下与 Redis
> 持平或略快；GET 每次要做一次数组哈希查找 + `sprintf` 拼 RESP，P16/P160
> 比 Redis 慢 10%~15%。

同一口径下 array 索引扩容前后的对比（预填 10 万 key，3 轮中位数）：

| 场景 | 旧构建（固定 1024 桶 + 旧解析器） | 当前构建 | 提升 |
|---|---:|---:|---:|
| SET c30 / P1 | 75,643 | 98,717 | 1.31x |
| SET c30 / P16 | 270,416 | **1,259,446** | 4.66x |
| SET c10 / P160 | 594,177 | **2,314,815** | 3.90x |
| GET c30 / P1 | 88,574 | 103,306 | 1.17x |
| GET c30 / P16 | 370,096 | **1,094,092** | 2.96x |
| GET c10 / P160 | 811,030 | **2,762,431** | 3.41x |

> 旧构建也不带 FEAT-002 的批量解析器，因此这里是"旧版本 vs 当前版本"的
> 整体提升；单看索引扩容：平均链长从约 100 降到 1，是 P16 提升的主因
> （解析路径重写也贡献了一部分）。
> A/B 两列为同一时段连续测量，与上表不是同一次采集，绝对值有 ±10% 抖动。
> `IO_THREADS=4` 在同样稳态口径下 c30/P16 为 SET 70.3 万 / GET 74.0 万，
> 低于单线程的 116.3 万 / 99.8 万，故默认关闭。

### 10.4 结论

- 本机（客户端与 server 抢同一批 vCPU）下多线程解析是**负收益**：跨线程
  barrier 的唤醒延迟远大于解析本身，因此 `IO_THREADS` 默认 1（关闭）。
  客户端在远端、CPU 核数充裕时可通过 `IO_THREADS = 核数` 打开再压测；
- c30 之后真正掉速的根因不是 memcpy，而是 array 索引固定 1024 个桶：10 万
  key 时平均链长约 100，GET/SET 退化为链表扫描。改为负载因子 0.75 翻倍
  扩容后，稳态 P16 SET 从 27.0 万提升到 125.9 万 QPS（4.66x），已略高于
  Redis 8；P1 场景两边基本持平；
- 剩余差距主要在 GET：当前是"哈希查找 + sprintf"，下一步可以传解析阶段
  已算好的命令下标、用定长编码替代 sprintf；
- 线程池实现保留在 `src/core/thread_pool.c`，默认关闭不影响单线程路径。
